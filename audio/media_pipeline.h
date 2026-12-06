#pragma once

#include "webrtc_voice.h"

#include "audio/apm_wrapper.h"
#include "audio/audio_device.h"
#include "audio/jitter_buffer.h"
#include "audio/opus_wrapper.h"
#include "common/spsc_queue.h"
#include "transport/rtp_packet.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>

namespace vc {

class RtcTransport;

// 媒体链路（数据流）：
//   发送：采集(10ms) -> APM -> Opus 编码(20ms) -> RTP 打包 -> RtcTransport
//   接收：RtcTransport -> RTP 解包 -> Opus 解码 -> 抖动缓冲 -> 音量 -> 播放
// 线程模型：
//   - 设备采集线程：仅 TryPush 无锁队列，无锁/无阻塞/无分配/无日志；
//   - worker 线程：消费采集队列做编码发送 + 消费抖动缓冲做播放推送；
//   - libdatachannel 线程：OnRtpPacket 仅解 RTP 头并拷贝 payload 入队；
//     解码在 worker 线程串行执行（Opus 解码器非线程安全）。
class MediaPipeline {
public:
    MediaPipeline();
    ~MediaPipeline();

    MediaPipeline(const MediaPipeline&) = delete;
    MediaPipeline& operator=(const MediaPipeline&) = delete;

    /* 接收包（去 RTP 头后的 payload）SPSC 元素 */
    struct RxPacket {
        static constexpr int kCap = 1275;
        uint8_t data[kCap];
        uint16_t len = 0;
        uint16_t seq = 0; /* RTP 序号：抖动缓冲据此重排、去重 */
    };

    /* cfg 提供 APM 开关；transport 生命周期须覆盖本管线（先关 transport 再 Stop） */
    int Start(const VCConfig& cfg, RtcTransport* transport);
    void Stop(); /* 幂等 */

    /* 协商结果：须在 Start 前设置（动态 PT / 与 transport 一致的 SSRC） */
    void SetPayloadType(int pt) { rtp_.SetPayloadType(pt); }
    void SetLocalSsrc(uint32_t ssrc) { ssrc_ = ssrc; }

    /* libdatachannel 线程：收到 RTP 包（仅拷贝入队，解码在 worker 线程串行执行，
     * 保证 Opus 解码器单线程访问） */
    void OnRtpPacket(const uint8_t* data, std::size_t len);

    void SetMute(bool mute) { mute_.store(mute, std::memory_order_relaxed); }
    void SetVolume(int level) { volume_.store(level, std::memory_order_relaxed); }

    /* 设备事件（VC_DEV_*）：Start 前设置；回调运行在设备线程，实现方须自行投递 */
    void SetDeviceEventCallback(std::function<void(int)> cb) {
        device_event_cb_ = std::move(cb);
    }

    /* 音量电平 0-9，供 vc_get_stats / on_audio_level */
    int local_level() const { return local_level_.load(std::memory_order_relaxed); }
    int remote_level() const { return remote_level_.load(std::memory_order_relaxed); }

    bool device_active() const { return device_active_; }

    /* 仅测试用：注入假音频设备（须在 Start 前调用；Start 不会覆盖已注入的设备） */
    void SetDeviceForTest(std::unique_ptr<AudioDevice> d) { device_ = std::move(d); }

private:
    void WorkerLoop();
    void SendFramePair(const int16_t* pcm20ms);
    void DrainRx();
    void PumpPlayout();
    void TryRecoverDevices(); /* 热插拔恢复：设备丢失后每 2s 重试 */

    std::unique_ptr<AudioDevice> device_;
    RtcTransport* transport_ = nullptr;

    OpusEncoderWrapper encoder_;
    OpusDecoderWrapper decoder_;
    ApmWrapper apm_;
    RtpPacket rtp_;

    /* 采集线程 -> worker */
    SpscQueue<AudioFrame> capture_queue_{64};
    /* libdatachannel 线程 -> worker（解码必须与 PLC 同线程，Opus 解码器非线程安全） */
    SpscQueue<RxPacket> rx_queue_{64};
    JitterBuffer jitter_{64};
    /* 自检模式（transport==nullptr）：采集帧直接进本队列供播放，低延迟环回 */
    SpscQueue<AudioFrame> selftest_queue_{32};

    std::thread worker_;
    std::atomic<bool> running_{false};
    bool device_active_ = false;

    std::atomic<bool> mute_{false};
    std::atomic<int> volume_{100};
    std::atomic<int> local_level_{0};
    std::atomic<int> remote_level_{0};
    std::function<void(int)> device_event_cb_;
    /* 待恢复位：bit0=采集，bit1=播放（设备线程置位，worker 线程消费） */
    std::atomic<int> recover_pending_{0};
    int64_t recover_next_ms_ = 0;

    /* worker 线程私有状态 */
    uint16_t seq_ = 0;
    uint32_t timestamp_ = 0;
    uint32_t ssrc_ = 0;
    AudioFrame pair_[2]; /* 2x10ms -> 20ms Opus 包 */
    int pair_count_ = 0;
    int applied_volume_ = 100; /* 已应用音量：每帧线性过渡到目标值，消除咔哒声 */
    uint32_t apm_capture_fail_ = 0; /* APM 失败计数（限流日志） */
    uint32_t apm_render_fail_ = 0;
    uint8_t rtp_buf_[RtpPacket::kHeaderSize + 1275];
};

} // namespace vc
