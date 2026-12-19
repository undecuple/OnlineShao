#include <cstdio>
#include <string>
#include <vector>
#include "netplay/lockstep.h"

// The wire format and the lockstep state of an online session: pure code, no sockets.
using namespace openshao::netplay;
using namespace openshao::netplay::lockstep;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
constexpr uint32_t kSession = 0xC0FFEE42;
PadSample Sample(uint32_t seed) {
    PadSample s;
    s.connected = 1;
    s.buttons = uint16_t(seed * 7 + 1);
    for (unsigned i = 0; i < 8; ++i) s.analog[i] = uint8_t(seed + i * 3);
    s.lx = int16_t(int(seed) * 100 - 5000); s.ly = int16_t(-int(seed)); s.rx = int16_t(seed * 31); s.ry = int16_t(32767 - int(seed));
    return s;
}
// The local pad of each player as a function of the boundary: different formulas, so a mix-up shows.
PadSample PadA(uint32_t f) { return Sample(f * 2 + 1); }
PadSample PadB(uint32_t f) { return Sample(f * 5 + 3); }
bool Parses(const std::vector<uint8_t>& bytes, Packet& out, uint32_t session = kSession) {
    // An exactly sized copy: a read past the end is a heap overflow the sanitizers see.
    const std::vector<uint8_t> exact(bytes);
    return Parse(exact.data(), exact.size(), session, out);
}
bool Rejects(std::vector<uint8_t> bytes) { Packet p; return !Parses(bytes, p); }

Input MakeInputOf(uint32_t first, unsigned count, uint32_t ack = 0) {
    Input in;
    in.session = kSession; in.first_frame = first; in.ack = ack;
    for (unsigned i = 0; i < count; ++i) in.samples.push_back(Sample(first + i));
    return in;
}

void RoundTrips() {
    Packet p;
    Hello hello;
    hello.keys = {{"executable_sha256", "aa"}, {"settings_sha256", "bb"}};
    hello.digest = Digest(hello.keys);
    hello.saves = "saves-fingerprint";
    Check(Parses(EncodeHello(hello), p) && p.type == Type::Hello && p.hello.protocol == kProtocol &&
          p.hello.digest == hello.digest && p.hello.saves == hello.saves && p.hello.keys == hello.keys, "HELLO round trip");
    Check(Parses(EncodeHello(hello), p, 0) && p.type == Type::Hello, "HELLO does not depend on the session");
    Check(p.hello.stage == kStageBoot, "a HELLO is for the boot handshake unless it says otherwise");
    hello.stage = kStageCheck;
    Check(Parses(EncodeHello(hello), p, 0) && p.hello.stage == kStageCheck, "HELLO carries its stage");
    auto bad_stage = EncodeHello(hello);
    bad_stage.back() = 9;
    Check(Rejects(bad_stage), "a HELLO with an unknown stage is rejected");
    hello.stage = kStageBoot;

    Accept accept;
    accept.session = kSession; accept.seed = 0xDEADBEEF; accept.delay = 5; accept.saves = "host-saves";
    Check(Parses(EncodeAccept(accept), p, 0) && p.type == Type::Accept && p.accept.session == kSession &&
          p.accept.seed == 0xDEADBEEF && p.accept.delay == 5 && p.accept.saves == "host-saves" && p.accept.rules.empty(), "ACCEPT round trip");
    accept.rules = {{"enhancements.camera_speed", "150"}, {"game.versus_rounds", "1"}};
    Check(Parses(EncodeAccept(accept), p, 0) && p.type == Type::Accept && p.accept.rules == accept.rules && p.accept.saves == "host-saves",
          "ACCEPT carries the host's rules");
    for (size_t i = 0; i <= kMaxKeys; ++i) accept.rules["k" + std::to_string(100 + i)] = "1";
    Check(Parses(EncodeAccept(accept), p, 0) && p.accept.rules.size() == kMaxKeys, "ACCEPT carries at most kMaxKeys rules");

    Reject reject;
    reject.reason = "the game differs in: settings_sha256";
    Check(Parses(EncodeReject(reject), p, 0) && p.type == Type::Reject && p.reject.reason == reject.reason, "REJECT round trip");

    Input in = MakeInputOf(1000, 32, 77);
    in.hash_frame = 600; in.hash = 0x0123456789ABCDEFull;
    Check(Parses(EncodeInput(in), p) && p.type == Type::Input && p.input.session == kSession && p.input.first_frame == 1000 &&
          p.input.samples == in.samples && p.input.ack == 77 && p.input.hash_frame == 600 && p.input.hash == 0x0123456789ABCDEFull,
          "INPUT round trip with 32 samples");
    Check(EncodeInput(MakeInputOf(5, 3)).size() == 4 + 1 + 4 + 4 + 1 + 3 * kPadBytes + 4 + 4 + 8, "INPUT size is as documented");
    Check(Parses(EncodeInput(MakeInputOf(9, 0, 4)), p) && p.input.samples.empty() && p.input.ack == 4, "INPUT without samples");
    Bye bye;
    bye.session = kSession;
    Check(Parses(EncodeBye(bye), p) && p.type == Type::Bye && p.bye.session == kSession, "BYE round trip");
    const auto bytes = EncodeInput(MakeInputOf(1, 1));
    Check(bytes[0] == 'O' && bytes[1] == 'S' && bytes[2] == 'N' && bytes[3] == '1' && bytes[4] == uint8_t(Type::Input) &&
          bytes[5] == (kSession & 0xFF) && bytes[8] == (kSession >> 24), "magic, type and little endian session");
}

void Rejections() {
    const auto input = EncodeInput(MakeInputOf(10, 4, 3));
    Packet p;
    Check(Parses(input, p), "the reference INPUT parses");
    Check(!Parse(nullptr, 0, kSession, p), "null buffer");
    Check(Rejects({}), "empty datagram");
    auto wrong_magic = input;
    wrong_magic[3] = '2';
    Check(Rejects(wrong_magic), "wrong magic");
    for (uint8_t type : {uint8_t(0), uint8_t(6), uint8_t(255)}) {
        auto bytes = input;
        bytes[4] = type;
        Check(Rejects(bytes), "unknown type");
    }
    Check(!Parse(input.data(), input.size(), kSession + 1, p), "INPUT of another session");
    Check(!Parse(EncodeBye({kSession}).data(), EncodeBye({kSession}).size(), kSession + 1, p), "BYE of another session");
    auto too_many = input;
    too_many[13] = 33;  // count: after magic, type, session and first frame
    Check(Rejects(too_many), "count over 32");
    too_many[13] = 255;
    Check(Rejects(too_many), "count 255");
    auto lying = input;
    lying[13] = 5;  // claims one more sample than the datagram holds
    Check(Rejects(lying), "count larger than the data");
    auto fewer = input;
    fewer[13] = 3;  // claims fewer: the rest is trailing bytes
    Check(Rejects(fewer), "count smaller than the data");
    auto padded = input;
    padded.push_back(0);
    Check(Rejects(padded), "long INPUT");
    for (size_t cut = 0; cut < input.size(); ++cut)
        if (!Rejects({input.begin(), input.begin() + cut})) { Check(false, "a truncated INPUT parsed"); break; }
    auto reserved = input;
    reserved[14 + 1] = 1;  // the first sample's reserved byte
    Check(Rejects(reserved), "sample with a reserved byte");
    auto connected = input;
    connected[14] = 2;  // the first sample's connected flag
    Check(Rejects(connected), "sample with connected above 1");

    Hello hello;
    hello.keys = {{"a", "1"}};
    const auto hello_bytes = EncodeHello(hello);
    for (size_t cut = 0; cut < hello_bytes.size(); ++cut)
        if (!Rejects({hello_bytes.begin(), hello_bytes.begin() + cut})) { Check(false, "a truncated HELLO parsed"); break; }
    auto long_hello = hello_bytes;
    long_hello.push_back(7);
    Check(Rejects(long_hello), "long HELLO");
    auto many_keys = hello_bytes;
    many_keys[4 + 1 + 4 + 8 + 2] = 17;  // key count: after magic, type, protocol, digest and the empty saves string
    Check(Rejects(many_keys), "HELLO with more than 16 keys");

    Accept accept;
    accept.session = 1; accept.seed = 2; accept.delay = 2;
    auto bytes = EncodeAccept(accept);
    Check(Parses(bytes, p, 0), "reference ACCEPT");
    bytes[4 + 1 + 4 + 4] = 0;
    Check(Rejects(bytes), "ACCEPT with delay 0");
    bytes[4 + 1 + 4 + 4] = 9;
    Check(Rejects(bytes), "ACCEPT with delay 9");
    auto bye = EncodeBye({kSession});
    bye.push_back(0);
    Check(Rejects(bye), "long BYE");
    bye.resize(bye.size() - 2);
    Check(Rejects(bye), "short BYE");
    auto reject = EncodeReject({"why"});
    reject.pop_back();
    Check(Rejects(reject), "REJECT with a short string");
}

// What one side sends is delivered to the other only when `deliver` says so.
void Exchange(Lockstep& from, Lockstep& to, bool deliver) {
    const auto in = from.MakeInput(kSession);
    if (deliver) {
        Packet p;
        const auto bytes = EncodeInput(in);
        if (Parse(bytes.data(), bytes.size(), kSession, p)) to.Receive(p.input);
        else Check(false, "an own datagram does not parse");
    }
}

void Redundancy() {
    Lockstep a(0, 2), b(1, 2);
    // 40 boundaries on both sides while every datagram is lost.
    for (uint32_t f = 0; f < 40; ++f) {
        a.AddLocal(f, PadA(f));
        b.AddLocal(f, PadB(f));
        Exchange(a, b, false);
        Exchange(b, a, false);
    }
    Check(a.RemoteNext() == 2 && b.RemoteNext() == 2, "nothing arrived while every datagram was dropped");
    // The first datagram that gets through carries the oldest 32 unacked frames: frames 2 to 33.
    Exchange(a, b, true);
    Check(b.RemoteNext() == 2 + kMaxFrames, "one datagram fills a gap of 32 frames");
    Exchange(b, a, true);  // its ack lets a move on to frames 34 and later
    Exchange(a, b, true);
    Check(b.RemoteNext() == 42, "the next datagram carries the rest");
    Check(a.PeerAck() == 2 + kMaxFrames, "the ack is the next frame the peer needs");

    // Sparse loss: every third datagram arrives; every frame still reaches the peer.
    Lockstep c(0, 3), d(1, 3);
    for (uint32_t f = 0; f < 200; ++f) {
        c.AddLocal(f, PadA(f));
        d.AddLocal(f, PadB(f));
        Exchange(c, d, f % 3 == 0);
        Exchange(d, c, f % 3 == 1);
    }
    Exchange(c, d, true);
    Exchange(d, c, true);
    FrameSample x, y;
    bool same = true;
    for (uint32_t f = 0; f < 200; ++f) same &= c.Merged(f, x) && d.Merged(f, y) && x == y;
    Check(same, "every frame merges identically after sparse loss");
}

void AckIsContiguous() {
    Lockstep a(0, 2);
    Check(a.RemoteNext() == 2, "frames below the delay are known from the start");
    a.Receive(MakeInputOf(5, 3));  // frames 5 to 7 while 2 to 4 are missing
    Check(a.RemoteNext() == 2, "a gap holds the ack back");
    a.Receive(MakeInputOf(2, 2));  // 2 and 3
    Check(a.RemoteNext() == 4, "the ack stops at the first missing frame");
    a.Receive(MakeInputOf(4, 1));
    Check(a.RemoteNext() == 8, "the ack jumps over the frames that arrived early");
    Check(a.MakeInput(kSession).ack == 8, "the INPUT carries the ack");
    Check(!a.Receive(MakeInputOf(2, 6)), "known frames teach nothing");
    Check(a.RemoteNext() == 8, "a repeat does not move the ack back");
    Input far = MakeInputOf(100000, 2);
    Check(!a.Receive(far) && a.RemoteNext() == 8, "a frame far ahead is ignored");
    Input ack_only;
    ack_only.session = kSession; ack_only.ack = 6;
    a.AddLocal(0, PadA(0));
    a.AddLocal(1, PadA(1));
    a.AddLocal(2, PadA(2));
    Check(a.MakeInput(kSession).first_frame == 2 && a.MakeInput(kSession).samples.size() == 3, "unacked local frames are all sent");
    a.Receive(ack_only);
    const auto after = a.MakeInput(kSession);
    Check(after.samples.empty() && after.first_frame == 5, "acked local frames are not sent again");
}

void DelaySchedule() {
    for (unsigned delay : {1u, 2u, 4u, 8u}) {
        Lockstep a(0, delay), b(1, delay);
        const uint32_t frames = 30;
        for (uint32_t f = 0; f < frames; ++f) {
            a.AddLocal(f, PadA(f));
            b.AddLocal(f, PadB(f));
        }
        Exchange(a, b, true);
        Exchange(b, a, true);
        Exchange(a, b, true);
        Exchange(b, a, true);
        bool ok = true;
        for (uint32_t f = 0; f < frames + delay; ++f) {
            FrameSample ma, mb;
            const bool ra = a.Merged(f, ma), rb = b.Merged(f, mb);
            if (!ra || !rb) { ok = false; continue; }  // 30 frames fit in one datagram: all are known
            ok &= ma == mb;
            if (f < delay) {
                PadSample neutral;
                neutral.connected = 1;
                ok &= ma[0] == neutral && ma[1] == neutral;
            } else {
                PadSample want_a = PadA(f - delay), want_b = PadB(f - delay);
                want_a.connected = want_b.connected = 1;
                ok &= ma[0] == want_a && ma[1] == want_b;
            }
            ok &= ma[2] == PadSample{} && ma[3] == PadSample{};
        }
        Check(ok, "a sample taken at boundary F appears at F+delay on both sides, earlier frames are neutral");
        FrameSample past;
        Check(!a.Merged(frames + delay, past), "a frame nobody sampled is not ready");
    }
}

void Compatibility_() {
    Keys host = {{"build_id", "0.6.0-online.3+abc"}, {"platform", "linux"}, {"mods_fingerprint", "off"}, {"xbox_cache_fingerprint", "cache"}};
    Hello guest;
    guest.keys = host;
    guest.digest = Digest(guest.keys);
    guest.saves = "other saves";
    Check(Compatibility(host, guest).empty(), "equal keys are compatible, whatever the saves are");
    // One field at a time: the reason says it in plain words and names nothing else.
    const struct { const char* key; const char* value; const char* words; } fields[] = {
        {"build_id", "0.6.0-online.2+abc", "a different OnlineShao build"},
        {"platform", "windows", "Windows and Linux can't play each other yet"},
        {"xbox_cache_fingerprint", "other cache", "different game files (your game dump differs)"},
        {"guest_quantum", "T4", "guest quantum"},
    };
    for (const auto& field : fields) {
        Hello other = guest;
        other.keys[field.key] = field.value;
        other.digest = Digest(other.keys);
        const auto why = Compatibility(host, other);
        Check(why.find(field.words) != std::string::npos, (std::string("the reason for ") + field.key + " is in plain words").c_str());
        size_t others = 0;
        for (const auto& f : fields) others += f.key != std::string(field.key) && why.find(f.words) != std::string::npos;
        Check(others == 0 && why.find(field.key) == std::string::npos, (std::string("the reason for ") + field.key + " names no other field").c_str());
    }
    guest.keys["platform"] = "windows";
    guest.keys["xbox_cache_fingerprint"] = "other cache";
    guest.digest = Digest(guest.keys);
    Packet p;
    Check(Parses(EncodeHello(guest), p, 0), "the mismatching HELLO still encodes");
    const auto reason = Compatibility(host, p.hello);
    Check(reason == "Windows and Linux can't play each other yet; different game files (your game dump differs)",
          "two differing fields are both named, system first");
    Check(reason.find("settings") == std::string::npos && reason.find("mods") == std::string::npos, "the reason does not blame settings or mods");
    Check(Differing(host, guest.keys) == "platform, xbox_cache_fingerprint", "differing keys are sorted");
    guest.keys.erase("build_id");
    Check(Differing(host, guest.keys).find("build_id") != std::string::npos, "a missing key counts as differing");
    Hello extra = p.hello;
    extra.keys = host;
    extra.keys["something_new"] = "1";
    extra.digest = Digest(extra.keys);
    Check(Compatibility(host, extra) == "something_new", "a key this build does not know is named as it is");
    Check(Digest(host) != Digest(guest.keys) && Digest(host) == Digest(Keys(host)), "the digest follows the values");
    Hello old = guest;
    old.protocol = kProtocol + 1;
    Check(Compatibility(host, old) == kProtocolRefusal, "a protocol mismatch is refused with the version message");
    Check(ProtocolRefusal(old) == kProtocolRefusal && ProtocolRefusal(guest).empty(), "only another protocol is a protocol refusal");
    Check(std::string(kProtocolRefusal) == "The other player runs an OnlineShao version that can't connect to yours.", "the refusal's words");
    Check(kProtocol == 3, "the protocol with the MISMATCH, AGREE and DECLINE messages is 3");
    Reject reject{Compatibility(host, p.hello)};
    Check(Parses(EncodeReject(reject), p, 0) && p.reject.reason.find("Windows and Linux") != std::string::npos, "the REJECT carries the words");
}

void Hashes() {
    Lockstep a(0, 2), b(1, 2);
    a.SetHash(60, 0x1111);
    b.SetHash(60, 0x1111);
    Exchange(a, b, true);
    Exchange(b, a, true);
    Mismatch m;
    Check(!a.TakeMismatch(m) && !b.TakeMismatch(m), "equal hashes are no mismatch");
    a.SetHash(120, 0xAAAA);
    b.SetHash(120, 0xBBBB);
    Exchange(a, b, true);
    Exchange(b, a, true);
    Check(a.TakeMismatch(m) && m.frame == 120 && m.local == 0xAAAA && m.remote == 0xBBBB, "a mismatch names the frame and both hashes");
    Check(!a.TakeMismatch(m), "a mismatch is reported once");
    Check(b.TakeMismatch(m) && m.frame == 120 && m.local == 0xBBBB && m.remote == 0xAAAA, "the other side sees the same frame");
}

void Waiting() {
    Lockstep a(0, 2);
    FrameSample out;
    Check(a.WaitFor(5, out, std::chrono::milliseconds(20)) == Wait::Timeout, "waiting for a frame that never comes times out");
    Check(a.WaitFor(1, out, std::chrono::milliseconds(0)) == Wait::Ready, "a frame below the delay is ready");
    a.Close();
    Check(a.Closed() && a.WaitFor(5, out, std::chrono::seconds(5)) == Wait::Closed, "a closed session ends the wait");
    Check(a.WaitFor(0, out, std::chrono::seconds(5)) == Wait::Ready, "known frames stay available after a BYE");
}

// The round trip is display only: unknown until an ack of a frame this side sent comes back, then never negative.
void Ping() {
    Lockstep a(0, 2), b(1, 2);
    Check(a.PingMs() == -1 && b.PingMs() == -1, "the ping is unknown before any ack");
    a.AddLocal(0, PadA(0));
    b.AddLocal(0, PadB(0));
    Exchange(a, b, true);
    Check(b.PingMs() == -1, "a datagram without an ack of our frame measures nothing");
    Exchange(b, a, true);  // carries b's ack of a's frame 2
    Check(a.PingMs() >= 0, "the ack of a sent frame gives a ping");
}

// Friend-code games may differ: the fields, in plain words, in a fixed order, and the three new messages.
void MismatchFields() {
    Keys host = {{"build_id", "0.6.0-online.4+abc"}, {"platform", "linux"}, {"mods_fingerprint", "off"}, {"xbox_cache_fingerprint", "cache"}};
    Hello guest;
    guest.keys = host;
    guest.digest = Digest(host);
    Check(DifferingFields(host, guest).empty(), "equal copies have no differing field");
    guest.keys["xbox_cache_fingerprint"] = "other";
    guest.keys["platform"] = "windows";
    guest.keys["build_id"] = "0.6.0-online.3+abc";
    guest.digest = Digest(guest.keys);
    const auto fields = DifferingFields(host, guest);
    Check(fields == std::vector<std::string>({"build_id", "platform", "xbox_cache_fingerprint"}), "the differing fields come in a fixed order");
    Check(WordsList(fields) == "a different OnlineShao build; Windows and Linux; different game files", "the fields in plain words");
    guest.keys.erase("platform");
    guest.keys["zzz_new"] = "1";
    guest.digest = Digest(guest.keys);
    const auto more = DifferingFields(host, guest);
    Check(more == std::vector<std::string>({"build_id", "platform", "xbox_cache_fingerprint", "zzz_new"}), "a missing key differs and an unknown key is last");
    Check(Words("zzz_new") == "zzz_new", "an unknown key is named as it is");
    Hello stale = guest;
    stale.keys = host;
    Check(DifferingFields(host, stale) == std::vector<std::string>({"digest"}), "a digest that disagrees with equal keys is named");

    Packet p;
    Differences sent;
    sent.fields = fields;
    Check(Parses(EncodeMismatch(sent), p, 0) && p.type == Type::Mismatch && p.differences.fields == fields, "MISMATCH round trip");
    Check(Parses(EncodeMismatch(Differences{}), p, 0) && p.type == Type::Mismatch && p.differences.fields.empty(), "an empty MISMATCH means the copies agree");
    Check(Parses(EncodeAgree(), p, 0) && p.type == Type::Agree, "AGREE round trip");
    Check(Parses(EncodeDecline(), p, 0) && p.type == Type::Decline, "DECLINE round trip");
    auto long_agree = EncodeAgree();
    long_agree.push_back(0);
    Check(Rejects(long_agree), "AGREE with trailing bytes is rejected");
    auto short_mismatch = EncodeMismatch(sent);
    short_mismatch.pop_back();
    Check(Rejects(short_mismatch), "a cut MISMATCH is rejected");
    auto many = EncodeMismatch(Differences{});
    many[5] = uint8_t(kMaxKeys + 1);
    Check(Rejects(many), "a MISMATCH with too many fields is rejected");
}

// Both agree, one declines, nobody answers, a decline after agreeing.
void AgreementStates() {
    using Clock = Agreement::Clock;
    const auto t0 = Clock::now();
    {
        Agreement a(t0);
        Check(a.Poll(t0) == Verdict::Waiting, "a fresh choice waits");
        a.Local(true);
        Check(a.Poll(t0) == Verdict::Waiting && a.LocalAgreed() && !a.PeerAgreed(), "one agreement is not enough");
        a.Peer(true);
        Check(a.Poll(t0) == Verdict::Go, "both agreeing goes on");
        a.Peer(false);
        a.Local(false);
        Check(a.Poll(t0 + std::chrono::hours(1)) == Verdict::Go, "a verdict stays once decided");
    }
    {
        Agreement a(t0);
        a.Peer(true);
        a.Local(true);
        Check(a.Poll(t0) == Verdict::Go, "the order of the two answers does not matter");
    }
    {
        Agreement a(t0);
        a.Local(true);
        a.Peer(false);
        Check(a.Poll(t0) == Verdict::PeerDeclined, "the other player's decline ends it");
    }
    {
        Agreement a(t0);
        a.Peer(true);
        a.Local(false);
        Check(a.Poll(t0) == Verdict::LocalDeclined, "our own decline ends it");
    }
    {
        Agreement a(t0);
        a.Local(true);
        a.Local(false);
        Check(a.Poll(t0) == Verdict::LocalDeclined, "a decline after agreeing counts");
        Agreement b(t0);
        b.Peer(true);
        b.Peer(false);
        Check(b.Poll(t0) == Verdict::PeerDeclined, "the other player's decline after agreeing counts");
    }
    {
        Agreement a(t0);
        a.Local(true);
        Check(a.Poll(t0 + kAgreeWait - std::chrono::milliseconds(1)) == Verdict::Waiting, "before 60 s it still waits");
        Check(a.Poll(t0 + kAgreeWait) == Verdict::TimedOut, "no answer in 60 s ends it");
        a.Peer(true);
        Check(a.Poll(t0 + kAgreeWait) == Verdict::TimedOut, "a late answer does not revive it");
    }
    Check(kAgreeWait == std::chrono::seconds(60), "the wait is 60 s");
}
}  // namespace

int main() {
    Hello peer{};
    const Keys full{{"versus_roster", "all"}};
    Check(RosterRefusal({},peer).empty(),"default rosters remain compatible");
    Check(!RosterRefusal(full,peer).empty(),"unlocked host refuses default guest");
    peer.keys=full;
    Check(!RosterRefusal({},peer).empty(),"default host refuses unlocked guest");
    Check(RosterRefusal(full,peer).empty(),"both players opted in");
    RoundTrips();
    Rejections();
    Redundancy();
    AckIsContiguous();
    DelaySchedule();
    Compatibility_();
    MismatchFields();
    AgreementStates();
    Hashes();
    Waiting();
    Ping();
    if (failures) { std::printf("%u failures\n", failures); return 1; }
    std::printf("ok\n");
    return 0;
}
