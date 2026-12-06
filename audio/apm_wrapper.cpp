/*
 * apm_wrapper.cpp —— webrtc-audio-processing 封装
 *
 * 接入 third_party/webrtc_apm 预编译产物（v2 API）：
 * AudioProcessingBuilder 创建实例，按 VCConfig 开关配置 AEC/NS/AGC，
 * ProcessStream / ProcessReverseStream 处理 10ms 帧。
 * 依赖 webrtc-audio-processing（CMake 必需，缺失 configure 报错）。
 */
#include "audio/apm_wrapper.h"

#include "common/logger.h"

#include "modules/audio_processing/include/audio_processing.h"
#include "api/scoped_refptr.h"

namespace vc {
namespace {
using ApmRef = webrtc::scoped_refptr<webrtc::AudioProcessing>;
} // namespace

ApmWrapper::~ApmWrapper() {
    if (apm_ != nullptr) {
        delete static_cast<ApmRef*>(apm_);
        apm_ = nullptr;
    }
}

int ApmWrapper::Init(int enable_aec, int enable_ns, int enable_agc) {
    if (apm_ != nullptr) {
        return VC_OK; /* 已初始化 */
    }
    auto* ref = new ApmRef(webrtc::AudioProcessingBuilder().Create());
    if (ref->get() == nullptr) {
        VC_LOGE("APM: AudioProcessingBuilder().Create() 失败");
        delete ref;
        return VC_ERR_MEDIA_APM;
    }
    webrtc::AudioProcessing::Config cfg;
    cfg.echo_canceller.enabled = enable_aec != 0;
    cfg.echo_canceller.mobile_mode = false;
    cfg.noise_suppression.enabled = enable_ns != 0;
    cfg.noise_suppression.level =
        webrtc::AudioProcessing::Config::NoiseSuppression::kModerate;
    cfg.gain_controller1.enabled = false;
    /* AGC2：自适应数字增益 + 限幅，替代旧版 gain_controller1 */
    cfg.gain_controller2.enabled = enable_agc != 0;
    cfg.gain_controller2.adaptive_digital.enabled = enable_agc != 0;
    cfg.high_pass_filter.enabled = enable_ns != 0;
    ref->get()->ApplyConfig(cfg);
    apm_ = ref;
    initialized_ = true;
    VC_LOGI("APM initialized (aec=%d ns=%d agc=%d)", enable_aec, enable_ns, enable_agc);
    return VC_OK;
}

int ApmWrapper::ProcessCapture(AudioFrame& frame) {
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    auto* ref = static_cast<ApmRef*>(apm_);
    if (ref == nullptr || ref->get() == nullptr) {
        return VC_ERR_INTERNAL;
    }
    const webrtc::StreamConfig sc(AudioFrame::kSampleRate,
                                  static_cast<size_t>(AudioFrame::kChannels));
    const int rc = ref->get()->ProcessStream(frame.data, sc, sc, frame.data);
    return rc == 0 ? VC_OK : VC_ERR_MEDIA_APM;
}

int ApmWrapper::ProcessRender(const AudioFrame& frame) {
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    auto* ref = static_cast<ApmRef*>(apm_);
    if (ref == nullptr || ref->get() == nullptr) {
        return VC_ERR_INTERNAL;
    }
    const webrtc::StreamConfig sc(AudioFrame::kSampleRate,
                                  static_cast<size_t>(AudioFrame::kChannels));
    /* 反向流仅用于 AEC 参考，输出丢弃 */
    const int rc = ref->get()->ProcessReverseStream(frame.data, sc, sc, nullptr);
    return rc == 0 ? VC_OK : VC_ERR_MEDIA_APM;
}

} // namespace vc
