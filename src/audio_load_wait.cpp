#include "kernel/kernel.h"
#include "netplay/guest_run.h"
#include "netplay/session_clock.h"
#include <chrono>
#include <thread>

X86_EXTERN_FUNC(__imp__sub_00123920);
X86_FUNC(sub_00123920) {
    // Sound-partition header loader: VBlank only polls CRI completion (slot in ESI).
    if (kernel::R32(ctx.esp) != 0x152026) {
        __imp__sub_00123920(ctx, base);
        return;
    }
    // Outside a session a long read gives up after one simulation interval and yields to the audio loop. In a session
    // that cut-off would depend on wall time: one copy could see the header as still loading in a frame where the other
    // saw it ready. So a session waits for CRI to finish (the outcome, "loaded", is the same on every run) and keeps
    // only a poll limit of about two seconds as a guard against a read that never completes, which a healthy
    // run does not reach.
    const bool framed = openshao::netplay::session_clock::ClockActive();
    constexpr unsigned kSessionPolls = 8000;  // x 250 us
    unsigned polls = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(16667);
    for (;;) {
        auto query = ctx;
        const auto status = kernel::CallGuest(query, 0x1EBDC0, {ctx.esi});
        // CRI returns 0 when ready, 1 while reading, and -1 on error.
        if (status > 1) {
            __imp__sub_00123920(ctx, base);
            return;
        }
        // A long read yields to the audio loop once per simulation interval.
        if (status == 0) break;
        if (framed ? ++polls >= kSessionPolls : std::chrono::steady_clock::now() >= deadline) break;
        // Under the guest scheduler the thread that advances the read must get the token: sleep on V, not the host.
        if (const uint32_t sid = openshao::netplay::guest_run::ScheduledId())
            openshao::netplay::guest_run::Sleep(sid, 2500);  // 250 us in 100 ns units
        else
            std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
    ctx.esp += 4;
}
