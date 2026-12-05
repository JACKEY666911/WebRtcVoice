/*
 * webrtc_voice.h —— WebRtcVoice 对外唯一 C ABI 头文件
 *
 * 本文件是对外接口的权威定义。
 *
 * 约定：
 *   1. 命名：函数 vc_ 前缀 + snake_case；类型 VC 前缀 + PascalCase；字符串一律 UTF-8。
 *   2. 返回值：所有 int 返回值均为错误码（见 enum VCError），0=成功，负值=失败。
 *   3. 内存：调用方传入的字符串库内部拷贝，返回后即可释放；
 *      回调内传出的字符串仅在回调期间有效，需保留请自行拷贝。
 *   4. 线程：控制类 API 内部加锁、线程安全，可在任意线程调用；
 *      回调内禁止阻塞、禁止同步调用引擎阻塞式 API。
 *   5. 生命周期：vc_engine_create -> vc_engine_init ->（使用）-> vc_engine_destroy。
 *   6. ABI 兼容：同一 MAJOR 内接口只增不改，新接口以追加方式加入。
 */
#ifndef WEBRTC_VOICE_H
#define WEBRTC_VOICE_H

#include <stdint.h>

/* ------------------------------------------------------------------------
 * 符号导出宏 VC_API
 *   - 动态库构建：库侧由 CMake 定义 WEBRTC_VOICE_EXPORTS；
 *   - 静态库构建：使用方与库侧定义 WEBRTC_VOICE_STATIC，VC_API 置空。
 * ------------------------------------------------------------------------ */
#if defined(WEBRTC_VOICE_STATIC)
#define VC_API
#elif defined(_WIN32)
#if defined(WEBRTC_VOICE_EXPORTS)
#define VC_API __declspec(dllexport)
#else
#define VC_API __declspec(dllimport)
#endif
#else
#if defined(WEBRTC_VOICE_EXPORTS) && defined(__GNUC__)
#define VC_API __attribute__((visibility("default")))
#else
#define VC_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 句柄与配置
 * ========================================================================== */

typedef struct VCEngine VCEngine; /* 不透明引擎句柄 */
typedef uint32_t VCCallHandle;    /* 通话句柄（单路约束下同时仅一个有效） */

typedef struct {
    const char* stun_url;        /* 留空走 host 直连；填 "stun:..." 启用 */
    const char* turn_url;        /* 留空走 host 直连；填 "turn:..." 启用 */
    const char* turn_user;
    const char* turn_pass;
    int         codec_priority;  /* 0=Opus 1=G711 */
    int         enable_aec;      /* 回声消除 */
    int         enable_ns;       /* 噪声抑制 */
    int         enable_agc;      /* 自动增益 */
    /* 超时/重连等可调参数（均有默认值） */
    int         ring_timeout_ms; /* 响铃超时，默认 30000 */
    int         ice_timeout_ms;  /* ICE 连接超时，默认 15000 */
    int         reserved[8];     /* 预留，保证 ABI 稳定 */
} VCConfig;

/* ==========================================================================
 * 错误码体系
 * ========================================================================== */

enum VCError {
    VC_OK = 0,

    /* 通用错误 -1 ~ -99 */
    VC_ERR_INVALID_ARG       = -1,   /* 参数非法 */
    VC_ERR_INVALID_STATE     = -2,   /* 当前状态不允许该调用 */
    VC_ERR_NOT_INITIALIZED   = -3,   /* 引擎未初始化 */
    VC_ERR_ALREADY_EXISTS    = -4,   /* 已有通话（单路约束下重复呼叫） */
    VC_ERR_NO_MEMORY         = -5,   /* 内存不足 */
    VC_ERR_INTERNAL          = -6,   /* 内部错误 */
    VC_ERR_NOT_SUPPORTED     = -7,   /* 功能不支持 */
    VC_ERR_TIMEOUT           = -8,   /* 通用超时 */

    /* 信令错误 -100 ~ -199 */
    VC_ERR_SIG_CONNECT       = -100, /* 连接信令服务器失败 */
    VC_ERR_SIG_AUTH          = -101, /* 登录/鉴权失败 */
    VC_ERR_SIG_SEND          = -102, /* 信令发送失败 */
    VC_ERR_SIG_PEER_OFFLINE  = -103, /* 对端离线 */
    VC_ERR_SIG_REJECTED      = -104, /* 对端拒接 */
    VC_ERR_SIG_BUSY          = -105, /* 对端占线 */
    VC_ERR_SIG_NO_ANSWER     = -106, /* 呼叫无应答超时 */

    /* 媒体错误 -200 ~ -299 */
    VC_ERR_MEDIA_CODEC       = -200, /* 编解码器初始化失败 */
    VC_ERR_MEDIA_DEVICE_OPEN = -201, /* 音频设备打开失败 */
    VC_ERR_MEDIA_DEVICE_LOST = -202, /* 音频设备丢失/拔出 */
    VC_ERR_MEDIA_APM         = -203, /* APM 初始化失败 */

    /* 网络错误 -300 ~ -399 */
    VC_ERR_NET_ICE_FAILED    = -300, /* ICE 连接失败 */
    VC_ERR_NET_DTLS_FAILED   = -301, /* DTLS 握手失败 */
    VC_ERR_NET_SRTP          = -302, /* SRTP 错误 */
    VC_ERR_NET_DISCONNECTED  = -303  /* 通话连接断开 */
};
typedef enum VCError VCError;

/* ==========================================================================
 * 呼叫状态、事件枚举
 * ========================================================================== */

/* 呼叫状态 */
enum VCCallState {
    VC_STATE_IDLE = 0,
    VC_STATE_CALLING,
    VC_STATE_RINGING,
    VC_STATE_CONNECTING,
    VC_STATE_CONNECTED,
    VC_STATE_CLOSED
};
typedef enum VCCallState VCCallState;

/* ICE 细粒度状态 */
enum VCIceState {
    VC_ICE_NEW = 0,
    VC_ICE_CHECKING,
    VC_ICE_CONNECTED,
    VC_ICE_COMPLETED,
    VC_ICE_DISCONNECTED,
    VC_ICE_FAILED,
    VC_ICE_CLOSED
};
typedef enum VCIceState VCIceState;

/* 音频设备事件 */
enum VCAudioDeviceEvent {
    VC_DEV_CAPTURE_LOST = 0, /* 采集设备丢失 */
    VC_DEV_RENDER_LOST,      /* 播放设备丢失 */
    VC_DEV_SWITCHED,         /* 默认设备切换 */
    VC_DEV_RECOVERED         /* 设备恢复 */
};
typedef enum VCAudioDeviceEvent VCAudioDeviceEvent;

/* ==========================================================================
 * 统计与质量指标（须先于 VCCallbacks 声明）
 * ========================================================================== */

typedef struct {
    int   rtt_ms;             /* 往返时延 */
    float packet_loss;        /* 丢包率 0~1 */
    int   jitter_ms;          /* 抖动 */
    int   bitrate_kbps;       /* 当前码率 */
    float mos;                /* 估计 MOS 1~5 */
    int   audio_level_local;  /* 本地音量 0-9 */
    int   audio_level_remote; /* 远端音量 0-9 */
} VCNetStats;

/* ==========================================================================
 * 回调结构（唯一权威定义）
 * 覆盖 呼叫 / 连接子状态 / 媒体质量 / 设备 / 信令连接 五类反馈。
 * 派发规则：所有回调在单一“回调线程”上串行触发，不重入。
 * ========================================================================== */

typedef struct {
    /* —— 呼叫状态 —— */
    void (*on_call_state)(VCCallHandle call, int state, void* ud);
    void (*on_incoming_call)(VCCallHandle call, const char* peer_id, void* ud);
    void (*on_call_failed)(VCCallHandle call, int errcode, void* ud); /* 用 VCError 错误码 */

    /* —— 连接子状态 —— */
    void (*on_ice_state)(VCCallHandle call, int ice_state, void* ud);
    void (*on_signaling_conn)(int connected, void* ud); /* 与信令服务器连接状态 */

    /* —— 媒体与质量 —— */
    void (*on_audio_level)(VCCallHandle call, int local, int remote, void* ud); /* 0-9 */
    void (*on_network_quality)(VCCallHandle call, const VCNetStats* stats, void* ud);

    /* —— 设备事件 —— */
    void (*on_audio_device)(int event, void* ud);

    void* user_data;
} VCCallbacks;

/* ==========================================================================
 * 信令注入结构
 * ========================================================================== */

typedef struct {
    int (*send_offer)(const char* peer, const char* sdp, void* ud);
    int (*send_answer)(const char* peer, const char* sdp, void* ud);
    int (*send_ice)(const char* peer, const char* candidate, void* ud);
    int (*send_hangup)(const char* peer, int reason, void* ud);
    void* user_data;
} VCSignaling;

/* ==========================================================================
 * 日志
 * ========================================================================== */

enum VCLogLevel {
    VC_LOG_VERBOSE = 0,
    VC_LOG_DEBUG,
    VC_LOG_INFO,
    VC_LOG_WARN,
    VC_LOG_ERROR,
    VC_LOG_NONE
};
typedef enum VCLogLevel VCLogLevel;

typedef void (*VCLogCallback)(int level, const char* msg, void* ud);

/* ==========================================================================
 * 引擎生命周期
 * ========================================================================== */

VC_API VCEngine* vc_engine_create(const VCConfig* cfg);
VC_API int       vc_engine_init(VCEngine* e, const VCCallbacks* cb);
VC_API void      vc_engine_destroy(VCEngine* e); /* 传 NULL 安全；内部停止所有线程并回收资源 */
VC_API const char* vc_version(void);

/* ==========================================================================
 * 错误码描述
 * ========================================================================== */

VC_API const char* vc_error_string(int code);

/* ==========================================================================
 * 呼叫控制（同一时间一路）
 * ========================================================================== */

VC_API int vc_make_call(VCEngine* e, const char* peer_id, VCCallHandle* out);
VC_API int vc_answer(VCEngine* e, VCCallHandle call);
VC_API int vc_hangup(VCEngine* e, VCCallHandle call, int reason);
VC_API int vc_set_mute(VCEngine* e, VCCallHandle call, int mute);
VC_API int vc_set_volume(VCEngine* e, int level); /* 播放音量 0-100 */

/* ==========================================================================
 * 信令注入（关键扩展点）
 * 库不关心信令怎么传；对端信令到达时喂回引擎。
 * ========================================================================== */

VC_API int vc_set_signaling(VCEngine* e, const VCSignaling* sig);

/* 通话建立过程中的对端 SDP / ICE 喂入（主叫收到 answer 等） */
VC_API int vc_on_remote_sdp(VCEngine* e, VCCallHandle call, const char* sdp);
VC_API int vc_on_remote_ice(VCEngine* e, VCCallHandle call, const char* cand);

/* 追加接口（对外接口只增不改）：被叫来电喂入。
 * 来电需携带主叫身份用于 on_incoming_call 上报，而 vc_on_remote_sdp 无 peer 参数，
 * 故来电单独走本接口；通话建立后的 SDP 仍走 vc_on_remote_sdp。
 * 非 idle 状态收到来电返回 VC_ERR_SIG_BUSY（占线约束）。 */
VC_API int vc_on_incoming_call(VCEngine* e, const char* peer_id, const char* sdp,
                               VCCallHandle* out);

/* ==========================================================================
 * 统计查询与日志诊断
 * ========================================================================== */

VC_API int vc_get_stats(VCEngine* e, VCCallHandle call, VCNetStats* out);

VC_API int vc_set_log_level(VCEngine* e, int level);      /* VCLogLevel */
VC_API int vc_set_log_callback(VCEngine* e, VCLogCallback cb, void* ud);
VC_API int vc_set_log_file(VCEngine* e, const char* path); /* 可选，落盘 */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* WEBRTC_VOICE_H */
