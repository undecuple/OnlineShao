#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "core/input.h"

// Recording, replay and state hashes: the deterministic base of online play.
// While a session is active, every input::Poll returns the fixed sample of the current frame.
namespace openshao::netplay::session {
// Online: this side hosts (player 1, game port 0) or joins (player 2, game port 1) a two-player lockstep session.
enum class Online { Off, Host, Join };
struct Settings {
    std::filesystem::path record, replay, hash_out;
    unsigned hash_every = 0;  // 0 keeps the recording's cadence during replay; online, 0 means kDefaultHashEvery
    uint32_t seed = 0;        // boot RNG seed of a recording; a replay takes the recording's
    std::filesystem::path rng_log;  // one line per game RNG draw: frame, caller, guest thread
    std::filesystem::path input_script;  // a recording takes its input from this script, not the devices
    std::vector<uint32_t> dump_frames;  // --dump-at: frame boundaries at which the guest memory is written to dump_dir
    std::filesystem::path dump_dir;
    Online online = Online::Off;
    std::string address;      // Join: the host's IPv4 address or name
    uint16_t port = 0;        // Host: the UDP port to listen on; Join: the host's port
    unsigned delay = 2;       // Host: input delay in frames, 1 to 8 (the guest takes the host's)
};
// Exit code when the replay conditions or the recording do not match.
inline constexpr int kMismatch = 60;
// Exit code when the peer stopped answering during an online session.
inline constexpr int kPeerLost = 61;
inline constexpr unsigned kDefaultHashEvery = 60;  // online desync check cadence when --hash-every is not given
void Configure(const Settings& settings);
// The live device poll that recording samples; set once by the controller layer.
void SetLiveSource(input::Pad (*live)(int));
bool Requested();
bool Active();
bool Replaying();
// The boot RNG seed of the running session, stored in the recording.
uint32_t Seed();
// Random numbers for host features that would otherwise draw from the guest RNG: a hash of the session
// seed, the call-site id and that site's draw count, so sites do not share a stream.
uint32_t HostRandom(uint32_t site);
// Logs one draw from the game's RNG when --rng-log is set.
bool LoggingRandom();
void LogRandomDraw(uint32_t caller, uint32_t thread);
// Logs one call of a probed guest function when --rng-log is set: "tag frame caller thread ecx arg0".
void LogProbe(char tag, uint32_t caller, uint32_t thread, uint32_t ecx, uint32_t arg0);
// Counts one run of a middleware server slot (0-7) on a guest thread; with --rng-log each frame boundary lists the
// counts of the frame that ended as "S frame slot thread count".
void CountServerSlot(uint32_t slot, uint32_t thread);
// Opens the files and publishes frame 0. Called once the save folder is known, before boot.
bool Start(const std::filesystem::path& save_directory, std::string& error);
// The game-facing poll: the frame's sample while a session runs, otherwise the live device.
input::Pad Poll(int port);
// End of the guest's Swap: publishes the next frame's sample and hashes on schedule.
void FrameBoundary();
// Completes the recording and report; safe to call more than once.
void Finish();
}  // namespace openshao::netplay::session
