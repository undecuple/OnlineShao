#include "netplay/guest_scheduler.h"
#include <algorithm>
#include <cstdio>
#include <utility>

namespace openshao::netplay {
GuestScheduler::GuestScheduler(uint64_t base, uint64_t quantum) : v_(base), quantum_(quantum) {
    deadlock_handler_ = [](uint32_t caller) {
        std::fprintf(stderr, "netplay: guest scheduler deadlock: thread %u has nothing to run and no deadline\n",
                     unsigned(caller));
    };
}

void GuestScheduler::SetDeadlockHandler(DeadlockHandler handler) {
    std::lock_guard lock(mutex_);
    deadlock_handler_ = std::move(handler);
}

void GuestScheduler::Periodic(uint64_t period, uint64_t first, PeriodicFn fn, bool wakes_idle) {
    if (period == 0) return;
    std::lock_guard lock(mutex_);
    PeriodicEntry entry;
    entry.period = period;
    entry.next = first;
    entry.fn = std::move(fn);
    entry.wakes_idle = wakes_idle;
    periodics_.push_back(std::move(entry));
}

void GuestScheduler::Add(uint32_t id) {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    if (it != threads_.end() && it->second.state != State::Exited) return;
    threads_[id] = Thread();
}

void GuestScheduler::Enter(uint32_t id) {
    std::unique_lock lock(mutex_);
    Thread& t = threads_[id];  // an Enter without Add adds the thread
    t.present = true;
    if (stopped_) return;
    // Nobody holds the token (first thread of the session, or everyone else was released): it goes to the first
    // eligible thread in id order, present or not, never to whichever host thread arrives first.
    if (holder_ == kNone) {
        holder_ = PickNext(kNone);
        if (holder_ != kNone) cv_.notify_all();
    }
    WaitToken(lock, id);
}

bool GuestScheduler::IsPresent(uint32_t id) const {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    return it != threads_.end() && it->second.present && it->second.state != State::Exited;
}

bool GuestScheduler::Knows(uint32_t id) const {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    return it != threads_.end() && it->second.state != State::Exited;
}

void GuestScheduler::Quantum(uint32_t id) {
    std::unique_lock lock(mutex_);
    if (stopped_) return;
    v_ += quantum_;
    ++stats_.quanta;
    Switch(lock, id);
    WaitToken(lock, id);
}

GuestScheduler::WakeReason GuestScheduler::Block(uint32_t id, uint64_t deadline, bool can_run_work) {
    std::unique_lock lock(mutex_);
    if (stopped_) return WakeReason::Timeout;
    auto it = threads_.find(id);
    if (it == threads_.end() || it->second.state == State::Exited) return WakeReason::Timeout;
    Thread& t = it->second;  // std::map nodes are stable
    if (t.pending_wake) {
        t.pending_wake = false;
        return WakeReason::Woken;
    }
    t.can_run_work = can_run_work;
    t.state = State::Blocked;
    t.deadline = deadline;
    Switch(lock, id);
    WaitToken(lock, id);
    if (stopped_) return WakeReason::Timeout;
    return t.reason;
}

void GuestScheduler::Yield(uint32_t id) {
    std::unique_lock lock(mutex_);
    if (stopped_) return;
    Switch(lock, id);
    WaitToken(lock, id);
}

void GuestScheduler::Exit(uint32_t id) {
    std::unique_lock lock(mutex_);
    auto it = threads_.find(id);
    if (it == threads_.end()) return;
    Thread& t = it->second;
    t.state = State::Exited;
    t.present = false;
    if (stopped_) return;
    Switch(lock, id);
}

void GuestScheduler::Release(uint32_t id) {
    std::unique_lock lock(mutex_);
    auto it = threads_.find(id);
    if (stopped_ || it == threads_.end() || it->second.state == State::Exited) return;
    it->second.released = true;
    Switch(lock, id);
}

void GuestScheduler::Reacquire(uint32_t id) {
    std::unique_lock lock(mutex_);
    auto it = threads_.find(id);
    if (stopped_ || it == threads_.end() || it->second.state == State::Exited) return;
    Thread& t = it->second;
    t.released = false;
    if (holder_ == kNone && Eligible(t)) holder_ = id;
    WaitToken(lock, id);
}

bool GuestScheduler::Wake(uint32_t id) {
    std::lock_guard lock(mutex_);
    if (stopped_) return false;
    auto it = threads_.find(id);
    if (it == threads_.end() || it->second.state != State::Blocked) return false;
    it->second.state = State::Runnable;
    it->second.reason = WakeReason::Woken;
    it->second.deadline = kNoDeadline;
    return true;
}

bool GuestScheduler::WakeFromHost(uint32_t id) {
    std::lock_guard lock(mutex_);
    if (stopped_) return false;
    auto it = threads_.find(id);
    if (it == threads_.end() || it->second.state == State::Exited) return false;
    Thread& t = it->second;
    if (t.state != State::Blocked) {
        t.pending_wake = true;
        return false;
    }
    t.state = State::Runnable;
    t.reason = WakeReason::Woken;
    t.deadline = kNoDeadline;
    // The token may be with nobody (every thread was blocked or released): this wake is what restarts the schedule.
    if (holder_ == kNone && Eligible(t)) {
        holder_ = id;
        cv_.notify_all();
    }
    return true;
}

uint32_t GuestScheduler::Suspend(uint32_t id) {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    if (stopped_ || it == threads_.end() || it->second.state == State::Exited) return 0;
    return it->second.suspend++;
}

uint32_t GuestScheduler::Resume(uint32_t id) {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    if (stopped_ || it == threads_.end() || it->second.state == State::Exited) return 0;
    Thread& t = it->second;
    const uint32_t before = t.suspend;
    if (t.suspend > 0) --t.suspend;
    return before;
}

void GuestScheduler::Post() {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    work_pending_ = true;
}

bool GuestScheduler::TakeWork(uint32_t id) {
    std::lock_guard lock(mutex_);
    if (stopped_ || holder_ != id || !work_pending_) return false;
    work_pending_ = false;
    return true;
}

void GuestScheduler::SetWorkDeadline(uint64_t v) {
    std::lock_guard lock(mutex_);
    work_deadline_ = v;
}

void GuestScheduler::Shutdown() {
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    cv_.notify_all();
}

bool GuestScheduler::Stopped() const {
    std::lock_guard lock(mutex_);
    return stopped_;
}

uint64_t GuestScheduler::Now() const {
    std::lock_guard lock(mutex_);
    return v_;
}

GuestScheduler::State GuestScheduler::StateOf(uint32_t id) const {
    std::lock_guard lock(mutex_);
    auto it = threads_.find(id);
    if (it == threads_.end() || it->second.state == State::Exited) return State::Exited;
    if (it->second.suspend > 0) return State::Suspended;
    return it->second.state;
}

GuestScheduler::Stats GuestScheduler::GetStats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

void GuestScheduler::WaitToken(std::unique_lock<std::mutex>& lock, uint32_t id) {
    cv_.wait(lock, [&] { return holder_ == id || stopped_; });
}

// The lock is held on entry and on return. The caller has already put itself in its new state (Blocked, Exited,
// released, or still Runnable) and, for Quantum, advanced V.
void GuestScheduler::Switch(std::unique_lock<std::mutex>& lock, uint32_t from) {
    ++stats_.switches;
    for (;;) {
        FirePeriodics(lock);
        if (work_deadline_ != kNoDeadline && work_deadline_ <= v_) {
            work_pending_ = true;
            work_deadline_ = kNoDeadline;
        }
        ExpireDeadlines();
        const uint32_t next = PickNext(from);
        if (next != kNone) {
            holder_ = next;
            cv_.notify_all();
            return;
        }
        if (AnyArriving()) {
            // A thread that is not present yet or is Released will take the token when it arrives (Enter or
            // Reacquire); neither a jump of V nor a deadlock report is right while it is still to come.
            holder_ = kNone;
            cv_.notify_all();
            return;
        }
        const uint64_t deadline = EarliestDeadline();
        if (deadline == kNoDeadline && NoneAlive()) {
            // Every thread has exited (the last one just did): nothing is waiting, so this is the end, not a deadlock.
            holder_ = kNone;
            cv_.notify_all();
            return;
        }
        const uint32_t runner = PickRunner(from);
        if (work_pending_ && runner != kNone) {
            // Nothing is runnable but work is posted: the runner resumes from Block with Timeout (every Block caller
            // rechecks), runs the work as it returns, and blocks again.
            Thread& t = threads_[runner];
            t.state = State::Runnable;
            t.reason = WakeReason::Timeout;
            t.deadline = kNoDeadline;
            holder_ = runner;
            ++stats_.work_handoffs;
            cv_.notify_all();
            return;
        }
        // Idle: jump to the earliest of the next deadline, the work deadline and (while a thread can run the work) the
        // next wakes_idle boundary. With a deadline the jump also stops at every periodic boundary, as before.
        uint64_t next_v = std::min(deadline, work_deadline_);
        if (deadline != kNoDeadline) next_v = std::min(next_v, NextPeriodic());
        if (runner != kNone) next_v = std::min(next_v, NextIdlePeriodic());
        if (next_v == kNoDeadline) {
            Deadlock(lock, from);
            return;
        }
        v_ = std::max(v_, next_v);
        ++stats_.idle_jumps;
    }
}

// Fires, one at a time with the lock released, every boundary <= V: earliest first, registration order on ties.
void GuestScheduler::FirePeriodics(std::unique_lock<std::mutex>& lock) {
    for (;;) {
        size_t best = periodics_.size();
        for (size_t i = 0; i < periodics_.size(); ++i)
            if (periodics_[i].next <= v_ && (best == periodics_.size() || periodics_[i].next < periodics_[best].next)) best = i;
        if (best == periodics_.size()) return;
        PeriodicEntry& p = periodics_[best];
        const uint64_t index = p.index++;
        p.next += p.period;
        ++stats_.periodic_fires;
        PeriodicFn fn = p.fn;  // a copy: Periodic() may grow the vector while the lock is released
        lock.unlock();
        if (fn) fn(index);
        lock.lock();
    }
}

void GuestScheduler::ExpireDeadlines() {
    for (auto& entry : threads_) {
        Thread& t = entry.second;
        if (t.state == State::Blocked && t.deadline != kNoDeadline && t.deadline <= v_) {
            t.state = State::Runnable;
            t.reason = WakeReason::Timeout;
            t.deadline = kNoDeadline;
        }
    }
}

uint32_t GuestScheduler::PickNext(uint32_t from) const {
    for (auto it = threads_.upper_bound(from); it != threads_.end(); ++it)
        if (Eligible(it->second)) return it->first;
    for (auto it = threads_.begin(); it != threads_.end() && it->first <= from; ++it)
        if (Eligible(it->second)) return it->first;
    return kNone;
}

bool GuestScheduler::AnyArriving() const {
    for (const auto& entry : threads_)
        if (Arriving(entry.second)) return true;
    return false;
}

bool GuestScheduler::NoneAlive() const {
    for (const auto& entry : threads_)
        if (entry.second.state != State::Exited) return false;
    return true;
}

uint64_t GuestScheduler::EarliestDeadline() const {
    uint64_t best = kNoDeadline;
    for (const auto& entry : threads_) {
        const Thread& t = entry.second;
        if (t.state == State::Blocked && t.suspend == 0) best = std::min(best, t.deadline);
    }
    return best;
}

uint64_t GuestScheduler::NextPeriodic() const {
    uint64_t best = kNoDeadline;
    for (const auto& p : periodics_) best = std::min(best, p.next);
    return best;
}

uint64_t GuestScheduler::NextIdlePeriodic() const {
    uint64_t best = kNoDeadline;
    for (const auto& p : periodics_)
        if (p.wakes_idle) best = std::min(best, p.next);
    return best;
}

uint32_t GuestScheduler::PickRunner(uint32_t from) const {
    const auto is_runner = [](const Thread& t) {
        return t.state == State::Blocked && t.suspend == 0 && !t.released && t.can_run_work;
    };
    const auto self = threads_.find(from);
    if (self != threads_.end() && is_runner(self->second)) return from;
    for (const auto& entry : threads_)
        if (is_runner(entry.second)) return entry.first;
    return kNone;
}

void GuestScheduler::Deadlock(std::unique_lock<std::mutex>& lock, uint32_t from) {
    ++stats_.deadlocks;
    auto it = threads_.find(from);
    if (it != threads_.end() && it->second.state != State::Exited) {
        // The caller keeps the token; a blocked caller resumes with Timeout so it cannot hang forever.
        Thread& t = it->second;
        if (t.state == State::Blocked) {
            t.state = State::Runnable;
            t.reason = WakeReason::Timeout;
            t.deadline = kNoDeadline;
        }
        holder_ = from;
    } else {
        holder_ = kNone;  // an exiting thread has nothing to keep
    }
    cv_.notify_all();
    DeadlockHandler handler = deadlock_handler_;
    lock.unlock();
    if (handler) handler(from);
    lock.lock();
}
}  // namespace openshao::netplay
