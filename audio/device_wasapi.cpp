// Windows 音频设备层（WASAPI 共享模式）
//
//   - 共享模式初始化采集/渲染客户端，目标 10ms 帧；
//     采集对 16k/32k 端点按原生采样率打开（头戴耳机常见 16k 单声道），
//     再由采集线程重采样到 48k；48k 端点优先单声道/16-bit，不支持时由
//     Windows 引擎自动重采样；播放对 16k/32k 端点按原生率打开并从 48k 降采样；
//     mix format 为 float32/多声道时做格式转换与下混；
//   - 采集线程以 AudioCaptureCallback 上抛帧（音频线程，无锁、无分配）；
//   - 播放消费 PushRenderFrame 的无锁队列，欠载补静音；
//   - 使用 eCommunications 角色选取通信默认设备；
//     IMMNotificationClient 监听默认设备切换/拔出，标记恢复位后由 worker 线程
//     停止旧线程、重开当前默认端点（恢复与音频线程各自初始化 MTA COM）。
//
// 注意：本文件仅在 Windows 构建；Linux 侧可用 mingw 做语法检查。
#include "audio/audio_device.h"

#if defined(_WIN32)

#include "audio/pcm_resampler.h"
#include "common/logger.h"
#include "common/spsc_queue.h"

#include <windows.h>
#include <initguid.h> /* 实例化 EXTERN_GUID 声明（IID_IMMNotificationClient 等，MSVC 必需） */
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h> /* KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT（MSVC 不随 mmdeviceapi 传递包含） */

#include <atomic>
#include <cstring>
#include <thread>

#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#endif

namespace vc {
namespace {

constexpr int kFrames = AudioFrame::kSamplesPerFrame; /* 480 = 10ms @48k */

inline bool IsFloatFormat(const WAVEFORMATEX* wf) {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* we = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(we->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }
    return false;
}

inline int ChannelsOf(const WAVEFORMATEX* wf) {
    return wf->nChannels > 0 ? wf->nChannels : 1;
}

/* 设备采样格式：WASAPI 共享模式常见 16/24/32-bit PCM 或 32-bit float */
enum class SampleFormat { S16, S24, S32, F32 };

inline SampleFormat SampleFormatOf(const WAVEFORMATEX* wf) {
    if (IsFloatFormat(wf)) {
        return SampleFormat::F32;
    }
    switch (wf->wBitsPerSample) {
    case 24: return SampleFormat::S24;
    case 32: return SampleFormat::S32;
    default: return SampleFormat::S16;
    }
}

inline UINT32 BytesPerSample(const WAVEFORMATEX* wf) {
    return static_cast<UINT32>(wf->wBitsPerSample / 8);
}

inline float ClampUnit(float v) {
    return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
}

/* 从设备格式读取一个采样并归一化到 [-1,1] */
inline float ReadSample(const BYTE* p, SampleFormat fmt) {
    switch (fmt) {
    case SampleFormat::S16:
        return static_cast<float>(*reinterpret_cast<const int16_t*>(p)) / 32768.0f;
    case SampleFormat::S24: {
        /* 小端 3 字节，符号位在 p[2] 最高位：放进 int32 高 24 位后算术右移 */
        const uint32_t u = (static_cast<uint32_t>(p[0]) << 8) |
                           (static_cast<uint32_t>(p[1]) << 16) |
                           (static_cast<uint32_t>(p[2]) << 24);
        return static_cast<float>(static_cast<int32_t>(u) >> 8) / 8388608.0f;
    }
    case SampleFormat::S32:
        return static_cast<float>(*reinterpret_cast<const int32_t*>(p)) / 2147483648.0f;
    case SampleFormat::F32:
        return *reinterpret_cast<const float*>(p);
    }
    return 0.0f;
}

/* 把 [-1,1] 写入设备格式 */
inline void WriteSample(BYTE* p, SampleFormat fmt, float s) {
    s = ClampUnit(s);
    switch (fmt) {
    case SampleFormat::S16:
        *reinterpret_cast<int16_t*>(p) = static_cast<int16_t>(s * 32767.0f);
        break;
    case SampleFormat::S24: {
        const int32_t v = static_cast<int32_t>(s * 8388607.0f);
        p[0] = static_cast<BYTE>(v & 0xFF);
        p[1] = static_cast<BYTE>((v >> 8) & 0xFF);
        p[2] = static_cast<BYTE>((v >> 16) & 0xFF);
        break;
    }
    case SampleFormat::S32:
        *reinterpret_cast<int32_t*>(p) = static_cast<int32_t>(s * 2147483647.0f);
        break;
    case SampleFormat::F32:
        *reinterpret_cast<float*>(p) = s;
        break;
    }
}

/* 10ms int16 单声道帧 -> 设备格式（16/24/32-bit PCM 或 float，单/多声道复制） */
void ConvertFromMono16(const int16_t* src, BYTE* dst, UINT32 frames, const WAVEFORMATEX* wf) {
    const int ch = ChannelsOf(wf);
    const SampleFormat fmt = SampleFormatOf(wf);
    const UINT32 bps = BytesPerSample(wf);
    for (UINT32 i = 0; i < frames; i++) {
        const float s = static_cast<float>(src[i]) / 32768.0f;
        BYTE* frame = dst + static_cast<size_t>(i) * bps * static_cast<size_t>(ch);
        for (int c = 0; c < ch; c++) {
            WriteSample(frame + static_cast<size_t>(c) * bps, fmt, s);
        }
    }
}

} // namespace

namespace {

/* MTA 初始化守卫：设备恢复在 worker 线程、端点对象在音频线程使用，
 * 两个线程都必须自行初始化 COM，不能复用创建枚举器线程的套间状态。 */
struct CoInitGuard {
    CoInitGuard() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~CoInitGuard() {
        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
    }
    HRESULT hr;
};

class WasapiDevice : public AudioDevice, public IMMNotificationClient {
public:
    WasapiDevice() = default;
    ~WasapiDevice() override { Stop(); }

    void SetEventCallback(AudioDeviceEventCallback cb, void* ud) override {
        event_ud_.store(ud, std::memory_order_release);
        event_cb_.store(cb, std::memory_order_release);
    }

    int InitCapture() override {
        const int rc = OpenEndpoint(eCapture, &cap_client_, &cap_client2_, &cap_format_,
                                    &cap_buf_frames_);
        if (rc != VC_OK) {
            return rc;
        }
        cap_rate_ = static_cast<int>(cap_format_->nSamplesPerSec);
        cap_period_frames_ = cap_rate_ / 100;
        if (cap_rate_ != AudioFrame::kSampleRate) {
            const int rc2 = cap_resampler_.Init(cap_rate_, AudioFrame::kSampleRate);
            if (rc2 != VC_OK) {
                VC_LOGE("WASAPI capture: unsupported native rate %d", cap_rate_);
                ReleaseCaptureEndpoint();
                return rc2;
            }
            cap_resample_ = true;
        } else {
            cap_resample_ = false;
        }
        VC_LOGI("WASAPI capture format: %d Hz, %d ch, %u-bit%s", cap_rate_,
                static_cast<int>(cap_format_->nChannels),
                static_cast<unsigned>(cap_format_->wBitsPerSample),
                cap_resample_ ? ", resampling to 48000" : "");
        return VC_OK;
    }

    int InitRender() override {
        const int rc = OpenEndpoint(eRender, &play_client_, &play_client2_, &play_format_,
                                    &play_buf_frames_);
        if (rc != VC_OK) {
            return rc;
        }
        play_rate_ = static_cast<int>(play_format_->nSamplesPerSec);
        play_period_frames_ = play_rate_ / 100;
        if (play_rate_ != AudioFrame::kSampleRate) {
            const int rc2 = play_resampler_.Init(AudioFrame::kSampleRate, play_rate_);
            if (rc2 != VC_OK) {
                VC_LOGE("WASAPI render: unsupported native rate %d", play_rate_);
                ReleaseRenderEndpoint();
                return rc2;
            }
            play_resample_ = true;
        } else {
            play_resample_ = false;
        }
        VC_LOGI("WASAPI render format: %d Hz, %d ch, %u-bit%s", play_rate_,
                static_cast<int>(play_format_->nChannels),
                static_cast<unsigned>(play_format_->wBitsPerSample),
                play_resample_ ? ", resampling from 48000" : "");
        return VC_OK;
    }

    int StartCapture(AudioCaptureCallback cb, void* ud) override {
        if (cap_client2_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_cb_ = cb;
        cap_ud_ = ud;
        if (FAILED(cap_client_->Start())) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_stop_.store(false, std::memory_order_relaxed);
        running_.store(true);
        cap_thread_ = std::thread([this] { CaptureLoop(); });
        VC_LOGI("WASAPI capture started");
        return VC_OK;
    }

    int StartRender() override {
        if (play_client2_ == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        if (FAILED(play_client_->Start())) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        play_stop_.store(false, std::memory_order_relaxed);
        running_.store(true);
        play_thread_ = std::thread([this] { RenderLoop(); });
        VC_LOGI("WASAPI render started");
        return VC_OK;
    }

    void PushRenderFrame(const AudioFrame& frame) override { render_queue_.TryPush(frame); }

    /* 热插拔/默认设备切换恢复：worker 线程调用。
     * 先让旧音频线程退出（cap_stop_），再在当前线程初始化 MTA COM 后重开端点。 */
    int RecoverCapture() override {
        if (!cap_dead_.load()) {
            return VC_OK;
        }
        CoInitGuard co;
        cap_stop_.store(true, std::memory_order_relaxed);
        if (cap_thread_.joinable()) {
            cap_thread_.join();
        }
        cap_stop_.store(false, std::memory_order_relaxed);
        ReleaseCaptureEndpoint();
        if (InitCapture() != VC_OK || FAILED(cap_client_->Start())) {
            cap_dead_.store(true, std::memory_order_relaxed); /* 保持待恢复，稍后重试 */
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        cap_dead_.store(false, std::memory_order_relaxed);
        cap_thread_ = std::thread([this] { CaptureLoop(); });
        VC_LOGI("WASAPI capture recovered");
        return VC_OK;
    }

    int RecoverRender() override {
        if (!play_dead_.load()) {
            return VC_OK;
        }
        CoInitGuard co;
        play_stop_.store(true, std::memory_order_relaxed);
        if (play_thread_.joinable()) {
            play_thread_.join();
        }
        play_stop_.store(false, std::memory_order_relaxed);
        ReleaseRenderEndpoint();
        if (InitRender() != VC_OK || FAILED(play_client_->Start())) {
            play_dead_.store(true, std::memory_order_relaxed); /* 保持待恢复，稍后重试 */
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        play_dead_.store(false, std::memory_order_relaxed);
        play_thread_ = std::thread([this] { RenderLoop(); });
        VC_LOGI("WASAPI render recovered");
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
        ReleaseCaptureEndpoint();
        ReleaseRenderEndpoint();
        if (enumerator_ != nullptr && notify_registered_) {
            enumerator_->UnregisterEndpointNotificationCallback(this);
            notify_registered_ = false;
        }
        ReleaseIf(enumerator_);
        while (!render_queue_.Empty()) {
            AudioFrame drop;
            render_queue_.TryPop(drop);
        }
    }

    /* IMMNotificationClient：热插拔/默认设备变化 */
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** obj) override {
        if (obj == nullptr) {
            return E_POINTER;
        }
        /* MSVC 下用 __uuidof（mmdeviceapi.h 未提供 IID_IMMNotificationClient 的 DEFINE_GUID） */
        if (IsEqualIID(riid, __uuidof(IUnknown)) ||
            IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *obj = static_cast<IMMNotificationClient*>(this);
            return S_OK;
        }
        *obj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                     LPCWSTR) override {
        if (role == eCommunications) {
            /* 只跟随通信默认设备；标记待恢复，worker 线程会停旧流并重开新默认端点 */
            if (flow == eCapture) {
                cap_dead_.store(true, std::memory_order_relaxed);
            } else if (flow == eRender) {
                play_dead_.store(true, std::memory_order_relaxed);
            }
            NotifyEvent(VC_DEV_SWITCHED);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        NotifyEvent(VC_DEV_CAPTURE_LOST);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

private:
    /* 事件回调为控制线程写、设备/COM 线程读，使用原子指针避免数据竞争 */
    void NotifyEvent(int event) {
        auto cb = event_cb_.load(std::memory_order_acquire);
        if (cb != nullptr) {
            cb(event, event_ud_.load(std::memory_order_acquire));
        }
    }

    template <typename T>
    static void ReleaseIf(T*& p) {
        if (p != nullptr) {
            p->Release();
            p = nullptr;
        }
    }

    void ReleaseCaptureEndpoint() {
        if (cap_client2_ != nullptr) {
            static_cast<IAudioCaptureClient*>(cap_client2_)->Release();
            cap_client2_ = nullptr;
        }
        if (cap_client_ != nullptr) {
            cap_client_->Stop();
            cap_client_->Release();
            cap_client_ = nullptr;
        }
        if (cap_format_ != nullptr) {
            CoTaskMemFree(cap_format_);
            cap_format_ = nullptr;
        }
    }

    void ReleaseRenderEndpoint() {
        if (play_client2_ != nullptr) {
            static_cast<IAudioRenderClient*>(play_client2_)->Release();
            play_client2_ = nullptr;
        }
        if (play_client_ != nullptr) {
            play_client_->Stop();
            play_client_->Release();
            play_client_ = nullptr;
        }
        if (play_format_ != nullptr) {
            CoTaskMemFree(play_format_);
            play_format_ = nullptr;
        }
    }

    int OpenEndpoint(EDataFlow flow, IAudioClient** client, void** client2,
                     WAVEFORMATEX** fmt, UINT32* buf_frames) {
        if (*client != nullptr) {
            return VC_OK; /* 已初始化 */
        }
        if (!com_inited_) {
            /* 调用线程可能已是 STA（如 WPF/UI 线程）：此时返回 RPC_E_CHANGED_MODE，
             * 表示 COM 已初始化，复用即可，不能当作设备打开失败。 */
            const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(hrCo) && hrCo != RPC_E_CHANGED_MODE) {
                VC_LOGE("WASAPI CoInitializeEx failed: 0x%08lX",
                        static_cast<unsigned long>(hrCo));
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
            if (hrCo == RPC_E_CHANGED_MODE) {
                VC_LOGW("WASAPI: caller thread already COM-initialized (STA), reuse it");
            }
            com_inited_ = true;
        }
        if (enumerator_ == nullptr) {
            IMMDeviceEnumerator* en = nullptr;
            const HRESULT hrCoCreate =
                CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                 __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en));
            if (FAILED(hrCoCreate)) {
                VC_LOGE("WASAPI CoCreateInstance(MMDeviceEnumerator) failed: 0x%08lX",
                        static_cast<unsigned long>(hrCoCreate));
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
            enumerator_ = en;
            notify_registered_ =
                SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(this));
        }

        IMMDevice* device = nullptr;
        /* 优先通信默认设备；未配置通信角色时回退到控制台默认设备 */
        HRESULT hrDev = enumerator_->GetDefaultAudioEndpoint(flow, eCommunications, &device);
        if (FAILED(hrDev)) {
            VC_LOGW("WASAPI GetDefaultAudioEndpoint(%s, eCommunications) failed: 0x%08lX, "
                    "fallback to eConsole",
                    flow == eCapture ? "capture" : "render",
                    static_cast<unsigned long>(hrDev));
            hrDev = enumerator_->GetDefaultAudioEndpoint(flow, eConsole, &device);
        }
        if (FAILED(hrDev)) {
            VC_LOGE("WASAPI GetDefaultAudioEndpoint(%s, eConsole) failed: 0x%08lX",
                    flow == eCapture ? "capture" : "render",
                    static_cast<unsigned long>(hrDev));
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        IAudioClient* ac = nullptr;
        const HRESULT hrAct = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(&ac));
        device->Release();
        if (FAILED(hrAct) || ac == nullptr) {
            VC_LOGE("WASAPI Activate(IAudioClient, %s) failed: 0x%08lX",
                    flow == eCapture ? "capture" : "render",
                    static_cast<unsigned long>(hrAct));
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        REFERENCE_TIME hns = 0;
        ac->GetDevicePeriod(&hns, nullptr); /* 方法名是 GetDevicePeriod（输出参数才叫 phnsDefaultDevicePeriod） */

        const char* flow_name = flow == eCapture ? "capture" : "render";
        const int cand_ch[2] = {1, 2};
        const DWORD cand_mask[2] = {SPEAKER_FRONT_CENTER,
                                    SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT};

        WAVEFORMATEXTENSIBLE chosen;
        std::memset(&chosen, 0, sizeof(chosen));
        WAVEFORMATEX* use = nullptr;
        bool use_owned = false;
        bool initialized = false;
        HRESULT hr = S_OK;

        /* 构造 16-bit PCM 目标格式；wValidBitsPerSample 与 dwChannelMask 必须有效，
         * 否则部分驱动的 AUTOCONVERTPCM 会以 E_INVALIDARG/UNSUPPORTED 拒绝。 */
        auto build_target = [&](int rate, int channels) {
            std::memset(&chosen, 0, sizeof(chosen));
            chosen.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            chosen.Format.nChannels = static_cast<WORD>(channels);
            chosen.Format.nSamplesPerSec = static_cast<DWORD>(rate);
            chosen.Format.wBitsPerSample = 16;
            chosen.Format.nBlockAlign = static_cast<WORD>(2 * channels);
            chosen.Format.nAvgBytesPerSec = static_cast<DWORD>(rate * 2 * channels);
            chosen.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            chosen.Samples.wValidBitsPerSample = 16;
            chosen.dwChannelMask = (channels == 1) ? cand_mask[0] : cand_mask[1];
            chosen.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        };

        /* 采集：16k/32k 端点（头戴耳机常见 16k 单声道）优先按原生采样率打开，
         * 避免被强制 48k 时驱动拒绝；原生格式同样优先单声道、16-bit。
         * 48k 端点继续走下面的 48k 单声道/立体声路径，避免直接取多声道 mix。 */
        if (flow == eCapture) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(ac->GetMixFormat(&mix)) && mix != nullptr) {
                const int mix_rate = static_cast<int>(mix->nSamplesPerSec);
                if (mix_rate == 32000 || mix_rate == 16000) {
                    for (int ci = 0; ci < 2 && use == nullptr; ++ci) {
                        build_target(mix_rate, cand_ch[ci]);
                        WAVEFORMATEX* closest = nullptr;
                        const HRESULT hrSup =
                            ac->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &chosen.Format,
                                                  &closest);
                        if (hrSup == S_OK) {
                            use = &chosen.Format;
                        }
                        if (closest != nullptr) {
                            CoTaskMemFree(closest);
                        }
                    }
                    if (use == nullptr) {
                        /* 端点只接受自己的 mix format（如 float32 立体声）：
                         * 原样打开，采集线程已有格式转换与下混。 */
                        hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns * 4, 0, mix,
                                            nullptr);
                        if (SUCCEEDED(hr)) {
                            use = mix;
                            use_owned = true;
                            initialized = true;
                        }
                    }
                    if (use != nullptr) {
                        VC_LOGI("WASAPI capture: native %d Hz (%s)", mix_rate,
                                use_owned ? "mix format" : "S16 mono/stereo");
                    }
                }
                if (!use_owned) {
                    CoTaskMemFree(mix);
                }
            }
        }

        /* 播放固定 48k；采集在原生率不可用时也退回 48k：
         * 原生不支持时让 Windows 音频引擎（AUTOCONVERTPCM）自动重采样。 */
        for (int ci = 0; ci < 2 && use == nullptr; ++ci) {
            build_target(AudioFrame::kSampleRate, cand_ch[ci]);
            WAVEFORMATEX* closest = nullptr;
            const HRESULT hrSup =
                ac->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &chosen.Format, &closest);
            if (hrSup == S_OK) {
                use = &chosen.Format;
                if (closest != nullptr) {
                    CoTaskMemFree(closest);
                }
                break;
            }

            const DWORD conv_flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, conv_flags, hns * 4, 0,
                                &chosen.Format, nullptr);
            if (SUCCEEDED(hr)) {
                use = &chosen.Format;
                initialized = true;
                VC_LOGI("WASAPI %s: engine resampling to 48000 (device mix %lu Hz, %d ch)",
                        flow_name,
                        static_cast<unsigned long>(closest != nullptr ? closest->nSamplesPerSec
                                                                      : 0),
                        cand_ch[ci]);
                if (closest != nullptr) {
                    CoTaskMemFree(closest);
                }
                break;
            }
            VC_LOGW("WASAPI %s: autoconvert 48k/%dch failed: 0x%08lX", flow_name, cand_ch[ci],
                    static_cast<unsigned long>(hr));
            if (closest != nullptr) {
                CoTaskMemFree(closest);
            }
        }

        /* 兜底：显式按 32k/16k 打开（部分 16k HFP 端点拒绝 48k 自动转换） */
        if (use == nullptr) {
            const int fallback_rates[2] = {32000, 16000};
            for (int ri = 0; ri < 2 && use == nullptr; ++ri) {
                for (int ci = 0; ci < 2 && use == nullptr; ++ci) {
                    build_target(fallback_rates[ri], cand_ch[ci]);
                    hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns * 4, 0,
                                        &chosen.Format, nullptr);
                    if (SUCCEEDED(hr)) {
                        use = &chosen.Format;
                        initialized = true;
                        VC_LOGI("WASAPI %s: native %d Hz / %d ch", flow_name,
                                fallback_rates[ri], cand_ch[ci]);
                    }
                }
            }
        }

        /* 最终兜底：端点只接受自己的 mix format（如 float32 立体声）时原样打开 */
        if (use == nullptr) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(ac->GetMixFormat(&mix)) && mix != nullptr) {
                const int mix_rate = static_cast<int>(mix->nSamplesPerSec);
                if (mix_rate == 48000 || mix_rate == 32000 || mix_rate == 16000) {
                    hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns * 4, 0, mix,
                                        nullptr);
                    if (SUCCEEDED(hr)) {
                        use = mix;
                        use_owned = true;
                        initialized = true;
                        VC_LOGI("WASAPI %s: native mix format %d Hz", flow_name, mix_rate);
                    }
                }
                if (!use_owned) {
                    CoTaskMemFree(mix);
                }
            }
        }

        if (use == nullptr) {
            ac->Release();
            VC_LOGE("WASAPI %s: no usable format (48k/32k/16k rejected)", flow_name);
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        const int chosen_rate = static_cast<int>(use->nSamplesPerSec);
        const bool rate_ok = (chosen_rate == 48000 || chosen_rate == 32000 ||
                              chosen_rate == 16000);
        if (!rate_ok) {
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            VC_LOGE("WASAPI %s: unsupported endpoint rate %d", flow_name, chosen_rate);
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        /* 仅支持 16/24/32-bit PCM 与 32-bit float；其他格式明确拒绝，避免按错误宽度解读 */
        const bool use_float = IsFloatFormat(use);
        const UINT bits = use->wBitsPerSample;
        if ((use_float && bits != 32) ||
            (!use_float && bits != 16 && bits != 24 && bits != 32)) {
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            VC_LOGE("WASAPI %s: unsupported sample format (%u-bit %s)", flow_name, bits,
                    use_float ? "float" : "pcm");
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        if (!initialized) {
            hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns * 4, 0, use, nullptr);
        }
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            return VC_ERR_MEDIA_DEVICE_LOST;
        }
        if (FAILED(hr)) {
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            VC_LOGE("WASAPI Initialize(%s) failed: 0x%08lX",
                    flow == eCapture ? "capture" : "render",
                    static_cast<unsigned long>(hr));
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        /* 记录实际生效格式（转换用）：深拷贝 */
        const size_t fmt_size =
            sizeof(WAVEFORMATEX) + (use->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                                        ? reinterpret_cast<WAVEFORMATEXTENSIBLE*>(use)
                                              ->Format.cbSize
                                        : use->cbSize);
        auto* saved = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(fmt_size));
        if (saved == nullptr) {
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            return VC_ERR_NO_MEMORY;
        }
        std::memcpy(saved, use, fmt_size);
        if (use_owned) {
            CoTaskMemFree(use);
        }

        void* c2 = nullptr;
        if (flow == eCapture) {
            const HRESULT hrSvc = ac->GetService(__uuidof(IAudioCaptureClient), &c2);
            if (FAILED(hrSvc)) {
                CoTaskMemFree(saved);
                ac->Release();
                VC_LOGE("WASAPI GetService(IAudioCaptureClient) failed: 0x%08lX",
                        static_cast<unsigned long>(hrSvc));
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
        } else {
            const HRESULT hrSvc = ac->GetService(__uuidof(IAudioRenderClient), &c2);
            if (FAILED(hrSvc)) {
                CoTaskMemFree(saved);
                ac->Release();
                VC_LOGE("WASAPI GetService(IAudioRenderClient) failed: 0x%08lX",
                        static_cast<unsigned long>(hrSvc));
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
        }
        if (FAILED(ac->GetBufferSize(buf_frames)) || *buf_frames == 0) {
            CoTaskMemFree(saved);
            ac->Release();
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        *fmt = saved;
        *client = ac;
        *client2 = c2;
        return VC_OK;
    }

    /* 音频线程：无锁、无分配、禁止日志 */
    void CaptureLoop() {
        CoInitGuard co; /* 音频线程自行初始化 MTA COM，不依赖创建端点的线程 */
        auto* cc = static_cast<IAudioCaptureClient*>(cap_client2_);
        if (cc == nullptr || cap_format_ == nullptr) {
            return;
        }
        const WAVEFORMATEX* wf = cap_format_;
        const int ch = ChannelsOf(wf);
        const SampleFormat fmt = SampleFormatOf(wf);
        const UINT32 bytes_per_sample = BytesPerSample(wf);
        const UINT32 bytes_per_frame = bytes_per_sample * static_cast<UINT32>(ch);
        const int native_period = cap_period_frames_;
        int carry = 0;
        int consecutive_fail = 0;

        while (running_.load(std::memory_order_relaxed) &&
               !cap_stop_.load(std::memory_order_relaxed)) {
            Sleep(5);
            UINT32 packets = 0;
            if (FAILED(cc->GetNextPacketSize(&packets))) {
                /* 端点失效（拔出/默认设备切换）：连续失败即判死并上报 */
                if (++consecutive_fail > 20) {
                    cap_dead_.store(true, std::memory_order_relaxed);
                    NotifyEvent(VC_DEV_CAPTURE_LOST);
                    return;
                }
                continue;
            }
            consecutive_fail = 0;
            while (packets > 0 && running_.load(std::memory_order_relaxed) &&
                   !cap_stop_.load(std::memory_order_relaxed)) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(cc->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    break;
                }
                if (frames > 0) {
                    /* SILENT 帧也必须按真实时长补零，否则采集时间轴被压缩 */
                    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                    for (UINT32 i = 0; i < frames; i++) {
                        float acc = 0.0f;
                        if (!silent) {
                            const BYTE* fp = data + static_cast<size_t>(i) * bytes_per_frame;
                            for (int c = 0; c < ch; c++) {
                                acc += ReadSample(
                                    fp + static_cast<size_t>(c) * bytes_per_sample, fmt);
                            }
                            acc /= ch;
                        }
                        raw_buf_[carry++] = static_cast<int16_t>(acc * 32767.0f);
                        if (carry == native_period) {
                            AudioFrame f;
                            f.sample_rate_hz = AudioFrame::kSampleRate;
                            f.samples = AudioFrame::kSamplesPerFrame;
                            if (cap_resample_) {
                                cap_resampler_.Process(raw_buf_, native_period, f.data);
                            } else {
                                std::memcpy(f.data, raw_buf_,
                                            static_cast<size_t>(f.samples) * sizeof(int16_t));
                            }
                            if (cap_cb_) {
                                cap_cb_(f, cap_ud_);
                            }
                            carry = 0;
                        }
                    }
                }
                cc->ReleaseBuffer(frames);
                if (FAILED(cc->GetNextPacketSize(&packets))) {
                    break;
                }
            }
        }
    }

    void RenderLoop() {
        CoInitGuard co; /* 音频线程自行初始化 MTA COM */
        auto* rc = static_cast<IAudioRenderClient*>(play_client2_);
        if (rc == nullptr || play_format_ == nullptr) {
            return;
        }
        const UINT32 buf = play_buf_frames_;
        const int period = play_period_frames_;
        int consecutive_fail = 0;

        while (running_.load(std::memory_order_relaxed) &&
               !play_stop_.load(std::memory_order_relaxed)) {
            Sleep(5);
            UINT32 padding = 0;
            /* GetCurrentPadding 是 IAudioClient 的方法，不在 IAudioRenderClient 上 */
            if (FAILED(play_client_->GetCurrentPadding(&padding))) {
                if (++consecutive_fail > 20) {
                    play_dead_.store(true, std::memory_order_relaxed);
                    NotifyEvent(VC_DEV_RENDER_LOST);
                    return;
                }
                continue;
            }
            consecutive_fail = 0;
            UINT32 available = buf > padding ? buf - padding : 0;
            while (available >= static_cast<UINT32>(period) &&
                   running_.load(std::memory_order_relaxed) &&
                   !play_stop_.load(std::memory_order_relaxed)) {
                AudioFrame f;
                if (!render_queue_.TryPop(f)) {
                    std::memset(f.data, 0, sizeof(f.data)); /* 欠载补静音 */
                    f.sample_rate_hz = AudioFrame::kSampleRate;
                    f.samples = AudioFrame::kSamplesPerFrame;
                }
                BYTE* dst = nullptr;
                if (FAILED(rc->GetBuffer(static_cast<UINT32>(period), &dst))) {
                    break;
                }
                int16_t resampled[kFrames];
                const int16_t* pcm = f.data;
                if (play_resample_) {
                    const int in_samples =
                        f.samples > 0 ? f.samples : AudioFrame::kSamplesPerFrame;
                    play_resampler_.Process(f.data, in_samples, resampled);
                    pcm = resampled;
                }
                ConvertFromMono16(pcm, dst, static_cast<UINT32>(period), play_format_);
                rc->ReleaseBuffer(static_cast<UINT32>(period), 0);
                available -= static_cast<UINT32>(period);
            }
        }
    }

    bool com_inited_ = false;
    IMMDeviceEnumerator* enumerator_ = nullptr;
    bool notify_registered_ = false;

    IAudioClient* cap_client_ = nullptr;
    void* cap_client2_ = nullptr; /* IAudioCaptureClient* */
    WAVEFORMATEX* cap_format_ = nullptr;
    UINT32 cap_buf_frames_ = 0;

    IAudioClient* play_client_ = nullptr;
    void* play_client2_ = nullptr; /* IAudioRenderClient* */
    WAVEFORMATEX* play_format_ = nullptr;
    UINT32 play_buf_frames_ = 0;

    std::thread cap_thread_;
    std::thread play_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> cap_dead_{false};
    std::atomic<bool> play_dead_{false};
    std::atomic<bool> cap_stop_{false};  /* 恢复/切换前要求旧采集线程退出 */
    std::atomic<bool> play_stop_{false}; /* 恢复/切换前要求旧播放线程退出 */

    AudioCaptureCallback cap_cb_ = nullptr;
    void* cap_ud_ = nullptr;
    std::atomic<AudioDeviceEventCallback> event_cb_{nullptr};
    std::atomic<void*> event_ud_{nullptr};

    SpscQueue<AudioFrame> render_queue_{64};

    /* 采集线程残帧缓冲（栈上，无堆分配） */
    int16_t raw_buf_[kFrames] = {0};
    PcmResampler cap_resampler_;
    int cap_rate_ = AudioFrame::kSampleRate;
    int cap_period_frames_ = kFrames;
    bool cap_resample_ = false;

    PcmResampler play_resampler_;
    int play_rate_ = AudioFrame::kSampleRate;
    int play_period_frames_ = kFrames;
    bool play_resample_ = false;
};

} // namespace

std::unique_ptr<AudioDevice> CreatePlatformAudioDevice() {
    return std::unique_ptr<AudioDevice>(new WasapiDevice());
}

} // namespace vc

#endif /* _WIN32 */
