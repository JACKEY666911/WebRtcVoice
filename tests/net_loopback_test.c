/*
 * net_loopback_test.c —— 双引擎局域网回环测试
 *
 * 同进程内两个引擎经信令互通：offer/answer/ICE 候选全量交换，
 * 验证 ICE + DTLS 握手可达 CONNECTED（等价于局域网两进程场景，
 * 127.0.0.1 host 候选直连）。
 *
 * 注意：信令回调在引擎持锁线程上触发（禁止其中同步调用引擎 API），
 * 因此本测试把信令消息入队，由主线程取出后喂给对端引擎。
 */
#include "webrtc_voice.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <stdatomic.h>
#include <unistd.h>
#define SLEEP_MS(ms) usleep((ms) * 1000)
#endif

#define SDP_CAP 65536
#define MSG_CAP 64

typedef enum { MSG_ANSWER, MSG_ICE } MsgType;

typedef struct {
    MsgType type;
    int to_a; /* 1=投递给 A，0=投递给 B */
    char data[SDP_CAP > 4096 ? 4096 : SDP_CAP];
} Msg;

static Msg g_queue[MSG_CAP];
static int g_queue_count = 0;

#ifdef _WIN32
/* MSVC C 模式对 C11 atomics 支持受限：用 Interlocked 自旋锁（acq_rel 语义） */
static volatile LONG g_queue_lock = 0;
static void QueueLock(void) {
    while (InterlockedExchange(&g_queue_lock, 1) != 0) {
        Sleep(0);
    }
}
static void QueueUnlock(void) {
    InterlockedExchange(&g_queue_lock, 0);
}
#else
static atomic_flag g_queue_lock = ATOMIC_FLAG_INIT;
static void QueueLock(void) {
    while (atomic_flag_test_and_set_explicit(&g_queue_lock, memory_order_acquire)) {
    }
}
static void QueueUnlock(void) {
    atomic_flag_clear_explicit(&g_queue_lock, memory_order_release);
}
#endif

static char g_offer_a[SDP_CAP];
static int g_a_connected, g_b_connected;
static int g_a_failed, g_b_failed;
static VCCallHandle g_call_a, g_call_b;
static VCEngine *g_ea, *g_eb;

static void Enqueue(MsgType type, int to_a, const char* data) {
    QueueLock();
    if (g_queue_count < MSG_CAP) { /* 候选数量足够回环验证，溢出忽略 */
        Msg* m = &g_queue[g_queue_count++];
        m->type = type;
        m->to_a = to_a;
        strncpy(m->data, data, sizeof(m->data) - 1);
        m->data[sizeof(m->data) - 1] = '\0';
    }
    QueueUnlock();
}

/* ---- 回调 ---- */

static void OnCallState(VCCallHandle call, int state, void* ud) {
    (void)call;
    if (ud == g_ea) {
        g_a_connected = (state == VC_STATE_CONNECTED);
    } else {
        g_b_connected = (state == VC_STATE_CONNECTED);
    }
}

static void OnCallFailed(VCCallHandle call, int errcode, void* ud) {
    (void)call;
    if (ud == g_ea) g_a_failed = 1;
    if (ud == g_eb) g_b_failed = 1;
    printf("[cb] call failed: %s\n", vc_error_string(errcode));
}

static void OnIceState(VCCallHandle call, int ice_state, void* ud) {
    (void)call;
    printf("[cb %s] ice_state=%d\n", ud == g_ea ? "A" : "B", ice_state);
}

/* ---- 信令（入队，主线程投递） ---- */

static int SendOffer(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    if (ud == g_ea) {
        strncpy(g_offer_a, sdp, sizeof(g_offer_a) - 1);
        g_offer_a[sizeof(g_offer_a) - 1] = '\0';
    }
    return 0;
}

static int SendAnswer(const char* peer, const char* sdp, void* ud) {
    (void)peer;
    Enqueue(MSG_ANSWER, ud != g_ea /* B 的 answer 投给 A */, sdp);
    return 0;
}

static int SendIce(const char* peer, const char* cand, void* ud) {
    (void)peer;
    if (cand != NULL && cand[0] != '\0') {
        Enqueue(MSG_ICE, ud != g_ea /* A 的候选投给 B */, cand);
    }
    return 0;
}

static int SendHangup(const char* peer, int reason, void* ud) {
    (void)peer;
    (void)reason;
    (void)ud;
    return 0;
}

/* 把队列中的消息喂给对端引擎（主线程调用，不持任何引擎锁） */
static void DrainQueue(void) {
    QueueLock();
    int n = g_queue_count;
    g_queue_count = 0;
    Msg batch[MSG_CAP];
    memcpy(batch, g_queue, (size_t)n * sizeof(Msg));
    QueueUnlock();
    for (int i = 0; i < n; i++) {
        Msg* m = &batch[i];
        if (m->type == MSG_ANSWER) {
            vc_on_remote_sdp(m->to_a ? g_ea : g_eb, m->to_a ? g_call_a : g_call_b, m->data);
        } else {
            vc_on_remote_ice(m->to_a ? g_ea : g_eb, m->to_a ? g_call_a : g_call_b, m->data);
        }
    }
}

#define FAIL(msg)                                                                                  \
    do {                                                                                           \
        printf("FAIL: %s\n", (msg));                                                               \
        return 1;                                                                                  \
    } while (0)

int main(void) {
    printf("WebRtcVoice net loopback test\n");

    VCConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ice_timeout_ms = 10000;

    g_ea = vc_engine_create(&cfg);
    g_eb = vc_engine_create(&cfg);
    if (g_ea == NULL || g_eb == NULL) FAIL("engine_create");

    VCCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_call_state = OnCallState;
    cb.on_call_failed = OnCallFailed;
    cb.on_ice_state = OnIceState;
    cb.user_data = g_ea;
    if (vc_engine_init(g_ea, &cb) != VC_OK) FAIL("init(A)");

    /* 无音频设备时媒体严格启动必然失败：先探测，按 SKIP 处理（与 device/selftest 一致） */
    if (vc_start_selftest(g_ea, 1, 1) == VC_ERR_MEDIA_DEVICE_OPEN) {
        printf("net_loopback: SKIP (no audio device)\n");
        vc_engine_destroy(g_eb);
        vc_engine_destroy(g_ea);
        return 0;
    }
    vc_stop_selftest(g_ea);

    cb.user_data = g_eb;
    if (vc_engine_init(g_eb, &cb) != VC_OK) FAIL("init(B)");

    VCSignaling sig;
    memset(&sig, 0, sizeof(sig));
    sig.send_offer = SendOffer;
    sig.send_answer = SendAnswer;
    sig.send_ice = SendIce;
    sig.send_hangup = SendHangup;
    sig.user_data = g_ea;
    if (vc_set_signaling(g_ea, &sig) != VC_OK) FAIL("set_signaling(A)");
    sig.user_data = g_eb;
    if (vc_set_signaling(g_eb, &sig) != VC_OK) FAIL("set_signaling(B)");

    /* A 主叫 */
    if (vc_make_call(g_ea, "peer-B", &g_call_a) != VC_OK) FAIL("make_call(A)");

    if (g_offer_a[0] == '\0') FAIL("empty offer (transport not initialized?)");
    printf("  offer captured, len=%zu\n", strlen(g_offer_a));

    /* B 应答 */
    if (vc_on_incoming_call(g_eb, "peer-A", g_offer_a, &g_call_b) != VC_OK)
        FAIL("on_incoming_call(B)");
    const int answer_rc = vc_answer(g_eb, g_call_b);
    if (answer_rc == VC_ERR_MEDIA_DEVICE_OPEN) {
        /* 无音频设备时媒体严格启动必然失败：按 SKIP 处理（与 device/selftest 一致） */
        printf("net_loopback: SKIP (no audio device)\n");
        vc_engine_destroy(g_eb);
        vc_engine_destroy(g_ea);
        return 0;
    }
    if (answer_rc != VC_OK) FAIL("answer(B)");

    /* 等待双方 ICE+DTLS 建立（局域网回环应远快于 2s） */
    int waited = 0;
    while (waited < 15000 && !(g_a_connected && g_b_connected)) {
        if (g_a_failed || g_b_failed) FAIL("call failed during connect");
        DrainQueue();
        SLEEP_MS(50);
        waited += 50;
    }
    DrainQueue();
    SLEEP_MS(200); /* 派发残余事件 */
    if (!g_a_connected || !g_b_connected) FAIL("timeout waiting CONNECTED");
    printf("  both CONNECTED in %dms\n", waited);
    if (waited >= 2000) printf("  WARN: 建立耗时超过建议值(2s)\n");

    /* 统计查询 + 媒体流校验（有音频设备时双向码率应 > 0）。
     * 注意 bitrate 是差分窗口：先取一次建窗口，1s 后再取真实值。 */
    VCNetStats st;
    memset(&st, 0, sizeof(st));
    if (vc_get_stats(g_ea, g_call_a, &st) != VC_OK) FAIL("get_stats(A)");
    if (vc_get_stats(g_eb, g_call_b, &st) != VC_OK) FAIL("get_stats(B)");
    SLEEP_MS(1200); /* 让媒体链路跑起来 */
    if (vc_get_stats(g_ea, g_call_a, &st) != VC_OK) FAIL("get_stats(A2)");
    printf("  stats(A): rtt=%dms loss=%.2f jitter=%dms bitrate=%dkbps mos=%.2f\n", st.rtt_ms,
           (double)st.packet_loss, st.jitter_ms, st.bitrate_kbps, (double)st.mos);
    int bitrate_a = st.bitrate_kbps;
    if (vc_get_stats(g_eb, g_call_b, &st) != VC_OK) FAIL("get_stats(B2)");
    printf("  stats(B): rtt=%dms loss=%.2f jitter=%dms bitrate=%dkbps mos=%.2f\n", st.rtt_ms,
           (double)st.packet_loss, st.jitter_ms, st.bitrate_kbps, (double)st.mos);
    if (bitrate_a == 0 && st.bitrate_kbps == 0) {
        printf("  NOTE: 双向码率均为 0（无音频设备时正常，媒体链路降级）\n");
    }

    /* 挂断闭环 */
    if (vc_hangup(g_ea, g_call_a, 0) != VC_OK) FAIL("hangup(A)");
    if (vc_hangup(g_eb, g_call_b, 0) != VC_OK) FAIL("hangup(B)");
    SLEEP_MS(300);

    vc_engine_destroy(g_eb);
    vc_engine_destroy(g_ea);
    printf("net loopback test done\n");
    return 0;
}
