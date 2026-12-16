#pragma once
#include <filesystem>
#include <cstdint>
#include <string>
#include "save_storage.h"

namespace openshao {
struct Options {
    bool background = false;
    bool info = false;
    bool host_test = false;
    bool portable_saves = false;
    bool setup = false;
    bool no_launcher = false;
    bool configure_only = false;
    bool paths = false;
    bool support_report = false;
    bool validate_disc = false;
    bool register_disc = false;
    bool validate_language_pack = false;
    bool resume_main_menu = false;
    bool restart_preflight = false;
    uint32_t restart_parent = 0;
    uintptr_t restart_ready = 0;
    std::string restart_language;
    std::string restart_voice_language;
    unsigned virtual_gamepads = 0; // isolated hidden diagnostics only
    unsigned timeout = 0;
    std::filesystem::path game;
    std::filesystem::path disc;
    std::filesystem::path save_dir;
    std::filesystem::path data_dir;
    std::filesystem::path language_pack;
    std::filesystem::path launcher_test; // hidden: runs the launcher without a window for automated checks
    std::filesystem::path record, replay, hash_out, rng_log, input_script; // netplay determinism sessions
    unsigned hash_every = 0;
    std::filesystem::path dump_dir;  // --dump-dir, with --dump-at (comma-separated frames, kept as given)
    std::string dump_at;
    uint32_t seed = 0;
    // LAN lockstep (--netplay-host PORT | --netplay-join ADDRESS:PORT); 0 or empty when not given
    unsigned net_host_port = 0, net_join_port = 0, net_delay = 0;
    std::string net_join_address;
    // Through a re-psn server: --netplay-server HOST[:PORT], --netplay-room ROOM, --netplay-relay. --netplay-host sets
    // net_host (its port may be 0 there: the local UDP port is then picked); net_room is 0 when not given.
    bool net_host = false, net_relay = false;
    std::string net_server;
    uint64_t net_room = 0;  // a re-psn room ID: the server gives random IDs below 2^53
};
extern Options options;
// Exit code of a start that found another OpenShao using the same data folder.
inline constexpr int kAlreadyOpen = 9;
// Returns 0 to start, 1 after a completed diagnostic, or an error code.
int Configure();
void StartWatchdog();
bool RequestExit();
int CheckHiddenWindow(void* window, bool display_changed);
bool OpenSaveDirectory(const std::wstring& name, std::filesystem::path& result, storage::DirectoryLock& lock);
}
