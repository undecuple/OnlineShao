#include <atomic>
#include <cmath>
#include <cstdio>
#include <thread>
#include "netplay/session_clock.h"

// The session clock: pure code, no guest memory. Time follows the frame count and a per-thread step.
using namespace openshao::netplay::session_clock;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
constexpr uint64_t kBase = kDefaultBase + 1234 * 10000;
Cells g_written;
unsigned g_writes = 0;
void Write(const Cells& cells) { g_written = cells; ++g_writes; }

void Inactive() {
    Stop();
    Check(!ClockActive(), "the clock is inactive before Start");
    Start(kBase);
    Check(ClockActive(), "Start activates the clock");
    Stop();
    Check(!ClockActive(), "Stop deactivates the clock");
}

void FrameBoundaries() {
    Start(kBase);
    uint64_t previous = Now100ns();
    Check(previous == kBase, "frame 0 starts at the base");
    for (uint32_t frame = 1; frame <= 1000; ++frame) {
        SetFrame(frame);
        const uint64_t now = Now100ns();  // first read of the frame: step 0
        Check(now == kBase + uint64_t(frame) * 166667, "T advances by exactly 166667 units per frame boundary");
        Check(now - previous == 166667, "consecutive boundaries are one frame apart");
        previous = now;
    }
    Check(Frame() == 1000, "the frame counter holds the boundaries passed");
    Stop();
}

void Seconds() {
    Start(kBase);
    Check(SessionSeconds() == 0, "session time starts at 0");
    double previous = SessionSeconds();
    for (uint32_t frame = 1; frame <= 3600; ++frame) {
        SetFrame(frame);
        Elapsed100ns();  // reads inside the frame do not move session time
        Elapsed100ns();
        const double now = SessionSeconds();
        Check(now == SecondsAtFrame(frame), "session time is a function of the frame count only");
        Check(std::fabs((now - previous) - kFrameSeconds) < 1e-12, "session time advances by exactly 1/60 per boundary");
        previous = now;
    }
    Check(std::fabs(SessionSeconds() - 60.0) < 1e-9, "3600 boundaries are 60 seconds");
    Stop();
}

void Timer() {
    ElapsedTimer timer;
    Check(timer.Tick(5.0, true) == 0, "the first tick measures nothing");
    Check(std::fabs(timer.Tick(5.0 + kFrameSeconds, true) - kFrameSeconds) < 1e-12, "a framed tick is one frame apart");
    Check(timer.Tick(100.0, false) == 0, "a change of source measures nothing");
    Check(timer.Tick(100.5, false) == 0.5, "the host clock measures its own gap");
    Check(timer.Tick(0.0, false) == 0, "a clock that went back measures nothing");
    timer.Restart(10.0, true);
    Check(timer.Tick(10.0, true) == 0, "a tick at the restart point is 0");
    timer.Restart(10.0, true);
    Check(std::fabs(timer.Tick(10.0 + 3 * kFrameSeconds, true) - 0.05) < 1e-12, "restart sets the point the next tick measures from");
    // A session driving the timer: the elapsed time is the frame count over 60, whatever the host clock does.
    Start(kBase);
    ElapsedTimer dialogue;
    dialogue.Tick(SessionSeconds(), ClockActive());
    double total = 0;
    for (uint32_t frame = 1; frame <= 120; ++frame) {
        SetFrame(frame);
        std::this_thread::yield();  // host time passes unevenly; the elapsed time must not care
        total += dialogue.Tick(SessionSeconds(), ClockActive());
    }
    Check(std::fabs(total - 2.0) < 1e-9, "120 frames are 2 session seconds of dialogue time");
    Stop();
}

void Steps() {
    Start(kBase);
    SetFrame(5);
    const uint64_t first = Elapsed100ns();
    Check(first == 5 * 166667, "the first read of a frame is the frame boundary");
    Check(Elapsed100ns() == first + 10 && Elapsed100ns() == first + 20, "each read adds 1 us");
    // Spin as a waiting thread would: time keeps rising and stops before the next frame.
    uint64_t last = 0;
    for (int i = 0; i < 40000; ++i) last = Elapsed100ns();
    Check(last == 5 * 166667 + 166666, "the step is capped at 166666 units");
    Check(Elapsed100ns() == last, "a capped step stays");
    Check(Now100ns() == kBase + 5 * 166667 + 166666 && last < 6 * 166667, "time never reaches the next frame");

    SetFrame(6);
    Check(Elapsed100ns() == 6 * 166667, "a new frame resets the step");
    Check(Elapsed100ns() == 6 * 166667 + 10, "and counts again");

    // The step is per thread: another thread's reads change nothing here, and it starts at 0 itself.
    const uint64_t mine = Elapsed100ns();
    uint64_t theirs_first = 0, theirs_last = 0;
    std::thread other([&] {
        theirs_first = Elapsed100ns();
        for (int i = 0; i < 1000; ++i) theirs_last = Elapsed100ns();
    });
    other.join();
    Check(theirs_first == 6 * 166667, "another thread starts at step 0");
    Check(theirs_last == 6 * 166667 + 10000, "and counts its own reads");
    Check(Elapsed100ns() == mine + 10, "reads on another thread do not move this thread");

    // Start again on the same frame number: every thread's step resets.
    Start(kBase);
    Check(Elapsed100ns() == 0, "a new session resets the step even at the same frame number");
    Stop();
}

void Units() {
    // Start again for each source: the first read of a frame is the boundary, and SetFrame with the same number
    // would not move the step on.
    const auto boundary = [](uint32_t frame) { Start(kBase); SetFrame(frame); };
    for (uint32_t frame = 0; frame <= 100000; frame += 137) {  // 100000 frames keep the products below 2^64
        const uint64_t units = uint64_t(frame) * 166667;
        const Cells cells = CellsAt(frame);
        Check(cells.interrupt == units && cells.system == kBase + units, "cells hold T(frame, 0) in 100 ns");
        Check(cells.tick_ms == uint32_t(units / 10000), "the tick count is in milliseconds");
        boundary(frame);
        Check(Now100ns() == kBase + units, "system time at the boundary");
        boundary(frame);
        Check(Elapsed100ns() == units, "interrupt time at the boundary");
        boundary(frame);
        Check(PerformanceCounter() == units * 3375000 / 10000000, "performance counter at 3375000 Hz agrees at the boundary");
        boundary(frame);
        Check(Tsc() == units * 733333333 / 10000000, "rdtsc at 733333333 Hz agrees at the boundary");
        boundary(frame);
        Check(FrameStep100ns() == 0, "the raster position is at the top of the frame at the boundary");
    }
    Check(ToTicks(10000000, 3375000) == 3375000 && ToTicks(10000000, 733333333) == 733333333, "one second is one hz of ticks");
    Check(ToTicks(0, 3375000) == 0, "zero is zero");
    // Reads inside a frame stay between two boundaries in every unit.
    boundary(10);
    uint64_t pc = 0, tsc = 0;
    for (int i = 0; i < 20000; ++i) { pc = PerformanceCounter(); tsc = Tsc(); }
    Check(pc <= ToTicks(11 * 166667, 3375000) && tsc <= ToTicks(11 * 166667, 733333333), "converted reads do not pass the next boundary");
    Check(pc >= ToTicks(10 * 166667, 3375000) && tsc >= ToTicks(10 * 166667, 733333333), "converted reads never go back past the boundary");
    // The raster position moves through the frame.
    SetFrame(11);  // a new frame number: the step starts again
    uint64_t seen = 0;
    for (int i = 0; i < 20000; ++i) seen = FrameStep100ns();
    Check(seen == 166666, "the raster position reaches the end of the frame");
    Stop();
}

void Writes() {
    g_writes = 0;
    Stop();
    SetCellWriter(Write);
    Check(g_writes == 0, "a writer registered while stopped writes nothing");
    Start(kBase);
    Check(g_writes == 1 && g_written.system == kBase && g_written.interrupt == 0 && g_written.tick_ms == 0, "Start writes the cells of frame 0");
    SetFrame(3);
    Check(g_writes == 2 && g_written.system == kBase + 3 * 166667 && g_written.interrupt == 3 * 166667 &&
          g_written.tick_ms == 3 * 166667 / 10000, "each frame boundary writes the cells");
    Stop();
    SetFrame(4);
    Check(g_writes == 2, "a stopped clock writes nothing");
    SetCellWriter(nullptr);
}
}  // namespace

int main() {
    Inactive();
    FrameBoundaries();
    Seconds();
    Timer();
    Steps();
    Units();
    Writes();
    if (failures) { std::printf("%u failures\n", failures); return 1; }
    std::printf("ok\n");
    return 0;
}
