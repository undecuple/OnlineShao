#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>
#include "netplay/audio_frames.h"
#include "netplay/audio_session.h"

// The session audio path without the mixer: the per-boundary frame counts, the ring the device reads, and a fake voice of
// a fixed length standing in for the mixer. Two runs with the same boundary sequence must render the same data and end the
// voice on the same boundary, whatever the reader does.
using namespace openshao::netplay::audio_frames;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
void FrameCounts() {
    for (const uint32_t rate : {48000u, 44100u, 22050u, 11025u}) {
        FrameAccumulator accumulator(rate);
        uint64_t total = 0;
        bool each_near = true;
        for (uint32_t second = 1; second <= 5; ++second) {
            for (uint32_t boundary = 0; boundary < 60; ++boundary) {
                const uint32_t frames = accumulator.Next();
                total += frames;
                each_near &= frames == rate / 60 || frames == rate / 60 + 1;
            }
            Check(total == uint64_t(rate) * second, "60 boundaries total exactly one second of frames");
        }
        Check(each_near, "each boundary renders the rate over 60, rounded down or up");
        Check(accumulator.Boundaries() == 300, "the accumulator counts its boundaries");
    }
    FrameAccumulator at_48000(48000);
    bool all_800 = true;
    for (int i = 0; i < 600; ++i) all_800 &= at_48000.Next() == 800;
    Check(all_800, "48000 Hz renders 800 frames at every boundary");
    FrameAccumulator at_44100(44100);
    bool all_735 = true;
    for (int i = 0; i < 600; ++i) all_735 &= at_44100.Next() == 735;
    Check(all_735, "44100 Hz renders 735 frames at every boundary");
    FrameAccumulator half(22050);
    const uint32_t first = half.Next(), second = half.Next();
    Check(first == 367 && second == 368, "22050 Hz alternates 367 and 368 frames");
    half.Reset();
    Check(half.Boundaries() == 0 && half.Next() == 367, "Reset starts the count again");
}

std::vector<float> Ramp(uint32_t frames, uint32_t channels, float first) {
    std::vector<float> pcm(size_t(frames) * channels);
    for (uint32_t i = 0; i < frames; ++i)
        for (uint32_t c = 0; c < channels; ++c) pcm[size_t(i) * channels + c] = first + float(i) + float(c) / 8;
    return pcm;
}

void RingUnderrun() {
    PcmRing ring(6400);
    std::vector<float> out(2 * 100, 7.0f);
    ring.Read(out.data(), 100, 2);
    bool silent = true;
    for (float x : out) silent &= x == 0.0f;
    Check(silent, "an empty ring reads as silence");
    Check(ring.Underrun() == 100, "the ring counts the frames it ran short");

    const auto pcm = Ramp(40, 2, 1);
    ring.Push(2, pcm.data(), 40);
    out.assign(2 * 100, 7.0f);
    ring.Read(out.data(), 100, 2);
    Check(std::memcmp(out.data(), pcm.data(), pcm.size() * sizeof(float)) == 0, "a short ring reads what it holds first");
    silent = true;
    for (size_t i = pcm.size(); i < out.size(); ++i) silent &= out[i] == 0.0f;
    Check(silent, "and silence after it");
    Check(ring.Frames() == 0, "the ring is empty once it was read");
}

void RingOverflow() {
    PcmRing ring(800 * kRingBoundaries);
    for (int block = 0; block < 12; ++block) {
        const std::vector<float> pcm(800 * 2, float(block));
        ring.Push(2, pcm.data(), 800);
    }
    Check(ring.Frames() == 800 * kRingBoundaries, "the ring holds at most about 8 game frames");
    Check(ring.Dropped() == 4 * 800, "the oldest 4 game frames were dropped");
    std::vector<float> out(800 * 2);
    ring.Read(out.data(), 800, 2);
    Check(out.front() == 4.0f && out.back() == 4.0f, "the oldest audio left is read first");
    // A partial drop: 100 frames over the limit leave 700 of the oldest block.
    PcmRing partial(1000);
    const std::vector<float> a(800 * 2, 1.0f), b(300 * 2, 2.0f);
    partial.Push(2, a.data(), 800);
    partial.Push(2, b.data(), 300);
    Check(partial.Frames() == 1000 && partial.Dropped() == 100, "only the excess frames are dropped");
    std::vector<float> two(2 * 701);
    partial.Read(two.data(), 701, 2);
    Check(two[2 * 699] == 1.0f && two[2 * 700] == 2.0f, "the drop took the front of the oldest block");
}

void RingChannels() {
    PcmRing ring(6400);
    const auto six = Ramp(10, 6, 1), two = Ramp(10, 2, 100);
    ring.Push(6, six.data(), 10);
    ring.Push(2, two.data(), 10);
    std::vector<float> out(2 * 20, 7.0f);
    ring.Read(out.data(), 20, 2);
    bool old_silent = true;
    for (size_t i = 0; i < 20; ++i) old_silent &= out[i] == 0.0f;
    Check(old_silent, "audio of another channel layout reads as silence");
    Check(std::memcmp(out.data() + 20, two.data(), 20 * sizeof(float)) == 0, "audio of the asked layout follows intact");
    ring.Push(2, two.data(), 10);
    ring.Clear();
    Check(ring.Frames() == 0, "Clear empties the ring");
}

// A voice of fixed length, as the mixer renders one: its position moves only by what is rendered, and it stops at the end.
struct FakeMixer {
    uint64_t length;
    uint64_t pos = 0;
    bool playing = true;
    // Renders `frames` stereo frames; true when the voice ended in this call.
    bool Render(float* out, uint32_t frames) {
        bool ended = false;
        for (uint32_t i = 0; i < frames; ++i) {
            float x = 0;
            if (playing) {
                x = float(pos % 97) / 97;
                if (++pos == length) { playing = false; ended = true; }
            }
            out[2 * i] = x;
            out[2 * i + 1] = -x;
        }
        return ended;
    }
};

struct Result {
    uint64_t hash = 0xcbf29ce484222325ull;
    std::vector<uint32_t> ends;  // the boundaries on which the voice ended
    uint64_t frames = 0;
    uint64_t read_frames = 0;
    bool reader_sane = true;
};

void Mix(uint64_t& hash, const std::vector<float>& pcm) {
    for (float x : pcm) {
        uint32_t bits;
        std::memcpy(&bits, &x, 4);
        hash = (hash ^ bits) * 0x100000001b3ull;
    }
}

// The boundary thread renders `boundaries` frames into the ring; a reader thread pulls at random intervals meanwhile.
Result Run(uint32_t rate, uint32_t boundaries, uint64_t voice_length, unsigned reader_seed, int reader_delay_us, bool slow_writer) {
    PcmRing ring(rate / 60 * kRingBoundaries);
    FrameAccumulator accumulator(rate);
    FakeMixer mixer{voice_length};
    Result result;
    std::atomic<bool> stop{false};
    std::atomic<bool> sane{true};
    std::atomic<uint64_t> read_frames{0};
    std::thread reader([&] {
        std::mt19937 random(reader_seed);
        std::vector<float> out(2 * 2048);
        while (!stop.load()) {
            const uint32_t frames = 1 + random() % 2000;
            ring.Read(out.data(), frames, 2);
            for (uint32_t i = 0; i < 2 * frames; ++i)
                if (!(out[i] >= -1.0f && out[i] <= 1.0f)) sane = false;
            read_frames += frames;
            if (reader_delay_us) std::this_thread::sleep_for(std::chrono::microseconds(random() % reader_delay_us));
        }
    });
    for (uint32_t boundary = 1; boundary <= boundaries; ++boundary) {
        const uint32_t frames = accumulator.Next();
        std::vector<float> pcm(size_t(frames) * 2);
        if (mixer.Render(pcm.data(), frames)) result.ends.push_back(boundary);
        Mix(result.hash, pcm);
        result.frames += frames;
        ring.Push(2, pcm.data(), frames);
        if (slow_writer && boundary % 7 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    stop = true;
    reader.join();
    result.read_frames = read_frames;
    result.reader_sane = sane;
    return result;
}

void ReaderTimingDoesNotMatter() {
    for (const uint32_t rate : {48000u, 44100u}) {
        const uint64_t length = uint64_t(rate) * 2 + 123;  // ends in the 121st boundary at 48000 Hz
        const Result fast = Run(rate, 240, length, 1, 0, false);
        const Result slow = Run(rate, 240, length, 99, 400, true);
        const Result stalled = Run(rate, 240, length, 7, 3000, false);
        Check(fast.hash == slow.hash && fast.hash == stalled.hash, "the rendered data does not depend on the reader");
        Check(fast.frames == uint64_t(rate) * 4 && slow.frames == fast.frames, "240 boundaries render 4 seconds");
        Check(fast.ends.size() == 1 && fast.ends == slow.ends && fast.ends == stalled.ends,
              "the voice ends on the same boundary for every reader timing");
        uint32_t expected = 0;
        for (FrameAccumulator accumulator(rate); uint64_t(expected) * rate / 60 < length;) {
            ++expected;
            accumulator.Next();
        }
        Check(!fast.ends.empty() && fast.ends.front() == expected, "and it is the boundary the frame count says");
        Check(fast.reader_sane && slow.reader_sane && stalled.reader_sane, "the reader only ever saw rendered samples or silence");
    }
}

// With a ring big enough to drop nothing and a reader that follows the writer, the reader gets exactly what was rendered.
void ReaderGetsWhatWasRendered() {
    PcmRing ring(800 * 240);
    FrameAccumulator accumulator(48000);
    FakeMixer mixer{50000};
    std::vector<float> rendered, heard;
    for (uint32_t boundary = 1; boundary <= 100; ++boundary) {
        const uint32_t frames = accumulator.Next();
        std::vector<float> pcm(size_t(frames) * 2);
        mixer.Render(pcm.data(), frames);
        rendered.insert(rendered.end(), pcm.begin(), pcm.end());
        ring.Push(2, pcm.data(), frames);
        std::vector<float> out(size_t(frames) * 2);
        ring.Read(out.data(), frames, 2);  // the device keeps pace
        heard.insert(heard.end(), out.begin(), out.end());
    }
    Check(rendered == heard, "a reader that keeps pace hears exactly what was rendered");
    Check(ring.Dropped() == 0 && ring.Underrun() == 0, "and neither dropped nor ran short");
}

void BoundaryHook() {
    using namespace openshao::netplay::audio_session;
    AudioFrameBoundary(1);  // no hook set: nothing happens
    static uint64_t last = 0;
    SetFrameHook([](uint64_t frame) { last = frame; });
    AudioFrameBoundary(42);
    Check(last == 42, "the boundary reaches the registered hook");
    SetFrameHook(nullptr);
    AudioFrameBoundary(43);
    Check(last == 42, "an unset hook is not called");
}
}  // namespace

int main() {
    FrameCounts();
    RingUnderrun();
    RingOverflow();
    RingChannels();
    ReaderTimingDoesNotMatter();
    ReaderGetsWhatWasRendered();
    BoundaryHook();
    if (failures) {
        std::printf("%u check(s) failed\n", failures);
        return 1;
    }
    std::printf("netplay audio session ok\n");
    return 0;
}
