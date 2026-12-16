#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "netplay/rendezvous.h"
#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <utility>
#include "core/log.h"

namespace openshao::netplay::rendezvous {
namespace {
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
constexpr milliseconds kConnectTimeout{10000};  // the TCP connect, HELLO and its ACK together
constexpr milliseconds kProbeWait{5000};        // for the server's answer to the first UDP probe
constexpr milliseconds kRequestWait{5000};      // for the reply to a room request
constexpr milliseconds kHostWait{120000};       // for the guest, as in the direct handshake
constexpr milliseconds kGuestWait{30000};       // for the host's ACCEPT, as in the direct handshake
constexpr milliseconds kProbeEvery{15000};      // the server's mapping must not go idle (psnr.h)
constexpr milliseconds kServiceEvery{100};
constexpr milliseconds kPunchEvery{250};

bool ValidName(const std::string& name) {
    if (name.size() < 3 || name.size() > PSNR_ONLINE_ID_MAX) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!(letter || (i && ((c >= '0' && c <= '9') || c == '_' || c == '-')))) return false;
    }
    return true;
}

// The payload of a datagram from the peer, straight from its endpoint or unwrapped from the relay; false when it is not.
bool PeerPayload(const udp::Address& from, const uint8_t* data, size_t size, const Peer& peer, const udp::Transport& relay,
                 bool relay_only, const uint8_t*& payload, size_t& payload_size, bool& wrapped) {
    if (relay.unwrap && from == relay.via) {
        if (!relay.unwrap(from, data, size, payload, payload_size)) return false;
        wrapped = true;
        return true;
    }
    if (relay_only || !peer.endpoint.ip || from.ip != peer.endpoint.ip) return false;
    payload = data;
    payload_size = size;
    wrapped = false;
    return true;
}
bool SendOn(udp::Socket& socket, const udp::Transport& relay, bool wrapped, const udp::Address& direct, const std::vector<uint8_t>& bytes) {
    if (!wrapped) return socket.Send(direct, bytes.data(), bytes.size());
    if (!relay.wrap) return false;
    std::vector<uint8_t> out(bytes.size() + 64);
    const size_t n = relay.wrap(bytes.data(), bytes.size(), out.data(), out.size());
    return n && socket.Send(relay.via, out.data(), n);
}
}  // namespace

bool Resolve(const std::string& server_arg, uint32_t room_arg, bool host, bool relay_only, Config& out, std::string& error) {
    out = Config{};
    char name_host[PSNR_HOST_MAX + 1] = {};
    uint16_t port = 0;
    const int server = server_arg.empty() ? psnr_env_server(name_host, sizeof(name_host), &port)
                                          : psnr_server_parse(server_arg.c_str(), name_host, sizeof(name_host), &port);
    if (server < 0) {
        error = server_arg.empty() ? "PSNR_SERVER is not HOST[:PORT]" : "--netplay-server is not HOST[:PORT]";
        return false;
    }
    if (server == 0) return true;  // no server: the direct path
    out.enabled = true;
    out.host = name_host;
    out.port = port;
    out.relay_only = relay_only;
    char title[PSNR_TITLE_ID_LEN + 1] = {};
    const int found_title = psnr_env_title(title);
    if (found_title < 0) { error = "PSNR_TITLE is not a title ID such as NPWR00860_00"; return false; }
    out.title = found_title == 1 ? title : kProvisionalTitle;
    const char* named = std::getenv("PSNR_NAME");
    out.name = named && *named ? named : host ? "player1" : "player2";
    if (!ValidName(out.name)) { error = "PSNR_NAME must be 3 to 16 of A-Z a-z 0-9 _ -, starting with a letter"; return false; }
    if (!host) {
        out.room = room_arg;
        if (!out.room) {
            const int found_room = psnr_env_room(&out.room);
            if (found_room < 0) { error = "PSNR_ROOM is not a room number"; return false; }
        }
        if (!out.room) { error = "no room to join: give --netplay-room ROOM or set PSNR_ROOM"; return false; }
    }
    return true;
}

udp::Transport RelayTransport(const psnr_client* client, const Peer* peer, const udp::Address& via) {
    udp::Transport transport;
    transport.relay = true;
    transport.via = via;
    transport.wrap = [client, peer](const uint8_t* payload, size_t size, uint8_t* out, size_t capacity) {
        return psnr_relay_wrap(client, peer->user, payload, size, out, capacity);
    };
    transport.unwrap = [client, peer](const udp::Address& from, const uint8_t* data, size_t size, const uint8_t*& payload, size_t& payload_size) {
        uint8_t ip[4];
        std::memcpy(ip, &from.ip, 4);  // s_addr holds the octets in order
        uint32_t sender = 0;
        if (!psnr_relay_unwrap_from(client, ip, from.port, data, size, &sender, &payload, &payload_size)) return false;
        return peer->user && sender == peer->user;
    };
    transport.is_control = [](const uint8_t* data, size_t size) { return psnr_is_control(data, size) != 0; };
    return transport;
}

Result HostWait(udp::Socket& socket, const HostPlan& plan, const udp::HostOffer& offer, const lockstep::Keys& keys,
                milliseconds wait, udp::Link& out, bool& relayed, std::string& error) {
    const auto deadline = Clock::now() + wait;
    auto next_service = Clock::now(), next_punch = next_service;
    std::vector<uint8_t> buffer(2048);
    while (Clock::now() < deadline) {
        const auto now = Clock::now();
        if (plan.service && now >= next_service) {
            next_service = now + kServiceEvery;
            if (!plan.service()) { error = "the connection to the re-psn server was lost"; return Result::Failed; }
        }
        const Peer& peer = *plan.peer;
        if (peer.user && !plan.relay_only && peer.endpoint.ip && !plan.punch.empty() && now >= next_punch) {
            next_punch = now + kPunchEvery;
            socket.Send(peer.endpoint, plan.punch.data(), plan.punch.size());
        }
        udp::Address from;
        const int n = socket.Receive(buffer.data(), buffer.size(), from, 50);
        if (n <= 0 || !peer.user) continue;
        const uint8_t* payload = nullptr;
        size_t payload_size = 0;
        bool wrapped = false;
        if (!PeerPayload(from, buffer.data(), size_t(n), peer, plan.relay, plan.relay_only, payload, payload_size, wrapped)) continue;
        std::vector<uint8_t> reply;
        const auto answer = udp::HostAnswer(payload, payload_size, offer, keys, reply, out, error);
        if (answer == udp::Reply::Ignored) continue;
        SendOn(socket, plan.relay, wrapped, from, reply);  // the way the HELLO came
        if (answer == udp::Reply::Rejected) return Result::Failed;
        out.peer = wrapped ? plan.relay.via : from;
        relayed = wrapped;
        return Result::Connected;
    }
    error = "no player joined within " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(wait).count()) + " seconds";
    return Result::Failed;
}

Result GuestHello(udp::Socket& socket, const GuestPlan& plan, const lockstep::Hello& hello, milliseconds wait,
                  udp::Link& out, bool& relayed, std::string& error) {
    const bool have_relay = plan.relay.wrap && plan.relay.unwrap;
    if (plan.relay_only && !have_relay) { error = "the re-psn server offers no relay"; return Result::NoRelay; }
    const auto hello_bytes = lockstep::EncodeHello(hello);
    const auto start = Clock::now(), deadline = start + wait;
    auto next_service = start;
    std::vector<uint8_t> buffer(2048);
    while (Clock::now() < deadline) {
        const bool use_relay = plan.relay_only || Clock::now() - start >= plan.direct_wait;
        if (use_relay && !have_relay) {
            error = "no direct connection to the host, and the re-psn server offers no relay";
            return Result::NoRelay;
        }
        if (use_relay) SendOn(socket, plan.relay, true, udp::Address{}, hello_bytes);
        else if (plan.peer.endpoint.ip) {
            if (!plan.punch.empty()) socket.Send(plan.peer.endpoint, plan.punch.data(), plan.punch.size());
            SendOn(socket, plan.relay, false, plan.peer.endpoint, hello_bytes);
        }
        const auto slice = Clock::now() + kPunchEvery;
        for (;;) {
            const auto now = Clock::now();
            if (now >= slice) break;
            if (plan.service && now >= next_service) {
                next_service = now + kServiceEvery;
                if (!plan.service()) { error = "the connection to the re-psn server was lost"; return Result::Failed; }
            }
            const long long left = std::chrono::duration_cast<milliseconds>(slice - now).count();
            udp::Address from;
            const int n = socket.Receive(buffer.data(), buffer.size(), from, int(std::min<long long>(left, 50)));
            if (n <= 0) continue;
            const uint8_t* payload = nullptr;
            size_t payload_size = 0;
            bool wrapped = false;
            if (!PeerPayload(from, buffer.data(), size_t(n), plan.peer, plan.relay, plan.relay_only, payload, payload_size, wrapped)) continue;
            const auto answer = udp::GuestRead(payload, payload_size, out, error);
            if (answer == udp::Reply::Ignored) continue;
            if (answer == udp::Reply::Rejected) return Result::Failed;
            out.peer = wrapped ? plan.relay.via : from;
            relayed = wrapped;
            return Result::Connected;
        }
    }
    error = "the host did not answer within " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(wait).count()) +
        " seconds, direct or through the relay";
    return Result::Failed;
}

Rendezvous::~Rendezvous() { Leave(); }

void Rendezvous::Leave() {
    if (!client_) return;
    if (room_ && !lost_) {
        uint8_t body[8];
        psnr_put64(body, room_);
        psnr_send(client_, PSNR_LEAVE_ROOM, body, sizeof(body));  // no reply awaited: the connection closes next
    }
    psnr_close(client_);
    client_ = nullptr;
}

void Rendezvous::Lost() {
    if (lost_) return;
    lost_ = true;
    if (!in_session_) return;  // Run reports it
    const int reason = psnr_dead_reason(client_);
    if (relayed_) LOGE("netplay: the connection to the re-psn server was lost (reason %d): the relay is gone, ending the session", reason);
    else LOGW("netplay: the connection to the re-psn server was lost (reason %d): the direct session goes on", reason);
}

void Rendezvous::Handle(const psnr_msg& message, Peer* peer) {
    if (!peer) return;  // after the handshake only the connection matters
    if (message.type == PSNR_MEMBER_JOINED && message.len > 8) {
        psnr_member member;
        if (psnr_member_parse(message.data + 8, message.len - 8, &member, nullptr) && member.user_id != user_) {
            peer->user = member.user_id;
            peer->member = member.member_id;
            std::memcpy(&peer->endpoint.ip, member.ip, 4);
            peer->endpoint.port = member.p2p_port;
        }
    } else if (message.type == PSNR_MEMBER_LEFT && message.len >= 12) {
        if (peer->user && psnr_get16(message.data + 8) == peer->member) *peer = Peer{};
    }
}

bool Rendezvous::Pump(Peer* peer) {
    if (!client_ || lost_) return false;
    for (int i = 0; i < 64; ++i) {  // pushes and late replies; a flood cannot hold the thread here
        psnr_msg message{};
        const int r = psnr_poll(client_, &message);
        if (r == 0) return true;
        if (r < 0) { Lost(); return false; }
        Handle(message, peer);
        psnr_msg_free(&message);
    }
    return true;
}

bool Rendezvous::Service(udp::Socket& socket, Peer* peer) {
    if (!Pump(peer)) return false;  // also sends the heartbeat when one is due
    const auto now = Clock::now();
    if (now >= next_probe_) {
        uint8_t packet[PSNR_UDP_PROBE_LEN];
        psnr_probe_packet(client_, packet);
        socket.Send(server_, packet, sizeof(packet));
        next_probe_ = now + kProbeEvery;
    }
    return true;
}

bool Rendezvous::Connect(const Config& config, udp::Socket& socket, Failure& failure, std::string& error) {
    label_ = config.host + ":" + std::to_string(config.port);
    LOGR("netplay: connecting to the re-psn server %s as %s", label_.c_str(), config.name.c_str());
    uint8_t public_ip[4] = {};
    client_ = psnr_connect_timeout(config.host.c_str(), config.port, config.title.c_str(), config.name.c_str(), socket.Port(),
                                   &user_, public_ip, int(kConnectTimeout.count()));
    if (!client_) {
        const int code = psnr_connect_error();
        if (code == PSNR_E_NAME_TAKEN) {
            failure = Failure::Other;
            error = "the name " + config.name + " is already in use on the re-psn server: set PSNR_NAME";
        } else if (code == PSNR_E_PASS) {
            failure = Failure::Server;
            error = "the re-psn server wants a sign-in pass, which OpenShao does not send";
        } else if (code != 0) {
            failure = Failure::Title;
            error = "the re-psn server refused the title " + config.title + " (error " + std::to_string(code) + ")";
        } else {
            failure = Failure::Server;
            error = "cannot reach the re-psn server " + label_;
        }
        return false;
    }
    psnr_report_rtt(client_, 1);  // hosts see who is lagging
    uint8_t ip[4];
    uint16_t port = 0;
    psnr_server_addr(client_, ip, &port);
    std::memcpy(&server_.ip, ip, 4);
    server_.port = port;
    return true;
}

// The server learns this socket's public endpoint from a probe; the other player gets it from the room, so it has to
// come before the room request.
bool Rendezvous::ProbeServer(udp::Socket& socket) {
    uint8_t packet[PSNR_UDP_PROBE_LEN];
    psnr_probe_packet(client_, packet);
    const auto deadline = Clock::now() + kProbeWait;
    std::vector<uint8_t> buffer(2048);
    while (Clock::now() < deadline) {
        socket.Send(server_, packet, sizeof(packet));
        const auto slice = Clock::now() + kPunchEvery;
        while (Clock::now() < slice) {
            udp::Address from;
            const int n = socket.Receive(buffer.data(), buffer.size(), from, 50);
            uint8_t ip[4];
            uint16_t port = 0;
            if (n > 0 && from == server_ && psnr_probe_reply(buffer.data(), size_t(n), ip, &port)) {
                next_probe_ = Clock::now() + kProbeEvery;
                return true;
            }
        }
    }
    return false;
}

bool Rendezvous::EnterRoom(const Config& config, bool host, Failure& failure, std::string& error) {
    uint8_t body[11] = {};
    uint32_t length = 0;
    uint8_t type = 0;
    if (host) {  // max 2 players, flags 0, empty external, internal and member data
        body[0] = 2;
        length = 11;
        type = PSNR_CREATE_ROOM;
    } else {     // room id, empty member data
        psnr_put64(body, config.room);
        length = 10;
        type = PSNR_JOIN_ROOM;
    }
    psnr_msg reply{};
    const int r = psnr_call(client_, type, body, length, &reply, int(kRequestWait.count()));
    failure = Failure::Server;
    if (r < 0) { error = "the connection to the re-psn server was lost"; return false; }
    if (r == 0) { error = "the re-psn server did not answer the room request"; return false; }
    failure = Failure::Room;
    if (reply.type == PSNR_ERROR) {
        const uint32_t code = reply.len >= 4 ? psnr_get32(reply.data) : 0;
        psnr_msg_free(&reply);
        if (!host && code == PSNR_E_NOT_FOUND) error = "room " + std::to_string(config.room) + " was not found";
        else if (!host && code == PSNR_E_ROOM_FULL) error = "room " + std::to_string(config.room) + " is full";
        else if (code == PSNR_E_INCOMPATIBLE) error = "the room needs a different version or mods";
        else error = std::string(host ? "cannot create a room" : "cannot join room " + std::to_string(config.room)) + " (error " + std::to_string(code) + ")";
        return false;
    }
    psnr_room_joined joined;
    if (!psnr_room_joined_parse(&reply, &joined)) {
        psnr_msg_free(&reply);
        failure = Failure::Server;
        error = "the re-psn server sent a room reply that cannot be read";
        return false;
    }
    room_ = joined.room_id;
    if (!host) {
        psnr_cursor members = joined.members;
        psnr_member member;
        while (psnr_member_next(&members, &member)) {
            if (member.user_id == user_) continue;
            peer_.user = member.user_id;
            peer_.member = member.member_id;
            std::memcpy(&peer_.endpoint.ip, member.ip, 4);
            peer_.endpoint.port = member.p2p_port;
            break;
        }
    }
    psnr_msg_free(&reply);
    if (!host && !peer_.user) { error = "room " + std::to_string(config.room) + " has no other player"; return false; }
    return true;
}

bool Rendezvous::Run(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
                     const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error) {
    failure = Failure::Other;
    if (RunSetup(config, host, local_port, offer, keys, hello, link, transport, failure, error)) return true;
    Leave();
    return false;
}

bool Rendezvous::RunSetup(const Config& config, bool host, uint16_t local_port, const udp::HostOffer& offer, const lockstep::Keys& keys,
                          const lockstep::Hello& hello, udp::Link& link, udp::Transport& transport, Failure& failure, std::string& error) {
    auto socket = std::make_unique<udp::Socket>();
    if (!socket->Bind(host ? local_port : 0, error)) return false;
    if (!Connect(config, *socket, failure, error)) return false;
    const bool relay_available = psnr_relay_available(client_) != 0;
    if (config.relay_only && !relay_available) {
        failure = Failure::Relay;
        error = "--netplay-relay: the re-psn server " + label_ + " offers no relay";
        return false;
    }
    if (!ProbeServer(*socket)) {
        failure = Failure::Server;
        error = "the re-psn server " + label_ + " did not answer the UDP probe on port " + std::to_string(server_.port);
        return false;
    }
    if (!EnterRoom(config, host, failure, error)) return false;
    udp::Transport relay;
    if (relay_available) relay = RelayTransport(client_, &peer_, server_);
    relay.via = server_;
    relay.relay = false;
    uint8_t punch[PSNR_UDP_PUNCH_LEN];
    psnr_punch_packet(client_, punch);
    const std::vector<uint8_t> punch_bytes(punch, punch + sizeof(punch));
    const auto service = [this, &socket]() { return Service(*socket, &peer_); };
    Result result;
    bool relayed = false;
    failure = Failure::Other;
    if (host) {
        LOGR("netplay: room %" PRIu64 " on %s: tell the other player", room_, label_.c_str());
        LOGR("netplay: hosting on UDP port %u, waiting up to 120 s for the other player", unsigned(socket->Port()));
        HostPlan plan;
        plan.peer = &peer_;
        plan.relay = relay;
        plan.relay_only = config.relay_only;
        plan.punch = punch_bytes;
        plan.service = service;
        result = HostWait(*socket, plan, offer, keys, kHostWait, link, relayed, error);
    } else {
        LOGR("netplay: joined room %u on %s, retrying for up to 30 s", config.room, label_.c_str());
        GuestPlan plan;
        plan.peer = peer_;
        plan.relay = relay;
        plan.relay_only = config.relay_only;
        plan.punch = punch_bytes;
        plan.service = service;
        result = GuestHello(*socket, plan, hello, kGuestWait, link, relayed, error);
    }
    if (result == Result::NoRelay) { failure = Failure::Relay; return false; }
    if (result != Result::Connected) {
        if (lost_) failure = Failure::Server;
        return false;
    }
    transport = std::move(relay);
    transport.relay = relayed;
    transport.is_control = [](const uint8_t* data, size_t size) { return psnr_is_control(data, size) != 0; };
    transport.tick = [this](udp::Socket& s) { return Service(s, nullptr); };
    transport.close = [this] { Leave(); };
    link.socket = std::move(socket);
    in_session_ = true;
    relayed_ = relayed;
    if (relayed) LOGR("netplay: connected through the re-psn relay");
    else LOGR("netplay: connected direct to %s", link.peer.ToString().c_str());
    return true;
}
}  // namespace openshao::netplay::rendezvous
