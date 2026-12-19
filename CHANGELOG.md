# Changelog

## 1.1.1 - 2026-12-19 - untested

### Fixed
- The installer pre-selects the build for the player's game version. It always pre-selected the Skyrim SE / AE build, so a player on 1.7 who clicked through got a build that loads and does nothing (Nexus, 2026-11-29). The mod itself is the same as 1.1.0.

## 1.1.0 - 2026-12-03 - working

### Added
- **Works with Binaural 3D Surround Sound for Headphones - HRTF** (Nexus SSE 26916; Nexus report, 2026-12-02: the HRTF mod replaces the XAudio DLL and this mod could not find what it needs). That mod ships its own x3daudio1_7.dll, which hands the game a stand-in (proxy) audio engine and stand-in voices instead of XAudio2's own, so at load this mod logged that the engine was not inside XAudio2_7.dll and stayed off. It now recognises that one wrapper - a non-system x3daudio1_7.dll that exports X3DAudioCalculate and holds the whole engine interface - keeps it loaded, says so in one log line naming its path, and hooks its engine the same way. Any other unknown module is still refused, as before. Without the HRTF mod nothing changes. The output stays 2-channel binaural under HRTF, as that mod designs it.

### Fixed
- **A crash to desktop after a switch that had to drop sounds** (Nexus, 2026-10-26: *"Turning on the Bluetooth
  connection of the audio device during the game startup process can easily lead to a crash-to-desktop"*; SE 1.5.97,
  1.0.6, `SkyrimSE.exe+0BF57E3` - 66492+0xF3 `cmp [rcx+0x10], rbx` with RCX 0, under the game's sound command dispatcher
  66462, called through this mod's sound-processing hook on the audio thread). When a switch cannot give every playing
  sound a voice on the new device (a Bluetooth headset that has only just connected is the usual case), the mod takes
  those sounds out of the game's sound table. It did that by blanking their slots, which cut the table's internal
  chains; the next sound the game started that had to walk such a chain followed the cut link and crashed. Sounds are
  now taken out the way the table itself takes them out (the following entry moves up, or the chain is closed at the
  previous one, and the free count is kept right), and the log checks every chain after each removal ("every chain
  intact", or an error naming how many links are broken).
- The Volume and Switch delay sliders clamp a typed value (Ctrl+click) to their range inside ImGui as well as after it,
  so a number typed past the end can no longer be re-applied every frame while the field is open.
- **Controller vibration stopped after an audio switch** (SHD156, Nexus, 2026-09-19: *"Switching audio in the game will
  cause the controller's vibration to stop working"*; Burugromalog, 2026-10-15). Skyrim makes much of its rumble from
  sound: a sound with a rumble send is also played into one of two "rumble mixers" (a submix voice with a level meter),
  and the game's rumble module turns their levels into the two motors' strength every frame. The module makes the two
  mixers once, at startup. A switch rebuilds the game's audio engine with the game's own shutdown and init: the shutdown
  destroys both mixers, the init never makes them again, so from the first switch on every sound-driven rumble went
  nowhere (and the module read its levels from freed memory). Timed rumble (scripted shakes) never went through the
  mixers and is unaffected either way. Before the rebuild the switch now hands the two mixers back through the game's own release
  (what the game does before it shuts audio down at exit) and zeroes both motors, so none can stay on; after a
  successful rebuild it makes them again through the same game functions the startup uses, into the same places, before
  the playing sounds come back. Input devices are not touched. Found by reading the game's code on SE 1.5.97,
  AE 1.6.1170 and 1.7.104; every address is checked against the game's own code at load, and if anything does not match
  rumble is left exactly as the game has it (and the log says so).

### Changed
- The DevBench state (aaos.control, every op) has an hrtfWrapper block (active, path, live voices, stale sends dropped) and an enginePerformance block: the playing engine's active and total source voices and active submix voices from GetPerformanceData.
- Under the HRTF wrapper only: the stand-in voices hold no XAudio2 internals to check, so the switch keeps its own list of live voices (added when a voice is made, removed in the wrapper's DestroyVoice) to tell which of the game's voices are already gone, and a send to a stand-in voice that is no longer live is dropped, as an empty send already was (the wrapper would throw on it).
- The DevBench state (`aaos.control`, every op) has a `rumble` block: whether the fix is active, the two mixers' slots,
  whether each level pointer points at a live mixer, the current levels, and how many times the mixers were handed back
  and made again. The log has one line per switch saying where the mixers were made again and whether both are live.
- **Every vibration the game sends to the controller is recorded** (2026-10-23), so the fix can be checked from the log
  with the player's own pad and nobody holding it. XInput cannot be read back, so the record is taken where the game
  sends it: the game's own XInputSetState import (XINPUT1_3.dll, ordinal 3 on SE 1.5.97, AE 1.6.1170 and 1.7.104; the
  game's only two callers are its rumble update and rumble stop) passes every call on unchanged and keeps the motor
  values, the result (0 = a pad on that slot) and the time. This mod still links no XInput DLL. A "burst" is a run of
  non-zero sends ending after 200 ms of zero sends; the log has one line per burst (the first 500 in a session) with
  its length, peak motor values, the peak sound-rumble level while it ran ("from sound" or "timed") and how many
  switches came before it, plus one line per switch counting what the motors were sent since the previous switch.
  DevBench: every `aaos.control` reply has a `pad` block (calls, non-zero sends, the last motor values, whether the
  import slot is still ours, since-switch and since-mark peaks, the last 8 bursts); `op=pad [mark=name]` returns the
  last 32 bursts and starts a new since-mark count, logging the one it ends.

## 1.0.6 - 2026-10-11 - working

### Fixed
- The Log level help text on the settings page named the pre-rename log file (ApocryphaAutoAudioOutputSwitch.log) in all eleven languages; it now names the file the plugin writes since 1.0.3, Documents\My Games\Skyrim Special Edition\SKSE\AutoAudioOutputSwitch.log. The translation files were never regenerated after the 1.0.3 rename (the English compiled fallback in UI.cpp was already right).

### Changed
- Built so the DLL and PDB carry no build-machine paths: no user folder and no project folder (the linker's temp files and CommonLibSSE-NG's own sources are now built outside / trimmed from them).

## 1.0.5 - 2026-10-03 - working

### Fixed
- **A crash after switching devices with Dragonborn ReVoiced installed** (phbd01, Nexus, 2026-10-03: *"when i switch
  headphones to speakers"*; AE 1.6.1170, `XAudio2_7.dll+0x26817` under this mod's `CreateSourceVoice` hook, called from
  `DBReV.dll` on the Papyrus thread). DBReV (Nexus 184221) keeps the game's XAudio2 engine pointer and creates its voices
  on it. A switch rebuilds the game's engine; this mod kept the old one alive through the rebuild and then let it go, so
  DBReV's next voiced line called an engine that had been destroyed. Every engine the game lets go at a switch is now
  kept for the rest of the session (stopped, with no output), so a pointer another mod kept never reaches freed memory.
  A request from another mod to create a voice on such an engine is refused with XAudio2's own "invalid call" error
  instead of reaching it, so the mod can fall back (DBReV has its Legacy Playback) rather than play into an engine that
  no longer sounds. The cost is one idle engine per switch.
- Voice creation from other mods' threads now waits for a switch in progress (at most half a second) instead of running
  inside the game's audio shutdown.
- The Volume and Switch delay sliders move exactly one unit per arrow-key or D-pad press (they jumped 2 % and 100 ms,
  and a press on a slider ImGui was already moving counted twice).

### Tested (2026-10-03, SE 1.5.97, Njordlinger Test)
- phbd01's crash reproduced on 1.0.4 with DBReV 1.5.2 and a voice pack: two switches, then a DBReV line -
  `EXCEPTION_ACCESS_VIOLATION` in XAudio2_7 under `AutoAudioOutputSwitch.dll+0x4B61`, called from `DBReV.dll+0x4D544`,
  the same frames as the report. The same sequence on 1.0.5 (two switches, four lines): no crash, each call on the old
  engine refused, DBReV handed the line to the game's own playback.
- A real Bluetooth headset disconnected and reconnected in play: switched to the speakers and back, no sound skipped.
- DevBench `aaos.control op=foreigncall` (new, for testing): keeps the live engine's pointer the way DBReV does, forces a
  switch, then calls CreateSourceVoice on the kept pointer and on the new engine from another thread - refused
  (0x88960001) and succeeded (0x00000000).

### Changed
- The log names every module that creates voices on the game's engine from another thread (once per engine and
  module), each engine retired at a switch and which modules were seen using it, each refused call (the first, then
  every 100th), and each engine released after a rebuild. DevBench `aaos.control` reports `retiredEngines`,
  `refusedRetiredCalls` and `unserialisedCalls`.
- The shipped log level is info (`uLogLevel=2`), in the INI and the compiled default, as every mod of this project now
  ships (it was trace). Set 0 before reproducing a bug you report.

## 1.0.4 - 2026-09-18 - untested

### Fixed
- **Updating over 1.0.2 could leave the game silent.** 1.0.3 renamed the DLL, and an update installed on top of the old
  files rather than replacing them left both `ApocryphaAutoAudioOutputSwitch.dll` and `AutoAudioOutputSwitch.dll` in
  `SKSE\Plugins`. SKSE loads both, and two copies of this mod hooking the same XAudio2 engine and rebuilding it under
  each other is silence on the next device switch (Arshia13, Nexus Posts, 2026-09-18: *"Update to 1.0.3 and now game is
  mute using wireless headphone ... it was fine in 1.0.2"*). This build now checks for the old DLL at load and, when it
  is there, stands down with a message naming the file to delete instead of running alongside it.
- **Settings survive the rename.** Values in an old `ApocryphaAutoAudioOutputSwitch.ini` - the player's - are taken over
  the freshly shipped `AutoAudioOutputSwitch.ini` once, written into it, and the old file is renamed `.migrated`, so a
  preferred device or a switched-off option set before 1.0.3 is not lost and a later edit of the new file is never
  undone. The log says how many values came across.

### Changed
- The Address Library pre-check runs before anything else at load: a missing Address Library file for the game version
  gets a message naming the file and the plugin loads inert, instead of CommonLibSSE-NG's bare failure line.

## 1.0.3 - 2026-09-16 - untested

### Changed
- **The Apocrypha prefix is gone from the files** (the owner, 2026-09-16: *"Unprefix all of them"*; framework mods keep theirs, this is not one). The DLL is `AutoAudioOutputSwitch.dll`, so the INI is `AutoAudioOutputSwitch.ini`, the log `AutoAudioOutputSwitch.log`, and the translation files `AutoAudioOutputSwitch_<language>.txt`. An old `ApocryphaAutoAudioOutputSwitch.ini` is not read; copy your values across once. No behaviour change; the code is 1.0.2's.

## 1.0.2 - 2026-09-15 - working

### Fixed
- The game could stop responding when the output device was unplugged or switched off. This is a deadlock inside XAudio2 2.7 itself (the June 2010 build Skyrim installs), found from a memory dump with Microsoft's public symbols: when a device disappears, the audio session's disconnect callback and XAudio2's own processing thread can both report the error at once; the first holds XAudio2's lock while waiting for the processing thread to stop, and the processing thread waits for that lock. The hangs this changelog earlier blamed on releasing the old engine's sounds during a switch were this same race - the 3-second wait added in 1.0.1 only made it less likely. The processing thread no longer waits for a lock held by a thread that is waiting for it; XAudio2 then finishes handling the lost device normally and the switch goes ahead. The patch is applied only to that exact XAudio2 build and is checked before it is made (falsification episode 51).
- A crash with Better AltTab (Nexus 121342) installed: after the game's sound switched devices, alt-tabbing crashed the game inside Better AltTab (`BetterAltTab.dll`, `Xaudio::stopEngine`). Better AltTab keeps the audio engine pointer from the moment the game creates the engine and stops or starts it at every focus change; when a rebuild did not produce a new engine, that pointer was left on an engine the game had already released. Reproduced on SE 1.5.97 with the reporter's crash address (falsification episode 49). A rebuild now keeps its own reference on every engine the game releases during it - the engine before the game's shutdown, and any engine whose initialisation fails - so a pointer another mod kept stays a live (stopped) engine, and lets them go once a rebuild succeeds.

- Switching devices failed with Better AltTab installed: the rebuilt engine's init faulted every time (`SkyrimSE.exe+BFCBB4`), because Better AltTab's hook on the game's engine-creation call (SE 66746+0x44, AE/1.7 67952+0xB7) branches through a trampoline block that has been freed once the game's data has loaded (found with the new fault log and VirtualQuery: MEM_FREE; falsification episode 50). Before a rebuild the call is now checked; if it goes through memory that is not there it is pointed back at the game's own CoCreateInstance import, and the engine Better AltTab cached is kept referenced for good. Switching works again with Better AltTab installed (reproduced: rebuild in 15 ms, alt-tab afterwards, no crash); Better AltTab's mute then acts on the engine it saw first - so its StartEngine/StopEngine calls on that kept engine are now passed to the engine that is playing, and when it had stopped the sound (the game in the background) a switch keeps the new engine stopped too: Better AltTab's background mute keeps working across switches.

### Changed
- When the game's audio shutdown or init faults during a switch, the log names the faulting module and offset, what was being read or written, and the call stack at the fault. With Better AltTab installed the rebuilt engine's init faulted before the engine could be created; this is how that fault is being traced.

## 1.0.1 - 2026-09-14 - working

### Added
- Media keys work in game, built in from Media Keys Fix SKSE (the owner: 'i want to incorporate the media keys fix if possible'). Skyrim creates its keyboard with exclusive access, so Windows never sees the volume, mute and other media keys while the game has focus, and a Bluetooth keyboard's Fn media keys bypass even low-level keyboard hooks then (falsification 43-45). New [Keyboard] settings, on the settings page too: bMediaKeys (on) makes the game's keyboard non-exclusive by changing the flags it passes to SetCooperativeLevel (0x15 -> 0x16, checked against the expected instruction first), bDisableWindowsKey (on) keeps the Windows key from opening the Start menu, bDisableDeadKeys (off) wraps the game's ToUnicode call so accent keys type at once in the console. Applied at plugin load, so a change takes effect at the next start. When MediaKeysFix.dll itself is installed this mod leaves the keyboard alone. The approach, addresses and instruction pattern come from Media Keys Fix SKSE by Emerson Pinter (Nexus 92948, LGPL-3.0-or-later), re-implemented and credited in THIRD_PARTY_NOTICES.md. A low-level key hook tried in this version's test builds was removed. One trampoline is now allocated at load for both call hooks.
- PC volume in game (the owner: 'change pc volume in game'). A PC volume section on the settings page with a Volume slider (0-100 %, arrow keys nudge it) and a Mute switch for the Windows volume of the device the game plays on - the same volume the taskbar's speaker icon sets. A background thread follows the game's device (the Windows default when it has none), applies the change and reads the device back about every 150 ms, so the page never waits on Windows. DevBench aaos.control op=volume [level] [mute]. New strings in all eleven languages.
- Switch to a device connected while playing (the owner: 'allow users to connect their headset after the game started'). A new setting, bSwitchToNewDevice (on by default, a switch on the settings page): when an output device becomes active after the game started - a headset plugged in or switched on - the game's sound moves to it, even when Windows does not make it the default. The Windows notifications remember the newest arrivals; the switch check ranks a connected preferred device first, then the newest arriving output, then the Windows default, and forgets the arrivals once it has acted, so a later default change still counts. The switch itself is the existing engine rebuild.

### Fixed
- The game's sound could go silent for good when the headset it played on was unplugged (reproduced on 1.0.0 and 1.0.1 with a wired USB headset, SE 1.5.97). When the switch began before XAudio2 had finished handling the removed device, releasing the old engine's sounds waited on XAudio2 while XAudio2 waited on it, and the game's audio thread never came back. Now, when the current device disappears, the switch waits (up to 3 seconds) for the audio engine to report the lost device before touching it; the unplug that worked on 1.0.0 was the one where that report came first (falsification episode 46).
- A crash when the game's sound moved to another device on some systems (Nexus report on AE 1.6.1170: headset to soundbar, access violation at 67955+0x231 on the audio thread). The rebuild runs the game's own audio shutdown and init; when init could not create a new XAudio2 engine (its Initialize failing while a device is still changing), the game kept sound switched on with no engine and crashed on the next sound it started, because it builds a sound's voice through the engine with no check. Now a sound started with no engine is skipped instead (the game drops it the way it drops any sound it cannot play), a switch is retried every 5 seconds until a device takes the audio, a switch with no engine skips the game's shutdown (which would also fail on it), and a rebuild that leaves no engine says so in the log and on the settings page. DevBench aaos.control op=failinit reproduces it on purpose (falsification episode 47).
- Save no longer fails on an INI from an earlier version that lacks a newer key: the missing key is added at the end of its section.

## 1.0.0

First release. Built on Live Audio Output Switching SE by Mern (Maarten Harms, MIT).

- The game's audio moves to another output device while it runs: when the device it plays on is unplugged, when the
  Windows default output changes, when the preferred device is connected, or with Switch now. Live sounds carry on
  after a switch; long music and dialogue tracks restart.
- A preferred device (`sPreferredDevice`, part of its name), chosen on the settings page or in the INI.
- Settings page on the Apocrypha Menu Framework in eleven languages.
- Works on Skyrim SE 1.5.97, AE 1.6.1170 and Skyrim 1.7.x (one installer, one build per line).
- DevBench tool `aaos.control`: live state, the device lists, a forced reset, and the settings.
- Proven with a real Bluetooth headset unplugged and plugged back in (SE 1.5.97): the switch to the monitor and back
  took 30 ms and 49 ms with every live sound kept. Two faults found on the way are fixed: after the engine rebuild the
  game's output-effect mixer table and its spare pool still pointed at destroyed mixers (emptied now), and a sound sent
  to a mixer that no longer exists crashed XAudio2 (XAudio2_7+0x28B53) a few seconds after the switch (that send is
  dropped now; the sound plays without that effect).
- If a switch ever waits more than 2 seconds for the game's audio thread, the log records where the thread is and its
  call stack.
