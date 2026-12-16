#pragma once
#include <cstdint>

// Shaolin Monks hooks that make a recording or replay session reproducible. Each one is inert outside a session.
namespace openshao::netplay::title {
// Runs the title's vertical blank callback on the guest thread for the given frame (end of Swap).
void SwapBlank(uint32_t frame);
// End of a frame, after SwapBlank: runs one turn of each middleware server thread and waits until all are parked again.
// Does nothing until the title has created the threads in a session. Called without the session lock.
void ServerTurnstileBoundary();
// Releases the turnstile's waiters and stops it (the session ended).
void ShutdownServerTurnstile();
// Game-thread waits of the turnstile so far: frame boundaries and idle-server calls.
uint64_t ServerTurnstileWaits();
}  // namespace openshao::netplay::title
