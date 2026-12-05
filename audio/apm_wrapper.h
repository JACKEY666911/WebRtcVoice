#pragma once

#include "audio/audio_device.h"

namespace vc {

// APM 封装：AEC / NS / AGC。
// 依赖 webrtc-audio-processing 预编译产物（CMake 必需，缺失 configure 报错）。
class ApmWrapper {
public:
    ApmWrapper() = default;
    ~ApmWrapper();

    ApmWrapper(const ApmWrapper&) = delete;
    ApmWrapper& operator=(const ApmWrapper&) = delete;

    int Init(int enable_aec, int enable_ns, int enable_agc);
    /* 发送方向：处理 10ms 采集帧（原地） */
    int ProcessCapture(AudioFrame& frame);
    /* 远端参考信号（AEC 用） */
    int ProcessRender(const AudioFrame& frame);

private:
    bool initialized_ = false;
    void* apm_ = nullptr; /* webrtc::AudioProcessing* */
};

} // namespace vc
