#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "netplay/lockstep.h"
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

// What the options and the environment say about the server.
struct Config {
    bool enabled = false;   // a server is in play: the session uses a room
    std::string host;
    uint16_t port = 0;      // the TCP and UDP port, never 0 once enabled
    std::string title;      // the title ID the room is kept under
    std::string name;       // the player's name on the server
    uint32_t room = 0;      // the room to join (Join only)
    bool relay_only = false;  // --netplay-relay: never try the direct path
};
// server_arg is --netplay-server's value ("" when absent, then PSNR_SERVER); room_arg is --netplay-room's (0 when absent,
// then PSNR_ROOM, for a joining player only). The title is PSNR_TITLE or kProvisionalTitle, the name PSNR_NAME or
// "player1" (host) / "player2". With no server anywhere, `out.enabled` stays false and it returns true. False with `error`
// for a value that is set but invalid, and for a joining player with a server but no room.
bool Resolve(const std::string& server_arg, uint32_t room_arg, bool host, bool relay_only, Config& out, std::string& error);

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

// The connection to the server and the room.
class Rendezvous {
public:
    Rendezvous() = default;
    Rendezvous(const Rendezvous&) = delete;
    Rendezvous& operator=(const Rendezvous&) = delete;
    ~Rendezvous();  // closes the connection if the session never took it over
    // Connects, makes or joins the room and runs the OSN1 handshake over the direct path, then the relay. On success `link`
    // holds the socket and the agreed values and `transport` goes to Endpoint::SetTransport; this object must then outlive
    // the endpoint and only the endpoint's thread may touch it (its tick and close functions do).
    bool Run(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
             const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error);
private:
    bool RunSetup(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
                  const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error);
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
};
}  // namespace openshao::netplay::rendezvous
