// Linux 音频设备层（ALSA）
//
//   - snd_pcm 打开采集/播放，S16_LE、10ms 周期；
//     采集/播放均优先按设备原生采样率（48k/32k/16k）打开，边界处与 48k 互转；
//     设备仅支持立体声时自动打开 2 声道，并在读写时做单声道<->立体声转换；
//     兜底链：default → plug:default（ALSA 插件重采样）→ plughw:<card>,0；
//     全部失败才明确报错（避免静默变速）；
//   - 采集线程以 AudioCaptureCallback 上抛 10ms 帧（无锁、无分配）；
//   - 播放线程消费 PushRenderFrame 的无锁队列，欠载补静音；
//   - 设备错误（拔出/占用）经事件回调上报 VC_DEV_*，
//     udev 热插拔主动监测未实现。
#include "audio/audio_device.h"

#if defined(__linux__)

#include "audio/pcm_resampler.h"
#include "common/logger.h"
#include "common/spsc_queue.h"

#include <alsa/asoundlib.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

namespace vc {
namespace {

constexpr int kFrames = AudioFrame::kSamplesPerFrame; /* 480 采样 = 10ms */
constexpr int kPeriods = 4;                           /* 缓冲 40ms */

/* 打开一个具体 PCM：先试单声道，再试立体声；采集依次尝试 48k/32k/16k
 * 原生采样率，播放固定 48k。成功返回句柄并写回实际声道数与采样率；
 * 失败返回 nullptr（由调用方汇总日志）。 */
snd_pcm_t* TryOpenPcm(const char* dev, snd_pcm_stream_t stream, int* out_channels,
                      int* out_rate) {
    static const unsigned int kCaptureRates[] = {48000, 32000, 16000};
    static const unsigned int kRenderRates[] = {48000, 32000, 16000};
    const bool capture = (stream == SND_PCM_STREAM_CAPTURE);
    const unsigned int* rates = capture ? kCaptureRates : kRenderRates;
    const int rate_count = 3;
    const unsigned int wanted[2] = {static_cast<unsigned int>(AudioFrame::kChannels), 2};

    for (int ri = 0; ri < rate_count; ++ri) {
        const unsigned int rate = rates[ri];
        for (int ci = 0; ci < 2; ++ci) {
            snd_pcm_t* handle = nullptr;
            if (snd_pcm_open(&handle, dev, stream, 0) < 0) {
                return nullptr; /* 设备名不可用，换声道/采样率没有意义 */
            }

            snd_pcm_hw_params_t* hw = nullptr;
            snd_pcm_hw_params_alloca(&hw);
            snd_pcm_hw_params_any(handle, hw);
            snd_pcm_uframes_t period = rate / 100;
            snd_pcm_uframes_t buffer = period * kPeriods;
            bool ok =
                snd_pcm_hw_params_set_access(handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0 &&
                snd_pcm_hw_params_set_format(handle, hw, SND_PCM_FORMAT_S16_LE) == 0 &&
                snd_pcm_hw_params_set_channels(handle, hw, wanted[ci]) == 0 &&
                /* 严格按候选采样率：不接受设备自行改速率，否则采集/播放会变调 */
                snd_pcm_hw_params_set_rate(handle, hw, rate, 0) == 0 &&
                snd_pcm_hw_params_set_period_size_near(handle, hw, &period, nullptr) == 0 &&
                snd_pcm_hw_params_set_buffer_size_near(handle, hw, &buffer) == 0 &&
                snd_pcm_hw_params(handle, hw) == 0;
            if (ok) {
                unsigned int actual_rate = 0;
                snd_pcm_hw_params_get_rate(hw, &actual_rate, nullptr);
                ok = actual_rate == rate;
            }
            if (!ok) {
                snd_pcm_close(handle);
                continue; /* 当前速率/声道被拒时继续尝试 */
            }

            snd_pcm_sw_params_t* sw = nullptr;
            snd_pcm_sw_params_alloca(&sw);
            snd_pcm_sw_params_current(handle, sw);
            snd_pcm_sw_params_set_start_threshold(handle, sw, period);
            snd_pcm_sw_params_set_avail_min(handle, sw, period);
            snd_pcm_sw_params(handle, sw);

            if (snd_pcm_prepare(handle) < 0) {
                VC_LOGE("ALSA prepare failed");
                snd_pcm_close(handle);
                continue;
            }
            if (out_channels != nullptr) {
                *out_channels = static_cast<int>(wanted[ci]);
            }
            if (out_rate != nullptr) {
                *out_rate = static_cast<int>(rate);
            }
            return handle;
        }
    }
    return nullptr;
}

/* 兜底链：default（原生率或插件）→ plug:default（插件重采样）→ 枚举声卡 plughw:<card>,0 */
snd_pcm_t* OpenPcm(snd_pcm_stream_t stream, int* out_channels, int* out_rate) {
    const char* flow = stream == SND_PCM_STREAM_CAPTURE ? "capture" : "playback";

    if (snd_pcm_t* h = TryOpenPcm("default", stream, out_channels, out_rate)) {
        VC_LOGI("ALSA %s opened: default @%d", flow, out_rate != nullptr ? *out_rate : 0);
        return h;
    }

    VC_LOGW("ALSA %s: default unavailable, trying plug:default", flow);
    if (snd_pcm_t* h = TryOpenPcm("plug:default", stream, out_channels, out_rate)) {
        VC_LOGI("ALSA %s opened: plug:default (plugin resampling)", flow);
        return h;
    }

    int card = -1;
    while (snd_card_next(&card) == 0 && card >= 0) {
        char dev[32];
        std::snprintf(dev, sizeof(dev), "plughw:%d,0", card);
        if (snd_pcm_t* h = TryOpenPcm(dev, stream, out_channels, out_rate)) {
            VC_LOGI("ALSA %s opened: %s (plugin resampling)", flow, dev);
            return h;
        }
    }

    VC_LOGE("ALSA %s: no usable device (tried default, plug:default, plughw:*)", flow);
    return nullptr;
}

} // namespace

namespace {

class AlsaDevice : public AudioDevice {
public:
    AlsaDevice() = default;
    ~AlsaDevice() override { Stop(); }

    void SetEventCallback(AudioDeviceEventCallback cb, void* ud) override {
        event_cb_ = cb;
        event_ud_ = ud;
    }

    int InitCapture() override {
        if (cap_) {
            return VC_OK;
        }
        cap_ = OpenPcm(SND_PCM_STREAM_CAPTURE, &cap_channels_, &cap_rate_);
        if (cap_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_period_frames_ = cap_rate_ / 100;
        if (cap_rate_ != AudioFrame::kSampleRate) {
            const int rc = cap_resampler_.Init(cap_rate_, AudioFrame::kSampleRate);
            if (rc != VC_OK) {
                VC_LOGE("ALSA capture: unsupported native rate %d", cap_rate_);
                snd_pcm_close(cap_);
                cap_ = nullptr;
                return rc;
            }
            cap_resample_ = true;
        } else {
            cap_resample_ = false;
        }
        VC_LOGI("ALSA capture format: %d Hz, %d ch%s", cap_rate_, cap_channels_,
                cap_resample_ ? ", resampling to 48000" : "");
        return VC_OK;
    }

    int InitRender() override {
        if (play_) {
            return VC_OK;
        }
        int play_rate = 0;
        play_ = OpenPcm(SND_PCM_STREAM_PLAYBACK, &play_channels_, &play_rate);
        if (play_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        play_rate_ = play_rate;
        play_period_frames_ = play_rate_ / 100;
        if (play_rate_ != AudioFrame::kSampleRate) {
            const int rc = play_resampler_.Init(AudioFrame::kSampleRate, play_rate_);
            if (rc != VC_OK) {
                VC_LOGE("ALSA render: unsupported native rate %d", play_rate_);
                snd_pcm_close(play_);
                play_ = nullptr;
                return rc;
            }
            play_resample_ = true;
        } else {
            play_resample_ = false;
        }
        VC_LOGI("ALSA render format: %d Hz, %d ch%s", play_rate_, play_channels_,
                play_resample_ ? ", resampling from 48000" : "");
        return VC_OK;
    }

    int StartCapture(AudioCaptureCallback cb, void* ud) override {
        if (cap_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_cb_ = cb;
        cap_ud_ = ud;
        running_.store(true);
        snd_pcm_prepare(cap_);
        cap_thread_ = std::thread([this] { CaptureLoop(); });
        VC_LOGI("ALSA capture started");
        return VC_OK;
    }

    int StartRender() override {
        if (play_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        running_.store(true);
        snd_pcm_prepare(play_);
        play_thread_ = std::thread([this] { RenderLoop(); });
        VC_LOGI("ALSA render started");
        return VC_OK;
    }

    void PushRenderFrame(const AudioFrame& frame) override { render_queue_.TryPush(frame); }

    /* 热插拔恢复：设备丢失后重开对应流并重启线程（worker 线程调用） */
    int RecoverCapture() override {
        if (!cap_dead_.load()) {
            return VC_OK;
        }
        if (cap_thread_.joinable()) {
            cap_thread_.join();
        }
        if (cap_) {
            snd_pcm_close(cap_);
            cap_ = nullptr;
        }
        if (InitCapture() != VC_OK) {
            cap_dead_.store(true); /* 保持待恢复，稍后重试 */
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_dead_.store(false);
        snd_pcm_prepare(cap_);
        cap_thread_ = std::thread([this] { CaptureLoop(); });
        VC_LOGI("ALSA capture recovered");
        return VC_OK;
    }

    int RecoverRender() override {
        if (!play_dead_.load()) {
            return VC_OK;
        }
        if (play_thread_.joinable()) {
            play_thread_.join();
        }
        if (play_) {
            snd_pcm_close(play_);
            play_ = nullptr;
        }
        if (InitRender() != VC_OK) {
            play_dead_.store(true); /* 保持待恢复，稍后重试 */
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        play_dead_.store(false);
        snd_pcm_prepare(play_);
        play_thread_ = std::thread([this] { RenderLoop(); });
        VC_LOGI("ALSA render recovered");
        return VC_OK;
    }

    void Stop() override {
        running_.store(false);
        if (cap_thread_.joinable()) {
            cap_thread_.join();
        }
        if (play_thread_.joinable()) {
            play_thread_.join();
        }
        if (cap_) {
            snd_pcm_close(cap_);
            cap_ = nullptr;
        }
        if (play_) {
            snd_pcm_close(play_);
            play_ = nullptr;
        }
        while (!render_queue_.Empty()) {
            AudioFrame drop;
            render_queue_.TryPop(drop);
        }
    }

private:
    /* 音频线程：无锁、无分配、禁止日志 */
    void CaptureLoop() {
        AudioFrame frame;
        int16_t raw[kFrames];
        int16_t stereo[kFrames * 2];
        const int period = cap_period_frames_;
        while (running_.load(std::memory_order_relaxed)) {
            int16_t* dst = cap_channels_ == 2 ? stereo : raw;
            snd_pcm_sframes_t got = 0;
            while (got < period && running_.load(std::memory_order_relaxed)) {
                snd_pcm_sframes_t r =
                    snd_pcm_readi(cap_, dst + got * cap_channels_, period - got);
                if (r == -EPIPE) {
                    snd_pcm_prepare(cap_); /* overrun，恢复并重读本帧 */
                    got = 0;
                    continue;
                }
                if (r < 0) {
                    cap_dead_.store(true);
                    if (event_cb_) {
                        event_cb_(VC_DEV_CAPTURE_LOST, event_ud_);
                    }
                    return;
                }
                got += r;
            }
            if (cap_channels_ == 2) {
                /* 立体声混为单声道（平均），保持下游统一单声道 */
                for (int i = 0; i < period; ++i) {
                    raw[i] = static_cast<int16_t>(
                        (static_cast<int>(stereo[2 * i]) + stereo[2 * i + 1]) / 2);
                }
            }
            AudioFrame frame;
            frame.sample_rate_hz = AudioFrame::kSampleRate;
            frame.samples = AudioFrame::kSamplesPerFrame;
            if (cap_resample_) {
                cap_resampler_.Process(raw, period, frame.data);
            } else {
                std::memcpy(frame.data, raw, static_cast<size_t>(frame.samples) * sizeof(int16_t));
            }
            if (cap_cb_) {
                cap_cb_(frame, cap_ud_);
            }
        }
    }

    void RenderLoop() {
        AudioFrame frame;
        int16_t pcm[kFrames];
        int16_t stereo[kFrames * 2];
        const int period = play_period_frames_;
        const int ch = play_channels_;
        while (running_.load(std::memory_order_relaxed)) {
            if (!render_queue_.TryPop(frame)) {
                std::memset(frame.data, 0, sizeof(frame.data)); /* 欠载补静音 */
                frame.sample_rate_hz = AudioFrame::kSampleRate;
                frame.samples = AudioFrame::kSamplesPerFrame;
            }
            const int16_t* src = frame.data;
            if (play_resample_) {
                const int in_samples =
                    frame.samples > 0 ? frame.samples : AudioFrame::kSamplesPerFrame;
                play_resampler_.Process(frame.data, in_samples, pcm);
                src = pcm;
            }
            const int16_t* out = src;
            if (ch == 2) {
                /* 单声道复制到左右声道 */
                for (int i = 0; i < period; ++i) {
                    stereo[2 * i] = src[i];
                    stereo[2 * i + 1] = src[i];
                }
                out = stereo;
            }
            snd_pcm_sframes_t total = 0;
            while (total < period && running_.load(std::memory_order_relaxed)) {
                snd_pcm_sframes_t w =
                    snd_pcm_writei(play_, out + total * ch, period - total);
                if (w == -EPIPE) {
                    snd_pcm_prepare(play_); /* underrun，恢复 */
                    continue;
                }
                if (w < 0) {
                    play_dead_.store(true);
                    if (event_cb_) {
                        event_cb_(VC_DEV_RENDER_LOST, event_ud_);
                    }
                    return;
                }
                total += w;
            }
        }
    }

    snd_pcm_t* cap_ = nullptr;
    snd_pcm_t* play_ = nullptr;
    int cap_channels_ = AudioFrame::kChannels;   /* 实际打开的采集声道数 */
    int play_channels_ = AudioFrame::kChannels;  /* 实际打开的播放声道数 */
    int cap_rate_ = AudioFrame::kSampleRate;     /* 实际打开的采集采样率 */
    int cap_period_frames_ = kFrames;            /* 采集 10ms 对应的原生采样数 */
    bool cap_resample_ = false;
    PcmResampler cap_resampler_;
    int play_rate_ = AudioFrame::kSampleRate;    /* 实际打开的播放采样率 */
    int play_period_frames_ = kFrames;           /* 播放 10ms 对应的原生采样数 */
    bool play_resample_ = false;
    PcmResampler play_resampler_;
    std::thread cap_thread_;
    std::thread play_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cap_dead_{false};
    std::atomic<bool> play_dead_{false};

    AudioCaptureCallback cap_cb_ = nullptr;
    void* cap_ud_ = nullptr;
    AudioDeviceEventCallback event_cb_ = nullptr;
    void* event_ud_ = nullptr;

    SpscQueue<AudioFrame> render_queue_{64}; /* 640ms 上限，满则丢 */
};

} // namespace

std::unique_ptr<AudioDevice> CreatePlatformAudioDevice() {
    return std::unique_ptr<AudioDevice>(new AlsaDevice());
}

} // namespace vc

#endif /* __linux__ */
