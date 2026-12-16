# Netplay determinism

Online play runs the whole game on each PC and exchanges only controller input.
Both PCs must reach the same state from the same input. This guide covers the tools that record a session, replay it and measure where the game state differs.

The runtime is not yet deterministic. Guest threads run in parallel and read host clocks.
A session removes the sources listed under [What a session fixes](#what-a-session-fixes); the others remain.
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
| `--netplay-delay frames` | Input delay of an online session, 1 to 8 (default 2). Only the host's value counts. |
| `--input-script file` (online) | Drives this PC's player from the script's port 0 column instead of the pad, for unattended tests. |

A replay checks the executable, `settings.toml`, the save folder, the Xbox cache and the installed mods against the recording.
It exits with code 60 if any of them differs. Use isolated copies of the data and save folders for each run.
`--timeout` accepts up to 3600 seconds with `--replay`.

## What a session fixes

These changes apply only while `--record`, `--replay` or an [online session](#online-test-lan) is active:

- **Vertical blank.** The SDK calls the title's vertical blank callback (`0x119030`) from a host thread every 16.667 ms.
  It counts blanks at `0x637B20`, and loading loops draw only when that count changes, so loads took a clock-dependent number of frames.
  On the opt-out path the callback runs once per `D3DDevice_Swap` on the guest thread, with the frame number as its count.
  Under the guest scheduler the blanks run on V: one per 166667 units from the base (device blank count at `+0x1DE8`, event set, the
  callback; the event is reset 10000 units, 1 ms, later), run by the token holder (`VBlankRunHook` in `vblank_compat.h`, installed by the
  adapted `CreateDevice`, queued by `guest_run.cpp`). `CreateDevice` allocates the callback's argument block on the guest thread that creates
  the device. The SDK's blank thread only ticks on the host: it touches no guest memory and runs no guest code. `D3DDevice_Swap` waits for the next blank on V
  instead of calling the callback (`SwapBlank` is the opt-out path only), assuming presentation interval 1.
  `0x637B20` is incremented only by the title's callback, which now runs once per V blank: it counts V blanks, a deterministic function of
  guest execution, and no longer equals the session frame count. The loading loop `sub_0017ACE0` (a load pass, then a draw when `0x637B20`
  changed) draws whenever a load pass crossed a V blank, so its frame count during loads follows V. At today's roughly 580000 V units per
  game frame (one run), about 3.5 blanks pass per frame, so `0x637B20`, `0x638990` (plus 1 per blank while `[0x6C92EC] == 0`) and the
  device's count grow about 3.5 times as fast as in stage 2. Readers of `0x638990` and `0x6C92EC` exist (`sub_001221C0`, `sub_0012D3B0`,
  `sub_00134B30`, `sub_001366C0`, `sub_0013CF20`, `sub_00147470`, `sub_001475C0`, `sub_001D4490`, `sub_001D4720`, `sub_001D6EB0`,
  `sub_001EBF40`), so game speed may change until T_q is set (stage 4); recordings and hash reports change. On the opt-out path the count
  stays the frame number.
- **Security cookie.** The CRT cookie at `0x50C524` mixes the clock and the performance counter and is stored in stack frames.
  It is pinned to a fixed value after `sub_EDCE9` computes it.
- **Boot RNG seed.** The seed routine `0x15A2E0` seeds the R250 table at `0x67C250` from `GetSystemTime`.
  In a session `GetSystemTime` returns 1 January 2005 plus the seed in milliseconds, so every seed gives its own time.
- **Restored dialogue.** Restored lines start on silence gaps and drew their variations from the game's RNG.
  In a session they draw from a host RNG seeded by the session, and the game's sequence is left alone.
  The gaps, caption and voice ages and the queue's waits are counted in frames (1/60 s each, `SessionSeconds`), not on the host clock.
- **Host timers.** The campaign pause lock (it removes Start from the input) counts its 500 ms lease in frames.
  The audio load wait (`0x123920`) no longer gives up after 16.667 ms: it waits for the sound header to finish loading,
  with a limit of 8000 polls (about 2 s) only as a guard against a read that never completes.
- **Audio.** The DirectSound mixer advances by frames, not by the sound device's clock. At each frame boundary
  (`audio_session.h`, called from `session.cpp` after the session lock is released) the mixer renders exactly one game frame of output
  (800 frames at the mixer's 48000 Hz; other rates use an exact accumulator, so 60 boundaries are one second) into a ring buffer.
  Voice positions, `GetStatus`, `GetCurrentPosition`, stream packet consumption and the completion of buffers and packets change only there.
  The device thread copies from the ring, writes silence when it runs dry and drops the oldest audio past 8 game frames;
  it never changes voice state. Packet completion callbacks run at the boundary: the frame boundary hands them to the `dsound` host thread and waits
  until they finished. If the title calls `DirectSoundDoWork` in the session, they run there instead, as on the console. The host thread's
  250 ms fallback does not run in a session. Outside a session nothing changes (`src/audio_session_runtime.inl`, `src/netplay/audio_frames.h`).
  What it costs: the sound is up to a few frames late (the ring buffers 1 to 8 game frames of 16.7 ms) and may crackle when the device
  runs dry or the frame time varies. Not measured yet.
- **Frame pacing.** `native_frames.cpp` and `frame_rate.cpp` decide the number of native updates per Swap from the host clock only above 60 Hz.
  A session never gets there (`Target()` is 60, so each Swap runs one update and the clock is reset), so they stay as they are.
  The sleep in `linux_main.cpp` only paces presentation.
- **Connected ports.** A recording reports ports 0 and 1 connected and ports 2 and 3 empty on every frame, whatever devices are present.
  Under the guest scheduler the XPP port records change at the vertical blanks on V (`SetPortsHook`, installed by the adapted
  `XInitDevices` and run by the holder just before each blank), not on the poller's 250 ms host clock, which then skips its update.
  The first update comes at the first blank on V, so a title that polls `XGetDeviceChanges` in a sleep loop before its first Present still
  sees the insertion.
- **Frame rate.** A session targets 60 frames per second, so each Swap runs exactly one native update.
- **Clocks.** The game's time sources follow the frame count instead of the host clock:
  `KeQueryInterruptTime`, `KeQuerySystemTime`, `NtSetSystemTime`, `KeQueryPerformanceCounter`, `rdtsc`, the
  `KeTickCount`, `KeInterruptTime` and `KeSystemTime` cells and the scanline of `D3DDevice_GetRasterStatus`.
  Time is `base + frame * 166667 + step` in 100 ns units, where `frame` counts frame boundaries and `step` counts the
  reads a thread has made since it saw the frame (1 µs each, at most 166666 units, so time never reaches the next frame).
  `step` is per thread, so another thread's reads never change what a thread sees. The cells are written at each frame
  boundary and the millisecond host thread leaves them alone. Under the guest scheduler (next item) `frame * 166667` is replaced by V and the
  cells follow V. Kernel timers no longer sleep on the host clock under the scheduler: they fire on V (`SetKernelWork`, `SetWorkDeadline`).
  On the opt-out path the waits and sleeps of threads other than the game thread and the server threads keep the host clock (see the
  turnstile below); only the reported time changes there. The base is the date `GetSystemTime` reports, so the two agree.
- **Guest scheduler.** Exactly one scheduled guest thread runs guest code at a time (`guest_scheduler.h`, wired in by `guest_run.h`;
  the build uses an adapted `kernel/threads.cpp`, `objects.cpp` and `xboxkrnl.cpp`). Scheduled threads are the main thread and every
  thread made by `PsCreateSystemThread(Ex)`: the session starts before boot, so all of them are created under the scheduler. The host
  threads of the runtime ("dpc", "vertical blank", "dsound") are not scheduled and keep the SDK behaviour.
  - The token changes hands at switch points, in a fixed round-robin order: a quantum, a kernel wait that is not satisfied, a sleep, a yield,
    a suspend or resume, an APC and a thread's start and exit. A quantum is 2048 recompiled-routine entries, the timer interrupt; it moves V by
    5000 units (0.5 ms). Guest code that a host function calls (callbacks, the DPC thread) counts one level deeper and takes its quantum at the
    next entry outside, because a host lock may be held inside.
  - V, the scheduler's virtual clock, is the guest's time: every source listed under the clocks reads `base + V + step`, the step capped
    below one quantum. A thread that spins on a time source with no routine entries gets its quantum from the cap. When every thread is
    blocked, V jumps to the earliest deadline; the frame count no longer moves the guest's time or the cells.
  - A signal makes every waiter of the object runnable and they consume in their turn (wake and recheck). A sleep or a wait with a timeout
    ends when V reaches its deadline. `BlockUntilVerticalBlank` blocks until the next blank on V (166667 units from the base).
  - Waits that only the host can end keep the token: the render thread and GPU fence waits, `app::Pace` in the swap, window creation,
    synchronous file reads, the lockstep wait for the peer, `KeStallExecutionProcessor` (a host spin that guest time does not see) and the
    network selects. No code path in a session releases the token around a host wait. The frame boundary runs outside the Direct3D lock,
    and the audio completion callbacks run on the boundary thread instead of the "dsound" thread. The audio load poll sleeps on V.
  - Runtime work (the blanks with the ports, the kernel's timers and DPCs) is posted to the scheduler, which only marks it pending
    (`Post`, `SetWorkDeadline`). The next holder to return from a switch point (a routine-entry quantum, a yield, a block, a thread's first
    turn) runs it before any more of its own guest code, at call depth 1 or less. A capped time read is not such a point: it can happen
    inside a host function that holds a lock. When every thread is blocked, an idle switch hands the token to a blocked thread that can run
    work (not one blocked at depth above 1, nor a suspended one); that thread returns from its wait as if timed out, runs the work and
    blocks again. V jumps to the next blank, or to the work deadline, while such a thread exists.
  - The blanks and the ports update are queued on V by the glue; the adapted runtime installs the blank hook (`CreateDevice`), the ports
    hook (`XInitDevices`) and the kernel work. Kernel timers (`KeSetTimer(Ex)`, `NtSetTimerEx`) are kept in a queue ordered by V; when one
    falls due the holder signals it and queues its DPC and APC with V as the system time. `KeInsertQueueDpc` DPCs queue the same way. The
    holder runs the DPCs under the token, a snapshot per pass, at the next switch point, not at the IRQL drop. `KeRemoveQueueDpc` drops a
    queued entry in a session (the SDK only cleared the Inserted byte, so the routine still ran). A timer or DPC made off the run token is
    logged once and runs at the next drain.
  - No host thread touches guest state in a session. The "dpc" thread is never made; the host timer thread is never started; the XPP
    poller skips its update; the SDK's blank thread only ticks; the audio device thread reads only its ring; the "dsound" thread runs
    nothing (the completion callbacks run on the boundary thread or in `DirectSoundDoWork`). The "vertical blank" and "dsound" host
    threads are made by guest threads, and a host thread made off the run token is logged. Host-thread ids come from their own range.
  - `OPENSHAO_NETPLAY_SCHEDULER=0` turns the scheduler off: the turnstile below and the frame-based clocks then work as before.
  - `OPENSHAO_NETPLAY_TQ` (T_q, V units per quantum, 100 to 1666670, default 5000) and `OPENSHAO_NETPLAY_Q` (Q, routine entries per
    quantum, 1 to 1048576, default 2048) tune the quantum. A value that is not a whole number in range is ignored with a warning. The
    start logs `netplay: guest scheduler T_q ..., Q ...`. A non-default value is a session condition (`guest_quantum`, for example
    `tq=40000,q=16`): both players and every replay must use the same values. An online session with different values is refused at the
    handshake, and a replay whose values differ from the recording's (or whose recording has the condition while the replay has none) is
    refused. Default values add no condition, so earlier recordings replay.
  - `netplay: guest scheduler frame:` and `end:` lines (every 600 frames and at the end) give V in frames, the quanta, switches, idle jumps,
    deadlocks, periodic fires, work handoffs, blanks run, work runs and V units per game frame. A `deadlock` line means no blocked thread
    could run work (all suspended or at depth above 1) and no thread had a deadline; host events can still end that.
- **Middleware server threads (turnstile).** This is now only the opt-out path (`OPENSHAO_NETPLAY_SCHEDULER=0`): with the scheduler the
  turnstile is not armed, the server threads are scheduled threads, and thread C's self-suspend reaches the kernel. The game's audio and file middleware
  (very likely CRI ADX) runs its servers on three guest
  threads that the host paced, and two copies in lockstep ran different numbers of server runs per frame from frame 32 on
  (counted with `--rng-log`, "S" lines). Disabling the threads hangs the boot, so they stay, but without the scheduler they run only while the
  game thread waits for them (`server_turnstile.h`, hooks in `title_hooks.cpp`):
  - A (entry `0x2B4940`) and B (`0x2B49C0`) loop on `D3DDevice_BlockUntilVerticalBlank`. In a session that wait returns only when the game
    thread grants a turn, never on the host timer or the 25 ms cap. The SDK's blank thread keeps pacing threads that wait on the clock but no longer
    writes the device's blank count (`0x1DE8`), its event or the callback; `SwapBlank` writes the count with the frame number.
  - C (entry `0x2B4570`) does a turn (slot 6) and suspends itself through `sub_000F43CC`. In a session that call parks it in the turnstile
    (the kernel's suspend count cannot say when it is parked), and A's `NtResumeThread` through `sub_000F43F2` is only noted.
  - The threads are identified by their entry hooks; `sub_002B4A80`, which creates them, announces them first, so the game thread waits for each
    to register. C parks at once when it starts, as if created suspended: its first turn is the first grant.
  - At each frame boundary, after the hash, the dumps, the audio and the blank callback, the game thread grants A's turn, then C's turn if A
    resumed it, then B's turn, and returns when all three are parked. Hashes and dumps are taken while the threads are parked.
  - At each slot 5 call of the game thread (the idle server, once per frame and in the loading waits) it first runs one turn of C and waits for it.
  - No wait has a timeout. The game thread holds no session lock while it waits (the boundary runs after the session lock is released);
    it does hold the Direct3D lock inside `D3DDevice_Swap`, which the server threads do not take. A thread that leaves its loop is no longer waited for,
    and the end of the session releases every waiter and returns the threads to the host clock.
  - `netplay: server turnstile armed` is logged once with the three guest thread ids; the session summary counts the game thread's waits.
  - Kernel waits and sleeps follow the guest's work, not the host clock (`session_wait.h`; the build uses an adapted `kernel/objects.cpp`,
    and `KeDelayExecutionThread` in `xboxkrnl.cpp`). The game thread is the thread that has run a boundary or an idle call; it never blocks on the host.
    One round is one frame (166667 units of 100 ns) of guest time:
    - A wait that is not satisfied at once runs one blank round (`ServerTurnstile::WaitRound`: A, C if resumed, B) and checks again, for as
      many rounds as the timeout stands for, `max(1, ceil(timeout / 166667))`, then returns a timeout. An infinite wait repeats until it is satisfied,
      a zero timeout is one check without a round, and APCs are handled as before. An absolute timeout is measured against the session clock.
    - `KeDelayExecutionThread` runs the same number of rounds instead of sleeping; an interval of 0 is still a yield.
    - A server thread's wait that is not satisfied at once and has a finite timeout returns a timeout at once, and its sleep returns at once. The other
      server threads are parked while it runs, so no guest time can pass for it: the host sleep would only have waited for a signal that nobody can send,
      and a timeout is the result that wait has on every copy. An infinite wait of a server thread still blocks on the host and is reported
      (`LOGW`) once if it takes more than 5 s.
    - Any other guest thread keeps the host clock for waits and sleeps and logs its first one once (`on the host clock in a session`).

  What it costs: every idle call during a loading wait now hands over to thread C and back, which is two thread switches instead of none.
  The waits spin from 68 thousand to 14 million calls inside one frame, so loading can be much slower. Not measured yet; no host-time shortcut was added.

Measured on Linux with an earlier build of these fixes, two runs with the same seed and the same scripted input:
the actor table, RNG table and game counters matched on every frame through frame 6637, including the loading screens.
That check hashed those regions only, not the whole memory. This branch has not been measured yet.

Still open, from the same runs and from reading the code:

- Waiters wake and recheck instead of FIFO, and `PulseEvent` acts as `SetEvent` (the SDK's behaviour). Both are assumed to be harmless to
  the title and not measured.
- The blank event's reset 1 ms of V after the set can make a woken waiter miss it (wake and recheck). Only `BlockUntilVerticalBlank` (HLE)
  and `sub_003C9160` (no direct callers found) reference device+0x1DBC.
- Timers still queued at `Stop()` never fire; DPCs still queued at `Stop()` never run, and their KDPC stays marked Inserted, so the title
  cannot queue them again after the session.
- The quantum counts recompiled-routine entries. Entries of overrides and of host functions that call guest code do not count, so
  the quantum undercounts such work. T_q and Q (5000 units, 2048 entries) were set from a measurement: about one blank of V per game frame in a 200 s run. They are not measured against the console's timer interrupt.
- The load passes during loading follow the host shader-compile gate (the `sub_0017AA40` override), the likely cause of the first
  difference at frame 12 of one two-copy run; not changed here.
- At today's T_q the blank count rises about 3.5 times per game frame (V advances several blank periods per game frame, as the
  `V units per game frame` figure of the stats line shows); the title's loading loops draw when the count changes.
- Drains run only at call depth 1 or less and not from a capped time read, so a holder whose only switch points are capped time reads
  leaves posted work to its next routine-entry quantum, yield, block or enter; with only depth > 1 waiters left it waits for a depth-1 holder.
  A DPC or blank callback that blocks inside a drain leaves the rest to another holder at depth 1 or less.
- The title's presentation interval is assumed to be 1 (`CreateDevice` logs it), so `Swap` waits for one blank.
- A guest thread that blocks inside host-called guest code (depth above 1) with a host lock held can stall the others; this is logged
  once per thread (`blocks inside host-called guest code`). A thread that is created but never reaches its first call stops the
  rotation at its turn.

- An idle stretch of the front end lasted 634 frames in one run and 694 in another, before the clock fix above.
  The movie timing read from the host clock is the likely cause; the clock fix has not been measured yet.
- The RNG sequence diverged from frame 7195. Its cause is not identified yet; `--rng-log` is meant to find the first differing draw.
- At frame 8623 of a run that had matched for 8622 frames, one copy saw the pause manager (`0x5892A8`, byte `0x5892AC`) change
  one frame before the other. This round makes the host features that could cause it frame-based (dialogue timing, the campaign
  pause lock, the audio load wait) and adds the R250 index words, `0x5892AC` and `0x6C03D4` to the desync hash and a pause
  probe to `--rng-log`. None of this has been measured yet, so the cause is not confirmed.
- The addresses `0x50FFE8` and `0x67C650` (R250 index words) and the one-byte width of `0x6C03D4` are not cited in the sources: unverified.
- Audio now advances by frames in a session (see above), so the device's timing no longer reaches the game through the mixer.
  This is untested on a real run: whether it removes the one-frame split of the sound emitter walk (frame 5962 against 5963) is not known.
  Still open there: it is not known whether the game calls `DirectSoundDoWork` (the code handles both); a callback that
  waits for the thread ending the frame would deadlock (the boundary runs inside `D3DDevice_Swap` but outside the D3D lock, and under the scheduler the callbacks run on that thread);
  a title thread other than the one that swaps that calls `DirectSoundDoWork` or the audio functions still meets the voices at a host-timed moment;
  voice state set by guest calls (`Play`, `Stop`, `SetCurrentPosition`) follows the guest, which is only as deterministic as the guest's threads.
  The game's sound start code still draws from the RNG.
- Other host clocks the game may reach are not covered; only the sources listed under the clocks fix follow the frame count.
  Photo mode (`photo_mode.cpp`) still reads the host clock and was not audited for effects on guest state.
  The silent audio output (`audio_silent_output.h`) paces on the host clock but in a session only reads the ring, so it cannot reach voice state.
- The waits and sleeps of other guest threads still follow the host clock. The game creates threads through `sub_000F473E` with the
  start routines `0xF1A31` (the C runtime's thread start, from `sub_000F1AAB`), `0xF4056`, `0x2CDB30`, `0x2D3DA0`, `0x328323` and `0x45E1E6`,
  besides the three server threads; none of them is a game thread or a server thread, so they are the open part (the first wait of each is logged).
  A game-thread wait on an object that one of them signals runs server rounds until it does, so the number of rounds that wait takes
  follows the host speed: not measured, and a source of drift if the rounds change the guest state.
  The game thread's wait does not hold the dispatcher lock while a round runs, but a guest lock it holds while it waits, and that a server thread
  needs, hangs the round. Not measured: whether the game thread boots past frame 4 with this.
- The turnstile above is untested on a real run: whether it makes the server runs per frame equal in two copies is not known.
  It assumes that the game thread waits for server work only through slot 5 (`sub_002B4660`); a wait on an event or a flag that thread
  A or B sets, or on C outside slot 5, would hang the game thread. It assumes the server threads take no Direct3D lock and no lock the game
  thread holds at a boundary or an idle call (the idle call comes from code that may hold a middleware lock). Inside one turn A, B and C
  are serialised, but a turn's own callbacks and every other guest thread (loaders, movie, audio) still run in parallel.
  A title thread other than A, B and C that blocks the game thread is not covered. The game thread's own `BlockUntilVerticalBlank` call
  (`0x11F08B`, `0x13A041`) still waits on the host clock.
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
deterministic yet (see [Still open](#what-a-session-fixes)), so the two games can drift apart.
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

What must match, or the host refuses the guest and names the differing keys:

- the executable (`executable_sha256`),
- `settings.toml` (`settings_sha256`),
- the Xbox cache (`xbox_cache_fingerprint`),
- the installed mods (`mods_fingerprint`),
- the protocol version.

The save folder (`saves_fingerprint`) is only warned about in the log, because unlocks may differ in a first test.

The host picks the boot RNG seed from its clock and sends it; both sides use it as a recording uses `--seed`.
`--seed`, `--input-script` and `--replay` are refused together with netplay.
`--record`, `--hash-every` with `--hash-out`, and `--rng-log` still work.
A recording stores the merged samples exactly as published, so either side's file replays the match with `--replay`
under the same conditions, including the save folder.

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
The hash is taken while other guest threads run, so a single difference can also come from execution order.
The line is a measurement. The session does not repair or stop.

## Files

A `.smrec` file has a JSON header, blocks of up to 256 frames and a footer.
Each block and the header have a CRC32C. A file without its footer is incomplete and is refused.

A hash report starts with a header line and ends with a footer line.
Each snapshot line lists one XXH64 hash for every 64 KiB block that has a committed page.
The set of committed pages is part of each block hash.
Blocks are labeled `image`, `virtual`, `kernel` (first physical megabyte), `physical`, `system` or `stack`.
The physical alias at `0xF0000000` is not scanned.

Hashes are taken at the frame boundary while other guest threads keep running.
A difference can therefore come from execution order alone.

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
