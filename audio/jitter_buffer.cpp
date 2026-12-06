#include "audio/jitter_buffer.h"

#include <algorithm>

namespace vc {
namespace {

/* 容量上调为 2 的幂（上限 kMaxSlots），便于用位与取模 */
std::size_t NormCap(std::size_t cap) {
    std::size_t n = 8;
    while (n < cap && n < 128) {
        n <<= 1;
    }
    return n;
}

} // namespace

JitterBuffer::JitterBuffer(std::size_t capacity, int prebuffer_frames, int max_wait_frames) {
    (void)NormCap(capacity); /* 槽位固定为 kMaxSlots，取模用 mask_，容量参数仅保留接口兼容 */
    mask_ = kMaxSlots - 1;
    prebuffer_ = prebuffer_frames > 0 ? prebuffer_frames : 1;
    max_wait_ = max_wait_frames > 0 ? max_wait_frames : 1;
    Reset();
}

void JitterBuffer::Push(uint16_t rtp_seq, int frame_index, const AudioFrame& frame) {
    /* 16 位序号展开，处理 65535 -> 0 回绕 */
    if (!have_raw_) {
        have_raw_ = true;
        last_raw_ = rtp_seq;
        wrap_ = 0;
    } else {
        if (rtp_seq < last_raw_ && static_cast<uint16_t>(last_raw_ - rtp_seq) > 32768) {
            wrap_ += 65536;
        }
        last_raw_ = rtp_seq;
    }

    const uint32_t s = (wrap_ + rtp_seq) * 2 + (frame_index ? 1 : 0);

    if (!started_) {
        started_ = true;
        next_seq_ = s;
        buffered_ = 0;
    }
    if (s < next_seq_) {
        return; /* 已输出过的迟到帧/重复帧 */
    }
    if (s - next_seq_ >= kMaxSlots) {
        return; /* 超出重排窗口，丢弃 */
    }

    Slot& slot = slots_[s & mask_];
    if (slot.used && slot.seq == s) {
        return; /* 重复包 */
    }
    slot.seq = s;
    slot.frame = frame;
    slot.used = true;
    buffered_++;
}

bool JitterBuffer::Pop(AudioFrame& frame) {
    if (!started_) {
        return false;
    }
    if (!playing_) {
        if (buffered_ < prebuffer_) {
            return false; /* 预缓冲未满：调用方以静音/PLC 等待，避免开头咔哒 */
        }
        playing_ = true; /* 一旦起播，后续按序号持续输出，不再受队列深度约束 */
    }

    Slot& slot = slots_[next_seq_ & mask_];
    if (slot.used && slot.seq == next_seq_) {
        frame = slot.frame;
        slot.used = false;
        next_seq_++;
        buffered_--;
        wait_ = 0;
        return true;
    }

    /* 缺帧：最多等待 max_wait_ 次 Pop（每次 10ms），超时跳过，避免永久卡死 */
    if (++wait_ >= max_wait_) {
        next_seq_++;
        wait_ = 0;
    }
    return false;
}

void JitterBuffer::Reset() {
    for (auto& s : slots_) {
        s.used = false;
    }
    next_seq_ = 0;
    buffered_ = 0;
    wait_ = 0;
    started_ = false;
    playing_ = false;
    last_raw_ = 0;
    wrap_ = 0;
    have_raw_ = false;
}

} // namespace vc
