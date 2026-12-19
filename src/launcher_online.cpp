#include <algorithm>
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

Job::Job(const std::string& server_text, rdv::MatchRequest request, unsigned delay, bool unlock_fighters)
    : request_(std::move(request)), delay_(delay), unlock_fighters_(unlock_fighters) {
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
    // Hash game files off the UI thread. The room filter is narrower than the full peer check.
    const auto keys = netplay::session::CompatibilityKeys(unlock_fighters_);
    const bool quick = request_.mode == rdv::MatchMode::Quick;
    request_.compat_key = netplay::online::ServerKeyFor(quick, keys);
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
    {
        std::lock_guard guard(lock_);
        status_.detail = result.detail;
        status_.error = result.error;
        if (!ok) {
            status_.phase = result.error == rdv::MatchError::Cancelled ? Phase::Cancelled : Phase::Failed;
            return;  // `rendezvous` leaves the room and closes on the way out
        }
        status_.host = result.host;
        status_.ping_ms = rendezvous->ServerRttMs();
    }
    bool unchecked = false;
    std::vector<std::string> fields;
    {
        {
            std::lock_guard guard(lock_);
            status_.phase = Phase::Checking;
        }
        rdv::NegotiateHooks check;
        check.measure_delay = result.host && delay_ == 0;
        check.cancelled = [this] { return cancel_.load(); };
        check.differences = [this, quick](const std::vector<std::string>& found) {
            std::lock_guard guard(lock_);
            if (std::find(found.begin(), found.end(), "versus_roster") != found.end()) {
                choice_.store(-1);
                status_.detail = netplay::lockstep::kRosterMismatch;
                return;
            }
            if (quick && !netplay::online::QuickPlayCanAsk(found)) {
                choice_.store(-1);
                status_.error = rdv::MatchError::Incompatible;
                return;
            }
            status_.fields = found;
            status_.words = netplay::lockstep::WordsList(found);
            status_.phase = Phase::Mismatch;
        };
        check.choice = [this] { return choice_.load(); };
        rdv::Negotiation negotiation;
        const bool go = rendezvous->Negotiate(config_, result.host, keys, check, negotiation);
        std::lock_guard guard(lock_);
        if (status_.detail == netplay::lockstep::kRosterMismatch || status_.error == rdv::MatchError::Incompatible) {
            status_.phase = Phase::Failed;
            return;
        }
        status_.detail = negotiation.detail;
        if (!go) {
            using N = rdv::Negotiated;
            switch (negotiation.result) {
            case N::LocalDeclined:
            case N::Cancelled: status_.error = rdv::MatchError::Cancelled; status_.phase = Phase::Cancelled; return;
            case N::PeerDeclined: status_.error = rdv::MatchError::PeerDeclined; break;
            case N::TimedOut: status_.error = rdv::MatchError::NoAnswer; break;
            // A REJECT: another protocol (older builds word it their own way). Mods are off online, so that reason is something else.
            case N::Refused: status_.error = negotiation.detail.rfind("mods are turned off", 0) == 0 ? rdv::MatchError::Other : rdv::MatchError::Protocol; break;
            default: status_.error = rdv::MatchError::Server; break;
            }
            status_.phase = Phase::Failed;
            return;
        }
        unchecked = negotiation.result == rdv::Negotiated::Agreed;
        fields = negotiation.fields;
    }
    std::lock_guard guard(lock_);
    match_.rendezvous = std::move(rendezvous);
    match_.server = config_;
    match_.host = result.host;
    match_.delay = delay_;
    match_.unlock_fighters = unlock_fighters_;
    match_.unchecked = unchecked;
    match_.differences = std::move(fields);
    status_.phase = Phase::Ready;
}

void Job::Agree() {
    choice_.store(1);
    std::lock_guard guard(lock_);
    status_.agreed = true;
}

void Job::Decline() { choice_.store(-1); }
}  // namespace openshao::launcher::lobby
