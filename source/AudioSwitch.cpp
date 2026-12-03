// Auto Audio Output Switch - GPL-3.0-or-later (2026-09-13).
//
// The device switch rebuilds the game's own audio engine on the game's audio thread. That procedure follows
// Live Audio Output Switching SE by Maarten Harms (MIT; its notice is in THIRD_PARTY_NOTICES.md), which found it
// for Skyrim SE 1.5.97. This file ports it to SE 1.5.97, AE 1.6.1170 and Skyrim 1.7.x through Address Library IDs
// (each function and global confirmed in the 1.5.97 and 1.7.104 code), and adds the preferred device, the settings
// page and the DevBench tool. See AudioSwitch.h.
#include "PCH.h"

#include "AudioSwitch.h"

#include "Settings.h"
#include "XAudio27.h"
#include "utils/Logger.h"

#include <Windows.h>
#include <intrin.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <tlhelp32.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace audioswitch
{
	namespace
	{
		using namespace xa27;

		// ---- game layout (identical on 1.5.97 and 1.7.104 in the disassembly) ----
		constexpr std::uintptr_t kAudioMasterOff = 0x58;   // BSXAudio2Audio: IXAudio2MasteringVoice*
		constexpr std::uintptr_t kSoundVoiceOff = 0x128;   // BSXAudio2GameSound: its source voice
		constexpr std::uintptr_t kMgrMap = 0x30;           // BSAudioManager sound table (a BSTScatterTable) - SE 66462 passes mgr+0x30
		constexpr std::uintptr_t kMapFreeCount = 0x08;     // table: free slot count (the insert's free-slot search decrements it)
		constexpr std::uintptr_t kMapSentinel = 0x10;      // table: the chain-end sentinel every last entry's next points at
		constexpr std::uintptr_t kMgrMapCapacity = 0x34;   // BSAudioManager sound table: slot count
		constexpr std::uintptr_t kMgrMapEntries = 0x50;    // BSAudioManager sound table: entry array
		constexpr std::uintptr_t kEntryStride = 0x18;      // {key, sound* @+8, next @+0x10}; empty when next == 0
		constexpr std::uintptr_t kVoiceListCount = 0x88;   // global voice list: count; data inline at +8 when flags < 0
		constexpr int kSlotInit = 1;                       // BSXAudio2Audio vtable
		constexpr int kSlotShutdown = 2;
		constexpr std::uintptr_t kAudioEngineOff = 0x50;   // BSXAudio2Audio: IXAudio2* (the game's shutdown nulls it)

		struct GameAddresses
		{
			std::uintptr_t threadLoop{ 0 };     // BSAudioManagerThread run loop
			std::uintptr_t processSounds{ 0 };  // the per-pass sound processing it calls
			std::uintptr_t setupSound{ 0 };     // create + set up one sound's source voice (rcx = sound) -> bool
			std::uintptr_t buildVoice{ 0 };     // builds the source voice through the engine; called once, from setupSound
			std::uintptr_t createCall{ 0 };     // the game's `call [rip+disp]` to CoCreateInstance(CLSID_XAudio2) in engine creation
			std::uintptr_t voiceListA{ 0 };
			std::uintptr_t voiceListB{ 0 };
			std::uintptr_t audioObject{ 0 };    // global BSXAudio2Audio*
			std::uintptr_t audioVtable{ 0 };
		};
		GameAddresses g_addr;

		std::string Narrow(const wchar_t* a_text)
		{
			if (!a_text || !*a_text) { return {}; }
			const int len = WideCharToMultiByte(CP_UTF8, 0, a_text, -1, nullptr, 0, nullptr, nullptr);
			if (len <= 1) { return {}; }
			std::string out(static_cast<std::size_t>(len - 1), '\0');
			WideCharToMultiByte(CP_UTF8, 0, a_text, -1, out.data(), len, nullptr, nullptr);
			return out;
		}

		std::wstring Widen(const std::string& a_text)
		{
			if (a_text.empty()) { return {}; }
			const int len = MultiByteToWideChar(CP_UTF8, 0, a_text.c_str(), -1, nullptr, 0);
			std::wstring out(static_cast<std::size_t>(len > 0 ? len - 1 : 0), L'\0');
			if (len > 1) { MultiByteToWideChar(CP_UTF8, 0, a_text.c_str(), -1, out.data(), len); }
			return out;
		}

		std::string Lower(std::string a_text)
		{
			for (char& c : a_text) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
			return a_text;
		}

		std::string Trim(const std::string& a_text)
		{
			const auto b = a_text.find_first_not_of(" \t\r\n\"");
			if (b == std::string::npos) { return {}; }
			const auto e = a_text.find_last_not_of(" \t\r\n\"");
			return a_text.substr(b, e - b + 1);
		}

		std::string Hr(HRESULT a_hr) { return std::format("0x{:08X}", static_cast<std::uint32_t>(a_hr)); }

		std::string Ptr(const void* a_ptr) { return std::format("{:X}", reinterpret_cast<std::uintptr_t>(a_ptr)); }

		std::string EscapeJson(std::string_view a_in)
		{
			std::string out;
			out.reserve(a_in.size() + 8);
			for (const char c : a_in)
			{
				switch (c)
				{
				case '\\': out += "\\\\"; break;
				case '"': out += "\\\""; break;
				case '\n': out += "\\n"; break;
				case '\r': out += "\\r"; break;
				case '\t': out += "\\t"; break;
				default:
					if (static_cast<unsigned char>(c) < 0x20) { out += std::format("\\u{:04x}", static_cast<unsigned char>(c)); }
					else { out += c; }
					break;
				}
			}
			return out;
		}

		const char* EndpointStateName(DWORD a_state)
		{
			switch (a_state)
			{
			case DEVICE_STATE_ACTIVE: return "active";
			case DEVICE_STATE_DISABLED: return "disabled";
			case DEVICE_STATE_NOTPRESENT: return "not present";
			case DEVICE_STATE_UNPLUGGED: return "unplugged";
			default: return "unknown";
			}
		}

		// ---- SEH-guarded raw access (no C++ objects with destructors in these functions) ----
		struct SehInfo
		{
			DWORD code{ 0 };
			void* at{ nullptr };
			ULONG_PTR accessKind{ 0 };    // 0 read, 1 write, 8 execute (access violations)
			ULONG_PTR accessTarget{ 0 };
			DWORD64 frames[24]{};
			int frameCount{ 0 };
		};

		// Runs as the exception FILTER, while the faulting frames are still on the stack (after the handler runs they are
		// unwound and overwritten). No allocation, no logging: the fault may have happened with a lock held.
		int FillSeh(EXCEPTION_POINTERS* a_ep, SehInfo* a_out)
		{
			if (a_ep && a_ep->ExceptionRecord)
			{
				a_out->code = a_ep->ExceptionRecord->ExceptionCode;
				a_out->at = a_ep->ExceptionRecord->ExceptionAddress;
				if (a_ep->ExceptionRecord->NumberParameters >= 2)
				{
					a_out->accessKind = a_ep->ExceptionRecord->ExceptionInformation[0];
					a_out->accessTarget = a_ep->ExceptionRecord->ExceptionInformation[1];
				}
			}
			if (a_ep && a_ep->ContextRecord)
			{
				CONTEXT ctx = *a_ep->ContextRecord;
				__try
				{
					for (int i = 0; i < 24 && ctx.Rip; ++i)
					{
						a_out->frames[a_out->frameCount++] = ctx.Rip;
						DWORD64 imageBase = 0;
						PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
						if (!fn)
						{
							ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
							ctx.Rsp += 8;
							continue;
						}
						PVOID handlerData = nullptr;
						DWORD64 establisher = 0;
						RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
					}
				}
				__except (EXCEPTION_EXECUTE_HANDLER) {}
			}
			return EXCEPTION_EXECUTE_HANDLER;
		}

		// defined further down, used by the switch
		std::string FrameText(DWORD64 a_pc);
		void LogFault(const char* a_where, const SehInfo& a_seh);

		void* ReadPtr(void* a_base, std::uintptr_t a_off)
		{
			__try { return *reinterpret_cast<void**>(static_cast<std::uint8_t*>(a_base) + a_off); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
		}

		void WritePtr(void* a_base, std::uintptr_t a_off, void* a_value)
		{
			__try { *reinterpret_cast<void**>(static_cast<std::uint8_t*>(a_base) + a_off) = a_value; }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}

		int CallGameSlot(void* a_object, int a_slot, SehInfo* a_seh)
		{
			__try
			{
				auto fn = reinterpret_cast<int (*)(void*)>((*reinterpret_cast<void***>(a_object))[a_slot]);
				return fn(a_object);
			}
			__except (FillSeh(GetExceptionInformation(), a_seh)) { return -1; }
		}

		bool CallSetupSound(std::uintptr_t a_fn, void* a_sound)
		{
			__try { return reinterpret_cast<bool (*)(void*)>(a_fn)(a_sound); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		void DestroyVoiceSafe(void* a_voice)
		{
			__try { static_cast<IXAudio2Voice*>(a_voice)->DestroyVoice(); }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}

		// The live game sounds, read from BSAudioManager's sound table. a_out receives up to a_max sound pointers.
		int SnapshotSounds(void* a_mgr, void** a_out, int a_max)
		{
			int n = 0;
			__try
			{
				const std::uint32_t capacity = *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapCapacity);
				auto* entries = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapEntries);
				if (!entries || capacity == 0 || capacity > 0x10000) { return 0; }
				for (std::uint32_t i = 0; i < capacity && n < a_max; ++i)
				{
					const std::uint8_t* e = entries + static_cast<std::size_t>(i) * kEntryStride;
					if (*reinterpret_cast<void* const*>(e + 0x10) != nullptr)
					{
						if (void* s = *reinterpret_cast<void* const*>(e + 0x08)) { a_out[n++] = s; }
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { n = 0; }
			return n;
		}

		// Erases one occupied entry from the game's sound table the way the table itself does (a BSTScatterTable: entries
		// {key, value, next}, chains end at the table's sentinel, an empty slot has next == 0, the free count at +0x08).
		// 1.0.6 and earlier only zeroed the entry's next, which cut every chain running through it: the game's next insert
		// that had to walk such a chain followed the zero and crashed (SE 66492+0xF3, `cmp [rcx+0x10], rbx` with RCX 0, under
		// the command dispatcher 66462 - a Nexus crash log, 2026-10-26, a Bluetooth headset connected while the game started).
		// A successor is moved into the erased slot (its one predecessor keeps pointing at that slot); the last entry of a
		// chain is unlinked from its predecessor instead. Either way exactly one slot ends empty and the free count grows by one.
		bool EraseSoundEntry(std::uint8_t* a_entries, std::uint32_t a_capacity, std::uint8_t* a_table, std::uint8_t* a_e)
		{
			void* const sentinel = *reinterpret_cast<void**>(a_table + kMapSentinel);
			if (!sentinel) { return false; }
			auto next = [](std::uint8_t* a_slot) -> std::uint8_t*& { return *reinterpret_cast<std::uint8_t**>(a_slot + 0x10); };
			auto clear = [](std::uint8_t* a_slot) {
				*reinterpret_cast<std::uint32_t*>(a_slot) = 0;
				*reinterpret_cast<void**>(a_slot + 0x08) = nullptr;
				*reinterpret_cast<void**>(a_slot + 0x10) = nullptr;
			};
			std::uint8_t* const succ = next(a_e);
			if (succ == static_cast<std::uint8_t*>(sentinel))
			{
				for (std::uint32_t j = 0; j < a_capacity; ++j)
				{
					std::uint8_t* p = a_entries + static_cast<std::size_t>(j) * kEntryStride;
					if (next(p) == a_e) { next(p) = static_cast<std::uint8_t*>(sentinel); }
				}
				clear(a_e);
			}
			else
			{
				const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(a_entries);
				const std::uintptr_t hi = lo + static_cast<std::size_t>(a_capacity) * kEntryStride;
				const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(succ);
				if (at < lo || at >= hi || (at - lo) % kEntryStride != 0) { return false; }   // not a slot of this table: leave it alone
				*reinterpret_cast<std::uint32_t*>(a_e) = *reinterpret_cast<std::uint32_t*>(succ);
				*reinterpret_cast<void**>(a_e + 0x08) = *reinterpret_cast<void**>(succ + 0x08);
				next(a_e) = next(succ);
				clear(succ);
			}
			++*reinterpret_cast<std::uint32_t*>(a_table + kMapFreeCount);
			return true;
		}

		// Removes sounds from the table: every sound when a_onlyVoiceless is false, otherwise only sounds that have no
		// source voice (so the game's per-sound update never dereferences a missing voice). Returns how many.
		int RemoveSoundsRaw(void* a_mgr, bool a_onlyVoiceless, int& refused)
		{
			int removed = 0;
			__try
			{
				auto* table = static_cast<std::uint8_t*>(a_mgr) + kMgrMap;
				const std::uint32_t capacity = *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapCapacity);
				auto* entries = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapEntries);
				if (!entries || capacity == 0 || capacity > 0x10000) { return 0; }
				for (std::uint32_t i = 0; i < capacity; ++i)
				{
					std::uint8_t* e = entries + static_cast<std::size_t>(i) * kEntryStride;
					// An erase can move a successor into this slot, so the same slot is checked again until it is empty or kept.
					for (int guard = 0; guard < 0x10000; ++guard)
					{
						if (*reinterpret_cast<void**>(e + 0x10) == nullptr) { break; }
						void* s = *reinterpret_cast<void**>(e + 0x08);
						const bool voiceless = !s || *reinterpret_cast<void**>(static_cast<std::uint8_t*>(s) + kSoundVoiceOff) == nullptr;
						if (a_onlyVoiceless && !voiceless) { break; }
						if (!EraseSoundEntry(entries, capacity, table, e))
						{
							++refused;
							break;
						}
						++removed;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return removed;
		}

		// Walks every chain of the sound table: a chain must reach the sentinel through occupied slots of the table.
		// Returns the number of broken chains (a link to an empty slot, a null link, or a link outside the table), -1 if unreadable.
		int SoundTableBrokenChains(void* a_mgr, int& a_occupied, std::uint32_t& a_free)
		{
			int broken = 0;
			a_occupied = 0;
			a_free = 0;
			__try
			{
				auto* table = static_cast<std::uint8_t*>(a_mgr) + kMgrMap;
				const std::uint32_t capacity = *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapCapacity);
				auto* entries = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(a_mgr) + kMgrMapEntries);
				void* const sentinel = *reinterpret_cast<void**>(table + kMapSentinel);
				a_free = *reinterpret_cast<std::uint32_t*>(table + kMapFreeCount);
				if (!entries || capacity == 0 || capacity > 0x10000) { return 0; }
				const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(entries);
				const std::uintptr_t hi = lo + static_cast<std::size_t>(capacity) * kEntryStride;
				for (std::uint32_t i = 0; i < capacity; ++i)
				{
					std::uint8_t* e = entries + static_cast<std::size_t>(i) * kEntryStride;
					if (*reinterpret_cast<void**>(e + 0x10) == nullptr) { continue; }
					++a_occupied;
					std::uint8_t* n = *reinterpret_cast<std::uint8_t**>(e + 0x10);
					if (n == sentinel) { continue; }
					const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(n);
					if (at < lo || at >= hi || (at - lo) % kEntryStride != 0 || *reinterpret_cast<void**>(n + 0x10) == nullptr) { ++broken; }
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
			return broken;
		}

		int RemoveSounds(void* a_mgr, bool a_onlyVoiceless)
		{
			int refused = 0;
			const int removed = RemoveSoundsRaw(a_mgr, a_onlyVoiceless, refused);
			if (refused > 0) { logger::warn("{} sound table entr{} could not be erased safely and were left in place", refused, refused == 1 ? "y" : "ies"); }
			if (removed > 0 || refused > 0)
			{
				int occupied = 0;
				std::uint32_t freeSlots = 0;
				const int broken = SoundTableBrokenChains(a_mgr, occupied, freeSlots);
				if (broken == 0) { logger::info("sound table after removing {} sound(s): {} entries, {} free, every chain intact", removed, occupied, freeSlots); }
				else { logger::error("sound table after removing {} sound(s): {} entries, {} free, {} BROKEN chain link(s)", removed, occupied, freeSlots, broken); }
			}
			return removed;
		}

		// ---- the HRTF wrapper (1.1.0) ----
		// Binaural 3D Surround Sound for Headphones - HRTF (Nexus SSE 26916; x3daudio1_7_hrtf, GPLv3) ships a proxy
		// x3daudio1_7.dll that patches CoCreateInstance: the IXAudio2 the game gets is its XAudio2Proxy and every voice is one
		// of its three proxy voice classes, each owning a real XAudio2 voice plus hidden "tail" submixes carrying the HRTF
		// effect. Before 1.1.0 the probe engine's vtable was not inside XAudio2_7.dll and nothing was hooked (Nexus report,
		// 2026-12-02; plan aaos-hrtf-compat-20261203). Install accepts that one module (FindAcceptedWrapper) and hooks the
		// proxy's vtable instead; everything below changes behaviour only while g_wrapperMode is set.
		// * A proxy voice keeps a std::function at +0x10, not XAudio2's private implementation, so VoiceIsFreed cannot read
		//   it. Instead every proxy voice made through the hooks is kept in g_liveVoices and taken out by the DestroyVoice
		//   hook on its class (slot 18), before the proxy frees it.
		// * The proxy resolves each send's target in its own voice map with map::at, which throws on a voice it no longer
		//   knows; a send to a proxy voice that is no longer live is dropped like an empty one.
		std::atomic<bool> g_wrapperMode{ false };
		HMODULE g_wrapperModule{ nullptr };
		std::string g_wrapperPath;
		std::mutex g_liveVoiceLock;  // leaf: nothing is called while it is held
		std::unordered_set<const void*> g_liveVoices;
		std::atomic<std::uint32_t> g_liveVoicesAdded{ 0 };
		std::atomic<std::uint32_t> g_liveVoicesDestroyed{ 0 };

		bool WrapperMode() { return g_wrapperMode.load(std::memory_order_relaxed); }

		void AddLiveVoice(const void* a_voice)
		{
			{
				std::scoped_lock l(g_liveVoiceLock);
				g_liveVoices.insert(a_voice);
			}
			g_liveVoicesAdded.fetch_add(1, std::memory_order_relaxed);
		}

		void RemoveLiveVoice(const void* a_voice)
		{
			std::size_t erased = 0;
			{
				std::scoped_lock l(g_liveVoiceLock);
				erased = g_liveVoices.erase(a_voice);
			}
			if (erased) { g_liveVoicesDestroyed.fetch_add(1, std::memory_order_relaxed); }
		}

		bool IsLiveVoice(const void* a_voice)
		{
			std::scoped_lock l(g_liveVoiceLock);
			return g_liveVoices.contains(a_voice);
		}

		std::size_t LiveVoiceCount()
		{
			std::scoped_lock l(g_liveVoiceLock);
			return g_liveVoices.size();
		}

		// XAudio2 2.7: a voice whose private implementation has no vtable was already freed. POD only (SEH).
		bool VoiceImplFreed(void* a_voice)
		{
			__try
			{
				void* impl = *reinterpret_cast<void**>(static_cast<std::uint8_t*>(a_voice) + 0x10);
				return !impl || *reinterpret_cast<void**>(impl) == nullptr;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return true; }
		}

		// A voice already freed would crash the game's shutdown. Under the HRTF wrapper a voice is freed when it is not live.
		bool VoiceIsFreed(void* a_voice)
		{
			if (WrapperMode()) { return !IsLiveVoice(a_voice); }
			return VoiceImplFreed(a_voice);
		}

		// After the game's own audio shutdown: the output-mixer table (list A: {effect object, submix voice} slots the game's
		// sound outputs keep by index) still points at the voices and effect objects that shutdown destroyed, and the spare
		// pool (list B) would hand them out again. Every A slot is emptied (the game null-checks a slot and fills empty ones
		// when it makes a new mixer) and B is emptied. Returns the slots emptied, or -1 on a fault.
		int ClearOutputMixers(std::uintptr_t a_table, std::uintptr_t a_pool, std::uint32_t* a_poolWas)
		{
			int cleared = 0;
			*a_poolWas = 0;
			__try
			{
				auto* head = reinterpret_cast<std::uint8_t*>(a_table);
				const std::int32_t flags = *reinterpret_cast<std::int32_t*>(head);
				const std::uint32_t count = *reinterpret_cast<std::uint32_t*>(head + kVoiceListCount);
				auto* data = flags < 0 ? head + 8 : *reinterpret_cast<std::uint8_t**>(head + 8);
				if (data && count <= 0x4000)
				{
					for (std::uint32_t i = 0; i < count; ++i)
					{
						std::uint8_t* entry = data + static_cast<std::size_t>(i) * 0x10;
						if (*reinterpret_cast<void**>(entry) || *reinterpret_cast<void**>(entry + 8))
						{
							*reinterpret_cast<void**>(entry) = nullptr;
							*reinterpret_cast<void**>(entry + 8) = nullptr;
							++cleared;
						}
					}
				}
				auto* pool = reinterpret_cast<std::uint8_t*>(a_pool);
				*a_poolWas = *reinterpret_cast<std::uint32_t*>(pool + kVoiceListCount);
				*reinterpret_cast<std::uint32_t*>(pool + kVoiceListCount) = 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
			return cleared;
		}

		// Nulls entries of a global voice list whose voice was already freed, so the game's shutdown skips them.
		int ScrubVoiceList(std::uintptr_t a_head)
		{
			int scrubbed = 0;
			__try
			{
				auto* head = reinterpret_cast<std::uint8_t*>(a_head);
				const std::int32_t flags = *reinterpret_cast<std::int32_t*>(head);
				const std::uint32_t count = *reinterpret_cast<std::uint32_t*>(head + kVoiceListCount);
				if (count == 0 || count > 0x4000) { return 0; }
				auto* data = flags < 0 ? head + 8 : *reinterpret_cast<std::uint8_t**>(head + 8);
				if (!data) { return 0; }
				for (std::uint32_t i = 0; i < count; ++i)
				{
					std::uint8_t* entry = data + static_cast<std::size_t>(i) * 0x10;
					void* voice = *reinterpret_cast<void**>(entry + 8);
					if (voice && VoiceIsFreed(voice))
					{
						*reinterpret_cast<void**>(entry) = nullptr;
						*reinterpret_cast<void**>(entry + 8) = nullptr;
						++scrubbed;
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return scrubbed;
		}

		// ---- state ----
		struct State
		{
			void* audio{ nullptr };             // BSXAudio2Audio
			IXAudio2* engine{ nullptr };
			IXAudio2Voice* master{ nullptr };
			std::string deviceId;               // lower-case endpoint id
			std::string deviceName;
			UINT32 channels{ 0 };
			UINT32 rate{ 0 };
			std::uint32_t switches{ 0 };
			std::uint32_t failures{ 0 };
			std::string lastResult{ "waiting for the game's audio engine" };
		};

		std::mutex g_stateLock;
		State g_state;
		std::atomic<bool> g_critical{ false };
		std::atomic<std::uint32_t> g_criticalCount{ 0 };
		std::atomic<std::uint64_t> g_passes{ 0 };

		// ---- audio thread watch: where the game's audio thread is when a switch is not taken (the first real
		// headset unplug, 2026-09-14, left the switch untaken for 10 s with no critical error) ----
		std::atomic<std::uint32_t> g_audioTid{ 0 };
		std::atomic<std::int64_t> g_lastEnterMs{ 0 };   // the audio thread entered the sound processing
		std::atomic<std::int64_t> g_lastExitMs{ 0 };    // ... and left it
		std::atomic<std::uint64_t> g_iterations{ 0 };
		std::atomic<std::int64_t> g_lastPassMs{ 0 };    // the engine's last OnProcessingPassEnd
		std::atomic<int> g_swapStep{ 0 };               // 0 idle, 1 detach, 2 scrub, 3 shutdown, 4 init, 5 revive

		std::int64_t NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}
		thread_local int t_inside = 0;

		struct Inside
		{
			Inside() { ++t_inside; }
			~Inside() { --t_inside; }
		};

		bool FromOtherThread() { return t_inside == 0 && GetCurrentThreadId() != g_audioTid.load(); }

		CreateMasteringFn g_origMaster{ nullptr };
		CreateSourceFn g_origCreateSource{ nullptr };
		CreateSubmixFn g_origCreateSubmix{ nullptr };

		// Send lists with an empty output. XAudio2 2.7's CreateSendList reads pOutputVoice+0xE8 with no null check
		// (crash XAudio2_7+0x28B53, seen in game 2026-09-14 nine seconds after a real headset unplug; Live Audio Output
		// Switching SE documents the same address). The game emits one when an effect mixer it routes a sound through
		// is gone after a rebuild; the send is dropped and the sound keeps its other outputs.
		std::atomic<std::uint32_t> g_droppedSends{ 0 };
		std::atomic<bool> g_dropLogged{ false };
		std::atomic<std::uint32_t> g_staleSends{ 0 };   // HRTF wrapper: sends to a proxy voice that is no longer live
		std::atomic<bool> g_staleLogged{ false };
		using SetOutputVoicesFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2Voice*, const VoiceSends*);
		struct VoiceVtableHook
		{
			void** vtable{ nullptr };
			SetOutputVoicesFn original{ nullptr };
			DestroyVoiceFn destroyOriginal{ nullptr };  // HRTF wrapper only: the proxy class's DestroyVoice (slot 18)
			bool destroyHooked{ false };
		};
		VoiceVtableHook g_voiceVtables[6]{};
		std::mutex g_voiceVtableLock;
		InitializeFn g_origInitialize{ nullptr };
		StartEngineFn g_origStartEngine{ nullptr };
		StopEngineFn g_origStopEngine{ nullptr };
		GetDeviceCountFn g_origDeviceCount{ nullptr };
		using ProcessSoundsFn = void (*)(void*);
		ProcessSoundsFn g_origProcessSounds{ nullptr };
		std::atomic<bool> g_hooked{ false };
		std::atomic<bool> g_threadHooked{ false };
		std::atomic<std::uint32_t> g_initializeCalls{ 0 };
		std::atomic<std::uint32_t> g_deviceCountCalls{ 0 };
		std::string g_installResult{ "not run" };
		std::string g_threadHookResult{ "not run" };
		std::string g_voiceGuardResult{ "not run" };
		std::atomic<std::uint32_t> g_nullEngineSkips{ 0 };
		std::atomic<std::int64_t> g_lastNullEngineResetMs{ 0 };
		std::atomic<bool> g_failNextInit{ false };  // DevBench op=failinit: reproduce a rebuild that leaves no engine

		// Engines a rebuild makes the game release, kept alive by our own reference until a rebuild succeeds. Another mod
		// may have cached the engine pointer - Better AltTab stores the IXAudio2* from the game's CoCreateInstance call and
		// calls StopEngine/StartEngine on it at every focus change (Nexus report, falsification episode 49: a rebuild whose
		// init did not produce a new engine left it calling through freed memory). A held engine is stopped and dead but a
		// live COM object, so such a call returns an error instead of crashing. Audio thread only (the switch runs there).
		// Since 1.0.5 only an engine whose Initialize failed is held this way; the engine the game's shutdown releases is
		// retired instead (below).
		struct HeldEngine
		{
			IUnknown* engine{ nullptr };
			const char* why{ "" };
		};
		std::vector<HeldEngine> g_heldEngines;
		std::vector<IUnknown*> g_pinnedEngines;  // retired AND forwarded: a mod's hook was repaired, so its cached pointer never moves on

		// Retired engines (1.0.5): every engine the game's shutdown releases in a switch is kept referenced by AAOS for the
		// rest of the session and never let go. Dragonborn ReVoiced (Nexus 184221) keeps the game's IXAudio2* and calls
		// CreateSourceVoice on it from the Papyrus thread; in 1.0.4 ReleaseHeldEngines dropped the last reference once the
		// rebuild succeeded, and its next voiced line called a destroyed engine (Nexus report by phbd01, 2026-10-03: AE
		// 1.6.1170, EnterCriticalSection on a deleted lock at XAudio2_7+0x26817 under HookCreateSource). Any mod that keeps the
		// pointer across a switch hits the same thing. A retired engine is stopped, has no mastering voice and is still a
		// live COM object; voice creation on it from another thread is refused (RefuseRetired). Cost: one idle engine per
		// switch. Written only by the audio thread under g_pinLock, append-only, read without a lock (the slot is written
		// before the count is published), so a thread waiting for g_pinLock can still tell an engine is retired.
		constexpr std::uint32_t kMaxRetired = 512;
		std::atomic<IUnknown*> g_retiredEngines[kMaxRetired]{};
		std::atomic<std::uint32_t> g_retiredCount{ 0 };  // may pass kMaxRetired; only the first kMaxRetired are listed
		std::atomic<void*> g_stoppedOnAudioThread{ nullptr };  // the last engine StopEngine was called on from the audio thread
		// Taken by the switch from the engine-creation check to the end of the game's init, and by an engine call forwarded from
		// another thread, so a forwarded StopEngine/StartEngine never lands on an engine that is being torn down or built.
		std::recursive_mutex g_pinLock;
		// What another mod last asked of the engine from outside the audio thread: -1 nothing, 0 stopped, 1 started. Better
		// AltTab stops the engine when the game loses focus and starts it when it comes back; a switch in between would
		// otherwise leave the new engine playing while the game is in the background.
		std::atomic<int> g_otherModEngineState{ -1 };
		std::atomic<bool> g_inRebuild{ false };
		std::atomic<std::uint32_t> g_heldCount{ 0 };

		bool AddRefSafe(IUnknown* a_engine)
		{
			__try
			{
				a_engine->AddRef();
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		void ReleaseSafe(IUnknown* a_engine)
		{
			__try { a_engine->Release(); }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}

		bool IsRetired(const void* a_engine)
		{
			if (!a_engine) { return false; }
			const std::uint32_t n = (std::min)(g_retiredCount.load(std::memory_order_acquire), kMaxRetired);
			for (std::uint32_t i = 0; i < n; ++i) { if (g_retiredEngines[i].load(std::memory_order_relaxed) == a_engine) { return true; } }
			return false;
		}

		IXAudio2* LiveEngine()
		{
			std::scoped_lock l(g_stateLock);
			return g_state.engine;
		}

		// ---- which modules call the engine from other threads (1.0.5) ----
		// Once per engine and caller module, so a log names the mod that kept an engine pointer before anything goes wrong
		// with it. g_callerLock is a leaf: nothing is called while it is held.
		struct CallerSeen
		{
			const void* engine{ nullptr };
			HMODULE module{ nullptr };
		};
		std::mutex g_callerLock;
		std::vector<CallerSeen> g_callersSeen;
		constexpr std::size_t kMaxCallersSeen = 256;

		std::string ModuleName(HMODULE a_module)
		{
			if (!a_module) { return "(no module)"; }
			wchar_t path[MAX_PATH]{};
			if (!GetModuleFileNameW(a_module, path, MAX_PATH)) { return Ptr(a_module); }
			const wchar_t* base = path;
			for (const wchar_t* c = path; *c; ++c) { if (*c == L'\\' || *c == L'/') { base = c + 1; } }
			return Narrow(base);
		}

		// The modules seen calling a_engine from another thread, for the retiring line.
		std::string CallersOf(const void* a_engine)
		{
			std::vector<HMODULE> modules;
			{
				std::scoped_lock l(g_callerLock);
				for (const auto& c : g_callersSeen) { if (c.engine == a_engine) { modules.push_back(c.module); } }
			}
			std::string out;
			for (HMODULE m : modules)
			{
				if (!out.empty()) { out += ", "; }
				out += ModuleName(m);
			}
			return out.empty() ? std::string("none seen") : out;
		}

		void NoteOtherThreadCaller(IXAudio2* a_engine, void* a_returnAddress, const char* a_call)
		{
			HMODULE module = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_returnAddress), &module);
			{
				std::scoped_lock l(g_callerLock);
				for (const auto& c : g_callersSeen) { if (c.engine == a_engine && c.module == module) { return; } }
				if (g_callersSeen.size() >= kMaxCallersSeen) { return; }
				g_callersSeen.push_back({ a_engine, module });
			}
			const char* which = IsRetired(a_engine) ? "an engine retired at a switch" : (a_engine == LiveEngine() ? "the game's playing engine" : "an engine the game is not using");
			logger::info("{} called IXAudio2::{} on engine {} ({}) from thread {} - the first such call from {} on that engine",
				FrameText(reinterpret_cast<DWORD64>(a_returnAddress)), a_call, Ptr(a_engine), which, GetCurrentThreadId(), ModuleName(module));
		}

		void HoldEngine(IUnknown* a_engine, const char* a_why)
		{
			if (!a_engine || IsRetired(a_engine)) { return; }
			for (const HeldEngine& h : g_heldEngines) { if (h.engine == a_engine) { return; } }
			if (!AddRefSafe(a_engine)) { return; }
			g_heldEngines.push_back({ a_engine, a_why });
			g_heldCount = static_cast<std::uint32_t>(g_heldEngines.size());
			logger::info("holding engine {} ({}) so a pointer another mod cached stays valid; {} held", static_cast<void*>(a_engine), a_why, g_heldEngines.size());
		}

		// Keeps a_engine referenced for good (see g_retiredEngines). The reference HoldEngine took, when there is one,
		// becomes the retired reference; otherwise one is added. Audio thread.
		void RetireEngine(IUnknown* a_engine, const char* a_why)
		{
			std::scoped_lock l(g_pinLock);
			if (!a_engine || IsRetired(a_engine)) { return; }
			const auto held = std::find_if(g_heldEngines.begin(), g_heldEngines.end(), [&](const HeldEngine& h) { return h.engine == a_engine; });
			if (held != g_heldEngines.end()) { g_heldEngines.erase(held); }
			else if (!AddRefSafe(a_engine))
			{
				logger::warn("engine {} could not be referenced to retire it ({}); a pointer another mod kept to it may outlive it", Ptr(a_engine), a_why);
				return;
			}
			g_heldCount = static_cast<std::uint32_t>(g_heldEngines.size());
			const std::uint32_t n = g_retiredCount.load(std::memory_order_relaxed);
			if (n < kMaxRetired) { g_retiredEngines[n].store(a_engine, std::memory_order_relaxed); }
			else if (n == kMaxRetired)
			{
				logger::warn("more than {} engines retired this session; later ones stay referenced, but calls on them are no longer refused", kMaxRetired);
			}
			g_retiredCount.store(n + 1, std::memory_order_release);
			logger::info("retiring engine {} ({}): kept referenced for the rest of the session, so a pointer another mod kept never reaches freed memory; "
						 "modules seen calling it from other threads: {}; {} engine(s) retired",
				Ptr(a_engine), a_why, CallersOf(a_engine), n + 1);
		}

		// Held engines are engines whose Initialize failed inside a rebuild; retired engines are never released.
		void ReleaseHeldEngines(IUnknown* a_keep)
		{
			int released = 0;
			for (const HeldEngine& h : g_heldEngines)
			{
				if (h.engine == a_keep || IsRetired(h.engine)) { continue; }
				ReleaseSafe(h.engine);
				++released;
				logger::info("released held engine {} ({}) after the rebuild succeeded", Ptr(h.engine), h.why);
			}
			g_heldEngines.clear();
			g_heldCount = 0;
			if (released) { logger::info("released {} held engine(s) after the rebuild succeeded; {} engine(s) stay retired", released, g_retiredCount.load()); }
		}

		// ---- the game's engine-creation call, checked before every rebuild ----
		// Better AltTab (Nexus 121342) write_call<6>-hooks this exact call (SE 66746+0x44, AE/1.7 67952+0xB7) to cache the new
		// engine, and its hook's branch slot lives in a trampoline block that is gone by the time the game has loaded its data
		// (its log shows a fresh "Default Trampoline => 0B / 64B" then). The first engine creation works; every later one - every
		// AAOS rebuild - jumps through unmapped memory (1.0.2 fault log: SkyrimSE.exe+BFCBB4 reading 0x7FF6C17D0000; falsification
		// episode 50). Before a rebuild the call is decoded; if it goes through memory that is not there any more it is pointed
		// back at the game's own CoCreateInstance import. The mod whose hook is dropped keeps the engine it cached, which is then
		// pinned (kept referenced for good) so its StopEngine/StartEngine calls stay harmless.
		std::string g_createCallState{ "not checked" };

		std::uintptr_t FindImportSlot(const char* a_dll, const char* a_func)
		{
			const std::uintptr_t base = REL::Module::get().base();
			__try
			{
				auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
				auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
				if (!dir.VirtualAddress) { return 0; }
				for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d)
				{
					if (_stricmp(reinterpret_cast<const char*>(base + d->Name), a_dll) != 0 || !d->OriginalFirstThunk) { continue; }
					auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
					auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
					for (; names->u1.AddressOfData; ++names, ++iat)
					{
						if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) { continue; }
						auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
						if (std::strcmp(reinterpret_cast<const char*>(byName->Name), a_func) == 0) { return reinterpret_cast<std::uintptr_t>(iat); }
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return 0;
		}

		// MEM_COMMIT, not PAGE_NOACCESS/PAGE_GUARD, and executable when asked; the whole range inside one region.
		bool MemoryUsable(std::uintptr_t a_addr, std::size_t a_len, bool a_exec, DWORD* a_state, DWORD* a_protect)
		{
			MEMORY_BASIC_INFORMATION mbi{};
			*a_state = 0;
			*a_protect = 0;
			if (!VirtualQuery(reinterpret_cast<LPCVOID>(a_addr), &mbi, sizeof(mbi))) { return false; }
			*a_state = mbi.State;
			*a_protect = mbi.Protect;
			if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) || (mbi.Protect & 0xFF) == PAGE_NOACCESS) { return false; }
			if (a_exec)
			{
				const DWORD p = mbi.Protect & 0xFF;
				if (p != PAGE_EXECUTE && p != PAGE_EXECUTE_READ && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY) { return false; }
			}
			return a_addr + a_len <= reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
		}

		// form: 6 = FF 15 disp32, 5 = E8 rel32, 0 = something else; -1 when reading faulted. POD only (SEH).
		int DecodeCall(std::uintptr_t a_site, std::uintptr_t* a_slot, std::uintptr_t* a_target)
		{
			*a_slot = 0;
			*a_target = 0;
			__try
			{
				const auto* p = reinterpret_cast<const std::uint8_t*>(a_site);
				std::int32_t rel = 0;
				if (p[0] == 0xFF && p[1] == 0x15)
				{
					std::memcpy(&rel, p + 2, sizeof(rel));
					*a_slot = a_site + 6 + static_cast<std::intptr_t>(rel);
					return 6;
				}
				if (p[0] == 0xE8)
				{
					std::memcpy(&rel, p + 1, sizeof(rel));
					*a_target = a_site + 5 + static_cast<std::intptr_t>(rel);
					return 5;
				}
				return 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
		}

		std::uintptr_t ReadSlot(std::uintptr_t a_slot)
		{
			__try { return *reinterpret_cast<std::uintptr_t*>(a_slot); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		// Returns true when the call was repaired in this check.
		bool CheckEngineCreateCall()
		{
			const std::uintptr_t site = g_addr.createCall;
			if (!site) { return false; }
			static std::uintptr_t iat = 0;
			if (!iat) { iat = FindImportSlot("ole32.dll", "CoCreateInstance"); }

			std::uintptr_t slot = 0;
			std::uintptr_t target = 0;
			const int form = DecodeCall(site, &slot, &target);
			DWORD state = 0;
			DWORD protect = 0;
			std::string broken;
			if (form == 6)
			{
				if (iat && slot == iat)
				{
					g_createCallState = "the game's own CoCreateInstance import";
					return false;
				}
				if (!MemoryUsable(slot, sizeof(std::uintptr_t), false, &state, &protect))
				{
					broken = std::format("its branch slot {:X} is not usable memory (state 0x{:X}, protect 0x{:X})", slot, state, protect);
				}
				else
				{
					target = ReadSlot(slot);
					if (!MemoryUsable(target, 1, true, &state, &protect))
					{
						broken = std::format("its target {:X} (through slot {:X}) is not executable memory (state 0x{:X}, protect 0x{:X})", target, slot, state, protect);
					}
				}
			}
			else if (form == 5)
			{
				if (!MemoryUsable(target, 1, true, &state, &protect))
				{
					broken = std::format("its target {:X} is not executable memory (state 0x{:X}, protect 0x{:X})", target, state, protect);
				}
			}
			else
			{
				g_createCallState = form < 0 ? "unreadable" : "unexpected instruction";
				return false;
			}

			if (broken.empty())
			{
				const std::string now = std::format("hooked by another mod, working ({})", FrameText(form == 6 ? ReadSlot(slot) : target));
				if (now != g_createCallState) { logger::info("the game's engine-creation call is {}", now); }
				g_createCallState = now;
				return false;
			}
			if (!iat)
			{
				g_createCallState = "broken, not repairable (the game's CoCreateInstance import was not found)";
				logger::error("the game's engine-creation call at {} is broken - {} - and the game's CoCreateInstance import was not found to repair it", FrameText(site), broken);
				return false;
			}
			const std::intptr_t disp = static_cast<std::intptr_t>(iat) - static_cast<std::intptr_t>(site + 6);
			if (disp < INT32_MIN || disp > INT32_MAX) { return false; }
			std::uint8_t bytes[6]{ 0xFF, 0x15, 0, 0, 0, 0 };
			const auto disp32 = static_cast<std::int32_t>(disp);
			std::memcpy(bytes + 2, &disp32, sizeof(disp32));
			REL::safe_write(site, bytes, sizeof(bytes));
			g_createCallState = "repaired (another mod's hook had been left pointing at freed memory)";
			logger::warn("the game's engine-creation call at {} went through memory that no longer exists - {}. Another mod's hook left it dangling "
						 "(Better AltTab's XAudio2 hook does this once the game's data has loaded). It now calls the game's own CoCreateInstance import again, "
						 "so the audio engine can be rebuilt; that mod's hook no longer runs there.",
				FrameText(site), broken);
			return true;
		}

		// A pinned engine is a retired engine whose StartEngine/StopEngine calls from another thread are passed to the playing
		// engine (HookStartEngine), because the mod holding it (Better AltTab) never learns of a newer one.
		void PinEngine(IUnknown* a_engine)
		{
			std::scoped_lock l(g_pinLock);
			if (!a_engine) { return; }
			RetireEngine(a_engine, "the mod whose hook was repaired still holds its pointer");
			for (IUnknown* e : g_pinnedEngines) { if (e == a_engine) { return; } }
			g_pinnedEngines.push_back(a_engine);
			logger::info("keeping engine {} referenced for good: the mod whose hook was repaired still holds its pointer", static_cast<void*>(a_engine));
		}

		// swap handoff: the worker decides and waits; the audio thread performs
		std::mutex g_swapLock;
		std::condition_variable g_swapCv;
		std::atomic<bool> g_swapPending{ false };
		bool g_swapDone{ false };
		std::string g_swapTargetId;  // lower-case endpoint id the new mastering voice must use (guarded by g_swapLock)

		void SetResult(std::string a_text, bool a_failure = false)
		{
			std::scoped_lock l(g_stateLock);
			g_state.lastResult = std::move(a_text);
			if (a_failure) { ++g_state.failures; }
		}

		std::string LastResult()
		{
			std::scoped_lock l(g_stateLock);
			return g_state.lastResult;
		}

		// ---- XAudio2 device list (only called with an engine the caller knows is alive) ----
		struct Device
		{
			UINT32 index{ 0 };
			std::string id;  // lower-case
			std::string name;
			UINT32 role{ 0 };
		};

		std::vector<Device> ListXaDevices(IXAudio2* a_engine)
		{
			std::vector<Device> out;
			UINT32 count = 0;
			HRESULT hr;
			{
				Inside inside;
				hr = a_engine->GetDeviceCount(&count);
			}
			if (FAILED(hr)) { return out; }
			for (UINT32 i = 0; i < count; ++i)
			{
				DeviceDetails details{};
				if (FAILED(a_engine->GetDeviceDetails(i, &details))) { continue; }
				details.DeviceID[255] = L'\0';
				details.DisplayName[255] = L'\0';
				out.push_back({ i, Lower(Narrow(details.DeviceID)), Narrow(details.DisplayName), details.Role });
			}
			return out;
		}

		// ---- Windows endpoints (safe whether or not the engine is alive) ----
		struct Endpoint
		{
			std::string id;  // lower-case
			std::string name;
			DWORD state{ 0 };
			bool isDefault{ false };
		};

		std::vector<Endpoint> ListEndpoints(bool a_activeOnly)
		{
			std::vector<Endpoint> out;
			const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			IMMDeviceEnumerator* enumerator = nullptr;
			if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) && enumerator)
			{
				std::string defaultId;
				IMMDevice* def = nullptr;
				if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def)
				{
					LPWSTR id = nullptr;
					if (SUCCEEDED(def->GetId(&id)) && id)
					{
						defaultId = Lower(Narrow(id));
						CoTaskMemFree(id);
					}
					def->Release();
				}
				IMMDeviceCollection* collection = nullptr;
				const DWORD mask = a_activeOnly ? DEVICE_STATE_ACTIVE : (DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED | DEVICE_STATE_DISABLED);
				if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, mask, &collection)) && collection)
				{
					UINT count = 0;
					collection->GetCount(&count);
					for (UINT i = 0; i < count; ++i)
					{
						IMMDevice* device = nullptr;
						if (FAILED(collection->Item(i, &device)) || !device) { continue; }
						Endpoint ep;
						LPWSTR rawId = nullptr;
						if (SUCCEEDED(device->GetId(&rawId)) && rawId)
						{
							ep.id = Lower(Narrow(rawId));
							CoTaskMemFree(rawId);
						}
						device->GetState(&ep.state);
						IPropertyStore* store = nullptr;
						if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store)
						{
							PROPVARIANT value;
							PropVariantInit(&value);
							if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR) { ep.name = Narrow(value.pwszVal); }
							PropVariantClear(&value);
							store->Release();
						}
						device->Release();
						ep.isDefault = !defaultId.empty() && ep.id == defaultId;
						out.push_back(std::move(ep));
					}
					collection->Release();
				}
				enumerator->Release();
			}
			if (SUCCEEDED(co)) { CoUninitialize(); }
			return out;
		}

		// sPreferredDevice: a full endpoint id, or part of a device name (case-insensitive). Empty = none.
		const Endpoint* PreferredEndpoint(const std::vector<Endpoint>& a_list)
		{
			const std::string pref = Lower(Trim(settings::GetPreferredDevice()));
			if (pref.empty()) { return nullptr; }
			for (const auto& e : a_list) { if (e.id == pref) { return &e; } }
			for (const auto& e : a_list) { if (Lower(e.name).find(pref) != std::string::npos) { return &e; } }
			return nullptr;
		}

		// A newly connected endpoint (Bluetooth especially) can report ACTIVE before its stream takes buffers; an
		// XAudio2 2.7 mastering voice created then crashes the mixer. A shared-mode WASAPI render probe proves it is
		// ready and warms it up. (Technique from Live Audio Output Switching SE, MIT.)
		bool EndpointReady(const std::string& a_id)
		{
			if (a_id.empty()) { return true; }
			const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			bool ok = false;
			IMMDeviceEnumerator* enumerator = nullptr;
			if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) && enumerator)
			{
				IMMDevice* device = nullptr;
				const std::wstring wid = Widen(a_id);
				if (SUCCEEDED(enumerator->GetDevice(wid.c_str(), &device)) && device)
				{
					DWORD state = 0;
					if (SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE)
					{
						IAudioClient* client = nullptr;
						if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) && client)
						{
							WAVEFORMATEX* format = nullptr;
							if (SUCCEEDED(client->GetMixFormat(&format)) && format)
							{
								if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, format, nullptr)))
								{
									IAudioRenderClient* render = nullptr;
									if (SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render))) && render)
									{
										BYTE* buffer = nullptr;
										if (SUCCEEDED(render->GetBuffer(64, &buffer)) && buffer)
										{
											render->ReleaseBuffer(0, 0);
											ok = true;
										}
										render->Release();
									}
								}
								CoTaskMemFree(format);
							}
							client->Release();
						}
					}
					device->Release();
				}
				enumerator->Release();
			}
			else
			{
				ok = true;  // cannot probe: do not block the switch
			}
			if (SUCCEEDED(co)) { CoUninitialize(); }
			return ok;
		}

		// ---- engine callback: an unplugged device kills the engine; turn that into a rebuild ----
		class EngineCallback final : public IXAudio2EngineCallback
		{
		public:
			void STDMETHODCALLTYPE OnProcessingPassStart() override {}
			void STDMETHODCALLTYPE OnProcessingPassEnd() override
			{
				g_passes.fetch_add(1, std::memory_order_relaxed);
				g_lastPassMs.store(NowMs(), std::memory_order_relaxed);
			}
			void STDMETHODCALLTYPE OnCriticalError(HRESULT a_error) override
			{
				logger::warn("the audio engine reported a critical error {} (engine passes {})", Hr(a_error), g_passes.load());
				g_criticalCount.fetch_add(1);
				g_critical = true;
				RequestReset("the audio engine lost its device", false, true);
			}
		};
		EngineCallback g_callback;

		bool IsGameAudioObject(void* a_candidate)
		{
			return a_candidate && g_addr.audioVtable && ReadPtr(a_candidate, 0) == reinterpret_cast<void*>(g_addr.audioVtable);
		}

		void* GameAudioObject()
		{
			if (!g_addr.audioObject) { return nullptr; }
			void* object = ReadPtr(reinterpret_cast<void*>(g_addr.audioObject), 0);
			return IsGameAudioObject(object) ? object : nullptr;
		}

		// ---- send filtering ----
		constexpr UINT32 kMaxSends = 64;

		// Returns the list to hand to XAudio2: the caller's own, or a_tmp holding it without its empty outputs (and, under
		// the HRTF wrapper, without outputs to a proxy voice that is no longer live; those are also counted in a_stale).
		const VoiceSends* FilterSends(const VoiceSends* a_sends, VoiceSends* a_tmp, SendDescriptor* a_buf, UINT32* a_dropped, UINT32* a_stale)
		{
			*a_dropped = 0;
			*a_stale = 0;
			if (!a_sends) { return a_sends; }
			__try
			{
				const UINT32 count = a_sends->SendCount;
				if (count == 0 || count > kMaxSends || !a_sends->pSends) { return a_sends; }
				const bool wrapper = WrapperMode();
				UINT32 kept = 0;
				for (UINT32 i = 0; i < count; ++i)
				{
					IXAudio2Voice* const out = a_sends->pSends[i].pOutputVoice;
					if (!out) { continue; }
					if (wrapper && !IsLiveVoice(out))
					{
						++*a_stale;
						continue;
					}
					a_buf[kept++] = a_sends->pSends[i];
				}
				if (kept == count) { return a_sends; }
				*a_dropped = count - kept;
				a_tmp->SendCount = kept;
				a_tmp->pSends = kept ? a_buf : nullptr;
				return a_tmp;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return a_sends; }
		}

		void NoteDropped(UINT32 a_dropped, UINT32 a_stale, const char* a_where)
		{
			if (a_stale)
			{
				const auto total = g_staleSends.fetch_add(a_stale) + a_stale;
				if (!g_staleLogged.exchange(true))
				{
					logger::warn("{}: dropped {} send(s) to a voice the HRTF wrapper has already destroyed (its voice map would throw on it); {} dropped so far", a_where, a_stale, total);
				}
			}
			const UINT32 empty = a_dropped - a_stale;
			if (!empty) { return; }
			const auto total = g_droppedSends.fetch_add(empty) + empty;
			if (!g_dropLogged.exchange(true))
			{
				logger::warn("{}: dropped {} send(s) with no output voice (an effect mixer the game routes through is gone after the rebuild); {} dropped so far", a_where, empty, total);
			}
		}

		SetOutputVoicesFn OriginalSetOutputVoices(IXAudio2Voice* a_voice)
		{
			void** vtable = *reinterpret_cast<void***>(a_voice);
			for (const auto& h : g_voiceVtables) { if (h.vtable == vtable) { return h.original; } }
			return nullptr;
		}

		DestroyVoiceFn OriginalDestroyVoice(IXAudio2Voice* a_voice)
		{
			void** vtable = *reinterpret_cast<void***>(a_voice);
			for (const auto& h : g_voiceVtables) { if (h.vtable == vtable) { return h.destroyOriginal; } }
			return nullptr;
		}

		HRESULT STDMETHODCALLTYPE HookSetOutputVoices(IXAudio2Voice* a_this, const VoiceSends* a_sends)
		{
			const SetOutputVoicesFn original = OriginalSetOutputVoices(a_this);
			if (!original) { return E_FAIL; }  // unreachable: an entry is filled before its slot is patched
			VoiceSends tmp{};
			SendDescriptor buf[kMaxSends];
			UINT32 dropped = 0;
			UINT32 stale = 0;
			const VoiceSends* pass = FilterSends(a_sends, &tmp, buf, &dropped, &stale);
			NoteDropped(dropped, stale, "IXAudio2Voice::SetOutputVoices");
			return original(a_this, pass);
		}

		// HRTF wrapper only: the proxy voice leaves the live set BEFORE the proxy frees it, so its address cannot be handed
		// to a new voice while it is still listed.
		void STDMETHODCALLTYPE HookDestroyVoice(IXAudio2Voice* a_this)
		{
			const DestroyVoiceFn original = OriginalDestroyVoice(a_this);
			RemoveLiveVoice(a_this);
			if (original) { original(a_this); }  // always found: an entry is filled before its slot is patched
		}

		// The vtable is the HRTF wrapper's own (one of its three proxy voice classes).
		bool InWrapperModule(const void* a_address)
		{
			MEMORY_BASIC_INFORMATION info{};
			return g_wrapperModule && VirtualQuery(a_address, &info, sizeof(info)) && info.AllocationBase == static_cast<void*>(g_wrapperModule);
		}

		bool PatchVoiceSlot(void** a_vtable, std::size_t a_slot, void* a_hook, const char* a_name)
		{
			void** entry = a_vtable + a_slot;
			DWORD old = 0;
			if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old))
			{
				logger::warn("could not unprotect IXAudio2Voice::{} on vtable {} (error {})", a_name, Ptr(a_vtable), GetLastError());
				return false;
			}
			*entry = a_hook;
			VirtualProtect(entry, sizeof(void*), old, &old);
			return true;
		}

		// Each voice class (source, submix, mastering, ...) has its own vtable in XAudio2_7.dll; its SetOutputVoices slot is
		// patched the first time a voice of that class is created. Under the HRTF wrapper the classes are its three proxy
		// voice classes, and their DestroyVoice slot is patched as well. Returns true when the voice's class has the
		// DestroyVoice hook (so the voice can be kept in the live set).
		bool HookVoiceVtable(IXAudio2Voice* a_voice)
		{
			if (!a_voice) { return false; }
			void** vtable = *reinterpret_cast<void***>(a_voice);
			std::scoped_lock l(g_voiceVtableLock);
			for (const auto& h : g_voiceVtables) { if (h.vtable == vtable) { return h.destroyHooked; } }
			for (auto& h : g_voiceVtables)
			{
				if (h.vtable) { continue; }
				const bool proxyClass = WrapperMode() && InWrapperModule(vtable);
				h.original = reinterpret_cast<SetOutputVoicesFn>(vtable[1]);
				if (proxyClass) { h.destroyOriginal = reinterpret_cast<DestroyVoiceFn>(vtable[slot::kDestroyVoice]); }
				h.vtable = vtable;
				if (!PatchVoiceSlot(vtable, 1, reinterpret_cast<void*>(&HookSetOutputVoices), "SetOutputVoices"))
				{
					h = VoiceVtableHook{};
					return false;
				}
				logger::info("hooked IXAudio2Voice::SetOutputVoices (voice vtable {}, original {})", Ptr(vtable), Ptr(h.original));
				if (proxyClass)
				{
					h.destroyHooked = PatchVoiceSlot(vtable, slot::kDestroyVoice, reinterpret_cast<void*>(&HookDestroyVoice), "DestroyVoice");
					if (h.destroyHooked) { logger::info("hooked IXAudio2Voice::DestroyVoice on the HRTF wrapper's voice vtable {} (original {})", Ptr(vtable), Ptr(h.destroyOriginal)); }
				}
				else if (WrapperMode())
				{
					logger::warn("voice vtable {} is not the HRTF wrapper's; voices of that class are not kept in the live set", Ptr(vtable));
				}
				return h.destroyHooked;
			}
			logger::warn("a seventh voice vtable {} was seen; its sends are not filtered", Ptr(vtable));
			return false;
		}

		// After a successful Create*Voice. Without the HRTF wrapper this is exactly what 1.0.7 did: the source and submix
		// classes get the SetOutputVoices hook, mastering voices are left alone.
		void NoteNewVoice(HRESULT a_hr, IXAudio2Voice** a_out, bool a_mastering)
		{
			if (FAILED(a_hr) || !a_out) { return; }
			const bool wrapper = WrapperMode();
			if (a_mastering && !wrapper) { return; }
			if (HookVoiceVtable(*a_out) && wrapper) { AddLiveVoice(*a_out); }
		}

		// ---- voice creation from other threads on a retired engine (1.0.5) ----
		// CreateSourceVoice, CreateSubmixVoice and another mod's CreateMasteringVoice, called from a thread other than the
		// game's audio thread, take g_pinLock first (as HookStartEngine does) and keep it for the call, so the call never
		// overlaps a switch tearing the engine down. A call on a retired engine that is not the one playing never reaches
		// XAudio2: *a_out is nulled and XAUDIO2_E_INVALID_CALL returned, so the mod gets an error it can handle (DBReV should
		// fall back to its Legacy Playback) instead of a voice on an engine that no longer plays.
		//
		// Why this cannot deadlock against PerformSwap (audio thread, g_pinLock held from the engine-creation check to the
		// end of the game's init):
		// * Lock order is g_pinLock first, then the leaves g_stateLock, g_voiceVtableLock, g_callerLock, g_swapLock and the
		//   logger, on every thread. No code takes g_pinLock while holding one of those (g_stateLock is taken inside
		//   g_pinLock by PerformSwap and PlayingEngineOtherThan, never the other way round; the managed branch of
		//   HookCreateMastering takes g_stateLock without g_pinLock), so the locks this file owns cannot form a cycle.
		// * What the switch waits for while it holds g_pinLock is XAudio2: the game's shutdown destroys voices and stops the
		//   old engine, which waits for that engine's processing pass. A pass can be inside another mod's voice callback,
		//   and that callback can call one of these hooks. So a thread from outside never blocks on g_pinLock: it polls
		//   try_lock, gives up as soon as the engine it calls is retired (the switch retires the old engine BEFORE the
		//   game's shutdown starts, so a callback on the old engine is released before the switch waits for it), and after
		//   kPinWaitMs passes a call on an engine that is not retired through unserialised - 1.0.4's behaviour, which
		//   frees nothing now that no engine the game used is ever released. Every new wait is bounded.
		// * While a thread from outside holds g_pinLock it is only inside XAudio2 creating a voice on an engine that is not
		//   retired. The game itself creates and destroys voices (DestroyVoice waits for the processing pass) from its audio
		//   thread on the live engine all the time, so nothing XAudio2 waits for inside such a call can be waiting on the
		//   audio thread; the switch waiting for that call at g_pinLock therefore always gets the lock. (Better AltTab's
		//   StopEngine/StartEngine have held g_pinLock across an XAudio2 call from another thread since 1.0.2.)
		// Not covered: a mod hooking the game's own audio shutdown or init and taking a lock of its own there, while its
		// other thread holds that lock across an IXAudio2 call. The bound above still frees that thread after kPinWaitMs.
		constexpr HRESULT kXAudio2InvalidCall = static_cast<HRESULT>(0x88960001);  // XAUDIO2_E_INVALID_CALL
		constexpr std::int64_t kPinWaitMs = 500;  // a switch holds g_pinLock about 15-70 ms
		std::atomic<std::uint32_t> g_refusedCalls{ 0 };
		std::atomic<std::uint32_t> g_unserialisedCalls{ 0 };

		enum class PinWait
		{
			kLocked,
			kRetired,
			kTimedOut
		};

		PinWait LockPinForOtherThread(std::unique_lock<std::recursive_mutex>& a_pin, const void* a_engine)
		{
			const std::int64_t start = NowMs();
			for (;;)
			{
				if (a_pin.try_lock()) { return PinWait::kLocked; }
				if (IsRetired(a_engine)) { return PinWait::kRetired; }
				if (NowMs() - start >= kPinWaitMs) { return PinWait::kTimedOut; }
				Sleep(1);
			}
		}

		// For a call from another thread: records the caller, takes g_pinLock into a_pin, and returns true when the call
		// must be refused.
		bool RefuseRetired(std::unique_lock<std::recursive_mutex>& a_pin, IXAudio2* a_engine, void* a_returnAddress, const char* a_call)
		{
			NoteOtherThreadCaller(a_engine, a_returnAddress, a_call);
			if (LockPinForOtherThread(a_pin, a_engine) == PinWait::kTimedOut)
			{
				const auto n = g_unserialisedCalls.fetch_add(1) + 1;
				if (n == 1 || n % 100 == 0)
				{
					logger::warn("IXAudio2::{} from {} on engine {} waited {} ms for a device switch to finish and went ahead without it ({} so far)", a_call,
						FrameText(reinterpret_cast<DWORD64>(a_returnAddress)), Ptr(a_engine), kPinWaitMs, n);
				}
			}
			if (!IsRetired(a_engine) || a_engine == LiveEngine()) { return false; }
			const auto n = g_refusedCalls.fetch_add(1) + 1;
			if (n == 1 || n % 100 == 0)
			{
				logger::warn("refused IXAudio2::{} from {} on engine {}: the game let that engine go at a device switch and it no longer plays, so the caller "
							 "gets XAUDIO2_E_INVALID_CALL instead of a voice nobody would hear ({} refused so far)",
					a_call, FrameText(reinterpret_cast<DWORD64>(a_returnAddress)), Ptr(a_engine), n);
			}
			return true;
		}

		// ---- hooks ----
		HRESULT STDMETHODCALLTYPE HookCreateSource(IXAudio2* a_this, IXAudio2Voice** a_out, const WAVEFORMATEX* a_format, UINT32 a_flags, float a_maxRatio, void* a_callback, const VoiceSends* a_sends, void* a_chain)
		{
			std::unique_lock<std::recursive_mutex> pin(g_pinLock, std::defer_lock);
			if (FromOtherThread() && RefuseRetired(pin, a_this, _ReturnAddress(), "CreateSourceVoice"))
			{
				if (a_out) { *a_out = nullptr; }
				return kXAudio2InvalidCall;
			}
			VoiceSends tmp{};
			SendDescriptor buf[kMaxSends];
			UINT32 dropped = 0;
			UINT32 stale = 0;
			const VoiceSends* pass = FilterSends(a_sends, &tmp, buf, &dropped, &stale);
			NoteDropped(dropped, stale, "IXAudio2::CreateSourceVoice");
			const HRESULT hr = g_origCreateSource(a_this, a_out, a_format, a_flags, a_maxRatio, a_callback, pass, a_chain);
			NoteNewVoice(hr, a_out, false);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE HookCreateSubmix(IXAudio2* a_this, IXAudio2Voice** a_out, UINT32 a_channels, UINT32 a_rate, UINT32 a_flags, UINT32 a_stage, const VoiceSends* a_sends, void* a_chain)
		{
			std::unique_lock<std::recursive_mutex> pin(g_pinLock, std::defer_lock);
			if (FromOtherThread() && RefuseRetired(pin, a_this, _ReturnAddress(), "CreateSubmixVoice"))
			{
				if (a_out) { *a_out = nullptr; }
				return kXAudio2InvalidCall;
			}
			VoiceSends tmp{};
			SendDescriptor buf[kMaxSends];
			UINT32 dropped = 0;
			UINT32 stale = 0;
			const VoiceSends* pass = FilterSends(a_sends, &tmp, buf, &dropped, &stale);
			NoteDropped(dropped, stale, "IXAudio2::CreateSubmixVoice");
			const HRESULT hr = g_origCreateSubmix(a_this, a_out, a_channels, a_rate, a_flags, a_stage, pass, a_chain);
			NoteNewVoice(hr, a_out, false);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE HookInitialize(IXAudio2* a_this, UINT32 a_flags, UINT32 a_processor)
		{
			HRESULT hr = g_origInitialize(a_this, a_flags, a_processor);
			if (t_inside == 0 && SUCCEEDED(hr) && g_failNextInit.exchange(false))
			{
				hr = static_cast<HRESULT>(0x88960004);  // XAUDIO2_E_DEVICE_INVALID: the game releases the engine and leaves +0x50 null
				logger::warn("DevBench tool: this engine initialisation is failed on purpose, so the game is left with no audio engine");
			}
			if (t_inside == 0 && FAILED(hr) && g_inRebuild.load())
			{
				HoldEngine(a_this, "its Initialize failed inside a rebuild");
			}
			if (t_inside == 0)
			{
				const auto n = g_initializeCalls.fetch_add(1) + 1;
				logger::info("engine {} initialised (flags=0x{:X}): {} - call {}", Ptr(a_this), a_flags, Hr(hr), n);
			}
			return hr;
		}

		// ---- XAudio2 2.7's own deadlock on device removal ----
		// When the device an engine plays on disappears, two XAudio2 threads can both call LEAPCORE::CLeapSystem::OnCriticalError:
		// the audio session's disconnect callback, and the engine's graph (processing) thread, which found the device gone itself.
		// OnCriticalError takes the CLeapSystem critical section (this+0x88) and, when the caller is not the graph thread, calls
		// StopGraph while holding it - StopGraph sets the graph thread's stop event and waits, without a timeout, for that thread to
		// exit. The graph thread's call is the last thing it does before exiting, and it blocks on the same critical section: a
		// deadlock inside XAudio2. The game's audio thread then blocks in IXAudio2SourceVoice::GetState and the game stops
		// responding. Found from a Task Manager dump with Microsoft's public symbols (falsification episode 51); the unplug hangs
		// first blamed on this mod's DestroyVoice (episodes 46 and 48) were this same race.
		// The guard (XAudio2_7 9.29.1962, June 2010 - the build Skyrim installs - verified before patching): on the graph thread,
		// OnCriticalError takes the critical section with TryEnterCriticalSection and calls the original while holding it (the
		// section is recursive). If another thread holds it and has already recorded the error (this+0xB8), that thread is stopping
		// the graph and waiting for this one, so the call returns and the thread exits; the error is still reported by the other
		// thread. XAudio2's own logic is unchanged when the two paths do not collide.
		constexpr DWORD kXa27TimeStamp = 0x4C0643CC;
		constexpr DWORD kXa27ImageSize = 0x8B000;
		constexpr std::uintptr_t kXa27SlotRva = 0x224E8;       // ILeapCallback-side vtable slot holding CLeapSystem::OnCriticalError
		constexpr std::uintptr_t kXa27OnCriticalErrorRva = 0x2EB80;
		constexpr std::uintptr_t kLeapCritSec = 0x88;          // CCriticalSectionLock at +0x80, its CRITICAL_SECTION at +8
		constexpr std::uintptr_t kLeapError = 0xB8;            // first critical error (lock cmpxchg)
		constexpr std::uintptr_t kLeapGraph = 0xC8;            // graph manager; its thread id at +0x18

		using LeapOnCriticalErrorFn = void (*)(void*, HRESULT);
		LeapOnCriticalErrorFn g_origLeapOnCriticalError{ nullptr };
		std::atomic<std::uint32_t> g_leapCollisions{ 0 };
		std::string g_leapGuardResult{ "not installed" };

		DWORD LeapGraphThread(void* a_system)
		{
			__try
			{
				void* graph = *reinterpret_cast<void**>(static_cast<std::uint8_t*>(a_system) + kLeapGraph);
				return graph ? *reinterpret_cast<DWORD*>(static_cast<std::uint8_t*>(graph) + 0x18) : 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		void LeapOnCriticalErrorHook(void* a_system, HRESULT a_error)
		{
			const DWORD graphTid = a_system ? LeapGraphThread(a_system) : 0;
			if (graphTid != 0 && GetCurrentThreadId() == graphTid)
			{
				auto* cs = reinterpret_cast<CRITICAL_SECTION*>(static_cast<std::uint8_t*>(a_system) + kLeapCritSec);
				const auto* recorded = reinterpret_cast<const LONG*>(static_cast<std::uint8_t*>(a_system) + kLeapError);
				for (int i = 0; i < 2000; ++i)
				{
					if (TryEnterCriticalSection(cs))
					{
						g_origLeapOnCriticalError(a_system, a_error);
						LeaveCriticalSection(cs);
						return;
					}
					if (*recorded != 0)
					{
						const auto n = g_leapCollisions.fetch_add(1) + 1;
						logger::warn("XAudio2 deadlock avoided: its graph thread reported the lost device (0x{:08X}) while another XAudio2 thread "
									 "was already handling it (0x{:08X}) and waiting for the graph thread to stop; the graph thread now exits instead of "
									 "waiting for that thread ({} so far)",
							static_cast<std::uint32_t>(a_error), static_cast<std::uint32_t>(*recorded), n);
						return;
					}
					Sleep(1);
				}
			}
			g_origLeapOnCriticalError(a_system, a_error);
		}

		bool BytesMatch(std::uintptr_t a_addr, std::initializer_list<int> a_bytes)
		{
			__try
			{
				const auto* p = reinterpret_cast<const std::uint8_t*>(a_addr);
				std::size_t i = 0;
				for (const int b : a_bytes)
				{
					if (b >= 0 && p[i] != static_cast<std::uint8_t>(b)) { return false; }
					++i;
				}
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		void InstallLeapGuard(HMODULE a_module)
		{
			const auto base = reinterpret_cast<std::uintptr_t>(a_module);
			const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			if (nt->FileHeader.TimeDateStamp != kXa27TimeStamp || nt->OptionalHeader.SizeOfImage != kXa27ImageSize)
			{
				g_leapGuardResult = std::format("not installed: XAudio2_7.dll is not the June 2010 build it was written for (timestamp 0x{:08X}, image size 0x{:X})",
					nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
				logger::warn("XAudio2 deadlock guard {}", g_leapGuardResult);
				return;
			}
			const std::uintptr_t fn = base + kXa27OnCriticalErrorRva;
			const bool bytes =
				BytesMatch(fn, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0x80, 0x00, 0x00, 0x00 }) &&
				BytesMatch(fn + 0x29, { 0xF0, 0x0F, 0xB1, 0xAF, 0xB8, 0x00, 0x00, 0x00 }) &&           // lock cmpxchg [rdi+0B8h],ebp
				BytesMatch(fn + 0x3B, { 0x48, 0x8B, 0x87, 0xC8, 0x00, 0x00, 0x00, 0x8B, 0x58, 0x18 });  // mov rax,[rdi+0C8h]; mov ebx,[rax+18h]
			void** slot = reinterpret_cast<void**>(base + kXa27SlotRva);
			if (!bytes || static_cast<void*>(*slot) != reinterpret_cast<void*>(fn))
			{
				g_leapGuardResult = "not installed: CLeapSystem::OnCriticalError or its vtable slot did not match the expected code";
				logger::warn("XAudio2 deadlock guard {}", g_leapGuardResult);
				return;
			}
			DWORD old = 0;
			if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
			{
				g_leapGuardResult = std::format("not installed: the vtable slot could not be made writable (error {})", GetLastError());
				logger::warn("XAudio2 deadlock guard {}", g_leapGuardResult);
				return;
			}
			g_origLeapOnCriticalError = reinterpret_cast<LeapOnCriticalErrorFn>(*slot);
			*slot = reinterpret_cast<void*>(&LeapOnCriticalErrorHook);
			VirtualProtect(slot, sizeof(void*), old, &old);
			g_leapGuardResult = "installed (XAudio2_7 9.29.1962)";
			logger::info("XAudio2 deadlock guard installed: CLeapSystem::OnCriticalError on the graph thread no longer waits for a thread that waits for it");
		}

		// ---- StartEngine / StopEngine from other mods ----
		// Called on an engine AAOS keeps alive for another mod (pinned: that mod's hook was repaired, so its cached pointer
		// never moves on), the call is passed to the engine that is playing, so the mod keeps working - Better AltTab's
		// "stop the audio in the background" goes on muting the game after a switch. The game's own calls come from the audio
		// thread (its shutdown stops the old engine) and pass straight through.
		bool IsPinnedEngine(IXAudio2* a_engine)
		{
			std::scoped_lock l(g_pinLock);
			for (IUnknown* e : g_pinnedEngines) { if (static_cast<void*>(e) == static_cast<void*>(a_engine)) { return true; } }
			return false;
		}

		IXAudio2* PlayingEngineOtherThan(IXAudio2* a_engine)
		{
			if (g_inRebuild.load()) { return nullptr; }
			std::scoped_lock l(g_stateLock);
			return (g_state.engine && g_state.engine != a_engine) ? g_state.engine : nullptr;
		}

		void LogForwarded(bool a_start, IXAudio2* a_from, IXAudio2* a_to)
		{
			static std::atomic<int> last{ -1 };
			const int now = a_start ? 1 : 0;
			if (last.exchange(now) != now)
			{
				logger::info("another mod called {} on kept engine {}; passed to the playing engine {}", a_start ? "StartEngine" : "StopEngine", Ptr(a_from), Ptr(a_to));
			}
		}

		HRESULT STDMETHODCALLTYPE HookStartEngine(IXAudio2* a_this)
		{
			if (FromOtherThread())
			{
				g_otherModEngineState = 1;
				if (IsPinnedEngine(a_this))
				{
					std::scoped_lock l(g_pinLock);
					if (IXAudio2* live = PlayingEngineOtherThan(a_this))
					{
						LogForwarded(true, a_this, live);
						return g_origStartEngine(live);
					}
					return S_OK;
				}
			}
			return g_origStartEngine(a_this);
		}

		void STDMETHODCALLTYPE HookStopEngine(IXAudio2* a_this)
		{
			if (FromOtherThread())
			{
				g_otherModEngineState = 0;
				if (IsPinnedEngine(a_this))
				{
					std::scoped_lock l(g_pinLock);
					if (IXAudio2* live = PlayingEngineOtherThan(a_this))
					{
						LogForwarded(false, a_this, live);
						g_origStopEngine(live);
					}
					return;
				}
			}
			else if (GetCurrentThreadId() == g_audioTid.load()) { g_stoppedOnAudioThread = a_this; }  // the game's shutdown stopping its engine
			g_origStopEngine(a_this);
		}

		const char* OtherModEngineText()
		{
			switch (g_otherModEngineState.load())
			{
			case 0: return "stopped";
			case 1: return "started";
			default: return "none";
			}
		}

		HRESULT STDMETHODCALLTYPE HookGetDeviceCount(IXAudio2* a_this, UINT32* a_count)
		{
			const HRESULT hr = g_origDeviceCount(a_this, a_count);
			if (t_inside == 0 && g_deviceCountCalls.fetch_add(1) < 8)
			{
				logger::info("engine {} asked for its device count: {} device(s) ({})", Ptr(a_this), a_count ? *a_count : 0u, Hr(hr));
			}
			return hr;
		}

		HRESULT STDMETHODCALLTYPE HookCreateMastering(IXAudio2* a_this, IXAudio2Voice** a_out, UINT32 a_channels, UINT32 a_rate, UINT32 a_flags, UINT32 a_index, void* a_chain)
		{
			// Only the game's own call is managed: it passes &BSXAudio2Audio::masteringVoice (+0x58) as the out pointer.
			void* object = a_out ? static_cast<void*>(reinterpret_cast<std::uint8_t*>(a_out) - kAudioMasterOff) : nullptr;
			if (t_inside > 0 || !IsGameAudioObject(object))
			{
				std::unique_lock<std::recursive_mutex> pin(g_pinLock, std::defer_lock);
				if (FromOtherThread() && RefuseRetired(pin, a_this, _ReturnAddress(), "CreateMasteringVoice"))
				{
					if (a_out) { *a_out = nullptr; }
					return kXAudio2InvalidCall;
				}
				const HRESULT hr = g_origMaster(a_this, a_out, a_channels, a_rate, a_flags, a_index, a_chain);
				NoteNewVoice(hr, a_out, true);
				return hr;
			}

			const auto devices = ListXaDevices(a_this);
			logger::debug("the game creates its mastering voice: channels={} rate={} device index={}; XAudio2 lists {} device(s)", a_channels, a_rate, a_index, devices.size());
			for (const auto& d : devices) { logger::debug("  [{}] \"{}\" role=0x{:X} id={}", d.index, d.name, d.role, d.id); }

			std::string target;
			{
				std::scoped_lock l(g_swapLock);
				target = g_swapTargetId;
			}
			UINT32 pick = a_index;
			std::string why = "the game's choice (the Windows default device)";
			if (settings::general::enabled)
			{
				const Device* chosen = nullptr;
				if (!target.empty())
				{
					for (const auto& d : devices) { if (d.id == target) { chosen = &d; } }
					if (chosen) { why = "the switch target"; }
				}
				if (!chosen)
				{
					const std::string pref = Lower(Trim(settings::GetPreferredDevice()));
					if (!pref.empty())
					{
						for (const auto& d : devices) { if (!chosen && (d.id == pref || Lower(d.name).find(pref) != std::string::npos)) { chosen = &d; } }
						if (chosen) { why = "the preferred device"; }
					}
				}
				if (chosen) { pick = chosen->index; }
			}

			HRESULT hr = g_origMaster(a_this, a_out, a_channels, a_rate, a_flags, pick, a_chain);
			if (FAILED(hr) && pick != a_index)
			{
				logger::warn("device index {} refused a mastering voice ({}); using the game's choice", pick, Hr(hr));
				pick = a_index;
				why = "the game's choice (the chosen device refused)";
				hr = g_origMaster(a_this, a_out, a_channels, a_rate, a_flags, pick, a_chain);
			}
			if (FAILED(hr) || !*a_out)
			{
				logger::error("the game's mastering voice could not be created ({}): no usable output device", Hr(hr));
				std::scoped_lock l(g_stateLock);
				g_state.audio = object;
				g_state.engine = a_this;
				g_state.master = nullptr;
				g_state.deviceId.clear();
				g_state.deviceName.clear();
				return hr;
			}

			NoteNewVoice(hr, a_out, true);
			const HRESULT cb = a_this->RegisterForCallbacks(&g_callback);
			g_critical = false;
			std::string name, id;
			for (const auto& d : devices)
			{
				if (d.index == pick)
				{
					name = d.name;
					id = d.id;
				}
			}
			{
				std::scoped_lock l(g_stateLock);
				g_state.audio = object;
				g_state.engine = a_this;
				g_state.master = *a_out;
				g_state.deviceId = id;
				g_state.deviceName = name;
				g_state.channels = a_channels;
				g_state.rate = a_rate;
			}
			logger::info("the game's output is on [{}] \"{}\" ({}); engine {}, mastering voice {}, device-loss callback {}", pick, name, why, Ptr(a_this), Ptr(*a_out), Hr(cb));
			return hr;
		}

		// ---- controller rumble from sound (1.0.7) ----
		// Skyrim drives the controller's motors from sound as well as from timed shakes: a sound whose descriptor has a rumble
		// send and whose output model allows rumble is also sent to one of two "rumble mixers" - a submix voice carrying a
		// level-meter effect, made through BSXAudio2Audio vfunc 8 (SE 66712) and kept in the output-mixer table (list A). The
		// game's rumble module makes the pair ONCE, at startup (SE 32312 / AE 33056): it stores the two slot indices and,
		// through vfunc 10 (SE 66714), a raw pointer to each mixer's measured level (effect object +0x34). Every frame
		// (SE 32314) it copies those two levels into its two continuous motor entries, which Rumble::Update (SE 67223) sends
		// to XInputSetState together with the timed rumbles. The game's audio shutdown destroys both voices and deletes both
		// effect objects, its init never makes them again, and the switch empties the table - so after a switch, before
		// 1.0.7, every rumble send was dropped as an empty output and the module read its two levels from freed memory: the
		// controller stopped vibrating for everything sound-driven until the game was restarted (Nexus: SHD156, 2026-09-19;
		// Burugromalog, 2026-10-15). Found by disassembling the three runtimes (falsification episode 57).
		//
		// The switch now does around its rebuild what the game does around its own audio: before the shutdown, the game's
		// release (SE 32313 / AE 33057 - what it calls before shutting audio down at exit) hands both mixers back and stops
		// the module reading them, and the game's "sound rumble off" (32316 / 33060) zeroes both motor entries, so a motor
		// that was running cannot stay on while the rebuild runs or if it fails; the module's on/off state (off while the
		// game is paused or in the background) is put back as it was (32315 / 33059). After a successful init the two mixers
		// are made again through the same vfuncs 8 and 10, into the same globals, in the startup function's order, and the
		// module reads them again. Its two motor entries belong to the input side (Rumble), not to the audio engine, so they
		// are kept: the startup function's two AddContinuous calls are the only part of it not repeated. No input device is
		// touched. Every address is checked at load against the startup function's own code (Install), and anything that
		// does not match leaves rumble exactly as the game has it.
		struct RumbleAddresses
		{
			std::uintptr_t create{ 0 };       // SE 32312 / AE 33056: the startup function (decoded at load, never called)
			std::uintptr_t release{ 0 };      // SE 32313 / AE 33057
			std::uintptr_t enable{ 0 };       // SE 32315 / AE 33059: the module reads the levels (flag B = 1)
			std::uintptr_t disable{ 0 };      // SE 32316 / AE 33060: both motor entries to 0, flag B = 0
			std::uintptr_t audioGlobal{ 0 };  // SE 523573 / AE 410109: the BSXAudio2Audio* the module uses
			std::uintptr_t slot[2]{};         // SE 508477, 508478 / AE 380154, 380155: mixer slot indices (uint32)
			std::uintptr_t level[2]{};        // SE 516452, 516453 / AE 402632, 402633: float* to each mixer's level
			std::uintptr_t registered{ 0 };   // SE 516450 / AE 402630: flag A, the mixers exist
			std::uintptr_t processing{ 0 };   // SE 516451 / AE 402631: flag B, the levels are read each frame
		};
		RumbleAddresses g_rumble;
		bool g_rumbleReady = false;                       // written once in Install
		std::string g_rumbleInstall{ "not run" };         // written once in Install
		std::atomic<bool> g_rumblePending{ false };       // released by a switch and not made again yet
		std::atomic<std::uint32_t> g_rumbleReleases{ 0 };
		std::atomic<std::uint32_t> g_rumbleRestores{ 0 };
		std::atomic<std::uint32_t> g_rumbleOldSlot[2]{};  // the slots the mixers had when they were released
		std::mutex g_rumbleTextLock;
		std::string g_rumbleLast{ "no switch yet" };      // guarded by g_rumbleTextLock

		void SetRumbleText(std::string a_text)
		{
			std::scoped_lock l(g_rumbleTextLock);
			g_rumbleLast = std::move(a_text);
		}

		std::string RumbleText()
		{
			std::scoped_lock l(g_rumbleTextLock);
			return g_rumbleLast;
		}

		// Rip-relative targets found in a function's first bytes. POD only (SEH).
		struct RipTargets
		{
			std::uintptr_t storeEax[4]{};   // 89 05 d32        mov dword ptr [rip+d], eax
			int storeEaxCount{ 0 };
			std::uintptr_t leaRdx[4]{};     // 48 8D 15 d32     lea rdx, [rip+d]
			int leaRdxCount{ 0 };
			std::uintptr_t setByte1[4]{};   // C6 05 d32 01     mov byte ptr [rip+d], 1
			int setByte1Count{ 0 };
			std::uintptr_t setByte0[4]{};   // C6 05 d32 00     mov byte ptr [rip+d], 0
			int setByte0Count{ 0 };
			std::uintptr_t cmpByte0[4]{};   // 80 3D d32 00     cmp byte ptr [rip+d], 0
			int cmpByte0Count{ 0 };
			bool callRdx40{ false };        // FF 52 40         call [rdx+0x40] (vfunc 8)
			bool callRax50{ false };        // FF 50 50         call [rax+0x50] (vfunc 10)
		};

		// Scans a_len bytes from a_fn; stops early once a_stopAfterSet1 "mov byte [rip+d], 1" were seen (0: never).
		// Returns false when reading faulted.
		bool ScanRipTargets(std::uintptr_t a_fn, std::size_t a_len, int a_stopAfterSet1, RipTargets* a_out)
		{
			__try
			{
				const auto* p = reinterpret_cast<const std::uint8_t*>(a_fn);
				for (std::size_t i = 0; i + 8 <= a_len; ++i)
				{
					std::int32_t d = 0;
					if (p[i] == 0x89 && p[i + 1] == 0x05)
					{
						std::memcpy(&d, p + i + 2, 4);
						if (a_out->storeEaxCount < 4) { a_out->storeEax[a_out->storeEaxCount++] = a_fn + i + 6 + static_cast<std::intptr_t>(d); }
					}
					else if (p[i] == 0x48 && p[i + 1] == 0x8D && p[i + 2] == 0x15)
					{
						std::memcpy(&d, p + i + 3, 4);
						if (a_out->leaRdxCount < 4) { a_out->leaRdx[a_out->leaRdxCount++] = a_fn + i + 7 + static_cast<std::intptr_t>(d); }
					}
					else if (p[i] == 0xC6 && p[i + 1] == 0x05 && (p[i + 6] == 0 || p[i + 6] == 1))
					{
						std::memcpy(&d, p + i + 2, 4);
						const std::uintptr_t t = a_fn + i + 7 + static_cast<std::intptr_t>(d);
						if (p[i + 6] == 1 && a_out->setByte1Count < 4) { a_out->setByte1[a_out->setByte1Count++] = t; }
						if (p[i + 6] == 0 && a_out->setByte0Count < 4) { a_out->setByte0[a_out->setByte0Count++] = t; }
					}
					else if (p[i] == 0x80 && p[i + 1] == 0x3D && p[i + 6] == 0)
					{
						std::memcpy(&d, p + i + 2, 4);
						if (a_out->cmpByte0Count < 4) { a_out->cmpByte0[a_out->cmpByte0Count++] = a_fn + i + 7 + static_cast<std::intptr_t>(d); }
					}
					if (p[i] == 0xFF && p[i + 1] == 0x52 && p[i + 2] == 0x40) { a_out->callRdx40 = true; }
					if (p[i] == 0xFF && p[i + 1] == 0x50 && p[i + 2] == 0x50) { a_out->callRax50 = true; }
					if (a_stopAfterSet1 > 0 && a_out->setByte1Count >= a_stopAfterSet1) { break; }
				}
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		std::uint8_t ReadByteSafe(std::uintptr_t a_addr)
		{
			__try { return *reinterpret_cast<volatile std::uint8_t*>(a_addr); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0xFF; }
		}

		void WriteByteSafe(std::uintptr_t a_addr, std::uint8_t a_value)
		{
			__try { *reinterpret_cast<volatile std::uint8_t*>(a_addr) = a_value; }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}

		std::uint32_t ReadU32Safe(std::uintptr_t a_addr)
		{
			__try { return *reinterpret_cast<volatile std::uint32_t*>(a_addr); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0xFFFFFFFFu; }
		}

		bool CallGameVoid(std::uintptr_t a_fn, SehInfo* a_seh)
		{
			__try
			{
				reinterpret_cast<void (*)()>(a_fn)();
				return true;
			}
			__except (FillSeh(GetExceptionInformation(), a_seh)) { return false; }
		}

		// The startup function's mixer half, through the audio object's own vfuncs 8 (make a mixer -> slot) and 10 (pointer
		// to a slot's level, written to the out pointer), into the module's own globals, in its order. False on a fault.
		bool MakeRumbleMixers(void* a_audio, std::uint32_t* a_slots, SehInfo* a_seh)
		{
			__try
			{
				void** vtbl = *reinterpret_cast<void***>(a_audio);
				auto make = reinterpret_cast<std::uint32_t (*)(void*)>(vtbl[8]);
				auto levelOf = reinterpret_cast<void* (*)(void*, void*, std::uint32_t)>(vtbl[10]);
				a_slots[0] = make(a_audio);
				*reinterpret_cast<volatile std::uint32_t*>(g_rumble.slot[0]) = a_slots[0];
				a_slots[1] = make(a_audio);
				*reinterpret_cast<volatile std::uint32_t*>(g_rumble.slot[1]) = a_slots[1];
				levelOf(a_audio, reinterpret_cast<void*>(g_rumble.level[0]), a_slots[0]);
				levelOf(a_audio, reinterpret_cast<void*>(g_rumble.level[1]), a_slots[1]);
				return true;
			}
			__except (FillSeh(GetExceptionInformation(), a_seh)) { return false; }
		}

		// List A slot a_slot: its effect object and voice. False when the slot is empty, out of range or unreadable.
		bool MixerSlot(std::uint32_t a_slot, void** a_effect, void** a_voice)
		{
			*a_effect = nullptr;
			*a_voice = nullptr;
			__try
			{
				auto* head = reinterpret_cast<std::uint8_t*>(g_addr.voiceListA);
				const std::int32_t flags = *reinterpret_cast<std::int32_t*>(head);
				const std::uint32_t count = *reinterpret_cast<std::uint32_t*>(head + kVoiceListCount);
				auto* data = flags < 0 ? head + 8 : *reinterpret_cast<std::uint8_t**>(head + 8);
				if (!data || a_slot >= count || count > 0x4000) { return false; }
				*a_effect = *reinterpret_cast<void**>(data + static_cast<std::size_t>(a_slot) * 0x10);
				*a_voice = *reinterpret_cast<void**>(data + static_cast<std::size_t>(a_slot) * 0x10 + 8);
				return *a_effect && *a_voice;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		float ReadLevelSafe(void* a_level)
		{
			if (!a_level) { return -1.0f; }
			__try { return *static_cast<volatile float*>(a_level); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return -1.0f; }
		}

		// Install: resolve the module's functions and globals, and accept them only when the startup, release, on and off
		// functions' own code names exactly those globals (rule 30: ask the code, do not infer it from an ID table).
		void InstallRumble()
		{
			g_rumble.create = REL::RelocationID(32312, 33056).address();
			g_rumble.release = REL::RelocationID(32313, 33057).address();
			g_rumble.enable = REL::RelocationID(32315, 33059).address();
			g_rumble.disable = REL::RelocationID(32316, 33060).address();
			g_rumble.audioGlobal = REL::RelocationID(523573, 410109).address();
			g_rumble.slot[0] = REL::RelocationID(508477, 380154).address();
			g_rumble.slot[1] = REL::RelocationID(508478, 380155).address();
			g_rumble.level[0] = REL::RelocationID(516452, 402632).address();
			g_rumble.level[1] = REL::RelocationID(516453, 402633).address();
			g_rumble.registered = REL::RelocationID(516450, 402630).address();
			g_rumble.processing = REL::RelocationID(516451, 402631).address();

			RipTargets create{}, release{}, enable{}, disable{};
			const bool read = ScanRipTargets(g_rumble.create, 0x100, 2, &create) && ScanRipTargets(g_rumble.release, 0x10, 0, &release) &&
							  ScanRipTargets(g_rumble.enable, 0x10, 1, &enable) && ScanRipTargets(g_rumble.disable, 0x100, 0, &disable);
			const auto base = REL::Module::get().base();
			std::string mismatch;
			auto expect = [&](bool a_ok, const char* a_what) {
				if (!a_ok) { mismatch += mismatch.empty() ? a_what : std::string(", ") + a_what; }
			};
			expect(read, "the code could not be read");
			expect(create.storeEaxCount >= 2 && create.storeEax[0] == g_rumble.slot[0] && create.storeEax[1] == g_rumble.slot[1], "mixer slot globals");
			expect(create.leaRdxCount >= 2 && create.leaRdx[0] == g_rumble.level[0] && create.leaRdx[1] == g_rumble.level[1], "mixer level pointers");
			expect(create.setByte1Count >= 2 && create.setByte1[0] == g_rumble.registered && create.setByte1[1] == g_rumble.processing, "module flags");
			expect(create.callRdx40 && create.callRax50, "vfunc 8 / vfunc 10 calls");
			expect(release.cmpByte0Count >= 1 && release.cmpByte0[0] == g_rumble.registered, "release checks the mixers flag");
			expect(enable.setByte1Count >= 1 && enable.setByte1[0] == g_rumble.processing, "on sets the module flag");
			bool offClears = false;
			for (int i = 0; i < disable.setByte0Count; ++i) { offClears = offClears || disable.setByte0[i] == g_rumble.processing; }
			expect(offClears, "off clears the module flag");

			if (!mismatch.empty())
			{
				g_rumbleInstall = std::format("not active: the game's rumble module did not match ({}); controller rumble from sound stops after a switch, as before 1.0.7", mismatch);
				logger::warn("rumble: {}", g_rumbleInstall);
				return;
			}
			g_rumbleReady = true;
			g_rumbleInstall = std::format("active: rumble mixers in slots at +0x{:X}/+0x{:X}, levels at +0x{:X}/+0x{:X}, flags +0x{:X}/+0x{:X}; made again after every switch",
				g_rumble.slot[0] - base, g_rumble.slot[1] - base, g_rumble.level[0] - base, g_rumble.level[1] - base, g_rumble.registered - base, g_rumble.processing - base);
			logger::info("rumble: {}", g_rumbleInstall);
		}

		// Audio thread, before the game's shutdown in a switch.
		void ReleaseRumbleMixers(void* a_audio)
		{
			if (!g_rumbleReady) { return; }
			const std::uint8_t registered = ReadByteSafe(g_rumble.registered);
			if (registered != 1)
			{
				logger::debug("rumble: the game has no rumble mixers to hand back (flag {}; {} from an earlier switch)", registered, g_rumblePending.load() ? "still to be made again" : "none pending");
				return;
			}
			void* moduleAudio = ReadPtr(reinterpret_cast<void*>(g_rumble.audioGlobal), 0);
			if (moduleAudio != a_audio)
			{
				logger::warn("rumble: the rumble module's audio object {} is not the one being rebuilt ({}); its mixers are left alone", Ptr(moduleAudio), Ptr(a_audio));
				return;
			}
			const std::uint8_t processing = ReadByteSafe(g_rumble.processing);
			g_rumbleOldSlot[0] = ReadU32Safe(g_rumble.slot[0]);
			g_rumbleOldSlot[1] = ReadU32Safe(g_rumble.slot[1]);
			SehInfo seh{};
			if (!CallGameVoid(g_rumble.release, &seh))
			{
				LogFault("rumble release", seh);
				SetRumbleText("the game's rumble release faulted before the switch; rumble from sound may stop until restart");
				return;
			}
			g_rumblePending = true;
			++g_rumbleReleases;
			bool zeroed = CallGameVoid(g_rumble.disable, &seh);
			if (!zeroed) { LogFault("rumble off", seh); }
			if (processing == 1)
			{
				seh = {};
				if (!CallGameVoid(g_rumble.enable, &seh))
				{
					LogFault("rumble on", seh);
					WriteByteSafe(g_rumble.processing, 1);
				}
			}
			logger::debug("rumble: mixers in slots {}/{} handed back to the game before its shutdown; motors {}; module {}", g_rumbleOldSlot[0].load(), g_rumbleOldSlot[1].load(),
				zeroed ? "zeroed" : "NOT zeroed (fault)", processing == 1 ? "on" : "off (game paused or in the background)");
		}

		// Audio thread, after a successful init in a switch and before the surviving sounds get their voices back (so their
		// rumble sends find the mixers).
		void RestoreRumbleMixers(void* a_audio)
		{
			if (!g_rumbleReady || !g_rumblePending.load()) { return; }
			void* moduleAudio = ReadPtr(reinterpret_cast<void*>(g_rumble.audioGlobal), 0);
			if (moduleAudio != a_audio)
			{
				logger::warn("rumble: the rumble module's audio object {} is not the rebuilt one ({}); its mixers are not made again", Ptr(moduleAudio), Ptr(a_audio));
				SetRumbleText("not made again: the rumble module uses another audio object");
				return;
			}
			if (ReadByteSafe(g_rumble.registered) == 1)
			{
				g_rumblePending = false;
				logger::info("rumble: the game already made its rumble mixers again; nothing to do");
				return;
			}
			std::uint32_t slots[2]{ 0xFFFFFFFFu, 0xFFFFFFFFu };
			SehInfo seh{};
			if (!MakeRumbleMixers(a_audio, slots, &seh))
			{
				LogFault("rumble mixers", seh);
				SetRumbleText("making the rumble mixers again faulted; rumble from sound stays off until restart");
				g_rumblePending = false;
				return;
			}
			std::atomic_thread_fence(std::memory_order_release);
			WriteByteSafe(g_rumble.registered, 1);
			g_rumblePending = false;
			++g_rumbleRestores;
			void* effect[2]{};
			void* voice[2]{};
			bool live[2]{};
			void* level[2]{};
			for (int i = 0; i < 2; ++i)
			{
				live[i] = MixerSlot(slots[i], &effect[i], &voice[i]);
				level[i] = ReadPtr(reinterpret_cast<void*>(g_rumble.level[i]), 0);
				live[i] = live[i] && level[i] == static_cast<std::uint8_t*>(effect[i]) + 0x34;
			}
			const std::string text = std::format("rumble mixers made again in slots {}/{} (were {}/{}): {}, {}", slots[0], slots[1], g_rumbleOldSlot[0].load(), g_rumbleOldSlot[1].load(),
				live[0] ? "first live" : "first NOT live", live[1] ? "second live" : "second NOT live");
			SetRumbleText(text);
			if (live[0] && live[1]) { logger::info("rumble: {}", text); }
			else { logger::warn("rumble: {} (a slot index of 0xFFFFFFFF means the game could not make that mixer; that motor gets no sound rumble)", text); }
		}

		std::string RumbleJson()
		{
			if (!g_rumbleReady)
			{
				return std::format(R"("rumble":{{"active":false,"install":"{}"}})", EscapeJson(g_rumbleInstall));
			}
			std::uint32_t slots[2]{ ReadU32Safe(g_rumble.slot[0]), ReadU32Safe(g_rumble.slot[1]) };
			bool live[2]{};
			float levels[2]{ -1.0f, -1.0f };
			std::string pointers[2];
			for (int i = 0; i < 2; ++i)
			{
				void* effect = nullptr;
				void* voice = nullptr;
				void* level = ReadPtr(reinterpret_cast<void*>(g_rumble.level[i]), 0);
				live[i] = MixerSlot(slots[i], &effect, &voice) && level == static_cast<std::uint8_t*>(effect) + 0x34;
				levels[i] = live[i] ? ReadLevelSafe(level) : -1.0f;
				pointers[i] = Ptr(level);
			}
			return std::format(
				R"("rumble":{{"active":true,"install":"{}","mixersFlag":{},"moduleOn":{},"pending":{},"releases":{},"restores":{},"slots":[{},{}],"levelPointers":["{}","{}"],"live":[{},{}],"levels":[{:.4f},{:.4f}],"last":"{}"}})",
				EscapeJson(g_rumbleInstall), ReadByteSafe(g_rumble.registered), ReadByteSafe(g_rumble.processing), g_rumblePending.load() ? "true" : "false", g_rumbleReleases.load(),
				g_rumbleRestores.load(), slots[0], slots[1], pointers[0], pointers[1], live[0] ? "true" : "false", live[1] ? "true" : "false", levels[0], levels[1],
				EscapeJson(RumbleText()));
		}

		// ---- what the game sends to the controller's motors (1.0.7 observability, rule 31) ----
		// XInput has no read-back, so the proof that rumble reaches the pad is taken where the game sends it: the game's own
		// XInputSetState import (XINPUT1_3.dll, the DLL the game links; this mod links no XInput DLL) is pointed at a recorder
		// that passes every call on unchanged and keeps the motor values, the result and the time. Steam Input's controller
		// sits behind that call (it answers it in-process), so "result 0" means slot 0 has a pad. A burst is a run of
		// non-zero sends; it ends after 200 ms of zero sends. Each burst records its peak motors and the peak level of the
		// two rumble mixers while it ran (> 0 = rumble from sound, the kind a switch broke before 1.0.7; 0 = timed rumble).
		struct PadVibration
		{
			std::uint16_t left;
			std::uint16_t right;
		};
		using SetStateFn = DWORD(WINAPI*)(DWORD, PadVibration*);
		SetStateFn g_origSetState = nullptr;
		std::uintptr_t g_setStateSlot = 0;
		std::string g_padInstall{ "not run" };  // written once in Install
		std::atomic<std::uint64_t> g_padCalls{ 0 };
		std::atomic<std::uint64_t> g_padNonZero{ 0 };
		std::atomic<std::uint32_t> g_padLast{ 0 };              // left << 16 | right
		std::atomic<std::uint32_t> g_padLastResult{ 0xFFFFFFFF };
		std::atomic<std::uint32_t> g_padLastUser{ 0xFFFFFFFF };
		std::atomic<std::int64_t> g_padLastNonZeroMs{ 0 };
		std::atomic<bool> g_padFirstLogged{ false };

		struct PadBurst
		{
			std::int64_t startMs{ 0 };
			std::int64_t endMs{ 0 };     // 0 while it runs
			std::uint16_t peakLeft{ 0 };
			std::uint16_t peakRight{ 0 };
			float peakSound{ 0.0f };     // the higher mixer level seen during the burst
			std::uint32_t sends{ 0 };
			std::uint32_t switchesBefore{ 0 };  // rumble mixer restores done when it started
			DWORD result{ 0 };
		};
		struct PadSince
		{
			std::uint64_t sends{ 0 };
			std::uint64_t nonZero{ 0 };
			std::uint16_t peakLeft{ 0 };
			std::uint16_t peakRight{ 0 };
			float peakSound{ 0.0f };
			std::uint32_t bursts{ 0 };
			std::uint32_t soundBursts{ 0 };
		};
		std::mutex g_padLock;                 // guards everything below
		PadBurst g_padOpen{};
		bool g_padOpenValid = false;
		std::vector<PadBurst> g_padBursts;    // the last 32 finished bursts
		std::uint64_t g_padBurstTotal = 0;
		PadSince g_padSinceSwitch{};
		PadSince g_padSinceMark{};
		std::string g_padMark{ "session start" };
		std::int64_t g_padMarkMs = 0;

		float SoundRumbleLevel()
		{
			if (!g_rumbleReady || g_rumblePending.load()) { return 0.0f; }
			float best = 0.0f;
			for (int i = 0; i < 2; ++i)
			{
				const float v = ReadLevelSafe(ReadPtr(reinterpret_cast<void*>(g_rumble.level[i]), 0));
				if (v > best) { best = v; }
			}
			return best;
		}

		void PadAdd(PadSince& a_s, bool a_nonZero, std::uint16_t a_l, std::uint16_t a_r, float a_sound)
		{
			++a_s.sends;
			if (!a_nonZero) { return; }
			++a_s.nonZero;
			a_s.peakLeft = (std::max)(a_s.peakLeft, a_l);
			a_s.peakRight = (std::max)(a_s.peakRight, a_r);
			a_s.peakSound = (std::max)(a_s.peakSound, a_sound);
		}

		void PadCloseBurst(std::int64_t a_now)  // g_padLock held
		{
			g_padOpen.endMs = a_now;
			const bool sound = g_padOpen.peakSound > 0.0f;
			++g_padSinceSwitch.bursts;
			++g_padSinceMark.bursts;
			if (sound)
			{
				++g_padSinceSwitch.soundBursts;
				++g_padSinceMark.soundBursts;
			}
			++g_padBurstTotal;
			if (g_padBursts.size() >= 32) { g_padBursts.erase(g_padBursts.begin()); }
			g_padBursts.push_back(g_padOpen);
			if (g_padBurstTotal <= 500)
			{
				logger::info("controller rumble: burst {} ended - {} ms, {} send(s), peak motors {}/{} (of 65535), sound rumble level peak {:.4f} ({}), {} switch(es) before it, XInputSetState result {}",
					g_padBurstTotal, g_padOpen.endMs - g_padOpen.startMs, g_padOpen.sends, g_padOpen.peakLeft, g_padOpen.peakRight, g_padOpen.peakSound,
					sound ? "from sound" : "timed", g_padOpen.switchesBefore, g_padOpen.result);
				if (g_padBurstTotal == 500) { logger::info("controller rumble: 500 bursts logged; later ones are counted in DevBench aaos.control only"); }
			}
			g_padOpenValid = false;
		}

		void ReadVibrationSafe(const PadVibration* a_vib, std::uint16_t* a_l, std::uint16_t* a_r)  // POD only (SEH)
		{
			__try
			{
				if (a_vib)
				{
					*a_l = a_vib->left;
					*a_r = a_vib->right;
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
		}

		DWORD WINAPI HookSetState(DWORD a_user, PadVibration* a_vib)
		{
			const DWORD result = g_origSetState ? g_origSetState(a_user, a_vib) : ERROR_DEVICE_NOT_CONNECTED;
			std::uint16_t l = 0;
			std::uint16_t r = 0;
			ReadVibrationSafe(a_vib, &l, &r);
			++g_padCalls;
			g_padLast = (static_cast<std::uint32_t>(l) << 16) | r;
			g_padLastResult = result;
			g_padLastUser = a_user;
			if (!g_padFirstLogged.exchange(true))
			{
				logger::info("controller rumble: the game's first XInputSetState call - user {}, result {} ({})", a_user, result,
					result == 0 ? "a pad is on that slot" : result == ERROR_DEVICE_NOT_CONNECTED ? "no pad on that slot" : "error");
			}
			const bool nonZero = l || r;
			const std::int64_t now = NowMs();
			const float sound = nonZero ? SoundRumbleLevel() : 0.0f;
			if (nonZero)
			{
				++g_padNonZero;
				g_padLastNonZeroMs = now;
			}
			std::scoped_lock lock(g_padLock);
			PadAdd(g_padSinceSwitch, nonZero, l, r, sound);
			PadAdd(g_padSinceMark, nonZero, l, r, sound);
			if (nonZero)
			{
				if (!g_padOpenValid)
				{
					g_padOpen = PadBurst{};
					g_padOpen.startMs = now;
					g_padOpen.switchesBefore = g_rumbleRestores.load();
					g_padOpenValid = true;
				}
				++g_padOpen.sends;
				g_padOpen.peakLeft = (std::max)(g_padOpen.peakLeft, l);
				g_padOpen.peakRight = (std::max)(g_padOpen.peakRight, r);
				g_padOpen.peakSound = (std::max)(g_padOpen.peakSound, sound);
				g_padOpen.result = result;
			}
			else if (g_padOpenValid && now - g_padLastNonZeroMs.load() >= 200)
			{
				PadCloseBurst(now);
			}
			return result;
		}

		std::uintptr_t FindImportSlotOrdinal(const char* a_dll, std::uint16_t a_ordinal)
		{
			const std::uintptr_t base = REL::Module::get().base();
			__try
			{
				auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
				auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
				const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
				if (!dir.VirtualAddress) { return 0; }
				for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d)
				{
					if (_stricmp(reinterpret_cast<const char*>(base + d->Name), a_dll) != 0 || !d->OriginalFirstThunk) { continue; }
					auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
					auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
					for (; names->u1.AddressOfData; ++names, ++iat)
					{
						if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal) && IMAGE_ORDINAL64(names->u1.Ordinal) == a_ordinal) { return reinterpret_cast<std::uintptr_t>(iat); }
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return 0;
		}

		void InstallPadWatch()
		{
			std::uintptr_t slot = FindImportSlot("XINPUT1_3.dll", "XInputSetState");
			if (!slot) { slot = FindImportSlotOrdinal("XINPUT1_3.dll", 3); }  // ordinal 3 is XInputSetState
			if (!slot)
			{
				g_padInstall = "not active: the game's XInputSetState import (XINPUT1_3.dll) was not found; rumble sends are not recorded";
				logger::warn("controller rumble: {}", g_padInstall);
				return;
			}
			DWORD old = 0;
			if (!VirtualProtect(reinterpret_cast<void*>(slot), sizeof(void*), PAGE_READWRITE, &old))
			{
				g_padInstall = std::format("not active: the import slot could not be made writable (error {})", GetLastError());
				logger::warn("controller rumble: {}", g_padInstall);
				return;
			}
			g_origSetState = *reinterpret_cast<SetStateFn*>(slot);
			*reinterpret_cast<void**>(slot) = reinterpret_cast<void*>(&HookSetState);
			VirtualProtect(reinterpret_cast<void*>(slot), sizeof(void*), old, &old);
			g_setStateSlot = slot;
			g_padInstall = std::format("active: the game's XInputSetState import at +0x{:X} (was {}) records every motor value it sends", slot - REL::Module::get().base(), Ptr(reinterpret_cast<void*>(g_origSetState)));
			logger::info("controller rumble: {}", g_padInstall);
		}

		bool PadSlotIntact()
		{
			if (!g_setStateSlot) { return false; }
			return ReadPtr(reinterpret_cast<void*>(g_setStateSlot), 0) == reinterpret_cast<void*>(&HookSetState);
		}

		std::string PadSinceJson(const PadSince& a_s)
		{
			return std::format(R"({{"sends":{},"nonZero":{},"peakLeft":{},"peakRight":{},"peakSoundLevel":{:.4f},"bursts":{},"soundBursts":{}}})", a_s.sends, a_s.nonZero,
				a_s.peakLeft, a_s.peakRight, a_s.peakSound, a_s.bursts, a_s.soundBursts);
		}

		std::string PadBurstJson(const PadBurst& a_b, std::int64_t a_now)
		{
			return std::format(R"({{"agoMs":{},"durationMs":{},"sends":{},"peakLeft":{},"peakRight":{},"peakSoundLevel":{:.4f},"kind":"{}","switchesBefore":{},"result":{},"running":{}}})",
				a_now - a_b.startMs, (a_b.endMs ? a_b.endMs : a_now) - a_b.startMs, a_b.sends, a_b.peakLeft, a_b.peakRight, a_b.peakSound,
				a_b.peakSound > 0.0f ? "sound" : "timed", a_b.switchesBefore, a_b.result, a_b.endMs ? "false" : "true");
		}

		// a_bursts: how many of the latest finished bursts to include
		std::string PadJson(std::size_t a_bursts)
		{
			const std::int64_t now = NowMs();
			const std::uint32_t last = g_padLast.load();
			const std::int64_t lastNz = g_padLastNonZeroMs.load();
			std::scoped_lock lock(g_padLock);
			std::string bursts;
			if (g_padOpenValid) { bursts = PadBurstJson(g_padOpen, now); }
			const std::size_t n = (std::min)(a_bursts, g_padBursts.size());
			for (std::size_t i = 0; i < n; ++i)
			{
				if (!bursts.empty()) { bursts += ","; }
				bursts += PadBurstJson(g_padBursts[g_padBursts.size() - 1 - i], now);
			}
			return std::format(
				R"("pad":{{"install":"{}","slotIntact":{},"calls":{},"nonZeroSends":{},"lastLeft":{},"lastRight":{},"motorsOn":{},"lastResult":{},"lastUser":{},"msSinceNonZero":{},"burstsTotal":{},"sinceSwitch":{},"mark":"{}","sinceMarkMs":{},"sinceMark":{},"bursts":[{}]}})",
				EscapeJson(g_padInstall), PadSlotIntact() ? "true" : "false", g_padCalls.load(), g_padNonZero.load(), last >> 16, last & 0xFFFF, last ? "true" : "false",
				static_cast<std::int32_t>(g_padLastResult.load()), static_cast<std::int32_t>(g_padLastUser.load()), lastNz ? now - lastNz : -1, g_padBurstTotal,
				PadSinceJson(g_padSinceSwitch), EscapeJson(g_padMark), now - g_padMarkMs, PadSinceJson(g_padSinceMark), bursts);
		}

		// Audio thread, at the end of every successful switch: log what the motors were sent since the previous one.
		void PadNoteSwitch()
		{
			std::scoped_lock lock(g_padLock);
			logger::info("controller rumble since the previous switch: {} send(s), {} non-zero, peak motors {}/{}, sound rumble level peak {:.4f}, {} burst(s) ({} from sound); slot {}",
				g_padSinceSwitch.sends, g_padSinceSwitch.nonZero, g_padSinceSwitch.peakLeft, g_padSinceSwitch.peakRight, g_padSinceSwitch.peakSound, g_padSinceSwitch.bursts,
				g_padSinceSwitch.soundBursts, PadSlotIntact() ? "intact" : (g_setStateSlot ? "REPLACED by another module - sends are no longer recorded" : "not hooked"));
			g_padSinceSwitch = PadSince{};
		}

		// ---- the switch, on the game's audio thread ----
		void FinishSwap()
		{
			{
				std::scoped_lock l(g_swapLock);
				g_swapDone = true;
				g_swapTargetId.clear();
			}
			g_swapCv.notify_all();
		}

		void FailSwap(std::string a_text)
		{
			logger::error("{}", a_text);
			SetResult(std::move(a_text), true);
			FinishSwap();
		}

		bool StopEngineSafe(IXAudio2* a_engine)
		{
			__try
			{
				if (g_origStopEngine) { g_origStopEngine(a_engine); }
				else { a_engine->StopEngine(); }
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		bool UnregisterCallbackSafe(IXAudio2* a_engine)
		{
			__try
			{
				a_engine->UnregisterForCallbacks(&g_callback);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		// After the game's shutdown released a retired engine: it must not play again or report to AAOS. The game's shutdown
		// normally stops it (its StopEngine passes HookStopEngine on this thread, which notes the engine); if it did not, AAOS
		// stops it. The device-loss callback AAOS registered on it is removed, so a retired engine never requests a switch -
		// in 1.0.4 the engine was destroyed here, which removed both.
		void SettleRetiredEngine(IXAudio2* a_engine)
		{
			if (g_stoppedOnAudioThread.load() != a_engine)
			{
				const bool stopped = StopEngineSafe(a_engine);
				logger::info("the game's shutdown did not stop retired engine {}; {}", Ptr(a_engine), stopped ? "AAOS stopped it" : "stopping it faulted and was skipped");
			}
			if (!UnregisterCallbackSafe(a_engine)) { logger::warn("removing the device-loss callback from retired engine {} faulted and was skipped", Ptr(a_engine)); }
			logger::debug("retired engine {} is stopped and no longer reports to this mod", Ptr(a_engine));
		}

		void PerformSwap()
		{
			const auto start = std::chrono::steady_clock::now();
			g_swapStep = 1;
			void* audio = GameAudioObject();
			auto* mgr = RE::BSAudioManager::GetSingleton();
			if (!audio || !mgr)
			{
				FailSwap(std::format("switch skipped: the game's audio object {} or manager {} is not available", Ptr(audio), Ptr(mgr)));
				return;
			}
			std::string from;
			{
				std::scoped_lock l(g_stateLock);
				from = g_state.deviceName.empty() ? std::string("(no device)") : g_state.deviceName;
			}

			// 1. every live sound drops its source voice (destroyed while the engine still exists); the sound stays
			static void* sounds[2048];
			const int soundCount = SnapshotSounds(mgr, sounds, 2048);
			int detached = 0;
			for (int i = 0; i < soundCount; ++i)
			{
				if (void* voice = ReadPtr(sounds[i], kSoundVoiceOff))
				{
					DestroyVoiceSafe(voice);
					WritePtr(sounds[i], kSoundVoiceOff, nullptr);
					++detached;
				}
			}

			// 2. already-freed voices left in the game's own voice lists would crash its shutdown
			g_swapStep = 2;
			const int scrubbed = ScrubVoiceList(g_addr.voiceListA) + ScrubVoiceList(g_addr.voiceListB);

			// 2b. the controller's sound-rumble mixers go back to the game first, as at its own exit (1.0.7, see above)
			ReleaseRumbleMixers(audio);

			// 3. the game's own shutdown and init; init creates the mastering voice through our hook on the target
			SehInfo seh{};
			g_swapStep = 3;
			// The game's shutdown calls into its engine without a null check; after a rebuild that could not create one
			// there is nothing to shut down.
			std::unique_lock pinGuard(g_pinLock);
			const bool repaired = CheckEngineCreateCall();
			g_inRebuild = true;
			if (void* oldEngine = ReadPtr(audio, kAudioEngineOff))
			{
				// Retired before the shutdown starts, so a call from another thread already waiting for g_pinLock on this
				// engine is refused instead of keeping the shutdown waiting (see RefuseRetired).
				RetireEngine(static_cast<IUnknown*>(oldEngine), "the game's shutdown releases it");
				if (repaired) { PinEngine(static_cast<IUnknown*>(oldEngine)); }
				g_stoppedOnAudioThread = nullptr;
				CallGameSlot(audio, kSlotShutdown, &seh);
				if (!seh.code && IsRetired(oldEngine)) { SettleRetiredEngine(static_cast<IXAudio2*>(oldEngine)); }
			}
			else if (repaired)
			{
				std::vector<IUnknown*> held;
				for (const HeldEngine& h : g_heldEngines) { held.push_back(h.engine); }
				for (IUnknown* e : held) { PinEngine(e); }
			}
			else { logger::info("the game has no audio engine (an earlier rebuild could not create one); its shutdown is skipped"); }
			{
				std::scoped_lock l(g_stateLock);
				g_state.engine = nullptr;
				g_state.master = nullptr;
			}
			if (seh.code)
			{
				RemoveSounds(mgr, false);
				g_inRebuild = false;
				LogFault("shutdown", seh);
				FailSwap(std::format("switch failed: the game's audio shutdown faulted (0x{:08X} at {}); sounds were dropped", seh.code, FrameText(reinterpret_cast<DWORD64>(seh.at))));
				return;
			}
			std::uint32_t poolWas = 0;
			const int mixersCleared = ClearOutputMixers(g_addr.voiceListA, g_addr.voiceListB, &poolWas);
			g_dropLogged = false;
			g_staleLogged = false;
			g_swapStep = 4;
			const int initResult = CallGameSlot(audio, kSlotInit, &seh);
			g_inRebuild = false;
			pinGuard.unlock();
			if (seh.code)
			{
				RemoveSounds(mgr, false);
				LogFault("init", seh);
				FailSwap(std::format("switch failed: the game's audio init faulted (0x{:08X} at {}); sounds were dropped", seh.code, FrameText(reinterpret_cast<DWORD64>(seh.at))));
				return;
			}
			if (!ReadPtr(audio, kAudioEngineOff))
			{
				const int dropped = RemoveSounds(mgr, false);
				FailSwap(std::format("the game's audio init could not create an audio engine (was \"{}\"); {} sound(s) dropped; new sounds are skipped until a switch succeeds", from, dropped));
				return;
			}
			if (!ReadPtr(audio, kAudioMasterOff))
			{
				const int dropped = RemoveSounds(mgr, false);
				FailSwap(std::format("no device accepted the rebuilt audio (was \"{}\"); {} sound(s) dropped; waiting for a device", from, dropped));
				return;
			}

			ReleaseHeldEngines(static_cast<IUnknown*>(ReadPtr(audio, kAudioEngineOff)));
			if (g_otherModEngineState.load() == 0 && g_origStopEngine)
			{
				if (auto* rebuilt = static_cast<IXAudio2*>(ReadPtr(audio, kAudioEngineOff)))
				{
					g_origStopEngine(rebuilt);
					logger::info("the rebuilt engine is stopped as well: another mod had stopped the game's sound (the game is in the background)");
				}
			}
			// 3b. the controller's sound-rumble mixers on the new engine, before the sounds that send to them come back
			RestoreRumbleMixers(audio);
			PadNoteSwitch();
			g_swapStep = 5;
			// 4. the game's own per-sound voice setup rebuilds every surviving sound on the new engine
			int revived = 0;
			int failed = 0;
			for (int i = 0; i < soundCount; ++i)
			{
				if (ReadPtr(sounds[i], kSoundVoiceOff)) { ++revived; continue; }
				if (CallSetupSound(g_addr.setupSound, sounds[i]) && ReadPtr(sounds[i], kSoundVoiceOff)) { ++revived; }
				else { ++failed; }
			}
			const int removed = RemoveSounds(mgr, true);
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
			{
				std::scoped_lock l(g_stateLock);
				++g_state.switches;
				g_state.lastResult = std::format("switched \"{}\" -> \"{}\" in {} ms: {} sound(s) revived, {} failed, {} removed; {} voice(s) detached, {} stale list entr{} cleared, {} output mixer slot(s) and {} spare(s) emptied, init {}",
					from, g_state.deviceName, ms, revived, failed, removed, detached, scrubbed, scrubbed == 1 ? "y" : "ies", mixersCleared, poolWas, initResult);
				logger::info("{}", g_state.lastResult);
			}
			FinishSwap();
		}

		void HookProcessSounds(void* a_manager)
		{
			g_audioTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
			g_lastEnterMs.store(NowMs(), std::memory_order_relaxed);
			g_iterations.fetch_add(1, std::memory_order_relaxed);
			if (g_swapPending.exchange(false))
			{
				PerformSwap();
				g_swapStep = 0;
			}
			g_origProcessSounds(a_manager);
			g_lastExitMs.store(NowMs(), std::memory_order_relaxed);
		}

		bool PatchSlot(void** a_vtable, std::size_t a_slot, void* a_hook, void** a_original, const char* a_name)
		{
			void** entry = a_vtable + a_slot;
			if (*entry == a_hook) { return true; }
			DWORD old = 0;
			if (!VirtualProtect(entry, sizeof(void*), PAGE_READWRITE, &old))
			{
				logger::error("could not unprotect the vtable slot for {} (error {})", a_name, GetLastError());
				return false;
			}
			*a_original = *entry;
			*entry = a_hook;
			VirtualProtect(entry, sizeof(void*), old, &old);
			logger::info("hooked {} (vtable slot {}, original {})", a_name, a_slot, Ptr(*a_original));
			return true;
		}

		// ---- the game never builds a sound's voice on a missing engine ----
		// The game builds each new sound's source voice (SE 66708 / AE 67955) through BSXAudio2Audio+0x50 with no null check,
		// and its shutdown nulls that field while sound stays switched on (+0x40). When a rebuild's init cannot create an
		// engine (IXAudio2::Initialize failing while a device changes), the next sound crashed there - a Nexus report on AE
		// 1.6.1170, 67955+0x231 (falsification episode 47). Its one call, in the per-sound setup, gets no voice instead, which
		// the game already handles by dropping that sound, and a switch is requested at most every 5 s so audio comes back
		// once a device takes it.
		using BuildVoiceFn = void* (*)(void*, void*, void*, void*, std::uint8_t);
		BuildVoiceFn g_origBuildVoice = nullptr;

		void* HookBuildVoice(void* a_audio, void* a_desc, void* a_owner, void* a_extra, std::uint8_t a_flag)
		{
			if (a_audio && !ReadPtr(a_audio, kAudioEngineOff))
			{
				const auto n = g_nullEngineSkips.fetch_add(1) + 1;
				if (n == 1 || n % 500 == 0)
				{
					logger::warn("the game started a sound while it has no audio engine; the sound was skipped instead of crashing ({} so far)", n);
				}
				const std::int64_t now = NowMs();
				std::int64_t last = g_lastNullEngineResetMs.load();
				if (now - last >= 5000 && g_lastNullEngineResetMs.compare_exchange_strong(last, now))
				{
					RequestReset("the game has no audio engine", true, true);
				}
				return nullptr;
			}
			return g_origBuildVoice(a_audio, a_desc, a_owner, a_extra, a_flag);
		}

		void InstallVoiceGuard()
		{
			const auto* setup = reinterpret_cast<const std::uint8_t*>(g_addr.setupSound);
			std::uintptr_t site = 0;
			for (std::uintptr_t off = 0; off < 0x1A0 && !site; ++off)
			{
				if (setup[off] != 0xE8) { continue; }
				std::int32_t rel = 0;
				std::memcpy(&rel, setup + off + 1, sizeof(rel));
				if (g_addr.setupSound + off + 5 + static_cast<std::intptr_t>(rel) == g_addr.buildVoice) { site = g_addr.setupSound + off; }
			}
			if (!site)
			{
				g_voiceGuardResult = "the call that builds a sound's voice was not found in the per-sound setup; sounds are not guarded against a missing engine";
				logger::warn("{}", g_voiceGuardResult);
				return;
			}
			g_origBuildVoice = reinterpret_cast<BuildVoiceFn>(SKSE::GetTrampoline().write_call<5>(site, reinterpret_cast<std::uintptr_t>(&HookBuildVoice)));
			g_voiceGuardResult = std::format("guarded the per-sound setup's voice call at +0x{:X}", site - g_addr.setupSound);
			logger::info("{}", g_voiceGuardResult);
		}

		bool InstallThreadHook()
		{
			// Find the call to the per-pass sound processing inside the audio thread's run loop by its target, so the
			// instruction offset may differ between runtimes (+0x57 on 1.5.97, +0x58 on 1.7.104).
			const auto* loop = reinterpret_cast<const std::uint8_t*>(g_addr.threadLoop);
			std::uintptr_t site = 0;
			for (std::uintptr_t off = 0; off < 0x100 && !site; ++off)
			{
				if (loop[off] != 0xE8) { continue; }
				std::int32_t rel = 0;
				std::memcpy(&rel, loop + off + 1, sizeof(rel));
				if (g_addr.threadLoop + off + 5 + static_cast<std::intptr_t>(rel) == g_addr.processSounds) { site = g_addr.threadLoop + off; }
			}
			if (!site)
			{
				g_threadHookResult = "the call to the sound processing was not found in the audio thread loop; switching disabled";
				logger::error("{}", g_threadHookResult);
				return false;
			}
			// the trampoline is allocated once in SKSEPluginLoad (main.cpp), shared with the media keys hook
			auto& trampoline = SKSE::GetTrampoline();
			g_origProcessSounds = reinterpret_cast<ProcessSoundsFn>(trampoline.write_call<5>(site, reinterpret_cast<std::uintptr_t>(&HookProcessSounds)));
			g_threadHookResult = std::format("hooked the audio thread's sound-processing call at +0x{:X}", site - g_addr.threadLoop);
			logger::info("{}", g_threadHookResult);
			return g_origProcessSounds != nullptr;
		}

		// ---- diagnostics: stacks of the audio thread and of every thread inside the audio engine ----
		std::uint64_t ReadValueSafe(void* a_base, std::uintptr_t a_off, int a_size)
		{
			if (!a_base) { return ~0ull; }
			__try
			{
				const auto* p = static_cast<std::uint8_t*>(a_base) + a_off;
				if (a_size == 1) { return *p; }
				if (a_size == 4) { std::uint32_t v = 0; std::memcpy(&v, p, 4); return v; }
				std::uint64_t v = 0;
				std::memcpy(&v, p, 8);
				return v;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return ~0ull; }
		}

		struct StackFrames
		{
			DWORD64 pc[24];
			int count;
		};

		// The thread is suspended by the caller. No allocation and no logging here: the suspended thread may hold the
		// heap or the logger's lock.
		int WalkSuspended(HANDLE a_thread, StackFrames* a_out)
		{
			a_out->count = 0;
			CONTEXT ctx;
			std::memset(&ctx, 0, sizeof(ctx));
			ctx.ContextFlags = CONTEXT_FULL;
			if (!GetThreadContext(a_thread, &ctx)) { return -1; }
			__try
			{
				for (int i = 0; i < 24 && ctx.Rip; ++i)
				{
					a_out->pc[a_out->count++] = ctx.Rip;
					DWORD64 imageBase = 0;
					PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
					if (!fn)
					{
						ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
						ctx.Rsp += 8;
						continue;
					}
					PVOID handlerData = nullptr;
					DWORD64 establisher = 0;
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return a_out->count;
		}

		bool CaptureStack(DWORD a_tid, StackFrames& a_out)
		{
			a_out.count = 0;
			if (a_tid == 0 || a_tid == GetCurrentThreadId()) { return false; }
			HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, a_tid);
			if (!h) { return false; }
			bool ok = false;
			if (SuspendThread(h) != static_cast<DWORD>(-1))
			{
				ok = WalkSuspended(h, &a_out) > 0;
				ResumeThread(h);
			}
			CloseHandle(h);
			return ok;
		}

		std::string FrameText(DWORD64 a_pc)
		{
			HMODULE mod = nullptr;
			if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_pc), &mod) && mod)
			{
				wchar_t path[MAX_PATH]{};
				GetModuleFileNameW(mod, path, MAX_PATH);
				const wchar_t* base = path;
				for (const wchar_t* c = path; *c; ++c) { if (*c == L'\\' || *c == L'/') { base = c + 1; } }
				return std::format("{}+{:X}", Narrow(base), a_pc - reinterpret_cast<DWORD64>(mod));
			}
			return std::format("{:X}", a_pc);
		}

		std::string StackText(const StackFrames& a_frames, bool* a_inAudio = nullptr)
		{
			std::string out;
			bool audio = false;
			for (int i = 0; i < a_frames.count; ++i)
			{
				const std::string frame = FrameText(a_frames.pc[i]);
				const std::string low = Lower(frame);
				audio = audio || low.find("xaudio2") != std::string::npos || low.find("audioses") != std::string::npos || low.find("xapofx") != std::string::npos;
				if (!out.empty()) { out += " <- "; }
				out += frame;
			}
			if (a_inAudio) { *a_inAudio = audio; }
			return out;
		}

		void LogFault(const char* a_where, const SehInfo& a_seh)
		{
			StackFrames frames{};
			frames.count = a_seh.frameCount;
			for (int i = 0; i < a_seh.frameCount && i < 24; ++i) { frames.pc[i] = a_seh.frames[i]; }
			const char* kind = a_seh.accessKind == 1 ? "writing" : (a_seh.accessKind == 8 ? "executing" : "reading");
			logger::error("the game's audio {} faulted: 0x{:08X} at {} {} 0x{:X}; stack: {}", a_where, a_seh.code, FrameText(reinterpret_cast<DWORD64>(a_seh.at)), kind,
						  a_seh.accessTarget, StackText(frames));
		}

		void ReportAudioThread(std::string_view a_why)
		{
			const auto now = NowMs();
			auto age = [now](std::int64_t a_t) { return a_t ? now - a_t : -1; };
			void* mgr = RE::BSAudioManager::GetSingleton();
			void* thread = reinterpret_cast<void*>(ReadValueSafe(mgr, 0xF8, 8));
			const DWORD tid = g_audioTid.load();
			const auto enter = g_lastEnterMs.load();
			const auto exit = g_lastExitMs.load();
			logger::warn("audio thread watch ({}): thread {} (manager says {}), {} pass(es); entered the sound processing {} ms ago, left it {} ms ago - {}; switch step {}; engine passes {} (last {} ms ago); critical errors {}; thread object {} busy@48={} sync@60={} stop@61={}",
				a_why, tid, ReadValueSafe(mgr, 0xF4, 4), g_iterations.load(), age(enter), age(exit), enter > exit ? "INSIDE the sound processing" : "between passes",
				g_swapStep.load(), g_passes.load(), age(g_lastPassMs.load()), g_criticalCount.load(), Ptr(thread),
				ReadValueSafe(thread, 0x48, 1), ReadValueSafe(thread, 0x60, 1), ReadValueSafe(thread, 0x61, 1));

			StackFrames frames{};
			if (CaptureStack(tid, frames)) { logger::warn("audio thread {} stack: {}", tid, StackText(frames)); }
			else { logger::warn("audio thread {} stack: could not be captured", tid); }

			HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snap == INVALID_HANDLE_VALUE) { return; }
			THREADENTRY32 te{};
			te.dwSize = sizeof(te);
			const DWORD pid = GetCurrentProcessId();
			int scanned = 0;
			int inAudio = 0;
			for (BOOL more = Thread32First(snap, &te); more; more = Thread32Next(snap, &te))
			{
				if (te.th32OwnerProcessID != pid || te.th32ThreadID == tid || te.th32ThreadID == GetCurrentThreadId()) { continue; }
				++scanned;
				StackFrames f{};
				if (!CaptureStack(te.th32ThreadID, f)) { continue; }
				bool audio = false;
				const std::string text = StackText(f, &audio);
				if (audio)
				{
					++inAudio;
					logger::warn("thread {} (in the audio engine or audio session) stack: {}", te.th32ThreadID, text);
				}
			}
			CloseHandle(snap);
			logger::warn("audio thread watch: {} other thread(s) scanned, {} inside the audio engine or audio session", scanned, inAudio);
		}

		// ---- the decision, on the worker thread ----
		std::mutex g_wakeLock;  // guards the fields below
		std::condition_variable g_wakeCv;
		bool g_pending{ false };
		bool g_force{ false };
		bool g_urgent{ false };
		bool g_busy{ false };
		std::string g_avoidId;
		std::string g_pendingReason;
		std::string g_lastReason{ "none" };
		std::string g_watcherResult{ "not started" };
		std::chrono::steady_clock::time_point g_lastEvent{};
		std::uint32_t g_requests{ 0 };
		std::uint32_t g_runs{ 0 };

		// bSwitchToNewDevice (the owner, 2026-09-14: "allow users to connect their headset after the game started"): endpoints
		// that became active while the game runs, newest last. Render and capture ids alike - Evaluate keeps only the ones in
		// its active render list. Cleared once a check has acted on one (or the preferred device outranked it).
		std::mutex g_arrivalLock;
		std::vector<std::string> g_arrivals;

		void NoteArrival(const std::string& a_id)
		{
			std::scoped_lock l(g_arrivalLock);
			std::erase(g_arrivals, a_id);
			g_arrivals.push_back(a_id);
			if (g_arrivals.size() > 8) { g_arrivals.erase(g_arrivals.begin()); }
		}

		void Evaluate(const std::string& a_reason, bool a_force, const std::string& a_avoidId)
		{
			State snap;
			{
				std::scoped_lock l(g_stateLock);
				snap = g_state;
			}
			if (!g_threadHooked)
			{
				SetResult("switching is disabled: the audio thread could not be hooked", true);
				return;
			}
			if (!GameAudioObject())
			{
				logger::debug("switch check ({}) before the game created its audio", a_reason);
				return;
			}

			auto active = ListEndpoints(true);
			if (!a_avoidId.empty())
			{
				const std::string avoid = Lower(a_avoidId);
				std::erase_if(active, [&](const Endpoint& e) { return e.id == avoid; });
			}
			const Endpoint* preferred = PreferredEndpoint(active);
			const Endpoint* def = nullptr;
			for (const auto& e : active) { if (e.isDefault) { def = &e; } }
			// A device connected while playing: the newest arrival that is an active output now.
			const Endpoint* arrived = nullptr;
			if (settings::general::switchToNewDevice)
			{
				std::scoped_lock l(g_arrivalLock);
				for (auto it = g_arrivals.rbegin(); it != g_arrivals.rend() && !arrived; ++it)
				{
					for (const auto& e : active)
					{
						if (e.id == *it)
						{
							arrived = &e;
							break;
						}
					}
				}
			}
			const Endpoint* target = preferred ? preferred : (arrived ? arrived : (def ? def : (active.empty() ? nullptr : &active.front())));
			const bool currentActive = std::any_of(active.begin(), active.end(), [&](const Endpoint& e) { return e.id == snap.deviceId; });
			const bool critical = g_critical.load();

			bool swap = false;
			std::string decision;
			if (!target) { decision = "no output device is connected; waiting for one"; }
			else if (a_force) { swap = true; decision = "forced"; }
			else if (critical) { swap = true; decision = "the engine lost its device"; }
			else if (!snap.master) { swap = true; decision = "the game has no output yet"; }
			else if (!currentActive) { swap = true; decision = "the current device is gone"; }
			else if (preferred) { swap = snap.deviceId != preferred->id; decision = swap ? "the preferred device is available" : "already on the preferred device"; }
			else if (arrived) { swap = snap.deviceId != arrived->id; decision = swap ? "an output device was connected while playing" : "already on the device connected while playing"; }
			else if (settings::general::switchOnDefaultChange) { swap = snap.deviceId != target->id; decision = swap ? "the Windows default device changed" : "already on the Windows default device"; }
			else { decision = "the current device is still connected and following the Windows default is off"; }

			logger::info("switch check ({}): on \"{}\", target \"{}\", critical={}: {}", a_reason, snap.deviceName.empty() ? "(none)" : snap.deviceName,
						 target ? target->name : "(none)", critical, decision);
			if (arrived || preferred)
			{
				std::scoped_lock l(g_arrivalLock);
				g_arrivals.clear();   // acted on; a later Windows default change still counts
			}
			if (!swap)
			{
				SetResult(decision);
				return;
			}

			// The device the engine plays on went away and XAudio2 has not reported it yet: its own device-removal handling is
			// still running, and DestroyVoice on that engine meanwhile deadlocks the game's audio thread against XAudio2's
			// threads for good (falsification episode 46, three real wired-headset unplugs on SE 1.5.97: the one whose critical
			// error arrived before the switch took 40 ms; the two whose switch started first hung in DestroyVoice with no
			// critical error ever arriving). So the switch waits for the engine's report first. The extra 100 ms after it is a
			// margin, not a measured need.
			if (!currentActive && snap.master && !g_critical.load())
			{
				const auto waitStart = std::chrono::steady_clock::now();
				while (!g_critical.load() && std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(3000))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - waitStart).count();
				if (g_critical.load())
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
					logger::info("waited {} ms for the audio engine to finish handling the removed device, then 100 ms more", waited);
				}
				else
				{
					logger::warn("the audio engine did not report the removed device within {} ms; switching anyway", waited);
				}
			}

			bool ready = false;
			for (int attempt = 0; attempt < 10 && !ready; ++attempt)
			{
				ready = EndpointReady(target->id);
				if (!ready)
				{
					logger::info("\"{}\" is not taking audio yet (attempt {}); waiting", target->name, attempt + 1);
					std::this_thread::sleep_for(std::chrono::seconds(1));
				}
			}
			if (!ready)
			{
				SetResult(std::format("\"{}\" never started taking audio; no switch", target->name), true);
				return;
			}

			bool timedOut = false;
			{
				std::unique_lock l(g_swapLock);
				g_swapTargetId = target->id;
				g_swapDone = false;
				g_swapPending = true;
				bool reported = false;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (!g_swapDone)
				{
					const auto step = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::seconds(2));
					if (g_swapCv.wait_until(l, step, [] { return g_swapDone; })) { break; }
					if (std::chrono::steady_clock::now() >= deadline)
					{
						g_swapPending = false;
						g_swapTargetId.clear();
						timedOut = true;
						break;
					}
					if (!reported)
					{
						reported = true;
						l.unlock();
						ReportAudioThread("a switch has waited 2 s for the audio thread");
						l.lock();
					}
				}
			}
			if (timedOut)
			{
				ReportAudioThread("the switch timed out after 10 s");
				SetResult("the game's audio thread did not run the switch within 10 s", true);
				logger::warn("the game's audio thread did not run the switch within 10 s");
			}
		}

		class NotificationClient final : public IMMNotificationClient
		{
		public:
			ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
			ULONG STDMETHODCALLTYPE Release() override { return 1; }

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_iid, void** a_out) override
			{
				if (!a_out) { return E_POINTER; }
				if (a_iid == IID_IUnknown || a_iid == __uuidof(IMMNotificationClient))
				{
					*a_out = static_cast<IMMNotificationClient*>(this);
					return S_OK;
				}
				*a_out = nullptr;
				return E_NOINTERFACE;
			}

			HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR a_id, DWORD a_state) override
			{
				const std::string id = Lower(Narrow(a_id));
				bool leaving = false;
				{
					std::scoped_lock l(g_stateLock);
					leaving = a_state != DEVICE_STATE_ACTIVE && !g_state.deviceId.empty() && g_state.deviceId == id;
				}
				if (a_state == DEVICE_STATE_ACTIVE) { NoteArrival(id); }
				RequestReset(std::format("endpoint {} is now {}", id, EndpointStateName(a_state)), false, leaving, leaving ? id : std::string());
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR a_id) override
			{
				NoteArrival(Lower(Narrow(a_id)));
				RequestReset(std::format("endpoint {} added", Lower(Narrow(a_id))), false);
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR a_id) override
			{
				const std::string id = Lower(Narrow(a_id));
				bool leaving = false;
				{
					std::scoped_lock l(g_stateLock);
					leaving = !g_state.deviceId.empty() && g_state.deviceId == id;
				}
				RequestReset(std::format("endpoint {} removed", id), false, leaving, leaving ? id : std::string());
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow a_flow, ERole a_role, LPCWSTR a_id) override
			{
				if (a_flow == eRender && a_role == eConsole)
				{
					RequestReset(std::format("the Windows default output changed to {}", a_id ? Lower(Narrow(a_id)) : std::string("(none)")), false);
				}
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
		};

		NotificationClient g_client;

		void WorkerMain()
		{
			const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			IMMDeviceEnumerator* enumerator = nullptr;
			HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
			if (SUCCEEDED(hr) && enumerator) { hr = enumerator->RegisterEndpointNotificationCallback(&g_client); }
			std::string watcher = SUCCEEDED(hr) ? std::string("watching Windows audio endpoints") :
			                                      std::format("endpoint notifications unavailable ({}); only device loss and the tool trigger switches", Hr(hr));
			{
				std::scoped_lock l(g_wakeLock);
				g_watcherResult = watcher;
			}
			logger::info("worker started (COM {}): {}", Hr(co), watcher);

			for (;;)
			{
				std::string reason;
				std::string avoid;
				bool force = false;
				{
					std::unique_lock l(g_wakeLock);
					g_wakeCv.wait(l, [] { return g_pending; });
					while (!g_urgent)
					{
						const auto due = g_lastEvent + std::chrono::milliseconds(settings::general::resetDelayMs.load());
						if (std::chrono::steady_clock::now() >= due) { break; }
						g_wakeCv.wait_until(l, due);
					}
					reason = std::move(g_pendingReason);
					avoid = std::move(g_avoidId);
					force = g_force;
					g_pendingReason.clear();
					g_avoidId.clear();
					g_pending = false;
					g_force = false;
					g_urgent = false;
					g_busy = true;
					g_lastReason = reason;
					++g_runs;
				}
				if (settings::general::enabled) { Evaluate(reason, force, avoid); }
				else { logger::debug("switch check ({}) skipped: bEnabled is off", reason); }
				{
					std::scoped_lock l(g_wakeLock);
					g_busy = false;
				}
				g_wakeCv.notify_all();
			}
		}
	}

	namespace
	{
		// The IXAudio2 vtable is outside XAudio2_7.dll. Accepted only when it is the HRTF wrapper (see g_wrapperMode): a module
		// named x3daudio1_7.dll that is not the system's own copy, exports X3DAudioCalculate, and holds all of IXAudio2's
		// slots 0-15. Returns that module, or null with a_why saying which test failed.
		HMODULE FindAcceptedWrapper(void** a_vtable, std::wstring& a_path, std::string& a_why)
		{
			HMODULE mod = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_vtable), &mod) || !mod)
			{
				a_why = "it is not inside any loaded module";
				return nullptr;
			}
			wchar_t path[1024]{};
			const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path)));
			if (!len || len >= std::size(path))
			{
				a_why = std::format("the path of its module {} could not be read", Ptr(mod));
				return nullptr;
			}
			a_path.assign(path, len);
			const std::string name = Narrow(a_path.c_str());
			const auto cut = a_path.find_last_of(L"\\/");
			const std::wstring dir = cut == std::wstring::npos ? std::wstring() : a_path.substr(0, cut);
			const std::wstring base = cut == std::wstring::npos ? a_path : a_path.substr(cut + 1);
			if (_wcsicmp(base.c_str(), L"x3daudio1_7.dll") != 0)
			{
				a_why = std::format("it is in {}, which is not a known wrapper", name);
				return nullptr;
			}
			wchar_t sys[MAX_PATH]{};
			const UINT sysLen = GetSystemDirectoryW(sys, MAX_PATH);
			if (!sysLen || sysLen >= MAX_PATH || _wcsicmp(dir.c_str(), sys) == 0)
			{
				a_why = std::format("{} is in the system folder", name);
				return nullptr;
			}
			if (!GetProcAddress(mod, "X3DAudioCalculate"))
			{
				a_why = std::format("{} does not export X3DAudioCalculate", name);
				return nullptr;
			}
			for (std::size_t i = 0; i < slot::kEngineSlotCount; ++i)
			{
				const void* fn = ReadPtr(a_vtable, i * sizeof(void*));
				MEMORY_BASIC_INFORMATION info{};
				if (!fn || !VirtualQuery(fn, &info, sizeof(info)) || info.AllocationBase != static_cast<void*>(mod))
				{
					a_why = std::format("IXAudio2 slot {} ({}) is not inside {}", i, Ptr(fn), name);
					return nullptr;
				}
			}
			return mod;
		}

		// GetPerformanceData of the game's playing engine (under the HRTF wrapper: the real engine below the proxy, which
		// counts the hidden tail submixes too). POD only (SEH).
		bool ReadPerformanceData(IXAudio2* a_engine, PerformanceData* a_out)
		{
			__try
			{
				a_engine->GetPerformanceData(a_out);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		std::string WrapperJson()
		{
			std::string perf = "null";
			// Not while a switch is tearing the engine down or building it (it holds g_pinLock); retired engines are never
			// freed, so the pointer read before the lock stays valid either way.
			std::unique_lock<std::recursive_mutex> pin(g_pinLock, std::try_to_lock);
			if (!pin.owns_lock()) { perf = R"("switch in progress")"; }
			else if (IXAudio2* engine = LiveEngine())
			{
				PerformanceData data{};
				if (ReadPerformanceData(engine, &data))
				{
					perf = std::format(R"({{"engine":"{}","activeSourceVoices":{},"totalSourceVoices":{},"activeSubmixVoices":{},"glitches":{},"latencySamples":{}}})",
						Ptr(engine), data.ActiveSourceVoiceCount, data.TotalSourceVoiceCount, data.ActiveSubmixVoiceCount, data.GlitchesSinceEngineStarted,
						data.CurrentLatencyInSamples);
				}
				else { perf = R"("faulted")"; }
			}
			if (pin.owns_lock()) { pin.unlock(); }
			return std::format(R"("hrtfWrapper":{{"active":{},"path":"{}","liveVoices":{},"liveVoicesAdded":{},"liveVoicesDestroyed":{},"staleSendsDropped":{}}},"enginePerformance":{})",
				WrapperMode() ? "true" : "false", EscapeJson(g_wrapperPath), LiveVoiceCount(), g_liveVoicesAdded.load(), g_liveVoicesDestroyed.load(), g_staleSends.load(), perf);
		}
	}

	void Install()
	{
		g_addr.threadLoop = REL::RelocationID(66482, 67746).address();
		g_addr.processSounds = REL::RelocationID(66461, 67725).address();
		g_addr.setupSound = REL::RelocationID(66762, 68003).address();
		g_addr.voiceListA = REL::RelocationID(511864, 388390).address();
		g_addr.voiceListB = REL::RelocationID(511867, 388393).address();
		g_addr.audioObject = REL::RelocationID(523613, 410149).address();
		g_addr.audioVtable = REL::RelocationID(285056, 236527).address();
		g_addr.buildVoice = REL::RelocationID(66708, 67955).address();
		g_addr.createCall = REL::RelocationID(66746, 67952).address() + REL::Relocate(0x44, 0xB7);
		logger::info("game addresses: thread loop {:X}, sound processing {:X}, sound setup {:X}, voice lists {:X}/{:X}, audio object {:X}, audio vtable {:X}",
					 g_addr.threadLoop, g_addr.processSounds, g_addr.setupSound, g_addr.voiceListA, g_addr.voiceListB, g_addr.audioObject, g_addr.audioVtable);
		InstallVoiceGuard();
		InstallRumble();
		InstallPadWatch();
		CheckEngineCreateCall();
		logger::info("the game's engine-creation call at load: {}", g_createCallState);

		HMODULE module = LoadLibraryW(L"XAudio2_7.dll");
		if (!module)
		{
			g_installResult = std::format("XAudio2_7.dll could not be loaded (error {}); nothing hooked", GetLastError());
			logger::error("{}", g_installResult);
			return;
		}
		HMODULE pinned = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"XAudio2_7.dll", &pinned);  // the game frees it on every rebuild
		InstallLeapGuard(module);

		void** vtable = nullptr;
		HRESULT created = E_FAIL;
		std::thread([&]() {
			const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			IXAudio2* probe = nullptr;
			created = CoCreateInstance(CLSID_XAudio2, nullptr, CLSCTX_INPROC_SERVER, IID_IXAudio2, reinterpret_cast<void**>(&probe));
			if (SUCCEEDED(created) && probe)
			{
				vtable = *reinterpret_cast<void***>(probe);
				probe->Release();
			}
			if (SUCCEEDED(co)) { CoUninitialize(); }
		}).join();
		if (FAILED(created) || !vtable)
		{
			g_installResult = std::format("the XAudio2 2.7 engine could not be created ({}); nothing hooked", Hr(created));
			logger::error("{}", g_installResult);
			return;
		}
		MEMORY_BASIC_INFORMATION info{};
		if (!VirtualQuery(vtable, &info, sizeof(info)) || info.AllocationBase != static_cast<void*>(module))
		{
			// The one wrapper accepted (1.1.0): the HRTF mod's proxy. Every other module still refuses, as before.
			std::wstring path;
			std::string why;
			HMODULE wrapper = FindAcceptedWrapper(vtable, path, why);
			if (!wrapper)
			{
				g_installResult = std::format("the IXAudio2 vtable {} is not inside XAudio2_7.dll; nothing hooked ({})", Ptr(vtable), why);
				logger::error("{}", g_installResult);
				return;
			}
			HMODULE pinnedWrapper = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(vtable), &pinnedWrapper);
			g_wrapperModule = wrapper;
			g_wrapperPath = Narrow(path.c_str());
			g_wrapperMode = true;
			logger::info("HRTF wrapper accepted: the IXAudio2 the game gets is the proxy in {} (exports X3DAudioCalculate, IXAudio2 slots 0-15 inside it; pinned) - "
						 "hooking its vtable {}; the real XAudio2_7.dll at {} keeps the deadlock guard",
				g_wrapperPath, Ptr(vtable), Ptr(module));
		}

		bool ok = true;
		ok &= PatchSlot(vtable, slot::kCreateMasteringVoice, reinterpret_cast<void*>(&HookCreateMastering), reinterpret_cast<void**>(&g_origMaster), "IXAudio2::CreateMasteringVoice");
		ok &= PatchSlot(vtable, slot::kInitialize, reinterpret_cast<void*>(&HookInitialize), reinterpret_cast<void**>(&g_origInitialize), "IXAudio2::Initialize");
		ok &= PatchSlot(vtable, slot::kGetDeviceCount, reinterpret_cast<void*>(&HookGetDeviceCount), reinterpret_cast<void**>(&g_origDeviceCount), "IXAudio2::GetDeviceCount");
		ok &= PatchSlot(vtable, slot::kCreateSourceVoice, reinterpret_cast<void*>(&HookCreateSource), reinterpret_cast<void**>(&g_origCreateSource), "IXAudio2::CreateSourceVoice");
		ok &= PatchSlot(vtable, slot::kCreateSubmixVoice, reinterpret_cast<void*>(&HookCreateSubmix), reinterpret_cast<void**>(&g_origCreateSubmix), "IXAudio2::CreateSubmixVoice");
		if (!PatchSlot(vtable, slot::kStartEngine, reinterpret_cast<void*>(&HookStartEngine), reinterpret_cast<void**>(&g_origStartEngine), "IXAudio2::StartEngine") ||
			!PatchSlot(vtable, slot::kStopEngine, reinterpret_cast<void*>(&HookStopEngine), reinterpret_cast<void**>(&g_origStopEngine), "IXAudio2::StopEngine"))
		{
			logger::warn("StartEngine/StopEngine could not be hooked; another mod's engine calls are not forwarded after a switch");
		}
		g_hooked = ok && g_origMaster && g_origInitialize && g_origDeviceCount && g_origCreateSource && g_origCreateSubmix;
		g_threadHooked = g_hooked && InstallThreadHook();
		if (!g_hooked) { g_installResult = "one or more vtable slots could not be hooked"; }
		else if (WrapperMode()) { g_installResult = std::format("hooked (vtable {} in the HRTF wrapper x3daudio1_7.dll at {}; XAudio2_7.dll at {})", Ptr(vtable), Ptr(g_wrapperModule), Ptr(module)); }
		else { g_installResult = std::format("hooked (XAudio2_7.dll at {}, vtable {})", Ptr(module), Ptr(vtable)); }
		logger::info("install: {}; {}", g_installResult, g_threadHookResult);
	}

	void StartWatcher()
	{
		if (!g_hooked)
		{
			logger::warn("not starting the worker: the XAudio2 hooks are not installed");
			return;
		}
		std::thread(WorkerMain).detach();
	}

	void RequestReset(std::string_view a_reason, bool a_force, bool a_urgent, std::string_view a_avoidId)
	{
		{
			std::scoped_lock l(g_wakeLock);
			if (g_pendingReason.size() < 1024)
			{
				if (!g_pendingReason.empty()) { g_pendingReason += "; "; }
				g_pendingReason += a_reason;
			}
			g_pending = true;
			g_force = g_force || a_force;
			g_urgent = g_urgent || a_urgent;
			if (!a_avoidId.empty()) { g_avoidId = std::string(a_avoidId); }
			g_lastEvent = std::chrono::steady_clock::now();
			++g_requests;
		}
		g_wakeCv.notify_all();
	}

	bool WaitIdle(int a_timeoutMs)
	{
		std::unique_lock l(g_wakeLock);
		return g_wakeCv.wait_for(l, std::chrono::milliseconds(a_timeoutMs), [] { return !g_pending && !g_busy; });
	}

	Status GetStatus()
	{
		Status s;
		s.hooked = g_hooked && g_threadHooked;
		std::scoped_lock l(g_stateLock);
		s.managed = g_state.audio != nullptr;
		s.attached = g_state.master != nullptr;
		s.critical = g_critical.load();
		s.device = g_state.deviceName;
		s.resets = g_state.switches;
		s.lastResult = g_state.lastResult;
		return s;
	}

	std::string CurrentDeviceId()
	{
		std::scoped_lock l(g_stateLock);
		return g_state.master ? g_state.deviceId : std::string();
	}

	std::vector<std::string> DeviceNames()
	{
		static std::mutex cacheLock;
		static std::vector<std::string> cached;
		static std::chrono::steady_clock::time_point refreshed{};
		std::scoped_lock c(cacheLock);
		const auto now = std::chrono::steady_clock::now();
		if (now - refreshed >= std::chrono::seconds(2))
		{
			refreshed = now;
			cached.clear();
			for (const auto& e : ListEndpoints(true)) { cached.push_back(e.name); }
		}
		return cached;
	}

	void FailNextEngineInit()
	{
		g_failNextInit = true;
		logger::info("DevBench tool: the next engine initialisation will fail on purpose");
	}

	std::string ForeignCallTest()
	{
		// DevBench op=foreigncall: what Dragonborn ReVoiced did in phbd01's crash (2026-10-03). Keep the game's engine
		// pointer WITHOUT a reference, let a switch happen, then call CreateSourceVoice on the kept pointer from a thread
		// that is not the audio thread. 1.0.4 freed that engine at the switch, so this call crashed in XAudio2_7; from
		// 1.0.5 the engine is retired (never freed) and the call is refused. A call on the live engine from the same
		// thread must still succeed.
		IXAudio2* const kept = LiveEngine();
		if (!kept) {
			return R"("error":"no live engine - load a game first")";
		}
		RequestReset("DevBench tool: foreign-call test (a switch with another mod holding the engine)", true);
		const bool idle = WaitIdle(10000);
		IXAudio2* const live = LiveEngine();
		HRESULT hrKept = E_PENDING, hrLive = E_PENDING;
		std::thread([&] {
			WAVEFORMATEX fmt{ WAVE_FORMAT_PCM, 1, 44100, 88200, 2, 16, 0 };
			IXAudio2Voice* voice = nullptr;
			hrKept = kept->CreateSourceVoice(&voice, &fmt, 0, 2.0f, nullptr, nullptr, nullptr);
			if (SUCCEEDED(hrKept) && voice) { voice->DestroyVoice(); }
			voice = nullptr;
			if (live) {
				hrLive = live->CreateSourceVoice(&voice, &fmt, 0, 2.0f, nullptr, nullptr, nullptr);
				if (SUCCEEDED(hrLive) && voice) { voice->DestroyVoice(); }
			}
		}).join();
		logger::info("DevBench tool: foreign-call test - kept engine {} ({}), call on it 0x{:08X}; live engine {}, call on it 0x{:08X}",
			Ptr(kept), IsRetired(kept) ? "retired" : "not retired", static_cast<std::uint32_t>(hrKept), Ptr(live), static_cast<std::uint32_t>(hrLive));
		return std::format(R"("idle":{},"keptEngine":"{}","keptRetired":{},"keptSameAsLive":{},"hrKept":"0x{:08X}","liveEngine":"{}","hrLive":"0x{:08X}")",
			idle ? "true" : "false", Ptr(kept), IsRetired(kept) ? "true" : "false", kept == live ? "true" : "false",
			static_cast<std::uint32_t>(hrKept), Ptr(live), static_cast<std::uint32_t>(hrLive));
	}

	std::string StateJson()
	{
		const std::string wrapper = WrapperJson();  // takes g_pinLock, so before the leaf locks below
		State snap;
		{
			std::scoped_lock l(g_stateLock);
			snap = g_state;
		}
		std::scoped_lock l(g_wakeLock);
		return std::format(
			"\"hooks\":{{\"installed\":{},\"result\":\"{}\",\"audioThread\":{},\"audioThreadResult\":\"{}\",\"initializeCalls\":{},\"deviceCountCalls\":{},\"voiceGuard\":\"{}\",\"soundsSkippedNoEngine\":{},\"heldEngines\":{},\"pinnedEngines\":{},\"retiredEngines\":{},\"refusedRetiredCalls\":{},\"unserialisedCalls\":{},\"createCall\":\"{}\",\"otherModEngine\":\"{}\",\"xaudio2DeadlockGuard\":\"{}\",\"xaudio2DeadlocksAvoided\":{}}},"
			"\"worker\":{{\"result\":\"{}\",\"pending\":{},\"busy\":{},\"swapPending\":{},\"requests\":{},\"runs\":{},\"lastReason\":\"{}\"}},"
			"\"engines\":[{{\"audioObject\":\"{}\",\"engine\":\"{}\",\"master\":\"{}\",\"attached\":{},\"device\":\"{}\",\"deviceId\":\"{}\",\"channels\":{},\"rate\":{},"
			"\"passes\":{},\"critical\":{},\"criticalErrors\":{},\"resets\":{},\"failures\":{},\"lastResult\":\"{}\"}}]",
			g_hooked.load() ? "true" : "false", EscapeJson(g_installResult), g_threadHooked.load() ? "true" : "false", EscapeJson(g_threadHookResult),
			g_initializeCalls.load(), g_deviceCountCalls.load(), EscapeJson(g_voiceGuardResult), g_nullEngineSkips.load(), g_heldCount.load(), g_pinnedEngines.size(), g_retiredCount.load(), g_refusedCalls.load(), g_unserialisedCalls.load(), EscapeJson(g_createCallState), OtherModEngineText(), EscapeJson(g_leapGuardResult), g_leapCollisions.load(), EscapeJson(g_watcherResult), g_pending ? "true" : "false", g_busy ? "true" : "false",
			g_swapPending.load() ? "true" : "false", g_requests, g_runs, EscapeJson(g_lastReason), Ptr(snap.audio), Ptr(snap.engine), Ptr(snap.master),
			snap.master ? "true" : "false", EscapeJson(snap.deviceName), EscapeJson(snap.deviceId), snap.channels, snap.rate, g_passes.load(),
			g_critical.load() ? "true" : "false", g_criticalCount.load(), snap.switches, snap.failures, EscapeJson(snap.lastResult)) + "," + wrapper + "," + RumbleJson() + "," + PadJson(8);
	}

	std::string PadStateJson(std::string_view a_mark)
	{
		if (!a_mark.empty())
		{
			std::scoped_lock lock(g_padLock);
			logger::info("controller rumble: mark \"{}\" - since the previous mark \"{}\": {} send(s), {} non-zero, peak motors {}/{}, {} burst(s) ({} from sound)", a_mark, g_padMark,
				g_padSinceMark.sends, g_padSinceMark.nonZero, g_padSinceMark.peakLeft, g_padSinceMark.peakRight, g_padSinceMark.bursts, g_padSinceMark.soundBursts);
			g_padSinceMark = PadSince{};
			g_padMark = std::string(a_mark);
			g_padMarkMs = NowMs();
		}
		return PadJson(32);
	}

	std::string DevicesJson()
	{
		std::string endpoints;
		for (const auto& e : ListEndpoints(false))
		{
			if (!endpoints.empty()) { endpoints += ","; }
			endpoints += std::format("{{\"name\":\"{}\",\"id\":\"{}\",\"state\":\"{}\",\"default\":{}}}", EscapeJson(e.name), EscapeJson(e.id),
				EndpointStateName(e.state), e.isDefault ? "true" : "false");
		}
		return std::format("\"windowsEndpoints\":[{}]", endpoints);
	}

	void LogSummary(std::string_view a_when)
	{
		State snap;
		{
			std::scoped_lock l(g_stateLock);
			snap = g_state;
		}
		logger::info("{}: hooks {}, audio thread {}; game audio object {}; on \"{}\"; {} switch(es), last: {}", a_when, g_hooked ? "installed" : "NOT installed",
					 g_threadHooked ? "hooked" : "NOT hooked", Ptr(snap.audio), snap.deviceName, snap.switches, snap.lastResult);
		if (g_hooked && !snap.audio)
		{
			logger::warn("{}: the game has not created its audio output through the hooks - no output device was usable when it started", a_when);
		}
	}
}
