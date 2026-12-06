/*
 * playout_pacing_test.cpp —— 播放节拍（假设备 + 虚拟时钟）回归测试
 *
 * 审计报告 P0：旧 WorkerLoop 每轮无条件 PumpPlayout，有采集帧时不 sleep，
 * 导致 10ms 内泵入 2~3 帧（200~300 帧/秒），渲染队列迅速填满，
 * 造成约 640ms 固定延迟与 AEC 参考错位。
 *
 * 本测试注入一个假设备：
 *   - 采集线程严格每 10ms 推一帧（模拟 100 帧/秒设备）；
 *   - PushRenderFrame 只计数。
 * 运行 2 秒后断言渲染帧数 ≈ 200。旧实现会得到 ~600，必然失败。
 */
#include "audio/audio_device.h"
#include "audio/media_pipeline.h"
#include "webrtc_voice.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

namespace {

class FakeDevice : public vc::AudioDevice {
public:
    int InitCapture() override { return VC_OK; }
    int InitRender() override { return VC_OK; }

    int StartCapture(vc::AudioCaptureCallback cb, void* ud) override {
        cb_ = cb;
        ud_ = ud;
        running_.store(true);
        capture_ = std::thread([this] {
            using Clock = std::chrono::steady_clock;
            auto next = Clock::now();
            while (running_.load(std::memory_order_relaxed)) {
                vc::AudioFrame f;
                for (int i = 0; i < vc::AudioFrame::kSamplesPerFrame; ++i) {
                    f.data[i] = 1000; /* 常量信号，保证电平非零 */
                }
                cb_(f, ud_);
                next += std::chrono::milliseconds(10);
                std::this_thread::sleep_until(next);
            }
        });
        return VC_OK;
    }

    int StartRender() override { return VC_OK; }

    void PushRenderFrame(const vc::AudioFrame&) override {
        render_frames_.fetch_add(1, std::memory_order_relaxed);
    }

    void Stop() override {
        running_.store(false, std::memory_order_relaxed);
        if (capture_.joinable()) {
            capture_.join();
        }
    }

    int render_frames() const { return render_frames_.load(std::memory_order_relaxed); }

private:
    vc::AudioCaptureCallback cb_ = nullptr;
    void* ud_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<int> render_frames_{0};
    std::thread capture_;
};

} // namespace

/* 测试不链接平台设备层，提供工厂桩 */
namespace vc {
std::unique_ptr<AudioDevice> CreatePlatformAudioDevice() { return nullptr; }
} // namespace vc

int main() {
    vc::MediaPipeline p;
    auto fake = std::make_unique<FakeDevice>();
    FakeDevice* raw = fake.get();
    p.SetDeviceForTest(std::move(fake));

    VCConfig cfg = {};
    cfg.enable_aec = 0;
    const int rc = p.Start(cfg, nullptr); /* 自检模式（transport=nullptr）：不经编解码/网络 */
    if (rc != VC_OK) {
        printf("FAIL: MediaPipeline::Start rc=%d\n", rc);
        return 1;
    }

    std::this_thread::sleep_for(std::chrono::seconds(2));
    const int frames = raw->render_frames();
    p.Stop();

    printf("pacing: 2s rendered %d frames (10ms/帧 => 期望 ~200), capture_level=%d\n",
           frames, p.local_level());
    /* 允许启停边界误差；旧实现（按循环速度泵帧）会到 600 左右 */
    if (frames < 170 || frames > 240) {
        printf("FAIL: playout pacing out of range (expect 170~240)\n");
        return 1;
    }
    if (p.local_level() <= 0) {
        printf("FAIL: capture level not propagated\n");
        return 1;
    }
    printf("pacing: OK\n");
    return 0;
}
