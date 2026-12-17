"""Apply narrow host adaptations to a pinned SDK, writing only build outputs."""
import argparse
from pathlib import Path


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"SDK source changed at required host adaptation: {old[:70]!r}")
    return text.replace(old, new, 1)


def adapt_session_clock(text, replace_once):
    """The kernel's time sources follow the netplay session clock (src/netplay/session_clock.h) during a session.

    Only the reported time changes. The timers and the DPC threads keep sleeping on the host clock (Now100ns() in
    objects.cpp is left alone): a sleep's length is not visible to the guest except through the time sources adapted
    here. Waits and KeDelayExecutionThread follow the server turnstile instead (adapt_session_wait_objects).
    """
    text = '#include "netplay/session_clock.h"\n' + text
    # The millisecond host thread must not overwrite the cells; a session writes them at each frame boundary.
    text = replace_once(text,
        '            W32(g_tick_count_va, uint32_t(ms));\n'
        '            PutSystemTime(DataAddress(120), InterruptTime());\n'
        '            PutSystemTime(DataAddress(154), uint64_t(Now100ns()));\n',
        '            if (!openshao::netplay::session_clock::ClockActive()) {\n'
        '                W32(g_tick_count_va, uint32_t(ms));\n'
        '                PutSystemTime(DataAddress(120), InterruptTime());\n'
        '                PutSystemTime(DataAddress(154), uint64_t(Now100ns()));\n'
        '            }\n')
    text = replace_once(text, '    // the start of the clock\n',
        '    openshao::netplay::session_clock::SetCellWriter([](const openshao::netplay::session_clock::Cells& cells) {\n'
        '        W32(g_tick_count_va, cells.tick_ms);\n'
        '        PutSystemTime(DataAddress(120), cells.interrupt);\n'
        '        PutSystemTime(DataAddress(154), cells.system);\n'
        '    });\n'
        '    // the start of the clock\n')
    text = replace_once(text, '    uint64_t t = InterruptTime();\n',
        '    uint64_t t = openshao::netplay::session_clock::ClockActive() ? openshao::netplay::session_clock::Elapsed100ns() : InterruptTime();\n')
    text = replace_once(text, '    W64(a[0], uint64_t(Now100ns()));\n',
        '    W64(a[0], openshao::netplay::session_clock::ClockActive() ? openshao::netplay::session_clock::Now100ns() : uint64_t(Now100ns()));\n')
    text = replace_once(text, '    if (a[1]) W64(a[1], uint64_t(Now100ns()));\n',
        '    if (a[1]) W64(a[1], openshao::netplay::session_clock::ClockActive() ? openshao::netplay::session_clock::Now100ns() : uint64_t(Now100ns()));\n')
    text = replace_once(text,
        '    uint64_t v = ns / 1000000000ull * kPerfFrequency + ns % 1000000000ull * kPerfFrequency / 1000000000ull;\n',
        '    uint64_t v = ns / 1000000000ull * kPerfFrequency + ns % 1000000000ull * kPerfFrequency / 1000000000ull;\n'
        '    if (openshao::netplay::session_clock::ClockActive()) v = openshao::netplay::session_clock::PerformanceCounter();\n')
    return text


def adapt_session_wait_objects(text, replace_once):
    """Kernel waits follow the netplay server turnstile during a session (src/netplay/session_wait.h).

    Wait() classifies the calling thread. Outside a session, or with the turnstile not armed, it is the SDK's WaitFor.
    The game thread never blocks on the host: a wait that is not satisfied runs one turnstile round, then checks again,
    for at most as many rounds as its timeout stands for. A server thread's finite wait ends at once (no guest time
    passes while the other server threads are parked), an infinite one blocks and reports after 5 s. Any other guest
    thread keeps the host clock and is reported once. WaitFor with a zero timeout is the single check: it also runs the
    pending APCs of an alertable wait, as before. It holds the dispatcher lock only while it runs, so a round (which
    runs guest code that signals and waits) never runs under it.
    """
    text = '#include "netplay/session_wait.h"\n' + text
    text = replace_once(text,
        'uint32_t Wait(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout, bool alertable) {\n'
        '    SuspendPoint();\n'
        '    uint32_t r = WaitFor(objs, wait_all, timeout, alertable);\n',
        '// A wait during a netplay session (src/netplay/session_wait.h).\n'
        'static uint32_t SessionWait(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout, bool alertable) {\n'
        '    namespace sw = openshao::netplay::session_wait;\n'
        '    const sw::Role role = sw::ThreadRole();\n'
        '    if (role == sw::Role::Passthrough) return WaitFor(objs, wait_all, timeout, alertable);\n'
        '    if (role == sw::Role::Other) {\n'
        '        sw::NoteOtherThread("waits");\n'
        '        return WaitFor(objs, wait_all, timeout, alertable);\n'
        '    }\n'
        '    if (role == sw::Role::Server) {\n'
        '        if (timeout != INT64_MAX) return WaitFor(objs, wait_all, 0, alertable);\n'
        '        uint32_t w = WaitFor(objs, wait_all, -50000000, alertable);  // 5 s\n'
        '        if (w != kTimeout) return w;\n'
        '        sw::WarnServerBlocked(objs.empty() || !objs[0] ? 9u : unsigned(objs[0]->type));\n'
        '        return WaitFor(objs, wait_all, timeout, alertable);\n'
        '    }\n'
        '    const uint64_t rounds = sw::WaitRounds(timeout);\n'
        '    for (uint64_t i = 0;; ++i) {\n'
        '        uint32_t w = WaitFor(objs, wait_all, 0, alertable);\n'
        '        if (w != kTimeout || i >= rounds) return w;\n'
        '        if (i == 100000)\n'
        '            for (size_t k = 0; k < objs.size(); ++k)\n'
        '                if (objs[k]) sw::ReportLongGameWait(unsigned(k), unsigned(objs.size()), unsigned(objs[k]->type), objs[k]->guest, objs[k]->signal, timeout);\n'
        '        sw::GameRound();\n'
        '    }\n'
        '}\n'
        '\n'
        'uint32_t Wait(const std::vector<ObjectRef>& objs, bool wait_all, int64_t timeout, bool alertable) {\n'
        '    SuspendPoint();\n'
        '    uint32_t r = SessionWait(objs, wait_all, timeout, alertable);\n')
    return text


def adapt_session_wait_delay(text, replace_once):
    """KeDelayExecutionThread follows the turnstile like a wait (see adapt_session_wait_objects).

    The game thread runs as many rounds as the interval stands for instead of sleeping; a server thread returns at once.
    An interval of 0 stays a plain yield, and any other thread keeps sleeping on the host clock.
    """
    text = '#include "netplay/session_wait.h"\n' + text
    text = replace_once(text, '    while (now() < deadline) {\n',
        '    if (const auto role = openshao::netplay::session_wait::ThreadRole();\n'
        '        role != openshao::netplay::session_wait::Role::Passthrough) {\n'
        '        namespace sw = openshao::netplay::session_wait;\n'
        '        if (role == sw::Role::Server) return kSuccess;\n'
        '        if (role == sw::Role::Game) {\n'
        '            const uint64_t rounds = sw::WaitRounds(interval);\n'
        '            for (uint64_t i = 0; i < rounds; ++i) {\n'
        '                sw::GameRound();\n'
        '                if (alertable && t && RunApcs(*t)) return kUserApc;\n'
        '            }\n'
        '            return kSuccess;\n'
        '        }\n'
        '        sw::NoteOtherThread("sleeps");\n'
        '    }\n'
        '    while (now() < deadline) {\n')
    return text


def adapt_audio_session(text, replace_once):
    """The DirectSound mixer advances by frames during a netplay session (src/netplay/audio_frames.h).

    In a session the frame boundary renders one game frame of output and runs the packet completion callbacks it produced
    (src/audio_session_runtime.inl): on the boundary thread itself under the guest scheduler, which holds the run token, or
    handed to the "dsound" host thread on the opt-out path. The sound device only reads a ring buffer, and the host
    thread's steady_clock fallback never runs; under the scheduler no hand-off is ever pending, so that thread only
    continues. Outside a session nothing changes. Apply this after adapt_audio: every
    anchor below is SDK text that adapt_audio leaves alone.
    """
    text = ('#include "netplay/audio_frames.h"\n#include "netplay/audio_session.h"\n#include "netplay/guest_run.h"\n'
            '#include "netplay/session_clock.h"\n#include <mutex>\n' + text)
    # The helpers sit before Start(), which uses them, inside the anonymous namespace.
    text = replace_once(text, 'void Start() {\n    if (g_started) return;\n',
        '#include "audio_session_runtime.inl"\n\nvoid Start() {\n    if (g_started) return;\n')
    # The device calls DeviceRender, which reads the ring in a session; the frame boundary reaches the mixer through the hook.
    text = replace_once(text, '    audio::StartOutput(Render);\n',
        '    openshao::netplay::audio_session::SetFrameHook(SessionFrameHook);\n'
        '    audio::StartOutput(DeviceRender);\n')
    # The host thread runs the callbacks the frame boundary hands it, and in a session never the steady_clock fallback.
    text = replace_once(text,
        '            std::vector<Done> done;\n'
        '            {\n'
        '                std::unique_lock<std::recursive_mutex> lock(g_lock);\n'
        '                g_done_cv.wait_for(lock, std::chrono::milliseconds(50));\n'
        '                if (NowMs() - g_pumped < kPumpMs) continue;\n'
        '                done.assign(g_done.begin(), g_done.end());\n'
        '                g_done.clear();\n'
        '            }\n'
        '            Run(ctx, done);\n',
        '            std::vector<Done> done;\n'
        '            bool handed = false;\n'
        '            {\n'
        '                std::unique_lock<std::recursive_mutex> lock(g_lock);\n'
        '                g_done_cv.wait_for(lock, std::chrono::milliseconds(50), [] { return g_handoff_pending; });\n'
        '                if (g_handoff_pending) {  // a session: the frame boundary gave these callbacks and is waiting for them\n'
        '                    done.swap(g_handoff);\n'
        '                    g_handoff_pending = false;\n'
        '                    handed = true;\n'
        '                } else if (SessionAudio() || NowMs() - g_pumped < kPumpMs) {\n'
        '                    continue;  // in a session the host clock decides nothing\n'
        '                } else {\n'
        '                    done.assign(g_done.begin(), g_done.end());\n'
        '                    g_done.clear();\n'
        '                }\n'
        '            }\n'
        '            Run(ctx, done);\n'
        '            if (handed) FinishHandoff();\n')
    # A title that pumps the callbacks itself keeps doing so in a session.
    text = replace_once(text, 'HLE_STDCALL(DirectSoundDoWork, 0) {\n    g_pumped = NowMs();\n',
        'HLE_STDCALL(DirectSoundDoWork, 0) {\n    g_pumped = NowMs();\n    if (SessionAudio()) g_title_pumps.store(true);\n')
    return text


def adapt_scheduler_threads(text, replace_once):
    """Guest threads are scheduled by the netplay guest scheduler during a session (src/netplay/guest_run.h).

    Only threads made by CreateThread while the scheduler is active are scheduled: the main thread and every
    PsCreateSystemThread thread. A new thread tells the scheduler at creation (OnCreate, by the creator, which is the
    token holder or the host main thread at boot), waits for the token in its first call (Enter) and passes it on when
    it exits. StartHostThread threads ("dpc", "vertical blank", "dsound") are not scheduled: they keep the SDK behaviour
    and take their ids from a separate range, so a host-timed thread creation cannot shift the ids that guest threads
    see. Suspend and resume are scheduler calls; t.suspend stays the guest-visible count. Suspending another thread
    stops it at its last switch point (it is not running, only the holder runs) where the SDK stops it at its next
    SuspendPoint; both are deterministic. A self-suspend yields until resumed. QueueApc wakes the target, which also
    ends an alertable sleep. Outside a session every added call returns at once.
    """
    text = '#include "netplay/guest_run.h"\n' + text
    ga = 'openshao::netplay::guest_run::'
    text = replace_once(text, 'std::atomic<uint32_t> g_next_id{0x10};\n',
        'std::atomic<uint32_t> g_next_id{0x10};\n'
        '// Host threads that run guest code take their ids from their own range in a session: the "dpc" thread is made\n'
        '// lazily, at a host-timed moment, and must not shift the ids of the guest threads made after it.\n'
        'std::atomic<uint32_t> g_next_host_id{0x40000010};\n')
    text = replace_once(text, '    t->id = g_next_id.fetch_add(4);\n    SetupGuestBlocks(*t, 0x20000, 0x100);\n',
        f'    if ({ga}Active() && !{ga}ScheduledId())\n'
        '        LOGR("netplay: host thread \\"%s\\" made off the run token: its guest blocks come at a host-timed moment", name);\n'
        f'    t->id = {ga}Active() ? g_next_host_id.fetch_add(4) : g_next_id.fetch_add(4);\n'
        '    SetupGuestBlocks(*t, 0x20000, 0x100);\n')
    text = replace_once(text, '    if (suspended) t->suspend = 1;\n',
        '    if (suspended) t->suspend = 1;\n'
        f'    {ga}OnCreate(t->id, suspended);\n')
    text = replace_once(text,
        '        {\n'
        '            std::unique_lock<std::mutex> lock(t->apc_lock);\n'
        '            t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });\n'
        '        }\n',
        f'        if ({ga}Adopted(t->id)) {ga}Enter(t->id);  // a suspended thread gets the token once it is resumed\n'
        '        else {\n'
        '            std::unique_lock<std::mutex> lock(t->apc_lock);\n'
        '            t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });\n'
        '        }\n')
    text = replace_once(text,
        '        LOGI("thread %X returned %08X", t->id, code);\n        MarkExited(*t, code);\n        Unregister(t.get());\n',
        '        LOGI("thread %X returned %08X", t->id, code);\n        MarkExited(*t, code);\n        Unregister(t.get());\n'
        f'        {ga}Exit(t->id);\n')
    text = replace_once(text,
        '        LOGI("thread %X exits with %08X", t->id, code);\n        MarkExited(*t, code);\n        Unregister(t);\n    }\n',
        '        LOGI("thread %X exits with %08X", t->id, code);\n        MarkExited(*t, code);\n        Unregister(t);\n'
        f'        {ga}Exit(t->id);  // passes the token on and returns at once\n'
        '    }\n')
    text = replace_once(text,
        'void Resume(Thread& t) {\n    std::lock_guard<std::mutex> lock(t.apc_lock);\n    if (t.suspend > 0) t.suspend--;\n    t.resume_cv.notify_all();\n}\n',
        'void Resume(Thread& t) {\n'
        '    std::lock_guard<std::mutex> lock(t.apc_lock);\n'
        '    const bool was_suspended = t.suspend > 0;\n'
        '    if (was_suspended) t.suspend--;\n'
        '    t.resume_cv.notify_all();\n'
        f'    if (was_suspended) {ga}OnResume(t.id);  // the scheduler counts only what t.suspend counted\n'
        '}\n')
    text = replace_once(text, 'uint32_t Suspend(Thread& t) {\n    uint32_t prev = uint32_t(t.suspend++);\n',
        'uint32_t Suspend(Thread& t) {\n    uint32_t prev = uint32_t(t.suspend++);\n'
        f'    {ga}OnSuspend(t.id);\n')
    text = replace_once(text, 'void SuspendPoint() {\n    Thread* t = Current();\n    if (!t || t->suspend.load() <= 0) return;\n',
        'void SuspendPoint() {\n    Thread* t = Current();\n    if (!t || t->suspend.load() <= 0) return;\n'
        f'    if (const uint32_t sid = {ga}ScheduledId()) {{\n'
        f'        while (t->suspend.load() > 0 && {ga}Active()) ({ga}Yield)(sid);\n'
        '        return;\n'
        '    }\n')
    text = replace_once(text, '    std::lock_guard<std::mutex> lock(DispatchLock());\n    SignalChanged();\n}\n',
        '    std::lock_guard<std::mutex> lock(DispatchLock());\n    SignalChanged();\n'
        f'    {ga}WakeWaiter(t.id);  // an alertable sleeper or waiter of that thread; a non-alertable one blocks again\n'
        '}\n')
    return text


def adapt_scheduler_objects(text, replace_once):
    """Kernel waits are switch points of the netplay guest scheduler during a session (src/netplay/guest_run.h).

    Apply this after adapt_session_wait_objects: every anchor below is SDK text that edit leaves alone. A scheduled
    waiter computes its deadline on V before it takes the dispatcher lock, queues itself on its objects as the SDK does,
    drops the lock and Blocks. A signal (Wake, SignalChanged) wakes a scheduled waiter through the scheduler and any
    other waiter through its condition variable, so host-thread signals (TimerLoop) use the remembered wake. The
    waiter stays on its objects' lists while it is blocked and the Queued destructor removes it. The 50 ms host poll for
    APCs is gone for it: QueueApc wakes the target. After Stop() the branch is skipped and the SDK's host-clock path
    takes over with the host deadline computed on entry. RtlEnterCriticalSection waits on its section's event, so it is
    covered.

    Wake and recheck: a signal makes every scheduled waiter on the object runnable, and they consume in round-robin
    order as their turns come. That is deterministic. ASSUMPTION, unchanged in this stage: NT's FIFO satisfy-at-signal,
    and PulseEvent's reset (the SDK's PulseEvent still acts as SetEvent).

    One one-time log line reports a DPC that still ran on the host "dpc" thread in a session. adapt_scheduler_timers
    queues every session DPC and timer on V, so the line should never appear; it changes no behaviour.
    """
    ga = 'openshao::netplay::guest_run::'
    text = '#include "core/log.h"\n#include "netplay/guest_run.h"\n#include <atomic>\n' + text
    text = replace_once(text, 'struct Waiter {\n    std::condition_variable cv;\n};\n',
        'struct Waiter {\n'
        '    std::condition_variable cv;\n'
        '    uint32_t sched_id = 0;  // a scheduled waiter: woken through the scheduler, not cv\n'
        '};\n')
    text = replace_once(text, 'static void Wake(Object& o) {\n    for (Waiter* w : o.waiters) w->cv.notify_one();\n}\n',
        'static void Wake(Object& o) {\n'
        '    for (Waiter* w : o.waiters) {\n'
        f'        if (w->sched_id) {ga}WakeWaiter(w->sched_id);\n'
        '        else w->cv.notify_one();\n'
        '    }\n'
        '}\n')
    text = replace_once(text, 'void SignalChanged() {\n    for (Waiter* w : g_waiters) w->cv.notify_one();\n}\n',
        'void SignalChanged() {\n'
        '    for (Waiter* w : g_waiters) {\n'
        f'        if (w->sched_id) {ga}WakeWaiter(w->sched_id);\n'
        '        else w->cv.notify_one();\n'
        '    }\n'
        '}\n')
    text = replace_once(text,
        '    int64_t deadline = infinite ? 0 : ToDeadline(timeout);\n'
        '    std::unique_lock<std::mutex> lock(g_dispatch);\n'
        '    Queued queued{objs};\n',
        '    int64_t deadline = infinite ? 0 : ToDeadline(timeout);\n'
        f'    const uint32_t sched_id = {ga}ScheduledId();\n'
        f'    const uint64_t sched_deadline = sched_id ? {ga}DeadlineV(timeout) : 0;  // V is read before g_dispatch is taken\n'
        '    std::unique_lock<std::mutex> lock(g_dispatch);\n'
        '    Queued queued{objs};\n'
        '    queued.w.sched_id = sched_id;\n')
    text = replace_once(text,
        '        if (!infinite) {\n'
        '            int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();\n'
        '            if (now >= deadline) return kTimeout;\n',
        f'        if (sched_id && {ga}Active()) {{\n'
        f'            if ({ga}Now() >= sched_deadline) return kTimeout;  // also a zero timeout: one check, no switch\n'
        '            if (!queued.on) queued.Add();\n'
        '            lock.unlock();\n'
        f'            {ga}Block(sched_id, sched_deadline);\n'
        '            lock.lock();\n'
        '            continue;  // satisfied, an APC, a timeout, or a spurious wake: check again\n'
        '        }\n'
        '        if (!infinite) {\n'
        '            int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();\n'
        '            if (now >= deadline) return kTimeout;\n')
    text = replace_once(text,
        '        if (routine) CallGuest(ctx, routine, {dpc, context, d[1], d[2]});\n',
        f'        if (routine && {ga}Active()) {{\n'
        '            static std::atomic<bool> logged{false};\n'
        '            if (!logged.exchange(true)) LOGR("netplay: a DPC (routine %08X) ran outside the scheduler", routine);\n'
        '        }\n'
        '        if (routine) CallGuest(ctx, routine, {dpc, context, d[1], d[2]});\n')
    return text


def adapt_scheduler_delay(text, replace_once):
    """Sleeps and yields are switch points of the netplay guest scheduler during a session (src/netplay/guest_run.h).

    Apply this after adapt_session_wait_delay. A scheduled thread's KeDelayExecutionThread blocks until V reaches the
    interval's deadline, so no host time passes; an interval of 0 and NtYieldExecution yield the token. An alertable
    sleep ends with the APC that QueueApc wakes it for. The branch comes before the turnstile branch, which stays for
    the opt-out path. KeStallExecutionProcessor stays a host spin that keeps the token: guest time does not see it.
    """
    text = '#include "netplay/guest_run.h"\n' + text
    ga = 'openshao::netplay::guest_run::'
    text = replace_once(text,
        '    SuspendPoint();\n    if (interval == 0) {\n        std::this_thread::yield();\n        return kSuccess;\n    }\n',
        f'    if (const uint32_t sid = {ga}ScheduledId()) {{\n'
        '        SuspendPoint();\n'
        f'        if (interval == 0) {{ ({ga}Yield)(sid); return kSuccess; }}\n'
        f'        const uint64_t until = {ga}DeadlineV(interval);\n'
        f'        while ({ga}Active() && {ga}Now() < until) {{\n'
        f'            {ga}Block(sid, until);\n'
        '            if (alertable && t && RunApcs(*t)) return kUserApc;\n'
        '        }\n'
        '        return kSuccess;\n'
        '    }\n'
        '    SuspendPoint();\n    if (interval == 0) {\n        std::this_thread::yield();\n        return kSuccess;\n    }\n')
    text = replace_once(text,
        'KERNEL_EXPORT(238, NtYieldExecution, 0) {\n    SuspendPoint();\n    std::this_thread::yield();\n',
        'KERNEL_EXPORT(238, NtYieldExecution, 0) {\n    SuspendPoint();\n'
        f'    if (const uint32_t sid = {ga}ScheduledId()) {{ ({ga}Yield)(sid); return kSuccess; }}\n'
        '    std::this_thread::yield();\n')
    return text


def adapt_scheduler_vblank(text, replace_once):
    """The vertical blanks run on V under the netplay guest scheduler during a session (src/netplay/guest_run.h).

    Apply this to d3d8.cpp last, after the edit that adds g_openshao_vblank. CreateDevice allocates the blank's argument
    block (count, swaps shown, shown flag) on the guest thread that creates the device, not the host blank thread at a
    host-timed moment, and registers OpenshaoVirtualBlank with VBlankRunHook. The token holder calls that at the switch
    point that crosses a blank on V: the blank's count, event and title callback (end = false), and the event's reset 1 ms
    of V later (end = true). The SDK's blank thread keeps the session branch: a host-only tick that touches no
    guest memory and runs no guest code, which is "does nothing" for the guest. Outside a session, and on the opt-out
    path, nothing changes.
    """
    text = replace_once(text, 'static openshao::VBlankClock g_openshao_vblank;\n',
        'static openshao::VBlankClock g_openshao_vblank;\n'
        '// A netplay session\'s blank argument block (count, swaps shown, shown flag): CreateDevice allocates it on the guest thread\n'
        '// that creates the device, not the host blank thread at a host-timed moment. And the swap count at the last blank on V.\n'
        'static uint32_t g_openshao_blank_info = 0;\n'
        'static uint32_t g_openshao_blank_shown = 0;\n')
    text = replace_once(text, '    uint32_t info = mem::AllocSystem(12), shown = 0;\n',
        '    uint32_t info = g_openshao_blank_info ? g_openshao_blank_info : mem::AllocSystem(12), shown = 0;\n')
    text = replace_once(text,
        '        std::this_thread::sleep_for(std::chrono::milliseconds(1));\n        ResetEvent(*event);\n    }\n}\n',
        '        std::this_thread::sleep_for(std::chrono::milliseconds(1));\n        ResetEvent(*event);\n    }\n}\n'
        '\n'
        '// One vertical blank on V in a netplay session under the guest scheduler (src/netplay/guest_run.h): what one pass of\n'
        '// VerticalBlank does, run by the guest thread that holds the run token at a switch point. end = false: count, event and\n'
        '// callback; end = true: the event\'s reset, 1 ms of V later (VerticalBlank\'s sleep). The host thread above then only ticks.\n'
        'void OpenshaoVirtualBlank(bool end) {\n'
        '    if (!kVBlank) return;\n'
        '    ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);\n'
        '    if (end) {\n'
        '        if (event) ResetEvent(*event);\n'
        '        return;\n'
        '    }\n'
        '    const uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);\n'
        '    SetDev(XDK_CDevice_VBlankCount, count);\n'
        '    if (event) SetEvent(*event);\n'
        '    if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback); callback && g_openshao_blank_info) {\n'
        '        W32(g_openshao_blank_info, count);\n'
        '        W32(g_openshao_blank_info + 4, swaps);\n'
        '        W32(g_openshao_blank_info + 8, swaps != g_openshao_blank_shown);\n'
        '        X86Context& ctx = kernel::CurrentContext();\n'
        '        const X86Context saved = ctx;  // the holder is inside its own guest code\n'
        '        CallGuest(ctx, callback, {g_openshao_blank_info});\n'
        '        ctx = saved;\n'
        '    }\n'
        '    g_openshao_blank_shown = swaps;\n'
        '}\n')
    text = replace_once(text, '        if (!started) StartHostThread("vertical blank", VerticalBlank);\n',
        '        if (!started) {\n'
        '            // In a netplay session the blank\'s argument block comes from this guest thread, and the guest scheduler runs\n'
        '            // the blanks on V through the hook (src/netplay/guest_run.h). Outside a session nothing changes.\n'
        '            if (openshao::VBlankSessionDriven().load()) g_openshao_blank_info = mem::AllocSystem(12);\n'
        '            openshao::VBlankRunHook().store(&OpenshaoVirtualBlank, std::memory_order_release);\n'
        '            StartHostThread("vertical blank", VerticalBlank);\n'
        '        }\n')
    return text


def adapt_scheduler_timers(text, replace_once):
    """Kernel timers fire on V and DPCs run under the run token during a netplay session (src/netplay/guest_run.h).

    Apply this to objects.cpp after adapt_scheduler_objects; every anchor is SDK text that no earlier edit touches. In a
    session SetTimer keeps the timer in a queue ordered by its V deadline and tells the scheduler when the earliest falls
    due; KeInsertQueueDpc queues the DPC and posts work. The token holder fires the due timers (the timer object, then its
    DPC and APC with V as the system time) and runs the queued DPCs as it returns from a switch point, through the kernel
    work hook. The host timer thread and the "dpc" host thread are never started in a session, so no host thread runs
    guest code or allocates guest memory there. CancelTimer is shared: it drops the latest arm and the stale entry in the
    V queue is skipped. A DPC runs a snapshot of the queue, so a DPC that queues itself cannot hold one pass forever.
    Outside a session, and on the opt-out path, nothing changes.
    """
    ga = 'openshao::netplay::guest_run::'
    text = replace_once(text,
        'std::mutex g_dpc_lock;\nstd::condition_variable g_dpc_cv;\nstd::deque<std::array<uint32_t, 3>> g_dpcs;\nbool g_dpc_thread = false;\n',
        'std::mutex g_dpc_lock;\nstd::condition_variable g_dpc_cv;\nstd::deque<std::array<uint32_t, 3>> g_dpcs;\nbool g_dpc_thread = false;\n'
        '\n'
        '// A netplay session under the guest scheduler (src/netplay/guest_run.h): timers on V and DPCs under the run token, armed,\n'
        '// fired and run only by the token holder. The host timer thread and the "dpc" host thread are never used then.\n'
        'struct VTimer {\n'
        '    ObjectRef timer;\n'
        '    int32_t period_ms = 0;\n'
        '    uint32_t dpc = 0;\n'
        '    std::weak_ptr<Thread> apc_thread;\n'
        '    uint32_t apc_routine = 0, apc_context = 0;\n'
        '};\n'
        'std::map<std::pair<uint64_t, uint64_t>, VTimer> g_v_timers;  // (V due, arm seq), under g_timer_lock\n'
        'std::deque<std::array<uint32_t, 3>> g_v_dpcs;                // under g_dpc_lock: dpc, SystemArgument1, SystemArgument2\n'
        'std::deque<std::array<uint32_t, 3>> g_v_dpc_batch;           // under g_dpc_lock: the DPCs a drain took for its pass\n')
    text = replace_once(text, '    W32(dpc + 0x18, arg2);\n    g_dpcs.push_back({dpc, arg1, arg2});\n',
        '    W32(dpc + 0x18, arg2);\n'
        f'    if ({ga}Active()) {{  // run by the token holder at a switch point; no host thread is made\n'
        f'        if (!{ga}ScheduledId()) {{\n'
        '            static std::atomic<bool> logged{false};\n'
        '            if (!logged.exchange(true)) LOGR("netplay: %s from a thread off the run token", "QueueDpc");\n'
        '        }\n'
        '        g_v_dpcs.push_back({dpc, arg1, arg2});\n'
        f'        {ga}PostWork();\n'
        '        return;\n'
        '    }\n'
        '    g_dpcs.push_back({dpc, arg1, arg2});\n')
    text = replace_once(text, 'static void TimerLoop() {\n',
        'static uint64_t NextSessionTimer() {\n'
        '    std::lock_guard<std::mutex> lock(g_timer_lock);\n'
        '    return g_v_timers.empty() ? UINT64_MAX : g_v_timers.begin()->first.first;\n'
        '}\n'
        '\n'
        '// The holder: fire the session timers due at `now` (V). Returns whether any fired.\n'
        'static bool FireSessionTimers(uint64_t now) {\n'
        '    bool fired = false;\n'
        '    for (;;) {\n'
        '        VTimer e;\n'
        '        uint64_t due = 0, seq = 0;\n'
        '        {\n'
        '            std::lock_guard<std::mutex> lock(g_timer_lock);\n'
        '            if (g_v_timers.empty() || g_v_timers.begin()->first.first > now) break;\n'
        '            const auto it = g_v_timers.begin();\n'
        '            due = it->first.first;\n'
        '            seq = it->first.second;\n'
        '            e = it->second;\n'
        '            g_v_timers.erase(it);\n'
        '            const auto armed = g_timer_seq.find(e.timer.get());\n'
        '            if (armed == g_timer_seq.end() || armed->second != seq) continue;  // cancelled or armed again since\n'
        '            if (e.period_ms > 0)\n'
        '                g_v_timers.emplace(std::make_pair(due + uint64_t(e.period_ms) * 10000, seq), e);\n'
        '            else\n'
        '                g_timer_seq.erase(e.timer.get());\n'
        '        }\n'
        '        fired = true;\n'
        '        {\n'
        '            std::lock_guard<std::mutex> dl(g_dispatch);\n'
        '            SetSignal(*e.timer, 1);\n'
        '            Wake(*e.timer);\n'
        '        }\n'
        f'        const uint64_t at = {ga}Now();  // the DPC/APC system time argument, on V\n'
        '        if (e.dpc) QueueDpc(e.dpc, uint32_t(at), uint32_t(at >> 32));\n'
        '        if (auto t = e.apc_thread.lock(); t && e.apc_routine)\n'
        '            QueueApc(*t, e.apc_routine, e.apc_context, uint32_t(at), uint32_t(at >> 32));\n'
        '    }\n'
        f'    {ga}SetWorkDeadline(NextSessionTimer());\n'
        '    return fired;\n'
        '}\n'
        '\n'
        '// The holder: run the DPCs queued when this pass started. A DPC that queues one waits for the next pass.\n'
        'static bool RunSessionDpcs() {\n'
        '    {\n'
        '        std::lock_guard<std::mutex> lock(g_dpc_lock);\n'
        '        if (g_v_dpc_batch.empty()) g_v_dpc_batch.swap(g_v_dpcs);  // else a drain paused in guest code left it\n'
        '    }\n'
        '    bool ran = false;\n'
        '    for (;;) {\n'
        '        std::array<uint32_t, 3> d;\n'
        '        {\n'
        '            std::lock_guard<std::mutex> lock(g_dpc_lock);\n'
        '            if (g_v_dpc_batch.empty()) return ran;\n'
        '            d = g_v_dpc_batch.front();\n'
        '            g_v_dpc_batch.pop_front();\n'
        '        }\n'
        '        ran = true;\n'
        '        const uint32_t dpc = d[0];\n'
        '        G<uint8_t>(dpc + 2) = 0;  // Inserted\n'
        '        const uint32_t routine = R32(dpc + 0x0C), context = R32(dpc + 0x10);  // KDPC.DeferredRoutine and DeferredContext\n'
        '        if (routine) {\n'
        '            X86Context& ctx = CurrentContext();\n'
        '            const X86Context saved = ctx;  // the holder is inside its own guest code\n'
        '            CallGuest(ctx, routine, {dpc, context, d[1], d[2]});\n'
        '            ctx = saved;\n'
        '        }\n'
        '    }\n'
        '}\n'
        '\n'
        'static bool SessionWork(uint64_t now) {\n'
        '    const bool fired = FireSessionTimers(now);  // first, so the DPCs of the timers run in the same pass\n'
        '    const bool ran = RunSessionDpcs();\n'
        '    return fired || ran;\n'
        '}\n'
        '\n'
        '// KeRemoveQueueDpc in a session: drops the entries still queued for `dpc`, including one a drain took but has not run.\n'
        'bool RemoveSessionDpc(uint32_t dpc) {\n'
        '    std::lock_guard<std::mutex> lock(g_dpc_lock);\n'
        '    const size_t before = g_v_dpcs.size() + g_v_dpc_batch.size();\n'
        '    const auto same = [dpc](const std::array<uint32_t, 3>& d) { return d[0] == dpc; };\n'
        '    std::erase_if(g_v_dpcs, same);\n'
        '    std::erase_if(g_v_dpc_batch, same);\n'
        '    return g_v_dpcs.size() + g_v_dpc_batch.size() != before;\n'
        '}\n'
        '\n'
        'namespace {\n'
        f'[[maybe_unused]] const bool g_session_work_set = ({ga}SetKernelWork(&SessionWork), true);\n'
        '}  // namespace\n'
        '\n'
        'static void TimerLoop() {\n')
    text = replace_once(text,
        '              uint32_t apc_routine, uint32_t apc_context) {\n    std::lock_guard<std::mutex> lock(g_timer_lock);\n    if (!g_timer_thread) {\n',
        '              uint32_t apc_routine, uint32_t apc_context) {\n'
        f'    if ({ga}Active()) {{  // on V: the host timer thread is never started in a session\n'
        f'        if (!{ga}ScheduledId()) {{\n'
        '            static std::atomic<bool> logged{false};\n'
        '            if (!logged.exchange(true)) LOGR("netplay: %s from a thread off the run token", "SetTimer");\n'
        '        }\n'
        f'        const uint64_t at = {ga}DeadlineV(due);  // V is read before any kernel lock\n'
        '        {\n'
        '            std::lock_guard<std::mutex> lock(g_timer_lock);\n'
        '            {\n'
        '                std::lock_guard<std::mutex> dl(g_dispatch);\n'
        '                SetSignal(*timer, 0);\n'
        '            }\n'
        '            const uint64_t seq = g_seq++;\n'
        '            g_timer_seq[timer.get()] = seq;\n'
        '            g_v_timers.emplace(std::make_pair(at, seq), VTimer{timer, period_ms, dpc, apc_thread, apc_routine, apc_context});\n'
        '        }\n'
        f'        {ga}SetWorkDeadline(NextSessionTimer());\n'
        '        return;\n'
        '    }\n'
        '    std::lock_guard<std::mutex> lock(g_timer_lock);\n    if (!g_timer_thread) {\n')
    return text


def adapt_scheduler_remove_dpc(text, replace_once):
    """KeRemoveQueueDpc drops a queued DPC during a netplay session (src/netplay/guest_run.h).

    Apply this to xboxkrnl.cpp after adapt_scheduler_delay. The SDK clears only the Inserted byte and leaves the entry
    queued, so the routine still ran. In a session the entry is dropped (the adapted objects.cpp). The SDK's host queue
    on the opt-out path is left as it was.
    """
    ga = 'openshao::netplay::guest_run::'
    return replace_once(text,
        'KERNEL_EXPORT(137, KeRemoveQueueDpc, 1) {\n    uint8_t was = G<uint8_t>(a[0] + 2);\n    G<uint8_t>(a[0] + 2) = 0;\n    return was;\n}\n',
        'bool RemoveSessionDpc(uint32_t dpc);  // the adapted objects.cpp\n'
        '\n'
        'KERNEL_EXPORT(137, KeRemoveQueueDpc, 1) {\n    uint8_t was = G<uint8_t>(a[0] + 2);\n    G<uint8_t>(a[0] + 2) = 0;\n'
        f'    if ({ga}Active()) RemoveSessionDpc(a[0]);\n'
        '    return was;\n}\n')


def adapt_scheduler_ports(text, replace_once):
    """The XPP port records are updated on V under the netplay guest scheduler during a session (src/netplay/guest_run.h).

    Apply this to xapi.cpp last. XInitDevices hands UpdatePorts to the scheduler, whose token holder runs it once per
    vertical blank on V; the 250 ms host poller then skips its update while the scheduler is active, so no host thread
    writes guest memory in a session. On the opt-out path and outside a session the poller keeps its host clock.
    """
    text = '#include "netplay/guest_run.h"\n' + text
    text = replace_once(text,
        '                std::this_thread::sleep_for(std::chrono::milliseconds(250));\n                UpdatePorts();\n',
        '                std::this_thread::sleep_for(std::chrono::milliseconds(250));\n'
        '                if (openshao::netplay::guest_run::Active()) continue;  // the vertical blanks on V update the ports in a session\n'
        '                UpdatePorts();\n')
    text = replace_once(text, '    if (!g_poller) {\n        g_poller = true;\n',
        '    openshao::netplay::guest_run::SetPortsHook([] { UpdatePorts(); });\n'
        '    if (!g_poller) {\n        g_poller = true;\n')
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--shadow-diagnostics", action="store_true", help="Include optional D3D12 shadow diagnostics")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    from prepare_static_runtime import adapt_dispatch
    dispatch = (args.sdk / "runtime/cpu/dispatch.cpp").read_text(encoding="utf-8")
    dispatch = adapt_dispatch(dispatch, replace_once)
    # Netplay session clock (src/netplay/session_clock.h): in a session the time stamp counter follows the frame count.
    dispatch = '#include "netplay/session_clock.h"\n' + dispatch
    dispatch = replace_once(dispatch, 'uint64_t x86_rdtsc() {\n    using namespace std::chrono;\n',
        'uint64_t x86_rdtsc() {\n'
        '    if (openshao::netplay::session_clock::ClockActive()) return openshao::netplay::session_clock::Tsc();\n'
        '    using namespace std::chrono;\n')
    # Guest scheduler (src/netplay/guest_run.h): guest code called from host code is nested one level deeper, so no
    # quantum switch happens inside it (host locks may be held).
    dispatch = '#include "netplay/guest_run_hook.h"\n' + dispatch
    dispatch = replace_once(dispatch, '    x86_icall(ctx, g_base, fn);\n    uint32_t result = ctx.eax;\n',
        '    {\n'
        '        openshao::netplay::guest_run::DepthScope depth;\n'
        '        x86_icall(ctx, g_base, fn);\n'
        '    }\n'
        '    uint32_t result = ctx.eax;\n')
    (args.out / "dispatch.cpp").write_text(dispatch, encoding="utf-8")
    krnl = (args.sdk / "runtime/kernel/xboxkrnl.cpp").read_text(encoding="utf-8")
    krnl = adapt_session_wait_delay(adapt_session_clock(krnl, replace_once), replace_once)
    krnl = adapt_scheduler_delay(krnl, replace_once)
    krnl = adapt_scheduler_remove_dpc(krnl, replace_once)
    (args.out / "xboxkrnl.cpp").write_text(krnl, encoding="utf-8")
    objects = (args.sdk / "runtime/kernel/objects.cpp").read_text(encoding="utf-8")
    objects = adapt_scheduler_objects(adapt_session_wait_objects(objects, replace_once), replace_once)
    objects = adapt_scheduler_timers(objects, replace_once)
    (args.out / "objects.cpp").write_text(objects, encoding="utf-8")
    threads = (args.sdk / "runtime/kernel/threads.cpp").read_text(encoding="utf-8")
    (args.out / "threads.cpp").write_text(adapt_scheduler_threads(threads, replace_once), encoding="utf-8")
    log = (args.sdk / "runtime/core/log.cpp").read_text(encoding="utf-8")
    log = '#include "diagnostic_privacy.h"\n' + log
    log = replace_once(log, '    va_end(ap);', '    va_end(ap);\n    const auto safe = openshao::privacy::Redact(msg);')
    log = log.replace('size_t(tid), msg)', 'size_t(tid), safe.c_str())').replace(' : "", msg)', ' : "", safe.c_str())')
    (args.out / "log.cpp").write_text(log, encoding="utf-8")
    text = (args.sdk / "runtime/app/main.cpp").read_text(encoding="utf-8")
    text = '#include "discord_presence.h"\n#include "support_report.h"\n#include "host.h"\n#include "launcher.h"\n#include "language_pack.h"\n#include "window.h"\n#include "performance_overlay.h"\n#include "photo_mode.h"\n#include "runtime_paths.h"\n#include <cstdlib>\n' + text
    text = replace_once(text, '#include <windows.h>', '#include <windows.h>\n#include <shobjidl.h>')
    text = replace_once(text, '    auto dir = ExeDir() / "CrashDumps";',
        '    logx::Flush();\n'
        '    if (openshao::support::NotifyCrash(e && e->ExceptionRecord ? e->ExceptionRecord->ExceptionCode : 0,\n'
        '            e && e->ExceptionRecord ? reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress) : 0, e))\n'
        '        return EXCEPTION_EXECUTE_HANDLER;\n'
        '    auto dir = openshao::paths::Crashes();')
    text = replace_once(text, 'logx::Init((app::ExeDir() / "logs").string(), log, relaunched);',
        'logx::Init(openshao::paths::Logs().string(), log, relaunched);')
    text = replace_once(text, '    else app::LogSystem();', '')
    text = replace_once(text, '    // the dump holds no guest memory: the guest registers and return addresses go to the log\n',
        '    // Flush native and guest diagnostics before the worker snapshots the session log.\n'
        '    if (e && e->ExceptionRecord) {\n'
        '        const auto* record = e->ExceptionRecord;\n'
        '        LOGE("Native exception %08lX at %p (Windows thread %lu)", record->ExceptionCode, record->ExceptionAddress, GetCurrentThreadId());\n'
        '        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {\n'
        '            const auto* address = reinterpret_cast<void*>(record->ExceptionInformation[1]);\n'
        '            LOGE("Access violation: operation=%llu address=%p", static_cast<unsigned long long>(record->ExceptionInformation[0]), address);\n'
        '            MEMORY_BASIC_INFORMATION region{};\n'
        '            if (VirtualQuery(address, &region, sizeof(region)))\n'
        '                LOGE("Memory region: base=%p size=%llu state=%08lX protection=%08lX type=%08lX",\n'
        '                     region.BaseAddress, static_cast<unsigned long long>(region.RegionSize), region.State, region.Protect, region.Type);\n'
        '        }\n'
        '    }\n')
    text = replace_once(text, 'MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory)',
        'MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory |\n'
        '                                    MiniDumpWithFullMemoryInfo | MiniDumpFilterModulePaths)')
    text = replace_once(text, '    CloseHandle(f);\n    logx::Flush();',
        '    CloseHandle(f);\n    logx::Flush();\n'
        '    openshao::paths::ReportError(L"OpenShao stopped because of an unexpected error.", dir / name);')
    text = replace_once(text, 'if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;',
        'if (f == INVALID_HANDLE_VALUE) { LOGE("Cannot create crash report (Windows error %lu)", GetLastError()); openshao::paths::ReportError(L"OpenShao stopped. A crash report could not be written."); return EXCEPTION_CONTINUE_SEARCH; }')
    message_callback = '    if (intptr_t result = 0; kGame.message && kGame.message(hwnd, msg, wp, lp, &result)) return result;'
    text = replace_once(text, message_callback + '\n', '')
    text = replace_once(text, 'LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {',
        'LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {\n'
        '    if (openshao::performance::Message(msg, wp, lp)) return 0;\n'
        '    if (openshao::photo_mode::Message(msg, wp, lp)) return 0;\n' + message_callback)
    text = replace_once(text, "if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler", "if (!openshao::options.background && ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler")
    text = replace_once(text, "void ApplyNow() {", "void ApplyNow() {\n    if (openshao::options.background) return;")
    window_begin = text.index('    if (s.display_mode == DisplayMode::Windowed) {')
    window_end = text.index('\n}\n\nLRESULT CALLBACK WndProc', window_begin)
    text = replace_once(text, text[window_begin:window_end],
        '    if (!openshao::window::Place(g_hwnd, s.display_mode == DisplayMode::Windowed, s.width, s.height))\n'
        '        LOGE("Cannot apply the selected window mode (%lu)", GetLastError());')
    text = replace_once(text, '    Mode out = Output();\n', '')
    text = replace_once(text, '    LONG_PTR visible = IsWindowVisible(g_hwnd) ? WS_VISIBLE : 0;  // a window held back for a splash or handover stays so\n', '')
    text = replace_once(text, "case WM_ACTIVATE:", "case WM_ACTIVATE:\n            if (openshao::options.background) return 0;")
    text = replace_once(text, 'PostMessageW(hwnd, kApplyDisplay, 0, 0);',
        'PostMessageW(hwnd, kApplyDisplay, 1, 0);')
    text = replace_once(text, '        case kApplyDisplay:\n',
        '        case kApplyDisplay:\n'
        '            // A queued focus restore can outlive another Alt+Tab. Explicit settings use wp == 0.\n'
        '            if (wp && GetForegroundWindow() != hwnd) {\n'
        '                g_apply_posted = false;\n'
        '                return 0;\n'
        '            }\n')
    text = replace_once(text, "case kOpenWindow:", "case kOpenWindow:\n            if (openshao::options.background) return 0;")
    text = replace_once(text, "int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {", "int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {\n    const int configured = openshao::Configure();\n    if (configured) return configured == 1 ? 0 : configured;")
    text = replace_once(text, "app::Load();",
        'LOGR("OpenShao version: %s", OPENSHAO_RECOMP_VERSION);\n'
        '    if (!openshao::options.background && openshao::options.launcher_test.empty() && !openshao::support::StartMonitor({openshao::paths::Root(), logx::Path(), OPENSHAO_RECOMP_VERSION}))\n'
        '        LOGE("Automatic crash report worker is unavailable; using the local error handler.");\n'
        '    LOGR("Startup stage: settings");\n'
        '    app::Load();\n    app::LogSystem();\n'
        '    openshao::discord::SetState(openshao::discord::State::Launcher, openshao::options, openshao::launcher::DiscordPresenceEnabled());\n'
        '    LOGR("Startup stage: launcher");\n'
        '    if (openshao::options.background) {\n        app::Get().display_mode = app::DisplayMode::Windowed;\n        app::Get().width = 640; app::Get().height = 480;\n    }\n    openshao::StartWatchdog();')
    text = replace_once(text, '    openshao::StartWatchdog();',
        '    if (openshao::options.configure_only || (!openshao::options.background && !openshao::options.validate_disc && !openshao::options.validate_language_pack && !openshao::options.setup && !openshao::options.no_launcher)) {\n'
        '        if (!openshao::launcher::Show()) return 0;\n'
        '    }\n'
        '    openshao::discord::SetState(openshao::discord::State::Playing, openshao::options, openshao::launcher::DiscordPresenceEnabled());\n'
        '    openshao::StartWatchdog();')
    text = replace_once(text, '        app::Get().width = 640; app::Get().height = 480;',
        '        app::Get().width = 640; app::Get().height = 480;\n'
        '        if (std::getenv("XBE_CAPTURE_DIR")) if (const char* v = std::getenv("OPENSHAO_CAPTURE_RENDER_PERCENT")) {\n'
        '            const int percent = std::atoi(v);\n'
        '            if (percent >= 25 && percent <= 400) app::Get().render_percent = percent;\n'
        '        }')
    text = replace_once(text, "if (!app::FindGame(game)) return 1;", "if (!openshao::options.host_test && !app::FindGame(game)) return 3;\n    if (openshao::options.validate_disc) { std::printf(\"{\\\"valid\\\":true}\\n\"); return 0; }")
    text = replace_once(text, '    if (openshao::options.validate_disc) {',
        '    if (openshao::options.validate_language_pack) {\n'
        '        const auto& stats = openshao::language::Statistics();\n'
        '        std::printf("{\\"language_pack_valid\\":true,\\"direct_loading\\":true,\\"resources\\":%u,\\"voice_names\\":%u,\\"voice_occurrences\\":%u,\\"movies\\":%u}\\n",\n'
        '            stats.archive.resources, stats.archive.voice_names, stats.archive.voice_occurrences, stats.movies);\n'
        '        return 0;\n'
        '    }\n'
        '    if (openshao::options.validate_disc) {')
    text = replace_once(text, '    wc.hbrBackground =',
        '    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));\n    wc.hbrBackground =')
    text = replace_once(text, '    RegisterClassExW(&wc);',
        '    SetCurrentProcessExplicitAppUserModelID(L"OpenShao");\n    RegisterClassExW(&wc);')
    text = replace_once(text, "bool splash = app::OpenSplash(), handover = app::StartHandover();", "bool splash = !openshao::options.background && app::OpenSplash();\n    bool handover = !openshao::options.background && app::StartHandover();")
    text = replace_once(text, "CreateWindowExW(0, wc.lpszClassName", "CreateWindowExW(openshao::options.background ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0, wc.lpszClassName")
    text = replace_once(text, "} else if (!splash) {", "} else if (!splash && !openshao::options.background) {")
    text = replace_once(text, "    IMGUI_CHECKVERSION();", "    if (!app::g_hwnd) return 4;\n    if (openshao::options.host_test) {\n        app::OpenGameWindow(); app::ApplyDisplay();\n        MSG pending;\n        while (PeekMessageW(&pending, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&pending);\n        return openshao::CheckHiddenWindow(app::g_hwnd, app::g_mode_changed);\n    }\n    IMGUI_CHECKVERSION();")
    text = replace_once(text, '        MessageBoxW(app::g_hwnd, L"The game failed to start, see the log in the logs folder.", app::kGame.short_title,\n                    MB_ICONERROR);',
        '        openshao::paths::ReportError(L"The game failed to start.");')
    text = replace_once(text, "    input::Init();", "    if (!openshao::options.background || openshao::options.virtual_gamepads) input::Init();")
    text = replace_once(text, '(app::ExeDir() / hdd).string()', 'save_directory.string()')
    text = replace_once(text, '    if (app::Instance())\n        SetWindowTextW',
        '    std::filesystem::path save_directory;\n'
        '    openshao::storage::DirectoryLock save_lock;\n'
        '    if (!openshao::OpenSaveDirectory(hdd, save_directory, save_lock)) return 6;\n'
        '    if (app::Instance())\n        SetWindowTextW')
    text = '#include "restart.h"\n' + text
    text = replace_once(text, 'bool relaunched = std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;',
        'bool relaunched = openshao::options.resume_main_menu || std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;')
    text = replace_once(text, '    app::Load();',
        '    app::Load();\n    { std::string error; if (!openshao::restart::ContinueStartup(error)) { LOGE("Language restart: %s", error.c_str()); return 8; } }')
    text = replace_once(text, 'bool splash = !openshao::options.background && app::OpenSplash();',
        'bool splash = !openshao::options.background && !openshao::options.resume_main_menu && app::OpenSplash();')
    text = replace_once(text, '    if (!app::PrepareGameCode(game)) return 1;\n', '')
    (args.out / "main.cpp").write_text(text, encoding="utf-8")
    settings = (args.sdk / "runtime/app/settings.cpp").read_text(encoding="utf-8")
    settings = '#include "launcher.h"\n#include "photo_mode.h"\n#include "runtime_paths.h"\n' + settings
    # A High or Max photo raises the render scale for a few frames.
    settings = replace_once(settings, '    float h = CachedOutput().height * (Get().render_percent / 100.0f);\n',
        '    float h = CachedOutput().height * (Get().render_percent / 100.0f);\n    h *= openshao::photo_mode::RenderBoost(h);\n')
    settings = replace_once(settings, 'return ExeDir() / kGame.settings;', 'return openshao::paths::Config();')
    wide_begin = settings.index('bool Widescreen() {')
    wide_end = settings.index('\n}', wide_begin) + 2
    settings = settings[:wide_begin] + 'bool Widescreen() {\n    return openshao::aspect::Current() > openshao::aspect::Original + .0001f;\n}\n' + settings[wide_end:]
    # Linux: the desktop size comes from the SDL platform layer.
    settings = replace_once(settings, '#include <windows.h>\n', '#ifdef _WIN32\n#include <windows.h>\n#endif\n')
    settings = replace_once(settings, 'Mode Desktop() {\n', 'Mode PlatformDesktop();\nMode Desktop() {\n#ifndef _WIN32\n    return PlatformDesktop();\n#else\n')
    settings = replace_once(settings, 'Mode CachedOutput() {\n', 'Mode CachedOutput() {\n#ifndef _WIN32\n    return Output();\n#else\n')
    settings = replace_once(settings, '    return mode;\n}', '    return mode;\n#endif\n}')
    settings = replace_once(settings, '    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};\n}',
        '    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};\n#endif\n}')
    settings = replace_once(settings, '    std::ofstream f(File());\n    f << Table() << "\\n";',
        '    std::string error;\n    if (!openshao::launcher::Persist(Table(), error)) LOGE("Cannot save settings: %s", error.c_str());')
    (args.out / "settings.cpp").write_text(settings, encoding="utf-8")
    files = (args.sdk / "runtime/kernel/files.cpp").read_text(encoding="utf-8")
    files = '#ifdef _WIN32\n#ifndef NOMINMAX\n#define NOMINMAX\n#endif\n#include <windows.h>\n#undef CreateSymbolicLink\n#endif\n#include "save_storage.h"\n#include "runtime_paths.h"\n#include "language_pack.h"\n#include <cerrno>\n' + files
    for partition in ("X", "Y", "Z"):
        files = replace_once(files, f'= d / "{partition}";', f'= openshao::paths::Cache() / "xbox/{partition}";')
    files = replace_once(files, '    bool delete_on_close = false;', '    bool delete_on_close = false;\n    bool backed_up = false;')
    files = replace_once(files, '    fs::path d = data_dir;', '    openshao::storage::SetDataRoot(data_dir);\n    fs::path d = data_dir;')
    files = replace_once(files, '    FILE* fp = std::fopen(host.c_str(), mode);',
        '    bool backed_up = false;\n'
        '    if (exists && mode[0] == \'w\') {\n'
        '        uint32_t status = openshao::storage::BeforeWrite(host);\n'
        '        if (status) { LOGE("save backup failed before overwrite: %s (%08X)", host.c_str(), status); IoStatus(iosb, status, 0); return status; }\n'
        '        backed_up = true;\n'
        '    }\n'
        '    FILE* fp = std::fopen(host.c_str(), mode);')
    files = replace_once(files, '    f->delete_on_close = options & 0x1000;', '    f->backed_up = backed_up;\n    f->delete_on_close = options & 0x1000;')
    files = replace_once(files, '    bool backed_up = false;\n    if (exists && mode[0]',
        '    if (exists && (options & 0x1000)) {\n'
        '        uint32_t status = openshao::storage::BeforeWrite(host);\n'
        '        if (status) { IoStatus(iosb, status, 0); return status; }\n'
        '    }\n'
        '    bool backed_up = false;\n    if (exists && mode[0]')
    files = replace_once(files, '    uint64_t pos = Offset(*f, off);',
        '    if (write && !f->backed_up) {\n'
        '        uint32_t status = openshao::storage::BeforeWrite(f->host);\n'
        '        if (status) { LOGE("save backup failed before write: %s (%08X)", f->host.string().c_str(), status); return Finish(*f, status, 0, event, apc, apc_ctx, iosb); }\n'
        '        f->backed_up = true;\n'
        '    }\n'
        '    uint64_t pos = Offset(*f, off);')
    files = replace_once(files, '    if (write && n < len) return Finish(*f, 0xC000007F, n, event, apc, apc_ctx, iosb);  // disk full',
        '    if (write && n < len) return Finish(*f, errno == ENOSPC ? openshao::storage::kDiskFull : openshao::storage::kIoError, n, event, apc, apc_ctx, iosb);\n'
        '    if (write && openshao::storage::IsSave(f->host)) {\n'
        '        uint32_t status = openshao::storage::Flush(f->fp);\n'
        '        if (status) { LOGE("save write flush failed: %s (%08X)", f->host.string().c_str(), status); return Finish(*f, status, n, event, apc, apc_ctx, iosb); }\n'
        '    }')
    files = replace_once(files, '    if (f->fp) {\n        std::fflush(f->fp);\n        size = fs::file_size(f->host, ec);\n    }',
        '    if (f->fp) {\n'
        '        uint32_t status = openshao::storage::Flush(f->fp);\n'
        '        if (status) { IoStatus(iosb, status, 0); return status; }\n'
        '        size = fs::file_size(f->host, ec);\n'
        '        if (ec) { IoStatus(iosb, openshao::storage::kIoError, 0); return openshao::storage::kIoError; }\n'
        '    }')
    files = replace_once(files, '                std::fflush(f->fp);\n                uint64_t size = fs::file_size(f->host, ec);\n                if (cls == 20 || R64(in) < size) fs::resize_file(f->host, R64(in), ec);',
        '                uint32_t status = openshao::storage::Flush(f->fp);\n'
        '                if (status) { IoStatus(iosb, status, 0); return status; }\n'
        '                uint64_t size = fs::file_size(f->host, ec);\n'
        '                if (ec) { IoStatus(iosb, openshao::storage::kIoError, 0); return openshao::storage::kIoError; }\n'
        '                if ((cls == 20 || R64(in) < size) && R64(in) != size) {\n'
        '                    if (!f->backed_up) { status = openshao::storage::BeforeWrite(f->host); if (status) { IoStatus(iosb, status, 0); return status; } f->backed_up = true; }\n'
        '                    fs::resize_file(f->host, R64(in), ec);\n'
        '                    if (ec) { IoStatus(iosb, openshao::storage::kIoError, 0); return openshao::storage::kIoError; }\n'
        '                }')
    files = replace_once(files, '            f->delete_on_close = G<uint8_t>(in) != 0;',
        '            if (G<uint8_t>(in) && !f->backed_up) {\n'
        '                uint32_t status = openshao::storage::BeforeWrite(f->host);\n'
        '                if (status) { IoStatus(iosb, status, 0); return status; }\n'
        '                f->backed_up = true;\n'
        '            }\n'
        '            f->delete_on_close = G<uint8_t>(in) != 0;')
    files = replace_once(files, '            fs::rename(f->host, host, ec);',
        '            uint32_t status = openshao::storage::BeforeWrite(f->host);\n'
        '            if (!status) status = openshao::storage::BeforeWrite(host);\n'
        '            if (status) { IoStatus(iosb, status, 0); return status; }\n'
        '            fs::rename(f->host, host, ec);')
    files = replace_once(files, '    if (host.empty() || !fs::remove(host, ec)) return kObjectNameNotFound;',
        '    if (host.empty()) return kObjectNameNotFound;\n'
        '    uint32_t status = openshao::storage::BeforeWrite(host);\n'
        '    if (status) { LOGE("save backup failed before delete: %s (%08X)", host.c_str(), status); return status; }\n'
        '    if (!fs::remove(host, ec)) return kObjectNameNotFound;')
    flush_begin = files.index('KERNEL_EXPORT(198, NtFlushBuffersFile, 2) {')
    flush_end = files.index('\nKERNEL_EXPORT(200,', flush_begin)
    files = files[:flush_begin] + '''KERNEL_EXPORT(198, NtFlushBuffersFile, 2) {
    auto f = FileFromHandle(a[0]);
    uint32_t status = kInvalidHandle;
    if (f && f->fp) {
        std::lock_guard<std::mutex> lock(f->io);
        status = openshao::storage::Flush(f->fp);
        if (status) LOGE("file flush failed: %s (%08X)", f->host.string().c_str(), status);
    }
    IoStatus(a[1], status, 0);
    return status;
}
''' + files[flush_end:]
    volume_begin = files.index('    std::memset(HostPtr(out), 0, len);', files.index('KERNEL_EXPORT(218,'))
    files = files[:volume_begin] + '''    auto file = FileFromHandle(a[0]);
    if (!file) { IoStatus(iosb, kInvalidHandle, 0); return kInvalidHandle; }
    uint32_t needed = cls == 3 ? 0x18 : cls == 7 ? 0x20 : cls == 1 ? 0x18 : cls == 5 ? 0x10 : 0;
    if (needed && len < needed) { IoStatus(iosb, kBufferTooSmall, 0); return kBufferTooSmall; }
    uint64_t capacity = 0, available = 0, free = 0;
    if (cls == 3 || cls == 7) {
        std::error_code ec;
        const auto path = file->entry ? MountedDisc()->Path().parent_path() : file->dir ? file->host : file->host.parent_path();
        const auto space = fs::space(path, ec);
        if (ec) { IoStatus(iosb, openshao::storage::kIoError, 0); return openshao::storage::kIoError; }
        capacity = space.capacity / 16384; available = space.available / 16384; free = space.free / 16384;
    }
''' + files[volume_begin:]
    files = replace_once(files, 'case 3:  // FileFsSizeInformation: 16 GiB total, 8 GiB free in 16 KiB units', 'case 3:  // FileFsSizeInformation, real host space in 16 KiB units')
    files = files.replace('W64(out, 0x100000);', 'W64(out, capacity);').replace('W64(out + 8, 0x80000);', 'W64(out + 8, available);').replace('W64(out + 0x10, 0x80000);', 'W64(out + 0x10, free);')
    files = replace_once(files, '    bool dir = false;', '    bool read_only = false;\n    bool dir = false;')
    files = replace_once(files, '    bool disc = false;', '    bool read_only = false;\n    bool disc = false;')
    files = replace_once(files, '    if (best->first == kCdRom)\n',
        '    if (best->first == kCdRom) {\n'
        '        const auto overlay = openshao::language::OverlayFile(parts);\n'
        '        if (overlay) return {{}, true, false, nullptr, overlay};\n'
        '    }\n'
        '    if (best->first == kCdRom)\n')
    files = replace_once(files, 'return {{}, true, disc->Find(parts)};', 'return {{}, true, true, disc->Find(parts)};')
    files = replace_once(files, '    return {MatchCase(best->second, parts).string()};', '''    const bool read_only = best->first == kCdRom;
    if (read_only) {
        auto current = best->second;
        for (const auto& part : parts) {
            if (part == "..") return {};
            current /= part;
#ifdef _WIN32
            if (GetFileAttributesW(current.c_str()) != INVALID_FILE_ATTRIBUTES &&
                (GetFileAttributesW(current.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
#else
            std::error_code link_error;
            if (std::filesystem::is_symlink(current, link_error)) return {};
#endif
        }
    }
    return {MatchCase(best->second, parts).string(), read_only};''')
    files = replace_once(files,
        '    if (f->entry) FillNetworkInfo(out + 8, *f->disc_entries[i]);\n'
        '    else FillNetworkInfo(out + 8, f->entries[i].path());',
        '    const auto child = (f->read_only || f->entry) ? Resolve(f->xbox + "\\\\" + fname, 0) : Target{};\n'
        '    if (child.virtual_file) FillNetworkInfo(out + 8, 0, child.virtual_file->Size(), false);\n'
        '    else if (child.read_only && !child.disc && !child.host.empty()) FillNetworkInfo(out + 8, child.host);\n'
        '    else if (f->entry) FillNetworkInfo(out + 8, *f->disc_entries[i]);\n'
        '    else FillNetworkInfo(out + 8, f->entries[i].path());')
    files = replace_once(files, '        fs::create_directories(v, ec);', '        if (k != kCdRom) fs::create_directories(v, ec);')
    files = replace_once(files, '    bool exists = fs::exists(host, ec);', '''    bool exists = fs::exists(host, ec);
    if (t.read_only && (!exists || (disposition != 1 && disposition != 3) || (options & 0x1000))) {
        const auto status = exists ? kAccessDenied : kObjectNameNotFound;
        IoStatus(iosb, status, 0);
        return status;
    }''')
    files = files.replace('\n    f->host = host;', '\n    f->read_only = t.read_only;\n    f->host = host;')
    files = replace_once(files, '\n        f->host = host;', '\n        f->read_only = t.read_only;\n        f->host = host;')
    files = replace_once(files, '    FILE* fp = std::fopen(host.c_str(), mode);',
        '    if (t.read_only) mode = "rb";\n    FILE* fp = std::fopen(host.c_str(), mode);')
    files = replace_once(files, '    auto f = std::make_shared<File>();\n    f->read_only = t.read_only;\n    f->host = host;\n    f->xbox = Normalize(name);\n    f->dir = fs::is_directory(host, ec);',
        '    if (t.read_only && (options & 0x1000)) return kAccessDenied;\n    auto f = std::make_shared<File>();\n    f->read_only = t.read_only;\n    f->host = host;\n    f->xbox = Normalize(name);\n    f->dir = fs::is_directory(host, ec);')
    files = replace_once(files, 'f->fp = std::fopen(host.c_str(), "r+b");', 'f->fp = std::fopen(host.c_str(), t.read_only ? "rb" : "r+b");')
    files = replace_once(files, 'if (write && f->entry)', 'if (write && (f->entry || f->read_only))')
    files = replace_once(files, 'if (f->entry && cls != 14 && cls != 4)', 'if ((f->entry || f->read_only) && cls != 14 && cls != 4)')
    files = replace_once(files, '    if (f->fp) {\n        uint32_t status = openshao::storage::Flush(f->fp);',
        '    if (f->fp && !f->read_only) {\n        uint32_t status = openshao::storage::Flush(f->fp);')
    files = replace_once(files, '            std::string host = ResolvePath(target, root);',
        '            const auto destination = Resolve(target, root);\n            if (destination.read_only || destination.disc) return kAccessDenied;\n            std::string host = destination.host;')
    files = replace_once(files, '    std::string host = ResolvePath(ReadAnsiString(R32(a[0] + 4)), R32(a[0]));',
        '    const auto destination = Resolve(ReadAnsiString(R32(a[0] + 4)), R32(a[0]));\n    if (destination.read_only || destination.disc) return kAccessDenied;\n    std::string host = destination.host;')
    files = replace_once(files, '    if (f && f->fp) {\n        std::lock_guard<std::mutex> lock(f->io);',
        '    if (f && (f->read_only || f->entry)) status = kSuccess;\n    else if (f && f->fp) {\n        std::lock_guard<std::mutex> lock(f->io);')
    files = replace_once(files, '    fs::path host;',
        '    std::shared_ptr<const openshao::language::VirtualFile> virtual_file;\n    fs::path host;')
    files = replace_once(files, '    const Disc::Entry* entry = nullptr;  // there: the file or folder, null when missing',
        '    const Disc::Entry* entry = nullptr;  // there: the file or folder, null when missing\n'
        '    std::shared_ptr<const openshao::language::VirtualFile> virtual_file;')
    files = replace_once(files, 'uint32_t OpenOnDisc(', '''uint32_t OpenVirtual(const Target& target, const std::string& name, uint32_t handle_out,
                     uint32_t iosb, uint32_t disposition, uint32_t options) {
    const auto status = (disposition != 1 && disposition != 3) || (options & 0x1000) ? kAccessDenied :
                        options & 1 ? kNotADirectory : kSuccess;
    if (status) { IoStatus(iosb, status, 0); return status; }
    auto file = std::make_shared<File>();
    file->virtual_file = target.virtual_file; file->read_only = true; file->xbox = Normalize(name);
    file->host = MountedDisc() ? MountedDisc()->Path() : g_devices.at(kCdRom) / "virtual";
    W32(handle_out, NewHandle(file)); IoStatus(iosb, kSuccess, 1);
    LOG_FIRST(40, "open direct language file %s", name.c_str());
    return kSuccess;
}

uint32_t OpenOnDisc(''')
    files = replace_once(files, '    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, disposition, options);',
        '    if (t.virtual_file) return OpenVirtual(t, name, handle_out, iosb, disposition, options);\n'
        '    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, disposition, options);')
    files = replace_once(files, '    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, 1, options);',
        '    if (t.virtual_file) return OpenVirtual(t, name, handle_out, iosb, 1, options);\n'
        '    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, 1, options);')
    files = replace_once(files, '    Target t = Resolve(xbox_path, 0);\n    if (t.disc) {',
        '    Target t = Resolve(xbox_path, 0);\n'
        '    if (t.virtual_file) {\n'
        '        out.resize(size_t(t.virtual_file->Size())); size_t count;\n'
        '        return t.virtual_file->Read(0, out, count) && count == out.size();\n'
        '    }\n    if (t.disc) {')
    files = replace_once(files, 'if (!f || (!f->fp && !f->entry))', 'if (!f || (!f->fp && !f->entry && !f->virtual_file))')
    files = replace_once(files, '        size_t done = f->entry ?', '''        size_t done = 0;
        if (f->virtual_file) {
            if (!f->virtual_file->Read(pos + n, std::span<uint8_t>(static_cast<uint8_t*>(HostPtr(at)), chunk), done))
                return Finish(*f, openshao::storage::kIoError, n, event, apc, apc_ctx, iosb);
        } else done = f->entry ?''')
    files = replace_once(files, 'uint64_t size = f->dir ? 0 : f->entry ?',
        'uint64_t size = f->dir ? 0 : f->virtual_file ? f->virtual_file->Size() : f->entry ?')
    files = replace_once(files, 'uint64_t t = f->entry ?', 'uint64_t t = f->virtual_file ? 0 : f->entry ?')
    files = replace_once(files, '            if (f->entry) FillNetworkInfo(out, *f->entry);',
        '            if (f->virtual_file) FillNetworkInfo(out, 0, f->virtual_file->Size(), false);\n'
        '            else if (f->entry) FillNetworkInfo(out, *f->entry);')
    files = replace_once(files, '    if (t.disc ? !t.entry : t.host.empty() || !fs::exists(t.host, ec)) {',
        '    if (!t.virtual_file && (t.disc ? !t.entry : t.host.empty() || !fs::exists(t.host, ec))) {')
    files = replace_once(files, '    if (t.disc) FillNetworkInfo(a[1], *t.entry);',
        '    if (t.virtual_file) FillNetworkInfo(a[1], 0, t.virtual_file->Size(), false);\n'
        '    else if (t.disc) FillNetworkInfo(a[1], *t.entry);')
    # Log missing guest files as "game:sound/x.adx" so the diagnostic path filter keeps them.
    files = replace_once(files, 'uint32_t OpenOnDisc(const Disc::Entry* e,',
        'static std::string SafeGuestName(std::string name) {\n'
        '    for (char& c : name) if (c == \'\\\\\') c = \'/\';\n'
        '    for (const char* prefix : {"/?" "?/", "/Device/CdRom0/", "/Device/Harddisk0/"})\n'
        '        if (name.rfind(prefix, 0) == 0) { name.erase(0, std::char_traits<char>::length(prefix)); break; }\n'
        '    if (name.size() >= 2 && name[1] == \':\') name.erase(0, 2);\n'
        '    while (!name.empty() && name.front() == \'/\') name.erase(0, 1);\n'
        '    return "game:" + name;\n'
        '}\n\n'
        'uint32_t OpenOnDisc(const Disc::Entry* e,')
    missing = 'LOG_FIRST(200, "missing %s", name.c_str());'
    if files.count(missing) != 4:
        raise SystemExit("prepare_recomp_runtime: expected four missing-file logs in files.cpp")
    files = files.replace(missing, 'LOG_FIRST(200, "missing guest file %s", SafeGuestName(name).c_str());')
    # Opened guest files use the same form, so a report shows which music or sound was loaded.
    opened = 'LOG_FIRST(400, "open %s", name.c_str());'
    if files.count(opened) != 2:
        raise SystemExit("prepare_recomp_runtime: expected two open-file logs in files.cpp")
    files = files.replace(opened, 'LOG_FIRST(3000, "open guest file %s", SafeGuestName(name).c_str());')
    (args.out / "files.cpp").write_text(files, encoding="utf-8")
    boot = (args.sdk / "runtime/kernel/boot.cpp").read_text(encoding="utf-8")
    boot = '#include "discord_presence.h"\n#include "support_report.h"\n#include "host.h"\n#include "runtime_paths.h"\n#include "language_pack.h"\n#include "mods/runtime.h"\n' + boot
    boot = replace_once(boot, '    if (app::kGame.loaded) app::kGame.loaded();',
        '    std::string language_error;\n'
        '    if (!openshao::language::ApplyFonts(std::span<uint8_t>(g_base, X86ImageEnd), language_error)) {\n'
        '        LOGE("Language font setup failed: %s", language_error.c_str());\n'
        '        return false;\n'
        '    }\n'
        '    if (openshao::language::CreditsEnabled()) LOGR("Translated fonts applied to guest memory");\n'
        '    if (app::kGame.loaded) app::kGame.loaded();')
    boot = replace_once(boot,'    dispatch::Init();',
        '    dispatch::Init();\n'
        '    std::string mod_error;\n'
        '    if (!openshao::mods::StartRoutines(g_base, mod_error)) {\n'
        '        LOGE("Mod routine setup failed: %s", mod_error.c_str());\n'
        '        openshao::paths::ReportError(std::filesystem::path(std::u8string(mod_error.begin(), mod_error.end())).wstring());\n'
        '        return false;\n'
        '    }')
    boot = replace_once(boot, 'return g_launch_file.substr(0, g_launch_file.find_last_of("/\\\\") + 1) + "display.bin";',
        'return (openshao::paths::Cache() / "display.bin").string();')
    boot = replace_once(boot, '    std::_Exit(code);',
        '    openshao::discord::Shutdown();\n'
        '    if (code) openshao::paths::ReportError(L"The game stopped with error code " + std::to_wstring(code) + L".");\n    openshao::support::StopMonitor();\n    std::_Exit(code);')
    # The runtime exits with _Exit, which skips atexit: complete netplay files first.
    boot = '#include "netplay/session.h"\n' + boot
    boot = replace_once(boot, '    LOGR("Exit (%d)", code);', '    openshao::netplay::session::Finish();\n    LOGR("Exit (%d)", code);')
    boot = replace_once(boot, "void Relaunch(const char* exe) {", "void Relaunch(const char* exe) {\n    if (openshao::options.background) { LOGE(\"Relaunch refused during isolated background test\"); Shutdown(50); }")
    (args.out / "boot.cpp").write_text(boot, encoding="utf-8")
    pads = (args.sdk / "runtime/core/input.cpp").read_text(encoding="utf-8")
    pads = '#include "host.h"\n' + pads
    pads = replace_once(pads, "Pad Poll(int port) {", "Pad Poll(int port) {\n    if (openshao::options.background) {\n        Pad p{}; p.connected = port == 0;\n        if (app::kGame.pad) app::kGame.pad(port, p);\n        return p;\n    }")
    pads = replace_once(pads, "void Rumble(int port, uint16_t left, uint16_t right) {", "void Rumble(int port, uint16_t left, uint16_t right) {\n    if (openshao::options.background) return;")
    (args.out / "input.cpp").write_text(pads, encoding="utf-8")
    xapi = (args.sdk / "runtime/xdk/xapi.cpp").read_text(encoding="utf-8")
    # Publish the first insertion through the poller, or XGetDeviceChanges never reports it.
    xapi = replace_once(xapi, "    UpdatePorts();\n    if (!g_poller)", "    if (!g_poller)")
    # Switch ports before XInputGetState returns the new player's first state.
    xapi = replace_once(xapi, "HLE_STDCALL(XInputGetState, 2) {",
        "void SyncRetailFrontendMode();\nHLE_STDCALL(XInputGetState, 2) {\n    SyncRetailFrontendMode();")
    # The save-list delete question answers with A and B; the game must not see them meanwhile.
    xapi = replace_once(xapi, "void SyncRetailFrontendMode();\nHLE_STDCALL(XInputGetState, 2) {",
        "namespace openshao::save_pages { void HoldAnswer(input::Pad& pad); }\nvoid SyncRetailFrontendMode();\nHLE_STDCALL(XInputGetState, 2) {")
    xapi = replace_once(xapi, "    input::Pad p = input::Poll(int(port));\n    if (!p.connected) return 1167;  // ERROR_DEVICE_NOT_CONNECTED",
        "    input::Pad p = input::Poll(int(port));\n    openshao::save_pages::HoldAnswer(p);\n"
        "    if (!p.connected) return 1167;  // ERROR_DEVICE_NOT_CONNECTED\n"
        "    if (p.analog[5] && openshao::campaign_finishers::BlocksTutorialWhite(port)) p.analog[5] = 0;")
    xapi = replace_once(xapi, "    g_handles[h] = {port, 0, {}};", "    g_handles[h] = {port, 0, {}};\n    LOGI(\"openshao input: open port=%u handle=%08X caller=%08X\", port, h, R32(ctx.esp));")
    xapi = replace_once(xapi, "    h.last = p;", """    if (!h.last.connected || h.last.buttons != p.buttons ||
        std::memcmp(h.last.analog, p.analog, sizeof(p.analog)) ||
        h.last.lx != p.lx || h.last.ly != p.ly || h.last.rx != p.rx || h.last.ry != p.ry)
        LOGI("openshao input: state port=%u packet=%u buttons=%04X A=%u B=%u X=%u Y=%u black=%u white=%u LT=%u RT=%u left=%d,%d right=%d,%d caller=%08X", port, h.packet, p.buttons, p.analog[0], p.analog[1], p.analog[2], p.analog[3], p.analog[4], p.analog[5], p.analog[6], p.analog[7], p.lx, p.ly, p.rx, p.ry, R32(ctx.esp));
    h.last = p;""")
    xapi += '\nX86_EXTERN_FUNC(__imp__sub_0048E398);\nX86_FUNC(sub_0048E398) {\n    const uint32_t handle = kernel::R32(ctx.esp + 4);\n    __imp__sub_0048E398(ctx, base);\n    LOGI("openshao input: original capabilities handle=%08X result=%u", handle, ctx.eax);\n}\n'
    xapi += '\nX86_EXTERN_FUNC(__imp__sub_0048E2A7);\nX86_FUNC(sub_0048E2A7) {\n    const uint32_t type = kernel::R32(ctx.esp + 4);\n    __imp__sub_0048E2A7(ctx, base);\n    LOGI("openshao input: enumeration type=%08X result=%u current=%u previous=%u", type, ctx.eax, kernel::R32(kGamepadType), kernel::R32(kGamepadType + 8));\n}\n'
    xapi += '\nX86_EXTERN_FUNC(__imp__sub_0048E2C9);\nX86_FUNC(sub_0048E2C9) {\n    const uint32_t ins = kernel::R32(ctx.esp + 8), rem = kernel::R32(ctx.esp + 12);\n    __imp__sub_0048E2C9(ctx, base);\n    static unsigned n = 0;\n    if (n++ < 3 || ctx.eax) LOGI("openshao input: changes result=%u insert=%u remove=%u initial=%u", ctx.eax, kernel::R32(ins), kernel::R32(rem), kernel::R32(0x50FA88) & 255);\n}\n'
    cap_begin = xapi.index('X86_FUNC(sub_0048E398) {')
    cap_end = xapi.index('\nX86_EXTERN_FUNC(__imp__sub_0048E2A7)', cap_begin)
    xapi = '#include "campaign_finishers.h"\n#include "controller.h"\n' + xapi[:cap_begin] + '#include "controller_compat.inl"\n' + xapi[cap_end:]
    # Reuse the actual override body in the synthetic packed-ABI regression.
    (args.out / "capabilities_test.inl").write_text('#include "controller_compat.inl"\n', encoding="utf-8")
    state_begin = xapi.index('HLE_STDCALL(XInputGetState, 2) {')
    state_end = xapi.index('\n}', state_begin) + 2
    state_body = xapi[state_begin:state_end].replace('HLE_STDCALL(XInputGetState, 2)',
        'uint32_t ReadInputState(X86Context& ctx, const uint32_t* a)', 1)
    (args.out / "input_state_test.inl").write_text(state_body + '\n', encoding="utf-8")
    xapi += '\n#include "controller_mode.inl"\n'
    xapi = adapt_scheduler_ports(xapi, replace_once)
    (args.out / "xapi.cpp").write_text(xapi, encoding="utf-8")
    audio = (Path(__file__).resolve().parents[1] / "src/audio_xaudio2.cpp").read_text(encoding="utf-8")
    (args.out / "xaudio2.cpp").write_text(audio, encoding="utf-8")
    d3d = (args.sdk / "runtime/xdk/d3d8.cpp").read_text(encoding="utf-8")
    d3d = replace_once(d3d, '#include <windows.h>\n', '')
    begin = d3d.index('            // no owner window:')
    end = d3d.index('            kernel::Shutdown(1);', begin)
    d3d = d3d[:begin] + '            openshao::paths::ReportError(L"The game renderer could not be started.");\n' + d3d[end:]
    d3d = '#include "aspect_ratio.h"\n#include "sfd_lock_compat.h"\n#include "sfd_filter_compat.h"\n#include "vblank_compat.h"\n#include <array>\nstatic std::array<uint32_t, 13> g_openshao_present{};\n' + d3d
    # cstdint must precede the snapshot declaration when this TU is compiled alone.
    d3d = '#include "platform_compat.h"\n#include <cstdint>\n#include "core/diag.h"\n#include "runtime_paths.h"\n' + d3d
    d3d = replace_once(d3d, '    if (!h) h = 480;\n', '    if (!h) h = 480;\n    std::memcpy(g_openshao_present.data(), HostPtr(pp), sizeof(g_openshao_present));\n    g_openshao_present[0] = w; g_openshao_present[1] = h; g_openshao_present[3] = count;\n')
    d3d = replace_once(d3d, 'HLE_WRAP(Lock2DSurface, 6) {\n    uint32_t res = a[0];',
        'HLE_WRAP(Lock2DSurface, 6) {\n    uint32_t res = a[0];\n'
        '    if (openshao::sfd::NeedsWriteInvalidation(res, a[1], a[2], a[4], a[5])) {\n'
        '        gpu::MarkDirty(res);\n'
        '        LOG_FIRST(1, "openshao sfd: invalidating writable movie texture on LockRect");\n'
        '    }')
    d3d = replace_once(d3d, '// what the library\'s vertical blank interrupt leaves for the title: count, event, callback',
        'static openshao::VBlankClock g_openshao_vblank;\n'
        '// what the library\'s vertical blank interrupt leaves for the title: count, event, callback')
    d3d = replace_once(d3d, '        SetDev(XDK_CDevice_VBlankCount, count);',
        '        SetDev(XDK_CDevice_VBlankCount, count);\n        g_openshao_vblank.Tick();')
    # In a netplay session the guest's blank count, event and callback follow the frames (src/netplay/title_hooks.cpp);
    # this thread then only paces the threads that still wait on the clock. Placed before the count is bumped.
    d3d = replace_once(d3d, '        std::this_thread::sleep_until(next);\n        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);',
        '        std::this_thread::sleep_until(next);\n'
        '        if (openshao::VBlankSessionDriven().load()) { g_openshao_vblank.Tick(); continue; }\n'
        '        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);')
    d3d = replace_once(d3d, 'HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {\n    std::this_thread::sleep_for(std::chrono::milliseconds(16));',
        'HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {\n'
        '    if constexpr (kVBlank) g_openshao_vblank.WaitNext();\n'
        '    else std::this_thread::sleep_for(std::chrono::milliseconds(16));')
    d3d = replace_once(d3d, 'HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }',
        'HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) {\n'
        '    openshao::sfd::SetSoftDisplayFilter(a[0]);\n'
        '    LOG_FIRST(4, "openshao sfd: soft display filter=%u", a[0]);\n'
        '    return 0;\n'
        '}')
    # SFD playback: keep the guest frame counter and report real swaps once per second.
    d3d = replace_once(d3d, '    g_presents++;',
        '    g_presents++;\n'
        '    { static uint64_t last_tick=0; static uint32_t last_swap=0;\n'
        '      const uint64_t tick=GetTickCount64();\n'
        '      if (diag::Perf() && tick-last_tick>=1000) {\n'
        '          LOGI("openshao media: swaps_per_interval=%u ms=%llu media_frame=%u",\n'
        '               g_presents.load()-last_swap, (unsigned long long)(last_tick?tick-last_tick:0),\n'
        '               R32(0x006394BC));\n'
        '          last_tick=tick; last_swap=g_presents.load();\n'
        '      } }')
    d3d = replace_once(d3d, 'if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "d3d: pretransformed immediate mode vertices are not supported");', 'if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "openshao d3d: screen-coordinate immediate vertices");')
    # SetRenderTarget reaches SetViewport via D3D_CommonSetMultiSampleModeAndScale: match its clip reset.
    d3d = replace_once(d3d, '// SetRenderTarget resets the viewport to the whole target',
        '// SetRenderTarget resets the viewport and clipping to the whole target\n'
        '    g_state.scissor_count = 0;')
    d3d = replace_once(d3d, '    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);',
        '    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);\n'
        '    if (g_state.scissor_count) LOG_FIRST(64, "openshao scissor: count=%u exclusive=%u rect=%d,%d,%d,%d caller=%08X", g_state.scissor_count, a[1], int32_t(g_state.scissors[0]), int32_t(g_state.scissors[1]), int32_t(g_state.scissors[2]), int32_t(g_state.scissors[3]), R32(ctx.esp));')
    # Keep the audited same-layout reset and its resource-ownership checks.
    begin = d3d.index('HLE_STDCALL(D3DDevice_Reset, 1) {')
    end = d3d.index('\nHLE_STDCALL(D3DDevice_CopyRects', begin)
    d3d = d3d[:begin] + '#include "d3d_reset.inl"\n' + d3d[end:]
    (args.out / "d3d8.cpp").write_text(d3d, encoding="utf-8")
    # Compile the adapted API body in the state regression, tied to the pinned SDK source.
    helper_begin = d3d.index('void ApplyRenderTarget(')
    helper_end = d3d.index('\n}', helper_begin) + 2
    begin = d3d.index('HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {')
    end = d3d.index('\nHLE_STDCALL(D3DDevice_GetBackBuffer2', begin)
    (args.out / "set_render_target_test.inl").write_text(
        d3d[helper_begin:helper_end] + '\n' + d3d[begin:end], encoding="utf-8")
    dsound = (args.sdk / "runtime/xdk/dsound.cpp").read_text(encoding="utf-8")
    from prepare_audio_runtime import adapt as adapt_audio
    dsound = adapt_audio(dsound)
    dsound = adapt_audio_session(dsound, replace_once)
    dsound += '\n#include "audio_compat.inl"\n#include "audio_audit.inl"\n'
    (args.out / "dsound.cpp").write_text(dsound, encoding="utf-8")
    for call in (
        'if (g_backend) g_backend->Draw(g_state, a[0], a[1], a[2], nullptr);',
        'if (g_backend) g_backend->Draw(g_state, a[0], 0, a[1], indices);',
        'g_backend->Draw(g_state, prim, 0, count, nullptr);',
    ):
        d3d = replace_once(d3d, call,
            'openshao::aspect::WithCanvasClip(g_state, [&] { ' + call + ' });')
    d3d = replace_once(d3d,
        '    g_state.streams[0] = {UpVertices(vertices, count * stride), stride};',
        '    g_state.streams[0] = {UpVertices(vertices, count * stride), stride};\n'
        '    const bool viewport_tint = openshao::aspect::ExpandViewportTint(\n'
        '        HostPtr(mem::VirtualFromPhysical(R32(g_state.streams[0].vb + 4))), count, stride);')
    d3d = replace_once(d3d,
        'openshao::aspect::WithCanvasClip(g_state, [&] { g_backend->Draw(g_state, prim, 0, count, nullptr); });',
        'openshao::aspect::WithCanvasClip(g_state, [&] { g_backend->Draw(g_state, prim, 0, count, nullptr); }, viewport_tint);')
    from prepare_pipeline_precompile import adapt_d3d8 as adapt_pipeline_programs
    d3d = adapt_pipeline_programs(d3d, replace_once)
    from prepare_upstream_fixes import adapt_d3d8 as adapt_upstream_d3d8
    d3d = adapt_upstream_d3d8(d3d, replace_once)
    # Photo mode waits for the renderer to finish the 3D before it puts its effects under the controls.
    d3d += ('\nnamespace openshao::photo_mode {\n'
            'void FlushRenderer() {\n'
            '    std::lock_guard<std::recursive_mutex> lock(d3d::Lock());\n'
            '    if (d3d::g_backend) d3d::g_backend->Flush();\n'
            '}\n'
            '}\n')
    # Netplay frame boundary: the next frame's input sample and scheduled state hashes.
    d3d = '#include "netplay/session.h"\n' + d3d
    # Netplay: GPU results the title can see come at fixed points during a session (src/netplay/session_gpu.h).
    d3d = '#include "netplay/session_gpu.h"\n' + d3d
    d3d = replace_once(d3d, '        if (kRenderThread) g_backend = gpu::CreateThreadedBackend(std::move(g_backend));\n',
        '        if (kRenderThread) g_backend = gpu::CreateThreadedBackend(std::move(g_backend));\n'
        '        g_backend = openshao::netplay::session_gpu::Wrap(std::move(g_backend));\n')
    # The boundary runs guest code that can switch threads (audio callbacks, SwapBlank), so it leaves the D3D lock
    # first: a Block with the lock held would stop every thread that then draws. Outside a session it returns at once.
    d3d = replace_once(d3d, '    std::lock_guard<std::recursive_mutex> lock(g_lock);\n    g_presents++;',
        '    std::unique_lock<std::recursive_mutex> lock(g_lock);\n    g_presents++;')
    d3d = replace_once(d3d, '    SetDev(kDevSwapCount, n);\n    return n;',
        '    SetDev(kDevSwapCount, n);\n    lock.unlock();\n    openshao::netplay::session::FrameBoundary();\n    return n;')
    # Netplay session clock: the scanline follows the thread's step through the frame, not the host clock.
    d3d = '#include "netplay/session_clock.h"\n' + d3d
    d3d = replace_once(d3d, '    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);\n',
        '    if (openshao::netplay::session_clock::ClockActive())\n'
        '        into_frame = int64_t(openshao::netplay::session_clock::FrameStep100ns() / 10);  // 0 to 16666 us\n'
        '    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);\n')
    d3d = adapt_scheduler_vblank(d3d, replace_once)
    (args.out / "d3d8.cpp").write_text(d3d, encoding="utf-8")
    backend = (args.sdk / "runtime/gpu/d3d12.cpp").read_text(encoding="utf-8")
    from prepare_depth_compat import adapt_backend as adapt_depth
    backend = adapt_depth(backend, replace_once)
    backend = '#include "aspect_ratio.h"\n#include "host.h"\n#include "launcher.h"\n#include "bloom_effect_runtime.h"\n#include "runtime_paths.h"\n#include "raster_compat.h"\n#include "sfd_filter_compat.h"\n#include "shadow_depth_format.h"\n#include "photo_mode.h"\n#include "photo_mode_effects.h"\n#include <cstdlib>\n' + backend
    backend = replace_once(backend,
        '    bool wide = app::Widescreen();\n    float aspect = wide ? 16.0f / 9.0f : 4.0f / 3.0f;',
        '    float aspect = openshao::aspect::Output(bb_w_, bb_h_);')
    backend = replace_once(backend, '    if (!BindStageTexturesAndTargets(s, stages)) return;\n    PixelKey pk = MakePixelKey(s, stages.info);',
        '    if (!BindStageTexturesAndTargets(s, stages)) return;\n'
        '    if (!openshao::launcher::Current().bloom_effect &&\n'
        '        openshao::IsOriginalBloomEffectComposite(s, prim, count, stages.rt[0])) return;\n'
        '    PixelKey pk = MakePixelKey(s, stages.info);')
    backend = replace_once(backend,'    uint32_t bb_w_ = 0;',
        '    uint32_t last_presented_ = UINT32_MAX;\n    uint32_t bb_w_ = 0;')
    backend = replace_once(backend,'        float mul = 1;\n    };',
        '        float mul = 1;\n        bool direct = false;\n    };')
    # Photo mode copies the game frame at render size, before the window letterbox and the overlay are drawn.
    backend = replace_once(backend, '    if (t) Resolve(*t);\n    if (ramp_dirty_) UploadGammaRamp();',
        '    if (t) Resolve(*t);\n'
        '    if (t && openshao::photo_mode::ShotRequested()) {\n'
        '        std::vector<uint8_t> photo;\n'
        '        ComPtr<ID3D12Resource> down = Shrink(t->res.Get(), t->state, t->fmt, t->w, t->h, {.mul = t->range});\n'
        '        if (!down || !ReadBack(down.Get(), t->w, t->h, photo)) photo.clear();\n'
        '        openshao::photo_mode::SaveShot(std::move(photo), t->w, t->h, openshao::aspect::Output(bb_w_, bb_h_));\n'
        '    }\n'
        '    if (ramp_dirty_) UploadGammaRamp();')
    # Photo mode effects go on the scene at the first 2D draw after the 3D, else on the frame before it is copied.
    backend = replace_once(backend, '    ID3D12Resource* Feedback(Target& t) override;',
        '    ID3D12Resource* Feedback(Target& t) override;\n    void PhotoScene(Target& t, float aspect, bool before_controls);\n    bool photo_scene_done_ = false;')
    backend = replace_once(backend, '// a copy of the target to read while drawing to it\nID3D12Resource* D3D12Backend::Feedback(Target& t) {',
        '// Photo mode colour effects on the target, read from a copy of it\n'
        'void D3D12Backend::PhotoScene(Target& t, float aspect, bool before_controls) {\n'
        '    float p[8];\n'
        '    if (!openshao::photo_mode::SceneParams(p)) return;\n'
        '    ID3D12Resource* copy = Feedback(t);\n'
        '    if (!copy) return;\n'
        '    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);\n'
        '    p[3] = aspect;\n'
        '    p[4] = t.range;\n'
        '    ID3D12Resource* const src[3] = {copy, nullptr, nullptr};\n'
        '    const DXGI_FORMAT fmt[3] = {t.fmt, kBgra, kBgra};\n'
        '    Pass(openshao::photo_mode::SceneShader(), "psmain", t.fmt, Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h, src, fmt, p, -1);\n'
        '    photo_scene_done_ = true;\n'
        '    openshao::photo_mode::NoteSceneInFrame(before_controls);\n'
        '}\n\n'
        '// a copy of the target to read while drawing to it\nID3D12Resource* D3D12Backend::Feedback(Target& t) {')
    backend = replace_once(backend, '    if (ext_ && ext_->Bound(*this, s, bound_rt_, bound_ds_, a.pretransformed) && !BindTargets(s)) return;\n',
        '    if (ext_ && ext_->Bound(*this, s, bound_rt_, bound_ds_, a.pretransformed) && !BindTargets(s)) return;\n'
        '    if (bound_rt_ && openshao::photo_mode::TakeSceneArm()) {\n'
        '        PhotoScene(*bound_rt_, openshao::aspect::Output(bb_w_, bb_h_), true);\n'
        '        if (!BindTargets(s)) return;\n'
        '    }\n')
    backend = replace_once(backend, '    if (t && openshao::photo_mode::ShotRequested()) {\n',
        '    openshao::photo_mode::TakeSceneArm();\n'
        '    if (t && !photo_scene_done_) PhotoScene(*t, openshao::aspect::Output(bb_w_, bb_h_), false);\n'
        '    photo_scene_done_ = false;\n'
        '    if (t && openshao::photo_mode::ShotRequested()) {\n')
    backend = replace_once(backend,'    DrawFrame(t, bi);',
        '    DrawFrame(t, bi);\n    last_presented_ = bi;')
    backend = replace_once(backend,'    CapStep(Surface{});',
        '    CapStep(Surface{});\n'
        '    if (last_presented_ < kFrames) {\n'
        '        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PRESENT;\n'
        '        CapSave({.res=bb_[last_presented_].Get(), .state=&state, .fmt=DXGI_FORMAT_B8G8R8A8_UNORM, .w=bb_w_, .h=bb_h_, .direct=true}, "presentation");\n'
        '    }')
    backend = replace_once(backend,
        '    ComPtr<ID3D12Resource> down = Shrink(img.res, *img.state, img.fmt, img.w, img.h, {.mul = img.mul});\n'
        '    std::vector<uint8_t> px;\n    if (!down || !ReadBack(down.Get(), img.w, img.h, px)) return;',
        '    const auto original_state = *img.state;\n'
        '    ComPtr<ID3D12Resource> down;\n'
        '    if (img.direct) {\n'
        '        down = img.res;\n'
        '        Transition(img.res, *img.state, D3D12_RESOURCE_STATE_COPY_SOURCE);\n'
        '    } else down = Shrink(img.res, *img.state, img.fmt, img.w, img.h, {.mul = img.mul});\n'
        '    std::vector<uint8_t> px;\n'
        '    const bool copied = down && ReadBack(down.Get(), img.w, img.h, px);\n'
        '    if (img.direct) Transition(img.res, *img.state, original_state);\n'
        '    if (!copied) return;')
    backend = replace_once(backend, '    bool tearing_ = false;',
        '    bool depth32_supported_ = false;\n    bool tearing_ = false;')
    backend = replace_once(backend, '    tearing_ = tear;\n',
        '    tearing_ = tear;\n'
        '    // Without tearing support, a disabled VSync still presents at the display refresh rate.\n'
        '    LOGR("D3D12 tearing support: %s", tearing_ ? "yes" : "no");\n')
    backend = replace_once(backend, '    if (adapter) adapter->GetDesc1(&ad);',
        '    if (adapter) adapter->GetDesc1(&ad);\n'
        '    D3D12_FEATURE_DATA_FORMAT_SUPPORT depth32{DXGI_FORMAT_D32_FLOAT}, sample32{DXGI_FORMAT_R32_FLOAT};\n'
        '    // Feature level 11_0 hardware is expected to pass. A failed check keeps offscreen depth maps in D24S8.\n'
        '    depth32_supported_ = SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &depth32, sizeof(depth32))) &&\n'
        '        SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &sample32, sizeof(sample32))) &&\n'
        '        (depth32.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) &&\n'
        '        (sample32.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) &&\n'
        '        (sample32.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE_COMPARISON);\n'
        '    if (!depth32_supported_) LOGE("d3d12: D32 depth sampling is unavailable; offscreen depth maps use D24S8");')
    backend = replace_once(backend, '        td.Format = DXGI_FORMAT_R24G8_TYPELESS;',
        '        const uint32_t guest_format = (s.format >> 8) & 0xFF;\n'
        '        const bool floating = openshao::FloatShadowDepth(depth32_supported_, guest_format, t.gw != guest_w_ || t.gh != guest_h_);\n'
        '        td.Format = floating ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;')
    backend = replace_once(backend, '        cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;',
        '        cv.Format = openshao::ShadowFormats(td.Format).view;')
    backend = replace_once(backend, '        dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;',
        '        dv.Format = openshao::ShadowFormats(t.res->GetDesc().Format).view;')
    backend = replace_once(backend, 'D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, one, 0, 0, nullptr);',
        'D3D12_CLEAR_FLAGS(D3D12_CLEAR_FLAG_DEPTH | (openshao::ShadowFormats(t.res->GetDesc().Format).stencil ? D3D12_CLEAR_FLAG_STENCIL : 0)), one, 0, 0, nullptr);')
    backend = replace_once(backend, '((c.flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0)',
        '((c.flags & kClearStencil) && openshao::ShadowFormats(t.res->GetDesc().Format).stencil ? D3D12_CLEAR_FLAG_STENCIL : 0)')
    backend = replace_once(backend, '        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_), cf,',
        '        if (cf) cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_), cf,')
    backend = replace_once(backend, '    k.sten = s.rs[kRsStencilEnable] != 0;',
        '    k.sten = s.rs[kRsStencilEnable] != 0 && openshao::ShadowFormats(bound_ds_->res->GetDesc().Format).stencil;')
    backend = replace_once(backend, 'struct PsoKey {', 'struct PsoKey {\n    uint32_t dsfmt;')
    backend = replace_once(backend, '    k.has_ds = bound_ds_ != nullptr;',
        '    k.has_ds = bound_ds_ != nullptr;\n'
        '    k.dsfmt = bound_ds_ ? openshao::ShadowFormats(bound_ds_->res->GetDesc().Format).view : 0;')
    backend = replace_once(backend, 'k.has_ds ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN',
        'k.has_ds ? DXGI_FORMAT(k.dsfmt) : DXGI_FORMAT_UNKNOWN')
    backend = replace_once(backend, 'sv.Format = t.depth ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : t.fmt;',
        'sv.Format = t.depth ? openshao::ShadowFormats(t.res->GetDesc().Format).sample : t.fmt;')
    backend = replace_once(backend, 'DXGI_FORMAT fmt = t.depth ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : t.fmt;',
        'DXGI_FORMAT fmt = t.depth ? openshao::ShadowFormats(t.res->GetDesc().Format).sample : t.fmt;')
    # A D32 target scales each constant bias unit by the exponent of the primitive's depth.
    backend = replace_once(backend,
        "    // polygon offset: bias in depth buffer units, the target is always 24 bit; the slope is per console pixel,\n"
        "    // and an upscaled target's pixels are smaller\n",
        "    // polygon offset: the constant bias is in 24 bit UNORM units. A D32 target scales each unit by the exponent\n"
        "    // of the primitive's depth: equal from 0.5 to 1, smaller below. The slope is per console pixel, and an\n"
        "    // upscaled target's pixels are smaller\n")
    backend = replace_once(backend, '        k.zbias = int32_t(std::lround(Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale));',
        '        k.zbias = int32_t(std::lround(Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale));\n'
        '        if (k.zbias && bound_ds_->res->GetDesc().Format == DXGI_FORMAT_R32_TYPELESS)\n'
        '            LOG_FIRST(8, "d3d12: constant depth bias %d on a D32 depth map, depth scale %.0f", k.zbias, s.zscale);')
    backend = replace_once(backend, '    ID3D12PipelineState* EnsureDepthCopyPipeline();',
        '    ID3D12PipelineState* EnsureDepthCopyPipeline(DXGI_FORMAT format);')
    backend = replace_once(backend, 'ID3D12PipelineState* D3D12Backend::EnsureDepthCopyPipeline() {',
        'ID3D12PipelineState* D3D12Backend::EnsureDepthCopyPipeline(DXGI_FORMAT format) {')
    backend = replace_once(backend, 'auto& pso = blit_psos_[kDepthCopyKey];',
        'auto& pso = blit_psos_[kDepthCopyKey - (uint64_t(format) << 8)];')
    backend = replace_once(backend, '    p.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;', '    p.DSVFormat = format;')
    backend = replace_once(backend, '    sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;',
        '    sv.Format = openshao::ShadowFormats(src.res->GetDesc().Format).sample;')
    backend = replace_once(backend, 'ID3D12PipelineState* pso = EnsureDepthCopyPipeline();',
        'ID3D12PipelineState* pso = EnsureDepthCopyPipeline(openshao::ShadowFormats(dst.res->GetDesc().Format).view);')
    backend = replace_once(backend, '        res ? "" : " unbound");',
        '        res ? "" : " unbound");\n'
        '        const auto& texture_state = s.tss[size_t(i)];\n'
        '        fprintf(cap_, "\\n     material_stage %d levels=%u min=%u mag=%u mip=%u lod_bias=%.9g lod_bits=%08X max_level=%u aniso=%u address=%u,%u,%u border=%08X alpha_kill=%u color_key_op=%u color_key=%08X color_sign=%08X",\n'
        '            i, d.levels, texture_state[kTssMinFilter], texture_state[kTssMagFilter], texture_state[kTssMipFilter],\n'
        '            Bits(texture_state[kTssMipLodBias]), texture_state[kTssMipLodBias], texture_state[kTssMaxMipLevel], texture_state[kTssMaxAnisotropy],\n'
        '            texture_state[kTssAddressU], texture_state[kTssAddressV], texture_state[kTssAddressW], texture_state[kTssBorderColor],\n'
        '            texture_state[kTssAlphaKill], texture_state[kTssColorKeyOp], texture_state[kTssColorKeyColor], texture_state[kTssColorSign]);\n'
        '        if (res && stages.info[i].shadow) {\n'
        '            const auto gpu = res->GetDesc();\n'
        '            fprintf(cap_, "\\n     shadow_stage %d mode=%u gpu=%llux%u view_format=%u min=%u mag=%u address=%u,%u",\n'
        '                i, unsigned(stages.info[i].shadow), (unsigned long long)gpu.Width, gpu.Height, unsigned(stages.sv[i].Format),\n'
        '                s.tss[size_t(i)][kTssMinFilter], s.tss[size_t(i)][kTssMagFilter], s.tss[size_t(i)][kTssAddressU], s.tss[size_t(i)][kTssAddressV]);\n'
        '        }')
    backend = replace_once(backend, 'app::ExeDir() / diag::CaptureDir() / stamp',
        'openshao::paths::Captures() / diag::CaptureDir() / stamp')
    # XYZRHW sprites stay 2D even with Z enabled; their FLOAT4 UVs need the unit-texture guard.
    backend = replace_once(backend, 'sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;',
        'sh.quad = count <= kQuadVertices && (!s.rs[kRsZEnable] || (!sh.prog && a.pretransformed)) && !points;')
    backend = replace_once(backend, 'bool UnitTexcoords(const Assembled& a) {',
        'bool UnitTexcoords(const Assembled& a, const DrawTextures& stages) {\n'
        '    if (openshao::UnitSpriteTexcoords(a)) {\n'
        '        bool guarded = true;\n'
        '        for (int i=0;i<4;++i) if (stages.res[i])\n'
        '            guarded &= !stages.rt[i] && stages.info[i].kind == kTex2D && !stages.info[i].rect;\n'
        '        if (guarded) return true;\n'
        '    }')
    backend = replace_once(backend, 'EnsureStageSamplers(s, stages, AnyStageWraps(s) && UnitTexcoords(a))',
        'EnsureStageSamplers(s, stages, AnyStageWraps(s) && UnitTexcoords(a, stages))')
    backend = replace_once(backend, '    Blit(t.res.Get(), t.fmt, uv, {.gamma = gamma_});',
        '    Blit(t.res.Get(), t.fmt, uv, {.gamma = gamma_, .taps = openshao::sfd::PresentationTaps()});')
    backend = replace_once(backend, 'struct PsoKey {', 'struct PsoKey {\n    uint32_t atlas_guard;')
    backend = replace_once(backend, '    BuildPipelineKey(s, a, sh.vh, sh.ph, k);',
        '    BuildPipelineKey(s, a, sh.vh, sh.ph, k);\n'
        '    bool atlas = false, target_texture = false;\n'
        '    for (int i = 0; i < 4; ++i) if (stages.res[i]) {\n'
        '        target_texture |= stages.rt[i] || stages.info[i].kind != kTex2D || stages.info[i].rect;\n'
        '        atlas |= !stages.rt[i] && stages.info[i].kind == kTex2D;\n'
        '    }\n'
        '    k.atlas_guard = sh.quad && a.topology == Topology::Triangles && atlas && !target_texture;')
    backend = replace_once(backend, '    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);',
        '    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);\n'
        '    if (k.atlas_guard) {\n'
        '        uint64_t hash;\n'
        '        ID3DBlob* gs = Compile(openshao::AtlasBoundsHlsl(), "main", "gs_5_0", hash);\n'
        '        if (!gs) return nullptr;\n'
        '        d.GS = {gs->GetBufferPointer(), gs->GetBufferSize()};\n'
        '    }')
    # Hidden probes skip the overlay, whose Win32 backend polls global keys and cursor.
    # Hidden runs skip the overlay; OPENSHAO_BACKGROUND_UI lets a photo mode check capture its controls.
    backend = replace_once(backend, "void D3D12Backend::RenderUi() {", "void D3D12Backend::RenderUi() {\n    if (openshao::options.background && !std::getenv(\"OPENSHAO_BACKGROUND_UI\")) return;")
    backend = replace_once(backend, '    CaptureTextures(s, stages);',
        '    fprintf(cap_, " viewport %u %u %u %u scissors %u blendop %X\\n", s.viewport.x, s.viewport.y, s.viewport.w, s.viewport.h, s.scissor_count, k.op);\n'
        '    fprintf(cap_, "     raster_state front_face=%X cull_mode=%X fill=%X back_fill=%X two_sided=%u normalize_normals=%u host_cull=%u host_ccw=%u\\n",\n'
        '        s.rs[kRsFrontFace], s.rs[kRsCullMode], s.rs[kRsFillMode], s.rs[kRsBackFillMode],\n'
        '        s.rs[kRsTwoSidedLighting], s.rs[kRsNormalizeNormals], k.cull, k.ccw);\n'
        '    fprintf(cap_, "     material_state alpha_test=%u alpha_func=%X alpha_ref=%u fog_enable=%u fog_table=%u fog_color=%08X sample_alpha=%08X msaa_enable=%u msaa_mask=%08X msaa_mode=%08X msaa_target_mode=%08X edge_aa=%u ps_texture_modes=%08X\\n",\n'
        '        SimpleState(s, kMAlphaTestEnable), SimpleState(s, kMAlphaFunc), SimpleState(s, kMAlphaRef) & 0xFF,\n'
        '        s.rs[kRsFogEnable], s.rs[kRsFogTableMode], s.rs[kRsFogColor], s.rs[kRsSampleAlpha],\n'
        '        s.rs[kRsMultiSampleAntiAlias], s.rs[kRsMultiSampleMask], s.rs[kRsMultiSampleMode], s.rs[kRsMultiSampleRenderTargetMode],\n'
        '        s.rs[kRsEdgeAntiAlias], s.rs[kRsPsTextureModes]);\n'
        '    fprintf(cap_, "     depth_state enable=%u shadow_func=%X viewport_z=%.9g,%.9g scale=%.9g dsv_format=%u\\n", s.rs[kRsZEnable], s.rs[kRsShadowFunc], s.viewport.min_z, s.viewport.max_z, s.zscale, k.dsfmt);\n'
        '    if (s.scissor_count) fprintf(cap_, "     scissor0 %d %d %d %d\\n", int32_t(s.scissors[0]), int32_t(s.scissors[1]), int32_t(s.scissors[2]), int32_t(s.scissors[3]));\n'
        '    if (auto* thread = kernel::Current(); thread && thread->ctx) fprintf(cap_, "     caller %08X\\n", kernel::R32(thread->ctx->esp));\n'
        '    CaptureTextures(s, stages);')
    backend = replace_once(backend, '    fprintf(cap_, "\\n     verts");',
        '    fprintf(cap_, "\\n     verts");\n'
        '    if (std::getenv("OPENSHAO_CAPTURE_HUD") && a.vertices.empty()) {\n'
        '        for (uint32_t i = 0; i < std::min(a.vertex_count, 4u); ++i) {\n'
        '            fprintf(cap_, "\\n     rawvertex %u", i);\n'
        '            for (uint32_t r = 0; r < 16; ++r) if (a.regs & (1u << r)) {\n'
        '                const auto& e = a.elements[r]; const auto& b = a.buffers[e.buffer];\n'
        '                const auto* p = b.src + i * b.stride + e.offset;\n'
        '                fprintf(cap_, " r%u fmt%u:", r, e.format);\n'
        '                for (uint32_t j = 0; j < std::min(16u, b.stride - uint32_t(e.offset)); ++j) fprintf(cap_, "%02X", p[j]);\n'
        '            }\n'
        '        }\n'
        '    }\n'
        '    if (a.vertices.empty() && a.buffer_count && a.elements[0].format == DXGI_FORMAT_R32G32B32A32_FLOAT) {\n'
        '        const auto& e = a.elements[0]; const auto& b = a.buffers[e.buffer];\n'
        '        for (uint32_t i = 0; i < std::min(a.vertex_count, 4u); ++i) {\n'
        '            float p[4]; std::memcpy(p, b.src + i * b.stride + e.offset, sizeof(p));\n'
        '            fprintf(cap_, " rawpos[%u]=%g,%g,%g,%g", i, p[0],p[1],p[2],p[3]);\n'
        '        }\n'
        '    }')
    backend = replace_once(backend, '    EndCountedDraw(query);',
        '    EndCountedDraw(query);\n'
        '    if (cap_) if (const char* cursor = std::getenv("OPENSHAO_CAPTURE_DRAW_STEPS")) {\n'
        '        const uint32_t draw_id = cap_i_ - 1;\n'
        '        while (*cursor) {\n'
        '            if (*cursor < \'0\' || *cursor > \'9\') break;\n'
        '            char* end = nullptr;\n'
        '            const unsigned long selected = std::strtoul(cursor, &end, 10);\n'
        '            if (end == cursor || (*end && *end != \',\')) break;\n'
        '            if (selected == draw_id) {\n'
        '                fprintf(cap_, "     selected_geometry draw=%u regs=%04X decode=%016llX vertex_count=%u draw_count=%u index_count=%u index16=%u base_vertex=%d topology=%u strip=%u pretransformed=%u buffer_count=%u converted_floats=%zu\\n",\n'
        '                    draw_id, unsigned(a.regs), (unsigned long long)a.decode, a.vertex_count, a.draw_count, a.index_count,\n'
        '                    unsigned(a.index16), a.base_vertex, unsigned(a.topology), unsigned(a.strip), unsigned(a.pretransformed), a.buffer_count, a.vertices.size());\n'
        '                auto save_geometry = [&](const char* suffix, const void* data, size_t bytes) {\n'
        '                    char name[96];\n'
        '                    snprintf(name, sizeof(name), "draw_%04u_%s", draw_id, suffix);\n'
        '                    bool written = false;\n'
        '                    if (data && bytes) if (FILE* file = _wfopen((cap_dir_ / name).c_str(), L"wb")) {\n'
        '                        written = fwrite(data, 1, bytes, file) == bytes;\n'
        '                        fclose(file);\n'
        '                    }\n'
        '                    fprintf(cap_, "     geometry_file draw=%u name=%s bytes=%zu written=%u\\n", draw_id, name, bytes, unsigned(written));\n'
        '                };\n'
        '                for (unsigned reg = 0; reg < a.elements.size(); ++reg) if (a.regs & (1u << reg)) {\n'
        '                    const auto& element = a.elements[reg];\n'
        '                    fprintf(cap_, "     geometry_element draw=%u reg=%u format=%u buffer=%u offset=%u decode=%u\\n",\n'
        '                        draw_id, reg, unsigned(element.format), unsigned(element.buffer), unsigned(element.offset), unsigned((a.decode >> (reg * 4)) & 15));\n'
        '                }\n'
        '                for (unsigned slot = 0; slot < a.buffer_count && slot < a.buffers.size(); ++slot) {\n'
        '                    const auto& buffer = a.buffers[slot];\n'
        '                    fprintf(cap_, "     geometry_buffer draw=%u slot=%u stride=%u bytes=%u\\n", draw_id, slot, buffer.stride, buffer.bytes);\n'
        '                    char suffix[32];\n'
        '                    snprintf(suffix, sizeof(suffix), "vb_%u.bin", slot);\n'
        '                    save_geometry(suffix, buffer.src, buffer.bytes);\n'
        '                }\n'
        '                if (a.index_count) save_geometry("ib.bin", a.index_src, size_t(a.index_count) * (a.index16 ? 2 : 4));\n'
        '                if (!a.vertices.empty()) save_geometry("converted.bin", a.vertices.data(), a.vertices.size() * sizeof(float));\n'
        '                save_geometry("vs_constants.bin", s.vsc.data(), sizeof(s.vsc));\n'
        '                save_geometry("draw_constants.bin", &c, sizeof(c));\n'
        '                if (Target* target = FindTarget(s.rt, false)) {\n'
        '                    char name[64];\n'
        '                    snprintf(name, sizeof(name), "draw_%04u_%08X", draw_id, target->data);\n'
        '                    CapSave({.res=target->res.Get(), .state=&target->state, .fmt=target->fmt,\n'
        '                        .w=target->w, .h=target->h, .mul=target->range}, name);\n'
        '                }\n'
        '                break;\n'
        '            }\n'
        '            if (!*end) break;\n'
        '            cursor = end + 1;\n'
        '        }\n'
        '    }\n'
        '    if (cap_ && std::getenv("OPENSHAO_CAPTURE_MENU_LAYERS") && a.pretransformed && count <= 6) {\n'
        '        if (Target* target = FindTarget(s.rt, false)) {\n'
        '            char name[48]; snprintf(name, sizeof(name), "%04u_menu_layer", cap_i_);\n'
        '            CapSave({.res=target->res.Get(), .state=&target->state, .fmt=target->fmt, .w=target->w, .h=target->h, .mul=target->range}, name);\n'
        '        }\n'
        '    }\n'
        '    if (cap_ && std::getenv("OPENSHAO_CAPTURE_HUD") && count == 4 && s.textures[0]) {\n'
        '        TextureDesc desc;\n'
        '        if (Describe(s.textures[0], desc) && desc.width == 256 && desc.height == 256)\n'
        '            if (Target* target = FindTarget(s.rt, false)) Capture(*target, "hud_quad", 1.0f);\n'
        '    }\n'
        '    if (cap_ && std::getenv("OPENSHAO_CAPTURE_SMALL_DRAWS") && count <= 4 &&\n'
        '        (s.vs_handle == 0x104 || s.vs_handle == 0x404))\n'
        '        if (Target* target = FindTarget(s.rt, false)) Capture(*target, "postfx_quad", 1.0f);')
    # Depth-only passes have no colour target for CapStep to follow.
    backend = replace_once(backend, '    CapStep(Surface{});',
        '    CapStep(Surface{});\n'
        '    for (auto& [key, target] : targets_) if (target.depth) {\n'
        '        char name[64];\n'
        '        snprintf(name, sizeof(name), "depth_%08X_%ux%u", target.data, target.gw, target.gh);\n'
        '        CapSave(target, name);\n'
        '    }')
    backend = replace_once(backend, '    if (Target* f = FindTarget(front, false)) CapSave(*f, "final");',
        '    if (Target* f = FindTarget(front, false)) {\n'
        '        CapSave(*f, "final");\n'
        '        if (std::getenv("OPENSHAO_CAPTURE_NATIVE_PIXELS"))\n'
        '            CapSave({.res=f->res.Get(), .state=&f->state, .fmt=f->fmt, .w=f->w, .h=f->h, .mul=f->range}, "final_native");\n'
        '    }')
    from prepare_upstream_fixes import adapt_backend as adapt_upstream_backend
    backend = adapt_upstream_backend(backend, replace_once)
    if args.shadow_diagnostics:
        from prepare_shadow_diagnostics import adapt_backend
        backend = adapt_backend(backend, replace_once)
    from prepare_graphics_cache import adapt_backend as adapt_graphics_cache
    backend = adapt_graphics_cache(backend, replace_once)
    from prepare_pipeline_precompile import adapt_backend as adapt_pipeline_precompile
    backend = adapt_pipeline_precompile(backend, replace_once)
    from prepare_perf_present import adapt_backend as adapt_perf_present
    backend = adapt_perf_present(backend, replace_once)
    (args.out / "d3d12.cpp").write_text(backend, encoding="utf-8")
    # Linux builds the render thread from this copy; Windows still compiles the SDK file.
    threaded = (args.sdk / "runtime/gpu/render_thread.cpp").read_text(encoding="utf-8")
    threaded = replace_once(threaded, '#include <windows.h>\n', '#ifdef _WIN32\n#include <windows.h>\n#else\n#include <pthread.h>\n#endif\n')
    threaded = replace_once(threaded,
        '        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);\n'
        '        if (auto set = reinterpret_cast<SetDescription>(\n'
        '                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))\n'
        '            set(GetCurrentThread(), L"render");\n',
        '#ifdef _WIN32\n'
        '        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);\n'
        '        if (auto set = reinterpret_cast<SetDescription>(\n'
        '                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))\n'
        '            set(GetCurrentThread(), L"render");\n'
        '#else\n'
        '        pthread_setname_np(pthread_self(), "render");\n'
        '#endif\n')
    (args.out / "render_thread.cpp").write_text(threaded, encoding="utf-8")
    vertex = (args.sdk / "runtime/gpu/vertex.cpp").read_text(encoding="utf-8")
    vertex = replace_once(vertex,
        '    return !(s.vs_handle & 1) && (s.vs_handle & 0xE) == 0x4;',
        '    // EndPrimitive tags its synthetic declaration with bit zero but keeps\n'
        '    // the source FVF position bits. Real SDK shader handles are aligned\n'
        '    // allocations OR 1, and programmable shaders keep their own output.\n'
        '    return (s.vs_handle & 0xE) == 0x4 &&\n'
        '           (!(s.vs_handle & 1) || (s.vs && s.vs->program.empty()));')
    from prepare_pipeline_layout import adapt_vertex as adapt_pipeline_layout
    vertex = adapt_pipeline_layout(vertex, replace_once)
    (args.out / "vertex.cpp").write_text(vertex, encoding="utf-8")
    shaders = (args.sdk / "runtime/gpu/shaders.cpp").read_text(encoding="utf-8")
    shaders = '#include "raster_compat.h"\n' + shaders
    if args.shadow_diagnostics:
        from prepare_shadow_diagnostics import adapt_shaders
        shaders = adapt_shaders(shaders, replace_once)
    quad_begin = shaders.index('std::string QuadHlsl(std::string s) {')
    quad_end = shaders.index('    return s;\n}', quad_begin) + len('    return s;\n}')
    quad = replace_once(shaders[quad_begin:quad_end], '    return s;',
        '    return openshao::AtlasQuadHlsl(std::move(s));')
    shaders = shaders[:quad_begin] + quad + shaders[quad_end:]
    # Guest pixel centers are integers, D3D12's n+0.5: shift raster positions, keep UVs.
    shaders = replace_once(shaders, '    q.x = p.x * 2 / surf.x - 1;',
        '    q.x = (p.x + 0.5) * 2 / surf.x - 1;')
    shaders = replace_once(shaders, '    q.y = 1 - p.y * 2 / surf.y;',
        '    q.y = 1 - (p.y + 0.5) * 2 / surf.y;')
    # Expand only the physical target border so upscaling hides the cleared column.
    shaders = replace_once(shaders,
        '    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\n',
        '    if (surf.w == 0 && abs(p.x) < 1e-4) p.x = -0.5;\n'
        '    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\n')
    shaders = replace_once(shaders,
        '    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;\n',
        '    if (surf.w == 0 && abs(p.y) < 1e-4) p.y = -0.5;\n'
        '    if (surf.w == 0 && abs(p.y - (surf.y - 0.5)) < 1e-3) p.y = surf.y;\n')
    shaders = replace_once(shaders,
        'sub("    if (surf.w == 0 && abs(p.x - (surf.x - 0.5)) < 1e-3) p.x = surf.x;\\n",',
        'sub("    if (surf.w == 0 && abs(p.x) < 1e-4) p.x = -0.5;\\n",')
    # Fixed XYZ vertices are clip space: the shift is one clip unit / extent, times W.
    shaders = replace_once(shaders, '\n    o.pos = cp;\n',
        '\n    o.pos = cp;\n    o.pos.xy += float2(1 / surf.x, -1 / surf.y) * cp.w;\n')
    from prepare_pipeline_pixel_key import adapt_shaders as adapt_pipeline_pixel_key
    shaders = adapt_pipeline_pixel_key(shaders, replace_once)
    from prepare_upstream_fixes import adapt_shaders as adapt_upstream_shaders
    shaders = adapt_upstream_shaders(shaders, replace_once)
    (args.out / "shaders.cpp").write_text(shaders, encoding="utf-8")


if __name__ == "__main__":
    main()
