#include "netplay/session.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "core/log.h"
#include "host.h"
#include "fighter_selection.h"
#include "kernel/kernel.h"
#include "mods/json.h"
#include "mods/sha256.h"
#include "netplay/audio_session.h"
#include "netplay/frame_input.h"
#include "netplay/guest_run.h"
#include "netplay/input_script.h"
#include "netplay/lockstep.h"
#include "netplay/recording.h"
#include "netplay/online.h"
#include "netplay/rendezvous.h"
#include "netplay/session_clock.h"
#include "netplay/session_rules.h"
#include "netplay/state_dump.h"
#include "netplay/state_hash.h"
#include "netplay/title_hooks.h"
#include "netplay/udp.h"
#include "netplay/versus_boot.h"
#include "runtime_paths.h"
#include "vblank_compat.h"

// The build identity of the online compatibility key: the release version plus a digest of what the recompiled code is made of
// (CMakeLists.txt: OPENSHAO_BUILD_ID). Neither depends on the executable file, so a Windows and a Linux build of one release agree.
#ifndef OPENSHAO_RECOMP_VERSION
#define OPENSHAO_RECOMP_VERSION "unknown"
#endif
#ifndef OPENSHAO_BUILD_ID
#define OPENSHAO_BUILD_ID "unknown"
#endif

namespace openshao::netplay::session {
namespace fs = std::filesystem;
namespace {
using namespace std::chrono_literals;
enum class Mode { Off, Record, Replay, Online };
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
    std::vector<uint32_t> dump_frames;  // sorted; empty unless --dump-at
    fs::path dump_dir;
    // Online. net and endpoint are never destroyed (guest threads may still wait on them at exit); Finish
    // only closes them.
    std::unique_ptr<lockstep::Lockstep> net;
    std::unique_ptr<udp::Endpoint> endpoint;
    std::unique_ptr<rendezvous::Rendezvous> rendezvous;  // the re-psn connection of a room session; the endpoint's thread owns it
    bool recording = false;  // the writer is open: Record, or Online with --record
    bool peer_left = false;
    uint64_t long_waits = 0;  // frame waits that passed 250 ms
    uint32_t desync_frame = 0;  // first frame whose hashes differed; 0 for none
    bool unlock_fighters = false;
    bool unchecked = false;     // a launcher match whose copies differ, and both players chose Play anyway (AdoptMatch)
    std::vector<std::string> differences;  // the differing keys of that match
    // --rng-log pause probe: the last values of 0x5892AC and 0x6C03D4 written to the log (~0 before the first line).
    uint32_t pause_seen = ~0u;
};
const char* ModeName(Mode mode) { return mode == Mode::Record ? "record" : mode == Mode::Replay ? "replay" : "online"; }
std::atomic<input::Pad (*)(int)> g_live{nullptr};
// Lets ordinary play read the live devices without taking the session lock.
std::atomic<bool> g_requested{false};
std::atomic<bool> g_rng_log{false};
std::atomic<bool> g_online{false};  // the mode is Online: host or join, direct or through a server (mods stay off)
// started && !finished, and the session's seed: read per frame by the hooks, so not behind the lock.
std::atomic<bool> g_active{false};
std::atomic<uint32_t> g_seed{0};
std::atomic<int> g_start_exit{kMismatch};  // the exit code of the last failed Start
// What the in-game status line reads (OnlineStatus), from the render thread and without the session lock: the lockstep state and
// the endpoint (never destroyed, see State), when the frame boundary began its current wait for the peer (steady clock ms, 0 when
// it is not waiting), and the first desync frame (0 for none). Written by the frame boundary; nothing in the game reads them.
std::atomic<lockstep::Lockstep*> g_net{nullptr};
std::atomic<udp::Endpoint*> g_endpoint{nullptr};
std::atomic<int64_t> g_wait_since_ms{0};
std::atomic<uint32_t> g_desync_frame{0};
std::atomic<bool> g_unchecked{false};  // the session plays with differences the players accepted: the status line says "unchecked"
// The digest of the host's rules, the first link of every state hash (GameplayHash); 0 outside an online session.
std::atomic<uint64_t> g_rules_seed{0};
RuleHooks g_rule_hooks;  // set once before Start
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
int ExitCodeFor(rendezvous::Failure failure) {
    switch (failure) {
    case rendezvous::Failure::Server: return kServerUnreachable;
    case rendezvous::Failure::Room: return kRoomUnavailable;
    case rendezvous::Failure::Title: return kTitleRefused;
    case rendezvous::Failure::Relay: return kNoRelay;
    default: return kMismatch;
    }
}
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
// What a recording and a replay of it compare (the save folder aside). The online compatibility keys are a subset (OnlineKeys):
// the executable and the whole settings file are only exact-replay conditions. Mods never load online (docs/NETPLAY.md), so an
// online session reports lockstep::kNoMods instead of the folder's fingerprint, and whatever sits in the mods folder does not matter.
std::map<std::string, std::string> SharedConditions(bool online) {
    return {
        {"executable_sha256", FileFingerprint(ExePath())},
        {"settings_sha256", FileFingerprint(paths::Config())},
        {"xbox_cache_fingerprint", FolderFingerprint(paths::Cache() / "xbox")},
        {"mods_fingerprint", online ? std::string(lockstep::kNoMods) : FolderFingerprint(paths::Mods())},
    };
}
std::map<std::string, std::string> Conditions(const fs::path& save_directory, bool online) {
    auto conditions = SharedConditions(online);
    conditions["saves_fingerprint"] = FolderFingerprint(save_directory);
    return conditions;
}
// A non-default T_q or Q changes V's progression, so the timers, the blanks and every draw: the peers and a replay must
// match. Default values add no key, so today's recordings still replay and default peers still match.
void AddQuantum(std::map<std::string, std::string>& conditions) {
    if (const std::string quantum = guest_run::QuantumCondition(); !quantum.empty()) conditions["guest_quantum"] = quantum;
}
#ifdef _WIN32
constexpr const char* kPlatform = "windows";
#else
constexpr const char* kPlatform = "linux";
#endif
// TEST ONLY: OPENSHAO_TEST_BUILD_ID and OPENSHAO_TEST_PLATFORM replace the build id and the system name in the compatibility keys,
// so a scripted test can make two copies on one machine look different (docs/NETPLAY.md). A normal run never sets them.
std::string EnvOr(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return value && *value ? std::string(value).substr(0, 64) : fallback;
}
std::string BuildId() { return EnvOr("OPENSHAO_TEST_BUILD_ID", std::string(OPENSHAO_RECOMP_VERSION) + "+" + OPENSHAO_BUILD_ID); }
std::string Platform() { return EnvOr("OPENSHAO_TEST_PLATFORM", kPlatform); }
// What the two players of an online session must share, from the conditions already measured (the xbox cache fingerprint walks the
// whole game dump, so it is computed once): the build, the system, the game files, mods (none) and a non-default quantum. Settings
// and the executable file are not here: personal settings may differ, the host's rules travel in ACCEPT, and the file differs
// between platforms for one build. The protocol is checked by the HELLO itself and added by online::CompatKey.
lockstep::Keys OnlineKeys(const std::map<std::string, std::string>& conditions) {
    lockstep::Keys keys = {{"build_id", BuildId()}, {"platform", Platform()}};
    for (const char* name : {"xbox_cache_fingerprint", "mods_fingerprint", "guest_quantum", "versus_roster"}) {
        const auto found = conditions.find(name);
        if (found != conditions.end()) keys[name] = found->second;
    }
    return keys;
}
std::string ListValues(const std::map<std::string, std::string>& values) {
    std::string list;
    for (const auto& [key, value] : values) list += (list.empty() ? "" : ", ") + key + "=" + value;
    return list;
}
// Recording format 2 adds the session fixes a replay must run under; format 1 had none of them.
// Format 3 adds the session clock: a format 2 recording ran with host clocks and will most likely diverge.
constexpr int kFormat = 3;
constexpr const char* kRules = "ports2,native60,swapblank,cookie,seedclock,hostrandom,sessionclock";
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
MemoryView GuestView() {
    return {[](uint32_t page) -> const uint8_t* {
                return mem::IsCommitted(page) ? kernel::g_base + page : nullptr;
            }, 0x10000, ImageEnd()};
}
// Hashes all guest memory; callers do not hold the session lock.
std::string SnapshotLine(uint32_t frame) {
    const auto blocks = HashBlocks(GuestView());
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
// The desync check hashes the regions the earlier determinism measurement used (docs/NETPLAY.md: actor table, RNG
// table, game counters), not all of memory. Addresses:
//   0x5CE878 game clock, 0x5CE880 actor table: 16 slots of 0x3238 bytes    (campaign_finishers.cpp: Clock, ActorTable,
//                                                                          ActorStride, RoomActorSlots)
//   0x67C250 R250 table of the game's RNG, 250 words                       (title_hooks.cpp: seed routine 0x15A2E0)
//   0x505970 current room, 0x5ACEBC campaign state, 0x639224 world         (campaign_finishers.cpp: CurrentRoom,
//                                                                          CampaignState, World)
//   0x637B20 vertical blank count                                          (title_hooks.cpp)
//   0x50FFE8, 0x67C650 the R250 index words, 4 bytes each                  ASSUMPTION: not cited anywhere in src/ or
//                                                                          docs/; taken from the task, to be checked
//                                                                          against sub_0015A430's disassembly
//   0x5892AC pause manager state, byte +4 of the object at 0x5892A8, 1 while paused (ASSUMPTION: not cited in src/)
//   0x6C03D4 the pause state cached by sub_001A0CE0, which draws RNG on a change (ASSUMPTION: not cited in src/,
//            and one byte wide; a wider slot would add bytes that may legitimately differ)
struct HashRegion { uint32_t va, size; };
constexpr HashRegion kHashRegions[] = {
    {0x5CE878, 4}, {0x5CE880, 16 * 0x3238}, {0x67C250, 250 * 4},
    {0x505970, 4}, {0x5ACEBC, 4}, {0x639224, 4}, {0x637B20, 4},
    {0x50FFE8, 4}, {0x67C650, 4}, {0x5892AC, 1}, {0x6C03D4, 1},
};
// Chains Xxh64 over every region page by page; an uncommitted page contributes a marker byte, never a read.
uint64_t GameplayHash() {
    uint64_t hash = g_rules_seed.load(std::memory_order_relaxed);
    for (const auto& region : kHashRegions) {
        for (uint32_t va = region.va, end = region.va + region.size; va < end;) {
            const uint32_t page = va & ~(kHashPage - 1), stop = std::min(end, page + kHashPage);
            if (mem::IsCommitted(page)) hash = Xxh64(kernel::g_base + va, stop - va, hash);
            else { const uint8_t absent = 0xFF; hash = Xxh64(&absent, 1, hash); }
            va = stop;
        }
    }
    return hash;
}
// The pause probe (--rng-log): one line "P frame value_5892AC value_6C03D4" (hex bytes) whenever either byte differs
// from the last line, and one for the first look. Run with the session lock held, at each frame boundary and before
// each logged draw. A page that is not committed yet reads as FF, as the hash treats it.
void ProbePause(State& s) {
    if (!s.rng_log) return;
    const auto look = [](uint32_t va) -> uint32_t {
        return mem::IsCommitted(va & ~(kHashPage - 1)) ? kernel::g_base[va] : 0xFFu;
    };
    const uint32_t now = look(0x5892AC) << 8 | look(0x6C03D4);
    if (now == s.pause_seen) return;
    s.pause_seen = now;
    std::fprintf(s.rng_log, "P %u %02X %02X\n", s.frame, now >> 8, now & 0xFF);
}
uint64_t Mix64(uint64_t x) {  // splitmix64 finaliser
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
// Runs the handshake and starts the network thread. Called without the session lock: the host waits up to 120 s.
bool Connect(const Settings& settings, const std::map<std::string, std::string>& conditions, State& s, uint32_t& seed, std::string& error) {
    // Unlocks may differ in a first test: the save folder is warned about, not refused, so it is not a key.
    const lockstep::Keys keys = OnlineKeys(conditions);
    LOGR("netplay: compatibility fields: %s, protocol=%u", ListValues(keys).c_str(), unsigned(lockstep::kProtocol));
    const auto found = conditions.find("saves_fingerprint");
    const std::string saves = found == conditions.end() ? std::string() : found->second;
    const bool host = settings.online == Online::Host;
    udp::Link link;
    udp::Transport transport;
    const bool room = settings.server.enabled;
    udp::HostOffer offer;
    lockstep::Hello hello;
    if (host) {
        const auto now = uint64_t(std::chrono::system_clock::now().time_since_epoch().count());
        offer.seed = uint32_t(Mix64(now));
        offer.session = uint32_t(Mix64(now ^ 0x5E55105) >> 8) | 1;
        unsigned delay = settings.delay;
        // Auto: from the round trip the launcher measured while it made the match (online.h); a session with no match keeps 2.
        if (settings.auto_delay) delay = online::AutoDelay(s.rendezvous ? s.rendezvous->PeerRttEstimateMs() : -1);
        offer.delay = uint8_t(std::clamp(delay, lockstep::kMinDelay, lockstep::kMaxDelay));
        offer.saves = saves;
        offer.allow_differences = s.unchecked;  // both players chose Play anyway in the launcher
        offer.approved_fields = s.differences;
        if (g_rule_hooks.collect) offer.rules = g_rule_hooks.collect();
    } else {
        hello.keys = keys;
        hello.digest = lockstep::Digest(keys);
        hello.saves = saves;
    }
    if (room) {
        // The room, the hole punch and the handshake run in Run, on this thread; the connection then passes to the endpoint.
        if (!s.rendezvous) s.rendezvous = std::make_unique<rendezvous::Rendezvous>();  // the launcher's match is already here
        rendezvous::Failure failure = rendezvous::Failure::None;
        if (!s.rendezvous->Run(settings.server, host, settings.port, offer, keys, hello, link, transport, failure, error)) {
            g_start_exit.store(ExitCodeFor(failure));
            return false;
        }
    } else if (host) {
        LOGR("netplay: hosting on UDP port %u, waiting up to 120 s for the other player", unsigned(settings.port));
        if (!udp::HostHandshake(settings.port, offer, keys, 120s, link, error)) return false;
    } else {
        LOGR("netplay: joining %s:%u, retrying for up to 30 s", settings.address.c_str(), unsigned(settings.port));
        if (!udp::GuestHandshake(settings.address, settings.port, hello, 30s, link, error)) return false;
    }
    if (link.peer_saves != saves) LOGW("netplay: the save folders differ between the two players; unlocks may differ, so the Versus rosters may differ and the session may drift");
    if (s.unchecked) {
        const auto& named = s.differences.empty() ? link.differences : s.differences;
        LOGW("netplay: playing with differences: %s", named.empty() ? "(none named)" : lockstep::WordsList(named).c_str());
        g_unchecked.store(true);
    }
    // The host's rules apply to both players, in memory and for this session only, before frame 0 (the guest's settings.toml is
    // never written with them). Both sides start the state hash chain from the digest of the rules, so a copy that did not apply
    // them is a desync at the first comparison.
    const lockstep::Keys& session_rules = host ? offer.rules : link.rules;
    if (!host) {
        std::string summary;
        if (g_rule_hooks.apply && !g_rule_hooks.apply(session_rules, error, summary)) {
            error = "cannot play with the host's game rules: " + error;
            return false;
        }
        LOGR("netplay: determinism: applied the host's rules (* replaced this player's own value): %s", summary.c_str());
    } else {
        LOGR("netplay: determinism: host rules sent to the other player: %s", ListValues(session_rules).c_str());
    }
    if (!session_rules.empty()) g_rules_seed.store(lockstep::Digest(session_rules));
    seed = link.seed;
    s.net = std::make_unique<lockstep::Lockstep>(host ? 0 : 1, link.delay);
    s.endpoint = std::make_unique<udp::Endpoint>(*s.net, std::move(link.socket), link.peer, link.session);
    if (room) s.endpoint->SetTransport(std::move(transport));
    if (host) s.endpoint->SetAccept(link.accept);
    s.endpoint->Start();
    g_net.store(s.net.get());
    g_endpoint.store(s.endpoint.get());
    LOGR("netplay: connected as player %d, input delay %u frames, seed %u", host ? 1 : 2, link.delay, seed);
    return true;
}
void ReportDesync(State& s, const lockstep::Mismatch& m) {
    if (!s.desync_frame) s.desync_frame = m.frame;
    g_desync_frame.store(s.desync_frame, std::memory_order_relaxed);
    LOGW("netplay: desync at frame %u: local hash %016" PRIx64 ", remote hash %016" PRIx64, m.frame, m.local, m.remote);
    if (s.report) {
        const std::string line = "{\"desync\":true,\"frame\":" + std::to_string(m.frame) + ",\"local\":\"" + Hex64(m.local) +
            "\",\"remote\":\"" + Hex64(m.remote) + "\"}\n";
        std::fwrite(line.data(), 1, line.size(), s.report);
        std::fflush(s.report);
    }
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
    fighter_selection::online_roster.store(false);
    g_active.store(false);
    // Every guest thread that waits for the scheduler's token returns and runs on the host clock again (this also runs
    // on the watchdog and atexit threads, which are not scheduled).
    guest_run::LogStats("end");
    guest_run::Stop();
    // Server threads and the SDK's blank thread go back to the host clock; nobody waits for the turnstile any more.
    VBlankSessionDriven().store(false);
    title::ShutdownServerTurnstile();
    session_clock::Stop();  // the process is ending: guest threads that still read the time get the host clock again
    std::string error;
    if (s.net) s.net->Close();  // wakes a frame boundary that is waiting for the peer
    if (s.endpoint) s.endpoint->Stop(!s.peer_left);  // BYE, so the peer ends cleanly instead of timing out
    if (s.net) {
        // A mismatch found after the last frame boundary has not been reported yet.
        lockstep::Mismatch mismatch;
        if (s.net->TakeMismatch(mismatch)) ReportDesync(s, mismatch);
    }
    if (s.recording && !s.writer.Finish(error)) LOGE("netplay: %s", error.c_str());
    if (s.rng_log) {
        g_rng_log.store(false);
        std::fclose(s.rng_log);
        s.rng_log = nullptr;
    }
    if (s.report) {
        const auto recorded = s.recording ? s.writer.Frames() : s.mode == Mode::Replay ? s.reader.Frames() : 0u;
        const std::string footer = "{\"end\":true,\"mode\":\"" + std::string(ModeName(s.mode)) +
            "\",\"frames\":" + std::to_string(s.frame) + ",\"recording_frames\":" + std::to_string(recorded) +
            ",\"snapshots\":" + std::to_string(s.snapshots) + ",\"complete\":" +
            (s.mode != Mode::Replay || s.replay_done ? "true" : "false") + "}\n";
        std::fwrite(footer.data(), 1, footer.size(), s.report);
        std::fclose(s.report);
        s.report = nullptr;
    }
    if (s.mode == Mode::Online) {
        // "none" with no comparison means the hashes were never checked, not that the games agreed.
        const uint64_t compared = s.net ? s.net->Compared() : 0;
        char first[48] = "none";
        if (s.desync_frame) std::snprintf(first, sizeof(first), "frame %u", s.desync_frame);
        else if (!compared) std::snprintf(first, sizeof(first), "none (nothing was compared)");
        LOGR("netplay: online session finished: %u frames played, %" PRIu64 " waits over 250 ms, %" PRIu64
             " hash comparisons, first desync: %s", s.frame, s.long_waits, compared, first);
    }
    if (const uint64_t waits = title::ServerTurnstileWaits())
        LOGR("netplay: server turnstile: %" PRIu64 " game-thread waits (frame boundaries and idle-server calls)", waits);
    LOGR("netplay: %s finished at frame %u, %" PRIu64 " snapshots", s.mode == Mode::Record ? "recording" : s.mode == Mode::Online ? "online session" : "replay", s.frame, s.snapshots);
    logx::Flush();
}
}  // namespace

void Configure(const Settings& settings) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    s.settings = settings;
    s.unlock_fighters = false;
    s.mode = settings.online != Online::Off ? Mode::Online : !settings.record.empty() ? Mode::Record :
        !settings.replay.empty() ? Mode::Replay : Mode::Off;
    g_requested.store(s.mode != Mode::Off);
    g_online.store(s.mode == Mode::Online);
}
lockstep::Keys CompatibilityKeys(bool unlock_fighters) {
    std::map<std::string, std::string> measured = {
        {"xbox_cache_fingerprint", FolderFingerprint(paths::Cache() / "xbox")},
        {"mods_fingerprint", std::string(lockstep::kNoMods)},
    };
    AddQuantum(measured);
    if (unlock_fighters) measured["versus_roster"] = "all";
    const auto keys = OnlineKeys(measured);
    LOGR("netplay: compatibility fields: %s, protocol=%u", ListValues(keys).c_str(), unsigned(lockstep::kProtocol));
    return keys;
}
void SetRuleHooks(const RuleHooks& hooks) { g_rule_hooks = hooks; }
bool OnlineRequested() { return g_online.load(); }
bool OnlineStatus(status::View& view) {
    if (!g_online.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed)) return false;
    const auto* net = g_net.load();
    const auto* endpoint = g_endpoint.load();
    if (!net || !endpoint) return false;
    view.player = int(net->LocalPlayer()) + 1;
    view.delay = net->Delay();
    view.relay = endpoint->Relayed();
    view.ping_ms = net->PingMs();
    const int64_t since = g_wait_since_ms.load(std::memory_order_relaxed);
    view.waited_ms = since ? int(std::min<int64_t>(SteadyMs() - since, 1000000)) : 0;
    view.desync_frame = g_desync_frame.load(std::memory_order_relaxed);
    view.unchecked = g_unchecked.load(std::memory_order_relaxed);
    return true;
}
void AdoptMatch(Match match) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    s.settings.online = match.host ? Online::Host : Online::Join;
    s.settings.server = std::move(match.server);
    s.settings.port = 0;
    s.settings.auto_delay = match.delay == 0;
    if (match.delay) s.settings.delay = match.delay;
    s.rendezvous = std::move(match.rendezvous);
    s.unlock_fighters = match.unlock_fighters;
    s.unchecked = match.unchecked;
    s.differences = std::move(match.differences);
    s.mode = Mode::Online;
    g_requested.store(true);
    g_online.store(true);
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
    if (s.rng_log) {
        ProbePause(s);  // a change since the last look is listed before the draw it may cause
        std::fprintf(s.rng_log, "%u %08X %X\n", s.frame, caller, thread);
    }
}
namespace {
// Server slot counts per (slot, thread), for the "S" lines: 8 slots x 64 thread buckets (thread id % 64).
std::atomic<uint32_t> g_slot_counts[8][64];
std::atomic<uint32_t> g_slot_thread[64];
void FlushServerSlots(FILE* log, uint32_t frame) {
    for (uint32_t slot = 0; slot < 8; ++slot)
        for (uint32_t t = 0; t < 64; ++t)
            if (const uint32_t n = g_slot_counts[slot][t].exchange(0, std::memory_order_relaxed))
                std::fprintf(log, "S %u %u %X %u\n", frame, slot, g_slot_thread[t].load(std::memory_order_relaxed), n);
}
}  // namespace
void CountServerSlot(uint32_t slot, uint32_t thread) {
    if (slot >= 8) return;
    g_slot_thread[thread % 64].store(thread, std::memory_order_relaxed);
    g_slot_counts[slot][thread % 64].fetch_add(1, std::memory_order_relaxed);
    // A long frame (a loading wait) also lists its counts every 2^20 runs, so a stall inside one frame shows.
    static std::atomic<uint32_t> runs{0};
    if ((runs.fetch_add(1, std::memory_order_relaxed) & 0xFFFFF) != 0xFFFFF) return;
    auto& s = S();
    std::unique_lock guard(s.lock, std::try_to_lock);
    if (guard.owns_lock() && s.rng_log) {
        FlushServerSlots(s.rng_log, s.frame);
        std::fflush(s.rng_log);
    }
}
void LogProbe(char tag, uint32_t caller, uint32_t thread, uint32_t ecx, uint32_t arg0) {
    auto& s = S();
    std::lock_guard guard(s.lock);
    if (s.rng_log) std::fprintf(s.rng_log, "%c %u %08X %X %08X %08X\n", tag, s.frame, caller, thread, ecx, arg0);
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

int StartExitCode() { return g_start_exit.load(); }

bool Start(const fs::path& save_directory, std::string& error) {
    auto& s = S();
    Settings settings;
    {
        std::lock_guard guard(s.lock);
        if (s.mode == Mode::Off || s.started) return true;
        settings = s.settings;
    }
    auto conditions = Conditions(save_directory, settings.online != Online::Off);
    AddQuantum(conditions);
    if (settings.online != Online::Off && s.unlock_fighters) conditions["versus_roster"] = "all";
    // The handshake can take minutes: it runs before the lock, so a poller is not stalled meanwhile.
    uint32_t online_seed = 0;
    if (settings.online != Online::Off && !Connect(settings, conditions, s, online_seed, error)) return false;
    std::lock_guard guard(s.lock);
    if (s.started) return true;
    if (s.mode == Mode::Online) {
        s.hash_every = settings.hash_every ? settings.hash_every : kDefaultHashEvery;
        s.seed = online_seed;
        openshao::restart::BeginVersusBoot(true);  // both copies open on the Versus roster, before frame 0
        if (!settings.input_script.empty()) {
            std::ifstream in(settings.input_script);
            if (!in) { error = "cannot read the input script"; return false; }
            if (!ParseInputScript(in, s.script, error)) return false;
            s.scripted = true;
        }
        if (!settings.record.empty()) {
            if (!s.writer.Open(settings.record, MetadataJson(conditions, s.hash_every, s.seed), error)) return false;
            s.recording = true;
        }
    } else if (s.mode == Mode::Record) {
        if (!s.settings.input_script.empty()) {
            std::ifstream in(s.settings.input_script);
            if (!in) { error = "cannot read the input script"; return false; }
            if (!ParseInputScript(in, s.script, error)) return false;
            s.scripted = true;
        }
        s.hash_every = s.settings.hash_every;
        s.seed = s.settings.seed;
        if (!s.writer.Open(s.settings.record, MetadataJson(conditions, s.hash_every, s.seed), error)) return false;
        s.recording = true;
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
        // A recording made with a non-default T_q or Q does not replay under the defaults.
        if (!conditions.count("guest_quantum") && meta.At("conditions").Has("guest_quantum"))
            mismatched += (mismatched.empty() ? "" : ", ") + std::string("guest_quantum");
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
        const std::string head = "{\"format\":1,\"mode\":\"" + std::string(ModeName(s.mode)) +
            "\",\"hash_every\":" + std::to_string(s.hash_every) + ",\"block\":" + std::to_string(kHashBlock) + "}\n";
        std::fwrite(head.data(), 1, head.size(), s.report);
    }
    if (!s.settings.dump_frames.empty() && !s.settings.dump_dir.empty()) {
        std::error_code ec;
        fs::create_directories(s.settings.dump_dir, ec);
        if (!fs::is_directory(s.settings.dump_dir, ec)) { error = "cannot create the memory dump folder"; return false; }
        s.dump_frames = s.settings.dump_frames;
        std::sort(s.dump_frames.begin(), s.dump_frames.end());
        s.dump_dir = s.settings.dump_dir;
    }
    if (!s.settings.rng_log.empty()) {
        s.rng_log = OpenWrite(s.settings.rng_log);
        if (!s.rng_log) { error = "cannot create the RNG log"; return false; }
        g_rng_log.store(true);
    }
    FrameSample first{};
    if (s.mode == Mode::Online) {
        s.net->Merged(0, first);  // frames below the delay are neutral for both players
        if (s.recording && !s.writer.Append(first)) { error = "cannot write the first frame"; return false; }
    } else if (s.mode == Mode::Record) {
        first = s.scripted ? s.script.At(0) : LiveSample(Live());
        if (!s.writer.Append(first)) { error = "cannot write the first frame"; return false; }
    } else {
        s.reader.Frame(0, first);
    }
    s.inputs.Publish(0, first);
    s.started = true;
    g_seed.store(s.seed);
    // The guest's clocks follow the frame count from here on. Frame 0 is the date GetSystemTime reports (title_hooks.cpp:
    // 1 January 2005 plus the seed in milliseconds), so the two agree.
    session_clock::Start(session_clock::kDefaultBase + uint64_t(s.seed) * 10000);
    guest_run::Start(session_clock::kDefaultBase + uint64_t(s.seed) * 10000);  // V is the same system time
    fighter_selection::online_roster.store(s.mode == Mode::Online && s.unlock_fighters);
    g_active.store(true);
    // The SDK's blank thread stops writing guest memory and running the callback: under the guest scheduler the blanks run on
    // V (guest_run.h), on the opt-out path once per Swap (title::SwapBlank). CreateDevice then allocates the argument block.
    VBlankSessionDriven().store(true);
    std::atexit([] { Finish(); });
    LOGR("netplay: %s started (hash every %u frames, seed %u)", s.mode == Mode::Record ? "recording" : s.mode == Mode::Online ? "online session" : "replay", s.hash_every, s.seed);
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

namespace {
enum class Step { Continue, Finished, PeerLeft, PeerLost };
// The online part of a frame boundary, with the session lock held on entry and on return; it is released while
// the state is hashed and while waiting for the peer, so pollers and hooks are not stalled.
Step OnlineStep(State& s, std::unique_lock<std::mutex>& guard, uint32_t boundary, uint32_t frame) {
    auto& net = *s.net;
    const bool slow = net.Slow(boundary);
    if (s.hash_every && frame % s.hash_every == 0) {
        guard.unlock();
        const auto hash = GameplayHash();
        guard.lock();
        if (s.finished) return Step::Finished;
        net.SetHash(frame, hash);
    }
    // The pad of this PC is the live port 0, or the script's port 0 column; it plays the local player's port and runs
    // delay frames late.
    PadSample local = s.scripted ? s.script.At(boundary)[0] : FromPad(Live()(0));
    local.connected = 1;
    net.AddLocal(boundary, local);
    s.endpoint->Kick();
    guard.unlock();
    if (slow) std::this_thread::sleep_for(1ms);  // ahead of the peer's ack on average: let it catch up
    FrameSample merged{};
    bool warned = false;
    lockstep::Wait result;
    g_wait_since_ms.store(SteadyMs(), std::memory_order_relaxed);  // for the status line only
    for (;;) {
        result = net.WaitFor(frame, merged, 250ms);
        if (result != lockstep::Wait::Timeout) break;
        if (!warned) {
            warned = true;
            LOGW("netplay: waiting more than 250 ms for the other player's input of frame %u", frame);
        }
        if (net.SinceHeard() > 10s) break;
    }
    g_wait_since_ms.store(0, std::memory_order_relaxed);
    guard.lock();
    if (warned) ++s.long_waits;
    if (s.finished) return Step::Finished;
    lockstep::Mismatch mismatch;
    if (net.TakeMismatch(mismatch)) ReportDesync(s, mismatch);
    if (result == lockstep::Wait::Ready) {
        if (s.recording && !s.writer.Append(merged)) LOGE("netplay: cannot write frame %u", frame);
        s.inputs.Publish(frame, merged);
        return Step::Continue;
    }
    if (result == lockstep::Wait::Closed) {
        LOGR("netplay: the other player left at frame %u", frame);
        s.peer_left = true;
        return Step::PeerLeft;
    }
    LOGE("netplay: no answer from the other player for 10 s at frame %u; ending the session", frame);
    return Step::PeerLost;
}
}  // namespace

void FrameBoundary() {
    auto& s = S();
    bool exit = false;
    int exit_code = 0;
    uint32_t frame = 0;
    {
        std::unique_lock guard(s.lock);
        if (!s.started || s.finished) return;
        const uint32_t boundary = s.frame;  // the frame that just ended
        frame = ++s.frame;
        if (s.rng_log) {
            ProbePause(s);  // the state the new frame starts with
            FlushServerSlots(s.rng_log, boundary);
            std::fflush(s.rng_log);
        }
        if (s.report && s.hash_every && frame % s.hash_every == 0) {
            // Hash without the lock, so pollers and hooks are not stalled; the report may close meanwhile.
            guard.unlock();
            const auto line = SnapshotLine(frame);
            guard.lock();
            if (s.finished) return;
            if (s.report) WriteSnapshot(s, line);
        }
        if (!s.dump_frames.empty() && std::binary_search(s.dump_frames.begin(), s.dump_frames.end(), frame)) {
            // Same point as the hash above, so the dumps of two copies line up with their reports. Written without the
            // lock too; dump_dir never changes after Start.
            const fs::path dir = s.dump_dir;
            guard.unlock();
            std::string dump_error;
            if (!WriteDump(GuestView(), frame, dir, dump_error)) LOGE("netplay: frame %u: %s", frame, dump_error.c_str());
            guard.lock();
            if (s.finished) return;
        }
        FrameSample next{};
        if (s.mode == Mode::Online) {
            switch (OnlineStep(s, guard, boundary, frame)) {
            case Step::Continue: break;
            case Step::Finished: return;
            case Step::PeerLeft:
                s.exit_requested = exit = true;
                FinishLocked(s);
                break;
            case Step::PeerLost:
                s.exit_requested = exit = true;
                exit_code = kPeerLost;
                FinishLocked(s);
                break;
            }
        } else if (s.mode == Mode::Record && s.scripted && s.script.end && s.frame >= s.script.end) {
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
        // The new frame's sample is published, so its time starts now (this also writes the kernel's time cells).
        if (!exit) {
            session_clock::SetFrame(frame);
            if (frame % 600 == 0) guest_run::LogStats("frame");
        }
    }
    if (exit) {
        if (exit_code) {
            std::fprintf(stderr, "netplay: the other player stopped responding\n");
            logx::Flush();
            std::exit(exit_code);
        }
        if (!RequestExit()) std::exit(0);
        return;
    }
    // Outside the session lock: the mixer renders this frame's audio and runs the completion callbacks it produced, which
    // are guest code. The calling thread is the one that ends the frame, so they run between the same two frames on
    // every copy.
    audio_session::AudioFrameBoundary(frame);
    if (guest_run::Active()) {
        // Under the guest scheduler the presentation waits for the next vertical blank on V (interval 1, as CreateDevice
        // logs), whose count, event, callback and controller ports the scheduler runs (guest_run.h). An unscheduled caller
        // (host tests) returns at once.
        guest_run::BlankWait();
    } else {
        // Outside the lock: the callback is guest code and may poll input.
        title::SwapBlank(frame);
    }
    // Last, on the opt-out path only: the middleware's server threads run their turn for this frame while the game thread
    // waits, so their work sits between the same two game-thread points on every copy. Under the guest scheduler the
    // turnstile is off and the hash, the dumps and the lockstep wait above ran on the token holder with every other
    // guest thread parked in the scheduler, and the blanks, timers and DPCs run on V.
    title::ServerTurnstileBoundary();
}

void Finish() {
    auto& s = S();
    std::lock_guard guard(s.lock);
    FinishLocked(s);
}
}  // namespace openshao::netplay::session
