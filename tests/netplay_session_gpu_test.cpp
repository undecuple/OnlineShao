// The session GPU wrapper: forwarding outside a session, fixed points inside one, and the loading gate.
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "netplay/session_gpu.h"

namespace {
using openshao::netplay::session_gpu::LoadGateHolds;
using openshao::netplay::session_gpu::Wrap;

bool in_session = false;
bool Session() { return in_session; }

void Require(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

// Records every call as "name:args".
struct Fake final : gpu::Backend {
    std::vector<std::string>* calls;
    bool busy_answer = true, fence_answer = true, late_answer = true;
    explicit Fake(std::vector<std::string>* c) : calls(c) {}
    void Log(const std::string& s) { calls->push_back(s); }
    bool Init(uint32_t w, uint32_t h) override {
        Log("Init:" + std::to_string(w) + "," + std::to_string(h));
        return true;
    }
    void Clear(const gpu::State&, uint32_t count, const uint8_t*, uint32_t flags, uint32_t, float, uint32_t) override {
        Log("Clear:" + std::to_string(count) + "," + std::to_string(flags));
    }
    void Draw(const gpu::State&, uint32_t prim, uint32_t start, uint32_t count, const uint8_t*) override {
        Log("Draw:" + std::to_string(prim) + "," + std::to_string(start) + "," + std::to_string(count));
    }
    void Copy(const gpu::Surface& src, const gpu::Surface& dst, uint32_t count, uint32_t, uint32_t) override {
        Log("Copy:" + std::to_string(src.header) + "," + std::to_string(dst.header) + "," + std::to_string(count));
    }
    void Present(const gpu::Surface& front) override { Log("Present:" + std::to_string(front.header)); }
    void Sync(uint32_t data, uint32_t size) override { Log("Sync:" + std::to_string(data) + "," + std::to_string(size)); }
    void SyncLate(uint32_t data) override { Log("SyncLate:" + std::to_string(data)); }
    bool DeliverLate(uint32_t data) override {
        Log("DeliverLate:" + std::to_string(data));
        return late_answer;
    }
    void RecordLate(uint32_t data) override { Log("RecordLate:" + std::to_string(data)); }
    void Flush() override { Log("Flush"); }
    void SetGamma(const uint8_t*) override { Log("SetGamma"); }
    void ClearReport() override { Log("ClearReport"); }
    void GetReport(uint32_t r) override { Log("GetReport:" + std::to_string(r)); }
    uint32_t Fence() override {
        Log("Fence");
        return 77;
    }
    bool FencePending(uint32_t f) override {
        Log("FencePending:" + std::to_string(f));
        return fence_answer;
    }
    void WaitFence(uint32_t f) override { Log("WaitFence:" + std::to_string(f)); }
    bool Busy(uint32_t r) override {
        Log("Busy:" + std::to_string(r));
        return busy_answer;
    }
    void WaitResource(uint32_t r) override { Log("WaitResource:" + std::to_string(r)); }
    void WaitGpuFrame(uint64_t n) override { Log("WaitGpuFrame:" + std::to_string(n)); }
};

struct Rig {
    std::vector<std::string> calls;
    Fake* fake;
    std::unique_ptr<gpu::Backend> wrapped;
    explicit Rig(bool readback) {
        auto inner = std::make_unique<Fake>(&calls);
        fake = inner.get();
        wrapped = Wrap(std::move(inner), &Session, readback);
    }
};

using Calls = std::vector<std::string>;

void OutsideForwardsEverything() {
    in_session = false;
    Rig r(false);
    gpu::State state;
    gpu::Surface src, dst, front;
    src.header = 1;
    dst.header = 2;
    front.header = 3;
    r.wrapped->Init(640, 480);
    r.wrapped->Clear(state, 2, nullptr, 0xF0, 0, 1.0f, 0);
    r.wrapped->Draw(state, 5, 6, 7, nullptr);
    r.wrapped->Copy(src, dst, 4, 0, 0);
    r.wrapped->Present(front);
    r.wrapped->Sync(100, 200);
    r.wrapped->SyncLate(300);
    Require(r.wrapped->DeliverLate(400), "DeliverLate must return the fake's answer");
    r.wrapped->RecordLate(500);
    r.wrapped->Flush();
    r.wrapped->SetGamma(nullptr);
    r.wrapped->ClearReport();
    r.wrapped->GetReport(600);
    Require(r.wrapped->Fence() == 77, "Fence must come from the inner backend");
    Require(r.wrapped->FencePending(8), "FencePending must return the fake's answer");
    r.wrapped->WaitFence(9);
    Require(r.wrapped->Busy(10), "Busy must return the fake's answer");
    r.wrapped->WaitResource(11);
    r.wrapped->WaitGpuFrame(12);
    const Calls expected{"Init:640,480", "Clear:2,240", "Draw:5,6,7", "Copy:1,2,4", "Present:3", "Sync:100,200",
                         "SyncLate:300", "DeliverLate:400", "RecordLate:500", "Flush", "SetGamma", "ClearReport",
                         "GetReport:600", "Fence", "FencePending:8", "WaitFence:9", "Busy:10", "WaitResource:11",
                         "WaitGpuFrame:12"};
    Require(r.calls == expected, "outside a session every call must be forwarded once with its arguments");
    r.fake->busy_answer = false;
    r.fake->fence_answer = false;
    Require(!r.wrapped->Busy(1) && !r.wrapped->FencePending(1), "a false answer must also pass through");
}

void SessionDropsReadBacks() {
    in_session = true;
    Rig r(false);
    r.wrapped->Sync(100, 200);
    r.wrapped->SyncLate(300);
    Require(r.calls.empty(), "without read-back a session's Sync and SyncLate must reach nothing");
    in_session = false;
}

void SessionReadBackUsesSync() {
    in_session = true;
    Rig r(true);
    r.wrapped->SyncLate(300);
    r.wrapped->Sync(100, 200);
    const Calls expected{"Sync:300,0", "Sync:100,200"};
    Require(r.calls == expected, "with read-back SyncLate must become Sync and nothing else must run");
    in_session = false;
}

void SessionCopyWaits() {
    in_session = true;
    Rig r(false);
    gpu::Surface src, dst;
    src.header = 1;
    dst.header = 2;
    r.wrapped->Copy(src, dst, 3, 0, 0);
    dst.header = 0;
    r.wrapped->Copy(src, dst, 3, 0, 0);
    const Calls expected{"Copy:1,2,3", "WaitResource:2", "Copy:1,0,3"};
    Require(r.calls == expected, "a session's Copy must be followed by a wait on its destination, none without a header");
    in_session = false;
}

void SessionDropsReports() {
    in_session = true;
    Rig r(false);
    r.wrapped->ClearReport();
    r.wrapped->GetReport(600);
    Require(r.calls.empty(), "a session must leave occlusion reports pending");
    in_session = false;
}

void SessionWaitsThenAnswersDone() {
    in_session = true;
    Rig r(false);
    r.fake->busy_answer = true;
    r.fake->fence_answer = true;
    Require(!r.wrapped->Busy(10), "a session's Busy must say not busy");
    Require(!r.wrapped->FencePending(8), "a session's FencePending must say done");
    const Calls expected{"WaitResource:10", "WaitFence:8"};
    Require(r.calls == expected, "a session's Busy and FencePending must wait first and ask nothing");
    in_session = false;
}

void LoadGate() {
    Require(!LoadGateHolds(false, false), "no session, nothing pending: no hold");
    Require(LoadGateHolds(false, true), "no session, pending: hold");
    Require(!LoadGateHolds(true, true), "a session never holds");
    Require(!LoadGateHolds(true, false), "a session, nothing pending: no hold");
}
}  // namespace

int main() {
    try {
        OutsideForwardsEverything();
        SessionDropsReadBacks();
        SessionReadBackUsesSync();
        SessionCopyWaits();
        SessionDropsReports();
        SessionWaitsThenAnswersDone();
        LoadGate();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "netplay_session_gpu_test: %s\n", e.what());
        return 1;
    }
    return 0;
}
