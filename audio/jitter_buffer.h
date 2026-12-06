#pragma once

#include "audio/audio_device.h"

#include <cstddef>
#include <cstdint>

namespace vc {

/* 抖动缓冲：按 RTP 序号重排 + 去重 + 预缓冲 + 丢包跳过。
 *
 * 线程模型：Push 与 Pop 均在 worker 线程执行（OnRtpPacket 只把原始包压入 rx 队列，
 * 解码与入缓冲都在 worker 串行完成），因此内部无需加锁。
 *
 * 序号以"帧"为单位：一个 20ms RTP 包含 2 个 10ms 帧，
 * 帧序号 = 扩展后的 32 位 RTP 序号 * 2 + frame_index(0/1)。
 */
class JitterBuffer {
public:
    /* capacity 会自动上调为 2 的幂；prebuffer_frames 为起播前需缓存的帧数；
     * max_wait_frames 为缺帧时最多等待的 Pop 次数（每次 10ms），超时跳过。 */
    explicit JitterBuffer(std::size_t capacity = 64, int prebuffer_frames = 3,
                          int max_wait_frames = 5);

    JitterBuffer(const JitterBuffer&) = delete;
    JitterBuffer& operator=(const JitterBuffer&) = delete;

    /* 压入一个 10ms 解码帧；rtp_seq 为 16 位 RTP 序号，frame_index 为包内帧序号 */
    void Push(uint16_t rtp_seq, int frame_index, const AudioFrame& frame);

    /* 取下一帧；未达预缓冲或缺帧返回 false，调用方做 PLC/静音补偿 */
    bool Pop(AudioFrame& frame);

    /* 当前缓存帧数（统计/调参用） */
    std::size_t depth() const { return static_cast<std::size_t>(buffered_); }

    void Reset();

private:
    static constexpr std::size_t kMaxSlots = 128;
    struct Slot {
        uint32_t seq = 0;
        AudioFrame frame;
        bool used = false;
    };

    Slot slots_[kMaxSlots];
    std::size_t mask_ = kMaxSlots - 1;
    uint32_t next_seq_ = 0; /* 下一个待输出的帧序号（32 位扩展） */
    int buffered_ = 0;
    int prebuffer_ = 3;
    int max_wait_ = 5;
    int wait_ = 0; /* 当前缺帧已等待的 Pop 次数 */
    bool started_ = false;
    bool playing_ = false; /* 已过预缓冲并开始输出，此后不再因队列变浅而拒绝 */

    /* 16 位序号展开为 32 位，处理回绕 */
    uint16_t last_raw_ = 0;
    uint32_t wrap_ = 0;
    bool have_raw_ = false;
};

} // namespace vc
