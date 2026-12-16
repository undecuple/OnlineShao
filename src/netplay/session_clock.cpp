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

struct ThreadStep {
    uint64_t seen = ~0ull;  // the g_state this thread last read
    uint64_t step = 0;      // 100 ns units, 0 to kMaxStep
};
thread_local ThreadStep t_step;

// Units since frame 0 for this thread's next read; moves the thread's step on.
uint64_t NextRead() {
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

Cells CellsAt(uint32_t frame) {
    const uint64_t elapsed = uint64_t(frame) * kFrame100ns;
    Cells cells;
    cells.tick_ms = uint32_t(elapsed / 10000);
    cells.interrupt = elapsed;
    cells.system = g_base.load() + elapsed;
    return cells;
}

void Start(uint64_t base) {
    g_base.store(base);
    g_state.store(((g_state.load() >> 32) + 1) << 32, std::memory_order_release);
    g_active.store(true);
    Publish();
}
void Stop() { g_active.store(false); }
void SetFrame(uint32_t frame) {
    // Only the frame boundary calls this, so a plain read-modify-write of the word is enough.
    g_state.store((g_state.load() & ~0xFFFFFFFFull) | frame, std::memory_order_release);
    if (g_active.load()) Publish();
}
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
