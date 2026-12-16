#include "netplay/server_turnstile.h"
#include <chrono>
#include <cstdio>

namespace openshao::netplay {
bool ServerTurnstile::AllSettledLocked() const {
    for (const Slot& s : slots_)
        if (!SettledLocked(s)) return false;
    return true;
}

void ServerTurnstile::WaitAllSettled(std::unique_lock<std::mutex>& lock, const char* where) {
    unsigned stalls = 0;
    while (!cv_.wait_for(lock, std::chrono::seconds(5), [&] { return stopped_ || AllSettledLocked(); }))
        if (++stalls <= 3)
            for (unsigned r = 0; r < kRoles; ++r) {
                const Slot& t = slots_[r];
                std::fprintf(stderr, "turnstile: %s stalled %us: role %u expected %d registered %d exited %d parked %d grants %llu consumed %llu\n",
                             where, stalls * 5, r, int(t.expected), int(t.registered), int(t.exited), int(t.parked),
                             (unsigned long long)t.grants, (unsigned long long)t.consumed);
            }
}

void ServerTurnstile::Expect() {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    for (Slot& s : slots_) {
        if (s.exited) s = Slot{};  // threads of an earlier start are gone: the new ones register afresh
        s.expected = true;
    }
    armed_.store(true, std::memory_order_relaxed);
    cv_.notify_all();
}

void ServerTurnstile::Unexpect() {
    std::lock_guard lock(mutex_);
    for (Slot& s : slots_)
        if (!s.registered) s.expected = false;
    cv_.notify_all();
}

bool ServerTurnstile::Enter(Role role) {
    std::lock_guard lock(mutex_);
    if (stopped_ || !armed_.load(std::memory_order_relaxed)) return false;
    Slot& s = slots_[role];
    s.registered = true;
    s.exited = false;
    s.expected = true;
    cv_.notify_all();
    if (announced_) return false;
    for (const Slot& t : slots_)
        if (!t.registered) return false;
    return announced_ = true;
}

void ServerTurnstile::Leave(Role role) {
    std::lock_guard lock(mutex_);
    Slot& s = slots_[role];
    if (!s.registered) return;
    s.exited = true;
    s.parked = false;
    cv_.notify_all();
}

bool ServerTurnstile::Park(Role role) {
    std::unique_lock lock(mutex_);
    Slot& s = slots_[role];
    if (stopped_ || !armed_.load(std::memory_order_relaxed) || !s.registered || s.exited) return false;
    ++s.entries;
    s.parked = true;
    cv_.notify_all();  // the game thread may be waiting for this park
    cv_.wait(lock, [&] { return stopped_ || s.grants > s.consumed; });
    s.parked = false;
    if (s.grants == s.consumed) return false;  // woken by Shutdown without a turn
    ++s.consumed;
    return true;
}

bool ServerTurnstile::ResumeC() {
    std::lock_guard lock(mutex_);
    const Slot& c = slots_[C];
    if (stopped_ || !armed_.load(std::memory_order_relaxed) || !c.registered || c.exited) return false;
    c_resumed_ = true;
    return true;
}

void ServerTurnstile::RunTurn(std::unique_lock<std::mutex>& lock, Role role) {
    Slot& s = slots_[role];
    // A role that is still running its last turn, or has not registered yet, is waited for first.
    unsigned pre = 0;
    while (!cv_.wait_for(lock, std::chrono::seconds(5), [&] { return stopped_ || SettledLocked(s); }))
        if (++pre <= 3)
            std::fprintf(stderr, "turnstile: role %u not settled %us: registered %d parked %d grants %llu consumed %llu\n",
                         unsigned(role), pre * 5, int(s.registered), int(s.parked), (unsigned long long)s.grants,
                         (unsigned long long)s.consumed);
    if (stopped_ || !s.expected || s.exited || !s.registered) return;
    const uint64_t target = s.entries + 1;
    ++s.grants;
    cv_.notify_all();
    // Diagnostic only: a turn that takes 5 s of host time is reported (stderr) and still waited for, so behaviour
    // does not depend on the clock.
    unsigned stalls = 0;
    while (!cv_.wait_for(lock, std::chrono::seconds(5), [&] { return stopped_ || s.exited || s.entries >= target; }))
        if (++stalls <= 3)
            std::fprintf(stderr, "turnstile: role %u turn stalled %us: entries %llu target %llu grants %llu consumed %llu parked %d idle %llu\n",
                         unsigned(role), stalls * 5, (unsigned long long)s.entries, (unsigned long long)target,
                         (unsigned long long)s.grants, (unsigned long long)s.consumed, int(s.parked),
                         (unsigned long long)idle_calls_);
}

void ServerTurnstile::BlankRound(std::unique_lock<std::mutex>& lock) {
    RunTurn(lock, A);
    if (c_resumed_) {
        c_resumed_ = false;
        RunTurn(lock, C);
    }
    RunTurn(lock, B);
}

void ServerTurnstile::Boundary() {
    std::unique_lock lock(mutex_);
    if (stopped_ || !armed_.load(std::memory_order_relaxed)) return;
    waits_.fetch_add(1, std::memory_order_relaxed);
    // Every announced thread registers and parks before any turn: otherwise A's resume of a C that has not
    // registered yet goes to the kernel, C's turn of this frame is skipped, and the order follows the host.
    WaitAllSettled(lock, "boundary start");
    idle_calls_ = 0;
    BlankRound(lock);
    // Also a C that another thread's idle call is running, and a thread that registered meanwhile.
    WaitAllSettled(lock, "boundary end");
}

void ServerTurnstile::Idle() {
    std::unique_lock lock(mutex_);
    if (stopped_ || !armed_.load(std::memory_order_relaxed)) return;
    waits_.fetch_add(1, std::memory_order_relaxed);
    WaitAllSettled(lock, "idle start");
    c_resumed_ = false;
    RunTurn(lock, C);
    if (++idle_calls_ % kIdleBlank == 0) {
        BlankRound(lock);
        WaitAllSettled(lock, "idle blank");
    }
}

void ServerTurnstile::WaitRound() {
    std::unique_lock lock(mutex_);
    if (stopped_ || !armed_.load(std::memory_order_relaxed)) return;
    waits_.fetch_add(1, std::memory_order_relaxed);
    WaitAllSettled(lock, "wait round start");
    BlankRound(lock);
    WaitAllSettled(lock, "wait round end");
}

void ServerTurnstile::Shutdown() {
    std::lock_guard lock(mutex_);
    stopped_ = true;
    armed_.store(false, std::memory_order_relaxed);
    cv_.notify_all();
}
}  // namespace openshao::netplay
