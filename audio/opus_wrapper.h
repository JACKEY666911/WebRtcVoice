#pragma once

#include <cstdint>

namespace vc {

// Opus 编解码封装（Opus 48kHz，G.711 兜底未实现）。
// 依赖 libopus（CMake 必需，缺失 configure 报错）。
class OpusEncoderWrapper {
public:
    OpusEncoderWrapper() = default;
    ~OpusEncoderWrapper();

    OpusEncoderWrapper(const OpusEncoderWrapper&) = delete;
    OpusEncoderWrapper& operator=(const OpusEncoderWrapper&) = delete;

    int Init(int sample_rate, int channels, int bitrate_bps);
    /* 成功返回编码字节数，负值为错误码 */
    int Encode(const int16_t* pcm, int frame_samples, uint8_t* out, int out_capacity);

private:
    void* enc_ = nullptr; /* OpusEncoder* */
};

class OpusDecoderWrapper {
public:
    OpusDecoderWrapper() = default;
    ~OpusDecoderWrapper();

    OpusDecoderWrapper(const OpusDecoderWrapper&) = delete;
    OpusDecoderWrapper& operator=(const OpusDecoderWrapper&) = delete;

    int Init(int sample_rate, int channels);
    /* 成功返回解码出的采样数，负值为错误码 */
    int Decode(const uint8_t* in, int in_len, int16_t* pcm, int pcm_capacity);
    /* 丢包隐藏（PLC） */
    int DecodePlc(int16_t* pcm, int frame_samples);

private:
    void* dec_ = nullptr; /* OpusDecoder* */
};

} // namespace vc
