#pragma once
#include <atomic>
#include <cstdint>

// The link between a netplay session's frame boundary and the host audio mixer. In a session the mixer's voices advance
// by frames, not by the sound device's clock (see audio_frames.h and the adapted DirectSound runtime,
// src/audio_session_runtime.inl): session.cpp calls AudioFrameBoundary once per boundary and the mixer renders exactly
// one game frame of output there.
//
// The mixer registers its function when it starts. A program with no mixer (the session test) leaves it unset and the
// call does nothing, so session.cpp links without the audio runtime.
namespace openshao::netplay::audio_session {
using FrameHook = void (*)(uint64_t frame);

inline std::atomic<FrameHook>& Hook() {
    static std::atomic<FrameHook> hook{nullptr};
    return hook;
}
inline void SetFrameHook(FrameHook hook) { Hook().store(hook, std::memory_order_release); }

// A frame boundary passed: `frame` is the number of boundaries so far (1 for the first). Call it with no lock the guest's
// audio code takes, on the thread that ends the frame. It returns after the frame's audio was rendered and the
// completion callbacks that frame produced have run.
inline void AudioFrameBoundary(uint64_t frame) {
    if (const FrameHook hook = Hook().load(std::memory_order_acquire)) hook(frame);
}
}  // namespace openshao::netplay::audio_session
