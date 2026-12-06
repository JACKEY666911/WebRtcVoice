// Windows 音频设备层（WASAPI 共享模式）
//
//   - 共享模式初始化采集/渲染客户端，目标 48kHz / 单声道 / 10ms 帧；
//     设备 mix format 为 float32/多声道时做下混与格式转换（不做重采样，
//     非 48kHz 端点直接失败并上报）；
//   - 采集线程以 AudioCaptureCallback 上抛帧（音频线程，无锁、无分配）；
//   - 播放消费 PushRenderFrame 的无锁队列，欠载补静音；
//   - 使用 eCommunications 角色选取通信默认设备；
//     IMMNotificationClient 监听默认设备切换/拔出，标记恢复位后由 worker 线程
//     停止旧线程、重开当前默认端点（恢复与音频线程各自初始化 MTA COM）。
//
// 注意：本文件仅在 Windows 构建；Linux 侧可用 mingw 做语法检查。
#include "audio/audio_device.h"

#if defined(_WIN32)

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

/* 10ms int16 单声道帧 -> 设备格式（float/int16，单/多声道下混复制） */
void ConvertFromMono16(const int16_t* src, BYTE* dst, UINT32 frames, const WAVEFORMATEX* wf) {
    const int ch = ChannelsOf(wf);
    const bool flt = IsFloatFormat(wf);
    for (UINT32 i = 0; i < frames; i++) {
        const float s = static_cast<float>(src[i]) / 32768.0f;
        for (int c = 0; c < ch; c++) {
            const UINT32 idx = i * static_cast<UINT32>(ch) + static_cast<UINT32>(c);
            if (flt) {
                reinterpret_cast<float*>(dst)[idx] = s;
            } else {
                reinterpret_cast<int16_t*>(dst)[idx] = static_cast<int16_t>(s * 32767.0f);
            }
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
        return OpenEndpoint(eCapture, &cap_client_, &cap_client2_, &cap_format_,
                            &cap_buf_frames_);
    }

    int InitRender() override {
        return OpenEndpoint(eRender, &play_client_, &play_client2_, &play_format_,
                            &play_buf_frames_);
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
            if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
            com_inited_ = true;
        }
        if (enumerator_ == nullptr) {
            IMMDeviceEnumerator* en = nullptr;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator),
                                        reinterpret_cast<void**>(&en)))) {
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
            enumerator_ = en;
            notify_registered_ =
                SUCCEEDED(enumerator_->RegisterEndpointNotificationCallback(this));
        }

        IMMDevice* device = nullptr;
        if (FAILED(enumerator_->GetDefaultAudioEndpoint(flow, eCommunications, &device))) {
            VC_LOGE("WASAPI GetDefaultAudioEndpoint(%s, eCommunications) failed",
                    flow == eCapture ? "capture" : "render");
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        IAudioClient* ac = nullptr;
        const HRESULT hrAct = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                               reinterpret_cast<void**>(&ac));
        device->Release();
        if (FAILED(hrAct) || ac == nullptr) {
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        /* 优先尝试 48k/单声道/16bit；不支持则退回设备 mix format（转换处理） */
        WAVEFORMATEXTENSIBLE target;
        std::memset(&target, 0, sizeof(target));
        target.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        target.Format.nChannels = 1;
        target.Format.nSamplesPerSec = AudioFrame::kSampleRate;
        target.Format.wBitsPerSample = 16;
        target.Format.nBlockAlign = 2;
        target.Format.nAvgBytesPerSec = AudioFrame::kSampleRate * 2;
        target.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        target.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

        WAVEFORMATEX* closest = nullptr;
        const HRESULT hrSup =
            ac->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, &target.Format, &closest);
        WAVEFORMATEX* use = nullptr;
        bool use_owned = false;
        if (hrSup == S_OK) {
            use = &target.Format;
        } else if (closest != nullptr) {
            use = closest;
            use_owned = true;
        }
        if (use == nullptr) {
            ac->Release();
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }
        if (use->nSamplesPerSec != AudioFrame::kSampleRate) {
            const DWORD got_rate = use->nSamplesPerSec;
            if (use_owned) {
                CoTaskMemFree(use);
            }
            ac->Release();
            VC_LOGE("WASAPI endpoint rate %lu != 48000", static_cast<unsigned long>(got_rate));
            return VC_ERR_MEDIA_DEVICE_OPEN;
        }

        REFERENCE_TIME hns = 0;
        ac->GetDevicePeriod(&hns, nullptr); /* 方法名是 GetDevicePeriod（输出参数才叫 phnsDefaultDevicePeriod） */
        HRESULT hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hns * 4, 0, use, nullptr);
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
            if (FAILED(ac->GetService(__uuidof(IAudioCaptureClient), &c2))) {
                CoTaskMemFree(saved);
                ac->Release();
                return VC_ERR_MEDIA_DEVICE_OPEN;
            }
        } else {
            if (FAILED(ac->GetService(__uuidof(IAudioRenderClient), &c2))) {
                CoTaskMemFree(saved);
                ac->Release();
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
        const bool flt = IsFloatFormat(wf);
        const UINT32 bytes_per_frame = (wf->wBitsPerSample / 8) * static_cast<UINT32>(ch);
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
                                if (flt) {
                                    acc += reinterpret_cast<const float*>(fp)[c];
                                } else {
                                    acc += static_cast<float>(
                                               reinterpret_cast<const int16_t*>(fp)[c]) /
                                           32768.0f;
                                }
                            }
                            acc /= ch;
                        }
                        frame_buf_[carry++] = static_cast<int16_t>(acc * 32767.0f);
                        if (carry == kFrames) {
                            AudioFrame f;
                            std::memcpy(f.data, frame_buf_, sizeof(f.data));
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
            while (available >= static_cast<UINT32>(kFrames) &&
                   running_.load(std::memory_order_relaxed) &&
                   !play_stop_.load(std::memory_order_relaxed)) {
                AudioFrame f;
                if (!render_queue_.TryPop(f)) {
                    std::memset(f.data, 0, sizeof(f.data)); /* 欠载补静音 */
                }
                BYTE* dst = nullptr;
                if (FAILED(rc->GetBuffer(kFrames, &dst))) {
                    break;
                }
                ConvertFromMono16(f.data, dst, kFrames, play_format_);
                rc->ReleaseBuffer(kFrames, 0);
                available -= static_cast<UINT32>(kFrames);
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
    int16_t frame_buf_[kFrames] = {0};
};

} // namespace

std::unique_ptr<AudioDevice> CreatePlatformAudioDevice() {
    return std::unique_ptr<AudioDevice>(new WasapiDevice());
}

} // namespace vc

#endif /* _WIN32 */
