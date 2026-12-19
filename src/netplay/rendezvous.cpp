#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "netplay/rendezvous.h"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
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
constexpr milliseconds kLinger{1500};           // after the check is decided, this side keeps answering in case its last message was lost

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

int ParseRoom(const char* text, uint64_t& room) {
    if (!text || !*text) return 0;
    if (*text == '0') return -1;  // also "0" itself
    uint64_t value = 0;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
        const uint64_t digit = uint64_t(*p - '0');
        if (value > (kMaxRoom - digit) / 10) return -1;
        value = value * 10 + digit;
    }
    room = value;
    return 1;
}

bool Resolve(const std::string& server_arg, uint64_t room_arg, bool host, bool relay_only, Config& out, std::string& error) {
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
            const int found_room = ParseRoom(std::getenv("PSNR_ROOM"), out.room);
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
    StopKeepAlive();
    socket_.reset();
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
    rtt_.store(psnr_rtt_ms(client_));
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
        else if (code == PSNR_E_INCOMPATIBLE) error = "the other player has a different OnlineShao build, system (Windows/Linux) or game files";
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
    std::unique_ptr<udp::Socket> socket;
    if (matched_) {  // the launcher's Match did the connection, the probe, the key and the room
        StopKeepAlive();
        socket = std::move(socket_);
        if (!socket || !client_) { failure = Failure::Server; error = "the connection to the re-psn server was closed before the game started"; return false; }
        if (host != matched_host_) { error = "the match was made for the other role"; return false; }
    } else {
        socket = std::make_unique<udp::Socket>();
        if (!socket->Bind(host ? local_port : 0, error)) return false;
        if (!Connect(config, *socket, failure, error)) return false;
        // The room options of the command line send the compatibility key too, so a room only ever holds players of one build.
        const auto key = online::CompatKey(keys);
        const int accepted = psnr_set_compat_key(client_, key.c_str(), int(kRequestWait.count()));
        if (accepted != 0) {
            failure = Failure::Server;
            error = accepted == PSNR_E_BAD_REQUEST ? "the re-psn server " + label_ + " does not support compatibility keys" :
                    "cannot set the compatibility key on the re-psn server " + label_ + " (" + std::to_string(accepted) + ")";
            return false;
        }
    }
    const bool relay_available = psnr_relay_available(client_) != 0;
    if (config.relay_only && !relay_available) {
        failure = Failure::Relay;
        error = "--netplay-relay: the re-psn server " + label_ + " offers no relay";
        return false;
    }
    if (!matched_) {
        if (!ProbeServer(*socket)) {
            failure = Failure::Server;
            error = "the re-psn server " + label_ + " did not answer the UDP probe on port " + std::to_string(server_.port);
            return false;
        }
        if (!EnterRoom(config, host, failure, error)) return false;
    }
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
        LOGR("netplay: joined room %llu on %s, retrying for up to 30 s", (unsigned long long)config.room, label_.c_str());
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

bool Rendezvous::Negotiate(const Config& config, bool host, const lockstep::Keys& keys, const NegotiateHooks& hooks, Negotiation& out) {
    out = Negotiation{};
    if (!matched_ || !socket_ || !client_ || host != matched_host_) {
        out.detail = "the match is not ready for the check";
        return false;
    }
    StopKeepAlive();  // this thread owns the connection and the socket until the check is over
    const bool ok = NegotiateRun(config, host, keys, hooks, out);
    if (socket_ && client_) StartKeepAlive();
    return ok;
}

bool Rendezvous::NegotiateRun(const Config& config, bool host, const lockstep::Keys& keys, const NegotiateHooks& hooks, Negotiation& out) {
    udp::Socket& socket = *socket_;
    udp::Transport relay;
    if (psnr_relay_available(client_) != 0) relay = RelayTransport(client_, &peer_, server_);
    relay.via = server_;
    relay.relay = false;
    const bool have_relay = relay.wrap && relay.unwrap;
    uint8_t punch[PSNR_UDP_PUNCH_LEN];
    psnr_punch_packet(client_, punch);
    const std::vector<uint8_t> punch_bytes(punch, punch + sizeof(punch));
    lockstep::Hello hello;
    hello.keys = keys;
    hello.digest = lockstep::Digest(keys);
    hello.stage = lockstep::kStageCheck;
    const std::vector<uint8_t> hello_bytes = lockstep::EncodeHello(hello);

    const auto start = Clock::now();
    const auto first_deadline = start + (host ? kHostWait : kGuestWait);  // for the other side's first message
    auto next_service = start, next_send = start;
    lockstep::Agreement agreement(start);
    bool known = false, finished = false, reply_known = false, reply_wrapped = false, announced = false;
    udp::Address reply_to;
    std::vector<std::string> fields;
    int peer_choice = 0;  // what the other side said, whether or not we knew the fields yet: 1 agree, -1 decline
    Negotiated final_result = Negotiated::Failed;
    auto linger_until = start;
    bool measuring = false, echoing = false;
    auto probe_start = start;
    timing_ = {};
    const auto elapsed = [&] { return int(std::chrono::duration_cast<milliseconds>(Clock::now() - probe_start).count()); };
    std::vector<uint8_t> buffer(2048);

    // Where a message goes: back the way the last datagram of the peer came; before that (the guest's first HELLOs) direct, with a
    // punch, until kDirectWait has passed, then through the relay, as GuestHello does.
    const auto send = [&](const std::vector<uint8_t>& bytes) {
        if (reply_known) { SendOn(socket, relay, reply_wrapped, reply_to, bytes); return; }
        const bool use_relay = config.relay_only || Clock::now() - start >= kDirectWait;
        if (use_relay) SendOn(socket, relay, true, udp::Address{}, bytes);
        else if (peer_.endpoint.ip) SendOn(socket, relay, false, peer_.endpoint, bytes);
    };
    // The fields are known: show them (once) and take what the other side already said.
    const auto learn = [&](const std::vector<std::string>& found) {
        known = true;
        fields = found;
        out.fields = found;
        if (found.empty()) {
            finished = true;
            final_result = Negotiated::Same;
            linger_until = Clock::now() + kLinger;
            return;
        }
        agreement = lockstep::Agreement(Clock::now());
        if (peer_choice) agreement.Peer(peer_choice > 0);
        if (hooks.differences && !announced) hooks.differences(found);
        announced = true;
    };

    for (;;) {
        const auto now = Clock::now();
        if (hooks.cancelled && hooks.cancelled()) {
            if (known && reply_known && !fields.empty()) for (int i = 0; i < 3; ++i) send(lockstep::EncodeDecline());
            out.result = Negotiated::Cancelled;
            out.detail = "cancelled";
            return false;
        }
        if (now >= next_service) {
            next_service = now + kServiceEvery;
            if (!Service(socket, &peer_)) {
                out.result = Negotiated::Failed;
                out.detail = "the connection to the re-psn server was lost";
                return false;
            }
        }
        if (measuring) {
            const int ms = elapsed();
            if (timing_.Done(ms)) {
                measuring = false;
            } else if (const int slot = timing_.Next(ms); slot >= 0) {
                send({'O', 'S', 'D', '1', '?', uint8_t(slot)});
            }
        }
        if (!known && now >= first_deadline) {
            out.result = Negotiated::TimedOut;
            out.detail = host ? "the other player's copy did not report within the wait" : "the host did not answer the check within the wait";
            return false;
        }
        if (finished && now >= linger_until) {
            out.result = final_result;
            return final_result == Negotiated::Same || final_result == Negotiated::Agreed;
        }
        if (known && !fields.empty() && !finished) {
            if (const int choice = hooks.choice ? hooks.choice() : 0) agreement.Local(choice > 0);
            switch (agreement.Poll(now)) {
            case lockstep::Verdict::Waiting: break;
            case lockstep::Verdict::Go: finished = true; final_result = Negotiated::Agreed; linger_until = now + kLinger; break;
            case lockstep::Verdict::LocalDeclined: finished = true; final_result = Negotiated::LocalDeclined; linger_until = now + kLinger; break;
            case lockstep::Verdict::PeerDeclined:
                out.result = Negotiated::PeerDeclined;
                out.detail = "the other player chose Cancel";
                return false;
            case lockstep::Verdict::TimedOut:
                out.result = Negotiated::TimedOut;
                out.detail = "the other player did not choose within 60 s";
                return false;
            }
        }

        if (now >= next_send) {
            next_send = now + kPunchEvery;
            const bool direct = !config.relay_only && now - start < kDirectWait;
            if (!host && !known && !direct && !have_relay) {
                out.result = Negotiated::Failed;
                out.detail = "no direct connection to the host, and the re-psn server offers no relay";
                return false;
            }
            if (!reply_known && peer_.endpoint.ip && direct && !punch_bytes.empty()) socket.Send(peer_.endpoint, punch_bytes.data(), punch_bytes.size());
            const bool declined = finished && final_result == Negotiated::LocalDeclined;
            if (!host && final_result != Negotiated::Same) {
                // The guest asks until it knows, and goes on asking while it decides, so the path stays open and a lost MISMATCH is sent again.
                if (known && declined) send(lockstep::EncodeDecline());
                else if (known && agreement.LocalAgreed()) send(lockstep::EncodeAgree());
                else send(hello_bytes);
            } else if (known && !fields.empty()) {
                lockstep::Differences shown;
                shown.fields = fields;
                send(lockstep::EncodeMismatch(shown));  // the guest needs the fields before it can answer
                if (declined) send(lockstep::EncodeDecline());
                else if (agreement.LocalAgreed()) send(lockstep::EncodeAgree());
            }
        }

        udp::Address from;
        const int n = socket.Receive(buffer.data(), buffer.size(), from, 20);
        if (n <= 0 || !peer_.user) continue;
        const uint8_t* payload = nullptr;
        size_t payload_size = 0;
        bool wrapped = false;
        if (!PeerPayload(from, buffer.data(), size_t(n), peer_, relay, config.relay_only, payload, payload_size, wrapped)) continue;
        lockstep::Packet packet;
        // Separate from OSN1 so clients without timing support ignore probes.
        if (payload_size == 6 && std::memcmp(payload, "OSD1", 4) == 0 && payload[5] < online::PeerTiming::Count) {
            if (!host && payload[4] == '?') {
                echoing = true;
                SendOn(socket, relay, wrapped, from, {'O', 'S', 'D', '1', '!', payload[5]});
            }
            if (host && measuring && payload[4] == '!' && wrapped == reply_wrapped && from == reply_to)
                timing_.Reply(payload[5], elapsed());
            continue;
        }
        if (!lockstep::Parse(payload, payload_size, 0, packet)) continue;
        if (packet.type == lockstep::Type::Reject) {
            out.result = Negotiated::Refused;
            out.detail = packet.reject.reason;
            return false;
        }
        reply_known = true;
        reply_wrapped = wrapped;
        reply_to = from;
        if (packet.type == lockstep::Type::Hello && host && packet.hello.stage == lockstep::kStageCheck) {
            std::string reason = lockstep::ProtocolRefusal(packet.hello);
            if (reason.empty()) reason = lockstep::ModsRefusal(packet.hello);
            if (reason.empty()) reason = lockstep::RosterRefusal(keys, packet.hello);
            if (!reason.empty()) {
                for (int i = 0; i < 3; ++i) send(lockstep::EncodeReject({reason}));
                out.result = Negotiated::Refused;
                out.detail = reason;
                return false;
            }
            if (!known && hooks.measure_delay) {
                // Send the check answer immediately, even near the direct-path deadline.
                measuring = true;
                probe_start = Clock::now();
                const int slot = timing_.Next(0);
                send({'O', 'S', 'D', '1', '?', uint8_t(slot)});
            }
            if (!known) learn(lockstep::DifferingFields(keys, packet.hello));
            lockstep::Differences shown;
            shown.fields = fields;
            send(lockstep::EncodeMismatch(shown));  // empty when the copies agree
        } else if (packet.type == lockstep::Type::Mismatch && !host) {
            if (!known) {
                learn(packet.differences.fields);
                if (final_result == Negotiated::Same) {
                    if (!echoing) { out.result = Negotiated::Same; return true; }
                    linger_until = Clock::now() + milliseconds(online::PeerTiming::WindowMs);
                }
            }
        } else if (packet.type == lockstep::Type::Agree || packet.type == lockstep::Type::Decline) {
            peer_choice = packet.type == lockstep::Type::Agree ? 1 : -1;
            if (known && !fields.empty()) agreement.Peer(peer_choice > 0);
        }
    }
}

namespace {
constexpr milliseconds kLobbyWait{600000};  // Quick play and a private room wait this long for another player
constexpr milliseconds kRescanEvery{5000};  // a waiting Quick play host looks for an older room this often
bool Cancelled(const MatchHooks& hooks) { return hooks.cancelled && hooks.cancelled(); }
bool Fail(MatchResult& result, MatchError error, const std::string& detail) {
    result.error = error;
    result.detail = detail;
    return false;
}
uint32_t ErrorCode(const psnr_msg& reply) { return reply.len >= 4 ? psnr_get32(reply.data) : 0; }
}  // namespace

bool ResolveServer(const std::string& server_text, Config& out, std::string& error) {
    out = Config{};
    char name_host[PSNR_HOST_MAX + 1] = {};
    uint16_t port = 0;
    int found = server_text.empty() ? psnr_env_server(name_host, sizeof(name_host), &port)
                                    : psnr_server_parse(server_text.c_str(), name_host, sizeof(name_host), &port);
    if (found == 0) found = psnr_server_parse(online::kDefaultServer, name_host, sizeof(name_host), &port);
    if (found <= 0) { error = "the server must be HOST or HOST:PORT"; return false; }
    out.enabled = true;
    out.host = name_host;
    out.port = port;
    char title[PSNR_TITLE_ID_LEN + 1] = {};
    const int found_title = psnr_env_title(title);
    if (found_title < 0) { error = "PSNR_TITLE is not a title ID such as NPWR00860_00"; return false; }
    out.title = found_title == 1 ? title : kProvisionalTitle;
    const char* named = std::getenv("PSNR_NAME");
    if (named && *named) out.name = named;
    else {
        std::random_device device;
        char random_name[16];
        std::snprintf(random_name, sizeof(random_name), "shao%06u", unsigned(device() % 1000000u));
        out.name = random_name;
    }
    if (!ValidName(out.name)) { error = "PSNR_NAME must be 3 to 16 of A-Z a-z 0-9 _ -, starting with a letter"; return false; }
    return true;
}

bool Rendezvous::Match(const Config& config, const MatchRequest& request, const MatchHooks& hooks, MatchResult& result) {
    result = MatchResult{};
    if (MatchSetup(config, request, hooks, result)) {
        matched_ = true;
        result.room = room_;
        StartKeepAlive();
        return true;
    }
    Leave();
    if (result.error == MatchError::None) result.error = MatchError::Other;
    return false;
}

bool Rendezvous::MatchSetup(const Config& config, const MatchRequest& request, const MatchHooks& hooks, MatchResult& result) {
    if (hooks.phase) hooks.phase(MatchPhase::Connecting);
    if (Cancelled(hooks)) return Fail(result, MatchError::Cancelled, "cancelled");
    socket_ = std::make_unique<udp::Socket>();
    std::string error;
    if (!socket_->Bind(0, error)) return Fail(result, MatchError::Other, error);
    Failure failure = Failure::Other;
    if (!Connect(config, *socket_, failure, error))
        return Fail(result, failure == Failure::Title ? MatchError::Title : failure == Failure::Other ? MatchError::Name : MatchError::Server, error);
    relay_available_ = psnr_relay_available(client_) != 0;
    // Quick play sends its key before any room request: a room only holds players of one build, system and game files, and
    // strangers are never matched across differences. A friend-code game has no key (the request's is empty): the server never
    // refuses it, and the two copies compare themselves in Negotiate.
    if (!request.compat_key.empty()) {
        const int key = psnr_set_compat_key(client_, request.compat_key.c_str(), int(kRequestWait.count()));
        if (key == PSNR_E_BAD_REQUEST) return Fail(result, MatchError::NoKeys, "the server does not support compatibility keys");
        if (key != 0) return Fail(result, MatchError::Server, "SET_COMPAT_KEY failed (" + std::to_string(key) + ")");
    }
    if (Cancelled(hooks)) return Fail(result, MatchError::Cancelled, "cancelled");
    if (!ProbeServer(*socket_)) return Fail(result, MatchError::Server, "no answer to the UDP probe on port " + std::to_string(server_.port));
    if (hooks.link) hooks.link(ServerRttMs(), relay_available_);
    if (hooks.phase) hooks.phase(MatchPhase::Searching);

    if (request.mode == MatchMode::Join) {
        uint8_t body[10] = {};  // code or room, then empty member data
        online::JoinOutcome outcome;
        if (!request.code.empty()) {
            if (request.code.size() != online::kCodeLength) return Fail(result, MatchError::BadCode, "the code is not 8 symbols");
            std::memcpy(body, request.code.data(), online::kCodeLength);
            outcome = TryJoin(PSNR_JOIN_BY_CODE, body, sizeof(body), result);
        } else {
            psnr_put64(body, request.room);
            outcome = TryJoin(PSNR_JOIN_ROOM, body, sizeof(body), result);
        }
        if (outcome != online::JoinOutcome::Joined) return false;  // TryJoin said why
        matched_host_ = false;
        result.host = false;
        return true;
    }
    if (request.mode == MatchMode::Host) {
        if (!CreateRoom(result) || !MakePrivate(result)) return false;
        matched_host_ = true;
        result.host = true;
        if (hooks.hosting) hooks.hosting(result.code);
        if (hooks.phase) hooks.phase(MatchPhase::Waiting);
        return AwaitPeer(hooks, false, result);
    }

    // Quick play: the oldest joinable room, else a public room of our own.
    std::vector<online::RoomEntry> rooms;
    if (!SearchRooms(rooms, result)) return false;
    const auto choice = online::DecideQuickPlay(rooms, [&](uint64_t id) {
        if (Cancelled(hooks)) return online::JoinOutcome::Lost;
        uint8_t body[10] = {};
        psnr_put64(body, id);
        return TryJoin(PSNR_JOIN_ROOM, body, sizeof(body), result);
    });
    if (choice.lost) {
        if (Cancelled(hooks)) return Fail(result, MatchError::Cancelled, "cancelled");
        if (result.error == MatchError::None) result.error = MatchError::Server;
        return false;
    }
    result.error = MatchError::None;
    result.detail.clear();
    if (choice.joined) {
        matched_host_ = false;
        result.host = false;
        return true;
    }
    if (!CreateRoom(result)) return false;
    matched_host_ = true;
    result.host = true;
    if (hooks.phase) hooks.phase(MatchPhase::Waiting);
    return AwaitPeer(hooks, true, result);
}

bool Rendezvous::SearchRooms(std::vector<online::RoomEntry>& rooms, MatchResult& result) {
    uint8_t body[4];
    psnr_put16(body, 0);       // start
    psnr_put16(body + 2, 64);  // max: the oldest 64 public rooms of this key
    psnr_msg reply{};
    const int r = psnr_call(client_, PSNR_SEARCH_ROOMS, body, sizeof(body), &reply, int(kRequestWait.count()));
    if (r < 0) { Lost(); return Fail(result, MatchError::Server, "the connection to the re-psn server was lost"); }
    if (r == 0) return Fail(result, MatchError::Server, "the re-psn server did not answer SEARCH_ROOMS");
    if (reply.type == PSNR_ERROR) {
        const uint32_t code = ErrorCode(reply);
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Other, "SEARCH_ROOMS failed (error " + std::to_string(code) + ")");
    }
    psnr_cursor cursor{};
    uint16_t total = 0;
    if (!psnr_room_list_parse(&reply, &cursor, &total)) {
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Server, "the re-psn server sent a room list that cannot be read");
    }
    psnr_room room;
    while (psnr_room_next(&cursor, &room)) {
        online::RoomEntry entry;
        entry.id = room.room_id;
        entry.members = room.cur;
        entry.capacity = room.max;
        rooms.push_back(entry);
    }
    psnr_msg_free(&reply);
    return true;
}

online::JoinOutcome Rendezvous::TryJoin(uint8_t type, const uint8_t* body, uint32_t length, MatchResult& result) {
    psnr_msg reply{};
    const int r = psnr_call(client_, type, body, length, &reply, int(kRequestWait.count()));
    if (r < 0) {
        Lost();
        // A server that closes the connection on a wrong code says nothing, so this is the best reading of that case.
        const bool closed = type == PSNR_JOIN_BY_CODE && psnr_dead_reason(client_) == PSNR_DEAD_PEER_CLOSED;
        Fail(result, closed ? MatchError::TooManyCodes : MatchError::Server, "the connection to the re-psn server was lost");
        return online::JoinOutcome::Lost;
    }
    if (r == 0) {
        Fail(result, MatchError::Server, "the re-psn server did not answer the join");
        return online::JoinOutcome::Lost;
    }
    if (reply.type == PSNR_ERROR) {
        const uint32_t code = ErrorCode(reply);
        psnr_msg_free(&reply);
        const std::string text = "join refused (error " + std::to_string(code) + ")";
        if (code == PSNR_E_INCOMPATIBLE) { Fail(result, MatchError::Incompatible, text); return online::JoinOutcome::Incompatible; }
        if (code == PSNR_E_NOT_FOUND && type == PSNR_JOIN_BY_CODE) Fail(result, MatchError::BadCode, text);
        else if (code == PSNR_E_NOT_FOUND || code == PSNR_E_ROOM_FULL) Fail(result, MatchError::Room, text);
        else Fail(result, MatchError::Other, text);
        return online::JoinOutcome::Gone;
    }
    psnr_room_joined joined;
    if (!psnr_room_joined_parse(&reply, &joined)) {
        psnr_msg_free(&reply);
        Fail(result, MatchError::Server, "the re-psn server sent a room reply that cannot be read");
        return online::JoinOutcome::Gone;
    }
    const uint64_t room = joined.room_id;
    Peer found;
    psnr_cursor members = joined.members;
    psnr_member member;
    while (psnr_member_next(&members, &member)) {
        if (member.user_id == user_) continue;
        found.user = member.user_id;
        found.member = member.member_id;
        std::memcpy(&found.endpoint.ip, member.ip, 4);
        found.endpoint.port = member.p2p_port;
        break;
    }
    psnr_msg_free(&reply);
    room_ = room;
    if (!found.user) {  // the owner left in the meantime
        SendLeave();
        room_ = 0;
        Fail(result, MatchError::Room, "the room has no other player");
        return online::JoinOutcome::Gone;
    }
    peer_ = found;
    result.room = room;
    result.error = MatchError::None;
    return online::JoinOutcome::Joined;
}

bool Rendezvous::CreateRoom(MatchResult& result) {
    uint8_t body[11] = {};  // max 2 players, flags 0, empty external, internal and member data
    body[0] = 2;
    psnr_msg reply{};
    const int r = psnr_call(client_, PSNR_CREATE_ROOM, body, sizeof(body), &reply, int(kRequestWait.count()));
    if (r < 0) { Lost(); return Fail(result, MatchError::Server, "the connection to the re-psn server was lost"); }
    if (r == 0) return Fail(result, MatchError::Server, "the re-psn server did not answer CREATE_ROOM");
    if (reply.type == PSNR_ERROR) {
        const uint32_t code = ErrorCode(reply);
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Other, "cannot create a room (error " + std::to_string(code) + ")");
    }
    psnr_room_joined joined;
    if (!psnr_room_joined_parse(&reply, &joined)) {
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Server, "the re-psn server sent a room reply that cannot be read");
    }
    room_ = joined.room_id;
    psnr_msg_free(&reply);
    peer_ = Peer{};
    result.room = room_;
    return true;
}

bool Rendezvous::MakePrivate(MatchResult& result) {
    uint8_t body[9];
    psnr_put64(body, room_);
    body[8] = 1;  // mode 1: a code, and out of SEARCH_ROOMS
    psnr_msg reply{};
    const int r = psnr_call(client_, PSNR_SET_ROOM_ACCESS, body, sizeof(body), &reply, int(kRequestWait.count()));
    if (r < 0) { Lost(); return Fail(result, MatchError::Server, "the connection to the re-psn server was lost"); }
    if (r == 0) return Fail(result, MatchError::Server, "the re-psn server did not answer SET_ROOM_ACCESS");
    if (reply.type == PSNR_ERROR) {
        const uint32_t code = ErrorCode(reply);
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Other, "cannot make the room private (error " + std::to_string(code) + ")");
    }
    if (reply.type != PSNR_ROOM_ACCESS || reply.len < 9 || reply.data[0] != 1) {
        psnr_msg_free(&reply);
        return Fail(result, MatchError::Server, "the re-psn server sent a room access reply that cannot be read");
    }
    const std::string text(reinterpret_cast<const char*>(reply.data + 1), online::kCodeLength);
    psnr_msg_free(&reply);
    if (!online::NormalizeCode(text, result.code)) return Fail(result, MatchError::Server, "the room code from the server is not 8 symbols");
    return true;
}

bool Rendezvous::AwaitPeer(const MatchHooks& hooks, bool rescan, MatchResult& result) {
    const auto deadline = Clock::now() + kLobbyWait;
    auto next_scan = Clock::now() + kRescanEvery, next_link = Clock::now();
    while (Clock::now() < deadline) {
        if (Cancelled(hooks)) return Fail(result, MatchError::Cancelled, "cancelled");
        if (!Service(*socket_, &peer_)) return Fail(result, MatchError::Server, "the connection to the re-psn server was lost");
        if (peer_.user) return true;
        const auto now = Clock::now();
        if (hooks.link && now >= next_link) {
            next_link = now + milliseconds(1000);
            hooks.link(ServerRttMs(), relay_available_);
        }
        if (rescan && now >= next_scan) {
            next_scan = now + kRescanEvery;
            if (RescanEarlier(result)) return result.error == MatchError::None;
        }
        std::this_thread::sleep_for(milliseconds(50));
    }
    return Fail(result, MatchError::Timeout, "no player came within the wait");
}

// Two Quick play players who search at the same moment both find nothing and both make a room. So a waiting host looks again
// now and then and, when a room older than its own is still open, leaves its own and joins that one; the oldest room never
// moves, so the two cannot swap places forever. Returns true when this call ended the wait: joined (result.error None) or failed.
bool Rendezvous::RescanEarlier(MatchResult& result) {
    std::vector<online::RoomEntry> rooms;
    MatchResult scratch;
    if (!SearchRooms(rooms, scratch)) return false;  // a lost connection shows in the next Service
    if (!Pump(&peer_) || peer_.user) return false;   // someone arrived while we asked: keep the room
    std::vector<online::RoomEntry> older;
    bool own_listed = false;
    for (const auto& room : rooms) {
        if (room.id == room_) { own_listed = true; break; }
        older.push_back(room);
    }
    const bool candidate = std::any_of(older.begin(), older.end(), [](const online::RoomEntry& r) { return r.members < r.capacity; });
    if (!own_listed || !candidate) return false;
    SendLeave();
    room_ = 0;
    peer_ = Peer{};
    const auto choice = online::DecideQuickPlay(older, [&](uint64_t id) {
        uint8_t body[10] = {};
        psnr_put64(body, id);
        return TryJoin(PSNR_JOIN_ROOM, body, sizeof(body), scratch);
    });
    if (choice.joined) {
        matched_host_ = false;
        result.host = false;
        result.room = room_;
        result.error = MatchError::None;
        return true;
    }
    if (choice.lost) { result.error = scratch.error; result.detail = scratch.detail; return true; }
    return !CreateRoom(result);  // none took us: wait again in a new room; a failure ends the wait
}

void Rendezvous::SendLeave() {
    if (!client_ || lost_ || !room_) return;
    uint8_t body[8];
    psnr_put64(body, room_);
    psnr_send(client_, PSNR_LEAVE_ROOM, body, sizeof(body));  // in order with the requests after it; no reply awaited
}

// Between Match and Run nobody else calls the server, but it must hear heartbeats, the UDP mapping must not go idle and the
// room's pushes must be read while the game starts (seconds). Run stops this thread before it takes the connection.
void Rendezvous::StartKeepAlive() {
    keepalive_stop_.store(false);
    keepalive_ = std::thread([this] {
        while (!keepalive_stop_.load()) {
            if (socket_) Service(*socket_, &peer_);
            std::this_thread::sleep_for(kServiceEvery);
        }
    });
}

void Rendezvous::StopKeepAlive() {
    keepalive_stop_.store(true);
    if (keepalive_.joinable()) keepalive_.join();
}
}  // namespace openshao::netplay::rendezvous
