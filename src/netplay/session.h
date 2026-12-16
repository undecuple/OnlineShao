#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include "core/input.h"

// Recording, replay and state hashes: the deterministic base of online play.
// While a session is active, every input::Poll returns the fixed sample of the current frame.
namespace openshao::netplay::session {
struct Settings {
    std::filesystem::path record, replay, hash_out;
    unsigned hash_every = 0;  // 0 keeps the recording's cadence during replay
    uint32_t seed = 0;        // boot RNG seed of a recording; a replay takes the recording's
    std::filesystem::path rng_log;  // one line per game RNG draw: frame, caller, guest thread
    std::filesystem::path input_script;  // a recording takes its input from this script, not the devices
};
// Exit code when the replay conditions or the recording do not match.
inline constexpr int kMismatch = 60;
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
// Opens the files and publishes frame 0. Called once the save folder is known, before boot.
bool Start(const std::filesystem::path& save_directory, std::string& error);
// The game-facing poll: the frame's sample while a session runs, otherwise the live device.
input::Pad Poll(int port);
// End of the guest's Swap: publishes the next frame's sample and hashes on schedule.
void FrameBoundary();
// Completes the recording and report; safe to call more than once.
void Finish();
}  // namespace openshao::netplay::session
