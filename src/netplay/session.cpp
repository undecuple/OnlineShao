#include "netplay/session.h"
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "core/log.h"
#include "host.h"
#include "kernel/kernel.h"
#include "mods/json.h"
#include "mods/sha256.h"
#include "netplay/frame_input.h"
#include "netplay/input_script.h"
#include "netplay/recording.h"
#include "netplay/state_hash.h"
#include "netplay/title_hooks.h"
#include "runtime_paths.h"

namespace openshao::netplay::session {
namespace fs = std::filesystem;
namespace {
enum class Mode { Off, Record, Replay };
struct State {
    std::mutex lock;
    Settings settings;
    Mode mode = Mode::Off;
    bool started = false, finished = false, replay_done = false, exit_requested = false;
    RecordingWriter writer;
    RecordingReader reader;
    FrameInputs inputs;
    InputScript script;
    bool scripted = false;
    std::FILE* report = nullptr;
    std::FILE* rng_log = nullptr;
    uint32_t frame = 0;  // boundaries passed; the published sample has this index
    unsigned hash_every = 0;
    uint32_t seed = 0;
    std::map<uint32_t, uint64_t> host_draws;  // HostRandom draws so far, per call site
    uint64_t snapshots = 0;
};
std::atomic<input::Pad (*)(int)> g_live{nullptr};
// Lets ordinary play read the live devices without taking the session lock.
std::atomic<bool> g_requested{false};
std::atomic<bool> g_rng_log{false};
// started && !finished, and the session's seed: read per frame by the hooks, so not behind the lock.
std::atomic<bool> g_active{false};
std::atomic<uint32_t> g_seed{0};
input::Pad Neutral(int) { return {}; }
input::Pad (*Live())(int) { const auto fn = g_live.load(); return fn ? fn : Neutral; }
// Never destroyed: guest threads may still poll while the process exits.
State& S() { static auto* state = new State; return *state; }

std::string Hex64(uint64_t v) { char b[17]; std::snprintf(b, sizeof(b), "%016" PRIx64, v); return b; }
std::string Escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (uint8_t(c) < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", unsigned(uint8_t(c))); out += b; }
        else out += c;
    }
    return out;
}
std::string Utf8(const fs::path& p) { const auto u = p.u8string(); return {u.begin(), u.end()}; }
fs::path ExePath() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const auto n = GetModuleFileNameW(nullptr, buffer.data(), DWORD(buffer.size()));
    buffer.resize(n);
    return buffer;
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}
std::string FileDigest(const fs::path& file) {
    try { return mods::Sha256File(file); } catch (const std::exception&) { return "unreadable"; }
}
// SHA-256 over sorted relative paths and file digests; an absent folder has its own value.
// Lock files are skipped: the running game holds them open exclusively.
std::string FolderFingerprint(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return "absent";
    std::vector<std::pair<std::string, std::string>> files;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().filename() == ".lock") continue;
        auto relative = Utf8(it->path().lexically_relative(root));
        std::replace(relative.begin(), relative.end(), '\\', '/');
        files.emplace_back(relative, FileDigest(it->path()));
    }
    if (ec) return "unreadable";
    std::sort(files.begin(), files.end());
    std::string listing;
    for (const auto& [name, digest] : files) listing += name + '\0' + digest + '\n';
    return mods::Sha256({reinterpret_cast<const uint8_t*>(listing.data()), listing.size()});
}
std::string FileFingerprint(const fs::path& file) {
    std::error_code ec;
    return fs::is_regular_file(file, ec) ? FileDigest(file) : "absent";
}
// The conditions a replay must reproduce exactly; "skip" fields are informational.
std::map<std::string, std::string> Conditions(const fs::path& save_directory) {
    return {
        {"executable_sha256", FileFingerprint(ExePath())},
        {"settings_sha256", FileFingerprint(paths::Config())},
        {"saves_fingerprint", FolderFingerprint(save_directory)},
        {"xbox_cache_fingerprint", FolderFingerprint(paths::Cache() / "xbox")},
        {"mods_fingerprint", FolderFingerprint(paths::Mods())},
    };
}
// Recording format 2 adds the session fixes a replay must run under; format 1 had none of them.
constexpr int kFormat = 2;
constexpr const char* kRules = "ports2,native60,swapblank,cookie,seedclock,hostrandom";
std::string MetadataJson(const std::map<std::string, std::string>& conditions, unsigned hash_every, uint32_t seed) {
    std::string json = "{\"format\":" + std::to_string(kFormat) + ",\"rules\":\"" + kRules + "\",\"hash_every\":" +
        std::to_string(hash_every) + ",\"seed\":" + std::to_string(seed) + ",\"conditions\":{";
    bool first = true;
    for (const auto& [key, value] : conditions) {
        json += (first ? "\"" : ",\"") + key + "\":\"" + Escape(value) + "\"";
        first = false;
    }
    return json + "}}";
}
// A session always has ports 0 and 1 (players 1 and 2) connected and ports 2 and 3 empty. The live connection
// state follows device reconnects every 750 ms and the XPP poller every 250 ms, and the game reacts
// to insertions, so a live mask made the same input reach different states.
constexpr unsigned kSessionPorts = 2;
FrameSample LiveSample(input::Pad (*live)(int)) {
    FrameSample sample{};
    for (unsigned port = 0; port < kSessionPorts; ++port) {
        sample[port] = FromPad(live(int(port)));
        sample[port].connected = 1;
    }
    return sample;
}
uint32_t ImageEnd() {
    // XBE header at the image base: +0x104 base address, +0x10C image size.
    const uint32_t base = kernel::R32(0x10104), size = kernel::R32(0x1010C);
    return base == 0x10000 && size < 0x7FF00000u ? base + size : base;
}
// Hashes all guest memory; callers do not hold the session lock.
std::string SnapshotLine(uint32_t frame) {
    MemoryView view{[](uint32_t page) -> const uint8_t* {
                        return mem::IsCommitted(page) ? kernel::g_base + page : nullptr;
                    }, 0x10000, ImageEnd()};
    const auto blocks = HashBlocks(view);
    std::string line = "{\"frame\":" + std::to_string(frame) + ",\"total\":\"" + Hex64(Combine(blocks)) + "\",\"blocks\":[";
    line.reserve(blocks.size() * 40 + 64);
    for (size_t i = 0; i < blocks.size(); ++i) {
        char entry[64];
        std::snprintf(entry, sizeof(entry), "%s[%u,\"%s\",\"%016" PRIx64 "\"]", i ? "," : "", blocks[i].va,
                      KindName(blocks[i].kind), blocks[i].hash);
        line += entry;
    }
    line += "]}\n";
    return line;
}
void WriteSnapshot(State& s, const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), s.report);
    std::fflush(s.report);
    ++s.snapshots;
}
std::FILE* OpenWrite(const fs::path& path) {
#ifdef _WIN32
    return _wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}
void FinishLocked(State& s) {
    if (s.finished || !s.started) return;
    s.finished = true;
    g_active.store(false);
    std::string error;
    if (s.mode == Mode::Record && !s.writer.Finish(error)) LOGE("netplay: %s", error.c_str());
    if (s.rng_log) {
        g_rng_log.store(false);
        std::fclose(s.rng_log);
        s.rng_log = nullptr;
    }
    if (s.report) {
        const auto recorded = s.mode == Mode::Record ? s.writer.Frames() : s.reader.Frames();
        const std::string footer = "{\"end\":true,\"mode\":\"" + std::string(s.mode == Mode::Record ? "record" : "replay") +
            "\",\"frames\":" + std::to_string(s.frame) + ",\"recording_frames\":" + std::to_string(recorded) +
            ",\"snapshots\":" + std::to_string(s.snapshots) + ",\"complete\":" +
            (s.mode == Mode::Record || s.replay_done ? "true" : "false") + "}\n";
        std::fwrite(footer.data(), 1, footer.size(), s.report);
        std::fclose(s.report);
        s.report = nullptr;
    }
    LOGR("netplay: %s finished at frame %u, %" PRIu64 " snapshots", s.mode == Mode::Record ? "recording" : "replay", s.frame, s.snapshots);
    logx::Flush();
}
}  // namespace

void Configure(const Settings& settings) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    s.settings = settings;
    s.mode = !settings.record.empty() ? Mode::Record : !settings.replay.empty() ? Mode::Replay : Mode::Off;
    g_requested.store(s.mode != Mode::Off);
}
void SetLiveSource(input::Pad (*live)(int)) { g_live.store(live); }
bool Requested() { return g_requested.load(); }
bool Active() { return g_active.load(); }
bool Replaying() { auto& s = S(); std::lock_guard guard(s.lock); return s.mode == Mode::Replay && s.started; }
uint32_t Seed() { return g_seed.load(); }
bool LoggingRandom() { return g_rng_log.load(std::memory_order_relaxed); }
void LogRandomDraw(uint32_t caller, uint32_t thread) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    if (s.rng_log) std::fprintf(s.rng_log, "%u %08X %X\n", s.frame, caller, thread);
}
uint32_t HostRandom(uint32_t site) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    // splitmix64 finaliser over (seed, site, the site's draw count).
    const auto mix = [](uint64_t x) {
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31);
    };
    return uint32_t(mix(mix(mix(s.seed) ^ site) ^ s.host_draws[site]++) >> 32);
}

bool Start(const fs::path& save_directory, std::string& error) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    if (s.mode == Mode::Off || s.started) return true;
    const auto conditions = Conditions(save_directory);
    if (s.mode == Mode::Record) {
        if (!s.settings.input_script.empty()) {
            std::ifstream in(s.settings.input_script);
            if (!in) { error = "cannot read the input script"; return false; }
            if (!ParseInputScript(in, s.script, error)) return false;
            s.scripted = true;
        }
        s.hash_every = s.settings.hash_every;
        s.seed = s.settings.seed;
        if (!s.writer.Open(s.settings.record, MetadataJson(conditions, s.hash_every, s.seed), error)) return false;
    } else {
        if (!s.reader.Open(s.settings.replay, error)) return false;
        mods::Json meta;
        try { meta = mods::Json::Parse(s.reader.Metadata()); } catch (...) { error = "invalid recording metadata"; return false; }
        if (!meta.Has("conditions") || !meta.Has("hash_every")) { error = "invalid recording metadata"; return false; }
        std::string mismatched;
        for (const auto& [key, value] : conditions) {
            const auto& recorded = meta.At("conditions");
            if (!recorded.Has(key) || recorded.At(key).Text() != value) mismatched += (mismatched.empty() ? "" : ", ") + key;
        }
        if (!mismatched.empty()) { error = "replay conditions differ from the recording: " + mismatched; return false; }
        if (!s.reader.Frames()) { error = "the recording has no frames"; return false; }
        s.hash_every = s.settings.hash_every ? s.settings.hash_every : unsigned(meta.At("hash_every").Number());
        // Format 1 predates the session fixes (clock boot, live port mask, ...): it replays under today's
        // rules and will most likely diverge. Without a seed it booted from the clock; 0 is used instead.
        try {
            const auto format = meta.Has("format") ? meta.At("format").Number() : 1;
            if (format < kFormat) LOGW("netplay: the recording is format %lld, before the session fixes (%s); expect it to diverge", static_cast<long long>(format), kRules);
            const auto seed = meta.Has("seed") ? meta.At("seed").Number() : 0;
            if (seed < 0 || seed > UINT32_MAX) { error = "invalid recording seed"; return false; }
            s.seed = uint32_t(seed);
        } catch (...) { error = "invalid recording metadata"; return false; }
    }
    if (!s.settings.hash_out.empty()) {
        s.report = OpenWrite(s.settings.hash_out);
        if (!s.report) { error = "cannot create the hash report"; return false; }
        const std::string head = "{\"format\":1,\"mode\":\"" + std::string(s.mode == Mode::Record ? "record" : "replay") +
            "\",\"hash_every\":" + std::to_string(s.hash_every) + ",\"block\":" + std::to_string(kHashBlock) + "}\n";
        std::fwrite(head.data(), 1, head.size(), s.report);
    }
    if (!s.settings.rng_log.empty()) {
        s.rng_log = OpenWrite(s.settings.rng_log);
        if (!s.rng_log) { error = "cannot create the RNG log"; return false; }
        g_rng_log.store(true);
    }
    FrameSample first{};
    if (s.mode == Mode::Record) {
        first = s.scripted ? s.script.At(0) : LiveSample(Live());
        if (!s.writer.Append(first)) { error = "cannot write the first frame"; return false; }
    } else {
        s.reader.Frame(0, first);
    }
    s.inputs.Publish(0, first);
    s.started = true;
    g_seed.store(s.seed);
    g_active.store(true);
    std::atexit([] { Finish(); });
    LOGR("netplay: %s started (hash every %u frames, seed %u)", s.mode == Mode::Record ? "recording" : "replay", s.hash_every, s.seed);
    return true;
}

input::Pad Poll(int port) {
    if (!g_requested.load(std::memory_order_relaxed)) return Live()(port);
    auto& s = S();
    {
        std::lock_guard guard(s.lock);
        // Before Start a replay shows a disconnected pad; a recording passes live input through.
        if (!s.started) return s.mode == Mode::Replay ? input::Pad{} : Live()(port);
    }
    return s.inputs.Pad(port);
}

void FrameBoundary() {
    auto& s = S();
    bool exit = false;
    uint32_t frame = 0;
    {
        std::unique_lock guard(s.lock);
        if (!s.started || s.finished) return;
        frame = ++s.frame;
        if (s.rng_log) std::fflush(s.rng_log);
        if (s.report && s.hash_every && frame % s.hash_every == 0) {
            // Hash without the lock, so pollers and hooks are not stalled; the report may close meanwhile.
            guard.unlock();
            const auto line = SnapshotLine(frame);
            guard.lock();
            if (s.finished) return;
            if (s.report) WriteSnapshot(s, line);
        }
        FrameSample next{};
        if (s.mode == Mode::Record && s.scripted && s.script.end && s.frame >= s.script.end) {
            // The script's end line: the recording holds frames 0 to end-1, as a replay of it will.
            // The hash report can still hold a snapshot at frame `end` (taken above), whose input was never recorded.
            s.exit_requested = exit = true;
            FinishLocked(s);
        } else if (s.mode == Mode::Record) {
            next = s.scripted ? s.script.At(s.frame) : LiveSample(Live());
            if (!s.writer.Append(next)) LOGE("netplay: cannot write frame %u", s.frame);
            s.inputs.Publish(s.frame, next);
        } else if (s.frame < s.reader.Frames()) {
            s.reader.Frame(s.frame, next);
            s.inputs.Publish(s.frame, next);
        } else if (!s.exit_requested) {
            // Every recorded sample was consumed: the replay ends here.
            s.replay_done = true;
            s.exit_requested = exit = true;
            FinishLocked(s);
        }
    }
    if (exit) {
        if (!RequestExit()) std::exit(0);
        return;
    }
    // Outside the lock: the callback is guest code and may poll input.
    title::SwapBlank(frame);
}

void Finish() {
    auto& s = S();
    std::lock_guard guard(s.lock);
    FinishLocked(s);
}
}  // namespace openshao::netplay::session
