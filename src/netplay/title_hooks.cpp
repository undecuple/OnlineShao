#include "netplay/title_hooks.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "netplay/session.h"

namespace openshao::netplay::title {
namespace {
// The vertical blank callback the title registers with D3DDevice_SetVerticalBlankCallback.
constexpr uint32_t VBlankCallback = 0x119030;
uint32_t blank_info = 0;
thread_local bool swap_blank = false;
}  // namespace

// The SDK calls the callback from a free-running 16.667 ms host thread. The callback counts blanks
// (0x637B20), and loading loops draw only when that count changes, so the number of loading frames
// followed the host clock. In a session the callback runs once per Swap on the guest thread instead.
void SwapBlank(uint32_t frame) {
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
    if (!session::Requested() || title::swap_blank) { __imp__sub_00119030(ctx, base); return; }
    ctx.esp += 4;  // stdcall, one argument: the host thread's blank is ignored in a session
}

// The CRT security cookie (0x50C524) mixes the system time, tick count and performance counter.
// It lands in guest stack frames, so a session pins it to one value after sub_EDCE9 computes it.
X86_EXTERN_FUNC(__imp__sub_000EDCE9);
X86_FUNC(sub_000EDCE9) {
    __imp__sub_000EDCE9(ctx, base);
    if (openshao::netplay::session::Requested()) kernel::W32(0x50C524, 0xBB40E64E);
}
