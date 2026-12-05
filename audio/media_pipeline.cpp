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

namespace vc {
namespace {

/* int16 帧 RMS -> 0-9 电平 */
int LevelOf(const int16_t* pcm, int samples) {
    uint64_t acc = 0;
    for (int i = 0; i < samples; i++) {
        acc += static_cast<uint32_t>(pcm[i]) * static_cast<uint32_t>(pcm[i]);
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

    encoder_.Init(AudioFrame::kSampleRate, AudioFrame::kChannels, 24000);
    decoder_.Init(AudioFrame::kSampleRate, AudioFrame::kChannels);
    apm_.Init(cfg.enable_aec, cfg.enable_ns, cfg.enable_agc);

    device_ = CreatePlatformAudioDevice();
    if (device_) {
        device_->SetEventCallback(
            [](int event, void* ud) {
                auto* self = static_cast<MediaPipeline*>(ud);
                /* 设备丢失 -> 标记待恢复（worker 线程重试），再上抛事件 */
                if (event == VC_DEV_CAPTURE_LOST) {
                    self->recover_pending_.fetch_or(1, std::memory_order_relaxed);
                } else if (event == VC_DEV_RENDER_LOST) {
                    self->recover_pending_.fetch_or(2, std::memory_order_relaxed);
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
            VC_LOGW("media pipeline: audio device unavailable, media disabled");
            device_->Stop();
            device_active_ = false;
        }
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
}

void MediaPipeline::WorkerLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        bool did = false;

        /* 发送方向：采集帧 -> APM -> 电平 -> 攒 20ms -> 编码 -> RTP -> 发送 */
        AudioFrame f;
        while (capture_queue_.TryPop(f)) {
            did = true;
            apm_.ProcessCapture(f);
            local_level_.store(LevelOf(f.data, AudioFrame::kSamplesPerFrame),
                               std::memory_order_relaxed);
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
        PumpPlayout();
        TryRecoverDevices();

        if (!did) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

void MediaPipeline::SendFramePair(const int16_t* /*unused*/) {
    if (transport_ == nullptr) {
        return;
    }
    int16_t pcm20[AudioFrame::kSamplesPerFrame * 2];
    std::memcpy(pcm20, pair_[0].data, sizeof(pair_[0].data));
    std::memcpy(pcm20 + AudioFrame::kSamplesPerFrame, pair_[1].data, sizeof(pair_[1].data));

    uint8_t opus[1275];
    const int n = encoder_.Encode(pcm20, AudioFrame::kSamplesPerFrame * 2, opus, sizeof(opus));
    if (n <= 0) {
        return; /* 无 opus 或编码失败 */
    }
    const int total = rtp_.Pack(rtp_buf_, sizeof(rtp_buf_), opus, static_cast<size_t>(n), seq_++,
                                timestamp_, ssrc_, false);
    if (total > 0) {
        transport_->SendRtpPacket(rtp_buf_, static_cast<size_t>(total));
    }
    timestamp_ += AudioFrame::kSamplesPerFrame * 2; /* 20ms @48kHz */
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
            jitter_.Push(f);
            off += AudioFrame::kSamplesPerFrame;
        }
    }
}

void MediaPipeline::PumpPlayout() {
    if (!device_active_ || device_ == nullptr) {
        return;
    }
    AudioFrame f;
    bool got = jitter_.Pop(f);
    if (!got) {
        /* 欠载：PLC 丢包补偿（弱网策略），无 opus 时补静音 */
        const int n = decoder_.DecodePlc(f.data, AudioFrame::kSamplesPerFrame);
        if (n <= 0) {
            std::memset(f.data, 0, sizeof(f.data));
        }
    }
    /* 远端电平 */
    remote_level_.store(LevelOf(f.data, AudioFrame::kSamplesPerFrame),
                        std::memory_order_relaxed);
    /* 播放音量（0-100） */
    const int vol = volume_.load(std::memory_order_relaxed);
    if (vol != 100) {
        for (int i = 0; i < AudioFrame::kSamplesPerFrame; i++) {
            f.data[i] = static_cast<int16_t>((f.data[i] * vol) / 100);
        }
    }
    apm_.ProcessRender(f); /* AEC 参考信号 */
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
