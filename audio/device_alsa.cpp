// Linux 音频设备层（ALSA）
//
//   - snd_pcm 打开采集/播放，48kHz / 单声道 / S16_LE，10ms 周期；
//   - 采集线程以 AudioCaptureCallback 上抛 10ms 帧（无锁、无分配）；
//   - 播放线程消费 PushRenderFrame 的无锁队列，欠载补静音；
//   - 设备错误（拔出/占用）经事件回调上报 VC_DEV_*，
//     udev 热插拔主动监测未实现。
#include "audio/audio_device.h"

#if defined(__linux__)

#include "common/logger.h"
#include "common/spsc_queue.h"

#include <alsa/asoundlib.h>

#include <atomic>
#include <cstring>
#include <thread>

namespace vc {
namespace {

constexpr int kFrames = AudioFrame::kSamplesPerFrame; /* 480 采样 = 10ms */
constexpr int kPeriods = 8;                           /* 缓冲 80ms */

snd_pcm_t* OpenPcm(snd_pcm_stream_t stream) {
    snd_pcm_t* handle = nullptr;
    int err = snd_pcm_open(&handle, "default", stream, 0);
    if (err < 0) {
        VC_LOGE("snd_pcm_open(%s) failed: %s",
                stream == SND_PCM_STREAM_CAPTURE ? "capture" : "playback",
                snd_strerror(err));
        return nullptr;
    }

    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(handle, hw);
    unsigned int rate = AudioFrame::kSampleRate;
    snd_pcm_uframes_t period = kFrames;
    snd_pcm_uframes_t buffer = kFrames * kPeriods;
    bool ok =
        snd_pcm_hw_params_set_access(handle, hw, SND_PCM_ACCESS_RW_INTERLEAVED) == 0 &&
        snd_pcm_hw_params_set_format(handle, hw, SND_PCM_FORMAT_S16_LE) == 0 &&
        snd_pcm_hw_params_set_channels(handle, hw, AudioFrame::kChannels) == 0 &&
        snd_pcm_hw_params_set_rate_near(handle, hw, &rate, nullptr) == 0 &&
        snd_pcm_hw_params_set_period_size_near(handle, hw, &period, nullptr) == 0 &&
        snd_pcm_hw_params_set_buffer_size_near(handle, hw, &buffer) == 0 &&
        snd_pcm_hw_params(handle, hw) == 0;
    if (!ok) {
        VC_LOGE("ALSA hw params rejected");
        snd_pcm_close(handle);
        return nullptr;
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
        return nullptr;
    }
    return handle;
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
        cap_ = OpenPcm(SND_PCM_STREAM_CAPTURE);
        return cap_ != nullptr ? VC_OK : VC_ERR_MEDIA_DEVICE_OPEN;
    }

    int InitRender() override {
        if (play_) {
            return VC_OK;
        }
        play_ = OpenPcm(SND_PCM_STREAM_PLAYBACK);
        return play_ != nullptr ? VC_OK : VC_ERR_MEDIA_DEVICE_OPEN;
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
        cap_dead_.store(false);
        if (InitCapture() != VC_OK) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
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
        play_dead_.store(false);
        if (InitRender() != VC_OK) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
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
        while (running_.load(std::memory_order_relaxed)) {
            snd_pcm_sframes_t r = snd_pcm_readi(cap_, frame.data, kFrames);
            if (r == -EPIPE) {
                snd_pcm_prepare(cap_); /* overrun，恢复 */
                continue;
            }
            if (r < 0) {
                cap_dead_.store(true);
                if (event_cb_) {
                    event_cb_(VC_DEV_CAPTURE_LOST, event_ud_);
                }
                return;
            }
            if (cap_cb_) {
                cap_cb_(frame, cap_ud_);
            }
        }
    }

    void RenderLoop() {
        AudioFrame frame;
        while (running_.load(std::memory_order_relaxed)) {
            if (!render_queue_.TryPop(frame)) {
                std::memset(frame.data, 0, sizeof(frame.data)); /* 欠载补静音 */
            }
            snd_pcm_sframes_t w = snd_pcm_writei(play_, frame.data, kFrames);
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
            /* 部分写入：补齐剩余帧 */
            snd_pcm_sframes_t rest = static_cast<snd_pcm_sframes_t>(kFrames) - w;
            while (rest > 0 && running_.load(std::memory_order_relaxed)) {
                snd_pcm_sframes_t w2 =
                    snd_pcm_writei(play_, frame.data + (kFrames - rest), rest);
                if (w2 <= 0) {
                    break;
                }
                rest -= w2;
            }
        }
    }

    snd_pcm_t* cap_ = nullptr;
    snd_pcm_t* play_ = nullptr;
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
