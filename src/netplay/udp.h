#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "netplay/lockstep.h"

// UDP transport of an online session: IPv4 sockets (POSIX, Winsock on Windows), the handshake, and the
// thread that owns the socket. No guest code runs here.
namespace openshao::netplay::udp {
struct Address {
    uint32_t ip = 0;    // IPv4, as sin_addr.s_addr (network byte order)
    uint16_t port = 0;  // host byte order
    friend bool operator==(const Address&, const Address&) = default;
    std::string ToString() const;  // "a.b.c.d:port"
};
// An IPv4 address or a host name.
bool Resolve(const std::string& host, uint16_t port, Address& out, std::string& error);

class Socket {
public:
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket();
    // Binds 0.0.0.0:port; port 0 picks a free one (see Port()).
    bool Bind(uint16_t port, std::string& error);
    uint16_t Port() const { return port_; }
    bool Send(const Address& to, const uint8_t* data, size_t size);
    // Waits up to timeout_ms for a datagram. Returns its size, or 0 when none arrived (or a harmless error did).
    int Receive(uint8_t* buffer, size_t capacity, Address& from, int timeout_ms);
    void Close();
private:
    std::intptr_t handle_ = -1;
    uint16_t port_ = 0;
};

// What a finished handshake leaves: the socket, the peer and the agreed values.
struct Link {
    std::unique_ptr<Socket> socket;
    Address peer;
    uint32_t session = 0, seed = 0;
    unsigned delay = 0;
    std::string peer_saves;           // the other side's save folder fingerprint
    std::vector<uint8_t> accept;      // the host's ACCEPT, sent again when a HELLO repeats
    lockstep::Keys rules;             // the host's simulation-affecting settings (session_rules.h); the guest applies them
    std::vector<std::string> differences;  // host side: the keys the joining copy differs in, when HostOffer::allow_differences took it anyway
};
// allow_differences: both players already chose Play anyway (the launcher's friend-code check), so a HELLO whose keys differ is
// accepted and its differing keys are left in Link::differences. A HELLO of another protocol, or with mods, is still refused.
struct HostOffer { uint32_t session = 0, seed = 0; uint8_t delay = 2; std::string saves; lockstep::Keys rules; bool allow_differences = false; };
// How a datagram of the handshake was read.
enum class Reply { Ignored, Accepted, Rejected };
// The host's answer to one datagram: Accepted fills `out` (but not socket or peer) and `reply` with the ACCEPT; Rejected
// sets `error` and fills `reply` with the REJECT; Ignored (not a HELLO) leaves both.
Reply HostAnswer(const uint8_t* data, size_t size, const HostOffer& offer, const lockstep::Keys& keys,
                 std::vector<uint8_t>& reply, Link& out, std::string& error);
// The guest's reading of one datagram: Accepted fills `out` (but not socket or peer); Rejected sets `error`.
Reply GuestRead(const uint8_t* data, size_t size, Link& out, std::string& error);
// Waits up to `wait` for a HELLO on `port`. A HELLO whose keys differ gets a REJECT naming them, and fails.
bool HostHandshake(uint16_t port, const HostOffer& offer, const lockstep::Keys& keys, std::chrono::milliseconds wait,
                   Link& out, std::string& error);
// Sends HELLO every 250 ms for up to `wait` until the host answers.
bool GuestHandshake(const std::string& host, uint16_t port, const lockstep::Hello& hello, std::chrono::milliseconds wait,
                    Link& out, std::string& error);

// What an Endpoint needs when the datagrams do not simply go to and come from Link::peer: a relay that wraps them, and
// the server connection the session keeps alive. Every function runs on the network thread. The OSN1 protocol does not
// change; only the way its datagrams travel.
struct Transport {
    bool relay = false;  // send wrapped to `via` instead of straight to the peer
    Address via;         // the relay: the server's UDP address
    // Wraps a payload for the peer into out; returns the bytes written, 0 when it does not fit.
    std::function<size_t(const uint8_t* payload, size_t size, uint8_t* out, size_t capacity)> wrap;
    // For a datagram that came from `via`: true with the peer's payload, false when it is not the peer's (dropped).
    std::function<bool(const Address& from, const uint8_t* data, size_t size, const uint8_t*& payload, size_t& payload_size)> unwrap;
    // True for a datagram straight from the peer that is not OSN1 (a punch): dropped before the lockstep code sees it.
    // Relayed datagrams go through `unwrap` first, which drops the server's own packets.
    std::function<bool(const uint8_t* data, size_t size)> is_control;
    // Runs about every 100 ms with the socket (to poll the server connection and send probes); false: the server connection
    // is lost. On a relay that stops all sending, so the peer timeout ends the session; on the direct path nothing changes.
    std::function<bool(Socket&)> tick;
    // Runs once when the thread ends, after BYE (to leave the room and close the connection).
    std::function<void()> close;
};

// The thread that owns the socket: sends the pending INPUT right after each Kick and again every 16 ms until
// the next Kick, polls for datagrams every 1 ms and feeds what it receives into the lockstep state (which wakes
// the frame boundary), and sends BYE on Stop(true).
class Endpoint {
public:
    Endpoint(lockstep::Lockstep& state, std::unique_ptr<Socket> socket, const Address& peer, uint32_t session);
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;
    ~Endpoint();
    void SetAccept(std::vector<uint8_t> accept) { accept_ = std::move(accept); }  // before Start
    void SetDropEvery(unsigned n) { drop_every_ = n; }  // before Start; tests: drops every nth datagram sent
    void SetTransport(Transport transport) { transport_ = std::move(transport); relay_ = transport_.relay; relayed_.store(relay_); }  // before Start
    void Start();
    void Kick() { kick_.store(true); }  // a new local frame is ready: send once now (within about 1 ms)
    void Stop(bool bye);
    uint64_t Sent() const { return sent_.load(); }
    uint64_t Dropped() const { return dropped_.load(); }
    uint64_t Received() const { return received_.load(); }
    // The datagrams go through the server's relay (decided before Start, or when the peer reached us only through it). Display only.
    bool Relayed() const { return relayed_.load(std::memory_order_relaxed); }
private:
    void Run();
    void Handle(const uint8_t* data, size_t size, const Address& from);
    void Send(const std::vector<uint8_t>& bytes);
    bool Transmit(const uint8_t* data, size_t size);  // straight to the peer, or wrapped to the relay
    lockstep::Lockstep& state_;
    std::unique_ptr<Socket> socket_;
    Address peer_;
    uint32_t session_;
    std::vector<uint8_t> accept_;
    unsigned drop_every_ = 0;
    std::atomic<bool> stop_{false}, bye_{false}, kick_{false};
    std::atomic<uint64_t> sent_{0}, dropped_{0}, received_{0};
    std::atomic<bool> relayed_{false};  // relay_, readable from other threads
    uint64_t datagrams_ = 0;  // the network thread's count, for SetDropEvery
    Transport transport_;
    bool relay_ = false, server_lost_ = false;  // the network thread's (relay_ is set before Start)
    std::vector<uint8_t> wrapped_;
    std::thread thread_;
};
}  // namespace openshao::netplay::udp
