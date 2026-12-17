#include "netplay/session_gpu.h"

#include <cstdlib>
#include <cstring>
#include <utility>

#include "core/log.h"
#include "netplay/session_clock.h"

namespace openshao::netplay::session_gpu {
namespace {
// Every call is forwarded outside a session. Inside one nothing the title can see depends on the GPU's speed: results
// that would land in guest memory at a host-timed moment are dropped (the null renderer never writes them either),
// and the checks for "is the GPU done" wait for it and then say yes.
class SessionBackend final : public gpu::Backend {
public:
    SessionBackend(std::unique_ptr<gpu::Backend> inner, bool (*session)(), bool readback)
        : inner_(std::move(inner)), session_(session), readback_(readback) {}

    bool Init(uint32_t width, uint32_t height) override { return inner_->Init(width, height); }
    void Clear(const gpu::State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override {
        inner_->Clear(s, count, rects, flags, color, z, stencil);
    }
    void Draw(const gpu::State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        inner_->Draw(s, prim, start, count, indices);
    }
    void Copy(const gpu::Surface& src, const gpu::Surface& dst, uint32_t count, uint32_t src_rects_va,
              uint32_t dst_points_va) override {
        inner_->Copy(src, dst, count, src_rects_va, dst_points_va);
        // CopySurfaceMemory writes guest memory on the render thread: finish it before the title goes on.
        if (session_() && dst.header) inner_->WaitResource(dst.header);
    }
    void Present(const gpu::Surface& front) override { inner_->Present(front); }
    void Sync(uint32_t data_va, uint32_t size) override {
        if (!session_()) {
            inner_->Sync(data_va, size);
            return;
        }
        if (readback_) inner_->Sync(data_va, size);
        else LOG_FIRST(8, "netplay: session dropped a %s of %08X", "read-back", data_va);
    }
    void SyncLate(uint32_t data_va) override {
        if (!session_()) {
            inner_->SyncLate(data_va);
            return;
        }
        // The newest finished copy depends on the GPU's speed: take the one a blocking read-back gives, or none.
        if (readback_) inner_->Sync(data_va, 0);
        else LOG_FIRST(8, "netplay: session dropped a %s of %08X", "NOOVERWRITE lock", data_va);
    }
    bool DeliverLate(uint32_t data_va) override { return inner_->DeliverLate(data_va); }
    void RecordLate(uint32_t data_va) override { inner_->RecordLate(data_va); }
    void Flush() override { inner_->Flush(); }
    void SetGamma(const uint8_t* ramp) override { inner_->SetGamma(ramp); }
    void ClearReport() override {
        if (!session_()) inner_->ClearReport();
    }
    void GetReport(uint32_t report) override {
        if (!session_()) {
            inner_->GetReport(report);
            return;
        }
        LOG_FIRST(4, "netplay: session dropped an occlusion report of %08X", report);
    }
    uint32_t Fence() override { return inner_->Fence(); }
    bool FencePending(uint32_t fence) override {
        if (!session_()) return inner_->FencePending(fence);
        inner_->WaitFence(fence);
        return false;
    }
    void WaitFence(uint32_t fence) override { inner_->WaitFence(fence); }
    bool Busy(uint32_t resource) override {
        if (!session_()) return inner_->Busy(resource);
        inner_->WaitResource(resource);
        return false;
    }
    void WaitResource(uint32_t resource) override { inner_->WaitResource(resource); }
    void WaitGpuFrame(uint64_t frame) override { inner_->WaitGpuFrame(frame); }

private:
    std::unique_ptr<gpu::Backend> inner_;
    bool (*session_)();
    bool readback_;
};
}  // namespace

std::unique_ptr<gpu::Backend> Wrap(std::unique_ptr<gpu::Backend> inner, bool (*session)(), bool readback) {
    return std::make_unique<SessionBackend>(std::move(inner), session, readback);
}

std::unique_ptr<gpu::Backend> Wrap(std::unique_ptr<gpu::Backend> inner) {
    // The same GPU, driver and settings on both peers give the same pixels: a choice for those who know theirs match.
    const char* value = std::getenv("OPENSHAO_NETPLAY_GPU_READBACK");
    const bool readback = value && std::strcmp(value, "1") == 0;
    return Wrap(std::move(inner), &session_clock::ClockActive, readback);
}
}  // namespace openshao::netplay::session_gpu
