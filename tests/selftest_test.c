/*
 * selftest_test.c —— 音频设备自检（C API）验证
 *
 * 验证 vc_start_selftest 能打开麦克风与扬声器，并能持续读取采集/播放电平。
 * 无音频设备时 SKIP（返回 0）；电平不作硬断言（静音环境采集电平常为 0），
 * 但要求 2 秒内电平查询持续成功，且自检期间发起通话必须被拒绝。
 */
#include "webrtc_voice.h"

#include <stdio.h>

#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

int main(void) {
    printf("WebRtcVoice selftest test\n");

    VCConfig cfg = {0};
    cfg.enable_ns = 1;
    cfg.enable_agc = 1;
    VCEngine* e = vc_engine_create(&cfg);
    if (e == NULL) {
        printf("FAIL: engine create\n");
        return 1;
    }
    VCCallbacks cb = {0};
    if (vc_engine_init(e, &cb) != VC_OK) {
        printf("FAIL: engine init\n");
        vc_engine_destroy(e);
        return 1;
    }

    const int rc = vc_start_selftest(e, 1, 1);
    if (rc == VC_ERR_MEDIA_DEVICE_OPEN) {
        printf("selftest: SKIP (no capture/render device)\n");
        vc_engine_destroy(e);
        return 0;
    }
    if (rc != VC_OK) {
        printf("FAIL: start selftest rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }
    if (vc_get_audio_levels(e, NULL, NULL) != VC_ERR_INVALID_ARG) {
        printf("FAIL: null-arg level query not rejected\n");
    }

    int max_cap = 0;
    int max_ren = 0;
    int ok_count = 0;
    for (int i = 0; i < 40; i++) { /* 2s */
        SLEEP_MS(50);
        int c = -1;
        int r = -1;
        if (vc_get_audio_levels(e, &c, &r) == VC_OK) {
            ok_count++;
            if (c > max_cap) {
                max_cap = c;
            }
            if (r > max_ren) {
                max_ren = r;
            }
        }
    }

    /* 自检期间必须拒绝发起通话（媒体链路互斥） */
    VCCallHandle h = 0;
    const int call_rc = vc_make_call(e, "self", &h);

    vc_stop_selftest(e);
    vc_engine_destroy(e);

    printf("selftest: 2s levels ok=%d/40 capture_peak=%d render_peak=%d, make_call=%d\n",
           ok_count, max_cap, max_ren, call_rc);
    if (ok_count < 30) {
        printf("FAIL: levels unavailable during selftest\n");
        return 1;
    }
    if (call_rc != VC_ERR_INVALID_STATE) {
        printf("FAIL: make_call should be rejected during selftest\n");
        return 1;
    }
    printf("selftest: OK\n");
    return 0;
}
