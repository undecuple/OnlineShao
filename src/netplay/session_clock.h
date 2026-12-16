#pragma once
#include <cstdint>

// The guest's clocks during a netplay session. The game's time sources (KeQueryInterruptTime, KeQuerySystemTime,
// KeQueryPerformanceCounter, rdtsc and the KeTickCount, KeInterruptTime and KeSystemTime cells) follow the frame
// count (or V, below) instead of the host clock, so a movie or a timer of fixed length takes the same number of frames
// on every run.
//
//   T(frame, step) = base + frame * kFrame100ns + step      (100 ns units)
//
// `frame` is the number of frame boundaries passed. `step` is counted per thread: it is 0 when the thread first reads
// the time in a frame, grows by kReadStep (1 us) with each read and stops at kMaxStep, so time never reaches the
// next frame and another thread's reads never change what this thread sees. A thread that waits for the clock to
// advance therefore ends within a frame's worth of reads.
//
// Counters that count from boot (interrupt time, performance counter, rdtsc, tick count) use T - base, the time since
// frame 0; only the system time is an absolute date.
//
// In a scheduled session (guest_run.h) time follows V instead: the guest scheduler's virtual clock, which moves by one
// quantum at a time (see SetVirtual below). T(V, step) = base + V + step, and the step is capped below the quantum.
// Without the scheduler, time follows frames as above, and waits (KeDelayExecutionThread, timers, DPCs) keep sleeping on
// the host clock: a sleep's length is not observable by the guest except through the time sources above, which are
// all covered.
namespace openshao::netplay::session_clock {
inline constexpr uint64_t kUnitsPerSecond = 10000000;   // 100 ns units
inline constexpr uint64_t kFrame100ns = 166667;         // one 60 Hz frame
inline constexpr uint64_t kReadStep = 10;               // 1 us per read
inline constexpr uint64_t kMaxStep = kFrame100ns - 1;   // 166666: never reaches the next frame
inline constexpr uint64_t kPerformanceHz = 3375000;     // KeQueryPerformanceCounter
inline constexpr uint64_t kTscHz = 733333333;           // x86_rdtsc
// 1 January 2005 00:00:00 UTC as a FILETIME: the date title_hooks.cpp reports from GetSystemTime, plus the seed's
// milliseconds there. A session starts its clock at kDefaultBase + seed * 10000 so both agree.
inline constexpr uint64_t kDefaultBase = 127490112000000000ull;

// The kernel's time cells at a frame boundary: T(frame, 0) in each cell's unit.
struct Cells {
    uint32_t tick_ms = 0;      // KeTickCount
    uint64_t interrupt = 0;    // KeInterruptTime, 100 ns since boot
    uint64_t system = 0;       // KeSystemTime, 100 ns since 1601
};
// Writes the cells into guest memory. Registered by the runtime once the kernel data exists.
using CellWriter = void (*)(const Cells& cells);

// Starts the clock at frame 0 with `base` as the system time of frame 0.
void Start(uint64_t base);
// Back to host time. Safe to call without Start.
void Stop();
// A frame boundary passed: `frame` is the number of boundaries so far. Writes the cells.
void SetFrame(uint32_t frame);
// The cells are written at Start, at each SetFrame (frame mode), at each change of V (virtual mode), and when the
// writer is registered while the clock runs.
void SetCellWriter(CellWriter writer);

// Virtual mode: the guest scheduler's V, `elapsed` 100 ns units since the session base, replaces the frame count as the
// guest's time. A thread's reads return elapsed + step, the step starting at 0 whenever `elapsed` changes and
// growing by kReadStep per read up to `max_step` (the quantum minus 1, so a read never reaches the next quantum's V).
// SetVirtual writes the cells from `elapsed` whenever it changes. SetFrame keeps counting Frame() but no longer moves
// the guest's time or the cells.
void SetVirtual(uint64_t elapsed, uint64_t max_step);
// Back to frame mode.
void ClearVirtual();
// A read whose step is already at the cap calls the hook (not re-entrantly) and reads again: the scheduler's quantum
// then moves V on, so a guest loop that spins on a time source cannot hold the run token forever. The hook runs
// with no clock lock held, and the callers of the reads hold no host lock.
using CapHook = void (*)();
void SetCapHook(CapHook hook);

// True from Start until Stop. One relaxed atomic load.
bool ClockActive();
uint32_t Frame();
Cells CellsAt(uint32_t frame);
Cells CellsAtElapsed(uint64_t elapsed100ns);  // the cells for `elapsed` units since the session base

// Each read below takes the calling thread's next step (see above); call them only while ClockActive().
uint64_t Now100ns();           // system time, 100 ns since 1601
uint64_t Elapsed100ns();       // interrupt time, 100 ns since frame 0
uint64_t PerformanceCounter(); // kPerformanceHz ticks since frame 0
uint64_t Tsc();                // kTscHz ticks since frame 0
// How far into the frame this thread is, 0 to kMaxStep in 100 ns units: the raster position.
uint64_t FrameStep100ns();

// 100 ns units to ticks of `hz`, exact for whole seconds and rounded down otherwise.
uint64_t ToTicks(uint64_t units100ns, uint64_t hz);

// Session time for OpenShao's own host code: seconds since frame 0, frame / 60, so one boundary is exactly 1/60 s.
// Unlike the guest's sources it has no per-thread step. Meaningful while ClockActive(); it does not count the
// 1/60 s remainder of kFrame100ns, which is only a rounding of the guest's 100 ns unit.
inline constexpr double kFrameSeconds = 1.0 / 60.0;
double SecondsAtFrame(uint32_t frame);
double SessionSeconds();

// Time between two calls of a host feature that runs once per update, on the session's time while `framed` is true
// and on the host clock otherwise. The caller passes `now` in seconds of that source. A change of source, the first
// call and a clock that went back (a new session restarts at frame 0) all give 0, never a bogus gap.
class ElapsedTimer {
public:
    double Tick(double now, bool framed) {
        const double elapsed = set_ && framed == framed_ && now >= last_ ? now - last_ : 0;
        Restart(now, framed);
        return elapsed;
    }
    // The next Tick measures from `now`.
    void Restart(double now, bool framed) { last_ = now; framed_ = framed; set_ = true; }
private:
    double last_ = 0;
    bool set_ = false, framed_ = false;
};
}  // namespace openshao::netplay::session_clock
