#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "netplay/lockstep.h"
#include "netplay/udp.h"

// Two endpoints on 127.0.0.1, each with its own lockstep state and game thread. Every 7th datagram each side
// sends is dropped; both must still publish the same merged samples for every frame.
using namespace openshao::netplay;
using namespace std::chrono_literals;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
constexpr uint32_t kSession = 0x51A7E001, kFrames = 600;
constexpr unsigned kDelay = 2;
using Clock = std::chrono::steady_clock;

PadSample Pad(uint32_t seed) {
    PadSample s;
    s.connected = 1;
    s.buttons = uint16_t(seed * 13);
    for (unsigned i = 0; i < 8; ++i) s.analog[i] = uint8_t(seed * (i + 1));
    s.lx = int16_t(seed * 97); s.ly = int16_t(-int(seed)); s.rx = int16_t(seed ^ 0x5A5A); s.ry = int16_t(seed * 3);
    return s;
}
// Each player derives the local pad from the frame number with its own formula.
PadSample LocalPad(unsigned player, uint32_t boundary) { return player == 0 ? Pad(boundary * 3 + 1) : Pad((boundary * 11 + 5) ^ 0x55); }

struct Side {
    explicit Side(unsigned p) : player(p), state(p, kDelay) {}
    unsigned player;
    lockstep::Lockstep state;
    std::unique_ptr<udp::Endpoint> endpoint;
    std::vector<FrameSample> merged;
    bool finished = false;
};

// The guest thread of one side: the frame boundary loop of session.cpp without the guest.
void Play(Side* side, Clock::time_point deadline) {
    FrameSample out;
    side->state.Merged(0, out);  // frame 0 is neutral
    side->merged.push_back(out);
    for (uint32_t boundary = 0; boundary + 1 < kFrames; ++boundary) {
        side->state.AddLocal(boundary, LocalPad(side->player, boundary));
        side->endpoint->Kick();
        for (;;) {
            if (Clock::now() > deadline) return;
            const auto result = side->state.WaitFor(boundary + 1, out, 100ms);
            if (result == lockstep::Wait::Ready) break;
            if (result == lockstep::Wait::Closed) return;
        }
        side->merged.push_back(out);
    }
    side->finished = true;
}

void Frames() {
    std::string error;
    auto socket_a = std::make_unique<udp::Socket>(), socket_b = std::make_unique<udp::Socket>();
    if (!socket_a->Bind(0, error) || !socket_b->Bind(0, error)) { Check(false, "bind"); std::printf("%s\n", error.c_str()); return; }
    udp::Address to_a, to_b;
    Check(udp::Resolve("127.0.0.1", socket_a->Port(), to_a, error) && udp::Resolve("127.0.0.1", socket_b->Port(), to_b, error), "resolve");
    Check(to_a.ToString().rfind("127.0.0.1:", 0) == 0, "an address prints as a.b.c.d:port");
    Side a(0), b(1);
    a.endpoint = std::make_unique<udp::Endpoint>(a.state, std::move(socket_a), to_b, kSession);
    b.endpoint = std::make_unique<udp::Endpoint>(b.state, std::move(socket_b), to_a, kSession);
    a.endpoint->SetDropEvery(7);
    b.endpoint->SetDropEvery(7);
    a.endpoint->Start();
    b.endpoint->Start();

    const auto begin = Clock::now();
    const auto deadline = begin + 20s;
    std::thread thread_a(Play, &a, deadline), thread_b(Play, &b, deadline);
    thread_a.join();
    thread_b.join();
    const auto elapsed_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count());
    Check(a.finished && b.finished, "both sides played every frame within 20 s");
    Check(a.merged.size() == kFrames && b.merged.size() == kFrames, "both sides published 600 frames");
    bool same = a.merged.size() == b.merged.size(), expected = same;
    for (size_t f = 0; same && f < a.merged.size(); ++f) {
        same = a.merged[f] == b.merged[f];
        PadSample neutral;
        neutral.connected = 1;
        PadSample want_a = f >= kDelay ? LocalPad(0, uint32_t(f - kDelay)) : neutral;
        PadSample want_b = f >= kDelay ? LocalPad(1, uint32_t(f - kDelay)) : neutral;
        want_a.connected = want_b.connected = 1;
        expected &= a.merged[f][0] == want_a && a.merged[f][1] == want_b && a.merged[f][2] == PadSample{} && a.merged[f][3] == PadSample{};
    }
    Check(same, "both sides published identical merged samples for every frame");
    Check(expected, "player 1 and player 2 hold their own pad, delayed by the input delay, with frames below it neutral");
    Check(a.endpoint->Dropped() > 0 && b.endpoint->Dropped() > 0, "datagrams were dropped in both directions");
    Check(a.endpoint->Received() > 0 && b.endpoint->Received() > 0, "datagrams arrived in both directions");
    // One send per Kick (a Kick that finds another pending is merged) plus at most one per 16 ms in between.
    const uint64_t limit = kFrames + elapsed_ms / 16 + 8;
    Check(a.endpoint->Sent() <= limit && b.endpoint->Sent() <= limit, "each side sends once per frame plus at most every 16 ms");
    std::printf("sent %llu/%llu, dropped %llu/%llu\n", (unsigned long long)a.endpoint->Sent(), (unsigned long long)b.endpoint->Sent(),
                (unsigned long long)a.endpoint->Dropped(), (unsigned long long)b.endpoint->Dropped());

    // BYE ends the peer's wait cleanly.
    a.endpoint->Stop(true);
    for (int i = 0; i < 200 && !b.state.Closed(); ++i) std::this_thread::sleep_for(10ms);
    Check(b.state.Closed(), "BYE closes the peer");
    FrameSample out;
    Check(b.state.WaitFor(kFrames + 50, out, 5s) == lockstep::Wait::Closed, "a closed peer ends a wait at once");
    b.endpoint->Stop(false);
}

uint16_t FreePort() {
    udp::Socket probe;
    std::string error;
    return probe.Bind(0, error) ? probe.Port() : 0;
}

void Handshake() {
    const lockstep::Keys keys = {{"build_id", "0.6.0-online.3+abc"}, {"platform", "linux"}};
    lockstep::Hello hello;
    hello.keys = keys;
    hello.digest = lockstep::Digest(keys);
    hello.saves = "guest-saves";
    udp::HostOffer offer;
    offer.session = 0xABCDEF01; offer.seed = 777; offer.delay = 4; offer.saves = "host-saves";
    offer.rules = {{"enhancements.camera_speed", "150"}, {"game.versus_rounds", "1"}};

    {  // a matching guest
        const uint16_t port = FreePort();
        udp::Link host, guest;
        std::string host_error, guest_error;
        bool host_ok = false;
        std::thread host_thread([&] { host_ok = udp::HostHandshake(port, offer, keys, 10s, host, host_error); });
        const bool guest_ok = udp::GuestHandshake("127.0.0.1", port, hello, 10s, guest, guest_error);
        host_thread.join();
        Check(host_ok && guest_ok, "a matching guest is accepted");
        if (!host_ok || !guest_ok) std::printf("%s / %s\n", host_error.c_str(), guest_error.c_str());
        else {
            Check(guest.session == offer.session && guest.seed == 777 && guest.delay == 4 && guest.peer_saves == "host-saves", "the guest takes the host's values");
            Check(guest.rules == offer.rules && host.rules.empty(), "the guest receives the host's rules in the ACCEPT");
            Check(host.session == offer.session && host.peer_saves == "guest-saves" && !host.accept.empty(), "the host learns the guest's save fingerprint");
        }
    }
    {  // a guest on the other system
        const uint16_t port = FreePort();
        auto other = hello;
        other.keys["platform"] = "windows";
        other.digest = lockstep::Digest(other.keys);
        udp::Link host, guest;
        std::string host_error, guest_error;
        bool host_ok = true;
        std::thread host_thread([&] { host_ok = udp::HostHandshake(port, offer, keys, 10s, host, host_error); });
        const bool guest_ok = udp::GuestHandshake("127.0.0.1", port, other, 10s, guest, guest_error);
        host_thread.join();
        Check(!host_ok && !guest_ok, "a different game is refused on both sides");
        Check(guest_error.find("different target systems") != std::string::npos &&
              guest_error.find("build") == std::string::npos, "the guest is told which field differs, in words");
        Check(host_error.find("different target systems") != std::string::npos, "the host is told which field differs");
    }
    {  // both chose Play anyway: the differences no longer refuse, another protocol still does
        auto other = hello;
        other.keys["platform"] = "windows";
        other.keys["build_id"] = "0.6.0-online.4+def";
        other.digest = lockstep::Digest(other.keys);
        auto allowed = offer;
        allowed.allow_differences = true;
        allowed.approved_fields = {"build_id", "platform"};
        std::vector<uint8_t> reply;
        udp::Link link;
        std::string error;
        auto bytes = lockstep::EncodeHello(other);
        Check(udp::HostAnswer(bytes.data(), bytes.size(), offer, keys, reply, link, error) == udp::Reply::Rejected, "differing copies are refused when nobody agreed");
        reply.clear();
        link = udp::Link{};
        error.clear();
        Check(udp::HostAnswer(bytes.data(), bytes.size(), allowed, keys, reply, link, error) == udp::Reply::Accepted && error.empty(),
              "differing copies are accepted once both agreed");
        Check(link.differences == std::vector<std::string>({"build_id", "platform"}), "the host keeps the differing fields");
        lockstep::Packet packet;
        Check(lockstep::Parse(reply.data(), reply.size(), 0, packet) && packet.type == lockstep::Type::Accept, "the answer is an ACCEPT");
        auto same = hello;
        link = udp::Link{};
        bytes = lockstep::EncodeHello(same);
        Check(udp::HostAnswer(bytes.data(), bytes.size(), allowed, keys, reply, link, error) == udp::Reply::Accepted && link.differences.empty(),
              "identical copies leave no differences");
        for (const auto* key : {"xbox_cache_fingerprint", "guest_quantum", "versus_roster"}) {
            auto changed = other;
            changed.keys[key] = "all";
            changed.digest = lockstep::Digest(changed.keys);
            bytes = lockstep::EncodeHello(changed);
            Check(udp::HostAnswer(bytes.data(), bytes.size(), allowed, keys, reply, link, error) == udp::Reply::Rejected,
                  "agreement does not cover additional changes at boot");
        }
        auto future = other;
        future.protocol = lockstep::kProtocol + 1;
        bytes = lockstep::EncodeHello(future);
        link = udp::Link{};
        reply.clear();
        Check(udp::HostAnswer(bytes.data(), bytes.size(), allowed, keys, reply, link, error) == udp::Reply::Rejected &&
              error.find(lockstep::kProtocolRefusal) != std::string::npos, "another protocol is refused even after both agreed");
        Check(lockstep::Parse(reply.data(), reply.size(), 0, packet) && packet.type == lockstep::Type::Reject &&
              packet.reject.reason == lockstep::kProtocolRefusal, "the REJECT carries the version message");
        auto check = hello;
        check.stage = lockstep::kStageCheck;
        bytes = lockstep::EncodeHello(check);
        Check(udp::HostAnswer(bytes.data(), bytes.size(), allowed, keys, reply, link, error) == udp::Reply::Ignored,
              "the launcher's check HELLO is not the boot handshake");
    }
    {  // nobody answers
        udp::Socket silent;
        std::string error;
        silent.Bind(0, error);
        udp::Link guest;
        Check(!udp::GuestHandshake("127.0.0.1", silent.Port(), hello, 600ms, guest, error) && error.find("did not answer") != std::string::npos, "a silent host ends the join with an error");
        udp::Link host;
        Check(!udp::HostHandshake(0, offer, keys, 300ms, host, error) && error.find("no player joined") != std::string::npos, "an empty host ends the wait with an error");    }
}
}  // namespace

int main() {
    Frames();
    Handshake();
    if (failures) { std::printf("%u failures\n", failures); return 1; }
    std::printf("ok\n");
    return 0;
}
