#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "host.h"
#include "kernel/kernel.h"
#include "netplay/recording.h"
#include "netplay/session.h"
#include "runtime_paths.h"

// A recording session end to end with the kernel stubbed: session.cpp, title_hooks.cpp, the recording
// writer and reader, the input script and the state hash are the production code.
namespace fs = std::filesystem;
using namespace openshao::netplay;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

namespace {
std::array<uint8_t, 8 << 20> memory{};
X86Context thread_context{};
fs::path root;
unsigned original_blanks = 0, callbacks = 0, exit_requests = 0;
uint32_t last_blank_frame = 0;
}
X86_EXTERN_FUNC(sub_00119030);
X86_EXTERN_FUNC(sub_000EDCE9);
X86_EXTERN_FUNC(sub_000F490E);
X86_EXTERN_FUNC(sub_0015A430);
// The game's own routines the hooks wrap.
extern "C" void __imp__sub_00119030(X86Context&, uint8_t*) { ++original_blanks; }
extern "C" void __imp__sub_000EDCE9(X86Context&, uint8_t*) { kernel::W32(0x50C524, 0x11111111); }
extern "C" void __imp__sub_000F490E(X86Context& ctx, uint8_t*) {
    const uint32_t out = kernel::R32(ctx.esp + 4);
    const uint16_t wall[8]{2024, 6, 3, 11, 12, 13, 14, 15};
    for (unsigned i = 0; i < 8; ++i) kernel::W16(out + i * 2, wall[i]);
}
extern "C" void __imp__sub_0015A430(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_00143450(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_002BB710(X86Context&, uint8_t*) {}
// The server threads' creator, entries and thread-control wrappers (the server turnstile's hooks).
extern "C" void __imp__sub_002B4A80(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_002B4940(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_002B49C0(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_002B4570(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_000F43CC(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_000F43F2(X86Context&, uint8_t*) {}
extern "C" void __imp__sub_00143550(X86Context&, uint8_t*) {}
namespace logx {
void Write(Level, const char*, ...) {}
void Flush() {}
}
namespace kernel {
uint8_t* g_base = memory.data();
X86Context& CurrentContext() { return thread_context; }
Thread* Current() { return nullptr; }
// The only guest call a session makes is the title's vblank callback; the real guest reaches the hook.
uint32_t CallGuest(X86Context& ctx, uint32_t fn, const uint32_t* args, size_t count) {
    if (fn != 0x119030 || count != 1) std::abort();
    ++callbacks;
    last_blank_frame = R32(args[0]);
    sub_00119030(ctx, g_base);
    return 0;
}
}
namespace mem {
// The image header pages and the pages of the pause bytes (0x5892AC, 0x6C03D4); the probe reads FF from any other page.
bool IsCommitted(uint32_t va) { return va < 0x12000 || va == 0x589000 || va == 0x6C0000; }
uint32_t AllocSystem(uint32_t, uint32_t) { return 0x700000; }
}
namespace openshao {
bool RequestExit() { ++exit_requests; return true; }
namespace paths {
std::filesystem::path Config() { return root / "settings.toml"; }
std::filesystem::path Cache() { return root / "cache"; }
std::filesystem::path Mods() { return root / "mods"; }
}
}

int main(int argc, char** argv) {
    // This test checks the opt-out path's frame blanks and hooks; the scheduler's blanks are tested in
    // netplay_guest_run_test.
#ifdef _WIN32
    _putenv_s("OPENSHAO_NETPLAY_SCHEDULER", "0");
#else
    setenv("OPENSHAO_NETPLAY_SCHEDULER", "0", 1);
#endif
    root =fs::path(argc > 1 ? argv[1] : ".") / "netplay-session-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "saves");
    kernel::W32(0x10104, 0x10000);  // XBE header: base address and image size
    kernel::W32(0x1010C, 0x2000);
    X86Context ctx{};
    ctx.esp = 0x300000;
    const uint32_t out = 0x301000;
    kernel::W32(ctx.esp + 4, out);

    // Outside a session every hook forwards to the game and changes nothing.
    Check(!session::Requested() && !session::Active() && session::Seed() == 0, "no session by default");
    sub_00119030(ctx, kernel::g_base);
    Check(original_blanks == 1 && ctx.esp == 0x300000, "the host vblank reaches the game outside a session");
    sub_000EDCE9(ctx, kernel::g_base);
    Check(kernel::R32(0x50C524) == 0x11111111, "the cookie is the game's outside a session");
    sub_000F490E(ctx, kernel::g_base);
    Check(kernel::G<uint16_t>(out) == 2024 && kernel::G<uint16_t>(out + 14) == 15, "the clock is the game's outside a session");

    // The online compatibility keys are the build, the system and the game files: no settings, no executable hash.
    {
        const auto write = [](const char* text) { std::ofstream out(root / "settings.toml", std::ios::trunc); out << text; };
        const auto keys = session::CompatibilityKeys();
        std::set<std::string> names;
        for (const auto& entry : keys) names.insert(entry.first);
        Check(names == std::set<std::string>{"build_id", "mods_fingerprint", "platform", "xbox_cache_fingerprint"},
              "the online keys are build_id, platform, the game files and mods");
#ifdef _WIN32
        Check(keys.at("platform") == "windows", "the platform field of a Windows build is windows");
#else
        Check(keys.at("platform") == "linux", "the platform field of a Linux build is linux");
#endif
        Check(!keys.at("build_id").empty() && keys.at("mods_fingerprint") == "off", "the build identity is set and mods are off");
        write("language = \"fr\"\nshow_fps = true\nfullscreen = true\n[launcher]\ncheck_updates = false\ndiscord_presence = false\n"
              "[keyboard.bindings]\nattack = [1, 2]\n[mouse]\nsensitivity = 250\n");
        Check(session::CompatibilityKeys() == keys, "keys are equal with different personal settings");
        write("[enhancements]\ncamera_speed = 150\nrestore_dialogue = false\n[game]\nversus_rounds = 1\n");
        Check(session::CompatibilityKeys() == keys, "keys are equal with different simulation settings: the host's travel in ACCEPT");
        fs::remove(root / "settings.toml", ec);
        fs::create_directories(root / "cache" / "xbox");
        {
            std::ofstream dump(root / "cache" / "xbox" / "dump.bin", std::ios::binary);
            dump << "game files";
        }
        const auto with_files = session::CompatibilityKeys();
        Check(with_files != keys && with_files.at("xbox_cache_fingerprint") != keys.at("xbox_cache_fingerprint"),
              "different game files are a different key");
        fs::remove_all(root / "cache", ec);
    }

    {
        std::ofstream script(root / "script.txt");
        script << "0-9 0 start\n5 end\n";
    }
    session::Settings settings;
    settings.record = root / "t.smrec";
    settings.hash_out = root / "hash.jsonl";
    settings.hash_every = 2;
    settings.seed = 123456789;
    settings.input_script = root / "script.txt";
    settings.rng_log = root / "draws.txt";
    session::Configure(settings);
    Check(session::Requested() && !session::Active(), "requested before Start, not active");
    sub_00119030(ctx, kernel::g_base);
    Check(original_blanks == 2, "the host vblank still counts before Start");
    std::string error;
    Check(session::Start(root / "saves", error), "the session starts");
    if (!error.empty()) std::printf("error: %s\n", error.c_str());
    Check(session::Active() && session::Seed() == 123456789, "active with the seed");

    Check(session::Poll(0).connected && session::Poll(0).buttons == 0x10, "frame 0 input comes from the script");
    Check(session::Poll(1).connected && !session::Poll(2).connected && !session::Poll(3).connected, "ports 0 and 1 are connected");

    const unsigned blanks = original_blanks;
    sub_00119030(ctx, kernel::g_base);
    Check(original_blanks == blanks && ctx.esp == 0x300004, "the host vblank is dropped and its return popped in a session");
    ctx.esp = 0x300000;
    sub_000EDCE9(ctx, kernel::g_base);
    Check(kernel::R32(0x50C524) == 0xBB40E64E, "the cookie is pinned");
    sub_000F490E(ctx, kernel::g_base);
    // Seed 123456789 ms: 1 day 10:17:36.789, so 2 January 2005, a Sunday.
    const uint16_t expected[8]{2005, 1, 0, 2, 10, 17, 36, 789};
    bool time_ok = true;
    for (unsigned i = 0; i < 8; ++i) time_ok &= kernel::G<uint16_t>(out + i * 2) == expected[i];
    Check(time_ok, "the clock is derived from the seed");
    const uint32_t a = session::HostRandom(1), b = session::HostRandom(1), c = session::HostRandom(2);
    Check(std::set<uint32_t>{a, b, c}.size() == 3, "host draws differ by count and by site");

    // The pause probe: a P line for the first look and for each change, before the draw it may cause.
    ctx.esp = 0x300000;
    kernel::W32(ctx.esp, 0xABCDEF);
    sub_0015A430(ctx, kernel::g_base);                       // frame 0: first look, both bytes 0
    sub_0015A430(ctx, kernel::g_base);                       // no change: a draw line only
    memory[0x5892AC] = 1;
    session::FrameBoundary();                                // frame 1: the boundary sees the pause manager change
    memory[0x6C03D4] = 1;
    sub_0015A430(ctx, kernel::g_base);                       // frame 1: the draw hook sees the cache change
    for (unsigned i = 0; i < 4; ++i) session::FrameBoundary();
    Check(callbacks == 4 && last_blank_frame == 4, "each Swap runs the vblank callback once, until the script ends");
    Check(original_blanks == blanks + 4, "the callback inside a Swap reaches the game's routine");
    Check(exit_requests == 1 && !session::Active(), "the end line finishes the session and asks to exit");
    ctx.esp = 0x300000;
    sub_00119030(ctx, kernel::g_base);
    Check(original_blanks == blanks + 5 && ctx.esp == 0x300000, "the host vblank counts again after the session");

    RecordingReader reader;
    Check(reader.Open(root / "t.smrec", error), "the recording opens");
    Check(reader.Frames() == 5, "frames 0 to end-1 are recorded");
    const auto& meta = reader.Metadata();
    Check(meta.find("\"format\":3") != std::string::npos && meta.find("\"rules\":\"") != std::string::npos &&
          meta.find("\"seed\":123456789") != std::string::npos, "the metadata holds format, rules and seed");
    FrameSample frame{};
    Check(reader.Frame(4, frame) && frame[0].buttons == 0x10 && frame[0].connected && frame[1].connected &&
          !frame[2].connected && !frame[3].connected, "the last frame keeps the port mask and the input");

    std::ifstream report(root / "hash.jsonl");
    unsigned snapshots = 0;
    std::string line, last;
    while (std::getline(report, line)) {
        if (line.rfind("{\"frame\":", 0) == 0) ++snapshots;
        last = line;
    }
    Check(snapshots == 2, "snapshots at frames 2 and 4");
    Check(last.find("\"snapshots\":2") != std::string::npos && last.find("\"complete\":true") != std::string::npos,
          "the report footer is complete");
    std::ifstream draws(root / "draws.txt");
    std::vector<std::string> log;
    while (std::getline(draws, line)) log.push_back(line);
    const std::vector<std::string> expected_log{
        "P 0 00 00", "0 00ABCDEF 0", "0 00ABCDEF 0",
        "P 1 01 00",
        "P 1 01 01", "1 00ABCDEF 0",
    };
    Check(log == expected_log, "the RNG log holds draw lines unchanged and a P line for each pause change");
    if (log != expected_log) for (const auto& l : log) std::printf("  log: %s\n", l.c_str());
    if (failures) return 1;
    std::printf("netplay session: all checks passed\n");
    return 0;
}
