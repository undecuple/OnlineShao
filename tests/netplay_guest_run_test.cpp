#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "core/log.h"
#include "netplay/guest_run.h"
#include "netplay/guest_run_hook.h"
#include "vblank_compat.h"

namespace logx {
void Write(Level, const char*, ...) {}
void Flush() {}
}  // namespace logx

namespace run = openshao::netplay::guest_run;
using openshao::netplay::GuestScheduler;
namespace clock100 = openshao::netplay::session_clock;

static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

// Deadlines in the kernel's encoding.
static_assert(run::DeadlineFrom(INT64_MAX, 500) == GuestScheduler::kNoDeadline);
static_assert(run::DeadlineFrom(0, 500) == 500);
static_assert(run::DeadlineFrom(-100, 500) == 600);
static_assert(run::DeadlineFrom(INT64_MIN, 500) == 500 + uint64_t(INT64_MAX));
static_assert(run::DeadlineFrom(INT64_MIN, UINT64_MAX - 1) == UINT64_MAX);
static_assert(run::DeadlineFrom(900, 500) == 900);
static_assert(run::DeadlineFrom(300, 500) == 500);
// Blanks count from the base.
static_assert(run::NextBlank(1000, 1000) == 1000 + clock100::kFrame100ns);
static_assert(run::NextBlank(1000 + clock100::kFrame100ns - 1, 1000) == 1000 + clock100::kFrame100ns);
static_assert(run::NextBlank(1000 + clock100::kFrame100ns, 1000) == 1000 + 2 * clock100::kFrame100ns);

// Three host threads stand for guest threads. Each runs five quanta of routine entries, logging its id at the start of
// each. Host jitter (a different sleep before each thread's Enter and between its quanta) must not change the log.
static std::vector<uint32_t> InterleavingRun(unsigned seed, uint64_t* final_v) {
    constexpr uint64_t kBase = 1000;
    constexpr uint32_t kFirst = 0x10, kThreads = 3;
    constexpr int kQuanta = 5;
    std::vector<uint32_t> log;  // appended by the token holder only
    run::Start(kBase);
    for (uint32_t i = 0; i < kThreads; ++i) run::OnCreate(kFirst + 4 * i, false);  // the creator, before any thread runs
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            const uint32_t id = kFirst + 4 * i;
            std::this_thread::sleep_for(std::chrono::microseconds((seed * 7919u + i * 104729u) % 1500));
            run::Enter(id);
            for (int q = 0; q < kQuanta; ++q) {
                log.push_back(id);
                for (int32_t n = 0; n < run::kQuantumEntries; ++n) run::CountRoutine();
                if ((seed + q + i) % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            run::Exit(id);
        });
    }
    for (auto& t : threads) t.join();
    *final_v = run::Now() - kBase;
    run::Stop();
    return log;
}

static void Interleaving() {
    uint64_t first_v = 0;
    const std::vector<uint32_t> first = InterleavingRun(0, &first_v);
    Check(first.size() == 15, "every thread ran its five quanta");
    Check(first_v >= 15 * GuestScheduler::kDefaultQuantum, "V advances by T_q per Q entries, over all threads");
    for (unsigned seed = 1; seed < 30; ++seed) {
        uint64_t v = 0;
        const std::vector<uint32_t> log = InterleavingRun(seed, &v);
        Check(log == first, "the interleaving does not depend on host timing");
        Check(v == first_v, "V at the end does not depend on host timing");
    }
}

// Stop releases a thread that is blocked with no deadline, and Block returns false.
static void StopReleases() {
    constexpr uint32_t kA = 0x10, kB = 0x14;
    std::atomic<bool> b_returned{false};
    std::atomic<bool> b_result{true};
    run::Start(1000);
    run::OnCreate(kA, false);
    run::OnCreate(kB, false);
    std::thread a([&] {
        run::Enter(kA);
        run::Yield(kA);  // B enters, blocks for ever, and the token comes back
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Check(!b_returned.load(), "the blocked thread waits while the scheduler runs");
        run::Stop();
        run::Exit(kA);
    });
    std::thread b([&] {
        run::Enter(kB);
        b_result.store(run::Block(kB, GuestScheduler::kNoDeadline));
        b_returned.store(true);
        run::Exit(kB);
    });
    a.join();
    b.join();
    Check(b_returned.load() && !b_result.load(), "Stop releases a blocked thread, and its Block reports no wake");
    Check(!run::Active(), "Active is false after Stop");
}

// Hooks that record their calls; the token holder is the only caller, so the vectors need no lock.
static std::vector<int> g_events;        // 2 = ports update, 0 = blank, 1 = blank's event reset
static std::vector<uint64_t> g_kernel;   // `now` of every kernel work call
static void TestPorts() { g_events.push_back(2); }
static void TestBlank(bool end) { g_events.push_back(end ? 1 : 0); }
static bool TestKernel(uint64_t now) {
    g_kernel.push_back(now);
    return false;
}
static void ResetHooks() {
    run::SetKernelWork(nullptr);
    run::SetPortsHook(nullptr);
    openshao::VBlankRunHook().store(nullptr);
}

// The blank on V: the ports update, then the blank hook, both before BlankWait returns; the reset 1 ms of V later.
static void BlankOnV() {
    constexpr uint64_t kBase = 1000;
    constexpr uint32_t kId = 0x10;
    g_events.clear();
    run::Start(kBase);
    run::OnCreate(kId, false);
    run::Enter(kId);
    run::SetPortsHook(&TestPorts);
    openshao::VBlankRunHook().store(&TestBlank);
    Check(run::BlankWait(), "blank on V: a scheduled thread waits for the blank");
    Check(g_events == std::vector<int>({2, 0}), "blank on V: the ports update, then the blank, before BlankWait returns");
    Check(run::Now() == kBase + clock100::kFrame100ns, "blank on V: BlankWait ends at base + 166667");
    run::Sleep(kId, 20000);
    Check(g_events == std::vector<int>({2, 0, 1}), "blank on V: the event reset 1 ms later, no further ports update");
    Check(run::Now() == kBase + clock100::kFrame100ns + 20000, "blank on V: Sleep ends at its target");
    run::Exit(kId);
    run::Stop();
    ResetHooks();
}

// A work deadline makes the kernel's work run at that V, before Sleep returns.
static void KernelWorkOnDeadline() {
    constexpr uint64_t kBase = 1000;  // no blank or reset boundary lies in [kBase, kBase + 10000]
    constexpr uint32_t kId = 0x10;
    g_kernel.clear();
    run::Start(kBase);
    run::OnCreate(kId, false);
    run::Enter(kId);
    run::SetKernelWork(&TestKernel);
    run::SetWorkDeadline(run::Now() + 5000);
    run::Sleep(kId, 10000);
    Check(g_kernel.size() == 1 && g_kernel[0] == kBase + 5000, "kernel work: run once at the work deadline");
    Check(run::Now() == kBase + 10000, "kernel work: Sleep ends at its target");
    run::Exit(kId);
    run::Stop();
    ResetHooks();
}

// Posted work does not run inside host-called guest code (depth 2); the next switch point at depth 0 runs it.
static void WorkWaitsForDepth() {
    constexpr uint32_t kId = 0x10;
    g_kernel.clear();
    run::Start(1000);
    run::OnCreate(kId, false);
    run::Enter(kId);
    run::SetKernelWork(&TestKernel);
    run::PostWork();
    {
        run::DepthScope a;
        run::DepthScope b;
        run::Yield(kId);
        Check(g_kernel.empty(), "depth: posted work does not run at depth 2");
    }
    run::Yield(kId);
    Check(g_kernel.size() == 1, "depth: the next switch point at depth 0 runs it");
    run::Exit(kId);
    run::Stop();
    ResetHooks();
}

static void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// OPENSHAO_NETPLAY_TQ and OPENSHAO_NETPLAY_Q set T_q and Q; the condition names a non-default setting.
static void QuantumFromEnvironment() {
    constexpr uint64_t kBase = 1000;
    constexpr uint32_t kId = 0x10;
    SetEnv("OPENSHAO_NETPLAY_TQ", nullptr);
    SetEnv("OPENSHAO_NETPLAY_Q", nullptr);
    Check(run::QuantumCondition().empty(), "quantum: no condition with both unset");
    SetEnv("OPENSHAO_NETPLAY_TQ", "40000");
    SetEnv("OPENSHAO_NETPLAY_Q", "16");
    Check(run::QuantumCondition() == "tq=40000,q=16", "quantum: the condition names both values");
    run::Start(kBase);
    Check(run::QuantumV() == 40000 && run::QuantumEntries() == 16, "quantum: Start takes T_q and Q");
    run::OnCreate(kId, false);
    run::Enter(kId);
    for (int i = 0; i < 16; ++i) run::CountRoutine();
    Check(run::Now() == kBase + 40000, "quantum: 16 routine entries move V by 40000");
    run::Exit(kId);
    run::Stop();
    SetEnv("OPENSHAO_NETPLAY_TQ", "abc");
    SetEnv("OPENSHAO_NETPLAY_Q", nullptr);
    Check(run::QuantumCondition().empty(), "quantum: an unparsable T_q is the default, so no condition");
    run::Start(kBase);
    Check(run::QuantumV() == GuestScheduler::kDefaultQuantum && run::QuantumEntries() == run::kQuantumEntries,
          "quantum: an unparsable T_q falls back to the default");
    run::Stop();
    SetEnv("OPENSHAO_NETPLAY_TQ", nullptr);
    SetEnv("OPENSHAO_NETPLAY_Q", nullptr);
}

int main() {
    constexpr uint64_t kBase = 1000, kQ = GuestScheduler::kDefaultQuantum;
    constexpr uint32_t kId = 0x10;
    Check(!run::Active() && run::ScheduledId() == 0 && !run::BlankWait(), "inactive before Start");

    run::Start(kBase);
    Check(run::Active(), "Start activates");
    Check(openshao::VBlankWaitHook().load() == &run::BlankWait, "Start installs the blank hook");
    Check(!run::BlankWait(), "an unscheduled thread gets the host clock");
    Check(!run::Adopted(kId), "an unknown id is not adopted");
    run::OnCreate(kId, false);
    Check(run::Adopted(kId), "OnCreate adds the thread");
    run::Enter(kId);  // this thread stands for the guest thread
    Check(run::ScheduledId() == kId, "Enter sets the thread's id");
    Check(run::Now() == kBase, "V starts at the base");

    // A quantum every kQuantumEntries routine entries.
    for (int32_t i = 0; i < 3 * run::kQuantumEntries; ++i) run::CountRoutine();
    Check(run::Now() == kBase + 3 * kQ, "three quanta of entries advance V three times");

    // Inside host-called guest code the quantum is deferred, then taken at the first entry outside.
    {
        run::DepthScope a;
        run::DepthScope b;
        for (int32_t i = 0; i < run::kQuantumEntries + 5; ++i) run::CountRoutine();
        Check(run::Now() == kBase + 3 * kQ, "no quantum at depth 2");
    }
    run::CountRoutine();
    Check(run::Now() == kBase + 4 * kQ, "the deferred quantum is taken at depth 0");

    // The blank wait ends on the next frame boundary of V.
    Check(run::BlankWait(), "a scheduled thread waits for the blank itself");
    Check(run::Now() == kBase + clock100::kFrame100ns, "the blank wait ends at the next blank");
    run::Sleep(kId, 5000);
    Check(run::Now() == kBase + clock100::kFrame100ns + 5000, "Sleep jumps V when nothing else runs");
    Check(run::DeadlineV(-100) == run::Now() + 100, "DeadlineV is relative to V");

    // A signal from an unscheduled host thread before the wait is remembered.
    std::thread host([&] { run::WakeWaiter(kId); });
    host.join();
    Check(run::Block(kId, GuestScheduler::kNoDeadline), "a remembered host wake ends the next Block");
    Check(run::Block(kId, run::Now() + 10) == false, "an unwoken Block ends by its deadline");

    run::Exit(kId);
    Check(run::ScheduledId() == 0 && !run::Adopted(kId), "Exit clears the thread");
    run::Stop();
    Check(!run::Active(), "Stop deactivates");
    BlankOnV();
    KernelWorkOnDeadline();
    WorkWaitsForDepth();
    QuantumFromEnvironment();
    Interleaving();
    StopReleases();
    if (failures) return 1;
    std::printf("netplay_guest_run_test: ok\n");
    return 0;
}
