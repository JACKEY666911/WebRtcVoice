/*
 * engine_p2_test.c —— 引擎防御性回归
 *
 * 覆盖：
 *   - 未注入信令（或 send_offer 为空）时 vc_make_call 必须返回 VC_ERR_INVALID_STATE；
 *   - 超长 peer_id 返回 VC_ERR_INVALID_ARG；
 *   - vc_set_signaling_connected 触发 on_signaling_conn。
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

static volatile int g_signaling_connected = -1;
static volatile int g_failed_code = 0;
static volatile int g_last_state = -1;

static void OnSignalingConn(int connected, void* ud) {
    (void)ud;
    g_signaling_connected = connected;
}

static void OnCallFailed(VCCallHandle call, int errcode, void* ud) {
    (void)call;
    (void)ud;
    g_failed_code = errcode;
}

static void OnCallState(VCCallHandle call, int state, void* ud) {
    (void)call;
    (void)ud;
    g_last_state = state;
}

static int FakeSendOffer(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    (void)sdp;
    (void)ud;
    return VC_OK;
}

int main(void) {
    printf("WebRtcVoice engine regression test\n");

    VCConfig cfg = {0};
    VCEngine* e = vc_engine_create(&cfg);
    if (e == NULL) {
        printf("FAIL: engine create\n");
        return 1;
    }
    VCCallbacks cb = {0};
    cb.on_signaling_conn = OnSignalingConn;
    cb.on_call_failed = OnCallFailed;
    cb.on_call_state = OnCallState;
    if (vc_engine_init(e, &cb) != VC_OK) {
        printf("FAIL: engine init\n");
        vc_engine_destroy(e);
        return 1;
    }

    VCCallHandle h = 0;

    /* 未注入信令：不得静默进入 calling */
    int rc = vc_make_call(e, "peer", &h);
    if (rc != VC_ERR_INVALID_STATE) {
        printf("FAIL: make_call without signaling rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }

    /* 超长 peer_id */
    char big[300];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    rc = vc_make_call(e, big, &h);
    if (rc != VC_ERR_INVALID_ARG) {
        printf("FAIL: oversized peer_id rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }

    /* 注入了信令结构但 send_offer 为空：仍不能拨号 */
    VCSignaling sig = {0};
    if (vc_set_signaling(e, &sig) != VC_OK) {
        printf("FAIL: set_signaling\n");
        vc_engine_destroy(e);
        return 1;
    }
    rc = vc_make_call(e, "peer", &h);
    if (rc != VC_ERR_INVALID_STATE) {
        printf("FAIL: make_call with empty signaling rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }

    /* 信令连接状态回调 */
    if (vc_set_signaling_connected(e, 1) != VC_OK) {
        printf("FAIL: set_signaling_connected\n");
        vc_engine_destroy(e);
        return 1;
    }
    for (int i = 0; i < 100 && g_signaling_connected < 0; ++i) {
        SLEEP_MS(10);
    }
    if (g_signaling_connected != 1) {
        printf("FAIL: on_signaling_conn(1) not delivered\n");
        vc_engine_destroy(e);
        return 1;
    }
    vc_set_signaling_connected(e, 0);
    for (int i = 0; i < 100 && g_signaling_connected != 0; ++i) {
        SLEEP_MS(10);
    }
    if (g_signaling_connected != 0) {
        printf("FAIL: on_signaling_conn(0) not delivered\n");
        vc_engine_destroy(e);
        return 1;
    }

    /* vc_fail_call：对端 busy/reject 语义，直接失败回调 + 清理，不回发 hangup */
    VCSignaling sig2 = {0};
    sig2.send_offer = FakeSendOffer;
    if (vc_set_signaling(e, &sig2) != VC_OK) {
        printf("FAIL: set_signaling(valid)\n");
        vc_engine_destroy(e);
        return 1;
    }
    vc_set_signaling_connected(e, 1);
    VCCallHandle h2 = 0;
    rc = vc_make_call(e, "peer2", &h2);
    if (rc != VC_OK) {
        printf("FAIL: make_call valid rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }
    rc = vc_fail_call(e, h2, VC_ERR_SIG_BUSY);
    if (rc != VC_OK) {
        printf("FAIL: fail_call rc=%d\n", rc);
        vc_engine_destroy(e);
        return 1;
    }
    for (int i = 0; i < 200 && g_failed_code == 0; ++i) {
        SLEEP_MS(10);
    }
    if (g_failed_code != VC_ERR_SIG_BUSY) {
        printf("FAIL: on_call_failed code=%d\n", g_failed_code);
        vc_engine_destroy(e);
        return 1;
    }
    for (int i = 0; i < 200 && g_last_state != VC_STATE_IDLE; ++i) {
        SLEEP_MS(10);
    }
    if (g_last_state != VC_STATE_IDLE) {
        printf("FAIL: state after fail_call=%d\n", g_last_state);
        vc_engine_destroy(e);
        return 1;
    }
    if (vc_fail_call(e, h2, VC_ERR_SIG_BUSY) != VC_ERR_INVALID_STATE) {
        printf("FAIL: fail_call on idle should be INVALID_STATE\n");
        vc_engine_destroy(e);
        return 1;
    }

    vc_engine_destroy(e);
    printf("engine_p2: OK\n");
    return 0;
}
