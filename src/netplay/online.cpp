#include "netplay/online.h"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>

namespace openshao::netplay::online {
namespace {
constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
}

bool NormalizeCode(const std::string& text, std::string& code) {
    code.clear();
    std::string out;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '-' || c == '\r' || c == '\n') continue;
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
        if (c == 'O') c = '0';
        else if (c == 'I' || c == 'L') c = '1';
        bool known = false;
        for (const char* a = kAlphabet; *a; ++a) known = known || *a == c;
        if (!known) return false;
        out += c;
        if (out.size() > kCodeLength) return false;
    }
    if (out.size() != kCodeLength) return false;
    code = out;
    return true;
}

unsigned AutoDelay(int round_trip_ms, int jitter_ms) {
    if (round_trip_ms < 0) return 2;
    const int budget = std::min(round_trip_ms, 1000) + std::clamp(jitter_ms, 0, 1000);
    constexpr int boundaries[] = {20, 40, 60, 80, 110, 140, 170};
    unsigned frames = 1;
    for (int boundary : boundaries) frames += budget >= boundary;
    return frames;
}

int PeerTiming::Next(int elapsed) {
    if (issued == Count || Done(elapsed) || elapsed < next_send) return -1;
    next_send = elapsed + 60;
    sent[issued] = elapsed;
    return int(issued++);
}

void PeerTiming::Reply(unsigned slot, int elapsed) {
    if (slot >= issued || sent[slot] < 0 || elapsed < sent[slot] || Done(elapsed)) return;
    samples[received++] = elapsed - sent[slot];
    sent[slot] = -1;
}

bool PeerTiming::Done(int elapsed) const {
    return received == Count || elapsed >= WindowMs;
}

unsigned PeerTiming::Delay(int fallback_ms) const {
    if (!received) return AutoDelay(fallback_ms);
    auto sorted = samples;
    std::sort(sorted.begin(), sorted.begin() + received);
    const int median = sorted[received / 2];
    // Median absolute deviation keeps one delayed datagram from dominating the estimate.
    for (unsigned i = 0; i < received; ++i) sorted[i] = std::abs(sorted[i] - median);
    std::sort(sorted.begin(), sorted.begin() + received);
    return AutoDelay(median, sorted[received / 2]);
}

std::string CompatKey(const lockstep::Keys& keys) {
    lockstep::Keys all = keys;
    all["protocol"] = std::to_string(lockstep::kProtocol);
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016" PRIx64, lockstep::Digest(all));
    return std::string("osh-") + hex;
}

std::string ServerKeyFor(bool quick_play, const lockstep::Keys& keys) {
    if (!quick_play) return {};
    auto pool = keys;
    pool.erase("platform");
    pool.erase("build_id");
    // Older Quick play clients skip negotiation. Keep them out of this pool.
    pool["quick_check"] = "1";
    return CompatKey(pool);
}

QuickPlayChoice DecideQuickPlay(const std::vector<RoomEntry>& rooms, const std::function<JoinOutcome(uint64_t)>& try_join) {
    QuickPlayChoice choice;
    for (const auto& room : rooms) {
        if (room.members >= room.capacity) continue;
        ++choice.tried;
        switch (try_join(room.id)) {
        case JoinOutcome::Joined:
            choice.joined = true;
            choice.room = room.id;
            return choice;
        case JoinOutcome::Incompatible: ++choice.incompatible; break;
        case JoinOutcome::Lost: choice.lost = true; return choice;
        case JoinOutcome::Gone: break;
        }
    }
    return choice;
}
}  // namespace openshao::netplay::online
