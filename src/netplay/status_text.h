#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

// The words of the in-game online status line and the round-trip measurement behind its ping. Pure code: no sockets, no guest
// memory, no ImGui. Host side only; nothing here is read by the game (docs/NETPLAY.md, determinism).
namespace openshao::netplay::status {
// The frame boundary waits this long for the peer before the status line says so (the same 250 ms as the log warning).
inline constexpr int kWaitWarnMs = 250;
// The frame boundary gives up on the peer after this long (session.cpp, 10 s without a datagram).
inline constexpr int kWaitLimitSeconds = 10;

struct View {
    int player = 1;            // 1 for the host, 2 for the guest
    bool relay = false;        // the datagrams go through the server's relay, not straight to the peer
    int ping_ms = -1;          // the measured round trip, -1 while unknown
    unsigned delay = 0;        // input delay in frames
    int waited_ms = 0;         // how long the frame boundary has waited for the peer's input; 0 when it is not waiting
    uint32_t desync_frame = 0; // the first frame whose hashes differed; 0 for none
    bool unchecked = false;    // the copies differ and both players chose Play anyway
};
// "Online · P1 · direct · ping 42 ms · delay 2" ("ping --" while unknown), then " · unchecked" for an unchecked session.
std::string Summary(const View& view);
// "Waiting for the other player... 3 s" once waited_ms passed kWaitWarnMs; otherwise empty. The seconds count up to
// kWaitLimitSeconds and stay there.
std::string Waiting(int waited_ms);
// "desync at frame 600", or empty for frame 0.
std::string Desync(uint32_t frame);

// The round trip, measured from the INPUT datagrams that already flow, without adding a field to the wire format: the time
// from the first send of a local frame to the peer's ack of it, as the smallest of the last kWindow samples. The peer acks
// in its own next datagram (every frame of its own, or its 16 ms resend), so one sample is the round trip plus up to about a
// frame; the minimum drops most of that. Times are milliseconds on any steady clock.
class PingMeter {
public:
    static constexpr size_t kWindow = 16;
    // Local frame `frame` went into the first datagram (it was scheduled at the frame boundary).
    // Inline, so the targets that link only lockstep.cpp need no new source.
    void Sent(uint32_t frame, int64_t now_ms) {
        if (!pending_.empty() && frame <= pending_.back().frame) return;  // only new frames count, not resends
        pending_.push_back({frame, now_ms});
        while (pending_.size() > 64) pending_.pop_front();  // a peer that never acks must not grow this
    }
    // The peer's INPUT said every local frame below `ack` arrived.
    void Acked(uint32_t ack, int64_t now_ms) {
        bool any = false;
        int64_t best = 0;
        while (!pending_.empty() && pending_.front().frame < ack) {
            const int64_t sample = std::max<int64_t>(0, now_ms - pending_.front().sent_ms);
            best = any ? std::min(best, sample) : sample;  // several frames acked at once: the newest one is the fair sample
            any = true;
            pending_.pop_front();
        }
        if (!any) return;
        samples_.push_back(best);
        while (samples_.size() > kWindow) samples_.pop_front();
    }
    int Ms() const {  // -1 while no frame was acked
        if (samples_.empty()) return -1;
        return int(*std::min_element(samples_.begin(), samples_.end()));
    }
private:
    struct Pending { uint32_t frame; int64_t sent_ms; };
    std::deque<Pending> pending_;
    std::deque<int64_t> samples_;
};
}  // namespace openshao::netplay::status
