#include "netplay/versus_boot.h"
#include <iostream>

int main() {
    using namespace openshao::restart;
    unsigned failed = 0;
    const auto check = [&](bool value, const char* message) {
        if (!value) {
            ++failed;
            std::cerr << message << '\n';
        }
    };

    // The one-shot: only an online session sets it, and only once.
    VersusBootFlag offline;
    check(!offline.Arm(false) && !offline.Pending() && !offline.Take(), "an offline start must not set the Versus boot");
    check(offline.Arm(true) && offline.Pending(), "an online start must set the Versus boot, even after an offline call");
    check(!offline.Arm(true), "a second online call must do nothing");
    check(offline.Take() && !offline.Pending(), "the first front-end entry must take the Versus boot");
    check(!offline.Take(), "the Versus boot must be taken only once");
    check(!offline.Arm(true) && !offline.Pending(), "a spent Versus boot must not be set again");

    // The process-wide flag the session and the hooks share.
    check(!VersusBoot(), "the Versus boot must start clear");
    BeginVersusBoot(false);
    check(!VersusBoot(), "BeginVersusBoot(false) must leave it clear");
    BeginVersusBoot(true);
    check(VersusBoot(), "BeginVersusBoot(true) must set it");
    BeginVersusBoot(true);
    check(VersusBootState().Take() && !VersusBoot(), "taking it must clear it");
    BeginVersusBoot(true);
    check(!VersusBoot(), "it must not be set again after it was taken");

    // The movie-skip decision: (startup movie, Versus boot, language restart).
    check(!SkipsStartupMovie(true, false, false), "a normal start must play the startup movies");
    check(SkipsStartupMovie(true, true, false), "the Versus boot must skip the startup movies");
    check(SkipsStartupMovie(true, false, true), "a language restart must skip the startup movies");
    check(SkipsStartupMovie(true, true, true), "both together must skip the startup movies");
    for (const bool versus : {false, true})
        for (const bool resuming : {false, true})
            check(!SkipsStartupMovie(false, versus, resuming), "no boot may skip a movie that is not a startup movie");

    // The route word of the first front-end entry.
    static_assert(kRouteTitle == 0 && kRouteMainMenu == 1 && kRouteVersus == 2);
    check(BootRoute(true, false) == 2, "the Versus boot must use the Versus roster route");
    check(BootRoute(true, true) == 2, "the Versus boot must win over a language restart");
    check(BootRoute(false, true) == 1, "a language restart must use the main menu route");
    check(BootRoute(false, false) == 0, "a normal start must keep the title route");
    return failed ? 1 : 0;
}
