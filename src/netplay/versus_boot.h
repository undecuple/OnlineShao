#pragma once
#include <atomic>
#include <cstdint>

// The online session's one-shot "Versus boot": both copies skip the startup movies and the title and open on the Versus roster.
// Header only (no guest memory, no host clock), so the session and the front-end hooks share it and a test can use it as is.
namespace openshao::restart {
// The values of the route word at 0x514738 in sub_00013391.
inline constexpr uint32_t kRouteTitle = 0;
inline constexpr uint32_t kRouteMainMenu = 1;
inline constexpr uint32_t kRouteVersus = 2;
// The route word the first front-end entry runs with: the Versus roster in a Versus boot, else the main menu in a language restart,
// else 0 (the title, which the hook leaves alone).
constexpr uint32_t BootRoute(bool versus_boot, bool resuming) {
    return versus_boot ? kRouteVersus : resuming ? kRouteMainMenu : kRouteTitle;
}
// The movies skipped at startup (MIDWAY and OPENING) in either boot; any other movie always plays.
constexpr bool SkipsStartupMovie(bool startup_movie, bool versus_boot, bool resuming) {
    return startup_movie && (versus_boot || resuming);
}
// Set once per process, by an online session; the first front-end entry takes it.
class VersusBootFlag {
public:
    // Only an online session sets it, and only once: a second call, or a call after the front end took it, does nothing.
    bool Arm(bool online) {
        if (!online || armed_.exchange(true)) return false;
        pending_.store(true);
        return true;
    }
    bool Pending() const { return pending_.load(); }
    // True for the first caller only.
    bool Take() { return pending_.exchange(false); }
private:
    std::atomic<bool> armed_{false};
    std::atomic<bool> pending_{false};
};
inline VersusBootFlag& VersusBootState() {
    static VersusBootFlag flag;
    return flag;
}
inline void BeginVersusBoot(bool online) { VersusBootState().Arm(online); }
inline bool VersusBoot() { return VersusBootState().Pending(); }
}  // namespace openshao::restart
