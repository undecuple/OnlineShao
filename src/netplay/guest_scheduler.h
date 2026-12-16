#pragma once
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <vector>

// <windows.h> defines Yield() as an empty macro, which would swallow the argument of GuestScheduler::Yield(id).
#ifdef Yield
#undef Yield
#endif

namespace openshao::netplay {
// Deterministic scheduler of the guest threads of a netplay session. The original Xbox has one CPU: exactly one guest
// thread runs guest code at a time (it holds the run token) and every switch is decided by guest execution, never by
// the host clock. All operations are deterministic functions of the sequence of calls the token holders make; the
// only blocking inside the scheduler is waiting for the token.
//
// Threads are identified by a uint32_t (the runtime's thread id; UINT32_MAX is reserved). The run queue is
// round-robin by id, ascending, starting after the thread that gives up the token, wrapping around, the giver last.
//
// Virtual time V (100 ns units) starts at the constructor's base and moves only by Quantum() (+quantum) and by idle
// jumps. "Holder" below is the thread that holds the token; every switch point is called by it.
//
// Runtime work (vertical blanks, kernel timers, DPCs) is not run by the scheduler, which never runs guest code. It only
// tracks whether work is pending (Post, SetWorkDeadline) and makes sure some thread gets to run it: when nothing is
// runnable but work is pending, the token goes to a blocked thread that can run work, which resumes from Block with
// Timeout, takes the work (TakeWork) and runs it, and blocks again.
class GuestScheduler {
public:
    static constexpr uint64_t kNoDeadline = UINT64_MAX;
    // T_q: 0.5 ms of virtual time per quantum. Measured 2026-12-16 in a 200 s two-copy run: about 170000 units of V per
    // game frame at this value (one frame is 166667), against about 580000 at the first guess of 20000.
    static constexpr uint64_t kDefaultQuantum = 5000;
    enum class State { Runnable, Blocked, Suspended, Exited };
    enum class WakeReason { Woken, Timeout };
    struct Stats {
        uint64_t switches = 0;        // switch points executed (Quantum, Block, Yield, Exit, Release)
        uint64_t quanta = 0;          // Quantum() calls
        uint64_t idle_jumps = 0;      // times V jumped because nothing was runnable
        uint64_t deadlocks = 0;       // times the deadlock handler was called
        uint64_t periodic_fires = 0;  // periodic callbacks fired
        uint64_t work_handoffs = 0;   // idle switches that handed the token to a blocked thread so it runs posted work
    };
    // Called with the id of the thread whose switch found nothing to run and no deadline to wait for. It runs on
    // that thread, without the scheduler's lock held, so it may call Wake, Suspend, Resume and Add.
    using DeadlockHandler = std::function<void(uint32_t caller)>;
    using PeriodicFn = std::function<void(uint64_t index)>;

    explicit GuestScheduler(uint64_t base, uint64_t quantum = kDefaultQuantum);
    GuestScheduler(const GuestScheduler&) = delete;
    GuestScheduler& operator=(const GuestScheduler&) = delete;

    // --- Setup (any thread, before or while running) ---
    // Replaces the deadlock handler. DEADLOCK: a switch that finds no thread to run, no thread that will arrive (see
    // Enter and Release) and no deadline to jump to calls the handler once, and then
    //   - Block: the caller does NOT stay blocked: it keeps the token and Block returns Timeout;
    //   - Quantum/Yield by a suspended caller: the caller keeps the token and the call returns;
    //   - Exit: the token is left with nobody (the remaining threads wait forever, the handler has been told).
    // The default handler prints one line to stderr.
    void SetDeadlockHandler(DeadlockHandler handler);
    // `fn(index)` is called for index = 0, 1, ... at the virtual times first, first + period, ... See Switch points.
    // A period of 0 is ignored. Callbacks may call Wake, Suspend, Resume, Add and Post, but no switch point.
    // wakes_idle: an idle switch may jump V to this boundary even when no blocked thread has a deadline, as long as a
    // thread can run work (see Switch points). Its callback must Post() or Wake(), or V would race from boundary to
    // boundary. The default keeps the periodic from moving V by itself.
    void Periodic(uint64_t period, uint64_t first, PeriodicFn fn, bool wakes_idle = false);

    // --- Thread lifecycle ---
    // The creator announces a new thread: Runnable, and from now on eligible for the token whether or not its host
    // thread has called Enter yet, so its first turn never depends on host timing. When the token reaches a thread
    // that has not entered, the token waits for it. A no-op for an id that is already known and has not exited.
    void Add(uint32_t id);
    // The new host thread's first call: it is now present, then it blocks until the token reaches it (it returns at
    // once if the token already reached it). If nobody holds the token (the first thread of the session) it takes it
    // at once. Returns at once after Shutdown.
    void Enter(uint32_t id);
    // True once the thread called Enter (and until it exits).
    bool IsPresent(uint32_t id) const;
    // True for an id that was added (or entered) and has not exited.
    bool Knows(uint32_t id) const;

    // --- Switch points (holder only) ---
    // Every switch point first fires the periodic callbacks for each boundary V has crossed since the last switch
    // (in order of time, then registration, on the calling thread, before the token passes), then makes Blocked
    // threads whose deadline <= V Runnable with Timeout, then passes the token to the next runnable present thread.
    // If none is runnable: when a thread is Released the token is left with nobody until it comes back (no jump, no
    // deadlock); otherwise V jumps to the earlier of the next periodic boundary and the earliest
    // deadline of a Blocked thread (that thread wakes with Timeout), and the switch repeats; with no deadline at all
    // that is a deadlock (see SetDeadlockHandler).
    // Posted work (see Runtime work) changes the idle case: if work is pending and a blocked thread can run work, that
    // thread (the switching thread first, otherwise the lowest id) gets the token at once and resumes from Block with
    // Timeout, without V moving. A work deadline and the boundaries of wakes_idle periodics are also jump targets
    // while such a thread exists. Each Block caller must recheck its condition after Timeout, run the work as it
    // returns (TakeWork), and block again.
    //
    // The holder used up a quantum: V += T_q, then switch; keeps the token if it is the only runnable thread.
    void Quantum(uint32_t id);
    // Block until Wake(id) or until V >= deadline. Returns why it resumed. A wake remembered by WakeFromHost is
    // consumed at once (Woken, no switch). An unknown id returns Timeout at once.
    // can_run_work false: this thread is never picked to run posted work while it is blocked (the caller is deep in host
    // code that may hold a lock).
    WakeReason Block(uint32_t id, uint64_t deadline = kNoDeadline, bool can_run_work = true);
    // Pass the token on if another thread is runnable. V does not advance.
    void Yield(uint32_t id);
    // The holder exits; the token passes on. Returns at once.
    void Exit(uint32_t id);
    // The holder gives the token away to wait on something outside the scheduler (a host condition variable). It
    // returns at once and must not run guest code until Reacquire returns. While it is released the token is never
    // left to deadlock or to idle-jump: it will come back.
    void Release(uint32_t id);
    // The released thread is Runnable again and waits for the token (at once if nobody holds it).
    void Reacquire(uint32_t id);

    // --- Any holder (also from a periodic callback or the deadlock handler) ---
    // An object signalled satisfies the wait of `id`: a Blocked thread becomes Runnable and resumes with Woken. True
    // if it was Blocked; otherwise nothing happens (no wake is remembered: the holder cannot hit the window between a
    // waiter queuing itself and blocking, because no switch lies between them).
    bool Wake(uint32_t id);
    // A signal made by a thread that does not hold the token (a host timer, the dpc thread). A Blocked thread wakes as
    // with Wake (and takes the token if nobody holds it); a known thread that is not Blocked gets a remembered wake,
    // which its next Block consumes. Unknown, exited and stopped: nothing. True if the thread was Blocked.
    bool WakeFromHost(uint32_t id);
    // Suspend/resume counts; both return the count before the call, and 0 without effect for an unknown or exited id.
    // A suspended thread is skipped by the queue; it stays in its state (a wake or a deadline still makes it
    // Runnable) and runs once the count is back to 0. Suspending the holder itself takes effect at its next switch
    // point.
    uint32_t Suspend(uint32_t id);
    uint32_t Resume(uint32_t id);

    // --- Runtime work ---
    // Work is a single mark, not a queue: the runtime keeps its own queues and drains them when it holds the token.
    // Marks that work is pending. Any holder, or a periodic callback (which runs without the lock). A no-op after
    // Shutdown.
    void Post();
    // Holder only. True once per pending mark, and clears it. False if `id` is not the holder, after Shutdown, or with
    // nothing pending. The thread that runs work calls it before it runs anything, so work posted meanwhile marks again.
    bool TakeWork(uint32_t id);
    // Holder only. The earliest V at which runtime work falls due (kNoDeadline: none); it replaces the previous value.
    // A switch that finds V >= it marks work pending and clears the deadline.
    void SetWorkDeadline(uint64_t v);

    // --- End of the session (any thread) ---
    // Every thread waiting for the token returns. From then on every switch point returns at once (Block returns
    // Timeout, Enter returns at once) and Wake, WakeFromHost, Suspend and Resume do nothing.
    void Shutdown();
    bool Stopped() const;

    // --- Queries (any thread) ---
    uint64_t Now() const;
    State StateOf(uint32_t id) const;  // Exited for an unknown id
    Stats GetStats() const;

private:
    static constexpr uint32_t kNone = UINT32_MAX;
    struct Thread {
        State state = State::Runnable;  // Runnable or Blocked or Exited; Suspended is a count on top
        bool present = false;           // Enter was called
        bool released = false;          // between Release and Reacquire
        bool pending_wake = false;      // WakeFromHost found the thread not Blocked: the next Block returns at once
        bool can_run_work = true;       // while Blocked: may be handed the token to run posted work
        uint32_t suspend = 0;
        uint64_t deadline = UINT64_MAX;
        WakeReason reason = WakeReason::Woken;
    };
    struct PeriodicEntry {
        uint64_t period = 0, next = 0, index = 0;
        PeriodicFn fn;
        bool wakes_idle = false;
    };
    // A thread that has not entered yet is eligible: the token waits for it.
    static bool Eligible(const Thread& t) {
        return !t.released && t.suspend == 0 && t.state == State::Runnable;
    }
    // Will become eligible without the scheduler's help: released.
    static bool Arriving(const Thread& t) {
        return t.suspend == 0 && t.state == State::Runnable && t.released;
    }

    void Switch(std::unique_lock<std::mutex>& lock, uint32_t from);
    void FirePeriodics(std::unique_lock<std::mutex>& lock);
    void ExpireDeadlines();
    uint32_t PickNext(uint32_t from) const;
    bool AnyArriving() const;
    uint64_t EarliestDeadline() const;
    bool NoneAlive() const;
    uint64_t NextPeriodic() const;
    uint64_t NextIdlePeriodic() const;  // the earliest boundary of the wakes_idle periodics
    // A Blocked thread that may run posted work: `from` if it is one, else the lowest id that is, else kNone.
    uint32_t PickRunner(uint32_t from) const;
    void Deadlock(std::unique_lock<std::mutex>& lock, uint32_t from);
    void WaitToken(std::unique_lock<std::mutex>& lock, uint32_t id);

    mutable std::mutex mutex_;
    std::condition_variable cv_;  // one for all threads; each waits for holder_ == its id
    std::map<uint32_t, Thread> threads_;
    std::vector<PeriodicEntry> periodics_;
    DeadlockHandler deadlock_handler_;
    uint32_t holder_ = kNone;
    bool stopped_ = false;
    bool work_pending_ = false;
    uint64_t work_deadline_ = kNoDeadline;
    uint64_t v_;
    uint64_t quantum_;
    Stats stats_;
};
}  // namespace openshao::netplay
