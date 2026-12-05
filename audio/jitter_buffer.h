#pragma once

#include "audio/audio_device.h"
#include "common/spsc_queue.h"

#include <cstddef>

namespace vc {

// 抖动缓冲。
// 当前：基于无锁队列的简单缓冲（网络线程写、播放侧读）。
// 待实现：替换为 WebRTC NetEq（抗抖动、时间伸缩）。
class JitterBuffer {
public:
    explicit JitterBuffer(std::size_t capacity = 64) : queue_(capacity) {}

    JitterBuffer(const JitterBuffer&) = delete;
    JitterBuffer& operator=(const JitterBuffer&) = delete;

    /* 网络线程：压入解码帧 */
    void Push(const AudioFrame& frame) { (void)queue_.TryPush(frame); /* 满则丢弃 */ }

    /* 播放侧：取一帧；空（欠载）返回 false，调用方做 PLC/静默补偿 */
    bool Pop(AudioFrame& frame) { return queue_.TryPop(frame); }

    bool Empty() const { return queue_.Empty(); }

private:
    SpscQueue<AudioFrame> queue_;
};

} // namespace vc
