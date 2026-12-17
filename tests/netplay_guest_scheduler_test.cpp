#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "netplay/guest_scheduler.h"

// Real host threads stand for guest threads. Only the token holder appends to the log; random host sleeps between
// the operations make the threads' speed differ from run to run, and the log must not.
using openshao::netplay::GuestScheduler;
using WakeReason = GuestScheduler::WakeReason;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
constexpr unsigned kRuns = 30;
constexpr uint64_t kQuantum = 20000, kBlank = 166667;
std::atomic<bool> g_overlap{false};

using Rng = std::mt19937;

struct Env {
    GuestScheduler sched;
    unsigned seed;
    std::vector<std::string> log;  // written only by the token holder; the token hand-over orders the writes
    std::atomic<int> inside{0};    // threads inside a "guest section"
    std::mutex threads_lock;
    std::vector<std::thread> threads;

    Env(unsigned s, uint64_t base) : sched(base, kQuantum), seed(s) {}

    static void Jitter(Rng& rng) {
        const unsigned us = rng() % 301;
        if (us) std::this_thread::sleep_for(std::chrono::microseconds(us));
    }
    // One guest section: log an event, then stay inside for a random host time.
    void Step(Rng& rng, const std::string& event) {
        if (inside.fetch_add(1) != 0) g_overlap = true;
        log.push_back(event);
        Jitter(rng);
        inside.fetch_sub(1);
    }
    // The creator announces the thread, starts its host thread and waits until it is present (SpawnLate does not wait).
    void Spawn(uint32_t id, std::function<void(Rng&)> body) {
        sched.Add(id);
        std::thread t([this, id, body] {
            Rng rng(seed * 131 + id);
            Jitter(rng);  // the host thread starts at an arbitrary moment
            sched.Enter(id);
            body(rng);
            sched.Exit(id);
        });
        {
            std::lock_guard lock(threads_lock);
            threads.push_back(std::move(t));
        }
        // Present, or already gone: a short body can enter, run and exit between two checks (IsPresent is false again
        // after Exit), and waiting for presence alone then never ends.
        while (sched.Knows(id) && !sched.IsPresent(id)) std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    // Like Spawn, but the creator does not wait for the host thread, which enters up to 2 ms late: the scheduler must
    // hand the new thread its turn at the same switch whatever the host does.
    void SpawnLate(uint32_t id, std::function<void(Rng&)> body) {
        sched.Add(id);
        std::thread t([this, id, body] {
            Rng rng(seed * 131 + id);
            std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2001));
            sched.Enter(id);
            body(rng);
            sched.Exit(id);
        });
        std::lock_guard lock(threads_lock);
        threads.push_back(std::move(t));
    }
    std::string Finish() {
        for (;;) {
            std::thread t;
            {
                std::lock_guard lock(threads_lock);
                if (threads.empty()) break;
                t = std::move(threads.back());
                threads.pop_back();
            }
            t.join();
        }
        return Join(log);
    }
    static std::string Join(const std::vector<std::string>& v) {
        std::string out;
        for (size_t i = 0; i < v.size(); ++i) out += (i ? "," : "") + v[i];
        return out;
    }
};

std::string Num(uint64_t v) { return std::to_string(v); }
std::string Id(uint32_t id) { return std::to_string(id); }

// Three threads doing quanta: 1 2 3 1 2 3 ...
std::string RunRoundRobin(unsigned seed) {
    Env env(seed, 0);
    auto worker = [&](uint32_t id, Rng& rng) {
        for (int i = 0; i < 4; ++i) {
            env.Step(rng, Id(id) + ":q");
            env.sched.Quantum(id);
        }
        env.Step(rng, Id(id) + ":x@" + Num(env.sched.Now()));
    };
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) { worker(2, r); });
        env.Spawn(3, [&](Rng& r) { worker(3, r); });
        worker(1, rng);
    });
    std::string log = env.Finish();
    const auto stats = env.sched.GetStats();
    Check(stats.quanta == 12 && stats.idle_jumps == 0 && stats.deadlocks == 0, "round robin: stats");
    Check(env.sched.Now() == 12 * kQuantum, "round robin: V advanced by one quantum per Quantum()");
    return log;
}

// The consumer blocks without a deadline, the producer wakes it.
std::string RunProducerConsumer(unsigned seed) {
    Env env(seed, 0);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            for (int i = 0; i < 3; ++i) {
                env.Step(r, "p:make");
                Check(env.sched.Wake(1), "producer: the consumer is blocked, Wake reports it");
                env.Step(r, "p:woke");
                env.sched.Quantum(2);
            }
            env.Step(r, "p:done");
        });
        for (int i = 0; i < 3; ++i) {
            env.Step(rng, "c:wait");
            const WakeReason why = env.sched.Block(1);
            env.Step(rng, why == WakeReason::Woken ? "c:got" : "c:timeout");
        }
        env.Step(rng, "c:done");
    });
    return env.Finish();
}

// Two sleepers while nothing else runs: V jumps to the earlier deadline first.
std::string RunDeadlines(unsigned seed) {
    Env env(seed, 1000);
    auto sleeper = [&](uint32_t id, uint64_t delta, Rng& rng) {
        const uint64_t deadline = env.sched.Now() + delta;
        env.Step(rng, Id(id) + ":sleep@" + Num(env.sched.Now()));
        const WakeReason why = env.sched.Block(id, deadline);
        env.Step(rng, Id(id) + ":wake@" + Num(env.sched.Now()) + (why == WakeReason::Timeout ? ":T" : ":W"));
    };
    env.Spawn(1, [&](Rng&) {
        env.Spawn(2, [&](Rng& r) { sleeper(2, 50000, r); });
        env.Spawn(3, [&](Rng& r) { sleeper(3, 30000, r); });
    });
    std::string log = env.Finish();
    Check(env.sched.GetStats().idle_jumps == 2, "deadlines: two idle jumps");
    Check(env.sched.Now() == 51000, "deadlines: V ends at the later deadline");
    return log;
}

// 100 quanta of two threads with a periodic callback every blank.
std::string RunPeriodicQuanta(unsigned seed) {
    Env env(seed, 0);
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t index) {
        env.log.push_back("P" + Num(index) + "@" + Num(env.sched.Now()));
    });
    auto worker = [&](uint32_t id, Rng& rng) {
        for (int i = 0; i < 50; ++i) {
            env.Step(rng, Id(id) + ":q");
            env.sched.Quantum(id);
        }
        env.Step(rng, Id(id) + ":end");
    };
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) { worker(2, r); });
        worker(1, rng);
    });
    std::string log = env.Finish();
    Check(env.sched.GetStats().periodic_fires == 100 * kQuantum / kBlank, "periodic: floor(100 * T_q / period) fires");
    return log;
}

// One sleeper with a far deadline: every crossed boundary fires, then the deadline is reached.
std::string RunPeriodicIdle(unsigned seed) {
    Env env(seed, 0);
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t index) {
        env.log.push_back("P" + Num(index) + "@" + Num(env.sched.Now()));
    });
    env.Spawn(1, [&](Rng& rng) {
        env.Step(rng, "1:sleep");
        const WakeReason why = env.sched.Block(1, 2000000);
        env.Step(rng, "1:wake@" + Num(env.sched.Now()) + (why == WakeReason::Timeout ? ":T" : ":W"));
    });
    std::string log = env.Finish();
    Check(env.sched.GetStats().idle_jumps == 12, "periodic idle: a jump per boundary and one to the deadline");
    return log;
}

// A suspended runnable thread is skipped until it is resumed.
std::string RunSuspend(unsigned seed) {
    Env env(seed, 0);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            env.sched.Quantum(2);
            env.Step(r, "2:b");
        });
        env.Spawn(3, [&](Rng& r) {
            env.Step(r, "3:a");
            env.sched.Quantum(3);
            env.Step(r, "3:b");
            env.sched.Quantum(3);
            env.Step(r, "3:c");
        });
        Check(env.sched.Suspend(2) == 0, "suspend: count before is 0");
        Check(env.sched.StateOf(2) == GuestScheduler::State::Suspended, "suspend: state is Suspended");
        env.Step(rng, "1:a");
        env.sched.Quantum(1);
        env.Step(rng, "1:b");
        Check(env.sched.Resume(2) == 1, "suspend: count before resume is 1");
        env.Step(rng, "1:c");
        env.sched.Quantum(1);
        env.Step(rng, "1:d");
    });
    return env.Finish();
}

struct HostGate {
    std::mutex m;
    std::condition_variable cv;
    bool set = false;
    void Signal() {
        { std::lock_guard lock(m); set = true; }
        cv.notify_all();
    }
    void Wait() {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return set; });
    }
};

// Thread 1 waits on a host condition variable that thread 2 signals.
std::string RunRelease(unsigned seed) {
    Env env(seed, 0);
    HostGate gate;
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            gate.Signal();
            env.Step(r, "2:b");
            env.sched.Block(2);  // 1 is released: this is neither a deadlock nor an idle jump
            env.Step(r, "2:c");
        });
        env.Step(rng, "1:a");
        env.sched.Release(1);
        gate.Wait();
        env.sched.Reacquire(1);
        env.Step(rng, "1:b");
        env.sched.Wake(2);
    });
    std::string log = env.Finish();
    Check(env.sched.GetStats().deadlocks == 0 && env.sched.GetStats().idle_jumps == 0, "release: no deadlock, no jump");
    return log;
}

// The token passes on at Exit; threads added later run in id order.
std::string RunExit(unsigned seed) {
    Env env(seed, 0);
    auto worker = [&](uint32_t id, Rng& rng) {
        env.Step(rng, Id(id) + ":a");
        env.sched.Quantum(id);
        env.Step(rng, Id(id) + ":b");
    };
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            env.Spawn(5, [&](Rng& r5) { worker(5, r5); });  // added out of order
            env.Spawn(4, [&](Rng& r4) { worker(4, r4); });
            env.sched.Quantum(2);
            env.Step(r, "2:b");
        });
        env.Spawn(3, [&](Rng& r) { worker(3, r); });
        env.Step(rng, "1:a");
    });
    return env.Finish();
}

// Two threads block with no deadline and no waker.
std::string RunDeadlock(unsigned seed) {
    Env env(seed, 0);
    unsigned calls = 0;
    uint32_t caller = 0;
    env.sched.SetDeadlockHandler([&](uint32_t id) { ++calls; caller = id; });
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            const WakeReason why = env.sched.Block(2);
            env.Step(r, why == WakeReason::Timeout ? "2:timeout" : "2:woken");
            env.sched.Wake(1);
        });
        env.Step(rng, "1:a");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    std::string log = env.Finish();
    Check(calls == 1 && caller == 2, "deadlock: the handler is called once, on the thread that found it");
    Check(env.sched.GetStats().deadlocks == 1, "deadlock: counted");
    return log;
}

// Threads 2 and 3 are added but their host threads enter late: the token still reaches each at the same switch.
std::string RunLateEnter(unsigned seed) {
    Env env(seed, 0);
    auto worker = [&](uint32_t id, Rng& rng) {
        env.Step(rng, Id(id) + ":a");
        env.sched.Quantum(id);
        env.Step(rng, Id(id) + ":b");
    };
    env.Spawn(1, [&](Rng& rng) {
        env.SpawnLate(2, [&](Rng& r) { worker(2, r); });
        env.SpawnLate(3, [&](Rng& r) { worker(3, r); });
        worker(1, rng);
    });
    return env.Finish();
}

// Calls with an id the scheduler does not know change nothing.
std::string RunUnknownId(unsigned seed) {
    Env env(seed, 0);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            env.sched.Quantum(2);
            env.Step(r, "2:b");
        });
        env.Step(rng, "1:a");
        Check(env.sched.Suspend(99) == 0, "unknown id: Suspend returns 0");
        Check(env.sched.Resume(99) == 0, "unknown id: Resume returns 0");
        Check(!env.sched.Wake(99), "unknown id: Wake reports nothing");
        Check(!env.sched.WakeFromHost(99), "unknown id: WakeFromHost reports nothing");
        Check(env.sched.StateOf(99) == GuestScheduler::State::Exited, "unknown id: StateOf is Exited");
        Check(!env.sched.Knows(99) && env.sched.Knows(1), "unknown id: Knows");
        env.sched.Quantum(1);  // a phantom runnable thread would take the token here and stall everything
        env.Step(rng, "1:b");
    });
    std::string log = env.Finish();
    Check(env.sched.GetStats().deadlocks == 0, "unknown id: no deadlock");
    Check(env.sched.StateOf(99) == GuestScheduler::State::Exited && !env.sched.Knows(99), "unknown id: still unknown");
    Check(!env.sched.Knows(1) && !env.sched.Knows(2), "exited ids are not known");
    return log;
}

// A signal from a host thread that arrives before the target blocks is remembered: Block returns at once.
std::string RunHostWake(unsigned seed) {
    Env env(seed, 0);
    HostGate gate;
    WakeReason why = WakeReason::Timeout;
    env.Spawn(1, [&](Rng& rng) {
        env.Step(rng, "1:a");
        gate.Wait();  // the plain host thread below signals while 1 is not blocked
        why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    // This thread is not scheduled: it only signals.
    env.sched.WakeFromHost(1);
    gate.Signal();
    std::string log = env.Finish();
    const auto stats = env.sched.GetStats();
    Check(why == WakeReason::Woken, "host wake: Block returns Woken");
    Check(stats.switches == 1 && stats.deadlocks == 0 && stats.idle_jumps == 0,
          "host wake: Block did not switch (only the exit did)");
    return log;
}

// One thread Blocked with no deadline, one waiting for the token, then the session ends.
std::string RunShutdown(unsigned seed) {
    Env env(seed, 0);
    std::atomic<int> blocked_result{-1}, queued_returned{0}, after{0};
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:block");
            blocked_result = int(env.sched.Block(2));
        });
        env.Spawn(3, [&](Rng& r) {
            env.Step(r, "3:q");
            env.sched.Quantum(3);
            queued_returned = 1;
        });
        env.Step(rng, "1:a");
        env.sched.Quantum(1);  // 2 blocks, 3 queues, the token comes back
        env.Step(rng, "1:shutdown");
        env.sched.Shutdown();
        after += env.sched.Stopped() ? 1 : 0;
        after += env.sched.Block(1) == WakeReason::Timeout ? 1 : 0;
        env.sched.Yield(1);
        env.sched.Quantum(1);
        env.sched.Enter(77);
        after += !env.sched.Wake(2) && env.sched.Suspend(1) == 0 && env.sched.Resume(1) == 0 ? 1 : 0;
    });
    std::string log = env.Finish();
    Check(blocked_result == int(WakeReason::Timeout), "shutdown: the blocked thread returns Timeout");
    Check(queued_returned == 1, "shutdown: the thread waiting for the token returns");
    Check(after == 3, "shutdown: later calls return at once");
    return log;
}

// Post marks work once; only the holder takes it.
std::string RunPostTake(unsigned seed) {
    Env env(seed, 0);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) { env.Step(r, "2:a"); });
        env.Step(rng, "1:a");
        Check(!env.sched.TakeWork(1), "post: nothing pending yet");
        env.sched.Post();
        Check(!env.sched.TakeWork(2), "post: a non-holder cannot take the work");
        Check(env.sched.TakeWork(1), "post: the holder takes the mark");
        Check(!env.sched.TakeWork(1), "post: the mark is taken once");
        env.sched.Post();
        env.sched.Post();
        Check(env.sched.TakeWork(1) && !env.sched.TakeWork(1), "post: two posts are one mark");
        env.Step(rng, "1:b");
    });
    return env.Finish();
}

// Every thread blocks with no deadline; a wakes_idle periodic posts work at each blank. The runner is the thread that
// switched last, it resumes with Timeout, takes the work and blocks again: V goes from boundary to boundary.
std::string RunWorkHandoff(unsigned seed) {
    Env env(seed, 0);
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t index) {
        env.log.push_back("P" + Num(index) + "@" + Num(env.sched.Now()));
        env.sched.Post();
    }, true);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:block");
            for (uint64_t i = 1; i <= 2; ++i) {
                const WakeReason why = env.sched.Block(2);
                env.Step(r, "2:wake@" + Num(env.sched.Now()) + (why == WakeReason::Timeout ? ":T" : ":W"));
                Check(env.sched.TakeWork(2), "handoff: the runner takes the posted work");
                const auto stats = env.sched.GetStats();
                Check(stats.work_handoffs == i && stats.deadlocks == 0 && stats.idle_jumps == i,
                      "handoff: one handoff and one jump per boundary, no deadlock");
            }
            env.sched.Wake(1);
        });
        env.Step(rng, "1:block");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    return env.Finish();
}

// The thread that switched exits: the lowest-id blocked thread is the runner.
std::string RunWorkHandoffLowestId(unsigned seed) {
    Env env(seed, 0);
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t) { env.sched.Post(); }, true);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:block");
            const WakeReason why = env.sched.Block(2);
            env.Step(r, why == WakeReason::Woken ? "2:woken" : "2:timeout");
        });
        env.Spawn(3, [&](Rng& r) { env.Step(r, "3:exit"); });
        env.Step(rng, "1:block");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, "1:wake@" + Num(env.sched.Now()) + (why == WakeReason::Timeout ? ":T" : ":W"));
        Check(env.sched.TakeWork(1), "lowest id: thread 1 takes the work");
        Check(env.sched.GetStats().work_handoffs == 1, "lowest id: one handoff");
        env.sched.Wake(2);
    });
    return env.Finish();
}

// Threads blocked with can_run_work = false are never handed the work: the idle switch deadlocks as without work.
std::string RunWorkNoRunner(unsigned seed) {
    Env env(seed, 0);
    unsigned calls = 0;
    env.sched.SetDeadlockHandler([&](uint32_t) { ++calls; });
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t) { env.sched.Post(); }, true);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:block");
            const WakeReason why = env.sched.Block(2, GuestScheduler::kNoDeadline, false);
            env.Step(r, why == WakeReason::Timeout ? "2:timeout" : "2:woken");
            env.sched.Wake(1);
        });
        env.Step(rng, "1:block");
        const WakeReason why = env.sched.Block(1, GuestScheduler::kNoDeadline, false);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    std::string log = env.Finish();
    const auto stats = env.sched.GetStats();
    Check(calls == 1 && stats.deadlocks == 1, "no runner: the deadlock handler is called once");
    Check(stats.work_handoffs == 0 && stats.idle_jumps == 0, "no runner: no handoff and no jump");
    return log;
}

// A suspended blocked thread is never the runner.
std::string RunWorkSuspendedNotRunner(unsigned seed) {
    Env env(seed, 0);
    unsigned calls = 0;
    env.sched.SetDeadlockHandler([&](uint32_t) { ++calls; });
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t) { env.sched.Post(); }, true);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            env.sched.Suspend(1);  // 1 is Blocked
            const WakeReason why = env.sched.Block(2, GuestScheduler::kNoDeadline, false);
            env.Step(r, why == WakeReason::Timeout ? "2:timeout" : "2:woken");
            env.sched.Resume(1);
            env.sched.Wake(1);
        });
        env.Step(rng, "1:block");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    std::string log = env.Finish();
    Check(calls == 1 && env.sched.GetStats().work_handoffs == 0, "suspended: no handoff, one deadlock");
    return log;
}

// A work deadline is an idle jump target of its own, and then the work is handed over.
std::string RunWorkDeadline(unsigned seed) {
    Env env(seed, 1000);
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a@" + Num(env.sched.Now()));
            env.sched.SetWorkDeadline(env.sched.Now() + 5000);
            const WakeReason why = env.sched.Block(2);
            env.Step(r, "2:wake@" + Num(env.sched.Now()) + (why == WakeReason::Timeout ? ":T" : ":W"));
            Check(env.sched.TakeWork(2), "work deadline: the work is pending");
            const auto stats = env.sched.GetStats();
            Check(stats.work_handoffs == 1 && stats.idle_jumps == 1 && stats.deadlocks == 0,
                  "work deadline: one jump and one handoff");
            env.sched.Wake(1);
        });
        env.Step(rng, "1:block");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    return env.Finish();
}

// A periodic that is not wakes_idle does not move V by itself: every thread blocked forever is still a deadlock.
std::string RunPlainPeriodicDeadlock(unsigned seed) {
    Env env(seed, 0);
    unsigned calls = 0;
    env.sched.SetDeadlockHandler([&](uint32_t) { ++calls; });
    env.sched.Periodic(kBlank, kBlank, [&](uint64_t) { env.sched.Post(); });
    env.Spawn(1, [&](Rng& rng) {
        env.Spawn(2, [&](Rng& r) {
            env.Step(r, "2:a");
            const WakeReason why = env.sched.Block(2);
            env.Step(r, why == WakeReason::Timeout ? "2:timeout" : "2:woken");
            env.sched.Wake(1);
        });
        env.Step(rng, "1:a");
        const WakeReason why = env.sched.Block(1);
        env.Step(rng, why == WakeReason::Woken ? "1:woken" : "1:timeout");
    });
    std::string log = env.Finish();
    const auto stats = env.sched.GetStats();
    Check(calls == 1 && stats.deadlocks == 1, "plain periodic: still a deadlock");
    Check(stats.idle_jumps == 0 && stats.work_handoffs == 0, "plain periodic: V did not move, no handoff");
    return log;
}

template <class F>
void Verify(const char* name, F run, const std::string& expected) {
    std::string first;
    unsigned differing = 0, wrong = 0;
    for (unsigned seed = 1; seed <= kRuns; ++seed) {
        std::printf("run %s seed %u\n", name, seed);
        std::fflush(stdout);
        const std::string log = run(seed);
        if (seed == 1) first = log;
        else if (log != first) ++differing;
        if (log != expected) ++wrong;
    }
    if (differing) {
        std::printf("FAIL: %s: the log differs between runs (%u of %u)\n", name, differing, kRuns - 1);
        ++failures;
    }
    if (wrong) {
        std::printf("FAIL: %s: unexpected log\n  got:      %s\n  expected: %s\n", name, first.c_str(), expected.c_str());
        ++failures;
    }
}
}  // namespace

int main() {
    {
        std::string e;
        for (int i = 0; i < 4; ++i) e += "1:q,2:q,3:q,";
        e += "1:x@240000,2:x@240000,3:x@240000";
        Verify("round robin", RunRoundRobin, e);
    }
    Verify("producer/consumer", RunProducerConsumer,
           "c:wait,p:make,p:woke,c:got,c:wait,p:make,p:woke,c:got,c:wait,p:make,p:woke,c:got,c:done,p:done");
    Verify("deadlines", RunDeadlines, "2:sleep@1000,3:sleep@1000,3:wake@31000:T,2:wake@51000:T");
    {
        std::vector<std::string> e;
        uint64_t fired = 0;
        for (uint64_t k = 1; k <= 100; ++k) {
            e.push_back(Id(uint32_t((k - 1) % 2 + 1)) + ":q");
            const uint64_t v = k * kQuantum;
            while ((fired + 1) * kBlank <= v) {
                e.push_back("P" + Num(fired) + "@" + Num(v));
                ++fired;
            }
        }
        Check(fired == 11, "periodic: the model expects 11 fires in 100 quanta");
        e.push_back("1:end");
        e.push_back("2:end");
        Verify("periodic quanta", RunPeriodicQuanta, Env::Join(e));
    }
    {
        std::vector<std::string> e{"1:sleep"};
        for (uint64_t i = 0; i < 11; ++i) e.push_back("P" + Num(i) + "@" + Num((i + 1) * kBlank));
        e.push_back("1:wake@2000000:T");
        Verify("periodic idle jump", RunPeriodicIdle, Env::Join(e));
    }
    Verify("suspend/resume", RunSuspend, "1:a,3:a,1:b,1:c,2:a,3:b,1:d,2:b,3:c");
    Verify("release/reacquire", RunRelease, "1:a,2:a,2:b,1:b,2:c");
    Verify("exit and later threads", RunExit, "1:a,2:a,3:a,4:a,5:a,2:b,3:b,4:b,5:b");
    Verify("deadlock", RunDeadlock, "1:a,2:a,2:timeout,1:woken");
    Verify("late enter", RunLateEnter, "1:a,2:a,3:a,1:b,2:b,3:b");
    Verify("unknown id", RunUnknownId, "1:a,2:a,1:b,2:b");
    Verify("host wake", RunHostWake, "1:a,1:woken");
    Verify("shutdown", RunShutdown, "1:a,2:block,3:q,1:shutdown");
    Verify("post and take", RunPostTake, "1:a,1:b,2:a");
    Verify("work handoff", RunWorkHandoff,
           "1:block,2:block,P0@166667,2:wake@166667:T,P1@333334,2:wake@333334:T,1:woken");
    Verify("work handoff lowest id", RunWorkHandoffLowestId, "1:block,2:block,3:exit,1:wake@166667:T,2:woken");
    Verify("work no runner", RunWorkNoRunner, "1:block,2:block,2:timeout,1:woken");
    Verify("work suspended not runner", RunWorkSuspendedNotRunner, "1:block,2:a,2:timeout,1:woken");
    Verify("work deadline", RunWorkDeadline, "1:block,2:a@1000,2:wake@6000:T,1:woken");
    Verify("plain periodic deadlock", RunPlainPeriodicDeadlock, "1:a,2:a,2:timeout,1:woken");
    Check(!g_overlap,"two threads were inside a guest section at once");
    if (failures) return 1;
    std::printf("netplay_guest_scheduler_test: ok\n");
    return 0;
}
