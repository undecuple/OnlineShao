#pragma once
#include <memory>

#include "gpu/backend.h"

// How a netplay session keeps the host GPU out of the guest's state.
namespace openshao::netplay::session_gpu {
// The loading loop waits for the shader precompile only outside a session. Each wait runs one more counted loading pass
// (sub_0017A6B0), and how many follow the compile speed of this machine: two peers would count different passes.
constexpr bool LoadGateHolds(bool session, bool pending) { return pending && !session; }
}  // namespace openshao::netplay::session_gpu
