#pragma once
#include <charconv>
#include <cstddef>
#include <map>
#include <string>
#include <system_error>
#include <type_traits>

// Which settings.toml values an online match shares (the "host rules") and which stay personal. Header only and generic over the
// settings struct (launcher::Settings in the game), so the tests run it on a stand-in with the same member names.
//
// Personal values are never compared and never sent. The simulation-affecting ones are sent by the host with its ACCEPT
// (lockstep::Accept::rules), applied in memory by the guest for the session, and folded into the state hash chain by both sides.
// The guest's settings.toml is not written with them (launcher.cpp keeps the saved values for every write).
namespace openshao::netplay::rules {
using Values = std::map<std::string, std::string>;

struct Entry {
    const char* key;    // the settings.toml path: table.key
    bool simulation;    // true: the host's value applies to both players
    const char* reason;
};
// Every key of settings.toml. When a key is unsure it is simulation-affecting.
inline constexpr Entry kClassification[] = {
    // [enhancements]
    {"enhancements.scorpion_unfiltered", true, "swaps Scorpion's voice clips, whose lengths drive dialogue and audio completion timing"},
    {"enhancements.restore_dialogue", true, "restores cut dialogue lines: changes the dialogue queue, its timers and the scenes' length"},
    {"enhancements.cinematic_bars", true, "unsure how far it reaches into the cutscene logic, so it is shared"},
    {"enhancements.hold_camera_angle", true, "writes the guest camera state"},
    {"enhancements.camera_speed", true, "scales the held camera's rotation, written to the guest camera"},
    {"enhancements.smooth_camera_framing", true, "writes the guest camera framing"},
    // [game]: the original options, written into the guest's option cells when override_original is on
    {"game.override_original", true, "decides whether the guest's option cells below are overwritten at boot"},
    {"game.versus_rounds", true, "guest option cell 0x4DF5D1: rounds to win a Versus match"},
    {"game.versus_time", true, "guest option cell 0x4DF5D2: Versus round timer"},
    {"game.camera_reverse", true, "guest option cells 0x4DF5D3 and 0x599848: the camera's stick direction"},
    {"game.audio_output", true, "guest option cell 0x4DF5D0 and a call into guest code (0x1B1900), so it shares the mixer set-up"},
    {"game.music_volume", false, "a gain on the player's own output"},
    {"game.effects_volume", false, "a gain on the player's own output"},
    {"game.speech_volume", false, "a gain on the player's own output"},
    {"game.brightness", false, "the player's own display"},
    // top level
    {"renderer", false, "which graphics API draws"},
    {"language", false, "text language: menus and strings, not the simulation"},
    {"voice_language", false, "voice archive language"},
    {"display_mode", false, "window, borderless or fullscreen"},
    {"aspect_ratio", false, "the player's own display"},
    {"width", false, "the player's own display"},
    {"height", false, "the player's own display"},
    {"render_percent", false, "render scale"},
    {"fps_cap", false, "presentation rate; the session steps native 60 frames whatever it is"},
    {"anisotropic_filtering", false, "graphics quality"},
    {"master_volume", false, "a gain on the player's own output"},
    {"vsync", false, "presentation"},
    {"bloom_effect", false, "graphics quality"},
    {"show_fps", false, "overlay"},
    {"screenshot_notifications", false, "overlay"},
    {"show_online_status", false, "overlay"},
    // [controller], [keyboard], [mouse]: they decide what the local pad sends, not how the sample is played
    {"controller.deadzone", false, "the local pad sample is what travels"},
    {"controller.rumble", false, "force feedback on the player's own pad"},
    {"controller.bindings", false, "the local pad sample is what travels"},
    {"keyboard.bindings", false, "the local pad sample is what travels"},
    {"mouse.*", false, "sensitivity, inversion, motion target and buttons: the local pad sample is what travels"},
    // [launcher]
    {"launcher.language", false, "the launcher's own language"},
    {"launcher.check_updates", false, "the launcher's update check"},
    {"launcher.discord_presence", false, "Discord Rich Presence"},
};

// The members of `s` that are host rules, by key, with their allowed range (bools are 0 to 1). `f(key, field, low, high)`.
template <class S, class F>
void Visit(S& s, F&& f) {
    f("enhancements.scorpion_unfiltered", s.scorpion_unfiltered, 0, 1);
    f("enhancements.restore_dialogue", s.restore_dialogue, 0, 1);
    f("enhancements.cinematic_bars", s.cinematic_bars, 0, 1);
    f("enhancements.hold_camera_angle", s.hold_camera_angle, 0, 1);
    f("enhancements.camera_speed", s.camera_speed, 50, 200);
    f("enhancements.smooth_camera_framing", s.smooth_camera_framing, 0, 1);
    f("game.override_original", s.original_override, 0, 1);
    f("game.versus_rounds", s.versus_rounds, 1, 3);
    f("game.versus_time", s.versus_time, 0, 180);
    f("game.camera_reverse", s.camera_reverse, 0, 1);
    f("game.audio_output", s.audio_output, 0, 2);
}

// The values of `s` that the host shares, as text ("1"/"0" for a bool, decimal for a number).
template <class S>
Values Collect(const S& s) {
    Values out;
    Visit(s, [&](const char* key, const auto& field, int, int) {
        if constexpr (std::is_same_v<std::remove_cv_t<std::remove_reference_t<decltype(field)>>, bool>)
            out[key] = field ? "1" : "0";
        else
            out[key] = std::to_string(field);
    });
    return out;
}

// Sets the host-rule members of `s` from `host`. Every rule must be present and in range and no other key may be there; on
// failure `s` is unchanged, `error` says why and false is returned. `summary` lists "key=value" for every rule, a "*" after the
// ones that differed from `s`.
template <class S>
bool Apply(S& s, const Values& host, std::string& error, std::string& summary) {
    S next = s;
    error.clear();
    summary.clear();
    size_t known = 0;
    Visit(next, [&](const char* key, auto& field, int low, int high) {
        if (!error.empty()) return;
        ++known;
        const auto found = host.find(key);
        if (found == host.end()) { error = std::string("the host sent no value for ") + key; return; }
        int value = 0;
        const std::string& text = found->second;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || value < low || value > high) {
            error = std::string("the host sent an invalid value for ") + key;
            return;
        }
        using Field = std::remove_cv_t<std::remove_reference_t<decltype(field)>>;
        const bool differs = value != int(field);
        field = static_cast<Field>(value);
        summary += (summary.empty() ? "" : ", ") + std::string(key) + "=" + text + (differs ? "*" : "");
    });
    if (error.empty() && host.size() != known) error = "the host sent rules this version does not know";
    if (!error.empty()) { summary.clear(); return false; }
    s = next;
    return true;
}
}  // namespace openshao::netplay::rules
