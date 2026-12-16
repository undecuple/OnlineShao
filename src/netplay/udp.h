#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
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
};
struct HostOffer { uint32_t session = 0, seed = 0; uint8_t delay = 2; std::string saves; };
// Waits up to `wait` for a HELLO on `port`. A HELLO whose keys differ gets a REJECT naming them, and fails.
bool HostHandshake(uint16_t port, const HostOffer& offer, const lockstep::Keys& keys, std::chrono::milliseconds wait,
                   Link& out, std::string& error);
// Sends HELLO every 250 ms for up to `wait` until the host answers.
bool GuestHandshake(const std::string& host, uint16_t port, const lockstep::Hello& hello, std::chrono::milliseconds wait,
                    Link& out, std::string& error);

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
    void Start();
    void Kick() { kick_.store(true); }  // a new local frame is ready: send once now (within about 1 ms)
    void Stop(bool bye);
    uint64_t Sent() const { return sent_.load(); }
    uint64_t Dropped() const { return dropped_.load(); }
    uint64_t Received() const { return received_.load(); }
private:
    void Run();
    void Handle(const uint8_t* data, size_t size, const Address& from);
    void Send(const std::vector<uint8_t>& bytes);
    lockstep::Lockstep& state_;
    std::unique_ptr<Socket> socket_;
    Address peer_;
    uint32_t session_;
    std::vector<uint8_t> accept_;
    unsigned drop_every_ = 0;
    std::atomic<bool> stop_{false}, bye_{false}, kick_{false};
    std::atomic<uint64_t> sent_{0}, dropped_{0}, received_{0};
    uint64_t datagrams_ = 0;  // the network thread's count, for SetDropEvery
    std::thread thread_;
};
}  // namespace openshao::netplay::udp
