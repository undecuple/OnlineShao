#include "online_status.h"
#include <imgui.h>
#include <string>
#include "launcher.h"
#include "netplay/session.h"
#include "netplay/status_text.h"
namespace openshao::online_status {
// Why this cannot affect sync: the line is host side only. It reads the session's published values (atomics, see
// session::OnlineStatus: no session lock, nothing that waits), formats them and draws them with ImGui on the render thread. It
// writes no guest memory, calls no guest code, and sets nothing the game, the input sample, the clocks or the lockstep read.
// Whether it is drawn changes no state of the session, so the two copies stay identical with it on or off.
void Draw() {
    if (!launcher::Current().show_online_status) return;
    netplay::status::View view;
    if (!netplay::session::OnlineStatus(view)) return;
    const std::string waiting = netplay::status::Waiting(view.waited_ms);
    const std::string desync = netplay::status::Desync(view.desync_frame);
    const std::string summary = netplay::status::Summary(view);
    const auto* viewport = ImGui::GetMainViewport();
    // Bottom right: the FPS overlay (F9) is top left and the photo notice top right, so the three never overlap.
    ImGui::SetNextWindowPos({viewport->WorkPos.x + viewport->WorkSize.x - 12, viewport->WorkPos.y + viewport->WorkSize.y - 12},
                            ImGuiCond_Always, {1.f, 1.f});
    ImGui::SetNextWindowBgAlpha(.55f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10, 6});
    constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##openshao-online-status", nullptr, flags)) {
        const ImVec4 warning(1.f, .75f, .2f, 1.f);
        ImGui::TextUnformatted(summary.c_str());
        if (!waiting.empty()) ImGui::TextColored(warning, "%s", waiting.c_str());
        if (!desync.empty()) ImGui::TextColored(warning, "%s", desync.c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar();
}
}
