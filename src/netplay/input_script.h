#pragma once
#include <cstdint>
#include <istream>
#include <string>
#include <vector>
#include "netplay/frame_input.h"

// Scripted input for recordings made without a player, such as headless determinism checks.
// One instruction per line; '#' starts a comment:
//   <first>[-<last>] <port> <control>[+<control>...]   hold controls on port 0 or 1 for those frames
//   <frame> end                                        finish the recording at that frame
// Digital controls: up down left right start back lthumb rthumb. Analog buttons, fully pressed:
// a b x y black white lt rt. Sticks: lx=<value> ly=<value> rx=<value> ry=<value> (-32768..32767).
namespace openshao::netplay {
struct ScriptRange {
    uint32_t first = 0, last = 0;
    unsigned port = 0;
    PadSample pad{};
};
struct InputScript {
    std::vector<ScriptRange> ranges;
    uint32_t end = 0;  // 0 when the script does not end the recording
    // Ports 0 and 1 are connected; every range that covers the frame adds its controls.
    FrameSample At(uint32_t frame) const;
};
// Returns false and names the line on the first instruction it cannot read.
bool ParseInputScript(std::istream& in, InputScript& script, std::string& error);
}  // namespace openshao::netplay
