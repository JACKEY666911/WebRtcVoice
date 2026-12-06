/*
 * opus_wrapper.cpp —— libopus 编解码封装（Opus 48kHz）
 * 依赖 libopus（CMake 必需，缺失 configure 报错）。
 */
#include "audio/opus_wrapper.h"

#include "common/logger.h"

#include <opus/opus.h>

namespace vc {

/* ---------- 编码器 ---------- */

OpusEncoderWrapper::~OpusEncoderWrapper() {
    if (enc_ != nullptr) {
        opus_encoder_destroy(static_cast<OpusEncoder*>(enc_));
    }
}

int OpusEncoderWrapper::Init(int sample_rate, int channels, int bitrate_bps) {
    if (enc_ != nullptr) {
        return VC_OK; /* 已初始化 */
    }
    int err = OPUS_OK;
    enc_ = opus_encoder_create(sample_rate, channels, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || enc_ == nullptr) {
        return VC_ERR_MEDIA_CODEC;
    }
    opus_encoder_ctl(static_cast<OpusEncoder*>(enc_), OPUS_SET_BITRATE(bitrate_bps));
    /* 弱网适应：带内 FEC + 10% 期望丢包 + DTX 静音期抑制；复杂度 10 兼顾质量 */
    opus_encoder_ctl(static_cast<OpusEncoder*>(enc_), OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(static_cast<OpusEncoder*>(enc_), OPUS_SET_PACKET_LOSS_PERC(10));
    opus_encoder_ctl(static_cast<OpusEncoder*>(enc_), OPUS_SET_DTX(1));
    opus_encoder_ctl(static_cast<OpusEncoder*>(enc_), OPUS_SET_COMPLEXITY(10));
    return VC_OK;
}

int OpusEncoderWrapper::Encode(const int16_t* pcm, int frame_samples, uint8_t* out,
                               int out_capacity) {
    if (enc_ == nullptr) {
        return VC_ERR_NOT_INITIALIZED;
    }
    const int n = opus_encode(static_cast<OpusEncoder*>(enc_), pcm, frame_samples,
                              out, out_capacity);
    return n >= 0 ? n : VC_ERR_MEDIA_CODEC;
}

/* ---------- 解码器 ---------- */

OpusDecoderWrapper::~OpusDecoderWrapper() {
    if (dec_ != nullptr) {
        opus_decoder_destroy(static_cast<OpusDecoder*>(dec_));
    }
}

int OpusDecoderWrapper::Init(int sample_rate, int channels) {
    if (dec_ != nullptr) {
        return VC_OK; /* 已初始化 */
    }
    int err = OPUS_OK;
    dec_ = opus_decoder_create(sample_rate, channels, &err);
    if (err != OPUS_OK || dec_ == nullptr) {
        return VC_ERR_MEDIA_CODEC;
    }
    return VC_OK;
}

int OpusDecoderWrapper::Decode(const uint8_t* in, int in_len, int16_t* pcm,
                               int pcm_capacity) {
    if (dec_ == nullptr) {
        return VC_ERR_NOT_INITIALIZED;
    }
    const int n = opus_decode(static_cast<OpusDecoder*>(dec_), in, in_len, pcm,
                              pcm_capacity, 0);
    return n >= 0 ? n : VC_ERR_MEDIA_CODEC;
}

int OpusDecoderWrapper::DecodePlc(int16_t* pcm, int frame_samples) {
    if (dec_ == nullptr) {
        return VC_ERR_NOT_INITIALIZED;
    }
    const int n = opus_decode(static_cast<OpusDecoder*>(dec_), nullptr, 0, pcm,
                              frame_samples, 0);
    return n >= 0 ? n : VC_ERR_MEDIA_CODEC;
}

} // namespace vc
