#include "netplay/status_text.h"
#include <algorithm>
namespace openshao::netplay::status {
std::string Summary(const View& view) {
    std::string text = "Online \xC2\xB7 P" + std::to_string(view.player == 2 ? 2 : 1);  // U+00B7, inside the default font range
    text += view.relay ? " \xC2\xB7 relay" : " \xC2\xB7 direct";
    text += view.ping_ms >= 0 ? " \xC2\xB7 ping " + std::to_string(view.ping_ms) + " ms" : " \xC2\xB7 ping --";
    text += " \xC2\xB7 delay " + std::to_string(view.delay);
    if (view.unchecked) text += " \xC2\xB7 unchecked";
    return text;
}
std::string Waiting(int waited_ms) {
    if (waited_ms <= kWaitWarnMs) return {};
    const int seconds = std::min(waited_ms / 1000, kWaitLimitSeconds);
    return "Waiting for the other player... " + std::to_string(seconds) + " s";
}
std::string Desync(uint32_t frame) { return frame ? "desync at frame " + std::to_string(frame) : std::string(); }
}  // namespace openshao::netplay::status
