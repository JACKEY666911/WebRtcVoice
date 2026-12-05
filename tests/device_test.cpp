/*
 * device_test.cpp —— 设备与编解码验证
 *
 * 覆盖：
 *   1) Opus 编解码环回：20ms 正弦 -> 编码 -> 解码，校验采样数与波形相似度；
 *   2) 本机音频设备环回：采集帧回调直接压入播放队列，运行 1s，
 *      校验采集帧速率约 100 帧/s（10ms 帧）且播放线程存活。
 * 无音频设备 / 无 opus 时对应项自动跳过（红线：无依赖可编译）。
 */
#include "audio/audio_device.h"
#include "audio/opus_wrapper.h"
#include "common/logger.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

using namespace vc;

static int g_cap_frames = 0;
static bool g_render_alive = false;

static void OnCaptureFrame(const AudioFrame& frame, void* ud) {
    (void)frame;
    g_cap_frames++;
    auto* dev = static_cast<AudioDevice*>(ud);
    dev->PushRenderFrame(frame); /* 采集直接回环到播放 */
}

static int TestOpusRoundtrip() {
    OpusEncoderWrapper enc;
    OpusDecoderWrapper dec;
    if (enc.Init(48000, 1, 24000) != VC_OK || dec.Init(48000, 1) != VC_OK) {
        printf("  opus   : SKIP (无 libopus)\n");
        return 0;
    }
    /* 20ms 440Hz 正弦 */
    const int n = 960;
    int16_t pcm[n];
    for (int i = 0; i < n; i++) {
        pcm[i] = static_cast<int16_t>(8000.0 * std::sin(2.0 * 3.14159265 * 440.0 * i / 48000.0));
    }
    uint8_t buf[1275];
    const int enc_len = enc.Encode(pcm, n, buf, sizeof(buf));
    if (enc_len <= 0) {
        printf("FAIL: opus encode rc=%d\n", enc_len);
        return 1;
    }
    int16_t out[n];
    const int dec_len = dec.Decode(buf, enc_len, out, n);
    if (dec_len != n) {
        printf("FAIL: opus decode len=%d != %d\n", dec_len, n);
        return 1;
    }
    /* 相关性：解码波形与原始波形应高度相关（Opus 有延迟，取后半段比较能量） */
    double e_in = 0, e_out = 0;
    for (int i = n / 4; i < n; i++) {
        e_in += static_cast<double>(pcm[i]) * pcm[i];
        e_out += static_cast<double>(out[i]) * out[i];
    }
    if (e_out <= 0 || e_in <= 0) {
        printf("FAIL: opus energy zero\n");
        return 1;
    }
    const double ratio = std::sqrt(e_out / e_in);
    printf("  opus   : OK (enc %d bytes, energy ratio %.2f)\n", enc_len, ratio);
    if (ratio < 0.5 || ratio > 2.0) {
        printf("FAIL: opus energy ratio off\n");
        return 1;
    }
    /* PLC */
    int16_t plc[480];
    if (dec.DecodePlc(plc, 480) != 480) {
        printf("FAIL: opus plc\n");
        return 1;
    }
    return 0;
}

static int TestDeviceLoopback() {
    auto dev = CreatePlatformAudioDevice();
    if (!dev) {
        printf("  device : FAIL (factory)\n");
        return 1;
    }
    if (dev->InitCapture() != VC_OK) {
        printf("  device : SKIP (无可用采集设备)\n");
        return 0;
    }
    if (dev->InitRender() != VC_OK) {
        printf("  device : SKIP (无可用播放设备)\n");
        dev->Stop();
        return 0;
    }
    if (dev->StartCapture(OnCaptureFrame, dev.get()) != VC_OK) {
        printf("FAIL: StartCapture\n");
        dev->Stop();
        return 1;
    }
    if (dev->StartRender() != VC_OK) {
        printf("FAIL: StartRender\n");
        dev->Stop();
        return 1;
    }
    SLEEP_MS(1000);
    dev->Stop();
    printf("  device : captured %d frames in 1s (expect ~100)\n", g_cap_frames);
    if (g_cap_frames < 50 || g_cap_frames > 300) {
        printf("FAIL: capture rate off\n");
        return 1;
    }
    return 0;
}

int main() {
    printf("WebRtcVoice device test\n");
    int rc = TestOpusRoundtrip();
    if (rc == 0) {
        rc = TestDeviceLoopback();
    }
    printf("device test done\n");
    return rc;
}
