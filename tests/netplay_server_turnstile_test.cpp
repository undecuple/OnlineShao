#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "netplay/server_turnstile.h"
#include "netplay/session_wait.h"

// Three host threads mimic the middleware servers (A and B wait for a blank and run one iteration, C does a turn and
// suspends itself; A's iteration resumes C) and the test thread plays the game thread.
using openshao::netplay::ServerTurnstile;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
constexpr unsigned kFrames = 40, kIdleCalls = 25, kRuns = 50;

struct Rig {
    ServerTurnstile turnstile;
    std::mutex log_lock;
    std::string log;  // one letter per unit of server work, in the order it ran
    std::atomic<unsigned> a_runs{0}, b_runs{0}, c_runs{0};
    std::atomic<unsigned> announced{0};
    unsigned seed = 0;

    void Work(char who, std::atomic<unsigned>& count) {
        std::lock_guard lock(log_lock);
        log += who;
        ++count;
    }
    // A random pause inside the server code, so the threads' relative speed changes from run to run.
    void Jitter(std::mt19937& rng) {
        const unsigned us = rng() % 400;
        if (us > 100) std::this_thread::sleep_for(std::chrono::microseconds(us));
    }
    void Register(ServerTurnstile::Role role, std::mt19937& rng) {
        Jitter(rng);  // the thread starts at an arbitrary moment after its creation
        if (turnstile.Enter(role)) ++announced;
    }
    void ThreadA() {
        std::mt19937 rng(seed * 3 + 1);
        Register(ServerTurnstile::A, rng);
        while (turnstile.Park(ServerTurnstile::A)) {
            Jitter(rng);
            Work('A', a_runs);
            Jitter(rng);
            turnstile.ResumeC();  // the NtResumeThread of the iteration
            Jitter(rng);          // the callback after it
        }
        turnstile.Leave(ServerTurnstile::A);
    }
    void ThreadB() {
        std::mt19937 rng(seed * 3 + 2);
        Register(ServerTurnstile::B, rng);
        while (turnstile.Park(ServerTurnstile::B)) {
            Jitter(rng);
            Work('B', b_runs);
            Jitter(rng);
        }
        turnstile.Leave(ServerTurnstile::B);
    }
    void ThreadC() {
        std::mt19937 rng(seed * 3 + 3);
        Register(ServerTurnstile::C, rng);
        // Like the game's thread C, which starts suspended in effect: its first turn is the first grant.
        while (turnstile.Park(ServerTurnstile::C)) {
            Jitter(rng);
            Work('C', c_runs);
            Jitter(rng);
            Work('c', c_runs);  // two units in one turn: a turn is not split
            c_runs.fetch_sub(1);
        }
        turnstile.Leave(ServerTurnstile::C);
    }
};

// One run: returns the work log. Checks the invariants of every frame and idle call.
std::string Run(unsigned seed, bool& ok) {
    Rig rig;
    rig.seed = seed;
    std::mt19937 rng(seed);
    // Before it is armed nothing is waited for and a server thread is not held.
    rig.turnstile.Boundary();
    rig.turnstile.Idle();
    ok &= !rig.turnstile.Armed() && !rig.turnstile.Park(ServerTurnstile::A) && !rig.turnstile.ResumeC();

    rig.turnstile.Expect();
    std::thread a([&] { rig.ThreadA(); });
    std::thread c([&] { rig.ThreadC(); });
    std::thread b([&] { rig.ThreadB(); });
    for (unsigned frame = 1; frame <= kFrames; ++frame) {
        if (rng() % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
        rig.turnstile.Boundary();
        // Everything parked: one iteration of A and B and one turn of C (resumed by A) since the last boundary, and
        // nothing runs now, so the counters cannot change under us.
        const unsigned a = rig.a_runs, b2 = rig.b_runs, c2 = rig.c_runs;
        ok &= a == frame && b2 == frame && c2 == frame;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        ok &= rig.a_runs == a && rig.b_runs == b2 && rig.c_runs == c2;
    }
    for (unsigned i = 0; i < kIdleCalls; ++i) {
        const unsigned c_before = rig.c_runs, a_before = rig.a_runs, b_before = rig.b_runs;
        rig.turnstile.Idle();
        // Exactly one turn of C, and A and B are not touched.
        ok &= rig.c_runs == c_before + 1 && rig.a_runs == a_before && rig.b_runs == b_before;
    }
    ok &= rig.announced == 1;  // the set of three was announced exactly once
    ok &= rig.turnstile.Waits() == kFrames + kIdleCalls;
    rig.turnstile.Shutdown();
    a.join();
    b.join();
    c.join();
    return rig.log;
}
}  // namespace

int main() {
    // The order of the work is the same in every run, whatever the threads' speed.
    std::string first;
    bool ok = true;
    unsigned differing = 0;
    for (unsigned run = 0; run < kRuns; ++run) {
        const std::string log = Run(run + 1, ok);
        if (run == 0) first = log;
        else if (log != first) ++differing;
    }
    Check(ok, "each frame boundary and idle call returns with every server thread parked, one turn each");
    Check(differing == 0, "the order of the server work is identical in 50 runs with random delays");
    // A, then the C turn A resumed, then B, every frame; then the idle turns of C.
    std::string expected;
    for (unsigned frame = 0; frame < kFrames; ++frame) expected += "ACB";
    for (unsigned i = 0; i < kIdleCalls; ++i) expected += "C";
    // Each C turn logs "Cc"; collapse them for the comparison.
    std::string collapsed;
    for (char ch : first)
        if (ch != 'c') collapsed += ch;
    Check(collapsed == expected, "the work of a frame runs as A, C, B");
    for (size_t i = 0; i + 1 < first.size(); ++i)
        if (first[i] == 'C') Check(first[i + 1] == 'c', "a turn of C is not interleaved with other work");

    // A thread that leaves is no longer waited for, and Shutdown releases a game thread that waits.
    {
        ServerTurnstile turnstile;
        turnstile.Expect();
        std::thread a([&] {
            turnstile.Enter(ServerTurnstile::A);
            turnstile.Leave(ServerTurnstile::A);
        });
        a.join();
        turnstile.Unexpect();  // B and C were never created
        turnstile.Boundary();
        turnstile.Idle();
        Check(turnstile.Armed(), "a turnstile whose threads left stays armed but does not block");
        std::thread waiter([&] {
            turnstile.Expect();  // an announced role that never registers: the boundary would wait for it
            turnstile.Boundary();
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        turnstile.Shutdown();
        waiter.join();
        Check(!turnstile.Armed(), "Shutdown disarms");
    }
    // A long loading wait inside one frame: every kIdleBlank-th idle call also runs a blank's round of A and B.
    {
        Rig rig;
        rig.seed = 99;
        rig.turnstile.Expect();
        std::thread a([&] { rig.ThreadA(); });
        std::thread c([&] { rig.ThreadC(); });
        std::thread b([&] { rig.ThreadB(); });
        rig.turnstile.Boundary();  // frame 1: A, C, B once each
        const unsigned calls = unsigned(ServerTurnstile::kIdleBlank) * 2 + 3;
        for (unsigned i = 0; i < calls; ++i) rig.turnstile.Idle();
        Check(rig.a_runs == 3 && rig.b_runs == 3, "idle calls inside one frame run a blank round every kIdleBlank calls");
        // C: one turn per idle call, plus the turns A's resumes asked for in each round.
        Check(rig.c_runs == 1 + calls + 2, "C runs one turn per idle call and one per resume in a blank round");
        rig.turnstile.Boundary();  // the boundary restarts the idle count
        Check(rig.a_runs == 4 && rig.b_runs == 4, "a boundary runs one blank round");
        rig.turnstile.Shutdown();
        a.join();
        b.join();
        c.join();
    }
    // A game-thread wait runs exactly one blank round: A, C (A resumed it), B; and counts no idle call.
    {
        Rig rig;
        rig.seed = 7;
        rig.turnstile.WaitRound();  // not armed: nothing to run
        Check(rig.a_runs == 0 && rig.turnstile.Waits() == 0, "WaitRound does nothing before the turnstile is armed");
        rig.turnstile.Expect();
        std::thread a([&] { rig.ThreadA(); });
        std::thread c([&] { rig.ThreadC(); });
        std::thread b([&] { rig.ThreadB(); });
        rig.turnstile.WaitRound();
        Check(rig.a_runs == 1 && rig.b_runs == 1 && rig.c_runs == 1, "WaitRound runs one round of A, C and B");
        rig.turnstile.WaitRound();
        rig.turnstile.WaitRound();
        Check(rig.a_runs == 3 && rig.b_runs == 3 && rig.c_runs == 3, "each WaitRound runs one round");
        Check(rig.log == "ACcBACcBACcB", "a round runs A, then C, then B");
        // The idle count is not restarted: the next blank round of idle calls comes kIdleBlank calls after the first.
        for (unsigned i = 0; i < ServerTurnstile::kIdleBlank - 1; ++i) rig.turnstile.Idle();
        Check(rig.a_runs == 3, "idle calls do not run a round before kIdleBlank");
        rig.turnstile.Idle();
        Check(rig.a_runs == 4 && rig.b_runs == 4, "the kIdleBlank-th idle call runs a round");
        rig.turnstile.Shutdown();
        rig.turnstile.WaitRound();  // after Shutdown: returns at once
        a.join();
        b.join();
        c.join();
    }
    // Rounds a timeout stands for (100 ns units, a round is one 166667 unit frame).
    {
        using openshao::netplay::session_wait::RoundsFromTimeout;
        using openshao::netplay::session_wait::kUnboundedRounds;
        static_assert(RoundsFromTimeout(0) == 0 && RoundsFromTimeout(1) == 1 && RoundsFromTimeout(166667) == 1 &&
                      RoundsFromTimeout(166668) == 2 && RoundsFromTimeout(100000) == 1 && RoundsFromTimeout(1000000) == 6 &&
                      RoundsFromTimeout(INT64_MAX) == kUnboundedRounds);
        Check(RoundsFromTimeout(0) == 0, "a zero timeout runs no round");
        Check(RoundsFromTimeout(1) == 1, "the shortest timeout runs one round");
        Check(RoundsFromTimeout(166667) == 1, "one frame is one round");
        Check(RoundsFromTimeout(166668) == 2, "one unit more than a frame is two rounds");
        Check(RoundsFromTimeout(10 * 10000) == 1, "10 ms is one round");
        Check(RoundsFromTimeout(100 * 10000) == 6, "100 ms is six rounds");
        Check(RoundsFromTimeout(-5) == 0, "a negative value is not a relative timeout here");
        Check(RoundsFromTimeout(INT64_MAX) == kUnboundedRounds, "an infinite timeout is unbounded");
        Check(RoundsFromTimeout(INT64_MAX - 1) != kUnboundedRounds, "the largest finite timeout is bounded");
    }
    if (failures) return 1;
    std::printf("netplay_server_turnstile_test: ok\n");
    return 0;
}
