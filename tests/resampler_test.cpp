/*
 * resampler_test.cpp —— 16k/32k/48k 双向重采样回归
 *
 * 覆盖：
 *   - 9 种输入/输出采样率组合的 10ms 块长度；
 *   - 1kHz 正弦的频率与幅度保持；
 *   - 直流增益；
 *   - 44.1k 明确返回不支持。
 */
#include "audio/pcm_resampler.h"
#include "webrtc_voice.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kRates[3] = {16000, 32000, 48000};

int TestRatePair(int in_rate, int out_rate) {
    vc::PcmResampler rs;
    if (rs.Init(in_rate, out_rate) != VC_OK) {
        std::printf("FAIL: init %d->%d\n", in_rate, out_rate);
        return 1;
    }
    const int in_chunk = in_rate / 100;
    const int out_chunk = out_rate / 100;
    std::vector<int16_t> in(in_chunk);
    std::vector<int16_t> out(static_cast<std::size_t>(out_chunk) * 100);

    for (int c = 0; c < 100; ++c) {
        for (int i = 0; i < in_chunk; ++i) {
            const double t = (c * in_chunk + i) / static_cast<double>(in_rate);
            in[i] = static_cast<int16_t>(8000.0 * std::sin(2.0 * kPi * 1000.0 * t));
        }
        const int n = rs.Process(in.data(), in_chunk, out.data() + c * out_chunk);
        if (n != out_chunk) {
            std::printf("FAIL: %d->%d chunk=%d len=%d != %d\n", in_rate, out_rate, c, n,
                        out_chunk);
            return 1;
        }
    }

    const int skip = out_rate / 10;
    int crossings = 0;
    double energy = 0.0;
    int count = 0;
    for (int i = skip; i < out_rate; ++i) {
        if ((out[i] >= 0) != (out[i - 1] >= 0)) {
            ++crossings;
        }
        const double s = out[i];
        energy += s * s;
        ++count;
    }
    const double rms = std::sqrt(energy / count);
    std::printf("  %5d -> %5d: crossings=%d rms=%.0f\n", in_rate, out_rate, crossings, rms);
    if (crossings < 1700 || crossings > 1900 || rms < 5000.0 || rms > 6200.0) {
        std::printf("FAIL: %d->%d frequency/gain out of range\n", in_rate, out_rate);
        return 1;
    }
    return 0;
}

int TestDcGain(int in_rate, int out_rate) {
    vc::PcmResampler rs;
    if (rs.Init(in_rate, out_rate) != VC_OK) {
        std::printf("FAIL: dc init %d->%d\n", in_rate, out_rate);
        return 1;
    }
    const int in_chunk = in_rate / 100;
    const int out_chunk = out_rate / 100;
    std::vector<int16_t> in(in_chunk, 1000);
    std::vector<int16_t> out(out_chunk, 0);
    for (int c = 0; c < 10; ++c) {
        if (rs.Process(in.data(), in_chunk, out.data()) != out_chunk) {
            std::printf("FAIL: dc len %d->%d\n", in_rate, out_rate);
            return 1;
        }
    }
    int min_v = out[0];
    int max_v = out[0];
    for (int v : out) {
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
    }
    if (min_v < 998 || max_v > 1002) {
        std::printf("FAIL: dc %d->%d range [%d,%d]\n", in_rate, out_rate, min_v, max_v);
        return 1;
    }
    return 0;
}

} // namespace

int main() {
    std::printf("WebRtcVoice resampler test\n");
    int failures = 0;
    for (int a = 0; a < 3; ++a) {
        for (int b = 0; b < 3; ++b) {
            failures += TestRatePair(kRates[a], kRates[b]);
            failures += TestDcGain(kRates[a], kRates[b]);
        }
    }

    vc::PcmResampler unsupported;
    if (unsupported.Init(44100, 48000) != VC_ERR_NOT_SUPPORTED) {
        std::printf("FAIL: 44100 should be rejected\n");
        ++failures;
    }

    std::printf("%s\n", failures == 0 ? "resampler test done" : "resampler test failed");
    return failures == 0 ? 0 : 1;
}
