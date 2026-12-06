/*
 * smoke_test.c —— 冒烟测试（纯 C，验证头文件 C ABI 可用性）
 *
 * 覆盖：版本/错误码查询、引擎生命周期、双引擎呼叫流程状态迁移
 *       (idle -> calling/ringing -> connecting -> closed -> idle)、
 *       单路约束、NULL 安全。
 *
 * 双引擎设计：主叫 A 的 offer 经信令回调捕获后喂给被叫 B，
 * B 的 answer 再喂回 A，全程使用真实 SDP。
 */
#include "webrtc_voice.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

#define SDP_CAP 65536

static char g_offer_a[SDP_CAP]; /* A 生成的 offer */
static char g_answer_b[SDP_CAP]; /* B 生成的 answer */

static const char* StateName(int s) {
    switch (s) {
    case VC_STATE_IDLE: return "IDLE";
    case VC_STATE_CALLING: return "CALLING";
    case VC_STATE_RINGING: return "RINGING";
    case VC_STATE_CONNECTING: return "CONNECTING";
    case VC_STATE_CONNECTED: return "CONNECTED";
    case VC_STATE_CLOSED: return "CLOSED";
    default: return "?";
    }
}

static void OnCallState(VCCallHandle call, int state, void* ud) {
    printf("[cb %s] call=%u state=%s\n", (const char*)ud, (unsigned)call, StateName(state));
}

static void OnCallFailed(VCCallHandle call, int errcode, void* ud) {
    printf("[cb %s] call=%u failed=%s\n", (const char*)ud, (unsigned)call,
           vc_error_string(errcode));
}

/* ---- 信令捕获：A 的 send_offer / B 的 send_answer ---- */

static int SigA_SendOffer(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    (void)ud;
    strncpy(g_offer_a, sdp, sizeof(g_offer_a) - 1);
    g_offer_a[sizeof(g_offer_a) - 1] = '\0';
    return 0;
}
static int SigA_Noop(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    (void)sdp;
    (void)ud;
    return 0;
}
static int SigA_SendIce(const char* peer, const char* cand, void* ud) {
    (void)peer;
    (void)cand;
    (void)ud;
    return 0;
}
static int SigSendHangup(const char* peer, int reason, void* ud) {
    (void)peer;
    (void)reason;
    (void)ud;
    return 0;
}

static int SigB_SendAnswer(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    (void)ud;
    strncpy(g_answer_b, sdp, sizeof(g_answer_b) - 1);
    g_answer_b[sizeof(g_answer_b) - 1] = '\0';
    return 0;
}

#define FAIL(msg)                                                                                  \
    do {                                                                                           \
        printf("FAIL: %s\n", (msg));                                                               \
        return 1;                                                                                  \
    } while (0)

int main(void) {
    printf("WebRtcVoice smoke test\n");
    printf("  version   : %s\n", vc_version());
    printf("  err(-1)   : %s\n", vc_error_string(VC_ERR_INVALID_ARG));
    printf("  err(-103) : %s\n", vc_error_string(VC_ERR_SIG_PEER_OFFLINE));

    VCConfig cfg;
    memset(&cfg, 0, sizeof(cfg));

    /* ---- 主叫引擎 A ---- */
    VCEngine* a = vc_engine_create(&cfg);
    if (a == NULL) FAIL("vc_engine_create(A)");

    VCCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_call_state = OnCallState;
    cb.on_call_failed = OnCallFailed;
    cb.user_data = (void*)"A";
    if (vc_engine_init(a, &cb) != VC_OK) FAIL("vc_engine_init(A)");

    /* 无音频设备时媒体严格启动必然失败：先探测，纯软件链路测试按 SKIP 处理，
     * 与 device/selftest 的既有口径保持一致。 */
    if (vc_start_selftest(a, 1, 1) == VC_ERR_MEDIA_DEVICE_OPEN) {
        printf("smoke: SKIP (no audio device)\n");
        vc_engine_destroy(a);
        return 0;
    }
    vc_stop_selftest(a);

    VCSignaling sig_a;
    memset(&sig_a, 0, sizeof(sig_a));
    sig_a.send_offer = SigA_SendOffer;
    sig_a.send_answer = SigA_Noop;
    sig_a.send_ice = SigA_SendIce;
    sig_a.send_hangup = SigSendHangup;
    if (vc_set_signaling(a, &sig_a) != VC_OK) FAIL("vc_set_signaling(A)");

    /* 主叫：idle -> calling */
    VCCallHandle call_a = 0;
    int rc = vc_make_call(a, "peer-B", &call_a);
    printf("  make_call     -> %s (handle=%u)\n", vc_error_string(rc), (unsigned)call_a);
    if (rc != VC_OK) FAIL("make_call(A)");

    /* 单路约束：重复呼叫应返回 VC_ERR_ALREADY_EXISTS */
    VCCallHandle call2 = 0;
    rc = vc_make_call(a, "peer-other", &call2);
    printf("  make_call(2nd)-> %s\n", vc_error_string(rc));
    if (rc != VC_ERR_ALREADY_EXISTS) FAIL("make_call(2nd) should be BUSY");

    /* ---- 被叫引擎 B：收到 A 的来电 ---- */
    VCEngine* b = vc_engine_create(&cfg);
    if (b == NULL) FAIL("vc_engine_create(B)");
    cb.user_data = (void*)"B";
    if (vc_engine_init(b, &cb) != VC_OK) FAIL("vc_engine_init(B)");

    VCSignaling sig_b;
    memset(&sig_b, 0, sizeof(sig_b));
    sig_b.send_offer = SigA_Noop;
    sig_b.send_answer = SigB_SendAnswer;
    sig_b.send_ice = SigA_SendIce;
    sig_b.send_hangup = SigSendHangup;
    if (vc_set_signaling(b, &sig_b) != VC_OK) FAIL("vc_set_signaling(B)");

    /* B 收到 A 的真实 offer */
    if (g_offer_a[0] == '\0') FAIL("empty offer from A");
    VCCallHandle call_b = 0;
    rc = vc_on_incoming_call(b, "peer-A", g_offer_a, &call_b);
    printf("  on_incoming   -> %s (handle=%u)\n", vc_error_string(rc), (unsigned)call_b);
    if (rc != VC_OK) FAIL("on_incoming_call(B)");

    /* 被叫接听：ringing -> connecting */
    rc = vc_answer(b, call_b);
    printf("  answer(B)     -> %s\n", vc_error_string(rc));
    if (rc == VC_ERR_MEDIA_DEVICE_OPEN) {
        /* 无音频设备时媒体严格启动必然失败；纯软件链路测试按 SKIP 处理，
         * 与 device/selftest 的既有口径保持一致。 */
        printf("smoke: SKIP media-dependent flow (no audio device)\n");
        vc_hangup(a, call_a, 0);
        vc_engine_destroy(b);
        vc_engine_destroy(a);
        return 0;
    }
    if (rc != VC_OK) FAIL("answer(B)");

    /* 主叫收到 answer：calling -> connecting */
    if (g_answer_b[0] == '\0') FAIL("empty answer from B");
    rc = vc_on_remote_sdp(a, call_a, g_answer_b);
    printf("  on_remote_sdp -> %s\n", vc_error_string(rc));
    if (rc != VC_OK) FAIL("on_remote_sdp(A)");

    /* 占线约束：通话中收到新来电应返回 VC_ERR_SIG_BUSY */
    VCCallHandle busy_call = 0;
    rc = vc_on_incoming_call(a, "peer-C", g_offer_a, &busy_call);
    printf("  incoming(2nd)-> %s\n", vc_error_string(rc));
    if (rc != VC_ERR_SIG_BUSY) FAIL("incoming during call should be BUSY");

    /* 挂断：-> closed -> idle */
    rc = vc_hangup(b, call_b, 0);
    printf("  hangup(B)     -> %s\n", vc_error_string(rc));
    if (rc != VC_OK) FAIL("hangup(B)");
    rc = vc_hangup(a, call_a, 0);
    printf("  hangup(A)     -> %s\n", vc_error_string(rc));
    if (rc != VC_OK) FAIL("hangup(A)");

    /* 反复拨挂（稳定性）：3 轮 make_call -> hangup */
    for (int round = 0; round < 3; round++) {
        VCCallHandle h = 0;
        g_offer_a[0] = '\0';
        if (vc_make_call(a, "peer-B", &h) != VC_OK) FAIL("repeat make_call");
        if (vc_hangup(a, h, 0) != VC_OK) FAIL("repeat hangup");
    }
    printf("  repeat dial : OK (3 rounds)\n");

    /* 等回调线程把状态事件派发完 */
    SLEEP_MS(300);

    vc_engine_destroy(b);
    vc_engine_destroy(a);
    vc_engine_destroy(NULL); /* NULL 安全 */

    printf("smoke test done\n");
    return 0;
}
