#pragma once
#include <cstdint>
#include <string>
#include "netplay/guest_scheduler.h"
#include "netplay/session_clock.h"

#ifdef Yield  // <windows.h>'s empty Yield() macro (guest_scheduler.h removes it too)
#undef Yield
#endif

// The glue between the runtime and the guest scheduler of a netplay session (guest_scheduler.h). The runtime passes
// thread ids in; this module knows no kernel or SDK types, so host tests can link it.
//
// V, the scheduler's virtual time, is the guest's system time in 100 ns units: it starts at the session's base.
//
// Under the scheduler the guest's interrupts are runtime work on V: one vertical blank per 166667 units (the controller
// ports' records, then the blank's count, event and title callback; the event is reset 1 ms of V later), the kernel's
// timers and its DPCs. The scheduler only marks the work pending; the token holder runs it as it returns from a switch
// point (Enter, Yield, Block, a routine-entry quantum), before any more of its own guest code, and never at call depth
// > 1 or from a capped time read, where host code may hold a lock. When every thread is blocked, an idle switch hands the
// token to a blocked thread that can run work. No host thread runs guest code or writes guest memory.
namespace openshao::netplay::guest_run {
constexpr int32_t kQuantumEntries = 2048;  // the default Q: routine entries per quantum, the timer interrupt

// Called by session::Start. Creates the scheduler at `base` (leaked on purpose: threads that still reach it during
// process exit stay safe), installs the deadlock handler and the vertical blank wait hook. Does nothing when the
// environment variable OPENSHAO_NETPLAY_SCHEDULER is 0 (the turnstile path then runs as before).
void Start(uint64_t base);
// Called by session::FinishLocked: every waiter returns, every switch point returns at once.
void Stop();
// Started, not opted out, not stopped. One relaxed atomic load.
bool Active();
// The calling thread's id if it is scheduled and Active(), else 0. Kernel ids start at 0x10.
uint32_t ScheduledId();

// --- Thread life ---
void OnCreate(uint32_t id, bool suspended);  // the creator, when Active: Add, and Suspend for a suspended start
bool Adopted(uint32_t id);                   // Active and the scheduler knows the id
void Enter(uint32_t id);                     // the new thread's first call
void Exit(uint32_t id);
void OnSuspend(uint32_t id);
void OnResume(uint32_t id);

// --- Switch points (the token holder only). Each publishes V afterwards. ---
void Yield(uint32_t id);
// True when woken, false on timeout (and after Stop, at once: loop only while Active()).
bool Block(uint32_t id, uint64_t deadline);
void Sleep(uint32_t id, uint64_t units);  // until Now() >= Now() + units
uint64_t Now();                           // V
// Any thread: wake `id` from the token holder (Wake) or from a host thread (WakeFromHost).
void WakeWaiter(uint32_t id);

// A wait timeout in the kernel's encoding to a V deadline: INT64_MAX never, 0 now, negative relative (saturating,
// INT64_MIN counts as INT64_MAX), positive an absolute system time in V's base.
constexpr uint64_t DeadlineFrom(int64_t timeout, uint64_t now) {
    if (timeout == INT64_MAX) return GuestScheduler::kNoDeadline;
    if (timeout == 0) return now;
    if (timeout < 0) {
        const uint64_t relative = timeout == INT64_MIN ? uint64_t(INT64_MAX) : uint64_t(-timeout);
        return relative > UINT64_MAX - now ? UINT64_MAX : now + relative;
    }
    return uint64_t(timeout) > now ? uint64_t(timeout) : now;
}
uint64_t DeadlineV(int64_t timeout);  // DeadlineFrom(timeout, Now())

// The next multiple of one frame after `now`, counted from `base`.
constexpr uint64_t NextBlank(uint64_t now, uint64_t base) {
    const uint64_t since = now > base ? now - base : 0;
    return base + (since / session_clock::kFrame100ns + 1) * session_clock::kFrame100ns;
}
// The VBlankWaitHook: on a scheduled thread, blocks until the next blank on V and returns true; otherwise false.
bool BlankWait();

// --- Runtime work (see the module comment) ---
// The kernel's share of a switch point's work: it fires the session timers due at `now` (V) and runs the queued DPCs, and
// returns true if it did anything. Set once by the adapted objects.cpp.
using KernelWork = bool (*)(uint64_t now);
void SetKernelWork(KernelWork work);
// XInitDevices installs the XPP port records' update. Under the guest scheduler the holder runs it once per vertical blank
// on V, just before the blank's hook, so the first insertion and any change reach the game at the same guest point on every
// copy, without waiting for a Present, instead of on the poller's 250 ms host clock.
void SetPortsHook(void (*update)());
// The holder: work was queued (a DPC). The next holder to return from a switch point runs it. No-op when not Active or when
// the caller is not scheduled (ScheduledId() == 0): such work then runs at the next drain, which every blank triggers.
void PostWork();
// The holder: the earliest V at which a session timer falls due. No-op when not Active or when the caller is not
// scheduled; every drain sets it again from the timer queue.
void SetWorkDeadline(uint64_t v);

// The session's T_q (V units per quantum) and Q (routine entries per quantum): the defaults, or OPENSHAO_NETPLAY_TQ and
// OPENSHAO_NETPLAY_Q as read by Start.
uint64_t QuantumV();
int32_t QuantumEntries();
// Empty when the scheduler is opted out or T_q and Q are both at their defaults, otherwise "tq=<n>,q=<n>". It reads the
// environment exactly as Start does, without logging. session.cpp makes it a session condition: a different T_q or Q
// changes V's progression, so the peers and a replay must match.
std::string QuantumCondition();

// One LOGR line: V since start in frames, the scheduler's counters and V per game frame since the last line.
void LogStats(const char* when);
}  // namespace openshao::netplay::guest_run
