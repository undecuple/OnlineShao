#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace openshao {

// A netplay session drives the guest's vertical blanks itself. While this is set, the SDK's host blank thread only
// paces threads that wait on the clock; it no longer writes the device's blank count or event or calls the title's
// callback. Under the guest scheduler the blanks come from V (VBlankRunHook, run by the token holder); on the opt-out
// path the session does it at the end of each Swap.
inline std::atomic<bool>& VBlankSessionDriven() {
    static std::atomic<bool> driven{false};
    return driven;
}
// Set by the adapted D3D runtime at CreateDevice: one vertical blank on the calling guest thread, which holds the run token
// (end = false: count, event, callback; end = true: the event's reset). The guest scheduler calls it on V (netplay/guest_run.h).
inline std::atomic<void (*)(bool end)>& VBlankRunHook() {
    static std::atomic<void (*)(bool)> hook{nullptr};
    return hook;
}
// Called first by VBlankClock::WaitNext; returns true when it waited for the calling thread (the session's
// server turnstile does that for the middleware threads), false to wait on the host clock.
inline std::atomic<bool (*)()>& VBlankWaitHook() {
    static std::atomic<bool (*)()> hook{nullptr};
    return hook;
}

// Wait for the next vertical blank; a fixed 16 ms delay loses the current refresh phase.
class VBlankClock {
public:
    void Tick() {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            ++count_;
        }
        cv_.notify_all();
    }
    bool WaitNext(std::chrono::milliseconds max_wait = std::chrono::milliseconds(25)) {
        if (const auto hook = VBlankWaitHook().load(std::memory_order_acquire))
            if (hook()) return true;
        std::unique_lock<std::mutex> guard(mutex_);
        const auto before = count_;
        return cv_.wait_for(guard, max_wait, [&] { return count_ != before; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t count_ = 0;
};

}
