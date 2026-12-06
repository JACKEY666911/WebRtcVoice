/*
 * start_failure_test.cpp —— 媒体管线启动失败可观测性回归（审计 P1-2/P1-3）
 *
 * 注入一个采集端点打开失败的假设备：
 *   - MediaPipeline::Start 必须返回 VC_ERR_MEDIA_DEVICE_OPEN，不得静默降级；
 *   - 必须通过设备事件回调上报 VC_DEV_UNAVAILABLE，调用方才能解释"为何无声"。
 */
#include "audio/audio_device.h"
#include "audio/media_pipeline.h"
#include "webrtc_voice.h"

#include <cstdio>
#include <memory>
#include <vector>

namespace {

class FailingDevice : public vc::AudioDevice {
public:
    int InitCapture() override { return VC_ERR_MEDIA_DEVICE_OPEN; }
    int InitRender() override { return VC_OK; }
    int StartCapture(vc::AudioCaptureCallback, void*) override { return VC_OK; }
    int StartRender() override { return VC_OK; }
    void PushRenderFrame(const vc::AudioFrame&) override {}
    void Stop() override {}
};

} // namespace

/* 测试不链接平台设备层，提供工厂桩 */
namespace vc {
std::unique_ptr<AudioDevice> CreatePlatformAudioDevice() { return nullptr; }
} // namespace vc

int main() {
    vc::MediaPipeline p;
    p.SetDeviceForTest(std::make_unique<FailingDevice>());

    std::vector<int> events;
    p.SetDeviceEventCallback([&events](int event) { events.push_back(event); });

    VCConfig cfg = {};
    const int rc = p.Start(cfg, nullptr);

    bool saw_unavailable = false;
    for (int e : events) {
        if (e == VC_DEV_UNAVAILABLE) {
            saw_unavailable = true;
        }
    }

    printf("start_failure: rc=%d events=%zu unavailable=%d\n", rc, events.size(),
           saw_unavailable ? 1 : 0);

    if (rc != VC_ERR_MEDIA_DEVICE_OPEN) {
        printf("FAIL: device open failure must be returned (rc=%d)\n", rc);
        return 1;
    }
    if (!saw_unavailable) {
        printf("FAIL: VC_DEV_UNAVAILABLE event not reported\n");
        return 1;
    }
    if (p.device_active()) {
        printf("FAIL: pipeline must not report device active\n");
        return 1;
    }
    printf("start_failure: OK\n");
    return 0;
}
