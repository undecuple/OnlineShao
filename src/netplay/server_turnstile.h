#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace openshao::netplay {
// Bookkeeping that runs the three middleware server threads in lockstep with the game thread: the threads run
// only while the game thread waits for them, one turn each, in a fixed order, so the server work of a frame
// happens between the same two game-thread points on every copy. No clock is involved: every wait ends when a
// thread reports that it is parked, never after a time.
//
//   A, B  loop "wait for a vertical blank, then do one iteration". Park(A) and Park(B) stand for the blank wait.
//   C     loops "do a turn, then suspend itself". Park(C) stands for the self-suspend; its resume comes from
//         ResumeC (a deferred NtResumeThread from A) or from the game thread's idle call.
//
// A turn is the run between a grant and the next Park of the same role. The game thread grants turns:
//   Boundary(): once per frame, A's turn, then C's turn if A resumed it, then B's turn.
//   Idle():     once per idle-server call on the game thread, one turn of C.
class ServerTurnstile {
public:
    enum Role : unsigned { A, B, C, kRoles };

    // The thread that creates the server threads announces them. From now on the game thread waits for every
    // announced role to register (Enter) and park. A role that already exited is announced again.
    void Expect();
    // The creation failed: roles that have not registered are no longer waited for.
    void Unexpect();
    // A server thread entered its loop. True for exactly one call: the one that completes the set of three.
    bool Enter(Role role);
    // The server thread's loop returned.
    void Leave(Role role);
    // Server thread: park until the game thread grants the next turn. False when the turnstile is not armed, the
    // role is not registered or Shutdown was called; the caller then does what the game does without a turnstile.
    bool Park(Role role);
    // Any thread: C was resumed. Deferred until the game thread runs C's turn. False when not handled (the caller
    // passes the call to the kernel).
    bool ResumeC();

    // Game thread: end of a frame. Returns when every role is parked again.
    void Boundary();
    // Game thread: one idle-server call. Runs one turn of C and returns when it is parked again. Every
    // kIdleBlank-th idle call since the last boundary also runs a blank's round (A, C if resumed, B), as on the
    // console, where vertical blanks keep coming while the game thread waits for a load inside one frame.
    void Idle();
    static constexpr uint64_t kIdleBlank = 256;
    // Game thread: a kernel wait or sleep that is not over yet lets one blank's round of server work run (A, C if
    // resumed, B) and returns when every role is parked again. Unlike Boundary it does not restart the idle count.
    void WaitRound();

    // Releases every waiter and disarms; later calls do nothing.
    void Shutdown();
    bool Armed() const { return armed_.load(std::memory_order_relaxed); }
    // Waits of the game thread that had to block for a server thread (debug counter).
    uint64_t Waits() const { return waits_.load(std::memory_order_relaxed); }

private:
    struct Slot {
        bool expected = false, registered = false, exited = false, parked = false;
        uint64_t entries = 0;   // times the thread parked
        uint64_t grants = 0;    // turns the game thread granted
        uint64_t consumed = 0;  // turns the thread started
    };
    // Nothing to wait for: the role is not expected or has exited, or its thread is parked with no grant pending.
    bool SettledLocked(const Slot& s) const {
        return !s.expected || s.exited || (s.registered && s.parked && s.grants == s.consumed);
    }
    bool AllSettledLocked() const;
    // Waits until AllSettledLocked; reports (stderr) a wait longer than 5 s, naming the roles, and keeps waiting.
    void WaitAllSettled(std::unique_lock<std::mutex>& lock, const char* where);
    // Grants one turn of the role and waits until the role parks again or exits. Waits first for the role to be parked.
    void RunTurn(std::unique_lock<std::mutex>& lock, Role role);
    // One blank's round: A, then C if A resumed it, then B.
    void BlankRound(std::unique_lock<std::mutex>& lock);

    std::mutex mutex_;
    std::condition_variable cv_;
    Slot slots_[kRoles];
    bool c_resumed_ = false;  // A resumed C since C's last turn
    uint64_t idle_calls_ = 0;  // idle calls since the last frame boundary
    bool stopped_ = false;
    bool announced_ = false;  // Enter returned true once
    std::atomic<bool> armed_{false};
    std::atomic<uint64_t> waits_{0};
};
}  // namespace openshao::netplay
