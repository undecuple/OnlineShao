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
| `--rng-log draws.txt` | Lists every draw from the game's RNG: frame, return address and guest thread. |

A replay checks the executable, `settings.toml`, the save folder, the Xbox cache and the installed mods against the recording.
It exits with code 60 if any of them differs. Use isolated copies of the data and save folders for each run.
`--timeout` accepts up to 3600 seconds with `--replay`.

## What a session fixes

These changes apply only while `--record` or `--replay` is given:

- **Vertical blank.** The SDK calls the title's vertical blank callback (`0x119030`) from a host thread every 16.667 ms.
  It counts blanks at `0x637B20`, and loading loops draw only when that count changes, so loads took a clock-dependent number of frames.
  In a session the callback runs once per `D3DDevice_Swap` on the guest thread, with the frame number as its count.
- **Security cookie.** The CRT cookie at `0x50C524` mixes the clock and the performance counter and is stored in stack frames.
  It is pinned to a fixed value after `sub_EDCE9` computes it.
- **Boot RNG seed.** The seed routine `0x15A2E0` seeds the R250 table at `0x67C250` from `GetSystemTime`.
  In a session `GetSystemTime` returns 1 January 2005 plus the seed in milliseconds, so every seed gives its own time.
- **Restored dialogue.** Restored lines start on wall-clock silence gaps and drew their variations from the game's RNG.
  In a session they draw from a host RNG seeded by the session, and the game's sequence is left alone.
- **Connected ports.** A recording reports ports 0 and 1 connected and ports 2 and 3 empty on every frame, whatever devices are present.
- **Frame rate.** A session targets 60 frames per second, so each Swap runs exactly one native update.

Measured on Linux with an earlier build of these fixes, two runs with the same seed and the same scripted input:
the actor table, RNG table and game counters matched on every frame through frame 6637, including the loading screens.
That check hashed those regions only, not the whole memory. This branch has not been measured yet.

Still open, from the same runs and from reading the code:

- An idle stretch of the front end lasted 634 frames in one run and 694 in another.
  The likely cause is movie or menu timing read from `KeQueryInterruptTime`, `QueryPerformanceCounter` or `rdtsc`, which follow the host clock.
- The RNG sequence diverged from frame 7195. Its cause is not identified yet; `--rng-log` is meant to find the first differing draw.
- DirectSound marks voices complete on the host audio clock, and the game's sound start code draws from the RNG.
- A host thread updates `KeTickCount`, `KeInterruptTime` and `KeSystemTime` every millisecond from real time.
- The campaign pause lock uses a wall-clock lease, and the audio load wait has a 16.667 ms wall-clock deadline.
- Guest threads still run in parallel, and hashes are taken while they run.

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
