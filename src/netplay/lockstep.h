#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "netplay/frame_input.h"
#include "netplay/status_text.h"

// Wire format and delay-based lockstep state of an online session. Pure code: no sockets, no guest memory.
// All integers are little endian; every datagram starts with kMagic and a u8 Type.
namespace openshao::netplay::lockstep {
inline constexpr char kMagic[4] = {'O', 'S', 'N', '1'};
// 2: the compatibility keys are the build, the system and the game files (no settings), and ACCEPT carries the host's rules.
inline constexpr uint32_t kProtocol = 2;
inline constexpr size_t kMaxFrames = 32;     // samples in one INPUT
inline constexpr size_t kMaxKeys = 16;       // compatibility keys in one HELLO
inline constexpr size_t kMaxText = 256;      // longest key, value or reason
inline constexpr unsigned kMinDelay = 1, kMaxDelay = 8;
enum class Type : uint8_t { Hello = 1, Accept = 2, Reject = 3, Input = 4, Bye = 5 };

using Keys = std::map<std::string, std::string>;
struct Hello {
    uint32_t protocol = kProtocol;
    uint64_t digest = 0;   // Digest(keys)
    std::string saves;     // save folder fingerprint: compared for a warning only
    Keys keys;             // the values behind the digest, so the host can name the differing ones
};
struct Accept {
    uint32_t session = 0, seed = 0;
    uint8_t delay = 0;
    std::string saves;     // the host's save folder fingerprint
    Keys rules;            // the host's simulation-affecting settings (session_rules.h): both players play with them
};
struct Reject { std::string reason; };
struct Input {
    uint32_t session = 0;
    uint32_t first_frame = 0;
    std::vector<PadSample> samples;  // frames first_frame ... first_frame + size - 1 of the sender's player
    uint32_t ack = 0;                // every frame of the receiver's player below this one has arrived
    uint32_t hash_frame = 0;         // 0: no hash
    uint64_t hash = 0;
};
struct Bye { uint32_t session = 0; };
// A decoded datagram: `type` says which member is filled.
struct Packet {
    Type type = Type::Bye;
    Hello hello;
    Accept accept;
    Reject reject;
    Input input;
    Bye bye;
};

std::vector<uint8_t> EncodeHello(const Hello& hello);
std::vector<uint8_t> EncodeAccept(const Accept& accept);
std::vector<uint8_t> EncodeReject(const Reject& reject);
std::vector<uint8_t> EncodeInput(const Input& input);
std::vector<uint8_t> EncodeBye(const Bye& bye);
// Rejects a wrong magic, an unknown type, a count over kMaxFrames, a short or long datagram, a failed sample
// decode, and an INPUT or BYE whose session differs from `session`. Never reads past `size`.
bool Parse(const uint8_t* data, size_t size, uint32_t session, Packet& out);

// XXH64 over the sorted "key=value" lines.
uint64_t Digest(const Keys& keys);
// The keys whose value differs or is missing on one side, sorted, joined by ", ". Empty when equal.
std::string Differing(const Keys& mine, const Keys& theirs);
// What a REJECT of this HELLO says, or an empty string when the HELLO is compatible with `mine`.
std::string Compatibility(const Keys& mine, const Hello& theirs);
// The value of the "mods_fingerprint" key in an online session: mods are never loaded online, so every honest build sends this.
inline constexpr const char* kNoMods = "off";
// What a REJECT says when the HELLO carries a "mods_fingerprint" other than kNoMods (an older or modified build that runs
// mods online), or an empty string. A HELLO without the key is not refused here: Compatibility compares what both sides list.
std::string ModsRefusal(const Hello& theirs);

struct Mismatch { uint32_t frame = 0; uint64_t local = 0, remote = 0; };
enum class Wait { Ready, Timeout, Closed };

// The inputs of two players. Player `local_player` (0 or 1) is this side. A sample taken at frame boundary F
// is scheduled for frame F + delay; frames below the delay are neutral for both. Thread safe: the frame
// boundary thread and the network thread share one instance.
class Lockstep {
public:
    Lockstep(unsigned local_player, unsigned delay);
    unsigned Delay() const { return delay_; }
    unsigned LocalPlayer() const { return player_; }
    // The local pad sampled at frame boundary `boundary`. Boundaries must come in order.
    void AddLocal(uint32_t boundary, const PadSample& sample);
    // The merged sample of `frame` (ports 0 and 1 connected, 2 and 3 empty), once both players' inputs are known.
    bool Merged(uint32_t frame, FrameSample& out);
    // Blocks until Merged(frame) holds, the peer left, or `limit` passed.
    Wait WaitFor(uint32_t frame, FrameSample& out, std::chrono::milliseconds limit);
    // The datagram to send now: every local frame the peer has not acked, at most kMaxFrames, the newest hash.
    Input MakeInput(uint32_t session);
    // Feeds a datagram of the peer. Returns false when it taught nothing (all frames known).
    bool Receive(const Input& input);
    void SetHash(uint32_t frame, uint64_t hash);
    bool TakeMismatch(Mismatch& out);  // true once, for the first mismatch
    uint64_t Compared() const;         // frames whose local and remote hashes have been compared
    void Close();                      // the peer said BYE, or we stop
    bool Closed() const;
    void Heard();                      // any valid datagram of the peer arrived
    std::chrono::milliseconds SinceHeard() const;
    // Frame advantage: true when this side has been more than one frame ahead of the peer's ack, on average.
    bool Slow(uint32_t boundary);
    uint32_t PeerAck() const;
    uint32_t RemoteNext() const;  // every remote frame below this one is known
    // The measured round trip in ms (status::PingMeter, fed by AddLocal and the acks of Receive), -1 while unknown. Lock free,
    // so the status line can read it from the render thread; nothing in the lockstep logic reads it.
    int PingMs() const { return ping_ms_.load(std::memory_order_relaxed); }
private:
    bool MergedLocked(uint32_t frame, FrameSample& out) const;
    void CompareLocked();
    unsigned player_, delay_;
    mutable std::mutex lock_;
    std::condition_variable cv_;
    std::map<uint32_t, PadSample> local_, remote_;
    status::PingMeter ping_;      // under lock_; display only
    std::atomic<int> ping_ms_{-1};  // ping_.Ms(), republished after each sample
    uint32_t local_next_;   // the next frame AddLocal schedules
    uint32_t remote_next_;  // contiguous frames known: [0, remote_next_)
    uint32_t peer_ack_ = 0;
    bool closed_ = false;
    std::chrono::steady_clock::time_point heard_;
    double advantage_ = 0;
    uint32_t hash_frame_ = 0;
    uint64_t hash_ = 0;
    std::map<uint32_t, uint64_t> local_hashes_, remote_hashes_;
    uint64_t compared_ = 0;
    bool mismatched_ = false, mismatch_taken_ = false;
    Mismatch mismatch_;
};
}  // namespace openshao::netplay::lockstep
