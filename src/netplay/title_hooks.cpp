#include "netplay/title_hooks.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "netplay/guest_run.h"
#include "netplay/session.h"
#include "netplay/server_turnstile.h"
#include "netplay/session_wait.h"
#include "vblank_compat.h"
#include <atomic>
#include <mutex>

namespace openshao::netplay::title {
namespace {
// The middleware's server threads (docs/NETPLAY.md, "Server turnstile"), from the generated code:
//   sub_002B4A80 creates them, one after the other, through the function pointer at 0x73586C;
//   A = entry 0x2B4940 and B = entry 0x2B49C0 loop on D3DDevice_BlockUntilVerticalBlank (0x3C8EC0);
//   C = entry 0x2B4570 loops "slot 6, then NtSuspendThread(own handle)" through sub_000F43CC, and A wakes it through
//   sub_000F43F2 (NtResumeThread). The handle of C is the global at 0x791328.
constexpr uint32_t ServerCHandle = 0x791328;
constexpr uint32_t ThreadCreateFunction = 0x73586C;
// The device pointer (generated sub_003CB080 loads it from 0x3F0C08) and the blank count at +0x1DE8
// (XDK_CDevice_VBlankCount); the game reads the count through sub_003CB080.
constexpr uint32_t DevicePointer = 0x3F0C08;
constexpr uint32_t DeviceBlankCount = 0x1DE8;
constexpr int NoRole = -1;
thread_local int server_role = NoRole;  // the ServerTurnstile::Role of the calling guest thread, if it is a server thread
// True on a thread that has run a turnstile turn (Boundary or Idle): the game thread. Its kernel waits and sleeps run
// server rounds (session_wait.h).
thread_local bool game_thread = false;
std::atomic<uint32_t> server_ids[ServerTurnstile::kRoles];
// Never destroyed: guest threads may still reach it while the process exits.
ServerTurnstile& Turnstile() { static auto* turnstile = new ServerTurnstile; return *turnstile; }

// BlockUntilVerticalBlank on A or B: wait for the game thread's grant instead of the host clock.
bool ServerBlankWait() {
    if (server_role != ServerTurnstile::A && server_role != ServerTurnstile::B) return false;
    return Turnstile().Park(ServerTurnstile::Role(server_role));
}

// Held by the entry hooks for as long as a server thread's loop runs.
struct ServerThread {
    explicit ServerThread(ServerTurnstile::Role r) : role(r) {
        if (!Turnstile().Armed()) return;
        const auto* thread = kernel::Current();
        server_role = r;
        server_ids[r].store(thread ? thread->id : 0);
        entered = true;
        if (Turnstile().Enter(r))
            LOGR("netplay: server turnstile armed: guest threads A %X, B %X, C %X", server_ids[ServerTurnstile::A].load(),
                 server_ids[ServerTurnstile::B].load(), server_ids[ServerTurnstile::C].load());
    }
    ~ServerThread() {
        if (!entered) return;
        server_role = NoRole;
        Turnstile().Leave(role);
    }
    ServerTurnstile::Role role;
    bool entered = false;
};

// The vertical blank callback the title registers with D3DDevice_SetVerticalBlankCallback.
constexpr uint32_t VBlankCallback = 0x119030;
uint32_t blank_info = 0;
// Guest threads finishing a Swap together share blank_info and the blank count, so they take turns.
// Recursive: the callback runs guest code that must not deadlock on its own thread.
std::recursive_mutex blank_lock;
thread_local bool swap_blank = false;
}  // namespace

// The SDK calls the callback from a free-running 16.667 ms host thread. The callback counts blanks
// (0x637B20), and loading loops draw only when that count changes, so the number of loading frames
// followed the host clock. On the opt-out path (OPENSHAO_NETPLAY_SCHEDULER=0) the callback runs once per Swap on the
// guest thread instead. Under the guest scheduler the blanks come from V (guest_run.h) and session.cpp does not call this.
void SwapBlank(uint32_t frame) {
    std::lock_guard guard(blank_lock);
    if (!blank_info) blank_info = mem::AllocSystem(12);
    // Blank count, swaps shown, 1 when this blank showed a swap: the values the SDK thread passes.
    kernel::W32(blank_info, frame);
    kernel::W32(blank_info + 4, frame);
    kernel::W32(blank_info + 8, 1);
    // The device's own blank count follows the frames too: the SDK's blank thread stops writing it in a session.
    if (const uint32_t device = kernel::R32(DevicePointer)) kernel::W32(device + DeviceBlankCount, frame);
    auto& ctx = kernel::CurrentContext();
    const auto saved = ctx;
    swap_blank = true;
    kernel::CallGuest(ctx, VBlankCallback, {blank_info});
    swap_blank = false;
    ctx = saved;
}

// Runs the server threads' turn of the frame that ended. The calling thread holds no session lock; see
// docs/NETPLAY.md for why no wait here can deadlock.
void ServerTurnstileBoundary() {
    if (server_role != NoRole) return;
    game_thread = true;
    Turnstile().Boundary();
}
void ShutdownServerTurnstile() { Turnstile().Shutdown(); }
uint64_t ServerTurnstileWaits() { return Turnstile().Waits(); }
}  // namespace openshao::netplay::title

namespace openshao::netplay::session_wait {
namespace {
uint32_t CurrentThreadId() {
    const auto* thread = kernel::Current();
    return thread ? thread->id : 0;
}
const char* RoleName() {
    switch (title::server_role) {
        case ServerTurnstile::A: return "A";
        case ServerTurnstile::B: return "B";
        case ServerTurnstile::C: return "C";
        default: return "?";
    }
}
}  // namespace

Role ThreadRole() {
    if (!session::Active() || !title::Turnstile().Armed()) return Role::Passthrough;
    if (title::server_role != title::NoRole) return Role::Server;
    return title::game_thread ? Role::Game : Role::Other;
}

void GameRound() { title::Turnstile().WaitRound(); }

uint64_t WaitRounds(int64_t timeout) {
    if (timeout > 0 && timeout != INT64_MAX) {
        // An absolute system time: the guest took it from the session clock (KeQuerySystemTime), so what is left of it
        // is measured on the same clock.
        const uint64_t now = session_clock::ClockActive() ? session_clock::Now100ns() : uint64_t(timeout);
        return RoundsFromTimeout(uint64_t(timeout) > now ? int64_t(uint64_t(timeout) - now) : 0);
    }
    // A negative value is relative: its magnitude. INT64_MIN has none and counts as the largest finite wait.
    if (timeout < 0) return RoundsFromTimeout(timeout == INT64_MIN ? INT64_MAX - 1 : -timeout);
    return RoundsFromTimeout(timeout);
}

void NoteOtherThread(const char* what) {
    thread_local bool noted = false;
    if (noted) return;
    noted = true;
    LOGW("netplay: guest thread %X %s on the host clock in a session (not the game thread, not a server thread)",
         CurrentThreadId(), what);
}

void WarnServerBlocked(unsigned type) {
    thread_local bool warned = false;
    if (warned) return;
    warned = true;
    // kernel::ObjType in declaration order.
    static const char* const names[] = {"event", "semaphore", "mutant", "timer", "thread", "file", "symlink", "device", "queue", "other"};
    LOGW("netplay: server thread %s (guest thread %X) has waited over 5 s without a timeout on a %s object (type %u)",
         RoleName(), CurrentThreadId(), type < 10 ? names[type] : "unknown", type);
}

void ReportLongGameWait(unsigned index, unsigned count, unsigned type, uint32_t guest, int32_t signal, int64_t timeout) {
    static std::atomic<unsigned> reported{0};
    if (index == 0 && reported.fetch_add(1) >= 4) return;  // the first four long waits
    static const char* const names[] = {"event", "semaphore", "mutant", "timer", "thread", "file", "symlink", "device", "queue", "other"};
    LOGW("netplay: game thread %X wait unsatisfied after 100000 server rounds: object %u of %u, %s (type %u) at %08X, "
         "signal %d, timeout %lld", CurrentThreadId(), index, count, type < 10 ? names[type] : "unknown", type, guest, signal,
         (long long)timeout);
}
}  // namespace openshao::netplay::session_wait

X86_EXTERN_FUNC(__imp__sub_00119030);
X86_FUNC(sub_00119030) {
    using namespace openshao::netplay;
    // Active, not Requested: before Start and after Finish the host thread's blank counts again. Under the guest
    // scheduler the blanks on V call this on the token holder (ScheduledId), which passes.
    if (!session::Active() || title::swap_blank || guest_run::ScheduledId()) { __imp__sub_00119030(ctx, base); return; }
    // Drops an unscheduled host caller's blank. esp points at the return address, so += 4 pops only that: the callee
    // is cdecl and returns with a plain `ret` (0x119060 in the generated code), so it leaves its one argument to the caller.
    ctx.esp += 4;
}

// The CRT security cookie (0x50C524) mixes the system time, tick count and performance counter.
// It lands in guest stack frames, so a session pins it to one value after sub_EDCE9 computes it.
X86_EXTERN_FUNC(__imp__sub_000EDCE9);
X86_FUNC(sub_000EDCE9) {
    __imp__sub_000EDCE9(ctx, base);
    if (openshao::netplay::session::Requested()) kernel::W32(0x50C524, 0xBB40E64E);
}

// GetSystemTime. Its only caller is the boot RNG seed routine 0x15A2E0 (srand, then the R250 table at
// 0x67C250), so the wall clock picked the game's random sequence. A session reports a fixed time
// derived from its seed: 1 January 2005 plus the seed in milliseconds (at most 49 days, so every seed
// gives its own time). Any other caller of GetSystemTime also sees this time in a session.
X86_EXTERN_FUNC(__imp__sub_000F490E);
X86_FUNC(sub_000F490E) {
    using namespace openshao::netplay;
    const uint32_t out = kernel::R32(ctx.esp + 4);
    __imp__sub_000F490E(ctx, base);
    if (!session::Requested()) return;
    const uint32_t seed = session::Seed();
    // SYSTEMTIME: year, month, day of week (1 January 2005 was a Saturday, 6), day, hour, minute, second, milliseconds.
    const uint32_t days = seed / 86400000;  // 0 to 49: January has 31 days, then February 2005
    const uint16_t time[8]{2005, uint16_t(days < 31 ? 1 : 2), uint16_t((6 + days) % 7),
                           uint16_t(days < 31 ? days + 1 : days - 30), uint16_t(seed / 3600000 % 24), uint16_t(seed / 60000 % 60),
                           uint16_t(seed / 1000 % 60), uint16_t(seed % 1000)};
    for (unsigned i = 0; i < 8; ++i) kernel::W16(out + i * 2, time[i]);
    LOGR("netplay: boot RNG seed time fixed by seed %u", seed);
}

// The game's RNG draw. With --rng-log each draw is listed with its frame, return address and guest
// thread, which locates the first draw that differs between two runs.
X86_EXTERN_FUNC(__imp__sub_0015A430);
X86_FUNC(sub_0015A430) {
    using namespace openshao::netplay;
    if (session::LoggingRandom()) {
        const auto* thread = kernel::Current();
        session::LogRandomDraw(kernel::R32(ctx.esp), thread ? thread->id : 0);
    }
    __imp__sub_0015A430(ctx, base);
}

// Probes on the sound voice list at 0x64CFF8 (--rng-log), which sub_001A0CE0 reads before its RNG draws:
// A = sub_00143450 (pushes the list), R = sub_00143550 (pushes the list). Each line names the frame, return address,
// guest thread, ecx and the first stack argument, so two runs show which thread changes the list and on which frame.
// The middleware server dispatcher: sub_002BB710(slot) runs the slot's registered callbacks and counts the run at
// 0x78DD00 + 4 * slot. With --rng-log its runs are counted per frame, slot and guest thread ("S" lines).
// In a session the game thread's slot 5 (the idle server, called once per frame and in the loading waits) also runs one
// turn of server thread C first, and returns when C is parked again (ServerTurnstile::Idle).
X86_EXTERN_FUNC(__imp__sub_002BB710);
X86_FUNC(sub_002BB710) {
    using namespace openshao::netplay;
    const uint32_t slot = kernel::R32(ctx.esp + 4);
    if (slot == 5 && title::server_role == title::NoRole && title::Turnstile().Armed()) {
        title::game_thread = true;
        title::Turnstile().Idle();
    }
    if (session::LoggingRandom()) {
        const auto* thread = kernel::Current();
        session::CountServerSlot(slot, thread ? thread->id : 0);
    }
    __imp__sub_002BB710(ctx, base);
}

// The server threads' creator. In a session it announces the three threads to the turnstile before they exist, so the
// game thread waits for them to register and park; a failed creation (-1) cancels the wait for the ones never made.
X86_EXTERN_FUNC(__imp__sub_002B4A80);
X86_FUNC(sub_002B4A80) {
    using namespace openshao::netplay;
    // Without the thread-creation function the original creates nothing and returns 0.
    if (!session::Active() || !kernel::R32(title::ThreadCreateFunction)) { __imp__sub_002B4A80(ctx, base); return; }
    // Under the guest scheduler the turnstile stays off: the server threads are scheduled threads, and the vertical
    // blank wait hook is guest_run::BlankWait, which Start installed.
    const bool turnstile = !guest_run::Active();
    if (turnstile) {
        title::Turnstile().Expect();
        openshao::VBlankWaitHook().store(&title::ServerBlankWait, std::memory_order_release);
    }
    __imp__sub_002B4A80(ctx, base);
    if (turnstile && ctx.eax != 0) title::Turnstile().Unexpect();
}

// The three thread entries. Each registers its guest thread with the turnstile while its loop runs. C also parks at
// once, as if it had been created suspended: its first turn is the first grant.
X86_EXTERN_FUNC(__imp__sub_002B4940);
X86_FUNC(sub_002B4940) {
    openshao::netplay::title::ServerThread scope(openshao::netplay::ServerTurnstile::A);
    __imp__sub_002B4940(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_002B49C0);
X86_FUNC(sub_002B49C0) {
    openshao::netplay::title::ServerThread scope(openshao::netplay::ServerTurnstile::B);
    __imp__sub_002B49C0(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_002B4570);
X86_FUNC(sub_002B4570) {
    openshao::netplay::title::ServerThread scope(openshao::netplay::ServerTurnstile::C);
    openshao::netplay::title::Turnstile().Park(openshao::netplay::ServerTurnstile::C);
    __imp__sub_002B4570(ctx, base);
}

// NtSuspendThread through its guest wrapper (stdcall, one argument: the handle; it returns the handle). C's
// self-suspend parks it in the turnstile instead of the kernel: the turnstile then knows exactly when C is parked,
// which the kernel's suspend count cannot say (count and wait are two steps, and a resume that arrives between
// them is lost).
X86_EXTERN_FUNC(__imp__sub_000F43CC);
X86_FUNC(sub_000F43CC) {
    using namespace openshao::netplay;
    const uint32_t handle = kernel::R32(ctx.esp + 4);
    if (title::server_role == ServerTurnstile::C && handle && handle == kernel::R32(title::ServerCHandle) &&
        title::Turnstile().Park(ServerTurnstile::C)) {
        ctx.eax = handle;
        ctx.esp += 8;  // the return address and the one stdcall argument
        return;
    }
    __imp__sub_000F43CC(ctx, base);
}
// NtResumeThread through its wrapper. A's resume of C is only noted; the game thread runs C's turn after A's.
X86_EXTERN_FUNC(__imp__sub_000F43F2);
X86_FUNC(sub_000F43F2) {
    using namespace openshao::netplay;
    const uint32_t handle = kernel::R32(ctx.esp + 4);
    if (handle && handle == kernel::R32(title::ServerCHandle) && title::Turnstile().ResumeC()) {
        ctx.eax = handle;
        ctx.esp += 8;
        return;
    }
    __imp__sub_000F43F2(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_00143450);
X86_FUNC(sub_00143450) {
    using namespace openshao::netplay;
    if (session::LoggingRandom()) {
        const auto* thread = kernel::Current();
        session::LogProbe('A', kernel::R32(ctx.esp), thread ? thread->id : 0, ctx.ecx, kernel::R32(ctx.esp + 4));
    }
    __imp__sub_00143450(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_00143550);
X86_FUNC(sub_00143550) {
    using namespace openshao::netplay;
    if (session::LoggingRandom()) {
        const auto* thread = kernel::Current();
        session::LogProbe('R', kernel::R32(ctx.esp), thread ? thread->id : 0, ctx.ecx, kernel::R32(ctx.esp + 4));
    }
    __imp__sub_00143550(ctx, base);
}
