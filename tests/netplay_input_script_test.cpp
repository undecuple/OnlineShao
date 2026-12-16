#include <cstdio>
#include <sstream>
#include <string>
#include "netplay/input_script.h"

using namespace openshao::netplay;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
static bool Parse(const char* text, InputScript& script, std::string& error) {
    std::istringstream in(text);
    return ParseInputScript(in, script, error);
}
int main() {
    InputScript script;
    std::string error;
    Check(Parse("# boot to the menu\n"
                "600-604 0 start   # press Start\n"
                "700 1 a+down\n"
                "800-809 0 lx=-32768+rt\n"
                "\n"
                "900 end\n", script, error), "a valid script parses");
    Check(script.ranges.size() == 3 && script.end == 900, "ranges and the end frame are kept");
    auto frame = script.At(0);
    for (const uint32_t at : {0u, 1u, 600u, 700u, 805u, 899u, 900u, 100000u}) {
        frame = script.At(at);
        Check(frame[0].connected && frame[1].connected && !frame[2].connected && !frame[3].connected,
              "ports 0 and 1 are connected on every frame, ports 2 and 3 never");
    }
    frame = script.At(0);
    Check(frame[0].buttons == 0 && frame[0].analog[0] == 0, "an unscripted frame is neutral");
    Check(script.At(600)[0].buttons == 0x10 && script.At(604)[0].buttons == 0x10 && script.At(605)[0].buttons == 0,
          "a range holds its controls through its last frame");
    frame = script.At(700);
    Check(frame[1].analog[0] == 255 && frame[1].buttons == 0x2 && frame[0].buttons == 0, "controls go to their port only");
    frame = script.At(805);
    Check(frame[0].lx == -32768 && frame[0].analog[7] == 255, "stick values and triggers are set");

    Check(Parse("\xEF\xBB\xBF" "5 0 a\r\n6 end\r\n", script, error) && script.ranges.size() == 1 && script.end == 6,
          "a byte order mark and CRLF line ends are accepted");
    Check(Parse("0-9 0 lx=-32768\n5 0 lx=0\n", script, error), "overlapping stick ranges parse");
    Check(script.At(4)[0].lx == -32768 && script.At(5)[0].lx == 0 && script.At(6)[0].lx == -32768,
          "a later range sets a stick back to zero");
    Check(!Parse("900 end now\n", script, error), "end takes nothing after it");
    Check(!Parse("10 0 jump\n", script, error) && error.find("jump") != std::string::npos, "the error names the control");

    Check(!Parse("10 2 a\n", script, error) && error.find("line 1") != std::string::npos, "port 2 is refused");
    Check(!Parse("10 0 jump\n", script, error), "an unknown control is refused");
    Check(!Parse("20-10 0 a\n", script, error), "a range that ends before it starts is refused");
    Check(!Parse("10 0 lx=40000\n", script, error), "a stick value out of range is refused");
    Check(!Parse("10 0 a b\n", script, error), "extra words are refused");
    Check(!Parse("10-20 end\n", script, error), "end takes one frame");
    Check(!Parse("0 end\n", script, error), "a recording cannot end at frame 0");
    if (failures) return 1;
    std::printf("netplay input script: all checks passed\n");
    return 0;
}
