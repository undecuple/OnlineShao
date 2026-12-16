#pragma once
#include <cstdint>
#include "netplay/session_clock.h"

// The opt-out path only (OPENSHAO_NETPLAY_SCHEDULER=0). Under the guest scheduler (guest_run.h) the turnstile is not armed,
// ThreadRole() is Passthrough, and kernel waits and sleeps are scheduler switch points instead.
//
// Kernel waits and sleeps during a netplay session (docs/NETPLAY.md, "Server turnstile"). The server turnstile parks the
// middleware's server threads between turns, so a guest wait that only a server thread would end must not block the
// game thread on the host: it runs server rounds instead. The adapted runtime (tools/prepare_recomp_runtime.py:
// adapt_session_wait, applied to kernel/objects.cpp and kernel/xboxkrnl.cpp) calls the functions below; the rest is
// OpenShao code (title_hooks.cpp).
namespace openshao::netplay::session_wait {
// How the calling guest thread's waits and sleeps are handled.
enum class Role {
    Passthrough,  // no session or the turnstile is not armed: the runtime does what it does without a session
    Game,         // the thread that runs the turnstile's turns: waits and sleeps count server rounds
    Server,       // a server thread A, B or C: a timed wait ends at once, no time passes while the others are parked
    Other,        // any other guest thread: the host clock as before, reported once
};
Role ThreadRole();
// Game thread: one blank round of the turnstile (ServerTurnstile::WaitRound). Holds no kernel lock.
void GameRound();
// Game thread: the rounds a wait with this timeout may run, see RoundsFromTimeout. `timeout` is the Wait argument:
// INT64_MAX is infinite, a negative value is relative (100 ns units), a positive value is an absolute system time, which
// is taken against the session clock (session_clock::Now100ns). A sleep's interval has the same form.
uint64_t WaitRounds(int64_t timeout);
// Role::Other: the thread waits or sleeps on the host clock inside a session. Logged once per thread.
void NoteOtherThread(const char* what);
// Role::Server: an infinite wait on the object type `type` (kernel ObjType as a number) blocked for more than 5 s.
// Logged once per thread.
void WarnServerBlocked(unsigned type);
// Role::Game: a wait has run 100000 rounds without being satisfied. Logs the waited object (index of count objects,
// its kernel ObjType, guest address and signal state) once per object index for the first such wait.
void ReportLongGameWait(unsigned index, unsigned count, unsigned type, uint32_t guest, int32_t signal, int64_t timeout);

// A wait that gets no more than this many rounds is "unbounded".
inline constexpr uint64_t kUnboundedRounds = UINT64_MAX;
// Rounds that stand for a relative timeout of `units` (100 ns): none for 0 or less (a single check), otherwise
// ceil(units / one frame), at least 1. INT64_MAX is infinite and gives kUnboundedRounds. A round is one frame
// (session_clock::kFrame100ns) of guest time, the time a blank takes on the console.
constexpr uint64_t RoundsFromTimeout(int64_t units) {
    if (units == INT64_MAX) return kUnboundedRounds;
    if (units <= 0) return 0;
    const uint64_t frame = session_clock::kFrame100ns;
    const uint64_t rounds = (uint64_t(units) + frame - 1) / frame;
    return rounds ? rounds : 1;
}
}  // namespace openshao::netplay::session_wait
