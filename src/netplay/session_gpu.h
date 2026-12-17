#pragma once
#include <memory>

#include "gpu/backend.h"

// How a netplay session keeps the host GPU out of the guest's state. The null renderer has no GPU timing the title can
// see; the real ones have four ways in, and this closes them: the loading loop's wait for the shader precompile, NOOVERWRITE
// locks, CopyRects and blocking read-backs (plus busy checks, fences and occlusion reports, which answer from GPU progress).
namespace openshao::netplay::session_gpu {
// The loading loop waits for the shader precompile only outside a session. Each wait runs one more counted loading pass
// (sub_0017A6B0), and how many follow the compile speed of this machine: two peers would count different passes.
constexpr bool LoadGateHolds(bool session, bool pending) { return pending && !session; }

// Wraps the renderer. Outside a session every call is forwarded. During one, every GPU result the title can observe
// comes at a fixed point in guest order or is the null renderer's answer.
std::unique_ptr<gpu::Backend> Wrap(std::unique_ptr<gpu::Backend> inner);  // session = session_clock::ClockActive, readback from the environment
std::unique_ptr<gpu::Backend> Wrap(std::unique_ptr<gpu::Backend> inner, bool (*session)(), bool readback);  // tests
}  // namespace openshao::netplay::session_gpu
