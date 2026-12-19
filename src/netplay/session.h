#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include "core/input.h"
#include "netplay/rendezvous.h"
#include "netplay/session_rules.h"
#include "netplay/status_text.h"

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
    bool auto_delay = false;  // Host: pick the delay from the round trip of the launcher's match (online::AutoDelay), not `delay`
    // server.enabled: the session meets through a re-psn server. Host: port is the local UDP port (0 picks one) and a room is
    // created; Join: the room is server.room and address is unused.
    rendezvous::Config server;
};
// Exit code when the replay conditions or the recording do not match.
inline constexpr int kMismatch = 60;
// Exit code when the peer stopped answering during an online session.
inline constexpr int kPeerLost = 61;
// Exit codes when an online session through a re-psn server cannot start (see StartExitCode).
inline constexpr int kServerUnreachable = 62;  // no connection to the server, or no UDP answer from it
inline constexpr int kRoomUnavailable = 63;    // the room was not found, is full or needs another version
inline constexpr int kTitleRefused = 64;       // the server refused the title ID
inline constexpr int kNoRelay = 65;            // the relay is needed (or asked for) and the server has none
inline constexpr unsigned kDefaultHashEvery = 60;  // online desync check cadence when --hash-every is not given
void Configure(const Settings& settings);
// What the launcher's matchmaking hands over (src/netplay/rendezvous.h, Rendezvous::Match): the server connection and UDP socket
// with the room already made or joined and the peer known, so the boot does not search again. Start then only runs the handshake.
struct Match {
    std::unique_ptr<rendezvous::Rendezvous> rendezvous;
    rendezvous::Config server;  // enabled; the room is the one in `rendezvous`
    bool host = false;          // the role: the room's creator is the host (player 1)
    unsigned delay = 0;         // 1 to 8, or 0 for auto
    bool unlock_fighters = false;
    // A launcher match whose copies differ and both players chose Play anyway (Rendezvous::Negotiate): the session is
    // "unchecked". `differences` are the differing keys, for the log; the host then accepts the joining copy's different keys.
    bool unchecked = false;
    std::vector<std::string> differences;
};
// Turns the session online with a finished match. Call before the game's files are mounted (mods stay off from here on) and
// before Start; the CLI's own --netplay-* settings are replaced.
void AdoptMatch(Match match);
// The values both players compare in an online session: build_id (version and build digest), platform (windows or linux), the
// game files fingerprint (xbox_cache_fingerprint), mods_fingerprint ("off") and optional guest_quantum and versus_roster. No settings and no
// executable hash: personal settings may differ and the host's rules travel in ACCEPT. The compatibility key the launcher sends
// to the server is made from these (online::ServerKeyFor). Logs the fields (digests and names, no paths).
lockstep::Keys CompatibilityKeys(bool unlock_fighters = false);
// The game's settings, reached through two hooks so that this code does not depend on the launcher (host.cpp registers them
// before Start). `collect`: this player's simulation-affecting settings, the host rules it sends (session_rules.h). `apply`: the
// guest takes the host's rules for the session, in memory only, and reports `error` or a `summary` of what was applied.
struct RuleHooks {
    rules::Values (*collect)() = nullptr;
    bool (*apply)(const rules::Values& host, std::string& error, std::string& summary) = nullptr;
};
void SetRuleHooks(const RuleHooks& hooks);
// The mode is Online (host or join, direct or through a server). Mods are not loaded then. Recording and replay are not online.
bool OnlineRequested();
// What the in-game status line shows (src/online_status.cpp): fills `view` and returns true while an online session runs, false
// otherwise. Host side only and display only: it reads atomics (no session lock, nothing that waits), writes no guest memory and
// calls no guest code, so it can run on the render thread at any time without touching the frame boundary or the lockstep.
bool OnlineStatus(status::View& view);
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
// The exit code for the last failed Start: kMismatch, or one of the server codes above.
int StartExitCode();
// The game-facing poll: the frame's sample while a session runs, otherwise the live device.
input::Pad Poll(int port);
// End of the guest's Swap: publishes the next frame's sample and hashes on schedule.
void FrameBoundary();
// Completes the recording and report; safe to call more than once.
void Finish();
}  // namespace openshao::netplay::session
