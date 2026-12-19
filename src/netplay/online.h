#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "netplay/lockstep.h"

// The pure rules of the launcher's Online page: room codes, the automatic input delay, the compatibility key and the Quick play
// decision. No sockets, no UI: the matchmaking itself is Rendezvous::Match (rendezvous.h).
namespace openshao::netplay::online {
// The server the page starts with when PSNR_SERVER is not set.
inline constexpr const char* kDefaultServer = "play.undecuple.com:36100";
inline constexpr size_t kCodeLength = 8;

// Reads a room code as a player types it: lower case is accepted, spaces, tabs and hyphens are dropped, and O, I and L are read
// as 0, 1 and 1 like the server does. `code` is the 8 upper-case symbols of "0123456789ABCDEFGHJKMNPQRSTVWXYZ" on success;
// false (and `code` empty) for any other length or symbol.
bool NormalizeCode(const std::string& text, std::string& code);

// The host selects one delay for the match. Unknown latency keeps the two-frame fallback.
unsigned AutoDelay(int round_trip_ms, int jitter_ms = 0);

class PeerTiming {
public:
    static constexpr unsigned Count = 5;
    static constexpr int WindowMs = 800;
    // Milliseconds since the first valid peer HELLO. Each slot can be answered only once.
    int Next(int elapsed);
    void Reply(unsigned slot, int elapsed);
    bool Done(int elapsed) const;
    unsigned Delay(int fallback_ms) const;
private:
    std::array<int, Count> sent{}, samples{};
    unsigned issued = 0, received = 0;
    int next_send = 0;
};

// The compatibility key a player sends to the re-psn server (psnr_set_compat_key): "osh-" and the 16 hex digits of the digest of
// `keys` (what both players compare in the handshake: the build, the settings, the cache and the mods, with mods off online) and
// the protocol version. The server lists the key on its public status page, so it is a hash and nothing else: no path, no name,
// no address, nothing about the player. 20 characters, all printable ASCII, so the server accepts it.
std::string CompatKey(const lockstep::Keys& keys);
// Quick play groups builds and platforms that can negotiate. Private rooms send no server key.
// Both paths compare the full keys before boot.
std::string ServerKeyFor(bool quick_play, const lockstep::Keys& keys);

inline bool QuickPlayCanAsk(const std::vector<std::string>& fields) {
    for (const auto& field : fields)
        if (field != "build_id" && field != "platform") return false;
    return !fields.empty();
}

// A room as SEARCH_ROOMS lists it.
struct RoomEntry {
    uint64_t id = 0;
    unsigned members = 0, capacity = 2;
};
enum class JoinOutcome {
    Joined,        // in the room
    Gone,          // not found, full or closed: try the next room
    Incompatible,  // another build, system or game files: try the next room
    Lost,          // the connection to the server is gone: stop
};
struct QuickPlayChoice {
    bool joined = false;    // `room` was joined
    uint64_t room = 0;
    bool lost = false;      // a join reported Lost; nothing more was tried
    unsigned tried = 0;     // joins attempted
    unsigned incompatible = 0;
};
// Quick play: `rooms` is the server's list, oldest first. Full rooms are skipped; each other room is joined in that order with
// `try_join` and the first Joined wins. With no winner (and not lost) the caller creates a public 2-player room.
QuickPlayChoice DecideQuickPlay(const std::vector<RoomEntry>& rooms, const std::function<JoinOutcome(uint64_t)>& try_join);
}  // namespace openshao::netplay::online
