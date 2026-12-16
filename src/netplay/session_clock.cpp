#include "netplay/session_clock.h"
#include <algorithm>
#include <atomic>

namespace openshao::netplay::session_clock {
namespace {
std::atomic<bool> g_active{false};
// (epoch << 32) | frame in one word, so a reader sees a matching pair. Start moves the epoch on, which resets
// every thread's step even when the frame number repeats.
std::atomic<uint64_t> g_state{0};
std::atomic<uint64_t> g_base{kDefaultBase};
std::atomic<CellWriter> g_writer{nullptr};

// Virtual mode (SetVirtual): the guest's time is V since the session base, set by the guest scheduler.
std::atomic<bool> g_virtual{false};
std::atomic<uint64_t> g_elapsed{0};
std::atomic<uint64_t> g_max_step{0};
std::atomic<CapHook> g_cap_hook{nullptr};

struct ThreadStep {
    uint64_t seen = ~0ull;  // the g_state this thread last read
    uint64_t step = 0;      // 100 ns units, 0 to kMaxStep
    // Virtual mode keeps its own step, so leaving it never leaves a stale frame-mode step behind.
    uint64_t v_epoch = ~0ull;    // the session epoch of the last virtual read
    uint64_t v_elapsed = ~0ull;  // the elapsed value of the last virtual read
    uint64_t v_step = 0;         // 100 ns units, 0 to the step cap
    bool in_hook = false;
};
thread_local ThreadStep t_step;

// Units since the session base for this thread's next read in virtual mode.
uint64_t NextVirtualRead() {
    const uint64_t epoch = g_state.load(std::memory_order_acquire) >> 32;
    uint64_t elapsed = g_elapsed.load(std::memory_order_acquire);
    const uint64_t cap = g_max_step.load(std::memory_order_acquire);
    if (t_step.v_epoch != epoch || t_step.v_elapsed != elapsed) {
        t_step.v_epoch = epoch;
        t_step.v_elapsed = elapsed;
        t_step.v_step = 0;
    }
    // v_step goes one step past the cap after the read that returned the cap: only a read after that one (the
    // thread keeps reading a time that no longer moves) calls the hook.
    if (t_step.v_step > cap) {
        // The thread has used up the quantum's reads: the hook lets the scheduler move V on.
        if (const auto hook = g_cap_hook.load(std::memory_order_acquire); hook && !t_step.in_hook) {
            t_step.in_hook = true;
            hook();
            t_step.in_hook = false;
            const uint64_t after = g_elapsed.load(std::memory_order_acquire);
            if (after != elapsed) {
                elapsed = after;
                t_step.v_elapsed = elapsed;
                t_step.v_step = 0;
            }
        }
    }
    const uint64_t at = elapsed + std::min(t_step.v_step, cap);
    t_step.v_step = std::min(t_step.v_step + kReadStep, cap + kReadStep);
    return at;
}

// Units since frame 0 for this thread's next read; moves the thread's step on.
uint64_t NextRead() {
    if (g_virtual.load(std::memory_order_acquire)) return NextVirtualRead();
    const uint64_t state = g_state.load(std::memory_order_acquire);
    if (t_step.seen != state) {
        t_step.seen = state;
        t_step.step = 0;
    }
    const uint64_t at = (state & 0xFFFFFFFFull) * kFrame100ns + t_step.step;
    t_step.step = std::min(t_step.step + kReadStep, kMaxStep);
    return at;
}
void Publish() {
    if (const auto writer = g_writer.load()) writer(CellsAt(Frame()));
}
}  // namespace

uint64_t ToTicks(uint64_t units100ns, uint64_t hz) {
    return units100ns / kUnitsPerSecond * hz + units100ns % kUnitsPerSecond * hz / kUnitsPerSecond;
}

double SecondsAtFrame(uint32_t frame) { return double(frame) / 60.0; }
double SessionSeconds() { return SecondsAtFrame(Frame()); }

Cells CellsAt(uint32_t frame) { return CellsAtElapsed(uint64_t(frame) * kFrame100ns); }

Cells CellsAtElapsed(uint64_t elapsed) {
    Cells cells;
    cells.tick_ms = uint32_t(elapsed / 10000);
    cells.interrupt = elapsed;
    cells.system = g_base.load() + elapsed;
    return cells;
}

void Start(uint64_t base) {
    g_base.store(base);
    g_virtual.store(false, std::memory_order_release);
    g_state.store(((g_state.load() >> 32) + 1) << 32, std::memory_order_release);
    g_active.store(true);
    Publish();
}
void Stop() { g_active.store(false); }
void SetFrame(uint32_t frame) {
    // Only the frame boundary calls this, so a plain read-modify-write of the word is enough.
    g_state.store((g_state.load() & ~0xFFFFFFFFull) | frame, std::memory_order_release);
    // In virtual mode the frame count is only a count: the guest's time and the cells follow V.
    if (g_active.load() && !g_virtual.load(std::memory_order_acquire)) Publish();
}
void SetVirtual(uint64_t elapsed, uint64_t max_step) {
    g_max_step.store(max_step, std::memory_order_release);
    const bool changed = g_elapsed.exchange(elapsed, std::memory_order_acq_rel) != elapsed;
    const bool entering = !g_virtual.exchange(true, std::memory_order_acq_rel);
    if (g_active.load() && (changed || entering)) {
        if (const auto writer = g_writer.load()) writer(CellsAtElapsed(elapsed));
    }
}
void ClearVirtual() { g_virtual.store(false, std::memory_order_release); }
void SetCapHook(CapHook hook) { g_cap_hook.store(hook, std::memory_order_release); }
void SetCellWriter(CellWriter writer) {
    g_writer.store(writer);
    if (writer && g_active.load()) Publish();
}

bool ClockActive() { return g_active.load(std::memory_order_relaxed); }
uint32_t Frame() { return uint32_t(g_state.load(std::memory_order_acquire) & 0xFFFFFFFFull); }

uint64_t Now100ns() { return g_base.load() + NextRead(); }
uint64_t Elapsed100ns() { return NextRead(); }
uint64_t PerformanceCounter() { return ToTicks(NextRead(), kPerformanceHz); }
uint64_t Tsc() { return ToTicks(NextRead(), kTscHz); }
uint64_t FrameStep100ns() { return NextRead() % kFrame100ns; }
}  // namespace openshao::netplay::session_clock
