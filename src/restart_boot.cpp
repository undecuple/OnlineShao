#include "restart.h"
#include "controller.h"
#include "kernel/kernel.h"
#include "netplay/versus_boot.h"
#include <atomic>
#include <cstring>
#include <string_view>

namespace openshao::restart {
namespace {std::atomic<bool> resume{false};}
void BeginResume(bool enabled){resume.store(enabled);}
bool Resuming(){return resume.load();}
void MainMenuReady(){if(resume.exchange(false))LOGR("Language restart: main menu ready");}

}

X86_EXTERN_FUNC(__imp__sub_00128DE0);
X86_FUNC(sub_00128DE0) {
    const auto path=kernel::R32(ctx.esp+4);std::string name;
    for(unsigned i=0;path && i<260 && path<=UINT32_MAX-i && mem::IsCommitted(path+i);++i) {
        const char c=kernel::G<char>(path+i);if(!c)break;
        name+=c=='\\'?'/':c>='a' && c<='z'?char(c-'a'+'A'):c;
    }
    const bool startup=name.ends_with("/FRONT/MOVIES/MIDWAY.SFD") || name.ends_with("/FRONT/MOVIES/OPENING.SFD");
    if(openshao::restart::SkipsStartupMovie(startup,openshao::restart::VersusBoot(),openshao::restart::Resuming())) {
        LOGR("Boot: skipped startup movie %s",name.c_str());
        // The retail movie wrapper treats four as normal end-of-playback. Its caller cleans the arguments.
        kernel::Return(ctx,4,0);
    } else __imp__sub_00128DE0(ctx,base);
    if(startup) {
        // Give the logo the saved brightness, as Press START does. A language restart skips the movies but
        // still shows the loading screen before the profile loads, so it gets the preference too.
        const auto saved=ctx;
        kernel::CallGuest(ctx,0x123A50,{kernel::R32(0x4DF5C0)});
        ctx=saved;
    }
}

X86_EXTERN_FUNC(__imp__sub_00013391);
X86_FUNC(sub_00013391) {
    // An online session's first entry opens on the Versus roster; the one-shot is taken here, so later entries run the original.
    const bool versus=openshao::restart::VersusBootState().Take();
    if(!versus && !openshao::restart::Resuming()){__imp__sub_00013391(ctx,base);return;}
    if(versus) {
        // Player 1 on pad port 0, player 2 on port 1: the table 0x15A6D0 writes (0x50FFEC+n*8). 0x50FFE8 is the RNG index word.
        kernel::W32(0x50FFEC,0);
        kernel::W32(0x50FFEC+8,1);
    }
    // Route 1 skips the title but still needs its profile setup; route 2 goes on to the Versus roster.
    const auto previous=kernel::R32(0x514738);
    kernel::W32(0x514738,openshao::restart::BootRoute(versus,openshao::restart::Resuming()));
    __imp__sub_00013391(ctx,base);
    kernel::W32(0x514738,previous);
    const auto saved=ctx;
    kernel::CallGuest(ctx,0x146C9,{});
    ctx=saved;
    // Match the title's 0x198-word options snapshot so native Cancel can restore the loaded profile.
    std::memcpy(kernel::HostPtr(0x4E5780),kernel::HostPtr(0x4DF5C0),0x660);
    // The title also initializes the calibration draft and applies the loaded brightness.
    const auto brightness=kernel::R32(0x4DF5C0);
    kernel::W32(0x598308,brightness);
    kernel::CallGuest(ctx,0x123A50,{brightness});
    ctx=saved;
    if(versus) {
        // As the front end does on Versus: Main's input never runs while the roster is on top.
        openshao::controller::SetMultiplayer(true);
        LOGR("Online boot: Versus roster ready; save_space_ready=%u",kernel::G<uint8_t>(0x59E5F4));
        return;
    }
    LOGR("Language restart: native profile initialized; save_space_ready=%u",kernel::G<uint8_t>(0x59E5F4));
    openshao::restart::MainMenuReady();
}
