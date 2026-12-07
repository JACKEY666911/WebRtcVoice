#pragma once

#include <cstdint>

namespace vc {

// 采集/播放边界采样率转换：16k/32k/48k 之间的双向转换，单声道 int16。
// 输入固定为 10ms（in_rate/100 个采样），输出固定为 10ms（out_rate/100 个采样）。
// 仅由音频线程使用；Init 之后不再分配内存。
class PcmResampler {
public:
    // in_rate / out_rate 取 16000 / 32000 / 48000。
    int Init(int in_rate, int out_rate);
    void Reset();

    // in_frames 必须为 in_rate/100；out 至少可容纳 out_rate/100 个采样。
    // 返回实际写入的采样数。
    int Process(const int16_t* in, int in_frames, int16_t* out);

private:
    static constexpr int kHalfTaps = 32;
    static constexpr int kTaps = kHalfTaps * 2;
    static constexpr int kMaxPhases = 3;

    int in_rate_ = 0;
    int out_rate_ = 0;
    int step_ = 1;   /* 有理数比值的分子 M（输入采样步进） */
    int phases_ = 1; /* 有理数比值的分母 L（相位表数量） */
    bool bypass_ = false;
    float coef_[kMaxPhases][kTaps] = {};
    /* 上一块末尾的输入采样，供本块起始处的非因果滤波使用 */
    int16_t hist_[kTaps] = {};
};

} // namespace vc
