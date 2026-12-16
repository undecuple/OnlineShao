#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "netplay/lockstep.h"
#include "netplay/online.h"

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
    Check(online::AutoDelay(0) == 1, "0 ms is 1 frame");
    Check(online::AutoDelay(39) == 1, "39 ms is 1 frame");
    Check(online::AutoDelay(40) == 2, "40 ms is 2 frames");
    Check(online::AutoDelay(79) == 2, "79 ms is 2 frames");
    Check(online::AutoDelay(80) == 3, "80 ms is 3 frames");
    Check(online::AutoDelay(129) == 3, "129 ms is 3 frames");
    Check(online::AutoDelay(130) == 4, "130 ms is 4 frames");
    Check(online::AutoDelay(2000) == 4, "a slow link stays at 4 frames");
    Check(online::AutoDelay(-1) == 2, "an unknown round trip gives the default 2");
    for (int ms = 0; ms < 1000; ++ms) {
        const unsigned d = online::AutoDelay(ms);
        Check(d >= lockstep::kMinDelay && d <= lockstep::kMaxDelay, "the delay is always one the session accepts");
    }
}

static lockstep::Keys Base() {
    return {{"executable_sha256", "exe"}, {"settings_sha256", "cfg"}, {"xbox_cache_fingerprint", "cache"},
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
    removed.erase("settings_sha256");
    Check(online::CompatKey(removed) != key, "the key changes when a value is removed");
    // The protocol version is part of it: the key is not simply the digest of the compared values.
    char plain[32];
    std::snprintf(plain, sizeof(plain), "osh-%016llx", static_cast<unsigned long long>(lockstep::Digest(Base())));
    Check(key != plain, "the protocol version is folded in");
    Check(key.find("exe") == std::string::npos && key.find("cache") == std::string::npos, "no input value appears in the key");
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

int main() {
    Codes();
    Delay();
    CompatKey();
    Mods();
    QuickPlay();
    if (failures) { std::printf("%u check(s) failed\n", failures); return 1; }
    std::printf("netplay_launcher_online_test: ok\n");
    return 0;
}
