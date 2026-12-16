#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "core/log.h"
#include "netplay/lockstep.h"
#include "netplay/psnr/psnr.h"
#include "netplay/rendezvous.h"
#include "netplay/udp.h"

// What needs no re-psn server: the options and the environment, and the relay and the direct-to-relay switch against a
// fake server in this process. The fake answers the TCP HELLO with a HELLO_ACK (so psnr_connect gives a real client),
// answers UDP probes, and forwards relay datagrams between the users it has heard a probe from.
using namespace openshao::netplay;
using namespace std::chrono_literals;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
namespace logx {
void Write(Level, const char*, ...) {}
void Flush() {}
}

namespace {
using Clock = std::chrono::steady_clock;
#ifdef _WIN32
using Sock = SOCKET;
const Sock kBad = INVALID_SOCKET;
void CloseSock(Sock s) { ::closesocket(s); }
#else
using Sock = int;
const Sock kBad = -1;
void CloseSock(Sock s) { ::close(s); }
#endif

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");  // an empty value removes the variable
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}
void ClearEnv() {
    for (const char* name : {"PSNR_SERVER", "PSNR_TITLE", "PSNR_ROOM", "PSNR_NAME"}) SetEnv(name, nullptr);
}

bool Readable(Sock s, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD wait{};
    wait.fd = s;
    wait.events = POLLRDNORM;
    return ::WSAPoll(&wait, 1, timeout_ms) > 0;
#else
    pollfd wait{};
    wait.fd = s;
    wait.events = POLLIN;
    return ::poll(&wait, 1, timeout_ms) > 0;
#endif
}
bool ReadAll(Sock s, uint8_t* out, size_t size) {
    while (size) {
        const auto n = ::recv(s, reinterpret_cast<char*>(out), int(size), 0);
        if (n <= 0) return false;
        out += n;
        size -= size_t(n);
    }
    return true;
}

// A re-psn server's side of what a client needs: HELLO_ACK over TCP, PROBE_REPLY and RELAY over UDP on the same port number.
class FakeServer {
public:
    ~FakeServer() {
        stop_.store(true);
        if (tcp_.joinable()) tcp_.join();
        if (udp_.joinable()) udp_.join();
        for (const Sock c : clients_) CloseSock(c);
        if (listener_ != kBad) CloseSock(listener_);
    }
    bool Start(std::string& error) {
        std::string ignored;
        udp::Address unused;
        udp::Resolve("127.0.0.1", 0, unused, ignored);  // starts Winsock
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ == kBad) { error = "tcp socket"; return false; }
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sin.sin_port = 0;
        if (::bind(listener_, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0 || ::listen(listener_, 8) != 0) { error = "tcp bind"; return false; }
#ifdef _WIN32
        int length = int(sizeof(sin));
#else
        socklen_t length = sizeof(sin);
#endif
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&sin), &length) != 0) { error = "tcp port"; return false; }
        port_ = ntohs(sin.sin_port);
        if (!datagrams_.Bind(port_, error)) return false;  // the UDP port is the TCP port, as the client assumes
        udp::Resolve("127.0.0.1", port_, address_, error);
        tcp_ = std::thread([this] { Accept(); });
        udp_ = std::thread([this] { Datagrams(); });
        return true;
    }
    uint16_t Port() const { return port_; }
    const udp::Address& Address() const { return address_; }
    unsigned Relayed() const { return relayed_.load(); }
    // A relay datagram to `to` that claims to come from `from`.
    void Inject(uint32_t to, uint32_t from, const std::vector<uint8_t>& payload) {
        udp::Address target;
        {
            std::lock_guard guard(lock_);
            const auto found = endpoints_.find(to);
            if (found == endpoints_.end()) return;
            target = found->second;
        }
        std::vector<uint8_t> bytes = Delivery(from, payload.data(), payload.size());
        datagrams_.Send(target, bytes.data(), bytes.size());
    }
private:
    static std::vector<uint8_t> Delivery(uint32_t from, const uint8_t* payload, size_t size) {
        std::vector<uint8_t> bytes(9 + size);
        std::memcpy(bytes.data(), "PSNR", 4);
        bytes[4] = 0x03;
        psnr_put32(bytes.data() + 5, from);
        if (size) std::memcpy(bytes.data() + 9, payload, size);
        return bytes;
    }
    void Accept() {
        while (!stop_.load()) {
            if (!Readable(listener_, 50)) continue;
            const Sock c = ::accept(listener_, nullptr, nullptr);
            if (c == kBad) continue;
            clients_.push_back(c);
            uint8_t header[3];
            if (!ReadAll(c, header, 3)) continue;
            std::vector<uint8_t> hello(psnr_get16(header + 1));
            if (hello.size() < 4 || !ReadAll(c, hello.data(), hello.size())) continue;
            const uint32_t user = 11 * uint32_t(clients_.size());
            uint8_t reply[20] = {0x81, 0, 17};
            std::memcpy(reply + 3, hello.data(), 4);  // the request id
            psnr_put32(reply + 7, user);
            reply[11] = 127;
            reply[14] = 1;                            // 127.0.0.1
            psnr_put32(reply + 15, 0xAB000000u + user);
            reply[19] = 1;                            // flag bit 0: the server relays
            ::send(c, reinterpret_cast<const char*>(reply), int(sizeof(reply)), 0);
        }
    }
    void Datagrams() {
        std::vector<uint8_t> buffer(2048);
        while (!stop_.load()) {
            udp::Address from;
            const int n = datagrams_.Receive(buffer.data(), buffer.size(), from, 50);
            if (n < 17 || std::memcmp(buffer.data(), "PSNR", 4) != 0) continue;
            if (buffer[4] == 0x01) {  // PROBE: learn the endpoint, answer with it
                {
                    std::lock_guard guard(lock_);
                    endpoints_[psnr_get32(buffer.data() + 5)] = from;
                }
                uint8_t reply[11];
                std::memcpy(reply, "PSNR", 4);
                reply[4] = 0x81;
                std::memcpy(reply + 5, &from.ip, 4);
                psnr_put16(reply + 9, from.port);
                datagrams_.Send(from, reply, sizeof(reply));
            } else if (buffer[4] == 0x03) {  // RELAY: "PSNR" 03 from token to payload; forwarded as "PSNR" 03 from payload
                const uint32_t sender = psnr_get32(buffer.data() + 5), to = psnr_get32(buffer.data() + 13);
                udp::Address target;
                {
                    std::lock_guard guard(lock_);
                    const auto found = endpoints_.find(to);
                    if (found == endpoints_.end()) continue;
                    target = found->second;
                }
                const auto bytes = Delivery(sender, buffer.data() + 17, size_t(n) - 17);
                if (datagrams_.Send(target, bytes.data(), bytes.size())) ++relayed_;
            }
        }
    }
    Sock listener_ = kBad;
    uint16_t port_ = 0;
    udp::Socket datagrams_;
    udp::Address address_;
    std::vector<Sock> clients_;
    std::mutex lock_;
    std::map<uint32_t, udp::Address> endpoints_;
    std::atomic<bool> stop_{false};
    std::atomic<unsigned> relayed_{0};
    std::thread tcp_, udp_;
};

psnr_client* Connect(const FakeServer& server, const char* name, uint16_t p2p_port, uint32_t& user) {
    uint8_t ip[4];
    return psnr_connect_timeout("127.0.0.1", server.Port(), "SHAO00001_00", name, p2p_port, &user, ip, 5000);
}
// Sends probes from `socket` until the server answers, so it knows the socket's endpoint.
bool Probe(const psnr_client* client, udp::Socket& socket, const udp::Address& server) {
    uint8_t packet[PSNR_UDP_PROBE_LEN];
    psnr_probe_packet(client, packet);
    std::vector<uint8_t> buffer(2048);
    for (int attempt = 0; attempt < 20; ++attempt) {
        socket.Send(server, packet, sizeof(packet));
        udp::Address from;
        const int n = socket.Receive(buffer.data(), buffer.size(), from, 100);
        uint8_t ip[4];
        uint16_t port = 0;
        if (n > 0 && psnr_probe_reply(buffer.data(), size_t(n), ip, &port)) return true;
    }
    return false;
}
udp::Address Local(uint16_t port) {
    udp::Address a;
    std::string error;
    udp::Resolve("127.0.0.1", port, a, error);
    return a;
}

void Options() {
    ClearEnv();
    rendezvous::Config c;
    std::string error;
    Check(rendezvous::Resolve("", 0, true, false, c, error) && !c.enabled, "no server anywhere: not enabled, no error");
    Check(rendezvous::Resolve("example.org:4000", 0, true, false, c, error) && c.enabled && c.host == "example.org" && c.port == 4000 &&
          c.title == "SHAO00001_00" && c.name == "player1" && c.room == 0 && !c.relay_only, "a server argument and the defaults for a host");
    Check(rendezvous::Resolve("example.org", 0, true, false, c, error) && c.port == PSNR_DEFAULT_PORT, "no port: the client's default");
    Check(rendezvous::Resolve("127.0.0.1:5", 77, false, true, c, error) && c.room == 77 && c.name == "player2" && c.relay_only, "a guest: room, name, relay");
    Check(!rendezvous::Resolve("127.0.0.1:5", 0, false, false, c, error) && !error.empty(), "a guest needs a room");
    Check(!rendezvous::Resolve("bad host", 0, true, false, c, error), "an invalid server argument");
    Check(!rendezvous::Resolve("x.test:0", 0, true, false, c, error), "port 0 is invalid");

    SetEnv("PSNR_SERVER", "Env.Test:36200");
    SetEnv("PSNR_TITLE", "NPWR00860_00");
    SetEnv("PSNR_ROOM", "1234");
    SetEnv("PSNR_NAME", "alice");
    Check(rendezvous::Resolve("", 0, false, false, c, error) && c.enabled && c.host == "env.test" && c.port == 36200 &&
          c.title == "NPWR00860_00" && c.room == 1234 && c.name == "alice", "the environment fills in server, title, room and name");
    Check(rendezvous::Resolve("other.test:1", 5, false, false, c, error) && c.host == "other.test" && c.port == 1 && c.room == 5,
          "the arguments win over the environment");
    Check(rendezvous::Resolve("", 0, true, false, c, error) && c.room == 0, "a host does not take PSNR_ROOM");
    SetEnv("PSNR_TITLE", "nope");
    Check(!rendezvous::Resolve("", 0, true, false, c, error), "an invalid PSNR_TITLE");
    SetEnv("PSNR_TITLE", nullptr);
    SetEnv("PSNR_NAME", "9lives");
    Check(!rendezvous::Resolve("", 0, true, false, c, error), "an invalid PSNR_NAME");
    SetEnv("PSNR_NAME", nullptr);
    SetEnv("PSNR_ROOM", "0123");
    Check(!rendezvous::Resolve("", 0, false, false, c, error), "an invalid PSNR_ROOM");
    SetEnv("PSNR_SERVER", "[::1]:5");
    Check(!rendezvous::Resolve("", 0, true, false, c, error), "an invalid PSNR_SERVER");
    ClearEnv();
}

void RelayRoundTrip(FakeServer& server, psnr_client* a, psnr_client* b, uint32_t ua, uint32_t ub) {
    std::string error;
    udp::Socket sa, sb;
    Check(sa.Bind(0, error) && sb.Bind(0, error), "bind");
    Check(Probe(a, sa, server.Address()) && Probe(b, sb, server.Address()), "probes are answered");
    rendezvous::Peer peer_of_a, peer_of_b;
    peer_of_a.user = ub;
    peer_of_b.user = ua;
    const auto to_b = rendezvous::RelayTransport(a, &peer_of_a, server.Address());
    const auto from_a = rendezvous::RelayTransport(b, &peer_of_b, server.Address());
    const auto payload = lockstep::EncodeBye({0x1234});
    uint8_t wrapped[256];
    const size_t size = to_b.wrap(payload.data(), payload.size(), wrapped, sizeof(wrapped));
    Check(size == 17 + payload.size(), "a wrapped datagram is the payload and a 17 byte header");
    Check(sa.Send(server.Address(), wrapped, size), "send to the server");
    std::vector<uint8_t> buffer(2048);
    udp::Address from;
    int n = sb.Receive(buffer.data(), buffer.size(), from, 2000);
    const uint8_t* got = nullptr;
    size_t got_size = 0;
    Check(n > 0 && from == server.Address(), "the datagram comes from the server");
    Check(n > 0 && from_a.unwrap(from, buffer.data(), size_t(n), got, got_size) && got_size == payload.size() &&
          std::memcmp(got, payload.data(), got_size) == 0, "it unwraps to the sender's payload");
    Check(!from_a.is_control(buffer.data(), 0), "an empty datagram is not a control packet");
    // A third user id is refused.
    server.Inject(ua, 33, payload);
    n = sa.Receive(buffer.data(), buffer.size(), from, 2000);
    Check(n > 0 && !to_b.unwrap(from, buffer.data(), size_t(n), got, got_size), "a datagram of a third user id is rejected");
    // The right id, from somewhere that is not the server.
    uint8_t forged[256];
    const size_t forged_size = to_b.wrap(payload.data(), payload.size(), forged, sizeof(forged));
    udp::Address elsewhere = Local(sa.Port());
    Check(forged_size && !from_a.unwrap(elsewhere, forged, forged_size, got, got_size), "a datagram not from the server does not unwrap");
    // Control packets.
    uint8_t punch[PSNR_UDP_PUNCH_LEN];
    psnr_punch_packet(a, punch);
    Check(from_a.is_control(punch, sizeof(punch)), "a punch packet is a control packet");
    Check(!from_a.is_control(payload.data(), payload.size()), "an OSN1 datagram is not");
}

// Two endpoints whose only path is the relay: INPUT flows both ways through the fake server.
void RelayEndpoints(FakeServer& server, psnr_client* a, psnr_client* b, uint32_t ua, uint32_t ub) {
    std::string error;
    auto sa = std::make_unique<udp::Socket>(), sb = std::make_unique<udp::Socket>();
    Check(sa->Bind(0, error) && sb->Bind(0, error), "bind");
    Check(Probe(a, *sa, server.Address()) && Probe(b, *sb, server.Address()), "probes are answered");
    rendezvous::Peer peer_of_a, peer_of_b;
    peer_of_a.user = ub;
    peer_of_b.user = ua;
    constexpr uint32_t kSession = 0x7E57;
    lockstep::Lockstep state_a(0, 2), state_b(1, 2);
    udp::Endpoint ea(state_a, std::move(sa), server.Address(), kSession), eb(state_b, std::move(sb), server.Address(), kSession);
    ea.SetTransport(rendezvous::RelayTransport(a, &peer_of_a, server.Address()));
    eb.SetTransport(rendezvous::RelayTransport(b, &peer_of_b, server.Address()));
    ea.Start();
    eb.Start();
    const auto deadline = Clock::now() + 5s;
    while (Clock::now() < deadline && (ea.Received() < 3 || eb.Received() < 3)) std::this_thread::sleep_for(10ms);
    Check(ea.Received() >= 3 && eb.Received() >= 3, "INPUT crosses the relay in both directions");
    Check(server.Relayed() > 0, "the server forwarded it");
    ea.Stop(false);
    eb.Stop(false);
}

// A datagram the transport calls control never reaches the lockstep code.
void ControlDropped() {
    std::string error;
    auto socket = std::make_unique<udp::Socket>();
    udp::Socket peer;
    Check(socket->Bind(0, error) && peer.Bind(0, error), "bind");
    const udp::Address to_endpoint = Local(socket->Port()), peer_address = Local(peer.Port());
    constexpr uint32_t kSession = 0xC0DE;
    lockstep::Lockstep state(0, 2), other(1, 2);
    udp::Endpoint endpoint(state, std::move(socket), peer_address, kSession);
    std::atomic<unsigned> seen{0};
    udp::Transport transport;
    transport.is_control = [&seen](const uint8_t*, size_t) { return ++seen == 1; };  // the first datagram only
    endpoint.SetTransport(transport);
    endpoint.Start();
    const auto input = lockstep::EncodeInput(other.MakeInput(kSession));
    peer.Send(to_endpoint, input.data(), input.size());
    const auto first = Clock::now() + 2s;
    while (Clock::now() < first && seen.load() < 1) std::this_thread::sleep_for(5ms);
    std::this_thread::sleep_for(100ms);
    Check(endpoint.Received() == 0, "a datagram called control is not delivered");
    peer.Send(to_endpoint, input.data(), input.size());
    const auto second = Clock::now() + 2s;
    while (Clock::now() < second && endpoint.Received() < 1) std::this_thread::sleep_for(5ms);
    Check(endpoint.Received() == 1, "the next one is");
    endpoint.Stop(false);
}

struct Pair {
    udp::Socket guest, host;
    udp::Link guest_link, host_link;
    rendezvous::Result guest_result = rendezvous::Result::Failed, host_result = rendezvous::Result::Failed;
    bool guest_relayed = false, host_relayed = false;
    std::string guest_error, host_error;
    std::chrono::milliseconds guest_took{0};
};

// The production host and guest loops against each other. Each side is told the other's real endpoint, or `dead_end`
// (a port nobody answers on) when that is given; the relay is the fake server's.
void Handshake(Pair& pair, FakeServer& server, psnr_client* a, psnr_client* b, uint32_t ua, uint32_t ub, const udp::Address* dead_end,
               bool relay_only, std::chrono::milliseconds direct_wait) {
    std::string error;
    Check(pair.guest.Bind(0, error) && pair.host.Bind(0, error), "bind");
    Check(Probe(a, pair.guest, server.Address()) && Probe(b, pair.host, server.Address()), "probes are answered");
    const udp::Address guest_peer = dead_end ? *dead_end : Local(pair.host.Port());
    const udp::Address host_peer = dead_end ? *dead_end : Local(pair.guest.Port());
    rendezvous::Peer host_known;  // what the host's room says about the guest
    host_known.user = ua;
    host_known.endpoint = host_peer;
    rendezvous::Peer guest_sees_host;
    guest_sees_host.user = ub;
    guest_sees_host.endpoint = guest_peer;
    rendezvous::Peer relay_peer_a = guest_sees_host, relay_peer_b = host_known;
    lockstep::Keys keys{{"build", "test"}};
    udp::HostOffer offer;
    offer.session = 0x5E55;
    offer.seed = 99;
    offer.delay = 2;
    lockstep::Hello hello;
    hello.keys = keys;
    hello.digest = lockstep::Digest(keys);
    uint8_t punch[PSNR_UDP_PUNCH_LEN];
    psnr_punch_packet(a, punch);

    rendezvous::HostPlan host_plan;
    host_plan.peer = &host_known;
    host_plan.relay = rendezvous::RelayTransport(b, &relay_peer_b, server.Address());
    host_plan.relay_only = relay_only;
    std::thread host_thread([&] {
        pair.host_result = rendezvous::HostWait(pair.host, host_plan, offer, keys, 8s, pair.host_link, pair.host_relayed, pair.host_error);
    });
    rendezvous::GuestPlan guest_plan;
    guest_plan.peer = guest_sees_host;
    guest_plan.relay = rendezvous::RelayTransport(a, &relay_peer_a, server.Address());
    guest_plan.relay_only = relay_only;
    guest_plan.direct_wait = direct_wait;
    guest_plan.punch.assign(punch, punch + sizeof(punch));
    const auto start = Clock::now();
    pair.guest_result = rendezvous::GuestHello(pair.guest, guest_plan, hello, 6s, pair.guest_link, pair.guest_relayed, pair.guest_error);
    pair.guest_took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    host_thread.join();
}

void DirectAndRelay(FakeServer& server, psnr_client* a, psnr_client* b, uint32_t ua, uint32_t ub) {
    std::string error;
    udp::Socket blackhole;  // nothing answers here: the punch to it goes nowhere
    Check(blackhole.Bind(0, error), "bind");
    {
        Pair p;  // both sides know each other's real endpoint: the direct path works and is taken
        Handshake(p, server, a, b, ua, ub, nullptr, false, 3000ms);
        Check(p.guest_result == rendezvous::Result::Connected && p.host_result == rendezvous::Result::Connected, "the direct handshake completes");
        Check(!p.guest_relayed && !p.host_relayed, "both sides stay on the direct path");
        Check(p.guest_took < 2500ms, "the direct handshake does not wait for the switch");
        Check(p.guest_link.peer == Local(p.host.Port()) && p.host_link.peer == Local(p.guest.Port()), "the peer is then the other socket");
    }
    {  // the direct path is dead: the guest's direct HELLOs go to a port nobody answers on
        Pair p;
        const udp::Address dead_end = Local(blackhole.Port());
        Handshake(p, server, a, b, ua, ub, &dead_end, false, 600ms);
        Check(p.guest_result == rendezvous::Result::Connected && p.host_result == rendezvous::Result::Connected, "the relay completes the handshake");
        Check(p.guest_relayed && p.host_relayed, "both sides end up on the relay");
        Check(p.guest_took >= 550ms, "the guest tried the direct path for the whole wait first");
        Check(p.guest_link.peer == server.Address() && p.host_link.peer == server.Address(), "the peer is then the server");
        Check(p.guest_link.seed == 99 && p.guest_link.session == 0x5E55 && p.guest_link.delay == 2, "the agreed values arrive through the relay");
    }
    {  // --netplay-relay: the direct path is never tried, even though its endpoints are right
        Pair p;
        const unsigned before = server.Relayed();
        Handshake(p, server, a, b, ua, ub, nullptr, true, 10000ms);
        Check(p.guest_result == rendezvous::Result::Connected && p.guest_relayed && p.host_relayed, "relay only: through the relay at once");
        Check(p.guest_took < 3000ms && server.Relayed() > before, "relay only: no wait for the direct path");
    }
}

void NoRelay() {
    std::string error;
    udp::Socket socket, blackhole;
    Check(socket.Bind(0, error) && blackhole.Bind(0, error), "bind");
    rendezvous::GuestPlan plan;
    plan.peer.user = 5;
    plan.peer.endpoint = Local(blackhole.Port());
    plan.direct_wait = 300ms;  // no relay in the plan
    lockstep::Hello hello;
    udp::Link link;
    bool relayed = false;
    const auto start = Clock::now();
    auto result = rendezvous::GuestHello(socket, plan, hello, 5s, link, relayed, error);
    Check(result == rendezvous::Result::NoRelay && !error.empty(), "no direct answer and no relay: NoRelay");
    Check(Clock::now() - start < 2s, "it gives up when the direct wait ends, not at the full wait");
    plan.relay_only = true;
    result = rendezvous::GuestHello(socket, plan, hello, 5s, link, relayed, error);
    Check(result == rendezvous::Result::NoRelay, "relay only without a relay: NoRelay at once");
}
}  // namespace

int main() {
    Options();
    FakeServer server;
    std::string error;
    if (!server.Start(error)) { std::printf("FAIL: fake server: %s\n", error.c_str()); return 1; }
    uint32_t ua = 0, ub = 0;
    psnr_client* a = Connect(server, "alice", 1, ua);
    psnr_client* b = Connect(server, "bobby", 2, ub);
    Check(a && b && ua && ub && ua != ub, "the clients connect to the fake server");
    if (a && b) {
        Check(psnr_relay_available(a) && psnr_relay_available(b), "the fake server offers the relay");
        RelayRoundTrip(server, a, b, ua, ub);
        RelayEndpoints(server, a, b, ua, ub);
        DirectAndRelay(server, a, b, ua, ub);
    }
    ControlDropped();
    NoRelay();
    psnr_close(a);
    psnr_close(b);
    if (failures) std::printf("%u check(s) failed\n", failures);
    else std::printf("ok\n");
    return failures ? 1 : 0;
}
