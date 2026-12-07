/*
 * pcm_resampler.cpp —— 音频设备边界 16k/32k/48k 双向采样率转换
 *
 * 采用固定 64 抽头、Blackman 窗的 sinc 插值：输出位置整体延迟 32 个输入采样，
 * 使滤波只依赖当前 10ms 块和上一块末尾的历史采样，无需跨块预读。
 * 每个 10ms 块的输出采样数与输入采样数严格对应（例如 48k:480->16k:160），
 * 相位在块边界自然回零，不会产生漂移。
 * 降采样时截止频率按输出 Nyquist 缩放，避免混叠；升采样时截止频率为输入 Nyquist。
 */
#include "audio/pcm_resampler.h"

#include "webrtc_voice.h"

#include <cmath>
#include <cstring>

namespace vc {
namespace {

constexpr double kPi = 3.14159265358979323846;

bool SupportedRate(int rate) {
    return rate == 16000 || rate == 32000 || rate == 48000;
}

double Sinc(double x) {
    if (std::fabs(x) < 1e-9) {
        return 1.0;
    }
    const double px = kPi * x;
    return std::sin(px) / px;
}

/* u 归一化到 [-1,1]；端点权重为 0，保证抽头边界平滑 */
double Blackman(double u) {
    return 0.42 + 0.5 * std::cos(kPi * u) + 0.08 * std::cos(2.0 * kPi * u);
}

int Gcd(int a, int b) {
    while (b != 0) {
        const int t = a % b;
        a = b;
        b = t;
    }
    return a > 0 ? a : 1;
}

} // namespace

int PcmResampler::Init(int in_rate, int out_rate) {
    if (in_rate <= 0 || out_rate <= 0) {
        return VC_ERR_INVALID_ARG;
    }
    in_rate_ = in_rate;
    out_rate_ = out_rate;
    bypass_ = (in_rate == out_rate);
    if (bypass_) {
        step_ = 1;
        phases_ = 1;
        Reset();
        return VC_OK;
    }
    if (!SupportedRate(in_rate) || !SupportedRate(out_rate)) {
        return VC_ERR_NOT_SUPPORTED;
    }

    const int g = Gcd(in_rate, out_rate);
    step_ = in_rate / g;    /* M */
    phases_ = out_rate / g; /* L */
    if (phases_ > kMaxPhases) {
        return VC_ERR_NOT_SUPPORTED;
    }

    const double cutoff =
        out_rate < in_rate ? static_cast<double>(out_rate) / in_rate : 1.0;
    for (int p = 0; p < phases_; ++p) {
        const double frac = static_cast<double>(p) / phases_;
        double sum = 0.0;
        for (int i = 0; i < kTaps; ++i) {
            const int j = i - (kHalfTaps - 1);
            const double u = frac - j;
            double w = 0.0;
            if (std::fabs(u) < kHalfTaps) {
                w = cutoff * Sinc(u * cutoff) * Blackman(u / kHalfTaps);
            }
            coef_[p][i] = static_cast<float>(w);
            sum += w;
        }
        if (sum != 0.0) {
            for (int i = 0; i < kTaps; ++i) {
                coef_[p][i] = static_cast<float>(coef_[p][i] / sum);
            }
        }
    }

    Reset();
    return VC_OK;
}

void PcmResampler::Reset() {
    std::memset(hist_, 0, sizeof(hist_));
}

int PcmResampler::Process(const int16_t* in, int in_frames, int16_t* out) {
    if (in == nullptr || out == nullptr || in_frames <= 0) {
        return 0;
    }
    if (bypass_) {
        std::memcpy(out, in, static_cast<size_t>(in_frames) * sizeof(int16_t));
        return in_frames;
    }

    const int out_frames =
        static_cast<int>(static_cast<int64_t>(in_frames) * out_rate_ / in_rate_);
    int num = 0; /* k * M，用于同时得到整数位置与相位 */
    for (int k = 0; k < out_frames; ++k) {
        const int base = num / phases_ - kHalfTaps;
        const float* c = coef_[num % phases_];
        float acc = 0.0f;
        for (int i = 0; i < kTaps; ++i) {
            const int idx = base + (i - (kHalfTaps - 1));
            int clamped = idx;
            if (clamped < 0) {
                clamped += kTaps; /* 映射到 hist_ */
                if (clamped < 0) {
                    clamped = 0;
                }
                acc += static_cast<float>(hist_[clamped]) * c[i];
            } else {
                if (clamped >= in_frames) {
                    clamped = in_frames - 1;
                }
                acc += static_cast<float>(in[clamped]) * c[i];
            }
        }
        if (acc < -32768.0f) {
            acc = -32768.0f;
        } else if (acc > 32767.0f) {
            acc = 32767.0f;
        }
        out[k] = static_cast<int16_t>(acc);
        num += step_;
    }

    if (in_frames >= kTaps) {
        std::memcpy(hist_, in + in_frames - kTaps, sizeof(hist_));
    } else {
        const int keep = kTaps - in_frames;
        std::memmove(hist_, hist_ + in_frames, static_cast<size_t>(keep) * sizeof(int16_t));
        std::memcpy(hist_ + keep, in, static_cast<size_t>(in_frames) * sizeof(int16_t));
    }
    return out_frames;
}

} // namespace vc
