#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "netplay/lockstep.h"
#include "netplay/online.h"
#include "netplay/session_rules.h"

// The pure rules behind the launcher's Online page: room codes, the automatic delay, the compatibility key, the Quick play
// decision and the refusal of a peer with mods. No server, no UI.
using namespace openshao::netplay;
static unsigned failures = 0;
static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

static void Codes() {
    std::string code;
    Check(online::NormalizeCode("ABCD2345", code) && code == "ABCD2345", "a valid code is kept");
    Check(online::NormalizeCode("abcd2345", code) && code == "ABCD2345", "lower case is accepted");
    Check(online::NormalizeCode("  abcd 2345 \t", code) && code == "ABCD2345", "spaces and tabs are stripped");
    Check(online::NormalizeCode("abcd-2345", code) && code == "ABCD2345", "a hyphen is stripped");
    Check(online::NormalizeCode("O1LI0000", code) && code == "01110000", "O reads as 0, I and L as 1");
    Check(!online::NormalizeCode("ABCD234", code) && code.empty(), "7 symbols are refused and clear the output");
    Check(!online::NormalizeCode("ABCD23456", code), "9 symbols are refused");
    Check(!online::NormalizeCode("", code), "an empty code is refused");
    Check(!online::NormalizeCode("ABCD234U", code), "U is not in the alphabet");
    Check(!online::NormalizeCode("ABCD234!", code), "punctuation is refused");
    Check(!online::NormalizeCode("ABCD234\xC3\x89", code), "a non-ASCII byte is refused");
    Check(online::NormalizeCode("01234567", code) && code == "01234567", "digits pass");
    Check(online::NormalizeCode("89ABCDEF", code) && code == "89ABCDEF", "the middle of the alphabet passes");
    Check(online::NormalizeCode("GHJKMNPQ", code) && code == "GHJKMNPQ", "letters without I, L, O pass");
    Check(online::NormalizeCode("RSTVWXYZ", code) && code == "RSTVWXYZ", "the end of the alphabet passes");
}

static void Delay() {
    Check(online::AutoDelay(-1) == 2 && online::AutoDelay(0) == 1, "unknown and local latency");
    const int edges[] = {20, 40, 60, 80, 110, 140, 170};
    for (unsigned i = 0; i < 7; ++i)
        Check(online::AutoDelay(edges[i]-1) == i+1 && online::AutoDelay(edges[i]) == i+2, "delay boundary");
    Check(online::AutoDelay(100) == 5 && online::AutoDelay(100, 10) == 6, "jitter adds headroom");
    online::PeerTiming t;
    Check(t.Delay(90) == 5 && !t.Done(799) && t.Done(800), "bounded fallback");
    for (int i = 0; i < 5; ++i) {
        Check(t.Next(i*60) == i && t.Next(i*60+1) == -1, "pace probes");
    }
    t.Reply(7, 100);
    t.Reply(1, 160);
    t.Reply(1, 161);
    t.Reply(0, 90);
    t.Reply(2, 230);
    t.Reply(3, 280);
    Check(!t.Done(400), "duplicates and invalid slots do not count");
    t.Reply(4, 620);
    Check(t.Done(620) && t.Delay(0) == 6, "median 100 and deviation 10 ignore a late outlier");
    online::PeerTiming sparse;
    sparse.Next(0);
    sparse.Reply(0, 800);
    Check(sparse.Delay(-1) == 2, "late response ignored");
    for (int ms = 0; ms < 1000; ++ms) {
        const unsigned d = online::AutoDelay(ms);
        Check(d >= lockstep::kMinDelay && d <= lockstep::kMaxDelay, "the delay is always one the session accepts");
    }
}

static lockstep::Keys Base() {
    return {{"build_id", "0.6.0-online.3+0123456789abcdef"}, {"platform", "linux"}, {"xbox_cache_fingerprint", "cache"},
            {"mods_fingerprint", lockstep::kNoMods}};
}

static void CompatKey() {
    const auto key = online::CompatKey(Base());
    Check(key == online::CompatKey(Base()), "the key is stable");
    Check(key.size() == 20 && key.compare(0, 4, "osh-") == 0, "the key is osh- and 16 hex digits");
    bool printable = true, hex = true;
    for (size_t i = 0; i < key.size(); ++i) {
        printable = printable && key[i] >= 0x21 && key[i] <= 0x7E;
        if (i >= 4) hex = hex && ((key[i] >= '0' && key[i] <= '9') || (key[i] >= 'a' && key[i] <= 'f'));
    }
    Check(printable, "every byte is one the server accepts (0x21 to 0x7E)");
    Check(hex, "the digits are lower-case hex");
    Check(key.size() <= 64, "the key is within the server's limit");
    for (const auto& entry : Base()) {
        auto changed = Base();
        changed[entry.first] = entry.second + "x";
        Check(online::CompatKey(changed) != key, ("the key changes with " + entry.first).c_str());
    }
    auto added = Base();
    added["guest_quantum"] = "7";
    Check(online::CompatKey(added) != key, "the key changes when a value is added");
    auto removed = Base();
    removed.erase("platform");
    Check(online::CompatKey(removed) != key, "the key changes when a value is removed");
    // The key is made of the build, the system and the game files, so the system is a plain field of it.
    auto windows = Base();
    windows["platform"] = "windows";
    Check(online::CompatKey(windows) != key, "a Windows and a Linux build do not share a key");
    // Settings and the executable file are not in it: a key made from the same fields is the same whatever else a player has.
    Check(Base().count("settings_sha256") == 0 && Base().count("executable_sha256") == 0, "the key fields hold no settings and no executable hash");
    // The protocol version is part of it: the key is not simply the digest of the compared values.
    char plain[32];
    std::snprintf(plain, sizeof(plain), "osh-%016llx", static_cast<unsigned long long>(lockstep::Digest(Base())));
    Check(key != plain, "the protocol version is folded in");
    Check(key.find("exe") == std::string::npos && key.find("cache") == std::string::npos, "no input value appears in the key");
    const auto pool = online::ServerKeyFor(true, Base());
    Check(!pool.empty() && pool != key, "Quick play separates legacy clients that skip negotiation");
    Check(online::ServerKeyFor(false, Base()).empty(), "private matches send no server key");
    Check(online::ServerKeyFor(true, windows) == pool, "Windows and Linux can meet");
    windows["build_id"] = "another build";
    Check(online::ServerKeyFor(true, windows) == pool, "different builds can meet");
    Check(online::QuickPlayCanAsk({"build_id", "platform"}) && online::QuickPlayCanAsk({"platform"}) &&
          online::QuickPlayCanAsk({"build_id"}) && !online::QuickPlayCanAsk({}), "only known differences require consent");
    for (const auto* name : {"xbox_cache_fingerprint", "mods_fingerprint", "guest_quantum", "versus_roster", "future"}) {
        auto changed = Base();
        changed[name] = "different";
        Check(online::ServerKeyFor(true, changed) != pool, "other differences stay in separate pools");
        Check(!online::QuickPlayCanAsk({"platform", name}), "unapproved differences cannot be waived");
    }
}

static void Mods() {
    lockstep::Hello hello;
    hello.keys = Base();
    Check(lockstep::ModsRefusal(hello).empty(), "a peer with mods off is accepted");
    hello.keys["mods_fingerprint"] = "absent";
    Check(!lockstep::ModsRefusal(hello).empty(), "an older build's empty-folder value is refused");
    hello.keys["mods_fingerprint"] = "0123abcd";
    Check(!lockstep::ModsRefusal(hello).empty(), "a peer with a mods fingerprint is refused");
    hello.keys.erase("mods_fingerprint");
    Check(lockstep::ModsRefusal(hello).empty(), "a HELLO without the key is left to the digest comparison");
}

using online::JoinOutcome;
using online::RoomEntry;
// Runs DecideQuickPlay over `rooms` with a join result per room id (Gone for an id that is not listed); `asked` collects the
// ids it tried, in order.
static online::QuickPlayChoice Decide(const std::vector<RoomEntry>& rooms, const std::vector<std::pair<uint64_t, JoinOutcome>>& results,
                                      std::vector<uint64_t>& asked) {
    asked.clear();
    return online::DecideQuickPlay(rooms, [&](uint64_t id) {
        asked.push_back(id);
        for (const auto& r : results) if (r.first == id) return r.second;
        return JoinOutcome::Gone;
    });
}

static void QuickPlay() {
    std::vector<uint64_t> asked;
    // Oldest first: 10 is oldest. The first that joins wins and nothing after it is tried.
    const std::vector<RoomEntry> rooms = {{10, 1, 2}, {11, 1, 2}, {12, 1, 2}, {13, 1, 2}};
    auto choice = Decide(rooms, {{10, JoinOutcome::Gone}, {11, JoinOutcome::Joined}, {12, JoinOutcome::Joined}}, asked);
    Check(choice.joined && choice.room == 11, "the oldest room that can be joined wins");
    Check(asked == std::vector<uint64_t>({10, 11}), "rooms are tried oldest first and the rest are left alone");
    Check(choice.tried == 2 && !choice.lost, "two joins were tried");

    choice = Decide(rooms, {{10, JoinOutcome::Joined}, {11, JoinOutcome::Joined}}, asked);
    Check(choice.joined && choice.room == 10 && asked.size() == 1, "an oldest room that joins is taken at once");

    choice = Decide(rooms, {{10, JoinOutcome::Gone}, {11, JoinOutcome::Incompatible}, {12, JoinOutcome::Gone}, {13, JoinOutcome::Gone}}, asked);
    Check(!choice.joined && !choice.lost && choice.tried == 4 && choice.incompatible == 1, "when none joins, the caller creates a room");

    const std::vector<RoomEntry> mixed = {{20, 2, 2}, {21, 1, 2}, {22, 0, 2}};
    choice = Decide(mixed, {{20, JoinOutcome::Joined}, {21, JoinOutcome::Gone}, {22, JoinOutcome::Joined}}, asked);
    Check(choice.joined && choice.room == 22, "a full room is never tried");
    Check(asked == std::vector<uint64_t>({21, 22}), "only the rooms with a free place are asked");

    choice = Decide({}, {}, asked);
    Check(!choice.joined && !choice.lost && choice.tried == 0 && asked.empty(), "no rooms means create one");

    choice = Decide(rooms, {{10, JoinOutcome::Gone}, {11, JoinOutcome::Lost}, {12, JoinOutcome::Joined}}, asked);
    Check(!choice.joined && choice.lost && asked.size() == 2, "a lost connection stops the search");

    const std::vector<RoomEntry> large = {{(1ull << 52) + 5, 1, 2}};
    choice = Decide(large, {{(1ull << 52) + 5, JoinOutcome::Joined}}, asked);
    Check(choice.joined && choice.room == (1ull << 52) + 5, "room IDs keep all their bits");
}

// The members of launcher::Settings that the host rules and the personal values touch, under the same names.
struct Player {
    std::string language = "en";
    bool show_fps = false, vsync = true;
    int master_volume = 100, width = 0;
    bool scorpion_unfiltered = false, restore_dialogue = true, cinematic_bars = false, hold_camera_angle = false;
    bool smooth_camera_framing = false, original_override = false, camera_reverse = false;
    int camera_speed = 100, versus_rounds = 3, versus_time = 120, audio_output = 1;
};

static void Rules() {
    // The table: every simulation key has a reason and a member, and the keys of Collect are exactly the simulation keys.
    std::set<std::string> simulation, all;
    for (const auto& entry : rules::kClassification) {
        Check(entry.reason && entry.reason[0], (std::string("a reason is given for ") + entry.key).c_str());
        Check(all.insert(entry.key).second, (std::string("listed once: ") + entry.key).c_str());
        if (entry.simulation) simulation.insert(entry.key);
    }
    std::set<std::string> collected;
    for (const auto& entry : rules::Collect(Player{})) collected.insert(entry.first);
    Check(collected == simulation, "Collect returns exactly the simulation-affecting keys of the table");
    for (const char* personal : {"language", "voice_language", "display_mode", "fps_cap", "master_volume", "controller.bindings",
                                 "keyboard.bindings", "mouse.*", "launcher.language", "launcher.check_updates", "launcher.discord_presence"})
        Check(all.count(personal) && !simulation.count(personal), (std::string(personal) + " is personal").c_str());

    // Two players who differ in personal settings only share the same rules.
    Player a, b;
    b.language = "de"; b.show_fps = true; b.vsync = false; b.master_volume = 10; b.width = 1920;
    Check(rules::Collect(a) == rules::Collect(b), "personal settings are not part of the rules");

    // The guest takes the host's rules for the session and keeps its own personal values.
    Player host;
    host.camera_speed = 150; host.restore_dialogue = false; host.hold_camera_angle = true; host.versus_rounds = 1; host.versus_time = 180;
    host.original_override = true; host.audio_output = 2;
    host.language = "fr"; host.master_volume = 5;
    Player guest = b;
    std::string error, summary;
    Check(rules::Apply(guest, rules::Collect(host), error, summary) && error.empty(), "the guest applies the host's rules");
    Check(guest.camera_speed == 150 && !guest.restore_dialogue && guest.hold_camera_angle && guest.versus_rounds == 1 &&
          guest.versus_time == 180 && guest.original_override && guest.audio_output == 2, "the guest has the host's simulation settings");
    Check(guest.language == "de" && guest.show_fps && !guest.vsync && guest.master_volume == 10 && guest.width == 1920,
          "the guest keeps its own personal settings");
    Check(rules::Collect(guest) == rules::Collect(host), "both sides now have the same rules");
    Check(summary.find("enhancements.camera_speed=150*") != std::string::npos && summary.find("game.versus_rounds=1*") != std::string::npos &&
          summary.find("enhancements.cinematic_bars=0,") != std::string::npos, "the summary lists the rules and marks the replaced ones");
    // The digest the hash chain starts from follows the rules, not the personal settings.
    Check(lockstep::Digest(rules::Collect(host)) == lockstep::Digest(rules::Collect(guest)) &&
          lockstep::Digest(rules::Collect(host)) != lockstep::Digest(rules::Collect(a)), "the rules digest agrees after applying and differs from another set");

    // A broken set changes nothing.
    Player kept = b;
    auto bad = rules::Collect(host);
    bad["enhancements.camera_speed"] = "900";
    Check(!rules::Apply(kept, bad, error, summary) && !error.empty() && summary.empty() && rules::Collect(kept) == rules::Collect(b),
          "a value out of range is refused and nothing is applied");
    bad = rules::Collect(host);
    bad["game.versus_rounds"] = "three";
    Check(!rules::Apply(kept, bad, error, summary) && error.find("game.versus_rounds") != std::string::npos, "a value that is not a number is refused");
    bad = rules::Collect(host);
    bad.erase("game.camera_reverse");
    Check(!rules::Apply(kept, bad, error, summary) && error.find("game.camera_reverse") != std::string::npos, "a missing rule is refused");
    bad = rules::Collect(host);
    bad["something.new"] = "1";
    Check(!rules::Apply(kept, bad, error, summary), "a rule this version does not know is refused");
    Check(rules::Collect(kept) == rules::Collect(b), "a refused set left the settings alone");
    // The rules ride in ACCEPT and arrive as sent.
    lockstep::Accept accept;
    accept.session = 5; accept.delay = 2; accept.rules = rules::Collect(host);
    lockstep::Packet packet;
    const auto bytes = lockstep::EncodeAccept(accept);
    Check(lockstep::Parse(bytes.data(), bytes.size(), 0, packet) && packet.accept.rules == rules::Collect(host),
          "all the rules fit in one ACCEPT and arrive unchanged");
}

int main() {
    Codes();
    Delay();
    CompatKey();
    Rules();
    Mods();
    QuickPlay();
    if (failures) { std::printf("%u check(s) failed\n", failures); return 1; }
    std::printf("netplay_launcher_online_test: ok\n");
    return 0;
}
