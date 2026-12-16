#pragma once
#include <cstdint>
// The part of guest_run that generated code and the CPU dispatcher include: header-only, no other dependency.
namespace openshao::netplay::guest_run {
extern constinit thread_local int32_t t_budget;  // routine entries left in this quantum; 0 = not counting
extern constinit thread_local int32_t t_depth;   // CallGuest nesting on this thread
void QuantumDue();
inline void CountRoutine() { if (t_budget > 0 && --t_budget == 0) QuantumDue(); }
// Guest code called from host code: no quantum switch inside (host locks may be held).
struct DepthScope { DepthScope() { ++t_depth; } ~DepthScope() { --t_depth; } };
}  // namespace openshao::netplay::guest_run
