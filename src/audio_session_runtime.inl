// Included inside the adapted DirectSound runtime's anonymous namespace, before Start() (tools/prepare_recomp_runtime.py).
// Audio on session frames: in a netplay session the mixer renders at the frame boundary instead of on the sound device's
// clock, so what the game reads (voice positions, GetStatus, packet completions) depends only on the frame count.
//
//   Outside a session  the device thread calls Render, as before.
//   In a session       session.cpp calls AudioFrameBoundary(frame) -> SessionFrameHook on the thread that ends the frame.
//                      It renders one game frame of output (800 frames at 48000 Hz, exact for any rate) into a ring and
//                      runs the completion callbacks that render produced. Under the guest scheduler it runs them on
//                      the boundary thread, which holds the run token (SessionRunInline). Without it (the opt-out) it
//                      hands them to the "dsound" host thread and waits for them (SessionHandOff).
//                      In a scheduled session no hand-off is ever pending: the "dsound" thread runs nothing there.
//                      The device thread only copies from the ring (silence on underrun, oldest audio dropped past
//                      about 8 game frames) and never changes voice state.
//
// Locks, in the order they are taken (a thread never takes an earlier one while holding a later one):
//   g_render_lock -> g_lock (Render takes g_lock per mix block) -> g_effect_chain_lock
//   g_lock is a leaf with respect to the ring's own lock and g_handoff_lock: nothing below holds g_lock while taking them.
// The frame boundary holds none of the guest audio locks (g_lock, g_render_lock, g_handoff_lock) while it waits.
namespace session_frames = openshao::netplay::audio_frames;

// The mixer's rate: audio::kRate (audio/audio.h) is what MixVoice and FillMixFrame step voices by.
constexpr uint32_t kSessionRingFrames = audio::kRate * session_frames::kRingBoundaries / session_frames::kBoundariesPerSecond;

bool SessionAudio() { return openshao::netplay::session_clock::ClockActive(); }

std::mutex g_render_lock;  // one Render at a time: the mixer's state is not thread safe, and a session may start or end under it
session_frames::PcmRing g_session_ring(kSessionRingFrames);
session_frames::FrameAccumulator g_session_accumulator(audio::kRate);
uint64_t g_session_last_frame = 0;  // the boundary thread alone
std::atomic<bool> g_device_in_session{false};  // the device thread's last call read the ring
// Set once the title calls DirectSoundDoWork in a session: it runs the callbacks itself from then on, as on the console,
// and the frame boundary no longer hands them over.
std::atomic<bool> g_title_pumps{false};

// The hand-off of the completion callbacks of one frame to the "dsound" host thread
std::vector<Done> g_handoff;       // under g_lock
bool g_handoff_pending = false;    // under g_lock
std::mutex g_handoff_lock;         // only for the condition variable below
std::condition_variable g_handoff_cv;
std::atomic<bool> g_handoff_finished{true};

// What the sound device calls instead of Render.
void DeviceRender(float* out, uint32_t frames) {
    if (!SessionAudio()) {
        if (g_device_in_session.exchange(false)) g_session_ring.Clear();  // the session ended: its audio is stale
        std::lock_guard<std::mutex> lock(g_render_lock);
        Render(out, frames);
        return;
    }
    g_device_in_session.store(true);
    g_session_ring.Read(out, frames, uint32_t(openshao::audio::output::Current().channels));
}

// One game frame of output, into the ring.
void RenderSessionFrame() {
    const uint32_t frames = g_session_accumulator.Next();
    constexpr uint32_t kMostChannels = 8;  // the mixer's output block holds 6
    std::vector<float> pcm(size_t(frames) * kMostChannels);
    uint32_t channels = 0;
    {
        std::lock_guard<std::mutex> lock(g_render_lock);
        Render(pcm.data(), frames);
        channels = g_mix_channels;  // what Render wrote, which a device change may have moved since the last frame
    }
    g_session_ring.Push(channels, pcm.data(), frames);
}

// Called by the host thread after it ran the callbacks of a hand-off.
void FinishHandoff() {
    {
        std::lock_guard<std::mutex> lock(g_handoff_lock);
        g_handoff_finished.store(true);
    }
    g_handoff_cv.notify_all();
}

// The frame boundary gives the callbacks this frame's render queued to the host thread and waits until it ran them, so they
// complete between the same two frames on every copy. Deadlock-free because:
//  - the boundary holds no lock the callbacks can take: not g_lock (released before the wait; the callbacks' own stream
//    calls take it), not g_render_lock, not the session lock (FrameBoundary released it);
//  - the host thread takes g_lock only to read the hand-off and releases it before it runs the callbacks;
//  - g_handoff_lock is held only to set and test one flag, never across a wait on anything else.
// The callbacks must not wait for the thread that ends the frame. The title's own audio callbacks only mark packets and
// queue the next one. The boundary runs inside D3DDevice_Swap but no longer under the D3D runtime's lock (the adapted
// Swap releases it before FrameBoundary): a callback that blocks in the scheduler leaves no lock held.
void SessionHandOff() {
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        if (g_done.empty()) return;
        g_handoff.assign(g_done.begin(), g_done.end());
        g_done.clear();
        g_handoff_pending = true;
        g_handoff_finished.store(false);
    }
    g_done_cv.notify_all();
    std::unique_lock<std::mutex> wait(g_handoff_lock);
    g_handoff_cv.wait(wait, [] { return g_handoff_finished.load(); });  // no timeout: the wait must not depend on the host clock
}

// Under the guest scheduler the callbacks run on the boundary thread itself, as guest code at depth 2 holding the run
// token: a hand-off would make the "dsound" host thread run guest code in parallel with the holder. Like
// DirectSoundDoWork, it takes the finished packets under g_lock and runs them after releasing it.
void SessionRunInline() {
    std::vector<Done> done;
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        done.assign(g_done.begin(), g_done.end());
        g_done.clear();
    }
    if (done.empty()) return;
    auto& ctx = kernel::CurrentContext();
    const auto saved = ctx;
    Run(ctx, done);
    ctx = saved;
}

// session.cpp's frame boundary, once per game frame, with no guest audio lock held.
void SessionFrameHook(uint64_t frame) {
    if (!SessionAudio()) return;
    if (frame <= g_session_last_frame) {  // a new session counts from 1 again
        g_session_accumulator.Reset();
        g_session_ring.Clear();
        g_title_pumps.store(false);
    }
    g_session_last_frame = frame;
    RenderSessionFrame();
    if (g_title_pumps.load()) return;
    if (openshao::netplay::guest_run::Active()) SessionRunInline();
    else SessionHandOff();
}
