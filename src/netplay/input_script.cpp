#include "netplay/input_script.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <sstream>
#include <string_view>

namespace openshao::netplay {
namespace {
bool Number(std::string_view text, long long low, long long high, long long& value) {
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value >= low && value <= high;
}
bool Control(std::string_view name, PadSample& pad, uint8_t& axes) {
    constexpr std::array<std::string_view, 8> digital{"up", "down", "left", "right", "start", "back", "lthumb", "rthumb"};
    constexpr std::array<std::string_view, 8> analog{"a", "b", "x", "y", "black", "white", "lt", "rt"};
    for (unsigned i = 0; i < 8; ++i)
        if (name == digital[i]) { pad.buttons |= uint16_t(1u << i); return true; }
    for (unsigned i = 0; i < 8; ++i)
        if (name == analog[i]) { pad.analog[i] = 255; return true; }
    long long value = 0;
    if (name.size() < 4 || name[2] != '=' || !Number(name.substr(3), -32768, 32767, value)) return false;
    const auto axis = name.substr(0, 2);
    const unsigned index = axis == "lx" ? 0 : axis == "ly" ? 1 : axis == "rx" ? 2 : axis == "ry" ? 3 : 4;
    if (index == 4) return false;
    int16_t* const targets[4]{&pad.lx, &pad.ly, &pad.rx, &pad.ry};
    *targets[index] = int16_t(value);
    axes |= uint8_t(1u << index);
    return true;
}
}  // namespace

FrameSample InputScript::At(uint32_t frame) const {
    FrameSample sample{};
    sample[0].connected = sample[1].connected = 1;
    for (const auto& range : ranges) {
        if (frame < range.first || frame > range.last) continue;
        auto& pad = sample[range.port];
        pad.buttons |= range.pad.buttons;
        for (unsigned i = 0; i < 8; ++i) pad.analog[i] = std::max(pad.analog[i], range.pad.analog[i]);
        if (range.axes & 1) pad.lx = range.pad.lx;
        if (range.axes & 2) pad.ly = range.pad.ly;
        if (range.axes & 4) pad.rx = range.pad.rx;
        if (range.axes & 8) pad.ry = range.pad.ry;
    }
    return sample;
}

bool ParseInputScript(std::istream& in, InputScript& script, std::string& error) {
    script = {};
    unsigned number = 0;
    for (std::string line; std::getline(in, line);) {
        ++number;
        if (number == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);  // UTF-8 byte order mark
        if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        std::istringstream words(line);
        std::string frames, second, controls, extra;
        if (!(words >> frames)) continue;
        const auto fail = [&](const std::string& why) {
            error = "input script line " + std::to_string(number) + " is not valid: " + why;
            return false;
        };
        if (!(words >> second)) return fail("expected a port or end after the frame");
        words >> controls;
        const std::string_view text = frames;
        const auto dash = text.find('-');
        long long first = 0, last = 0;
        if (!Number(text.substr(0, dash), 0, UINT32_MAX, first)) return fail("bad frame number");
        if (dash == std::string_view::npos) last = first;
        else if (!Number(text.substr(dash + 1), first, UINT32_MAX, last)) return fail("bad frame range");
        if (second == "end") {
            if (dash != std::string_view::npos || !controls.empty() || first == 0)
                return fail("end takes one frame above 0 and nothing after it");
            script.end = uint32_t(first);
            continue;
        }
        long long port = 0;
        if (!Number(second, 0, 1, port)) return fail("the port must be 0 or 1");
        if (controls.empty() || (words >> extra)) return fail("expected one control list without spaces");
        ScriptRange range{uint32_t(first), uint32_t(last), unsigned(port), {}};
        std::string_view rest = controls;
        while (!rest.empty()) {
            const auto plus = rest.find('+');
            const auto name = rest.substr(0, plus);
        if (!Control(name, range.pad, range.axes)) return fail("unknown control or stick value '" + std::string(name) + "'");
            rest = plus == std::string_view::npos ? std::string_view{} : rest.substr(plus + 1);
        }
        script.ranges.push_back(range);
    }
    return true;
}
}  // namespace openshao::netplay
