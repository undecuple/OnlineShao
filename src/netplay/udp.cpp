#include "netplay/udp.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace openshao::netplay::udp {
namespace {
#ifdef _WIN32
using Native = SOCKET;
using SockLen = int;
constexpr Native kInvalid = INVALID_SOCKET;
void CloseNative(Native s) { ::closesocket(s); }
std::string Reason() { return "error " + std::to_string(::WSAGetLastError()); }
#else
using Native = int;
using SockLen = socklen_t;
constexpr Native kInvalid = -1;
void CloseNative(Native s) { ::close(s); }
std::string Reason() { return std::strerror(errno); }
#endif
void Startup() {
#ifdef _WIN32
    static const bool started = [] { WSADATA data; return ::WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
    (void)started;
#endif
}
sockaddr_in ToSockaddr(const Address& address) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = address.ip;
    sin.sin_port = htons(address.port);
    return sin;
}
}  // namespace

std::string Address::ToString() const {
    const auto* b = reinterpret_cast<const uint8_t*>(&ip);  // s_addr holds the octets in order
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u:%u", unsigned(b[0]), unsigned(b[1]), unsigned(b[2]), unsigned(b[3]), unsigned(port));
    return text;
}

bool Resolve(const std::string& host, uint16_t port, Address& out, std::string& error) {
    Startup();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || !result || !result->ai_addr) {
        if (result) ::freeaddrinfo(result);
        error = "cannot resolve the address \"" + host + "\"";
        return false;
    }
    out.ip = reinterpret_cast<const sockaddr_in*>(result->ai_addr)->sin_addr.s_addr;
    out.port = port;
    ::freeaddrinfo(result);
    return true;
}

Socket::~Socket() { Close(); }
void Socket::Close() {
    if (handle_ == -1) return;
    CloseNative(Native(handle_));
    handle_ = -1;
}
bool Socket::Bind(uint16_t port, std::string& error) {
    Startup();
    Close();
    const Native s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalid) { error = "cannot create a UDP socket: " + Reason(); return false; }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(port);
    if (::bind(s, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        error = "cannot bind UDP port " + std::to_string(port) + ": " + Reason();
        CloseNative(s);
        return false;
    }
    sockaddr_in bound{};
    SockLen length = sizeof(bound);
    port_ = ::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &length) == 0 ? ntohs(bound.sin_port) : port;
    handle_ = std::intptr_t(s);
    return true;
}
bool Socket::Send(const Address& to, const uint8_t* data, size_t size) {
    if (handle_ == -1) return false;
    const sockaddr_in sin = ToSockaddr(to);
    const auto sent = ::sendto(Native(handle_), reinterpret_cast<const char*>(data), int(size), 0,
                               reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
    return sent == int(size);
}
int Socket::Receive(uint8_t* buffer, size_t capacity, Address& from, int timeout_ms) {
    if (handle_ == -1) return 0;
#ifdef _WIN32
    WSAPOLLFD wait{};
    wait.fd = Native(handle_);
    wait.events = POLLRDNORM;
    const int ready = ::WSAPoll(&wait, 1, timeout_ms);
#else
    pollfd wait{};
    wait.fd = Native(handle_);
    wait.events = POLLIN;
    const int ready = ::poll(&wait, 1, timeout_ms);
#endif
    if (ready <= 0) return 0;
    sockaddr_in sin{};
    SockLen length = sizeof(sin);
    // An error here is, on Windows, the ICMP answer to an earlier send (WSAECONNRESET): nothing to read.
    const auto n = ::recvfrom(Native(handle_), reinterpret_cast<char*>(buffer), int(capacity), 0,
                              reinterpret_cast<sockaddr*>(&sin), &length);
    if (n <= 0) return 0;
    from.ip = sin.sin_addr.s_addr;
    from.port = ntohs(sin.sin_port);
    return int(n);
}

namespace {
using Clock = std::chrono::steady_clock;
bool SendBytes(Socket& socket, const Address& to, const std::vector<uint8_t>& bytes) {
    return socket.Send(to, bytes.data(), bytes.size());
}
}  // namespace

Reply HostAnswer(const uint8_t* data, size_t size, const HostOffer& offer, const lockstep::Keys& keys,
                 std::vector<uint8_t>& reply, Link& out, std::string& error) {
    lockstep::Packet packet;
    if (!lockstep::Parse(data, size, offer.session, packet) || packet.type != lockstep::Type::Hello) return Reply::Ignored;
    if (packet.hello.stage != lockstep::kStageBoot) return Reply::Ignored;  // the launcher's check of a launcher match, not this handshake
    auto reason = lockstep::ProtocolRefusal(packet.hello);
    if (reason.empty()) reason = lockstep::ModsRefusal(packet.hello);
    if (reason.empty()) reason = lockstep::RosterRefusal(keys, packet.hello);
    if (reason.empty() && offer.allow_differences) {
        const auto fields = lockstep::DifferingFields(keys, packet.hello);
        if (!fields.empty() && fields != offer.approved_fields) reason = "the differences changed after both players agreed";
    }
    if (reason.empty() && !offer.allow_differences) reason = lockstep::Compatibility(keys, packet.hello);
    if (!reason.empty()) {
        reply = lockstep::EncodeReject({reason});
        error = "the joining player cannot play with this game: " + reason;
        return Reply::Rejected;
    }
    lockstep::Accept accept;
    accept.session = offer.session;
    accept.seed = offer.seed;
    accept.delay = offer.delay;
    accept.saves = offer.saves;
    accept.rules = offer.rules;
    out.accept = lockstep::EncodeAccept(accept);
    reply = out.accept;
    out.session = offer.session;
    out.seed = offer.seed;
    out.delay = offer.delay;
    out.peer_saves = packet.hello.saves;
    if (offer.allow_differences) out.differences = lockstep::DifferingFields(keys, packet.hello);
    return Reply::Accepted;
}

Reply GuestRead(const uint8_t* data, size_t size, Link& out, std::string& error) {
    lockstep::Packet packet;
    if (!lockstep::Parse(data, size, 0, packet)) return Reply::Ignored;
    if (packet.type == lockstep::Type::Reject) {
        error = "the host refused this game: " + packet.reject.reason;
        return Reply::Rejected;
    }
    if (packet.type != lockstep::Type::Accept) return Reply::Ignored;
    out.session = packet.accept.session;
    out.seed = packet.accept.seed;
    out.delay = packet.accept.delay;
    out.peer_saves = packet.accept.saves;
    out.rules = packet.accept.rules;
    return Reply::Accepted;
}

bool HostHandshake(uint16_t port, const HostOffer& offer, const lockstep::Keys& keys, std::chrono::milliseconds wait,
                   Link& out, std::string& error) {
    auto socket = std::make_unique<Socket>();
    if (!socket->Bind(port, error)) return false;
    const auto deadline = Clock::now() + wait;
    std::vector<uint8_t> buffer(2048);
    while (Clock::now() < deadline) {
        Address from;
        const int n = socket->Receive(buffer.data(), buffer.size(), from, 100);
        if (n <= 0) continue;
        std::vector<uint8_t> reply;
        const auto answer = HostAnswer(buffer.data(), size_t(n), offer, keys, reply, out, error);
        if (answer == Reply::Ignored) continue;
        SendBytes(*socket, from, reply);
        if (answer == Reply::Rejected) return false;
        out.peer = from;
        out.socket = std::move(socket);
        return true;
    }
    error = "no player joined within " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(wait).count()) + " seconds";
    return false;
}

bool GuestHandshake(const std::string& host, uint16_t port, const lockstep::Hello& hello, std::chrono::milliseconds wait,
                    Link& out, std::string& error) {
    Address peer;
    if (!Resolve(host, port, peer, error)) return false;
    auto socket = std::make_unique<Socket>();
    if (!socket->Bind(0, error)) return false;
    const auto hello_bytes = lockstep::EncodeHello(hello);
    const auto deadline = Clock::now() + wait;
    std::vector<uint8_t> buffer(2048);
    while (Clock::now() < deadline) {
        SendBytes(*socket, peer, hello_bytes);
        const auto slice = Clock::now() + std::chrono::milliseconds(250);
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(slice - Clock::now()).count();
            if (left <= 0) break;
            Address from;
            const int n = socket->Receive(buffer.data(), buffer.size(), from, int(left));
            if (n <= 0 || !(from == peer)) continue;
            const auto answer = GuestRead(buffer.data(), size_t(n), out, error);
            if (answer == Reply::Ignored) continue;
            if (answer == Reply::Rejected) return false;
            out.peer = peer;
            out.socket = std::move(socket);
            return true;
        }
    }
    error = "the host at " + peer.ToString() + " did not answer within " +
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(wait).count()) + " seconds";
    return false;
}

Endpoint::Endpoint(lockstep::Lockstep& state, std::unique_ptr<Socket> socket, const Address& peer, uint32_t session)
    : state_(state), socket_(std::move(socket)), peer_(peer), session_(session) {}
Endpoint::~Endpoint() { Stop(false); }

void Endpoint::Start() {
    if (!thread_.joinable()) thread_ = std::thread([this] { Run(); });
}
void Endpoint::Stop(bool bye) {
    if (!thread_.joinable()) return;
    bye_.store(bye);
    stop_.store(true);
    thread_.join();
}
void Endpoint::Send(const std::vector<uint8_t>& bytes) {
    if (drop_every_ && ++datagrams_ % drop_every_ == 0) { ++dropped_; return; }
    if (Transmit(bytes.data(), bytes.size())) ++sent_;
}
bool Endpoint::Transmit(const uint8_t* data, size_t size) {
    if (!relay_) return socket_->Send(peer_, data, size);
    if (server_lost_ || !transport_.wrap) return false;
    wrapped_.resize(size + 64);
    const size_t n = transport_.wrap(data, size, wrapped_.data(), wrapped_.size());
    return n && socket_->Send(transport_.via, wrapped_.data(), n);
}
void Endpoint::Handle(const uint8_t* data, size_t size, const Address& from) {
    const uint8_t* payload = data;
    size_t payload_size = size;
    bool wrapped = false;
    if (from == peer_ && !relay_) {
        if (transport_.is_control && transport_.is_control(data, size)) return;  // a punch of the peer
    } else if (transport_.unwrap && from == transport_.via) {
        // A relay datagram is itself a control-looking packet: unwrap first; the server's other packets (probe replies)
        // do not unwrap and are dropped.
        if (!transport_.unwrap(from, data, size, payload, payload_size)) return;
        wrapped = true;
    } else {
        return;
    }
    lockstep::Packet packet;
    if (!lockstep::Parse(payload, payload_size, session_, packet)) return;
    // The guest reached us only through the relay (our ACCEPT did not get through on the direct path): answer the same way.
    if (wrapped && !relay_ && packet.type == lockstep::Type::Hello && !accept_.empty()) { relay_ = true; relayed_.store(true); }
    state_.Heard();
    switch (packet.type) {
    case lockstep::Type::Input: ++received_; state_.Receive(packet.input); break;
    case lockstep::Type::Bye: state_.Close(); break;
    case lockstep::Type::Hello: if (!accept_.empty()) Send(accept_); break;  // our ACCEPT was lost: answer again
    default: break;
    }
}
void Endpoint::Run() {
    constexpr auto kResend = std::chrono::milliseconds(16);  // about one frame
    std::vector<uint8_t> buffer(2048);
    auto next = Clock::now();
    auto next_tick = next + std::chrono::milliseconds(100);
    while (!stop_.load()) {
        Address from;
        int n = socket_->Receive(buffer.data(), buffer.size(), from, 1);
        while (n > 0) {
            Handle(buffer.data(), size_t(n), from);
            n = socket_->Receive(buffer.data(), buffer.size(), from, 0);
        }
        const auto now = Clock::now();
        if (transport_.tick && now >= next_tick) {
            next_tick = now + std::chrono::milliseconds(100);
            if (!transport_.tick(*socket_)) server_lost_ = true;
        }
        // A new local frame is sent at once. Otherwise the pending INPUT goes out again only when kResend has passed
        // since the last send: while the frame boundary waits for the peer that is the resend of the frames it has not
        // acked, and when nothing is pending it is the keep-alive, so nothing is sent more often than that.
        if (kick_.exchange(false) || now >= next) {
            Send(lockstep::EncodeInput(state_.MakeInput(session_)));
            next = now + kResend;
        }
    }
    if (bye_.load())
        for (int i = 0; i < 3; ++i) {
            const auto bytes = lockstep::EncodeBye({session_});
            Transmit(bytes.data(), bytes.size());  // not counted for drops: the peer should hear it
        }
    if (transport_.close) transport_.close();
}
}  // namespace openshao::netplay::udp
