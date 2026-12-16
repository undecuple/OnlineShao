#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "netplay/rendezvous.h"
#include "netplay/session.h"

// The launcher's Online page without its drawing: the preferences, the desktop-app link and the matchmaking job.
namespace openshao::launcher::lobby {
struct Prefs {
    std::string server;    // HOST[:PORT]; never empty after LoadPrefs
    unsigned delay = 0;    // 0: auto (netplay::online::AutoDelay), else 1 to 8
};
// The server the page starts with: PSNR_SERVER, else netplay::online::kDefaultServer.
std::string DefaultServer();
// The preferences live in online.toml beside the launcher settings, not in the settings file: that file is hashed and compared
// between the two players (the compatibility key), and the server and the delay may differ between them.
Prefs LoadPrefs();
bool SavePrefs(const Prefs& prefs, std::string& error);

// What the re-psn desktop app's Play passes: PSNR_SERVER, PSNR_TITLE and PSNR_ROOM all set (and valid).
struct DesktopLink {
    bool present = false;
    std::string server;
    uint64_t room = 0;
};
DesktopLink LinkFromEnvironment();

enum class Phase { Idle, Connecting, Searching, Waiting, Ready, Failed, Cancelled };
struct Status {
    Phase phase = Phase::Idle;
    netplay::rendezvous::MatchError error = netplay::rendezvous::MatchError::None;
    std::string detail;
    bool bad_server = false;   // the server text is not HOST[:PORT]
    std::string code;          // a private room's code, once the server gave it
    bool host = false;         // once Ready: this side created the room
    bool connected = false;    // the server accepted the connection
    int ping_ms = -1;          // round trip to the server
    bool relay = false;        // the server offers the relay
};

// One matchmaking attempt on its own thread. The destructor cancels it and waits.
class Job {
public:
    Job(const std::string& server_text, netplay::rendezvous::MatchRequest request, unsigned delay);
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;
    ~Job();
    void Cancel() { cancel_.store(true); }
    Status Get() const;
    // After Ready: moves the match out, for netplay::session::AdoptMatch. False if there is none.
    bool Take(netplay::session::Match& match);
private:
    void Run();
    void Set(const Status& status);
    mutable std::mutex lock_;
    Status status_;
    netplay::session::Match match_;
    netplay::rendezvous::Config config_;
    netplay::rendezvous::MatchRequest request_;
    unsigned delay_ = 0;
    std::atomic<bool> cancel_{false};
    std::thread worker_;
};
}  // namespace openshao::launcher::lobby
