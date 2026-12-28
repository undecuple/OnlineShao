# Netplay determinism

Online play runs the whole game on each PC and exchanges only controller input.
Both PCs must reach the same state from the same input. This guide covers the tools that record a session, replay it and measure where the game state differs.

Outside a session the runtime is not deterministic: guest threads run in parallel and read host clocks.
A session removes the sources listed under [What a session fixes](#what-a-session-fixes); the ones under "Still open" there remain.
These tools measure what is left.

## Frames and input

A frame ends when the game calls `D3DDevice_Swap`.
At that boundary the session publishes the input sample for the next frame.
Every `input::Poll` call in that frame returns the same sample, on every thread.
The sample holds all four ports, including the keyboard and mouse that share a port.

Frame 0 is published before boot.
Outside a session, `input::Poll` reads the live devices as before.

During a session the game ignores the raw keyboard Enter shortcut of the main menu.
Enter still reaches the game through the recorded sample.

## Options

| Option | Effect |
| --- | --- |
| `--record file.smrec` | Records the input sample of every frame. |
| `--replay file.smrec` | Plays the recorded samples instead of the live devices, then closes the game. |
| `--hash-every frames` | Hashes guest memory every given number of frames. A recording stores its cadence. |
| `--hash-out report.jsonl` | Writes the hashes. |
| `--seed number` | Boot RNG seed of a recording (default 0). The recording stores it and a replay uses it. |
| `--input-script file` | Records scripted input instead of the devices (see [Scripted input](#scripted-input)). |
| `--rng-log draws.txt` | Lists every draw from the game's RNG: frame, return address and guest thread. A line `P frame b1 b2` (hex) is added when the pause manager byte `0x5892AC` or the cached `0x6C03D4` changes, checked at each frame boundary and before each draw, and once for the first look. Lines `A` and `R` (`tag frame caller thread ecx arg0`) list calls that change the sound voice list at `0x64CFF8`. |
| `--dump-at frames --dump-dir folder` | Writes the guest memory the hash covers to `folder/frame-NNNNNN.bin` at each listed frame (comma-separated, 1 or more, at most 16). Taken at the same frame boundary as `--hash-out`, in any session mode. Both options are needed and the folder is created if missing (see [Memory dumps](#memory-dumps)). |
| `--netplay-host port` | Hosts an online session as player 1 (see [Online test (LAN)](#online-test-lan)). |
| `--netplay-join address:port` | Joins a host as player 2. |
| `--netplay-server host[:port]` | The open-net server for an online session (default port 36100; else `PSNR_SERVER`). With a server, `--netplay-host port` creates a room and the port is the local UDP port (0 picks a free one). See [Through an open-net server](#through-an-open-net-server). |
| `--netplay-room room` | Joins a room on the server as player 2, instead of `--netplay-join` (else `PSNR_ROOM`, only with `--netplay-server`). |
| `--netplay-relay` | Always uses the server's relay and never tries the direct path. |
| `--netplay-delay frames` | Input delay of an online session, 1 to 8 (default 2). Only the host's value counts. |
| `--input-script file` (online) | Drives this PC's player from the script's port 0 column instead of the pad, for unattended tests. |

A replay checks the executable, `settings.toml`, the save folder, the Xbox cache and the installed mods against the recording.
It exits with code 60 if any of them differs. Use isolated copies of the data and save folders for each run.
`--timeout` accepts up to 3600 seconds with `--replay`.

## What a session fixes

These changes apply only while `--record`, `--replay` or an [online session](#online-test-lan) is active.

### Session clock and virtual time

- **Clocks.** The game's time sources do not read the host clock: `KeQueryInterruptTime`, `KeQuerySystemTime`, `NtSetSystemTime`,
  `KeQueryPerformanceCounter`, `rdtsc`, the `KeTickCount`, `KeInterruptTime` and `KeSystemTime` cells and the scanline of
  `D3DDevice_GetRasterStatus`. Time is `base + V + step` in 100 ns units. V is the scheduler's virtual time (below). `step` counts the
  reads a thread has made since it last saw V (1 µs each, capped below one quantum) and is per thread. The base is the date
  `GetSystemTime` reports. With the scheduler off, V is replaced by `frame * 166667` (one 60 Hz frame) and the cells change at each frame boundary.
- **Boot RNG seed.** The seed routine `0x15A2E0` seeds the R250 table at `0x67C250` from `GetSystemTime`. In a session `GetSystemTime`
  returns 1 January 2005 plus the seed in milliseconds, so every seed gives its own time.
- **Security cookie.** The CRT cookie at `0x50C524` mixes the clock and the performance counter. It is pinned to a fixed value after
  `sub_EDCE9` computes it.
- **Frame rate and pacing.** A session targets 60 frames per second, so each Swap runs one native update. `native_frames.cpp` and
  `frame_rate.cpp` only use the host clock above 60 Hz and are not reached. The sleep in `linux_main.cpp` only paces presentation.

### Deterministic guest scheduler

Exactly one scheduled guest thread runs guest code at a time (`guest_scheduler.h`, wired in by `guest_run.h`; the build uses an adapted
`kernel/threads.cpp`, `objects.cpp` and `xboxkrnl.cpp`). Scheduled threads are the main thread and every thread made by
`PsCreateSystemThread(Ex)`: the session starts before boot, so all of them are created under the scheduler. The runtime's host threads
("dpc", "vertical blank", "dsound") are not scheduled.

- **Switch points.** The token changes hands in a fixed round-robin order at a quantum, a kernel wait that is not satisfied, a sleep, a
  yield, a suspend or resume, an APC and a thread's start and exit. A quantum is Q recompiled-routine entries (the timer interrupt) and
  moves V by T_q units. Guest code that a host function calls (callbacks, the DPC thread) counts one level deeper and takes its quantum
  at the next entry outside, because a host lock may be held inside.
- **Virtual time V.** A thread that spins on a time source with no routine entries gets its quantum from the step cap. When every
  thread is blocked, V jumps to the earliest deadline.
- **Waits.** A signal makes every waiter of the object runnable, and they consume in their turn (wake and recheck, not FIFO). A sleep or a
  wait with a timeout ends when V reaches its deadline. Waits that only the host can end keep the token: the render thread and GPU fence
  waits, `app::Pace` in the swap, window creation, synchronous file reads, the lockstep wait for the peer, `KeStallExecutionProcessor`
  and the network selects. The audio load poll sleeps on V.
- **T_q and Q.** `OPENSHAO_NETPLAY_TQ` (T_q, V units per quantum, 100 to 1666670, default 5000, 0.5 ms) and `OPENSHAO_NETPLAY_Q` (Q,
  routine entries per quantum, 1 to 1048576, default 2048). A value that is not a whole number in range is ignored with a warning. The
  start logs `netplay: guest scheduler T_q ..., Q ...`. A non-default value is a session condition (`guest_quantum`, for example
  `tq=40000,q=16`): both players and every replay must use the same values. An online session with different values is refused at the
  handshake, and a replay whose values differ from the recording's (or whose recording has the condition while the replay has none) is
  refused. Default values add no condition.
- **Statistics.** `netplay: guest scheduler frame:` and `end:` lines (every 600 frames and at the end) give V in frames, the quanta,
  switches, idle jumps, deadlocks, periodic fires, work handoffs, blanks run, work runs and V units per game frame. A `deadlock` line means
  no blocked thread could run work (all suspended or at depth above 1) and no thread had a deadline; host events can still end that.
- **No host thread touches guest state.** The "dpc" thread and the host timer thread are never made, the XPP poller skips its update, the
  SDK's blank thread only ticks, the audio device thread reads only its ring and the "dsound" thread runs nothing. A host thread or a
  timer or DPC made off the run token is logged.

### Blanks, timers, DPCs and ports on V

Runtime work is posted to the scheduler, which only marks it pending (`Post`, `SetWorkDeadline`). The next holder to return from a switch
point (a quantum, a yield, a block, a thread's first turn) runs it before more of its own guest code, at call depth 1 or less; a capped
time read is not such a point. When every thread is blocked, an idle switch hands the token to a blocked thread that can run work.

- **Vertical blank.** One blank per 166667 V units from the base: the device blank count (`+0x1DE8`), the event and the title callback
  `0x119030`; the event is reset 10000 units (1 ms) later. The token holder runs it (`VBlankRunHook` in `vblank_compat.h`, installed by the
  adapted `CreateDevice`). `D3DDevice_Swap` waits for the next blank on V (presentation interval 1 is assumed) and
  `BlockUntilVerticalBlank` blocks until the next one. The title's counter `0x637B20` counts V blanks, so it is a function of guest
  execution and does not equal the session frame count. Loading loops draw when it changes. At the default T_q, V advances about one
  blank per game frame (about 170000 units in a 200 s run).
- **Timers and DPCs.** Kernel timers (`KeSetTimer(Ex)`, `NtSetTimerEx`) sit in a queue ordered by V. When one falls due the holder signals
  it and queues its DPC and APC with V as the system time. `KeInsertQueueDpc` DPCs queue the same way. The holder runs the DPCs at the next
  switch point, a snapshot per pass, not at the IRQL drop. `KeRemoveQueueDpc` drops a queued entry in a session.
- **Controller ports.** A recording reports ports 0 and 1 connected and ports 2 and 3 empty on every frame. The XPP port records change at
  the blanks (`SetPortsHook`, installed by the adapted `XInitDevices`), just before each blank, not on the poller's 250 ms host clock.

### Audio, host features and hashed state

- **Audio.** The DirectSound mixer advances by frames. At each frame boundary (`audio_session.h`, called from `session.cpp` after the
  session lock is released) it renders exactly one game frame (800 frames at 48000 Hz; other rates use an exact accumulator, so 60
  boundaries are one second) into a ring buffer. Voice positions, `GetStatus`, `GetCurrentPosition`, stream packet consumption and the
  completion of buffers and packets change only there. The device thread copies from the ring, writes silence when it runs dry and drops
  the oldest audio past 8 game frames. Packet completion callbacks run on the boundary thread, or in `DirectSoundDoWork` if the title
  calls it; the host thread's 250 ms fallback does not run. The sound can be a few frames late and may crackle when the device runs
  dry. Outside a session nothing changes (`src/audio_session_runtime.inl`, `src/netplay/audio_frames.h`).
- **Frame-based host features.** Restored dialogue draws its variations from a host RNG seeded by the session, so the game's RNG sequence
  is left alone, and its gaps, caption and voice ages and queue waits count frames (1/60 s, `SessionSeconds`). The campaign pause lock
  counts its 500 ms lease in frames. The audio load wait (`0x123920`) waits for the sound header to finish loading, with a limit of 8000
  polls only as a guard against a read that never completes.
- **GPU results.** The hash covers surfaces, so a result the GPU delivers at a host-timed moment desyncs two copies with a real renderer
  (Vulkan or Direct3D 12); the null renderer has none. A wrapper around the renderer (`src/netplay/session_gpu.cpp`, installed into
  `d3d8.cpp` by `prepare_recomp_runtime.py`) gives the title the null renderer's answers while a session runs:
  - Blocking read-backs and NOOVERWRITE locks (the auto-exposure histogram, `sub_00118880`) do not write GPU pixels into guest memory. A
    NOOVERWRITE lock would otherwise get the newest copy the GPU has finished, which depends on its speed, and a read-back matches only on
    the same GPU, driver and scale.
  - `CopyRects` finishes before it returns, so its write to guest memory happens at a fixed point in guest order.
  - `IsBusy` and `IsFencePending` wait for the GPU and then answer "not busy".
  - Occlusion reports stay pending.
  - Costs: the exposure does not follow the scene, and a CPU effect that reads a rendered surface sees stale memory.
  - `OPENSHAO_NETPLAY_GPU_READBACK=1` keeps the blocking read-backs (a NOOVERWRITE lock then becomes one). Use it only when both peers have
    the same GPU, driver and settings, and set it on both.
  - Outside a session every call goes to the renderer unchanged. On Windows `OPENSHAO_RENDERER=null` selects the null renderer (no picture)
    for tests without a GPU in the way.
- **Hashed state.** The online desync hash includes the R250 table and its index words, the pause manager byte `0x5892AC` and the cached
  `0x6C03D4`. `--rng-log` records changes of the pause bytes (see [Options](#options)).

Two copies on one machine stayed in sync for 200 s runs (about 11,400 frames each).

### Opt-out: `OPENSHAO_NETPLAY_SCHEDULER=0`

This turns the scheduler off. It is the older and less complete path: guest threads run in parallel, and the vertical blank callback runs
once per `D3DDevice_Swap` on the guest thread with the frame number as its count. The middleware server threads (three guest threads, very
likely CRI ADX) are paced by a turnstile (`server_turnstile.h`, hooks in `title_hooks.cpp`) and kernel waits run blank rounds
(`session_wait.h`, `ServerTurnstile::WaitRound`: one frame of guest time per round):

- Threads A (entry `0x2B4940`) and B (`0x2B49C0`) loop on `D3DDevice_BlockUntilVerticalBlank`, which returns only when the game thread
  grants a turn. Thread C (entry `0x2B4570`) does a turn and suspends itself through `sub_000F43CC`; the turnstile parks it.
- At each frame boundary, after the hash, the dumps and the audio, the game thread grants A, then C if A resumed it, then B, and returns
  when all three are parked. At each slot 5 call (the idle server) it first runs one turn of C.
- A game-thread wait that is not satisfied runs one blank round and checks again for `max(1, ceil(timeout / 166667))` rounds, then times
  out; `KeDelayExecutionThread` runs the same number of rounds. A server thread's finite wait or sleep returns at once.
- Other guest threads keep the host clock for waits and sleeps; the first one of each is logged (`on the host clock in a session`).
  Those threads are created through `sub_000F473E`, with the start routines `0xF1A31`, `0xF4056`, `0x2CDB30`, `0x2D3DA0`, `0x328323` and `0x45E1E6`.

### Still open

- In a session the loading loop (the `sub_0017AA40` override, `strip_orientation_hooks.inl`) does not wait for the shader precompile, so the
  loading pass count no longer follows host timing; pipelines can hitch right after a room loads when the cache is cold.
- Strong `X86_FUNC` overrides and host functions that call guest code do not count toward the quantum, so the quantum undercounts such work.
  T_q and Q were chosen from the V units per game frame, not compared with the console's timer interrupt.
- `KeStallExecutionProcessor` is a host spin that guest time does not see. `PulseEvent` acts as `SetEvent` (the SDK's behaviour).
- The blank event's reset 1 ms of V after the set can make a woken waiter miss it.
- Timers and DPCs still queued at `Stop()` never fire or run, and a DPC's KDPC stays marked Inserted.
- Posted work runs only at call depth 1 or less and not from a capped time read, so it can wait for the next quantum, yield or block.
  A DPC or blank callback that blocks inside a drain leaves the rest to another holder.
- A guest thread that blocks inside host-called guest code (depth above 1) with a host lock held can stall the others; this is logged once
  per thread (`blocks inside host-called guest code`). A thread that is created but never reaches its first call stops the rotation.
- Audio: it is not known whether the game calls `DirectSoundDoWork`. A completion callback that waits for the frame-ending thread would
  deadlock. A title thread other than the swapping one that calls the audio functions meets the voices at a host-timed moment, and
  voice state set by guest calls is only as deterministic as the guest's threads. The game's sound start code still draws from the RNG.
- Other host clocks the game may reach are not covered. Photo mode (`photo_mode.cpp`) reads the host clock and was not audited.
- The addresses `0x50FFE8` and `0x67C650` (R250 index words) and the one-byte width of `0x6C03D4` are not cited in the sources.
- The opt-out path assumes that the game thread waits for server work only through slot 5 (`sub_002B4660`) and that the server threads take
  no lock the game thread holds at a boundary. Other guest threads there still run in parallel.
- An online session has no rollback, no reconnect and no resynchronisation: after a desync both sides keep playing their own state.
- The input delay is fixed for the session, and the frame-advantage sleep is a simple average that has not been tuned.

## Scripted input

`--input-script` lets a recording run hidden, with no player. Each line holds frames, a port and the controls held:

```text
# frames   port  controls
600-604    0     start
700        1     a+down
800-809    0     lx=-32768+rt
3600       end
```

Digital controls are `up`, `down`, `left`, `right`, `start`, `back`, `lthumb` and `rthumb`.
`a`, `b`, `x`, `y`, `black`, `white`, `lt` and `rt` are pressed fully. `lx=`, `ly=`, `rx=` and `ry=` set a stick from -32768 to 32767.
`end` finishes the recording at that frame; otherwise `--timeout` does. A line the game cannot read stops the start.

## Online test (LAN)

This is a first test of delay-based input lockstep between two PCs over UDP. It is not finished: the game is not
fully deterministic (see [Still open](#still-open)), so the two games can drift apart.
Use it to measure how far, in Versus mode with each player on their own pad.

```text
OpenShao --netplay-host 7000                       # PC 1: player 1, game port 0
OpenShao --netplay-join 192.168.1.20:7000          # PC 2: player 2, game port 1
```

The address is an IPv4 address or a host name. Start the host first: it waits up to 120 s for the other player,
and the guest retries for up to 30 s. Open UDP port 7000 (or the one you chose) in the host's firewall.
`--netplay-delay` sets the input delay in frames, 1 to 8. The default is 2, about 33 ms.
Only the host's value counts; it sends it to the guest.

Each PC reads its own pad from controller port 0 and plays it as its own player.
A pad sampled at the end of frame F takes effect in frame F+delay on both PCs, and the first frames are neutral.
A frame is shown only when both players' input for it is known, so the game waits for a slow peer:
a warning is logged after 250 ms, and the session ends with an error (exit code 61) after 10 s without any answer.
Each datagram repeats every input the peer has not confirmed (up to 32 frames), so lost packets cost little.
A datagram goes out right after each new local frame and again every 16 ms while the game waits for the peer; nothing else is sent more often.
A normal exit sends BYE and the other side closes too.

What must match, or the players are told which field differs in plain words. A direct handshake (`--netplay-host`) and Quick play
refuse a difference; a friend-code match lets both players choose to play anyway (below):

- the build (`build_id`: the release version plus a digest of what the recompiled code is made of, `OPENSHAO_BUILD_ID` in
  `CMakeLists.txt`: the audited XBE and `config/game.toml`; it does not depend on the executable file) ("a different OnlineShao build"),
- the system (`platform`: `windows` or `linux`) ("Windows and Linux can't play each other yet": cross-platform determinism is
  unproven, so it is refused),
- the Xbox cache (`xbox_cache_fingerprint`) ("different game files (your game dump differs)"),
- the installed mods (`mods_fingerprint`, always `off` online),
- a non-default guest quantum (`guest_quantum`),
- the protocol version (3). A different one never plays: the REJECT says "The other player runs an OnlineShao version that can't
  connect to yours." Protocol 3 adds the MISMATCH, AGREE and DECLINE messages and the HELLO `stage` byte.

**Friend-code matches may differ.** The launcher makes a host-by-code or join-by-code room without a compatibility key, so the
server never refuses it (Quick play keeps sending the key, `online::ServerKeyFor`). Before the game starts, `Rendezvous::Negotiate`
runs on the launcher's job thread over the peer's UDP path (direct with a punch, then the relay, as the boot handshake does):

| Message | Type | Body |
| --- | --- | --- |
| HELLO | 1 | as before, plus a last byte `stage`: 0 the boot handshake (answered by ACCEPT), 1 this check (answered by MISMATCH) |
| MISMATCH | 6 | `u8 count` (at most 16), then `count` strings: the differing keys, in the order build_id, platform, xbox_cache_fingerprint, guest_quantum, mods_fingerprint, others. Count 0: the copies agree |
| AGREE | 7 | none |
| DECLINE | 8 | none |

- The guest sends HELLO (stage 1) every 250 ms. The host refuses another protocol or a mods fingerprint with REJECT (a hard
  refusal), otherwise answers MISMATCH with the fields. Zero fields: both go on at once as "same".
- With fields, both enter the launcher's `Mismatch` phase (the fields in words, the disclaimer, **Play anyway** and **Cancel**) and
  send their choice: AGREE or DECLINE. The host also repeats its MISMATCH, so a lost one is repaired.
- `lockstep::Agreement` is the state machine (pure, the caller passes the time): Waiting until both agreed (Go), one declined
  (`LocalDeclined`/`PeerDeclined`, even a side that agreed first) or 60 s passed since the fields were known (`TimedOut`). A verdict
  stays once reached. A side that reached Go or its own decline keeps answering for 1.5 s in case its last datagram was lost.
- Only after Go does the match continue: the boot handshake then runs as always, and the host, told by `Match::unchecked`, answers
  a HELLO with differing keys by ACCEPT (`HostOffer::allow_differences`; another protocol and mods are still refused). Stage 1 HELLOs left in the socket are
  ignored by the boot handshake.
- Such a session is **unchecked**: the log says `netplay: playing with differences: ...`, the status line adds `unchecked`, and the
  desync check works as always (a desync shows the frame).

**Test hooks (test only).** `OPENSHAO_TEST_BUILD_ID` and `OPENSHAO_TEST_PLATFORM` replace the build id and the system name in the
compatibility keys, so two copies on one machine can look different. Never set them to play. The launcher test commands
`online-agree` and `online-decline` press Play anyway and Cancel in the Mismatch phase.

Neither the executable file nor `settings.toml` is compared: they differ between two players of one release. Each side logs
these fields at start (`netplay: compatibility fields: ...`, no paths) so two players can compare logs.

**Host rules.** The host's simulation-affecting settings travel in its ACCEPT (`lockstep::Accept::rules`) and the guest applies
them in memory before frame 0; the guest's `settings.toml` is never written with them (`launcher.cpp` puts the player's own values
back on every write, and re-applies the rules after an in-game settings change). Everything else in `settings.toml` is personal and
is neither compared nor sent. `src/netplay/session_rules.h` is the one table, with a reason per key:

| Key | Class | Why |
| --- | --- | --- |
| `enhancements.scorpion_unfiltered` | host rule | swaps Scorpion's voice clips, whose lengths drive dialogue and audio completion timing |
| `enhancements.restore_dialogue` | host rule | restores cut dialogue: changes the dialogue queue, its timers and the scenes' length |
| `enhancements.cinematic_bars` | host rule | unsure how far it reaches into the cutscene logic |
| `enhancements.hold_camera_angle`, `camera_speed`, `smooth_camera_framing` | host rule | write the guest camera state |
| `game.override_original` | host rule | decides whether the option cells below are overwritten at boot |
| `game.versus_rounds`, `versus_time`, `camera_reverse` | host rule | guest option cells (0x4DF5D1, 0x4DF5D2, 0x4DF5D3 and 0x599848) |
| `game.audio_output` | host rule | guest option cell 0x4DF5D0 and a call into guest code (0x1B1900) |
| `game.music_volume`, `effects_volume`, `speech_volume`, `brightness` | personal | gain and display of the player's own output |
| `renderer`, `display_mode`, `aspect_ratio`, `width`, `height`, `render_percent`, `fps_cap`, `anisotropic_filtering`, `vsync`, `bloom_effect` | personal | display and graphics |
| `language`, `voice_language`, `[launcher]` (`language`, `check_updates`, `discord_presence`) | personal | text, voices, launcher |
| `master_volume`, `show_fps`, `screenshot_notifications`, `show_online_status` | personal | gain and overlays |
| `[controller]`, `[keyboard]`, `[mouse]` | personal | they decide what the local pad sends, and the pad sample is what travels |

When a key was unsure, it is a host rule. Both sides start the state hash chain (`GameplayHash`) from the digest of the rules, so
a copy that did not apply them diverges at the first comparison. The log line `netplay: determinism: ...` lists the rules the host
sent or the guest applied (`*` marks a value that replaced the guest's own).

The save folder (`saves_fingerprint`) is only warned about in the log, because unlocks may differ in a first test.

The host picks the boot RNG seed from its clock and sends it; both sides use it as a recording uses `--seed`.
`--seed` and `--replay` are refused together with netplay.
`--input-script` is accepted: it drives this PC's player, as in the options table.
`--record`, `--hash-every` with `--hash-out`, and `--rng-log` still work.
A recording stores the merged samples exactly as published, so either side's file replays the match with `--replay`
under the same conditions, including the save folder.

### Through an open-net server

An open-net server can replace the typed address with a room number, and carries the session over
a direct UDP path found by a hole punch, or over its datagram relay when that fails. The server only introduces the
players (and relays, if it runs with its relay on); the game's input still goes between the two PCs.

```text
OpenShao --netplay-server play.example.org --netplay-host 0      # PC 1: creates a room
OpenShao --netplay-server play.example.org --netplay-room 12345  # PC 2: joins it
```

The host logs one line with the room number, for example `netplay: room 12345 on play.example.org:36100: tell the other player`.
Give that number to the other player. The host picks its local UDP port with `--netplay-host PORT` (0 picks a free one);
the punch normally needs no open port. The first player to join takes the second place; a room holds two players.

- **Direct first.** Both sides send a UDP probe from the game's socket so the server learns its public address, which
  the other player receives with the room. Each then sends punch packets to the other's address, and the usual
  HELLO/ACCEPT handshake runs over that path. The log says `netplay: connected direct to ADDRESS:PORT`.
- **Then the relay.** If the guest has no answer after 6 s, it switches to the relay: every datagram is wrapped
  and sent to the server's UDP address, which forwards it to the other player. The host answers on whichever path a HELLO
  arrives. The log says `netplay: connected through the re-psn relay`. The relay needs a server started with it; if it has
  none, the session fails with exit code 65.
- **`--netplay-relay`** skips the direct path, for tests and for players whose direct path fails.
- The protocol between the players does not change; only the path under it does. Datagrams from the server that are
  not the other player's are dropped.
- The connection to the server stays open for the whole session (heartbeats, and the round trip is reported so the
  host can see who lags), and the game leaves the room when the session ends. If the server connection is lost while the
  session runs on the direct path, the game keeps playing and logs it once. On the relay, losing the server stops all sending,
  so the session ends as a peer timeout does (exit code 61).

| Variable | Meaning |
| --- | --- |
| `PSNR_SERVER` | `host[:port]`, used when `--netplay-server` is absent. With a server, `--netplay-host` always creates a room. |
| `PSNR_TITLE` | The title ID the room is kept under. Default `SHAO00001_00`, which is provisional until it is confirmed for open-net's games list. |
| `PSNR_ROOM` | The room to join when `--netplay-room` is absent, only with `--netplay-server` on the command line. |
| `PSNR_NAME` | The player's name on the server (3 to 16 of `A-Za-z0-9_-`, starting with a letter). Default `player1` (host) or `player2`. Two players on one server need different names. |

Exit codes of a session that cannot start, besides 60 for the other start failures (no player joined, the games differ):
62 the server cannot be reached or does not answer UDP, 63 the room was not found, is full or needs another version,
64 the server refused the title ID, 65 the relay is needed or asked for and the server has none.
Players behind the same router may find that the direct path fails (no hairpin); the relay then takes over.

The room options also send a compatibility key (see below) before any room request, so a room only ever holds players of
one build, system and game files.

### Mods are off online

Online play never loads mods, for the launcher's Online page and for the `--netplay-*` options alike. When the session is
online (host or join, direct or through a server), the mod runtime loads no packs, scripts or language packs for that run;
nothing is uninstalled or changed on disk, and the next offline start loads the mods as before. Recording and replay sessions
are not online and keep today's behaviour. A language that needs a language pack (pt-BR) shows the original text online.

The handshake compares `mods_fingerprint` as the fixed value `off`, and the host refuses a HELLO whose value is anything else,
with the reason "mods are turned off for online play, and the other player's game has mods loaded". That guards against an
older or modified build.

### The Versus boot

An online session boots straight into the Versus roster. `session::Start` sets a one-shot (`restart::BeginVersusBoot`,
`src/netplay/versus_boot.h`) before frame 0, once the handshake has succeeded; offline, recording and replay never set it. Both
copies then take the same path from fixed values, with no clock, frame count or input involved:

- The movie hook on `sub_00128DE0` ends `FRONT/MOVIES/MIDWAY.SFD` and `OPENING.SFD` at once with the retail "playback ended"
  value 4 (the same skip as the language restart).
- The first call of the front-end entry `sub_00013391` (`src/restart_boot.cpp`) takes the one-shot, writes the player-port table
  (`0x50FFEC + n*8`, as `0x15A6D0` does) with player 1 on port 0 and player 2 on port 1, and runs the original with the route word
  `0x514738` set to 2, the Versus roster. It leaves `0x50FFE8` alone: that is the RNG index word the session hashes. It then does
  the profile, options and brightness setup the title would have done, restores the route word and sets the multiplayer
  controller mode. Later entries run the original.
- The handshake still only warns when the two save folders differ; the warning now says that the Versus rosters may differ and
  the session may drift.

`--resume-main-menu` (the language restart) is refused in a session, as before.

### The launcher's Online page

The launcher has an **Online** page next to Play. The match is made there, before the game starts: lockstep needs both
games to start together from boot, and nobody can join a game that is already running. The launcher finds or makes the room,
waits for the second player, and hands the connection to the session that boots, so the boot does not search again. Early test.

- **Server:** `play.undecuple.com:36100`, or `PSNR_SERVER` when it is set. Editable, kept in `online.toml` beside the
  launcher settings (not in the settings file).
- **Input delay:** Auto (default) or 1 to 8. The host decides it. Auto uses the round trip measured while the match was made;
  today that is twice the round trip to the server, which stands in for the round trip between the players:

  | Round trip | Delay |
  | --- | --- |
  | under 40 ms | 1 frame |
  | under 80 ms | 2 frames |
  | under 130 ms | 3 frames |
  | 130 ms or more | 4 frames |

  An unknown round trip gives 2.
- **Quick play:** connect, set the compatibility key, search the public rooms, and join the oldest one that accepts. If none
  does, create a public 2-player room and wait (the page shows "Searching for an opponent…" and a Cancel button). Two players who search
  at the same moment both make a room, so a waiting player looks again every 5 s and, if an older room is open, leaves
  its own and joins that one.
- **Play with a friend:** the room has no compatibility key, so differing copies are not refused by the server: they meet in the
  peer check above (Checking, then Mismatch when they differ). *Host a private room* creates a 2-player room and makes it private; the page shows the 8-symbol code
  large, with a Copy button. *Join with a code* takes the code (lower case and spaces are accepted; `O`, `I` and `L` read as `0`,
  `1`, `1`). Four wrong codes in a minute stop the launcher from trying again, because the server closes the connection at five.
- **Desktop app:** started with `PSNR_SERVER`, `PSNR_TITLE` and `PSNR_ROOM` (the open-net desktop app's Play), the launcher opens
  the Online page and joins that room. If the room is gone, the page says so.
- **Errors** show on the page in plain words: the server cannot be reached, the room is gone or full, the other player has
  a different OnlineShao build, system (Windows/Linux) or game files (ERROR 11), too many wrong codes, nobody joined in time. A relay that is needed
  but missing is found only when the game starts (exit code 65); the status line shows "No relay" in advance.
- **Status line:** connected, whether the server offers the relay, and the ping to the server. The direct or relay path is
  known only when the game starts, because the UDP handshake runs at boot.
- **Mods:** one line, "Mods are turned off for online play.", shows when any mods are installed.

The **compatibility key** is `osh-` and 16 hex digits of the digest of the values the handshake compares (the build, the system, the Xbox cache, mods as `off`, and a non-default guest quantum), plus
the protocol version, without the save folder and without any setting. The server shows the key on its public status page, so it is
a hash and carries nothing about the player. A different build, system or game files gives a different key, so the server never
puts such Quick play players in one room. The server only says "incompatible", so the launcher names the three possible causes.
Friend-code rooms send no key (see "Friend-code matches may differ").

### Desync check

Every `--hash-every` frames (default 60 online) each side hashes the actor table, the game clock, the RNG table and the
room, campaign and vertical blank counters with XXH64, and sends the hash with its input.
The first time the two hashes of a frame differ, the log gets one line and play continues:

```text
netplay: desync at frame 1260: local hash 00000000deadbeef, remote hash 00000000cafef00d
```

If a hash report is open, it gets one line as well:

```text
{"desync":true,"frame":1260,"local":"00000000deadbeef","remote":"00000000cafef00d"}
```

When the session ends, however it ends (`--timeout`, the other player leaving or timing out, closing the window), the log has a summary:
frames played, waits over 250 ms, the number of hash comparisons and the first desync frame or `none`.
`none (nothing was compared)` means no hash of the two sides was ever compared, which is not the same as agreeing.
Under the guest scheduler the hash is taken by the thread that holds the token while no other guest thread runs; on the opt-out path other guest threads keep running, so a single difference can also come from execution order.
The line is a measurement. The session does not repair or stop.

## Files

Source: `src/netplay/udp.*` (the socket, the handshake and the network thread), `src/netplay/rendezvous.*` (the open-net
connection, the room and the path choice) and `src/netplay/psnr/psnr.{c,h}`, the open-net C client (then named re-psn) 0.17.0 under the MIT
licence, vendored unchanged.

A `.smrec` file has a JSON header, blocks of up to 256 frames and a footer.
Each block and the header have a CRC32C. A file without its footer is incomplete and is refused.

A hash report starts with a header line and ends with a footer line.
Each snapshot line lists one XXH64 hash for every 64 KiB block that has a committed page.
The set of committed pages is part of each block hash.
Blocks are labeled `image`, `virtual`, `kernel` (first physical megabyte), `physical`, `system` or `stack`.
The physical alias at `0xF0000000` is not scanned.

Hashes are taken at the frame boundary. Under the guest scheduler no other guest thread runs then; on the opt-out path they keep running,
so a difference can come from execution order alone.

## Memory dumps

The hash says that a 64 KiB block differs, not which bytes. `--dump-at 120,600 --dump-dir dumps` writes
`dumps/frame-000120.bin` and `dumps/frame-000600.bin` at those frame boundaries, the point where `--hash-out` hashes.
A dump holds every block `HashBlocks` covers (same memory view, same region scan), through a `.tmp` file that is renamed
when complete. Frames that are not listed cost one lookup in the list.
The option works with `--record`, `--replay` and online sessions, and needs a session.

Format, little endian:

```text
header  char magic[4] = "OSD1", u32 version = 1, u32 frame, u32 block count
block   u32 va, u8 kind, u8 pad[3], u32 committed-page bitmap (bit i = page i, 16 bits used), 65536 bytes
```

`kind` is the order of the labels above: 0 image, 1 virtual, 2 kernel, 3 physical, 4 system, 5 stack.
Pages that are not committed are zeros in the file. Blocks follow in address order.

### Finding a desync

1. Run both copies with the same `--dump-at` frames, for example `--dump-at 120,180 --dump-dir <own folder>`.
   Use frames where the per-block hashes already differ, and one later frame of the same copy.
2. `python tools/netplay_dump_diff.py a/frame-000120.bin b/frame-000120.bin --words`
   lists blocks present on one side only, the differing bytes per region kind and the differing byte runs
   (`va kind length bytes_A bytes_B`, runs closer than 16 bytes merged, `--top 40` of them, `0` for all).
   `--kind image` and `--range 0xSTART-0xEND` (END excluded) narrow the comparison.
   `--words` adds the differing aligned 32-bit words, flagged `ptr?` when both values point into a committed block and
   `counter?` when they differ by less than 4096.
3. `--three a/frame-000180.bin` (the same copy as A, later) marks each run `volatile` if A changed there between the two
   frames and `fixed` if it did not. A fixed run is state that diverged once and stayed.

The tool exits with 0 for identical dumps, 1 for different ones and 2 for an invalid file.

## Measuring a session

`tools/netplay_session.py` runs the whole procedure with isolated copies:

```text
python tools/netplay_session.py seed --exe dist/OpenShao.exe --data <data folder> --out <session>/seed
python tools/netplay_session.py record --exe dist/OpenShao.exe --seed <session>/seed --out <session>
python tools/netplay_session.py replay --seed <session>/seed --out <session> --runs 5
python tools/netplay_session.py compare --out <session> --with-record
```

To record a script instead of playing, add `--input-script <file>` to `record`; it runs hidden, for at most `--timeout` seconds (600).
`--rng-seed` sets the boot RNG seed.

`seed` asks the executable for the configured save folder with `--paths`. Pass `--saves` to choose another one.
`record` copies the executable into the session folder. Replays use that copy.
Replays run hidden and muted.

`tools/netplay_compare.py` reports the first divergent frame, the divergent blocks and whether each region type stays divergent.
It exits with 0 when every report matches, 1 when they differ and 2 for an invalid or incomplete report.
