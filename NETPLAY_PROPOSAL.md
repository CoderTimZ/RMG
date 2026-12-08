# Proposal: new netplay for RMG

Status: revision 4. Phases 1–3 are built. Rollback was added as a fourth mode (§17).

## 1. Goals

- Replace RMG's current netplay (mupen64plus-core `netplay.c`, the WebSocket lobby and the simple64/gopher64 server protocol) with a new **peer-to-peer** implementation built on AQZ's design: **clients number their own input frames.**
- Keep the old netplay in the codebase, compiled out by default, with the new code kept separate.
- Two input modes, as in AQZ:
  - **Lockstep:** every emulator sends its own input and waits for everyone else's, never for its own. If one player lags, everyone lags.
  - **Authority:** one emulator writes everyone's frames and sends them to the others. If another player lags, only that player falls behind. **Golf** is authority mode where authority automatically moves to whoever is playing.
- UDP transport with protection against packet loss.
- Bring over RMG's sync features: ROM check (the host sends the game, in memory only, to players who don't have it), core settings, cheats, save files. Add synced memory paks, rumble and the real-time clock.
- A Qt GUI with buttons and fields. No slash commands and no text chat.
- Connections are always peer to peer. **v1 is direct only:** the host shares an address, and the others connect to it.

Not in v1: traversal codes, direct links between every pair of players, lobby, relay server, Transfer Pak, late joining or resyncing mid-game, VRU, raw-data controllers. The design leaves room for the first four (§12). The host can load savestates mid-game (§12). Rollback came later as an optional mode (§17).

## 2. Design summary

| Area | Decision |
|---|---|
| Timing unit | One input frame per **VI**, counted from the core's VI counter |
| Who writes frames | Each input stream has exactly one **authority**, the only client that writes frames for it |
| Modes | **Lockstep** (each player is their own authority), **Rollback** (Lockstep that guesses missing input and corrects the game, §17), **Authority** (one player writes every stream), **Golf** (authority follows the active player) |
| Topology (v1) | Star: everyone connects directly to the host, and the host forwards traffic between guests. Later: every pair of players connects directly |
| Transport | **ENet** (the zpl-c/enet fork, for IPv6) over one dual-stack UDP socket. Input goes unreliable with redundancy and acks; control messages and file transfers go reliable |
| NAT (v1) | UPnP-IGD and NAT-PMP/PCP port mapping on the host, or a port forwarded by hand |
| Core integration | A small set of new hooks in mupen64plus-core, separate from `netplay.c` |
| Sync | The host is the source of truth for settings, cheats, the cartridge save and all memory paks. Only the host writes saves back |
| UI | **Netplay** menu with *Host Game…* and *Join Game…*, plus a **Netplay Session** window that stays open while the game runs |

## 3. Code layout

```
Source/
  RMG-Netplay-New/          new static library, no Qt (std + ENet)
    Packet.hpp              message reading and writing
    Transport.*             ENet host, channels, forwarding between peers
    Nat.*                   UPnP / NAT-PMP / PCP (miniupnpc, libnatpmp)
    Session.*               players, ports, mode, lag, sync, input streams with
                            redundancy and acks, authority, rollback guesses,
                            plugin messages, and the core's callbacks
    Tests/                  the loopback test (RMG-Netplay-New-Test)
  RMG-Core/NetplayNew.*     glue between the frontend, the session and the core
  3rdParty/mupen64plus-core/src/main/netplay_new.*  the core side: sampling,
                            waiting, synced settings and saves, desync hashes,
                            rollback snapshots
  RMG/UserInterface/Dialog/NetplayNew/  Qt dialogs (Host Game, Join Game, Netplay Session)
  3rdParty/enet, miniupnpc, libnatpmp, xxhash
```
(The original plan's separate `Protocol.*`, `InputStreams.*` and `RMG-Core/NetplaySession.*` files ended up inside `Session.*`, `Packet.hpp`, `RMG-Core/NetplayNew.*` and the core's `netplay_new.c`.)

- **CMake:** the existing `NETPLAY` option (the old implementation) now defaults to OFF. A new `NETPLAY_NEW` option defaults to ON. When `NETPLAY` is OFF, the old menu entries, settings page and dialogs are hidden. If both are on (for testing), the old entries are labeled "Netplay (Legacy)".
- `RMG-Netplay-New` doesn't depend on Qt, so a later traversal or relay server can reuse it without Qt.
- All dependencies are small, permissively licensed (MIT/BSD) and vendored.
- **Platforms:** Windows first, then Linux. Everything chosen is cross-platform. Packet priority (qWAVE on Windows as in AQZ, `IP_TOS`/DSCP on Linux) was planned as the only platform-specific code, and isn't built.

## 4. Session model

- **Host:** creates the session and listens on a UDP port, with UPnP/NAT-PMP mapping tried automatically. Source of truth for the ROM, settings, cheats and saves. It sends the game to guests who don't have it. Chooses the mode and port assignments, and starts the game. The lag is set automatically. In v1 the host also forwards frames between guests.
- **The game** goes to a guest who doesn't have it on a third reliable channel of its own, in 32 KB parts compressed with zlib, as fast as the link takes them: ENet's window (raised from 64 KB to 1 MB in this fork's `enet.h`) and its packet throttle decide how much is on the way, and the session keeps only 64 KB more queued behind that, so its other messages to that guest wait only for what's already on the way. The guest checks the size (at most 64 MB) and the MD5 (in the N64's byte order, as the core computes it) before using it.
- **Guests:** connect to the host by typing `address:port`.
- **Ports:** each player owns zero or more N64 ports.
- **Spectators (v1):** a player with no ports. They have no input to send, so nobody ever waits on them, in any mode. They play back everyone's frames with a small buffer and catch up the same way guests do in Authority mode (§7). They receive the same synced files, take part in desync checks, can't pause, and are never written back to. As with players, they have to join before the game starts; late joining comes later (§12). The host can move a spectator into a port, or a player out to spectate, before the game starts.
- The host doesn't write frames because it's the host. Who writes what depends only on the mode (§7).

## 5. Transport

### ENet (MIT)
- Reliable and unreliable channels over **one UDP socket**. Once the later traversal system punches a hole, everything can go through it. A TCP fallback would need its own TCP hole punch, which fails behind many NATs.
- ENet's `intercept` hook lets that socket also carry traversal packets later, which is how Dolphin does it.

### Handling packet loss
- **Input frames** go on an unreliable channel. Each packet carries **every frame the receiver hasn't acknowledged yet**: up to 64 per stream and at most 1,200 bytes in all, below the MTU, so ENet never splits it. The streams take turns adding frames. A frame is 5 bytes per port, uncompressed. The receiver returns its highest contiguous frame for each stream with its own traffic. One lost packet costs nothing, because the next packet ~15 ms later repeats the frame. TCP takes 200 ms or more to retransmit, so it's slower than this.
- **Execution plugin messages:** the host numbers each one and sends its bytes to everyone once, on the reliable channel. Frames carry only the numbers. A machine counts a frame as arrived, and acknowledges it, only once it has the bytes of all the frame's messages.
- **Control messages** (mode and authority changes, settings, start, pause) and **file transfers** (saves, paks) go on reliable ordered channels.

## 6. NAT traversal

- **v1:** UPnP-IGD (miniupnpc), then NAT-PMP/PCP (libnatpmp) on the host, with manual port forwarding as the fallback. Mappings are removed when the session ends. The Host Game dialog shows whether mapping worked and which address to share.
- **Later (§12):** Dolphin-style traversal codes, then direct links between all players, then an optional relay server when peer to peer fails.

## 7. Input model

### Frames
- Frame `F` is the input every emulator uses for all controller reads during VI `F`. It's keyed to the emulated VI count, so it's deterministic however often a game reads the controllers.
- **When input is sampled:** an authority writes frame `F + lag` at the game's **first controller read during VI `F`**, or at the end of VI `F` if the game doesn't read that VI. That makes the sample as fresh as AQZ's poll-based one, while every VI still gets exactly one frame.
- A frame holds, for each N64 port the stream covers, 32 bits of buttons and analog plus an optional pak-change event (§9).
- At VI `F`, the emulator blocks until it has frame `F` for every stream. That's the only place it waits.

### Streams
- Each player has one stream, containing the ports they own. A player can map several local controllers to ports. If two map to the same port, their buttons combine with OR and their analog values combine as in AQZ.
- Internally, authority is tracked **per stream**, as in AQZ. The three modes are presets for how authority is assigned.

### Lockstep mode
- Every player is the authority for their own stream and writes it at `F + lag`.
- **Your own input is used straight away and never travels the network and back.** Other players' input reaches you after one network trip.
- Every emulator needs every stream's frame `F` before running VI `F`, so **the slowest connection or machine sets the pace for everyone**.
- **Lag** is per stream and always automatic; there are no lag settings. About once a second the host sets each player's lag to `ceil((one-way delay to the farthest other player + jitter) / frame time)`:
  - The one-way delay is half the round trip on each leg, since guests reach each other through the host.
  - The jitter margin is ENet's measured round-trip variation per leg.
  - A receiver can absorb part of the delay: it emulates a frame in less than a frame's time and the speed limiter sleeps the rest, so a short wait only replaces some of that sleep. The core times each frame's emulation (without the waits for input or the sleep). Each machine takes the 90th percentile of its last two seconds of frames, and guests report it to the host. Half the spare time is subtracted from the delay of every path into that receiver. On a LAN that makes the lag 0; a slow PC gets more. Until a receiver has played a while, a quarter frame is assumed.
  - The frame time is the game's nominal one from the core (1/60 s, or 1/50 s for PAL), not the measured rate, which drops when players wait and would make the spare time look bigger.
  - Before a game the lag goes straight to that value. During a game it moves one frame at a time: up as soon as it's needed, down only after three checks in a row allow it, so it doesn't flap.
  - Compared with AQZ's `/autolag`, which picks one room-wide lag from the two worst-connected players and measures input polls per second, each player gets their own lag from their own path.

### Authority mode
- One player (chosen by the host) is the authority for **every** stream. Everyone else sends **input updates** (current state, unnumbered) to that player, who writes all the frames and sends them out.
- The authority waits for nobody, so **a slow guest only slows themself down.** Guests play the authority's frames one network trip behind, keeping a small playback buffer for smoothness.
- The authority's own input has no delay, so lag defaults to 0. A guest's input reaches the game after a round trip to the authority, by design.
- **Catching up:** a guest with more buffered frames than its target turns off its speed limiter until it's back on target, as the core's current netplay does (`l_canFF`).

### Golf mode
- Authority mode where authority moves automatically. When a guest presses input (filtered by a per-game mask), they request authority over every stream. When the current authority sees input from the requester, it hands off.
- **Default mode:** sessions for games on the golf list (matched by MD5, each with its own mask; Mario Golf ignores the D-pad and C-buttons) start in Golf mode. Every other game starts in Lockstep. The host can change the mode before or during the game.

### Handing off authority (as in AQZ, plus an explicit frame number)
- `RequestAuthority(stream, requester)` goes to the current authority, which is the only one that can give it up.
- The current authority stops writing and sends `DelegateAuthority(stream, new_authority, last_frame = L)` on the reliable channel.
- The new authority writes from `L + 1`. Each frame number is still written by exactly one client, so the order frames arrive in can't cause a desync.
- The requester holds its input as pending until the handoff arrives, so an early press is delayed, not lost.
- Switching modes mid-game uses the same handoff for each stream, so the host can switch between Lockstep and Authority while playing.

### Pause and players who leave
- **Synced pause:** any player can pause. The pause takes effect for everyone at an agreed frame. Fast-forward stays blocked. Anyone can save a state; only the host can load one, and it loads for everyone (§12). Only the host can change the speed, for everyone (§16).
- **A player leaves:** authority over their stream moves to the host, who writes neutral input from the last frame `L` the host has. In v1 every frame passes through the host, so `L` is unambiguous. Each stream remembers its recent handoffs (who writes from which frame) for frames not yet received by the host. If the departed player took the stream over only recently, the host starts at their first frame instead, because the frames before it may still be on the way from the previous authority. Frames from the departed player that never arrived reached no one else, because the host relays only unbroken runs, so the host writes those as neutral input too. With direct links between players (§12), the host will first ask everyone for the highest frame they hold. Frames never change once written, so taking the highest is safe.
- **The host leaves:** the session ends in v1.

## 8. Changes to mupen64plus-core

All new code goes in one file (`src/main/netplay_new.c`), plus a few call sites:

| Hook | Where | Purpose |
|---|---|---|
| `on_vi(vi)` | next to `netplay_check_sync` in `main.c` | frame boundary: close out frame sampling, wait for the next frame |
| `get_input(port) -> buttons, pak_event` | `input_plugin_get_input` in `input_plugin_compat.c` | trigger sampling on the first read in the VI; return the synced input |
| `rumble(port, state)` | `input_plugin_rumble_exec` | send rumble only to the local controller mapped to that port |
| clock backend | in place of `g_iclock_ctime_plus_delta` (AF RTC, DD RTC) | deterministic time: `session_start_time + VI count × VI period` |
| "netplay active" checks | the existing `netplay_is_init()` checks in `main.c` | widen to `netplay_is_init() \|\| netplay_new_active()` to block fast-forward, turn off `RandomizeInterrupt` and use a fixed memory pak ID seed; a speed factor or speed limiter change goes to the session instead (`request_pacing`, §16), and so does a savestate load (`request_load_state`, §12); saving works as usual |
| speed limiter | `main_set_speedlimiter` | allow catch-up while the new netplay is active |

The frontend sets these up through one new core command (`M64CMD_NETPLAY_NEW_SET_CALLBACKS`, a struct of function pointers). The old `M64CMD_NETPLAY_*` commands stay as they are.

The plan below put most of the sync outside the core, in an `RMG-Core/NetplaySession`. As built, the core does it in `netplay_new.c` (`netplay_new_sync_settings` and the synced storages), with the data from the session:
- **Settings:** before starting emulation, apply the host's values for the session only (`CountPerOp`, `CountPerOpDenomPot`, `DisableExtraMem`, `SiDmaDuration`, `R4300Emulator`, `NoCompiledJump` and RMG's per-game overrides), then restore them afterward. The same goes for whether the game boots through a PIF ROM, and for the RSP plugins' settings that change how the game runs (§16).
- **Saves and paks:** the host's cartridge save and memory paks replace everyone's in memory (`netplay_new_sync_data`); only the host writes them to disk, once the frames that changed them are final.

## 9. Controller paks

Every peer emulates every pak locally from identical data, so only button frames cross the network.

- **Pak type per port:** set before start and synced. **Mid-game switches** (the pak-switch hotkey or a configuration change) go out as a `pak_event` on a frame, so every peer switches at the same VI.
- **Memory pak:** the host's `.mpk` (all four slots) is sent to everyone. All four ports can use memory paks; the current netplay limits them to P1.
- **Rumble pak:** emulated everywhere, but motor commands only reach real hardware on the machine whose local controller maps to that port.
- **Transfer Pak:** not supported in v1. It's forced to "none" with a warning.
- **Also not supported:** raw-data input plugins (they talk to real pak hardware, which can't be made deterministic) and VRU. Raw mode is forced off for the session, with a warning.

## 10. Sync before start

The Netplay Session window shows each item's status for each player (✓ / ⚠ / ✗):

| Item | Source | Rule |
|---|---|---|
| ROM | each player's own file, or the host's sent in memory | MD5 must match; a player without the game gets the host's bytes (what the core opens: a zip's or 7z's ROM unpacked), kept in memory only and never written to disk, then opened by the core from memory (`CoreSetMemoryRom`). Settings, saves and the execution plugin follow the ROM's header and settings as for a file. |
| RMG / core version | each player | must match exactly |
| Core settings | host | applied for the session only, the PIF ROM boot included |
| RSP plugin settings | host | the HLE RSP's and cxd4's (§16), for the game only |
| Plugins | each player | The execution plugin must match. Different RSP or video plugins give a warning (⚠). The video plugins make their RDRAM the same everywhere by themselves: GLideN64 copies nothing to RDRAM and forces its settings that change RDRAM, and Parallel turns superscaled reads off, in every game of the new netplay (§17). Internal resolution stays each player's choice. |
| Cheats | host | reuses `CoreSetNetplayCheats` / `CoreApplyNetplayCheats` |
| Cartridge save (EEPROM/SRAM/FlashRAM) | host | sent to everyone |
| Memory paks | host | sent to everyone |
| RTC | host | the host's start time becomes the session clock |

**Write-back:** only the host writes saves back (cartridge save and memory paks). Guests' files are never touched: they play with the host's saves in memory.

## 11. Desync detection

Every frame, each client hashes its machine's core state with XXH3 (`netplay_new.c`, 32 bits), at the end of the frame:

- **Core state**, at the end of the frame: the CPU's and FPU's registers, HI/LO, CP0 (with Count, and EPC: where the frame's interrupt found the CPU), the event queue (when every pending interrupt comes), the SI's registers and the PIF's RAM. The end of the frame is a point where the dynamic recompiler has written the guest's registers back, the same everywhere. It also holds the execution plugin's state (the `exec` part), from the plugin's `NetplayStateHash` export (0 for plugins without it): its random numbers, the input it saw and its hooks. A plugin's state can split before the game does, and only shows in the game when the plugin uses it, thousands of frames later. In a real Mario Golf game, closing RMG-Input's settings dialog plugged in ports 3 and 4 on one machine; the core then handed the plugin those ports' reads, which reseeded its random numbers there only, and AutoSwing split the games much later. Now the core hands the plugin only the controller reads the game got an answer to (`update_pif_ram`), RMG-Input leaves `Controls[]` alone during a new-netplay game, and such a split raises the alert within 30 frames. The hash costs about 20 µs a frame with Mario Golf's plugin.
- **Memory isn't hashed.** RDRAM and the RSP's memory can hold pixels from the GPU, so a difference there says nothing by itself, and a real split reaches the core state anyway. Hashing RDRAM cost about 0.35–0.56 ms a frame (more on an old CPU) and could only be done at the RDP's full syncs; it was removed.

Guests send their hashes to the host 10 frames at a time, each one three times. The host compares every frame (`CompareHashLocked`):

- **A desync** is a core state that differs in 30 compared frames (half a second), with gaps of fewer than 10 frames where it's the same (a game that updates every 2nd or 3rd frame can differ only in those). Everyone then sees an on-screen message and a ⚠ in the session window naming the first frame whose core state differed, and every machine saves a state dump (once per game). The game counts as back together once its core state has been the same for 120 frames in a row, and everyone hears that too (`MsgDesync` carries an apart flag). Recovery is out of scope.
- **A shorter difference is only logged:** a core state that differs for a moment. The log says where each difference starts and ends (`... differs from yours from frame N`), and every machine logs its hash parts for the first frame (up to 8 times a game, plus every desync), so they can be compared by hand.

Why: a real split in the game spreads to the core state at once and stays there. Different values make the game take other branches, which moves where the CPU is when the frame's interrupt comes and when everything it starts (RSP tasks, audio DMAs) finishes. Pixels a video plugin copies from the GPU differ between graphics cards and resolutions (GLideN64's color copy), and in frames re-run after a rollback, but a game only copies them around or draws them, which runs the same instructions whatever their values. They stay in memory, which isn't hashed. A game that branched on such a pixel (a lens flare hidden by a depth pixel, say) would show for a frame or so at a time, under the 30 frames. Whack-a-mole exclusions of memory ranges aren't needed.

Measured on two copies on one PC (core and memory parts of every frame, compared offline):

| Run | Frames | Core state differed | Memory differed |
|---|---|---|---|
| Mario Golf, GLideN64 at 1x and 4x, color copy on: title, page flips, menus, a course | 9,066 | never | most frames, 28–38 pages (the frame buffers at 0x390000–0x3FC000 and the page-flip capture at 0x2E8000–0x30C000) |
| Mario Kart 64, the same: menus, race start | 4,200 | never | in the frame buffers |
| Mario Golf, 20 frames of stick input only the guest's game saw, on the course | 2,613 after it | every frame from the first | 86 pages at some point (38 without it) |
| Mario Kart 64, 10 frames of stick input only the guest's game saw, in the race | 2,543 after it | every frame from the first, but one | 78 pages at some point |
| Parallel at 1x on both, Rollback with the self-test on both | 13,391 | never | never |
| Mario Golf, Parallel RDP + RSP at 1x and 4x, Golf mode, shots played (gameplay values equal throughout) | 9,075 | never | never |
| The same in Rollback with 40 ms of delay each way (the guest re-ran 501 frames, the host 221) | 9,063 | never | never |
| Mario Golf, GLideN64 at 1x and 4x, Rollback with 40 ms of delay, shots played, with the episode rule (the guest re-ran 555 frames, the host 223; gameplay values equal throughout) | 9,069 | never | most frames |
| Mario Golf, GLideN64 at 1x and 4x, Rollback with 40 ms of delay each way (the guest re-ran 839 frames, the host 252) | 4,555 | never | most frames |

(The memory column is from when memory was still hashed.)

The game's own values were the check on the hash, apart from it. In the 1x/4x Mario Golf run, the MarioGolf64 plugin's gameplay words (the players' strokes and scores at 0x801B71EC, the current player, the power cursor, the shot power, the time) were logged every frame on both copies and stayed equal for all 7,288 frames, so its memory differences were cosmetic. In the injected run the alert came at the injected frame, 2400, and the paired dumps 30 frames later differ in 28 gameplay words outside the frame buffers, among them two at 0x1B879C and 0x1B894C that differ by exactly 0x80 (very likely the aim direction). Turns and strokes stayed equal at first, which is why a handful of watched values wouldn't have caught it that quickly.

So the set of differing pages never needed watching: the core state tells real from cosmetic on its own, within a frame.

A subtle physics split, the realistic case: Mario Golf's ball in flight, nudged on one copy at frame 2800 (`RMG_NETPLAY_NEW_TEST_DESYNC=2800,w800DAF30+n`), two copies at 1x, Golf mode, about 6,400 frames after it. The ball's position is at 0x800DAF30 (x, y, z; y is negative upward); the word for where it last came to rest is just before it, at 0x800DAF24. No velocity is stored next to it: the game seems to compute the flight from the shot's launch values and pulls this position back to that path.
- **Smallest change (one float step, about 0.0001 units):** the position was the same again 3 frames later, and the ball came to rest at the same spot, with the same turn order and strokes for 8 shots. But the game's threads now ran at slightly different times: the core state differed on every other frame from frame 2801 to the end, and three words of RAM stayed different (0x800E4EA8/AC, a flag, and 0x800E4F9C, a saved code address). The check alerted at frame 2834.
- **About 4 units:** the difference shrank by a fifth every 2 frames and was gone by frame 2820; the rests, turns and strokes were again the same. About 1,300 words of RAM differed 40 frames later (among them the camera and the display lists), 10 pages at the end. The check alerted at frame 2831.
- In both, memory first differed in the frame of the nudge (page 0x0D8000), and 13–18 pages followed the next frame (0x0B4000–0x1B8000).

So a nudge too small to change anything visible still split the two machines' timing for good, and the check caught it within about half a second. Whether that timing split would later change the game (a game that seeds its randomness from the CPU's timer, or a lag frame on one machine only) isn't known; Mario Golf showed nothing in 6,400 frames. A split in the launch itself, through the game's own input: in Lockstep (where scripted input lands on the same frames every run), the guest's game saw player 1's stick pushed during aiming, at frame 1890, before the shot. The game's launch values (power, angle, spin) weren't found as plain numbers in memory: the flight seems to be computed from values the swing sets, and the obvious candidates were the camera and display lists. Pushing the stick changes them the way a player would.
- **Stick 16 for 1 frame:** inside the game's dead zone. Only the input register differed, for that frame; nothing in the game changed, and there was no alert.
- **Stick 80 for 3 frames:** the aim moved about 1.4 units, the ball left the tee around frame 2066 on a path up to 25 units apart and came to rest 12 units away, and every resting spot after that differed. Strokes and scores differed from frame 2367 (8 s after), the turn and power words from 2374. 60 pages differed 60 frames after the push, 84 at the end. The check alerted at frame 1919, 29 frames after the push, before the ball was struck.
- Pushing the shot-power word (+1, its smallest step) between the power lock and the strike changed nothing about the ball; the core state differed for about 15 s (an alert at frame 1973), then the two games were the same again in every part, and the check said so ("back in sync").

This is why a run of differences allows short gaps: a 30 fps game that has split often differs only every other frame.

**What the rule assumes**, and what would break it. The thresholds come from these, not from the games tested; the Mario Golf and Mario Kart 64 values above were only the oracle, and nothing in the check is per game.
- *A real split changes what the game does, and keeps changing it.* The CPU then takes other branches, which moves EPC, Count-relative events and registers. A split that stays in memory the game doesn't branch on (a counter that's never shown or compared, say) isn't seen until it is used; until then it isn't seen at all.
- *Cosmetic data changes what the game does only for a moment.* GPU pixels and depth are copied or drawn, and branches on them (a lens flare test) last a frame or so. A game whose logic reads the picture every frame for something that persists would break this. One example is a photo grader that looks at pixels for as long as a photo is on screen. That is a real split between machines with different GPUs or resolutions, so an alert is right, though it happens only with the color copy on.
- *Every player runs the same emulation:* the same core and CPU emulator setting, the same RSP plugin type (HLE vs LLE changes how long tasks take) and the same video plugin. Mixing these splits timing all the time, and the check reports it, which is right, since such games do drift.
- *The core state is taken where it's whole.* At the end of each frame the dynamic recompiler has written the guest's registers back. Two copies, one rolling back all the time, never differed there (13,391 frames, Parallel, self-tests on both).
- *Timing alone counts.* A split that only moves when the game's threads run (the 1-step ball nudge) is reported even if nothing visible changes. It's real machine state that a game seeding randomness from the CPU's timer, or dropping a frame on one machine only, would turn into a visible split.
- *Half a second is longer than any cosmetic moment and shorter than anything a player notices.* A cosmetic branch is part of drawing one picture; a game that kept branching on a cosmetic value for longer (or again and again, less than 2 s apart) would be reported.
- *Separate cosmetic blips don't add up.* A run ends at the first 10 equal frames, so blips a second apart are each judged alone. Gaps under 10 VIs cover games that update at 20 fps or faster; a game that updated less often than every 10 VIs could split without ever making a run of 30.
- *Two seconds of exactly the same core state means the games are the same again.* The core state holds every register, the CPU's timer and where its interrupt found it, and when every pending event comes; two machines that still differ in anything the game uses don't match on all of that for 120 VIs in a row by chance.

### Desync diagnostics

When a game drifts apart, two things help find where:

- **The hash's parts.** The core keeps the parts of its last 128 frames: the core state parts (`gpr fpr hilo cp0 queue si pif exec`) and the RCP's registers (outside the hash). When the host asks (where a difference starts, and at a desync), every machine has the core log that frame's parts once, through the netplay callbacks' `log_hash_parts`; the host tells the others with `MsgDesync` (its third field 2: log only). The lines go into the log file: one line per frame: `Netplay: desync parts of frame N: hash xxxxxxxx, core gpr ... exec ..., rcp mi ... dp ...`. A frame waits until this machine has a final hash for it (a spectator that's behind, or a frame run with guessed input in Rollback). If the frame has left the history, the log says so.
- **A state dump.** On a game's first desync only (however often it drifts apart and back afterwards; a difference that isn't a desync saves nothing), every machine saves its whole state at the end of the same frame, as a normal m64p savestate (gzip), which RMG can load outside netplay (System > Load..., with the same game) to look around in, or which can be unpacked with gzip and compared byte by byte. The host asks for it by putting a mark into the next frame of its own stream (the stream execution plugin messages use; the first stream if the host plays no port): the top bit of the event byte on the stream's first port, beside the pak switch in the lower bits (§9). Nobody runs a frame before it has arrived, except as a guess, which never carries the mark, so that frame is the earliest one nobody has run yet, and every machine, spectators included, sees the mark when it runs it. Like a pak switch, the request goes to the stream's authority with `MsgEvent`, so in Authority and Golf mode the player who writes the host's stream marks its next frame. The wire format is unchanged. At the end of every frame the core asks `state_dump_path` whether to save the state; the session answers with a path for the game's first marked frame, `RMG-desync-<date_time>-frame<F>-<player>.st` in the log folder, and logs it. The core saves at the first point after the frame's end where a rollback snapshot would be safe (RSP halted, RDP idle, CPU and execution plugin not in the middle of anything), which comes at the same point of the game everywhere, with the normal savestate writer in the background; saving changes nothing in the machine. A state the host loads (§12) loads at the same point, right after a dump of that frame and before the frame's rollback snapshot. In Rollback, other players' input in the marked frame may have been guessed: every run of the frame saves again over the file, and a rollback to that frame or before cancels a save that hasn't happened yet, so the file is from the final run. If the game ends before the frame is final, the file stays, and the log says it may not be the final one.

To pair them up after a desync: in each player's log folder, the newest `RMG-<date_time>.log` has a `Desync:` line, the `Netplay: desync parts of frame N` lines and a `Saving this machine's state at the end of frame F ... to <file>` line; the dumps of the same desync share `-frame<F>-` in their names. For testing, a build with `NETPLAY_NEW_TESTS` on:
- `RMG_NETPLAY_NEW_TEST_DESYNC=f` (or `f,address`) changes a byte of RDRAM at the end of frame f on that machine: a difference in memory the game doesn't use, which the check doesn't see;
- `RMG_NETPLAY_NEW_TEST_DESYNC=f,i<buttons>[,n]` flips those BUTTONS bits (hexadecimal, the stick too) of the first port's input that machine's game sees, for n frames: a real gameplay split, as if an input arrived wrong;
- `RMG_NETPLAY_NEW_TEST_SCRIPT=file` presses buttons on the first controller from a script (`start end buttons`, or `R start period length buttons`), to get somewhere particular in a game.

The core state is taken at the frame's own end; nothing in it depends on how far a GPU plugin has got.

**The host's FPU settings.** The x64 recompiler does the game's float math with the host's x87 FPU and sets its control word only when the game writes FCR31, so if something else on the emulation thread changed it (a GPU driver, or an overlay such as Steam's, OBS's or Discord's hooked into presenting a frame), that machine's floats would round differently. Every build logs the x87 control word and MXCSR (without its exception flags, which arithmetic sets) at the first frame of a game (`Netplay: FPU state: x87 CW 037f, MXCSR 9f80` on the test PC) and, as a warning, whenever either changes, with the frame and the old and new values. The current values are also on each desync log line and beside each state dump. They're host state, not part of the hash; comparing two players' logs shows whether they differed or changed mid-game.

## 12. Later

In rough order:
1. **Traversal codes (Dolphin-style):** the host registers with a small traversal server and gets a code. Guests type the code, the server introduces the two sides, and they hole-punch directly. The server never carries game traffic.
2. **Direct links between all players:** every pair of players hole-punches, and frames go straight to each player instead of through the host. Receivers keep whichever copy arrives first, since frames are numbered and never change. Control messages stay ordered through the host. The automatic lag keeps working the same way, since each player's lag already covers the path to the farthest player receiving their frames. Two parts change: each pair's delay must come from that pair's own measured round trip and jitter, which guests report to the host, instead of the two legs through the host. And it has to be the faster of the direct path and the path through the host, since either copy can arrive first and a pair that can't connect directly still goes through the host.
3. **Fallback relay server:** used only for a pair of players that can't connect directly.
4. **Lobby:** a list of open sessions. Connections would still be peer to peer.
5. **Savestates mid-game, late join and resync:** one mechanism covers all three. A player (by default the host) loads a savestate, it's serialized in memory, sent to everyone, and every machine loads it at an agreed future frame. A guest joining a game in progress gets the same thing: the current state plus the input history from that frame. Frame numbers keep counting through a load and input stays indexed by frame, so nothing else in the input model changes.
   - **Built: the host's savestate loads.** The host loads a state; it's sent to everyone in compressed parts on the game channel and checked by MD5. Once everyone has it, it's scheduled like an execution plugin message and every machine loads it at the end of the same frame, once that frame is final, at the same safe point as the state dumps and rollback snapshots (§11). Core API `0x010B00`: `request_load_state`, `load_state`, `state_loaded`. Late join and resync are still to come and can reuse it.
6. **Rollback (optional mode):** built; see §17. The notes below are what phase 1 prepared for it. Instead of waiting for a frame that hasn't arrived, predict it (repeat the last input), keep running, and when the real frame arrives and differs, load the in-memory savestate from that frame and re-run to the present. Phase 1 is built so this can be added without redesigning it:
   - Input frames are kept for the whole game, indexed by frame number, and never rewritten, so re-running a frame reads exactly the same input.
   - The core samples local controllers once per frame and tracks that separately from the emulated frame, so going back in time never samples twice.
   - Rumble, the RTC and saves are derived from emulated time or synced data, not wall-clock events, so re-running frames produces no extra side effects. Rumble during a re-run will need to be suppressed when rollback is added.
   - Waiting lives in one place (`get_input`), so a rollback policy replaces "wait" with "predict, record the prediction, and check it later."
   - Still needed when it's added: fast in-memory savestates in the core, a way to run frames without rendering or audio, and a per-frame hash to verify re-runs (the self-test hashes RDRAM by page itself).
7. Transfer Pak, host migration.

## 13. GUI (Qt)

As built:

- **Netplay menu:** *Host Game…*, *Join Game…*, *Show Session*.
- **Host Game:** nickname; game (a list of the ROM browser's games, starting with the one hosted last); UDP port; "Ask the router to forward the port (UPnP / NAT-PMP)" checkbox. The session window then shows the addresses to share (LAN, global IPv6, and the router's public IPv4 once port mapping worked).
- **Join Game:** nickname; host address (a name, IPv4 or IPv6 address, with or without `:port`).
- The dialogs remember the nickname, port and port mapping choice; there's no netplay settings page.
- **Netplay Session** window (stays open while the game runs; can be minimized):
  - **Players:** name, ports P1–P4 (the host ticks them, before a game), lag, ping, whose computer writes their input, and a status (§10) with the reason as its tooltip.
  - **Mode** (host): Lockstep / Rollback / Golf / Authority (choose the player), changeable mid-game. Defaults to Golf for games on the golf list, otherwise Lockstep. Rollback shows "(unavailable)", with the reason as its tooltip, when a player's setup can't roll back (§17).
  - **Lag:** shown per player for information; it's set automatically. Shown in Lockstep and Rollback, the modes where every player writes their own input.
  - Buttons: *Start* (host), *Pause*, *Leave* / *End Session*, and a log.
- **While playing:** on-screen messages through RMG's existing OSD ("Waiting for Alice...", "Netplay: Bob left; their controller is idle now", "Netplay desync: ...", "Paused by Alice").

## 14. Protocol sketch

Reliable channel: `Hello(protocol, name, version, rsp, gfx, execution plugin, rollback problem)`, `Welcome(player id)`, `Reject(reason)`, `State(game, game size, mode, authority, golf mask, players with receiving %)`, `GameAck(sending, parts)`, `Status(has game, plugins, rollback problem)`, `Start(cheats, mode, owners[4], authorities)`, `Sync(kind, data)`, `PortInfo(paks)`, `PortTable(4 × present, pak)`, `GameEnded(reason)`, `End(reason)`, `RequestAuthority(stream, to)`, `Delegate(stream, to, first frame)`, `Pause(paused, who)`, `Desync(player, frame)`, `Event(stream, port, pak)`, `Busy(µs)`, `Message(stream, number)`, `NewMessage(data)`, `MessageBody(number, pacing, data)`.

Unreliable channel: `Frames(streams × (player, first, frames, message numbers), acks, players' frames)`, `InputUpdate(stream, sequence, buttons)`, `Hashes(first frame, 32-bit hashes)`.

Game channel (reliable, ordered, separate): `GameInfo(sending, MD5, size, part size)`, `GamePart(sending, index, compressed, data)`.

The protocol version (now 14) is checked at `Hello`.

Each message carries a protocol version at `Hello`, so traversal, direct links and the lobby can be added later without breaking v1 sessions with each other.

## 15. Phases

1. **Core hooks and Lockstep:** direct connection to the host, star topology, per-VI frames sampled at the first read, manual and auto lag (the manual lag was later removed; the lag is always automatic), spectators, ROM, settings, cheats, cartridge save and memory pak sync, write-back on the host, Host/Join/Session dialogs. Windows.
2. **Authority and Golf:** delegation, mode switching mid-game, golf rules and masks, catch-up, synced pause, handling players who leave.
3. **Polish:** rumble routing, synced pak switching, desync detection, UPnP/NAT-PMP, Linux.
4. **§12** items as you prioritize them.

## 16. Decisions from review

- Only the host needs the game: a guest without it (by MD5) is sent it as soon as it says so, kept in memory for the session only, and the game can't start until everyone has it, received or their own.
- Frames are per VI.
- Lockstep, Authority and Golf modes, as in AQZ. Golf-list games start in Golf; all others start in Lockstep.
- v1 is direct connection only. Traversal codes and direct links between every pair of players come later. Connections are always peer to peer, with at most a fallback relay.
- The host is the source of truth for all saves, including every memory pak slot, and is the only machine that writes them back.
- No Transfer Pak in v1.
- Differences in video settings that write to RDRAM give a warning, not a block.
- Spectators are in v1.
- Windows first, then Linux.
- IPv6: the network library is zpl-c/enet (ENet with dual-stack IPv6). The host listens on IPv6 and IPv4 at once, guests try a name's IPv6 addresses first, and the session window lists global IPv6 addresses to share (no NAT, so often no port forwarding).
- Rollback may be added later as an option of this system (not RMG-K's); phase 1 keeps the design ready for it (§12).
- The host's savestate loads are synced; late joining can reuse that mechanism (§12).
- Rollback is a fourth mode in the list, next to Lockstep (§17). Its window is 8 frames, and the automatic lag covers 3 frames less of the delay than in Lockstep (50 ms).
- Rollback is blocked when anyone uses an execution plugin that can't save its state. One that exports NetplayStateSize, NetplaySaveState, NetplayLoadState and NetplayDropState rolls back with the game. It's also blocked with a video plugin that can't save the RDP's state (angrylion). Parallel's superscaled reads used to block it too; Parallel now turns them off in every game of the new netplay. Parallel's upscaling itself was blocked at first and is allowed now: the self-test is exact at 4x (§17).
- GLideN64 copies nothing to RDRAM in any game of the new netplay (§17), so it works with every mode, Rollback included.
- The frame buffers are restored exactly too, not only the game's own memory. That turned out to cost little once the plugin state was found (§17).
- Settings the old netplay guards, or that each player had their own of (2026-11-28):
  - **PIF ROM boot:** every machine boots as the host does. The settings sync carries `pif_rom` (0 for the HLE of the boot code, else a hash of the PIF ROM). A guest drops a PIF ROM it loaded when the host has none, and a guest without one ends its game with a message when the host has one; a different PIF ROM only gives a warning. A guest's RMG loads its PIF ROM whatever its own CPU emulator, since the game runs with the host's. The PIF ROM's memory is cleared when nobody boots through it (an earlier game's stays there otherwise). Not tested with a real PIF ROM.
  - **RSP plugin settings:** the session compares only the plugins' names, so the core syncs the HLE RSP's `DisplayListToGraphicsPlugin`, `AudioListToAudioPlugin` and `RspFallback` and cxd4's `DisplayListToGraphicsPlugin`, `AudioListToAudioPlugin`, `WaitForCPUHost` and `SupportCPUSemaphoreLock` (`M64P_NETPLAY_NEW_SYNC_RSP_SETTINGS`). The fallback is sent as a file name, which a guest looks for in its own fallback's folder. The plugins read these when the RSP is initiated, so a guest with different values initiates its RSP again with the host's and puts its own back in the config right after: nothing is saved. GLideN64's depth settings aren't synced (deferred).
  - **Speed:** a game of the new netplay starts at 100% with the speed limiter on, whatever an earlier game left them at.
- The host can change the speed factor and the speed limiter during a game, the usual way (the System menu, RMG's and RMG-Input's hotkeys); a guest can't, and their menu items stay off (2026-11-28):
  - Every change goes through the core's `M64CORE_SPEED_FACTOR` and `M64CORE_SPEED_LIMITER`, which in a game of the new netplay don't change anything themselves: they ask the session (`request_pacing`, API 0x010900). On a guest the session says no. The core's own speed hotkeys (speed up and down, fast-forward, its limiter toggle) stay blocked.
  - The session switches to Lockstep first, if it isn't in it: in the other modes a machine runs on without waiting for the others (on guesses in Rollback, on one writer's frames in Authority and Golf), so a faster one would leave the rest behind. In Lockstep everyone runs as fast as the slowest machine and the network allow.
  - The host sends the new speed factor and limiter as a message, like an execution plugin's, marked as pacing (`MessageBody(number, pacing, data)`, protocol 12). It applies at the end of the same frame on every machine, `MessageDelayFrames` after the frame that carries it (the core asks with `pacing` after the plugin's messages, not in re-run frames). The plugin doesn't get it.
  - When the host switches to Rollback, Authority or Golf, the session sends 100% with the limiter on the same way, if they were changed.
  - They can't desync: the speed factor only changes the limiter's sleep and the audio plugin's resampling, and the limiter only whether the core sleeps. Neither is in the hash, a rollback snapshot or the emulated machine, and the RTC follows the frame count, not the clock.
  - Not done: the automatic lag still counts a frame as 1/60 s, so above 100% (or with the limiter off) a WAN game's Lockstep waits more on the network than it needs to.
  - **VSync** is off in every game of the new netplay, as in the old: RMG's video extension ignores the plugins' swap control (GLideN64, angrylion), and Parallel turns its own off. This may be revisited.
  - **Bio Sensor pak:** off in netplay (it beats with each computer's own clock).

## 17. Rollback

### The mode
- **Rollback** is a fourth mode. Every player writes their own input, as in Lockstep. But when a frame of another player's input hasn't arrived, `Session::GetInput` **guesses** it instead of waiting: the player's last known input, with no pak switch. Spectators never guess; they have no input to feel late.
- A frame keeps the value it was first given for the whole run (`Stream::used`), even if the real frame arrives halfway through. Anything at or above a stream's `count` counts as not final, even when that frame is known. This also covers `TakeOverLocked`, which drops and rewrites the host's frames past `count` when a player leaves.
- When `count` moves past a used frame, the value used is compared with the real frame (buttons and pak event). The first wrong frame is kept until the core next asks.
- **Window:** a frame is guessed only within 8 frames (`RollbackWindow`) of the newest snapshot at or before the first frame that isn't final. Past that the game waits, as in Lockstep, with the same "Waiting for X" notice. The check is against the snapshot, not only the first unfinal frame: after a stretch in another mode the newest snapshot can be old, and guessing from it once made a single wrong guess re-run 167 frames.
- **Lag:** the automatic lag (§7) covers 3 frames less of the delay in Rollback (`RollbackHide`, 50 ms); guessing covers the rest. On a LAN it's 0.
- **Time sync:** nothing makes a machine wait while it can guess, so a slightly faster machine would drift ahead and guess all the time. Every Frames message carries the frame each player is at. A machine estimates where the others are now (their last report, plus the time since, plus the one-way delay). If it runs more than a frame ahead on average, it asks the core to hold its speed limiter back 1 ms that frame (`M64P_NETPLAY_NEW_SLOW_DOWN`).
- The host can switch into and out of Rollback mid-game. Guesses that are still open are checked either way.
- **The host's savestate loads (§12):** nobody guesses past the frame a state loads at, so it loads only once that frame is final, and the load drops all snapshots (nothing goes back to a frame before it).
- **Blocks** (`Session::CanRollback`, also checked by `CanStart` and `SetMode`):
  - An execution plugin that can't save its state: it keeps state of its own that a rollback couldn't restore. A plugin that exports the four state functions has its state saved with every snapshot and restored with it, and works with Rollback. The core checks this too and never takes snapshots with a plugin that can't, so a session in Rollback then behaves like Lockstep. The session window checks the same four exports.
  - A video plugin that can't save the RDP's state (angrylion).
  - Parallel's superscaled reads used to be a block: they give the game pixels made from the upscaled copy of RDRAM that Parallel keeps on the GPU (16 times RDRAM's size at 4x), which a rollback doesn't save, and players whose upscaling differs could desync in any mode. Parallel now asks the core's `NetplayNewGame` and turns superscaled reads off in every game of the new netplay, so the game reads only native RDRAM. At worst a frame after a rollback shows upscaled pixels from the abandoned frames.
  - Each machine works out its own problems (`CoreGetNetplayNewRollbackProblem`) and tells the host (`PlayerInfo::rollbackProblem`).

### GLideN64
- GLideN64 draws into its own buffers on the GPU and copies them into RDRAM (at each full sync, or a frame or two late in its double and triple buffer modes). A restore doesn't touch those GPU buffers, or GLideN64's records about them, so re-run frames can copy different pixels than the first time. The copied pixels also differ between machines without any rollback: GLideN64 draws with the GPU's shaders, so they can differ between graphics cards, and the copy scales its buffer down to the game's resolution, so they differ between players at different resolutions.
- None of that reaches the game's logic in the games tested: the game copies the pixels around or draws them (Mario Golf copies the captured screen to 0x2E8000–0x30C000 for its page flips), which runs the same instructions whatever their values. So GLideN64 runs as upstream, with each player's own settings and GLideN64's per-game settings, in every mode, and the desync check (§11) counts only differences that reach the core state. Measured: Mario Golf and Mario Kart 64 at 1x against 4x, color copy on, never differed in the core state, while their memory differed in 28–38 pages most of the time.
- History: 876abbdf turned the copy off in every game of the new netplay, and 975005b4 and the review fixes forced GLideN64's other settings that change RDRAM (frame buffer emulation, software depth, clipping, the plain aspect modes, `fbInfoDisabled`, no auxiliary copy, no `hack_subscreen`), drew every display list while the window was resized or the settings were open, and rebound the images after a resize. That made RDRAM exact, but it broke Mario Golf's page flip (white) and Mario Kart 64's menus after a resize, and diverged from upstream. All of it is reverted; the core's `NetplayNewGame()` is now only used by Parallel.
- Depth: Mario Golf's per-game settings turn the depth copy off; with them, its page flip shows the picture. A player who turns per-game settings off gets the software depth render, which draws over the captured picture (a white page flip, cosmetic) and makes the lens flare's one depth pixel differ from a player with depth off. The flare is cosmetic too; if a difference like it ever made the game take other branches for long, the check would call it a desync, which is right, since timing then differs.
- The RDP's settings (scissor, modes, colors, images, tiles) and TMEM carry over from one display list to the next, and a snapshot must hold them: a frame run again has to start with the settings it had the first time, not the ones later frames left. Mario Party 3's first display list (frame 23) fills its frame buffers relying on the power-on scissor of 0, which draws nothing; re-run after a rollback, the scissor later frames set made the fill land. Fixed in both plugins:
  - GLideN64 exports `RdpStateSize`/`SaveRdpState`/`LoadRdpState`: its `gDP`, `gSP`, TMEM, VI info and whatever's left of a partial LLE command (24.6 KB, a plain copy; MK64's snapshot takes 0.23 ms). On load it binds the color and depth images `gDP` has, since its current buffers are still the ones the abandoned frames bound.
  - Parallel replays the last command of each setting on restore, starting from all-zero commands for every setting, so settings a game hasn't set yet go back to power-on values.
- The self-test counts a re-run frame that differs in memory alone (RDRAM pages, the RSP's memory or the DP registers) apart from one whose core state or execution plugin state differs, like the desync check: `Rollback test: N of M re-run frames differed so far, K more in memory only`. Only the first count is a failure. With GLideN64's color copy on, the second one counts the pixels re-run frames copy differently. Mario Golf at 4x, host alone, every 7 frames: 0 of 12,000 re-run frames failed, 10,368 differed in memory only (frame buffer pages, 0x390000-0x3FC000).

### Snapshots (core, `netplay_new.c`)
- A snapshot is the m64p savestate written to memory (`savestates_rollback_save`/`load`), without compression and without the 8 MB TLB lookup tables. They are rebuilt from the TLB only if it changed.
- Restoring compares RDRAM with the snapshot 4 KB page by page, copies back only the pages that changed, and invalidates only those in the code cache, at their KSEG0, KSEG1 and TLB-mapped addresses. If the TLB changed, everything is invalidated. The CPU is pointed at the restored PC only after the invalidation, or the cached interpreter could run stale code from the first block.
- Kept beside the savestate:
  - the save files (EEPROM, SRAM, FlashRAM, memory paks);
  - pak switching (`Controls[]`, `g_dev.controllers`, the input backend's switch state, `l_paks_idx`);
  - the cheats' VI counter;
  - the AI's DMA addresses;
  - this file's frame state.
- **Plugin state:** what made rollback exact. Each part is an optional plugin export, so other plugins just don't hand anything over.
  - Video: `RdpStateSize`, `SaveRdpState`, `LoadRdpState`, plus `WaitRdpIdle`.
  - RSP: `RspStateSize`, `SaveRspState`, `LoadRspState`.
- **Parallel RDP's state:**
  - **The noise seed.** Its dithering and the combiner's noise input are seeded from the number of primitives drawn so far (`base_primitive_index`). After a rollback that count still included the abandoned frames, so dithered pixels came out different. This was the hard one to find.
  - The hidden 9th bits of RDRAM (coverage) and TMEM, copied through the GPU (about 4.4 MB).
  - The RDP's settings, kept as the latest command of each kind (modes, combiner, scissor, colors, images, the eight tiles; a load counts as setting its tile's size) and replayed after a restore.
  - The command parser's unfinished command and the area drawn since the last full sync, which sets the DP interrupt's timing.
- **RSP registers:** they carry over from one task to the next on real hardware too, so microcode can read what the last task left. Parallel RSP hands over its scalar and vector registers, flags, accumulators and divide state. cxd4 hands over the same plus its polling counters.
- **When:** at the end of `gen_interrupt`, where savestates are saved, for the frame that just started, if the session asks for it. It asks only for frames that might be guessed: a frame whose input had all arrived can't be guessed wrong. The state must be whole:
  - no RSP task running, and the RSP halted;
  - not in the CPU's unsafe state;
  - the RDP not in the middle of its commands.

  Otherwise the snapshot moves to a later interrupt, as long as the game hasn't read the controllers yet that frame. If it has, that frame gets no snapshot and a rollback goes further back. The ring holds 12 snapshots.
- **Restore:** at the end of `gen_interrupt` too, never inside a PIF/SI callback. It waits for the GPU first, so nothing from the abandoned frames lands afterwards.
- **Not from inside an instruction:** `gen_interrupt` is also called from inside some instructions and memory accesses (`MTC0` to Status or Count, `ERET`, a write to the MI's interrupt mask). With the dynamic recompiler, the compiled code that made that call still holds guest registers in host registers, and writes them back after the call. A restore there was overwritten by them, and a snapshot there could miss them.
  - `ERET` and the MI write now flag the unsafe state while they call `gen_interrupt` (`INTR_UNSAFE_CALL`), as `MTC0` already did. Snapshots skip it, and so do normal savestate loads.
  - A restore that falls there waits for the next interrupt check outside any instruction, and adds a `CHECK_INT` event at the current count so that comes right away. The event only exists in the abandoned timeline, since the restore replaces the event queue.
  - Found with the self-test: Mario Kart 64's attract mode diverged after about 31,800 frames, then crashed into noise. The first wrong value was one register that its exception handler saved after a restore that had happened inside `MTC0` (the restored `t0` was overwritten with what the abandoned timeline had in that host register). The cached interpreter, which keeps no guest registers in host registers, was exact.

### Re-running frames
- Re-run frames:
  - aren't shown (`UpdateScreen` is skipped; the RDP still draws, since games read what it writes);
  - aren't played (no samples pushed, and the audio format change waits for a live frame);
  - aren't timed or paced;
  - aren't sampled again (sampling is tracked apart from the emulated frame);
  - don't rumble (the last motor state per port is sent once the re-run catches up).
- **Save files on disk:** writing waits until the frames that changed them are final. The host writes the live copy when everything emulated is final, otherwise the copy in the newest snapshot of a final frame (`flush_saves`).
- **Desync hashes:** the core still hashes every frame, re-runs included. The session keeps a hash provisional until its frame is final, so a guessed game is never compared. A rollback replaces the provisional hashes with the re-run's. Pixels GLideN64 copies differently in re-run frames show only in memory, which isn't hashed (§11).

### Parallel: skipped frames
- Parallel skips a frame when VSync is off and no swapchain image is free. A skipped frame had no scanout, which is what submits the RDP's batched GPU work, but it still ended the frame, and ending a frame waits for every command buffer to be submitted. When the command thread had a batch open, that wait never finished and the game froze. The skipped frame now asks the command thread to submit (`processor->flush()`).
- Not caused by rollback (it came with dropping frames instead of waiting for one), but the self-test runs without the speed limiter, so it skipped frames all the time and froze within 2,000 frames, more readily at 4x.

### Cost (Mario Kart 64, Parallel RDP and RSP at 1x)
- A snapshot takes about 1.4 ms, and one is taken every frame while guessing. About 0.7 ms of that is the GPU part (hidden bits and TMEM). Without it about 1 in 1,500 re-run frames came out different.
- A restore takes about 1.6 ms, plus re-running the frames back to back.
- **Measured without the self-test's checks** (`RMG_NETPLAY_NEW_ROLLBACK_TEST_CHECK=0`, a timing mode since removed from the core; a rollback every 20 frames going back 1, 2, 4 and 8 frames in turn, limiter off; Mario Kart 64's attract mode at 1x; about 18,000 frames with the recompiler and 12,000 with the cached interpreter):

  | | Dynamic recompiler | Cached interpreter |
  |---|---|---|
  | Live frame with its snapshot | 3.4 ms (snapshot 0.9) | 5.7 ms (snapshot 1.25) |
  | Rollback 1 frame back (restore to caught up) | 3.7 ms | 6.4 ms |
  | 2 frames back | 6.8 ms | 11.3 ms |
  | 4 frames back | 13.3 ms | 22.0 ms |
  | 8 frames back | 26.3 ms | 43.7 ms |

  A re-run frame costs about as much as a live one (it takes a snapshot too); the restore itself is a fraction of a millisecond on top. At 60 VI/s a frame has 16.7 ms, and the frame a rollback happens in also runs itself, so a rollback goes unnoticed up to about 3 frames back with the recompiler (4 is right at the edge) and 1–2 with the cached interpreter. Deeper ones make that frame late by the difference; the limiter keeps absolute time, so the next frames catch up.
- Measured and rejected: waiting for the GPU after every RDP command list made re-runs exact for the wrong reason and cut the speed to a third (22 VI/s). Waiting at every frame's end didn't help.
- A possible later saving: copy the hidden bits and TMEM into a GPU buffer per snapshot instead of reading them back to the CPU. That saves the transfer and the CPU copy (maybe 0.4–0.6 ms), but not the GPU wait, which RDRAM needs anyway. About 100 lines, mostly in Parallel.

- **GLideN64 + HLE RSP** (same measurement, copies off): a live frame with its snapshot 1.1 ms (snapshot 0.23), a rollback 1 frame back 1.2 ms, 2 back 2.2, 4 back 4.0, 8 back 7.5. Even the whole 8-frame window fits in one frame with room to spare, about 3× faster than Parallel.

### Testing
- **Loopback test** (`RMG-Netplay-New-Test`):
  - Its stand-in core snapshots, rolls back and re-runs like the real one, and a scenario passes only if every machine ends with the same input on every frame and no desync is reported.
  - Rollback scenarios: lag 0 with a pause; 25 ms each way with the automatic lag; a player leaving; switching Rollback → Lockstep → Authority → Rollback; Rollback refused with an execution plugin that can't save its state, and allowed with one that can. Other scenarios cover a spectator not being allowed as the authority, and large plugin messages relayed with 20% of input packets lost.
  - The whole suite passes, also with `RMG_NETPLAY_NEW_DROP_PERCENT=20`.
  - `RMG_NETPLAY_NEW_TEST_ONLY=text` runs only matching scenarios.
- **Fake delay** (builds with `NETPLAY_NEW_TESTS` only, like `RMG_NETPLAY_NEW_DROP_PERCENT`): `RMG_NETPLAY_NEW_DELAY_MS=N` holds every outgoing message back N ms, and the measured round trip includes it, so two copies on one PC actually roll back.
- **Self-test:** `RMG_NETPLAY_NEW_ROLLBACK_TEST=N` makes the core go back 4 frames every N frames by itself, run as host alone in Rollback mode.
  - It checks that a restore gives back exactly the saved machine, and that every re-run frame ends exactly as the first time (CPU, CP0, RSP memory, the interrupt queue, RDRAM by page). A re-run frame that differs in memory alone (RDRAM, RSP memory, DP registers) is counted apart, as `... more in memory only`, not as a failure: with GLideN64's color copy on, re-run frames copy slightly different pixels.
  - It also works with two copies in Rollback (both with the variable). A session rollback (a wrong guess) makes the corrected run the one later re-runs are checked against; before, the self-test compared it with the wrong guess's run and reported false differences on guests, which looked like the execution plugin's state and the event queue.
  - Mario Golf on a course, MarioGolf64 plugin, Parallel RDP and RSP, dynamic recompiler: host alone 0 of 10,200 re-run frames differed; host and guest 0 of 6,000 each.
  - The speed limiter is off. The game's attract mode is enough to drive it, with no input.
- **Results:**
  - Mario Kart 64 self-test with the dynamic recompiler: 16,200 re-run frames (about 52,800 frames of attract mode), all exact, at 1x and at 4x upscaling. At 4x a snapshot took about 1.0 ms.
  - Two copies at 25 ms each way: about 3.5 minutes of racing, about 36 rollbacks on each side, up to 4 frames deep, no desync. Before the plugin state was saved, the desync check fired within one or two minutes, always in the frame buffers.
  - GLideN64 + HLE RSP, Mario Kart 64 with its per-game asynchronous copy: self-test 21,600 re-run frames all exact in a game started in Rollback, and 18,000 in a game started in Lockstep (with the copy on: about 80% of re-run frames differed, only in frame buffer pages). Two copies at 25 ms each way: about 2.5 minutes of a 2-player Grand Prix, 31 and 54 rollbacks (up to 2 and 4 frames), no desync.

### Known limits
- **cxd4:** in the self-test about 1 in 700 re-run frames differed, in RDRAM page 0x158000. That is the page the recompiler bug above showed up in, so it was probably that bug rather than cxd4; not checked again.
- **angrylion:** not checked with the self-test. Its state isn't saved; its noise uses a global seed of its own.
- **Execution plugins:** a plugin rolls back when it can save its state. The core saves it with every snapshot (NetplaySaveState), restores it on a rollback (NetplayLoadState, then NetplayFrame for the first frame run again), and drops the saves of the frames it goes back from (NetplayDropState). No snapshot or restore happens between a hooked instruction's Execute and ExecuteDone. A plugin that can't save its state still blocks Rollback.
- **HLE RSP:** it keeps about 9 KB of state between tasks (audio settings and buffers, and the microcode cache), which it now saves for rollback, followed by its fallback RSP's state when it hands tasks to one.
