#pragma once
namespace openshao::online_status {
// The small status line in the bottom-right corner during an online session (src/netplay/status_text.h for its words). Call once
// per UI frame, inside an ImGui frame, next to the FPS overlay. Draws nothing outside online sessions or when the
// "show_online_status" setting is off.
void Draw();
}
