#include "launcher_online.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <utility>
#include <toml++/toml.hpp>
#include "launcher_settings.h"
#include "netplay/online.h"
#include "runtime_paths.h"

namespace openshao::launcher::lobby {
namespace rdv = netplay::rendezvous;
namespace {
std::filesystem::path PrefsFile() { return paths::Config().parent_path() / "online.toml"; }
}

std::string DefaultServer() {
    const char* env = std::getenv("PSNR_SERVER");
    return env && *env ? env : netplay::online::kDefaultServer;
}

Prefs LoadPrefs() {
    Prefs prefs;
    prefs.server = DefaultServer();
    try {
        std::ifstream file(PrefsFile(), std::ios::binary);
        if (!file) return prefs;
        const auto table = toml::parse(file);
        const auto server = table["server"].value_or(std::string{});
        if (!server.empty() && server.size() <= 200) prefs.server = server;
        const auto delay = table["delay"].value_or(0);
        if (delay >= 0 && delay <= 8) prefs.delay = unsigned(delay);
    } catch (const std::exception&) {}  // a damaged file means the defaults
    return prefs;
}

bool SavePrefs(const Prefs& prefs, std::string& error) {
    toml::table table;
    table.insert_or_assign("server", prefs.server);
    table.insert_or_assign("delay", int(prefs.delay));
    return Write(PrefsFile(), table, error);
}

DesktopLink LinkFromEnvironment() {
    DesktopLink link;
    const char* server = std::getenv("PSNR_SERVER");
    const char* title = std::getenv("PSNR_TITLE");
    const char* room = std::getenv("PSNR_ROOM");
    if (!server || !*server || !title || !*title || !room || !*room) return link;
    uint64_t number = 0;
    if (rdv::ParseRoom(room, number) != 1 || !number) return link;  // room IDs are 64-bit; psnr_room_parse stops at 32
    link.present = true;
    link.server = server;
    link.room = number;
    return link;
}

Job::Job(const std::string& server_text, rdv::MatchRequest request, unsigned delay) : request_(std::move(request)), delay_(delay) {
    std::string error;
    if (!rdv::ResolveServer(server_text, config_, error)) {
        status_.phase = Phase::Failed;
        status_.bad_server = true;
        status_.error = rdv::MatchError::Other;
        status_.detail = error;
        return;
    }
    status_.phase = Phase::Connecting;
    worker_ = std::thread([this] { Run(); });
}

Job::~Job() {
    cancel_.store(true);
    if (worker_.joinable()) worker_.join();
}

Status Job::Get() const {
    std::lock_guard guard(lock_);
    return status_;
}

void Job::Set(const Status& status) {
    std::lock_guard guard(lock_);
    status_ = status;
}

bool Job::Take(netplay::session::Match& match) {
    std::lock_guard guard(lock_);
    if (status_.phase != Phase::Ready || !match_.rendezvous) return false;
    match = std::move(match_);
    return true;
}

void Job::Run() {
    // The key is a hash of this build, its settings and its cache with mods off: it hashes the executable, so it is made here
    // and not on the interface thread.
    request_.compat_key = netplay::online::CompatKey(netplay::session::CompatibilityKeys());
    rdv::MatchHooks hooks;
    hooks.cancelled = [this] { return cancel_.load(); };
    hooks.phase = [this](rdv::MatchPhase phase) {
        std::lock_guard guard(lock_);
        status_.phase = phase == rdv::MatchPhase::Connecting ? Phase::Connecting : phase == rdv::MatchPhase::Searching ? Phase::Searching : Phase::Waiting;
    };
    hooks.hosting = [this](const std::string& code) {
        std::lock_guard guard(lock_);
        status_.code = code;
    };
    hooks.link = [this](int ping, bool relay) {
        std::lock_guard guard(lock_);
        status_.connected = true;
        status_.ping_ms = ping;
        status_.relay = relay;
    };
    auto rendezvous = std::make_unique<rdv::Rendezvous>();
    rdv::MatchResult result;
    const bool ok = rendezvous->Match(config_, request_, hooks, result);
    std::lock_guard guard(lock_);
    status_.detail = result.detail;
    status_.error = result.error;
    if (!ok) {
        status_.phase = result.error == rdv::MatchError::Cancelled ? Phase::Cancelled : Phase::Failed;
        return;  // `rendezvous` leaves the room and closes on the way out
    }
    status_.host = result.host;
    status_.ping_ms = rendezvous->ServerRttMs();
    match_.rendezvous = std::move(rendezvous);
    match_.server = config_;
    match_.host = result.host;
    match_.delay = delay_;
    status_.phase = Phase::Ready;
}
}  // namespace openshao::launcher::lobby
