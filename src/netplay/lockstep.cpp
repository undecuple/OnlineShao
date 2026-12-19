#include "netplay/lockstep.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <utility>
#include "netplay/state_hash.h"

namespace openshao::netplay::lockstep {
namespace {
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
struct Writer {
    std::vector<uint8_t> out;
    void U8(uint8_t v) { out.push_back(v); }
    void U16(uint16_t v) { U8(uint8_t(v)); U8(uint8_t(v >> 8)); }
    void U32(uint32_t v) { for (unsigned i = 0; i < 4; ++i) U8(uint8_t(v >> (8 * i))); }
    void U64(uint64_t v) { for (unsigned i = 0; i < 8; ++i) U8(uint8_t(v >> (8 * i))); }
    void Str(const std::string& s) {
        const size_t n = std::min(s.size(), kMaxText);
        U16(uint16_t(n));
        for (size_t i = 0; i < n; ++i) U8(uint8_t(s[i]));
    }
    explicit Writer(Type type) {
        for (char c : kMagic) U8(uint8_t(c));
        U8(uint8_t(type));
    }
};
// Every read checks the remaining length first, so a short datagram sets `ok` instead of reading past the end.
struct Reader {
    const uint8_t* p;
    size_t left;
    bool ok = true;
    const uint8_t* Bytes(size_t n) {
        if (!ok || n > left) { ok = false; return nullptr; }
        const uint8_t* at = p;
        p += n; left -= n;
        return at;
    }
    uint64_t Int(unsigned bytes) {
        const uint8_t* at = Bytes(bytes);
        uint64_t v = 0;
        if (at) for (unsigned i = 0; i < bytes; ++i) v |= uint64_t(at[i]) << (8 * i);
        return v;
    }
    uint8_t U8() { return uint8_t(Int(1)); }
    uint16_t U16() { return uint16_t(Int(2)); }
    uint32_t U32() { return uint32_t(Int(4)); }
    uint64_t U64() { return Int(8); }
    std::string Str() {
        const size_t n = U16();
        if (n > kMaxText) { ok = false; return {}; }
        const uint8_t* at = Bytes(n);
        return at ? std::string(reinterpret_cast<const char*>(at), n) : std::string();
    }
};
// One port through the frame codec of frame_input.h: the sample goes in port 0 of a frame, the others stay zero.
void PutSample(Writer& w, const PadSample& sample) {
    FrameSample frame{};
    frame[0] = sample;
    std::array<uint8_t, kFrameBytes> bytes{};
    Encode(frame, bytes.data());
    for (size_t i = 0; i < kPadBytes; ++i) w.U8(bytes[i]);
}
bool GetSample(const uint8_t* in, PadSample& sample) {
    std::array<uint8_t, kFrameBytes> bytes{};
    std::memcpy(bytes.data(), in, kPadBytes);
    FrameSample frame{};
    if (!Decode(bytes.data(), frame)) return false;
    sample = frame[0];
    return true;
}
}  // namespace

std::vector<uint8_t> EncodeHello(const Hello& hello) {
    Writer w(Type::Hello);
    w.U32(hello.protocol);
    w.U64(hello.digest);
    w.Str(hello.saves);
    const size_t count = std::min(hello.keys.size(), kMaxKeys);
    w.U8(uint8_t(count));
    size_t written = 0;
    for (const auto& [key, value] : hello.keys) {
        if (written++ == count) break;
        w.Str(key);
        w.Str(value);
    }
    w.U8(hello.stage);
    return w.out;
}
std::vector<uint8_t> EncodeAccept(const Accept& accept) {
    Writer w(Type::Accept);
    w.U32(accept.session);
    w.U32(accept.seed);
    w.U8(accept.delay);
    w.Str(accept.saves);
    const size_t count = std::min(accept.rules.size(), kMaxKeys);
    w.U8(uint8_t(count));
    size_t written = 0;
    for (const auto& [key, value] : accept.rules) {
        if (written++ == count) break;
        w.Str(key);
        w.Str(value);
    }
    return w.out;
}
std::vector<uint8_t> EncodeReject(const Reject& reject) {
    Writer w(Type::Reject);
    w.Str(reject.reason);
    return w.out;
}
std::vector<uint8_t> EncodeMismatch(const Differences& differences) {
    Writer w(Type::Mismatch);
    const size_t count = std::min(differences.fields.size(), kMaxKeys);
    w.U8(uint8_t(count));
    for (size_t i = 0; i < count; ++i) w.Str(differences.fields[i]);
    return w.out;
}
std::vector<uint8_t> EncodeAgree() { return Writer(Type::Agree).out; }
std::vector<uint8_t> EncodeDecline() { return Writer(Type::Decline).out; }
std::vector<uint8_t> EncodeInput(const Input& input) {
    Writer w(Type::Input);
    w.U32(input.session);
    w.U32(input.first_frame);
    const size_t count = std::min(input.samples.size(), kMaxFrames);
    w.U8(uint8_t(count));
    for (size_t i = 0; i < count; ++i) PutSample(w, input.samples[i]);
    w.U32(input.ack);
    w.U32(input.hash_frame);
    w.U64(input.hash);
    return w.out;
}
std::vector<uint8_t> EncodeBye(const Bye& bye) {
    Writer w(Type::Bye);
    w.U32(bye.session);
    return w.out;
}

bool Parse(const uint8_t* data, size_t size, uint32_t session, Packet& out) {
    if (!data || size < 5 || std::memcmp(data, kMagic, 4) != 0) return false;
    Reader r{data + 5, size - 5};
    Packet packet;
    switch (data[4]) {
    case uint8_t(Type::Hello): {
        packet.type = Type::Hello;
        auto& h = packet.hello;
        h.protocol = r.U32();
        h.digest = r.U64();
        h.saves = r.Str();
        const unsigned count = r.U8();
        if (count > kMaxKeys) return false;
        for (unsigned i = 0; i < count && r.ok; ++i) {
            auto key = r.Str();
            auto value = r.Str();
            if (r.ok) h.keys[std::move(key)] = std::move(value);
        }
        h.stage = r.U8();
        if (h.stage != kStageBoot && h.stage != kStageCheck) return false;
        break;
    }
    case uint8_t(Type::Accept): {
        packet.type = Type::Accept;
        auto& a = packet.accept;
        a.session = r.U32();
        a.seed = r.U32();
        a.delay = r.U8();
        a.saves = r.Str();
        const unsigned count = r.U8();
        if (count > kMaxKeys) return false;
        for (unsigned i = 0; i < count && r.ok; ++i) {
            auto key = r.Str();
            auto value = r.Str();
            if (r.ok) a.rules[std::move(key)] = std::move(value);
        }
        if (a.delay < kMinDelay || a.delay > kMaxDelay) return false;
        break;
    }
    case uint8_t(Type::Reject):
        packet.type = Type::Reject;
        packet.reject.reason = r.Str();
        break;
    case uint8_t(Type::Mismatch): {
        packet.type = Type::Mismatch;
        const unsigned count = r.U8();
        if (count > kMaxKeys) return false;
        for (unsigned i = 0; i < count && r.ok; ++i) {
            auto field = r.Str();
            if (r.ok) packet.differences.fields.push_back(std::move(field));
        }
        break;
    }
    case uint8_t(Type::Agree):
        packet.type = Type::Agree;
        break;
    case uint8_t(Type::Decline):
        packet.type = Type::Decline;
        break;
    case uint8_t(Type::Input): {
        packet.type = Type::Input;
        auto& in = packet.input;
        in.session = r.U32();
        if (!r.ok || in.session != session) return false;
        in.first_frame = r.U32();
        const unsigned count = r.U8();
        if (count > kMaxFrames) return false;
        const uint8_t* samples = r.Bytes(size_t(count) * kPadBytes);
        in.ack = r.U32();
        in.hash_frame = r.U32();
        in.hash = r.U64();
        if (!r.ok) return false;
        in.samples.resize(count);
        for (unsigned i = 0; i < count; ++i)
            if (!GetSample(samples + size_t(i) * kPadBytes, in.samples[i])) return false;
        break;
    }
    case uint8_t(Type::Bye):
        packet.type = Type::Bye;
        packet.bye.session = r.U32();
        if (!r.ok || packet.bye.session != session) return false;
        break;
    default:
        return false;
    }
    if (!r.ok || r.left != 0) return false;
    out = std::move(packet);
    return true;
}

uint64_t Digest(const Keys& keys) {
    std::string text;
    for (const auto& [key, value] : keys) text += key + '=' + value + '\n';
    return Xxh64(text.data(), text.size());
}
static std::set<std::string> DifferingSet(const Keys& mine, const Keys& theirs) {
    std::set<std::string> names;
    for (const auto& [key, value] : mine) {
        const auto it = theirs.find(key);
        if (it == theirs.end() || it->second != value) names.insert(key);
    }
    for (const auto& [key, value] : theirs) if (!mine.count(key)) names.insert(key);
    return names;
}
std::string Differing(const Keys& mine, const Keys& theirs) {
    std::string joined;
    for (const auto& name : DifferingSet(mine, theirs)) joined += (joined.empty() ? "" : ", ") + name;
    return joined;
}
static std::string DescribeDifference(const std::string& key) {
    if (key == "build_id") return "a different OnlineShao build";
    if (key == "platform") return "Windows and Linux can't play each other yet";
    if (key == "xbox_cache_fingerprint") return "different game files (your game dump differs)";
    if (key == "guest_quantum") return "a different timing setup (the guest quantum)";
    if (key == "mods_fingerprint") return "mods, which are off for online play";
    return key;  // a key this build does not know: the name is all there is
}
std::string Compatibility(const Keys& mine, const Hello& theirs) {
    if (theirs.protocol != kProtocol) return ProtocolRefusal(theirs);
    if (theirs.digest == Digest(mine)) return {};
    auto names = DifferingSet(mine, theirs.keys);
    if (names.empty()) return "the compatibility digest differs";
    // Known fields first, in a fixed order, then whatever else differs by its key name.
    std::string reason;
    for (const char* known : {"build_id", "platform", "xbox_cache_fingerprint", "guest_quantum", "mods_fingerprint"})
        if (names.erase(known)) reason += (reason.empty() ? "" : "; ") + DescribeDifference(known);
    for (const auto& name : names) reason += (reason.empty() ? "" : "; ") + DescribeDifference(name);
    return reason;
}
std::string ProtocolRefusal(const Hello& theirs) {
    return theirs.protocol == kProtocol ? std::string() : std::string(kProtocolRefusal);
}
std::vector<std::string> DifferingFields(const Keys& mine, const Hello& theirs) {
    auto names = DifferingSet(mine, theirs.keys);
    std::vector<std::string> fields;
    for (const char* known : {"build_id", "platform", "xbox_cache_fingerprint", "guest_quantum", "mods_fingerprint"})
        if (names.erase(known)) fields.push_back(known);
    for (const auto& name : names) fields.push_back(name);
    if (fields.empty() && theirs.digest != Digest(mine)) fields.push_back("digest");
    return fields;
}
std::string Words(const std::string& field) {
    if (field == "build_id") return "a different OnlineShao build";
    if (field == "platform") return "Windows and Linux";
    if (field == "xbox_cache_fingerprint") return "different game files";
    if (field == "guest_quantum") return "a different timing setup";
    if (field == "mods_fingerprint") return "mods";
    if (field == "digest") return "different settings that could not be named";
    return field;
}
std::string WordsList(const std::vector<std::string>& fields) {
    std::string text;
    for (const auto& field : fields) text += (text.empty() ? "" : "; ") + Words(field);
    return text;
}
std::string RosterRefusal(const Keys& mine, const Hello& theirs) {
    const auto local = mine.find("versus_roster"), peer = theirs.keys.find("versus_roster");
    if (local == mine.end() && peer == theirs.keys.end()) return {};
    if (local != mine.end() && peer != theirs.keys.end() && local->second == "all" && peer->second == "all") return {};
    return kRosterMismatch;
}
std::string ModsRefusal(const Hello& theirs) {
    const auto found = theirs.keys.find("mods_fingerprint");
    if (found == theirs.keys.end() || found->second == kNoMods) return {};
    return "mods are turned off for online play, and the other player's game has mods loaded";
}

Lockstep::Lockstep(unsigned local_player, unsigned delay)
    : player_(local_player ? 1 : 0), delay_(std::clamp(delay, kMinDelay, kMaxDelay)),
      local_next_(delay_), remote_next_(delay_), heard_(std::chrono::steady_clock::now()) {}

void Lockstep::AddLocal(uint32_t boundary, const PadSample& sample) {
    std::lock_guard guard(lock_);
    const uint32_t frame = boundary + delay_;
    local_[frame] = sample;
    local_next_ = std::max(local_next_, frame + 1);
    ping_.Sent(frame, SteadyMs());
}

bool Lockstep::MergedLocked(uint32_t frame, FrameSample& out) const {
    PadSample neutral;
    neutral.connected = 1;
    PadSample mine = neutral, theirs = neutral;
    if (frame >= delay_) {
        const auto a = local_.find(frame), b = remote_.find(frame);
        if (a == local_.end() || b == remote_.end()) return false;
        mine = a->second;
        theirs = b->second;
    }
    mine.connected = theirs.connected = 1;
    FrameSample merged{};
    merged[player_] = mine;
    merged[1 - player_] = theirs;
    out = merged;
    return true;
}
bool Lockstep::Merged(uint32_t frame, FrameSample& out) {
    std::lock_guard guard(lock_);
    if (!MergedLocked(frame, out)) return false;
    // Frames before this one are done; the peer needs only the local frames it has not acked.
    local_.erase(local_.begin(), local_.lower_bound(std::min(frame, peer_ack_)));
    remote_.erase(remote_.begin(), remote_.lower_bound(frame));
    return true;
}
Wait Lockstep::WaitFor(uint32_t frame, FrameSample& out, std::chrono::milliseconds limit) {
    std::unique_lock guard(lock_);
    cv_.wait_for(guard, limit, [&] { return closed_ || MergedLocked(frame, out); });
    if (MergedLocked(frame, out)) {
        local_.erase(local_.begin(), local_.lower_bound(std::min(frame, peer_ack_)));
        remote_.erase(remote_.begin(), remote_.lower_bound(frame));
        return Wait::Ready;  // known input wins over a BYE: the peer's last frames still play
    }
    return closed_ ? Wait::Closed : Wait::Timeout;
}

Input Lockstep::MakeInput(uint32_t session) {
    std::lock_guard guard(lock_);
    Input input;
    input.session = session;
    const uint32_t first = std::min(std::max(peer_ack_, delay_), local_next_);
    input.first_frame = first;
    const size_t count = std::min<size_t>(kMaxFrames, local_next_ - first);
    for (size_t i = 0; i < count; ++i) {
        const auto it = local_.find(first + uint32_t(i));
        if (it == local_.end()) break;
        input.samples.push_back(it->second);
    }
    input.ack = remote_next_;
    input.hash_frame = hash_frame_;
    input.hash = hash_;
    return input;
}

bool Lockstep::Receive(const Input& input) {
    std::lock_guard guard(lock_);
    heard_ = std::chrono::steady_clock::now();
    peer_ack_ = std::max(peer_ack_, input.ack);
    // Display only (the status line): the time from sending a frame to its ack. Nothing below reads it.
    ping_.Acked(input.ack, SteadyMs());
    ping_ms_.store(ping_.Ms(), std::memory_order_relaxed);
    bool learned = false;
    for (size_t i = 0; i < input.samples.size() && i < kMaxFrames; ++i) {
        const uint32_t frame = input.first_frame + uint32_t(i);
        if (frame < remote_next_ || frame - remote_next_ >= 1024) continue;  // known, or absurdly far ahead
        learned |= remote_.emplace(frame, input.samples[i]).second;
    }
    while (remote_.count(remote_next_)) ++remote_next_;
    if (input.hash_frame) {
        remote_hashes_[input.hash_frame] = input.hash;
        CompareLocked();
    }
    if (learned) cv_.notify_all();
    return learned;
}

void Lockstep::CompareLocked() {
    for (auto it = local_hashes_.begin(); it != local_hashes_.end();) {
        const auto other = remote_hashes_.find(it->first);
        if (other == remote_hashes_.end()) { ++it; continue; }
        ++compared_;
        if (other->second != it->second && !mismatched_) {
            mismatched_ = true;
            mismatch_ = {it->first, it->second, other->second};
        }
        remote_hashes_.erase(other);
        it = local_hashes_.erase(it);
    }
    while (local_hashes_.size() > 16) local_hashes_.erase(local_hashes_.begin());
    while (remote_hashes_.size() > 16) remote_hashes_.erase(remote_hashes_.begin());
}
void Lockstep::SetHash(uint32_t frame, uint64_t hash) {
    if (!frame) return;  // frame 0 means "no hash" on the wire
    std::lock_guard guard(lock_);
    hash_frame_ = frame;
    hash_ = hash;
    local_hashes_[frame] = hash;
    CompareLocked();
}
uint64_t Lockstep::Compared() const {
    std::lock_guard guard(lock_);
    return compared_;
}
bool Lockstep::TakeMismatch(Mismatch& out) {
    std::lock_guard guard(lock_);
    if (!mismatched_ || mismatch_taken_) return false;
    mismatch_taken_ = true;
    out = mismatch_;
    return true;
}

void Lockstep::Close() {
    { std::lock_guard guard(lock_); closed_ = true; }
    cv_.notify_all();
}
bool Lockstep::Closed() const { std::lock_guard guard(lock_); return closed_; }
void Lockstep::Heard() { std::lock_guard guard(lock_); heard_ = std::chrono::steady_clock::now(); }
std::chrono::milliseconds Lockstep::SinceHeard() const {
    std::lock_guard guard(lock_);
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - heard_);
}
bool Lockstep::Slow(uint32_t) {
    std::lock_guard guard(lock_);
    // Local frames scheduled but not yet acked by the peer; an average over about 8 frames.
    const double ahead = local_next_ > peer_ack_ ? double(local_next_ - peer_ack_) : 0.0;
    advantage_ += (ahead - advantage_) / 8.0;
    return advantage_ > 1.0;
}
uint32_t Lockstep::PeerAck() const { std::lock_guard guard(lock_); return peer_ack_; }
uint32_t Lockstep::RemoteNext() const { std::lock_guard guard(lock_); return remote_next_; }
}  // namespace openshao::netplay::lockstep
