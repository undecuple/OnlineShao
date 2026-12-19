#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "netplay/lockstep.h"
#include "netplay/online.h"
#include "netplay/psnr/psnr.h"
#include "netplay/udp.h"

// Online sessions through a re-psn server: a room instead of a typed address, then the peer's public endpoint from
// the server and a UDP hole punch, falling back to the server's datagram relay. Host side only: nothing here runs on a
// guest thread. The re-psn client is not thread-safe, so one thread owns it at a time: the thread that calls Run until
// the handshake is over, then the network thread of the Endpoint (see Transport::tick and Transport::close).
namespace openshao::netplay::rendezvous {
// PROVISIONAL: a title ID of our own, to be confirmed for re-psn's games list. PSNR_TITLE overrides it.
inline constexpr const char* kProvisionalTitle = "SHAO00001_00";
// The direct path gets this long to complete the handshake before the guest switches to the relay. The punch and the HELLO
// go out every 250 ms, so that is about 24 tries: a punched path comes up within a round trip or two, and a path that has
// not after 6 s will not.
inline constexpr std::chrono::milliseconds kDirectWait{6000};

// The largest room ID: re-psn gives rooms random IDs below 2^53 (exact as a JavaScript number too). The vendored
// client's psnr_room_parse and psnr_env_room stop at 32 bits, so OnlineShao reads PSNR_ROOM with ParseRoom instead.
inline constexpr uint64_t kMaxRoom = 9007199254740991ull;
// A room ID in decimal, 1 to kMaxRoom, without a sign, leading zero or spaces: 1 set and valid, 0 null or empty, -1
// invalid.
int ParseRoom(const char* text, uint64_t& room);

// What the options and the environment say about the server.
struct Config {
    bool enabled = false;   // a server is in play: the session uses a room
    std::string host;
    uint16_t port = 0;      // the TCP and UDP port, never 0 once enabled
    std::string title;      // the title ID the room is kept under
    std::string name;       // the player's name on the server
    uint64_t room = 0;      // the room to join (Join only)
    bool relay_only = false;  // --netplay-relay: never try the direct path
};
// server_arg is --netplay-server's value ("" when absent, then PSNR_SERVER); room_arg is --netplay-room's (0 when absent,
// then PSNR_ROOM, for a joining player only). The title is PSNR_TITLE or kProvisionalTitle, the name PSNR_NAME or
// "player1" (host) / "player2". With no server anywhere, `out.enabled` stays false and it returns true. False with `error`
// for a value that is set but invalid, and for a joining player with a server but no room.
bool Resolve(const std::string& server_arg, uint64_t room_arg, bool host, bool relay_only, Config& out, std::string& error);

// Why Run failed; the session maps it to an exit code.
enum class Failure { None, Server, Room, Title, Relay, Other };

// The other player as the server reports it.
struct Peer {
    uint32_t user = 0;        // its user id; 0 while unknown
    uint16_t member = 0;      // its member id in the room
    udp::Address endpoint;    // its public UDP endpoint; ip 0 when the server has none
};
enum class Result { Connected, Failed, NoRelay };

// The relay as a transport: datagrams to and from `peer->user`, through the server at `via`. `client` and `peer` must
// outlive it. A datagram that does not come from `via` as a relay datagram of that user does not unwrap.
udp::Transport RelayTransport(const psnr_client* client, const Peer* peer, const udp::Address& via);

struct HostPlan {
    const Peer* peer = nullptr;           // filled in by `service` when the guest joins
    udp::Transport relay;                 // `via` and, when the server relays, wrap and unwrap
    bool relay_only = false;              // ignore the direct path
    std::vector<uint8_t> punch;           // sent to the peer's endpoint about every 250 ms; may be empty
    std::function<bool()> service;        // about every 100 ms; false: the server connection is lost
};
// Waits up to `wait` for the guest's HELLO, straight from its endpoint or through the relay, and answers on the path it came
// by. Connected fills `out` (but not its socket) and `relayed`.
Result HostWait(udp::Socket& socket, const HostPlan& plan, const udp::HostOffer& offer, const lockstep::Keys& keys,
                std::chrono::milliseconds wait, udp::Link& out, bool& relayed, std::string& error);

struct GuestPlan {
    Peer peer;                            // the host
    udp::Transport relay;
    bool relay_only = false;
    std::chrono::milliseconds direct_wait = kDirectWait;  // after this the HELLO goes through the relay instead
    std::vector<uint8_t> punch;
    std::function<bool()> service;
};
// Sends HELLO every 250 ms for up to `wait`: direct (with a punch) until direct_wait has passed, then through the relay.
// An ACCEPT is taken from either path. NoRelay when the relay is needed and the server has none.
Result GuestHello(udp::Socket& socket, const GuestPlan& plan, const lockstep::Hello& hello, std::chrono::milliseconds wait,
                  udp::Link& out, bool& relayed, std::string& error);

// The launcher's server field ("HOST[:PORT]", PSNR_SERVER or online::kDefaultServer when it is empty) into a Config for Match:
// enabled, the title (PSNR_TITLE or kProvisionalTitle) and a player name (PSNR_NAME, else "shao" and six digits, which are
// random and say nothing about the player). False with `error` when the text is not HOST[:PORT] or PSNR_TITLE/PSNR_NAME are invalid.
bool ResolveServer(const std::string& server_text, Config& out, std::string& error);

// Matchmaking before the game starts (see Rendezvous::Match).
enum class MatchMode { Quick, Host, Join };
struct MatchRequest {
    MatchMode mode = MatchMode::Quick;  // Host makes a private room; Join takes a code or a room number
    std::string code;                   // Join: the 8 symbols from online::NormalizeCode
    uint64_t room = 0;                  // Join without a code: a room number (the desktop app's link)
    std::string compat_key;             // online::ServerKeyFor, sent with SET_COMPAT_KEY before any room request
};
enum class MatchPhase { Connecting, Searching, Waiting };
struct MatchHooks {
    std::function<bool()> cancelled;                    // polled; true ends Match with MatchError::Cancelled
    std::function<void(MatchPhase)> phase;
    std::function<void(const std::string&)> hosting;    // a private room's code, as soon as the server gives it
    std::function<void(int, bool)> link;                // the round trip to the server in ms (-1 unknown) and whether it relays; about once a second
};
enum class MatchError {
    None, Cancelled,
    Server,        // cannot connect, or the connection was lost
    Title,         // the server refused the title
    Name,          // the player name is taken
    Room,          // the room is gone or full
    BadCode,       // no room has that code
    TooManyCodes,  // the server closed the connection: too many wrong codes
    Incompatible,  // another build, system or game files (ERROR 11)
    NoKeys,        // the server does not know compatibility keys, so players could not be told apart
    Protocol,      // the other player's OnlineShao speaks another protocol: such players never play
    PeerDeclined,  // the copies differ and the other player chose Cancel
    NoAnswer,      // the copies differ and the other player did not answer in time
    Timeout,       // nobody came
    Other,
};
struct MatchResult {
    bool host = false;      // this side created the room
    uint64_t room = 0;
    std::string code;       // the private room's code (host of a private room)
    MatchError error = MatchError::None;
    std::string detail;     // for the log
};

// The check of a launcher match before the game starts (Rendezvous::Negotiate): the two copies compare their compatibility keys
// over the peer's path (HELLO at stage kStageCheck, answered by MISMATCH) and, when they differ, both choose Play anyway (AGREE)
// or Cancel (DECLINE); see docs/NETPLAY.md.
enum class Negotiated {
    Same,          // the copies agree: nothing to choose
    Agreed,        // they differ and both chose Play anyway
    LocalDeclined, // this player chose Cancel
    PeerDeclined,  // the other player chose Cancel
    TimedOut,      // nobody answered in time
    Refused,       // another protocol, or mods: the REJECT's reason is in `detail`
    Cancelled,     // the launcher cancelled (the Job's cancel)
    Failed,        // the server or the path was lost; `detail` says
};
struct NegotiateHooks {
    bool measure_delay = false;
    std::function<bool()> cancelled;                                   // polled; true ends the check with Negotiated::Cancelled
    std::function<void(const std::vector<std::string>&)> differences;  // once, as soon as the differing keys are known (never when the copies agree)
    std::function<int()> choice;                                       // polled: 0 not chosen yet, 1 Play anyway, -1 Cancel
};
struct Negotiation {
    Negotiated result = Negotiated::Failed;
    std::vector<std::string> fields;  // the differing keys (lockstep::DifferingFields order)
    std::string detail;               // for the log
};

// The connection to the server and the room.
class Rendezvous {
public:
    Rendezvous() = default;
    Rendezvous(const Rendezvous&) = delete;
    Rendezvous& operator=(const Rendezvous&) = delete;
    ~Rendezvous();  // closes the connection if the session never took it over
    // Matchmaking for the launcher: connects, probes, sets the compatibility key, then makes or finds the room (Quick: search,
    // join the oldest joinable, else create a public room and wait; Host: a private room with a code; Join: JOIN_BY_CODE or
    // JOIN_ROOM) and returns once the other player is in it. Blocks, so it runs on a worker thread (one thread owns the
    // object at a time). On success the object is Matched(): Run then skips the steps done here and goes straight to the UDP
    // handshake, and a thread keeps the connection alive until Run starts. On failure everything is closed.
    bool Match(const Config& config, const MatchRequest& request, const MatchHooks& hooks, MatchResult& result);
    bool Matched() const { return matched_; }
    // After a successful Match of a launcher room: compares the two copies with the other
    // player over the UDP path (direct, then the relay) and, when they differ, waits for both players' choice (`hooks.choice`).
    // Blocks, on the thread that called Match. True for Same and Agreed; the keepalive runs again when it returns.
    bool Negotiate(const Config& config, bool host, const lockstep::Keys& keys, const NegotiateHooks& hooks, Negotiation& out);
    // The round trip to the server as the owning thread last measured it, -1 when unknown; safe to call from any thread.
    int ServerRttMs() const { return rtt_.load(); }
    unsigned AutomaticDelay() const { return timing_.Delay(PeerRttEstimateMs()); }
    // Twice that, standing in for the round trip to the other player (ASSUMPTION: both are about as far from the server).
    int PeerRttEstimateMs() const { const int r = rtt_.load(); return r < 0 ? -1 : 2 * r; }
    // Connects, makes or joins the room and runs the OSN1 handshake over the direct path, then the relay. On success `link`
    // holds the socket and the agreed values and `transport` goes to Endpoint::SetTransport; this object must then outlive
    // the endpoint and only the endpoint's thread may touch it (its tick and close functions do).
    bool Run(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
             const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error);
private:
    bool RunSetup(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
                  const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error);
    bool MatchSetup(const Config& config, const MatchRequest& request, const MatchHooks& hooks, MatchResult& result);
    bool NegotiateRun(const Config& config, bool host, const lockstep::Keys& keys, const NegotiateHooks& hooks, Negotiation& out);
    bool SearchRooms(std::vector<online::RoomEntry>& rooms, MatchResult& result);
    online::JoinOutcome TryJoin(uint8_t type, const uint8_t* body, uint32_t length, MatchResult& result);
    bool CreateRoom(MatchResult& result);
    bool MakePrivate(MatchResult& result);
    bool AwaitPeer(const MatchHooks& hooks, bool rescan, MatchResult& result);
    bool RescanEarlier(MatchResult& result);  // Quick play host: an older waiting room appeared, so join it instead
    void SendLeave();
    void StartKeepAlive();
    void StopKeepAlive();
    bool Connect(const Config& config, udp::Socket& socket, Failure& failure, std::string& error);
    bool ProbeServer(udp::Socket& socket);
    bool EnterRoom(const Config& config, bool host, Failure& failure, std::string& error);
    bool Service(udp::Socket& socket, Peer* peer);  // poll the connection and send a probe when one is due
    bool Pump(Peer* peer);
    void Handle(const psnr_msg& message, Peer* peer);
    void Lost();
    void Leave();
    psnr_client* client_ = nullptr;
    uint32_t user_ = 0;
    uint64_t room_ = 0;
    udp::Address server_;
    Peer peer_;
    std::string label_;  // "host:port" of the server
    std::chrono::steady_clock::time_point next_probe_{};
    bool lost_ = false, in_session_ = false, relayed_ = false;
    bool matched_ = false, matched_host_ = false, relay_available_ = false;
    std::unique_ptr<udp::Socket> socket_;  // bound and probed by Match, taken over by Run
    std::thread keepalive_;                // between Match and Run: heartbeats, the UDP probe and the room's pushes
    std::atomic<bool> keepalive_stop_{false};
    online::PeerTiming timing_;
    std::atomic<int> rtt_{-1};             // psnr_rtt_ms, refreshed by Service
};
}  // namespace openshao::netplay::rendezvous
