#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

// The pieces of the session audio path that need no mixer: how many output frames one game frame renders, and the ring
// that carries the rendered audio to the sound device.
//
// In a session the mixer renders at the frame boundary, never on the device thread, so voice state (position, playing,
// packet consumption) depends only on the frame count. The device thread only copies from the ring.
namespace openshao::netplay::audio_frames {
inline constexpr uint32_t kBoundariesPerSecond = 60;
// The ring holds about this many game frames; older audio is dropped. Latency is therefore at most this many frames.
inline constexpr uint32_t kRingBoundaries = 8;

// Output frames per game frame, exact: boundary n renders floor(n * rate / 60) - floor((n - 1) * rate / 60) frames, so 60
// boundaries always total one second (800 each at 48000 Hz, 735 at 44100 Hz, 367 or 368 at 22050 Hz).
class FrameAccumulator {
public:
    explicit FrameAccumulator(uint32_t rate, uint32_t per_second = kBoundariesPerSecond)
        : rate_(rate), per_second_(per_second ? per_second : 1) {}
    // The frames of the next boundary.
    uint32_t Next() {
        const uint64_t before = boundaries_ * rate_ / per_second_;
        ++boundaries_;
        return uint32_t(boundaries_ * rate_ / per_second_ - before);
    }
    void Reset() { boundaries_ = 0; }
    uint64_t Boundaries() const { return boundaries_; }
private:
    uint64_t boundaries_ = 0;
    uint32_t rate_;
    uint32_t per_second_;
};

// Interleaved float frames pushed by the boundary and read by the device thread. Each push keeps its channel count: a
// device that changed its layout meanwhile gets silence for the audio of the old layout instead of garbage. The reader
// takes only its own lock, held for a copy, and nothing it does reaches what the writer rendered.
class PcmRing {
public:
    explicit PcmRing(size_t max_frames) : max_frames_(max_frames) {}

    // Appends frames; if the ring then holds more than its limit the oldest frames are dropped.
    void Push(uint32_t channels, const float* pcm, uint32_t frames) {
        if (!channels || !frames) return;
        std::lock_guard<std::mutex> lock(lock_);
        Block block;
        block.channels = channels;
        block.pcm.assign(pcm, pcm + size_t(frames) * channels);
        blocks_.push_back(std::move(block));
        frames_ += frames;
        size_t excess = frames_ > max_frames_ ? frames_ - max_frames_ : 0;
        while (excess && !blocks_.empty()) {
            Block& oldest = blocks_.front();
            const size_t drop = std::min(oldest.Frames() - oldest.at, excess);
            oldest.at += drop;
            frames_ -= drop;
            dropped_ += drop;
            excess -= drop;
            if (oldest.at == oldest.Frames()) blocks_.pop_front();
        }
    }

    // Fills `frames` frames of `channels` channels: the oldest audio first, silence once the ring runs out.
    void Read(float* out, uint32_t frames, uint32_t channels) {
        std::lock_guard<std::mutex> lock(lock_);
        uint32_t done = 0;
        while (done < frames && !blocks_.empty()) {
            Block& oldest = blocks_.front();
            const uint32_t n = uint32_t(std::min<size_t>(oldest.Frames() - oldest.at, frames - done));
            float* to = out + size_t(done) * channels;
            if (oldest.channels == channels)
                std::memcpy(to, oldest.pcm.data() + oldest.at * channels, size_t(n) * channels * sizeof(float));
            else
                std::fill(to, to + size_t(n) * channels, 0.0f);
            oldest.at += n;
            frames_ -= n;
            done += n;
            if (oldest.at == oldest.Frames()) blocks_.pop_front();
        }
        std::fill(out + size_t(done) * channels, out + size_t(frames) * channels, 0.0f);
        underrun_ += frames - done;
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(lock_);
        blocks_.clear();
        frames_ = 0;
    }
    size_t Frames() const { std::lock_guard<std::mutex> lock(lock_); return frames_; }
    uint64_t Dropped() const { std::lock_guard<std::mutex> lock(lock_); return dropped_; }
    uint64_t Underrun() const { std::lock_guard<std::mutex> lock(lock_); return underrun_; }

private:
    struct Block {
        uint32_t channels = 0;
        std::vector<float> pcm;
        size_t at = 0;  // frames already read or dropped
        size_t Frames() const { return pcm.size() / channels; }
    };
    mutable std::mutex lock_;
    std::deque<Block> blocks_;
    size_t max_frames_;
    size_t frames_ = 0;
    uint64_t dropped_ = 0, underrun_ = 0;
};
}  // namespace openshao::netplay::audio_frames
