#include "netplay/title_hooks.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "netplay/session.h"
#include <mutex>

namespace openshao::netplay::title {
namespace {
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
// followed the host clock. In a session the callback runs once per Swap on the guest thread instead.
void SwapBlank(uint32_t frame) {
    std::lock_guard guard(blank_lock);
    if (!blank_info) blank_info = mem::AllocSystem(12);
    // Blank count, swaps shown, 1 when this blank showed a swap: the values the SDK thread passes.
    kernel::W32(blank_info, frame);
    kernel::W32(blank_info + 4, frame);
    kernel::W32(blank_info + 8, 1);
    auto& ctx = kernel::CurrentContext();
    const auto saved = ctx;
    swap_blank = true;
    kernel::CallGuest(ctx, VBlankCallback, {blank_info});
    swap_blank = false;
    ctx = saved;
}
}  // namespace openshao::netplay::title

X86_EXTERN_FUNC(__imp__sub_00119030);
X86_FUNC(sub_00119030) {
    using namespace openshao::netplay;
    // Active, not Requested: before Start and after Finish the host thread's blank counts again.
    if (!session::Active() || title::swap_blank) { __imp__sub_00119030(ctx, base); return; }
    // Drops the host thread's blank. esp points at the return address, so += 4 pops only that: it assumes a
    // cdecl callee that leaves its one argument to the caller. The callee's ret is unverified (a stdcall
    // "ret 4" would need += 8).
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
