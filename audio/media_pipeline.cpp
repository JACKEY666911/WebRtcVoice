/*
 * media_pipeline.cpp —— 媒体链路实现
 *
 * 发送：采集 -> APM -> Opus(20ms) -> RTP(RFC 7587) -> transport
 * 接收：transport -> RTP 解包 -> Opus 解码 -> 抖动缓冲 -> 音量 -> 播放
 * 线程纪律：采集回调无锁/无分配/无日志；编解码在 worker 线程。
 */
#include "audio/media_pipeline.h"

#include "common/logger.h"
#include "transport/rtc_transport.h"

#include <chrono>
#include <cstring>
#include <random>

#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>
#endif

namespace vc {
namespace {

/* int16 帧 RMS -> 0-9 电平 */
int LevelOf(const int16_t* pcm, int samples) {
    int64_t acc = 0;
    for (int i = 0; i < samples; i++) {
        const int32_t s = pcm[i]; /* 提升到有符号 64 位累加，避免依赖无符号回绕 */
        acc += static_cast<int64_t>(s) * s;
    }
    const double rms = std::sqrt(static_cast<double>(acc) / samples);
    /* 阈值表：约 -54dBFS 起算，每档 ~6dB */
    static const double kTh[] = {64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384};
    int lv = 0;
    for (int i = 0; i < 9; i++) {
        if (rms >= kTh[i]) {
            lv = i + 1;
        }
    }
    return lv;
}

} // namespace

MediaPipeline::MediaPipeline() {
    std::random_device rd;
    ssrc_ = (static_cast<uint32_t>(rd()) << 16) ^ rd();
    seq_ = static_cast<uint16_t>(rd());
    timestamp_ = rd();
}

MediaPipeline::~MediaPipeline() { Stop(); }

int MediaPipeline::Start(const VCConfig& cfg, RtcTransport* transport) {
    if (running_.load()) {
        return VC_OK; /* 已启动 */
    }
    transport_ = transport;

    int rc = encoder_.Init(AudioFrame::kSampleRate, AudioFrame::kChannels, 24000);
    if (rc != VC_OK) {
        VC_LOGE("media pipeline: opus encoder init failed rc=%d", rc);
        return rc;
    }
    rc = decoder_.Init(AudioFrame::kSampleRate, AudioFrame::kChannels);
    if (rc != VC_OK) {
        VC_LOGE("media pipeline: opus decoder init failed rc=%d", rc);
        return rc;
    }
    /* 自检（无 transport）强制关 AEC：AEC 会把扬声器播放声从采集信号里消除 */
    rc = apm_.Init(transport_ == nullptr ? 0 : cfg.enable_aec, cfg.enable_ns,
                   cfg.enable_agc);
    if (rc != VC_OK) {
        VC_LOGE("media pipeline: APM init failed rc=%d", rc);
        return rc;
    }

    if (!device_) {
        device_ = CreatePlatformAudioDevice(); /* 测试可预注入假设备 */
    }
    if (device_) {
        device_->SetEventCallback(
            [](int event, void* ud) {
                auto* self = static_cast<MediaPipeline*>(ud);
                /* 设备丢失/默认设备切换 -> 标记待恢复（worker 线程重试），再上抛事件 */
                if (event == VC_DEV_CAPTURE_LOST) {
                    self->recover_pending_.fetch_or(1, std::memory_order_relaxed);
                } else if (event == VC_DEV_RENDER_LOST) {
                    self->recover_pending_.fetch_or(2, std::memory_order_relaxed);
                } else if (event == VC_DEV_SWITCHED) {
                    self->recover_pending_.fetch_or(3, std::memory_order_relaxed);
                }
                if (self->device_event_cb_) {
                    self->device_event_cb_(event);
                }
            },
            this);
        const int cap = device_->InitCapture();
        const int ren = device_->InitRender();
        if (cap == VC_OK && ren == VC_OK &&
            device_->StartCapture(
                [](const AudioFrame& f, void* ud) {
                    static_cast<MediaPipeline*>(ud)->capture_queue_.TryPush(f);
                },
                this) == VC_OK &&
            device_->StartRender() == VC_OK) {
            device_active_ = true;
            VC_LOGI("media pipeline: audio device started");
        } else {
            VC_LOGE("media pipeline: audio device unavailable");
            device_->Stop();
            device_active_ = false;
        }
    }

    /* 音频设备是通话与自检的硬前提：打开失败一律失败，禁止静默降级为无媒体 */
    if (!device_active_) {
        if (device_event_cb_) {
            device_event_cb_(VC_DEV_UNAVAILABLE); /* 失败必须可观测 */
        }
        if (device_) {
            device_->Stop();
            device_.reset();
        }
        return VC_ERR_MEDIA_DEVICE_OPEN;
    }

    running_.store(true);
    worker_ = std::thread([this] { WorkerLoop(); });
    VC_LOGI("media pipeline started (ssrc=%u)", ssrc_);
    return VC_OK;
}

void MediaPipeline::Stop() {
    if (worker_.joinable()) {
        running_.store(false);
        worker_.join();
    }
    if (device_) {
        device_->Stop();
        device_.reset();
    }
    device_active_ = false;
    transport_ = nullptr;
    while (!capture_queue_.Empty()) {
        AudioFrame drop;
        capture_queue_.TryPop(drop);
    }
    while (!rx_queue_.Empty()) {
        RxPacket drop;
        rx_queue_.TryPop(drop);
    }
    AudioFrame drop;
    while (jitter_.Pop(drop)) {
    }
    while (selftest_queue_.TryPop(drop)) {
    }
}

void MediaPipeline::WorkerLoop() {
    using Clock = std::chrono::steady_clock;
    constexpr auto kPlayoutInterval = std::chrono::milliseconds(10);
#if defined(_WIN32)
    /* Windows 默认定时器精度约 15.6ms：1~2ms 的 sleep_for 实际会睡 15ms，
     * 泵帧会跌破 100 帧/秒（实测 2s 仅 130 帧）。音频线程需要 1ms 精度。 */
    timeBeginPeriod(1);
#endif
    /* 播放节拍必须跟随单调时钟：设备按 100 帧/秒消费，泵帧也必须同速。
     * 若按循环速度泵帧（有采集帧时不 sleep），会以 2~3 倍速灌入渲染队列，
     * 造成 ~640ms 固定延迟、丢帧，并使 AEC 参考信号错位。 */
    auto next_playout = Clock::now();

    while (running_.load(std::memory_order_relaxed)) {
        /* 发送方向：采集帧 -> APM -> 电平 -> 攒 20ms -> 编码 -> RTP -> 发送 */
        AudioFrame f;
        while (capture_queue_.TryPop(f)) {
            if (apm_.ProcessCapture(f) != VC_OK &&
                (++apm_capture_fail_ == 1 || apm_capture_fail_ % 500 == 0)) {
                VC_LOGW("APM capture processing failed (%u times)", apm_capture_fail_);
            }
            local_level_.store(LevelOf(f.data, f.samples), std::memory_order_relaxed);
            if (transport_ == nullptr) {
                /* 本地自检：采集帧直接进播放队列，不经编码/网络 */
                selftest_queue_.TryPush(f);
                continue;
            }
            if (mute_.load(std::memory_order_relaxed)) {
                continue; /* 静音：不编码不发送 */
            }
            pair_[pair_count_++] = f;
            if (pair_count_ == 2) {
                SendFramePair(nullptr); /* 内部使用 pair_ */
                pair_count_ = 0;
            }
        }

        /* 接收方向：rx 包队列 -> 解码 -> 抖动缓冲 -> 音量 -> 设备播放 */
        DrainRx();

        const auto now = Clock::now();
        if (now >= next_playout) {
            PumpPlayout();
            next_playout += kPlayoutInterval;
            /* 线程被长时间挂起（如系统休眠）后重新对齐，避免一次性补泵多帧 */
            if (now - next_playout > std::chrono::milliseconds(100)) {
                next_playout = now + kPlayoutInterval;
            }
        }
        TryRecoverDevices();

        /* 节流：睡到下次泵帧，但每次最多 2ms，兼顾采集帧及时处理与 CPU 占用 */
        auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           next_playout - Clock::now())
                           .count();
        if (wait_ms > 2) {
            wait_ms = 2;
        }
        if (wait_ms < 1) {
            wait_ms = 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
#if defined(_WIN32)
    timeEndPeriod(1);
#endif
}

void MediaPipeline::SendFramePair(const int16_t* /*unused*/) {
    if (transport_ == nullptr) {
        return;
    }
    const int n0 = pair_[0].samples;
    const int n1 = pair_[1].samples;
    const int pcm_samples = n0 + n1;
    int16_t pcm20[AudioFrame::kMaxSamplesPerFrame * 2];
    std::memcpy(pcm20, pair_[0].data, static_cast<size_t>(n0) * sizeof(int16_t));
    std::memcpy(pcm20 + n0, pair_[1].data, static_cast<size_t>(n1) * sizeof(int16_t));

    uint8_t opus[1275];
    const uint32_t ts = timestamp_;
    /* RTP 时间戳按 48k 时钟推进（20ms = 960），与内部 PCM 采样率无关；
     * 编码/发送失败也不能停，否则后续包与真实播放时间错位 */
    timestamp_ += RtpPacket::kClockRate / 50;
    const int n = encoder_.Encode(pcm20, pcm_samples, opus, sizeof(opus));
    if (n <= 0) {
        return; /* 无 opus 或编码失败 */
    }
    const int total = rtp_.Pack(rtp_buf_, sizeof(rtp_buf_), opus, static_cast<size_t>(n), seq_++, ts,
                                ssrc_, false);
    if (total > 0) {
        transport_->SendRtpPacket(rtp_buf_, static_cast<size_t>(total));
    }
}

void MediaPipeline::OnRtpPacket(const uint8_t* data, std::size_t len) {
    /* libdatachannel 线程：仅解 RTP 头 + 拷贝 payload 入队，解码在 worker 串行 */
    uint16_t seq = 0;
    uint32_t ts = 0;
    uint32_t ssrc = 0;
    bool marker = false;
    size_t plen = 0;
    const uint8_t* payload = rtp_.Unpack(data, len, &seq, &ts, &ssrc, &marker, &plen);
    if (payload == nullptr || plen == 0 || plen > RxPacket::kCap) {
        return;
    }
    RxPacket pkt;
    std::memcpy(pkt.data, payload, plen);
    pkt.len = static_cast<uint16_t>(plen);
    pkt.seq = seq;
    rx_queue_.TryPush(pkt); /* 满则丢，抖动缓冲兜底 */
}

void MediaPipeline::DrainRx() {
    /* worker 线程：解码器唯一使用者（Decode 与 DecodePlc 同线程，Opus 非线程安全） */
    RxPacket pkt;
    while (rx_queue_.TryPop(pkt)) {
        int16_t pcm[AudioFrame::kSamplesPerFrame * 2];
        const int n = decoder_.Decode(pkt.data, static_cast<int>(pkt.len), pcm,
                                      static_cast<int>(sizeof(pcm) / sizeof(pcm[0])));
        if (n <= 0) {
            continue;
        }
        int off = 0;
        int frame_index = 0;
        while (off < n) {
            AudioFrame f;
            const int cnt = (n - off) >= AudioFrame::kSamplesPerFrame
                                ? AudioFrame::kSamplesPerFrame
                                : (n - off);
            std::memcpy(f.data, pcm + off, static_cast<size_t>(cnt) * sizeof(int16_t));
            if (cnt < AudioFrame::kSamplesPerFrame) {
                std::memset(f.data + cnt, 0,
                            (AudioFrame::kSamplesPerFrame - cnt) * sizeof(int16_t));
            }
            f.sample_rate_hz = AudioFrame::kSampleRate;
            f.samples = AudioFrame::kSamplesPerFrame;
            jitter_.Push(pkt.seq, frame_index++, f); /* 按 RTP 序号重排 */
            off += AudioFrame::kSamplesPerFrame;
        }
    }
}

void MediaPipeline::PumpPlayout() {
    if (!device_active_ || device_ == nullptr) {
        return;
    }
    AudioFrame f;
    bool got;
    if (transport_ == nullptr) {
        /* 本地自检：无数据时直接静音，不做 PLC（避免把上一帧残响拉长） */
        got = selftest_queue_.TryPop(f);
        if (!got) {
            std::memset(f.data, 0, sizeof(f.data));
            f.sample_rate_hz = AudioFrame::kSampleRate;
            f.samples = AudioFrame::kSamplesPerFrame;
        }
    } else {
        got = jitter_.Pop(f);
        if (!got) {
            /* 欠载：PLC 丢包补偿（弱网策略），无 opus 时补静音 */
            const int n = decoder_.DecodePlc(f.data, AudioFrame::kSamplesPerFrame);
            if (n <= 0) {
                std::memset(f.data, 0, sizeof(f.data));
            }
            f.sample_rate_hz = AudioFrame::kSampleRate;
            f.samples = AudioFrame::kSamplesPerFrame;
        }
    }
    /* 远端电平 */
    remote_level_.store(LevelOf(f.data, f.samples), std::memory_order_relaxed);
    /* 播放音量（0-100）：本帧内线性过渡，避免调音量时的突变咔哒声 */
    const int vol = volume_.load(std::memory_order_relaxed);
    if (vol != applied_volume_) {
        const int from = applied_volume_;
        for (int i = 0; i < f.samples; i++) {
            const int g = from + (vol - from) * i / f.samples;
            f.data[i] = static_cast<int16_t>((f.data[i] * g) / 100);
        }
        applied_volume_ = vol;
    } else if (vol != 100) {
        for (int i = 0; i < f.samples; i++) {
            f.data[i] = static_cast<int16_t>((f.data[i] * vol) / 100);
        }
    }
    if (apm_.ProcessRender(f) != VC_OK &&
        (++apm_render_fail_ == 1 || apm_render_fail_ % 500 == 0)) {
        VC_LOGW("APM render processing failed (%u times)", apm_render_fail_);
    }
    device_->PushRenderFrame(f);
}

void MediaPipeline::TryRecoverDevices() {
    const int pending = recover_pending_.load(std::memory_order_relaxed);
    if (pending == 0 || device_ == nullptr) {
        return;
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    if (now < recover_next_ms_) {
        return;
    }
    recover_next_ms_ = now + 2000; /* 每 2s 重试一次 */

    bool any_recovered = false;
    if (pending & 1) {
        if (device_->RecoverCapture() == VC_OK) {
            recover_pending_.fetch_and(~1, std::memory_order_relaxed);
            any_recovered = true;
        }
    }
    if (pending & 2) {
        if (device_->RecoverRender() == VC_OK) {
            recover_pending_.fetch_and(~2, std::memory_order_relaxed);
            any_recovered = true;
        }
    }
    if (any_recovered && device_event_cb_) {
        device_event_cb_(VC_DEV_RECOVERED);
    }
}

} // namespace vc
