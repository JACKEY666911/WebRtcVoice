#pragma once

#include "webrtc_voice.h"

#include <cstdint>
#include <memory>

namespace vc {

// 10ms PCM 帧。
// 管线内部固定使用 48k/单声道，但帧结构携带实际采样率与有效采样数，
// 便于设备边界按原生采样率（16k/32k/48k）传递和转换。
struct AudioFrame {
    static constexpr int kSampleRate = 48000; /* 管线内部采样率 */
    static constexpr int kChannels = 1;
    static constexpr int kSamplesPerFrame = kSampleRate / 100; /* 10ms -> 480 采样 */
    static constexpr int kMaxSamplesPerFrame = kSamplesPerFrame;

    int sample_rate_hz = kSampleRate; /* 本帧实际采样率 */
    int samples = kSamplesPerFrame;   /* 本帧有效采样数 */

    int16_t data[kMaxSamplesPerFrame] = {0};
};

// 采集回调：运行在音频线程，禁止阻塞 / 禁止内存分配
using AudioCaptureCallback = void (*)(const AudioFrame& frame, void* ud);

// 设备事件回调：运行在设备线程，实现方须投递到回调线程处理，不得阻塞
// （event 取 VCAudioDeviceEvent，用于热插拔上报）
using AudioDeviceEventCallback = void (*)(int event, void* ud);

// 音频设备层抽象：WASAPI / ALSA 各自实现
class AudioDevice {
public:
    virtual ~AudioDevice() = default;

    virtual int InitCapture() = 0;
    virtual int InitRender() = 0;
    /* 启动采集：设备回调中以 10ms 帧推给 cb（音频线程） */
    virtual int StartCapture(AudioCaptureCallback cb, void* ud) = 0;
    virtual int StartRender() = 0;
    /* 网络线程压入解码后帧，内部经无锁队列交给音频线程播放 */
    virtual void PushRenderFrame(const AudioFrame& frame) = 0;
    virtual void Stop() = 0;

    /* 设备事件（热插拔/丢失），可选实现 */
    virtual void SetEventCallback(AudioDeviceEventCallback cb, void* ud) {
        (void)cb;
        (void)ud;
    }

    /* 热插拔自动恢复：设备丢失后重开对应流并恢复线程，
     * 由 worker/控制线程调用；成功返回 VC_OK 并恢复数据流，默认不支持 */
    virtual int RecoverCapture() { return VC_ERR_NOT_SUPPORTED; }
    virtual int RecoverRender() { return VC_ERR_NOT_SUPPORTED; }
};

// 平台工厂：Windows 返回 WASAPI 实现，Linux 返回 ALSA 实现
std::unique_ptr<AudioDevice> CreatePlatformAudioDevice();

} // namespace vc
