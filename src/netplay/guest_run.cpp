#include "netplay/guest_run.h"
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include "core/log.h"
#include "netplay/guest_run_hook.h"
#include "vblank_compat.h"

namespace openshao::netplay::guest_run {
constinit thread_local int32_t t_budget = 0;
constinit thread_local int32_t t_depth = 0;

namespace {
std::atomic<GuestScheduler*> g_sched{nullptr};  // never deleted
std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_base{0};
thread_local uint32_t t_id = 0;           // the scheduled id of this host thread, 0 if none
thread_local bool t_logged_depth = false;

std::mutex g_stats_lock;
uint64_t g_last_v = 0;      // V since start at the last LogStats
uint32_t g_last_frame = 0;  // the session frame at the last LogStats

std::atomic<uint64_t> g_quantum_v{GuestScheduler::kDefaultQuantum};  // T_q
std::atomic<int32_t> g_quantum_entries{kQuantumEntries};             // Q
std::mutex g_work_lock;                                              // a leaf: never held across a call out
std::deque<bool> g_blanks;  // under g_work_lock: false = a blank, true = its event reset
std::atomic<KernelWork> g_kernel_work{nullptr};
std::atomic<void (*)()> g_ports_hook{nullptr};
std::atomic<uint64_t> g_blanks_run{0}, g_work_runs{0};
constexpr int kWorkPasses = 16;
constexpr uint64_t kBlankEventReset = 10000;  // 1 ms of V after the blank, as the SDK's blank thread sleeps

GuestScheduler* Sched() { return g_sched.load(std::memory_order_acquire); }

// Called by the thread that returns from a switch point: the holder, so the time cells are written in holder order.
// The session clock's virtual mode takes V since start and a step cap one below the quantum, so a read never reaches
// the next quantum's V.
void PublishV() {
    GuestScheduler* s = Sched();
    if (!s || !g_active.load(std::memory_order_relaxed)) return;  // a thread that returns after Stop must not re-enter virtual mode
    session_clock::SetVirtual(s->Now() - g_base.load(std::memory_order_relaxed),
                              g_quantum_v.load(std::memory_order_relaxed) - 1);
}

void QueueBlank(bool end) {
    std::lock_guard lock(g_work_lock);
    g_blanks.push_back(end);
}

void OnDeadlock(uint32_t caller) {
    static std::atomic<uint64_t> count{0};
    const uint64_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (GuestScheduler* s = Sched(); s && (n <= 8 || n % 4096 == 0)) {
        const auto stats = s->GetStats();
        LOGR("netplay: guest scheduler deadlock %" PRIu64 ": thread %X has nothing to run and no deadline, V %" PRIu64
             ", %" PRIu64 " switches, %" PRIu64 " quanta, %" PRIu64 " idle jumps",
             n, unsigned(caller), s->Now() - g_base.load(std::memory_order_relaxed), stats.switches, stats.quanta,
             stats.idle_jumps);
    }
    // The caller keeps the token. With the blanks and the timers on V, a deadlock means no blocked thread can run work
    // (all are suspended or at call depth > 1) and no thread has a deadline. A host thread that signals (WakeFromHost)
    // can still make a thread runnable, so it is polled: the 1 ms lets that signal arrive, and a Wait whose Block timed
    // out before its V deadline blocks again.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Posted work (vertical blanks with the controller ports, then the kernel's timers and DPCs), run by the holder as it
// returns from a switch point, before any more of its own guest code. Not at call depth > 1 (host code may hold a lock;
// the scheduler hands idle work only to threads blocked at depth <= 1). A drain paused in guest code (depth 2) does not
// stop another holder at depth <= 1 from draining: each item is popped under its lock before it runs. At most
// kWorkPasses rounds; the rest is posted again for the next switch.
void RunPending(uint32_t id) {
    if (t_depth > 1) return;
    GuestScheduler* s = Sched();
    if (!s || !g_active.load(std::memory_order_relaxed) || !s->TakeWork(id)) return;
    for (int pass = 0;; ++pass) {
        bool any = false;
        for (;;) {
            bool end = false;
            {
                std::lock_guard lock(g_work_lock);
                if (g_blanks.empty()) break;
                end = g_blanks.front();
                g_blanks.pop_front();
            }
            if (!end) {
                g_blanks_run.fetch_add(1, std::memory_order_relaxed);
                if (const auto ports = g_ports_hook.load(std::memory_order_acquire)) ports();
            }
            if (const auto blank = openshao::VBlankRunHook().load(std::memory_order_acquire)) blank(end);
            any = true;
        }
        if (const KernelWork work = g_kernel_work.load(std::memory_order_acquire)) any = work(s->Now()) || any;
        if (!any) break;
        if (pass + 1 == kWorkPasses) {
            s->Post();
            break;
        }
    }
    g_work_runs.fetch_add(1, std::memory_order_relaxed);
}

// The timer interrupt: the holder used up a quantum. run_work false for a capped time read, which can happen inside an
// HLE or host function at depth <= 1 that may hold a lock, with session_clock's in_hook set: guest code run there could
// re-enter that lock and its own time reads could not move V. The work mark stays set for the next switch point.
void QuantumAt(bool run_work) {
    const uint32_t id = ScheduledId();
    if (!id) {
        t_budget = 0;
        return;
    }
    if (t_depth > 1) {
        t_budget = 1;  // host code may hold a lock: the quantum is deferred to the next entry, not lost
        return;
    }
    t_budget = g_quantum_entries.load(std::memory_order_relaxed);
    Sched()->Quantum(id);
    PublishV();
    if (run_work) RunPending(id);
}

// A time read whose step reached the cap: on a scheduled thread this is the timer interrupt, so V moves on by a quantum.
void OnCap() { QuantumAt(false); }

// Unset or empty gives the fallback; otherwise the whole string must be a number in [lo, hi].
uint64_t EnvNumber(const char* name, uint64_t fallback, uint64_t lo, uint64_t hi, bool log) {
    const char* text = std::getenv(name);
    if (!text || !*text) return fallback;
    char* end = nullptr;
    const uint64_t value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0' || value < lo || value > hi) {
        if (log) LOGW("netplay: %s=%s ignored (%" PRIu64 " to %" PRIu64 ")", name, text, lo, hi);
        return fallback;
    }
    return value;
}
constexpr uint64_t kMinQuantumV = 100, kMaxQuantumV = 1666670;  // 0.01 ms to 10 frames
constexpr uint64_t kMinQuantumEntries = 1, kMaxQuantumEntries = 1048576;
bool OptedOut() {
    const char* option = std::getenv("OPENSHAO_NETPLAY_SCHEDULER");
    return option && std::strcmp(option, "0") == 0;
}
}  // namespace

void QuantumDue() { QuantumAt(true); }

void Start(uint64_t base) {
    if (OptedOut()) {
        LOGR("netplay: guest scheduler off (OPENSHAO_NETPLAY_SCHEDULER=0), server turnstile path");
        return;
    }
    const uint64_t tq = EnvNumber("OPENSHAO_NETPLAY_TQ", GuestScheduler::kDefaultQuantum, kMinQuantumV, kMaxQuantumV, true);
    const int32_t q = int32_t(EnvNumber("OPENSHAO_NETPLAY_Q", uint64_t(kQuantumEntries), kMinQuantumEntries,
                                        kMaxQuantumEntries, true));
    const bool changed = tq != GuestScheduler::kDefaultQuantum || q != kQuantumEntries;
    g_quantum_v.store(tq, std::memory_order_relaxed);
    g_quantum_entries.store(q, std::memory_order_relaxed);
    LOGR("netplay: guest scheduler T_q %" PRIu64 " (100 ns units), Q %d routine entries%s", tq, int(q),
         changed ? ", set by the environment" : "");
    auto* sched = new GuestScheduler(base, tq);
    sched->SetDeadlockHandler(&OnDeadlock);
    g_base.store(base, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_stats_lock);
        g_last_v = 0;
        g_last_frame = 0;
    }
    {
        std::lock_guard lock(g_work_lock);
        g_blanks.clear();
    }
    // The blanks sit at base + n * 166667, the same boundaries as NextBlank and BlankWait. The event's reset follows
    // 1 ms of V after each. Both post work, so an idle jump may stop at them while a thread can run it.
    sched->Periodic(session_clock::kFrame100ns, base + session_clock::kFrame100ns,
                    [sched](uint64_t) { QueueBlank(false); sched->Post(); }, true);
    sched->Periodic(session_clock::kFrame100ns, base + session_clock::kFrame100ns + kBlankEventReset,
                    [sched](uint64_t) { QueueBlank(true); sched->Post(); }, true);
    g_sched.store(sched, std::memory_order_release);
    g_active.store(true, std::memory_order_release);
    openshao::VBlankWaitHook().store(&BlankWait, std::memory_order_release);
    session_clock::SetCapHook(&OnCap);
    PublishV();
}

void Stop() {
    GuestScheduler* s = Sched();
    if (!s) return;
    g_active.store(false, std::memory_order_release);
    s->Shutdown();
    session_clock::SetCapHook(nullptr);
    session_clock::ClearVirtual();  // the clock goes back to frames (or to the host once session::Stop stops it)
}

bool Active() { return g_active.load(std::memory_order_relaxed); }

uint32_t ScheduledId() { return Active() ? t_id : 0; }

void OnCreate(uint32_t id, bool suspended) {
    if (!Active()) return;
    GuestScheduler* s = Sched();
    s->Add(id);
    if (suspended) s->Suspend(id);
}

bool Adopted(uint32_t id) {
    GuestScheduler* s = Sched();
    return Active() && s && s->Knows(id);
}

void Enter(uint32_t id) {
    GuestScheduler* s = Sched();
    if (!s || !Active()) return;
    t_id = id;
    t_budget = g_quantum_entries.load(std::memory_order_relaxed);
    t_depth = 0;
    s->Enter(id);
    PublishV();
    RunPending(id);
}

void Exit(uint32_t id) {
    if (GuestScheduler* s = Sched()) s->Exit(id);
    t_id = 0;
    t_budget = 0;
    t_depth = 0;
}

void OnSuspend(uint32_t id) {
    if (Adopted(id)) Sched()->Suspend(id);
}

void OnResume(uint32_t id) {
    if (Adopted(id)) Sched()->Resume(id);
}

void Yield(uint32_t id) {
    GuestScheduler* s = Sched();
    if (!s) return;
    s->Yield(id);
    PublishV();
    RunPending(id);
}

bool Block(uint32_t id, uint64_t deadline) {
    GuestScheduler* s = Sched();
    if (!s) return false;
    if (t_depth > 1 && !t_logged_depth) {
        t_logged_depth = true;
        LOGW("netplay: guest thread %X blocks inside host-called guest code (call depth %d): a host lock may be held",
             unsigned(id), int(t_depth));
    }
    const bool woken = s->Block(id, deadline, t_depth <= 1) == GuestScheduler::WakeReason::Woken;
    PublishV();
    RunPending(id);
    return woken;
}

uint64_t Now() {
    GuestScheduler* s = Sched();
    return s ? s->Now() : 0;
}

void Sleep(uint32_t id, uint64_t units) {
    const uint64_t now = Now();
    const uint64_t target = units > UINT64_MAX - now ? UINT64_MAX - 1 : now + units;
    while (Active() && Now() < target) Block(id, target);  // a wake that is not for this sleep does not end it
}

uint64_t DeadlineV(int64_t timeout) { return DeadlineFrom(timeout, Now()); }

void WakeWaiter(uint32_t id) {
    GuestScheduler* s = Sched();
    if (!s || !Active()) return;
    if (ScheduledId() != 0) s->Wake(id);
    else s->WakeFromHost(id);
}

bool BlankWait() {
    const uint32_t id = ScheduledId();
    if (!id) return false;
    const uint64_t target = NextBlank(Now(), g_base.load(std::memory_order_relaxed));
    while (Active() && Now() < target) Block(id, target);
    return true;
}

void SetKernelWork(KernelWork work) { g_kernel_work.store(work, std::memory_order_release); }

void SetPortsHook(void (*update)()) { g_ports_hook.store(update, std::memory_order_release); }

void PostWork() {
    if (!ScheduledId()) return;
    if (GuestScheduler* s = Sched()) s->Post();
}

void SetWorkDeadline(uint64_t v) {
    if (!ScheduledId()) return;
    if (GuestScheduler* s = Sched()) s->SetWorkDeadline(v);
}

uint64_t QuantumV() { return g_quantum_v.load(std::memory_order_relaxed); }

int32_t QuantumEntries() { return g_quantum_entries.load(std::memory_order_relaxed); }

std::string QuantumCondition() {
    if (OptedOut()) return std::string();
    const uint64_t tq = EnvNumber("OPENSHAO_NETPLAY_TQ", GuestScheduler::kDefaultQuantum, kMinQuantumV, kMaxQuantumV, false);
    const uint64_t q = EnvNumber("OPENSHAO_NETPLAY_Q", uint64_t(kQuantumEntries), kMinQuantumEntries, kMaxQuantumEntries,
                                 false);
    if (tq == GuestScheduler::kDefaultQuantum && q == uint64_t(kQuantumEntries)) return std::string();
    return "tq=" + std::to_string(tq) + ",q=" + std::to_string(q);
}

void LogStats(const char* when) {
    GuestScheduler* s = Sched();
    if (!s) return;
    const auto stats = s->GetStats();
    const uint64_t v = s->Now() - g_base.load(std::memory_order_relaxed);
    const uint32_t frame = session_clock::Frame();
    double per_frame = 0;
    {
        std::lock_guard lock(g_stats_lock);
        if (frame > g_last_frame) per_frame = double(v - g_last_v) / double(frame - g_last_frame);
        g_last_v = v;
        g_last_frame = frame;
    }
    LOGR("netplay: guest scheduler %s: V %.2f frames, %" PRIu64 " quanta, %" PRIu64 " switches, %" PRIu64
         " idle jumps, %" PRIu64 " deadlocks, %" PRIu64 " periodic fires, %" PRIu64 " work handoffs, %" PRIu64
         " blanks run, %" PRIu64 " work runs, %.0f V units per game frame",
         when ? when : "", double(v) / double(session_clock::kFrame100ns), stats.quanta, stats.switches,
         stats.idle_jumps, stats.deadlocks, stats.periodic_fires, stats.work_handoffs,
         g_blanks_run.load(std::memory_order_relaxed), g_work_runs.load(std::memory_order_relaxed), per_frame);
}
}  // namespace openshao::netplay::guest_run
