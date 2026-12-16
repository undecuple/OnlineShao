#pragma once
#include <cstdint>

// Shaolin Monks hooks that make a recording or replay session reproducible. Each one is inert outside a session.
namespace openshao::netplay::title {
// Runs the title's vertical blank callback on the guest thread for the given frame (end of Swap).
void SwapBlank(uint32_t frame);
}  // namespace openshao::netplay::title
