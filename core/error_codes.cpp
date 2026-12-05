/*
 * error_codes.cpp —— vc_error_string 实现
 */
#include "webrtc_voice.h"

extern "C" VC_API const char* vc_error_string(int code) {
    switch (code) {
    case VC_OK:
        return "成功";

    /* 通用错误 -1 ~ -99 */
    case VC_ERR_INVALID_ARG:
        return "参数非法";
    case VC_ERR_INVALID_STATE:
        return "当前状态不允许该调用";
    case VC_ERR_NOT_INITIALIZED:
        return "引擎未初始化";
    case VC_ERR_ALREADY_EXISTS:
        return "已有通话（单路约束下重复呼叫）";
    case VC_ERR_NO_MEMORY:
        return "内存不足";
    case VC_ERR_INTERNAL:
        return "内部错误";
    case VC_ERR_NOT_SUPPORTED:
        return "功能不支持";
    case VC_ERR_TIMEOUT:
        return "通用超时";

    /* 信令错误 -100 ~ -199 */
    case VC_ERR_SIG_CONNECT:
        return "连接信令服务器失败";
    case VC_ERR_SIG_AUTH:
        return "登录/鉴权失败";
    case VC_ERR_SIG_SEND:
        return "信令发送失败";
    case VC_ERR_SIG_PEER_OFFLINE:
        return "对端离线";
    case VC_ERR_SIG_REJECTED:
        return "对端拒接";
    case VC_ERR_SIG_BUSY:
        return "对端占线";
    case VC_ERR_SIG_NO_ANSWER:
        return "呼叫无应答超时";

    /* 媒体错误 -200 ~ -299 */
    case VC_ERR_MEDIA_CODEC:
        return "编解码器初始化失败";
    case VC_ERR_MEDIA_DEVICE_OPEN:
        return "音频设备打开失败";
    case VC_ERR_MEDIA_DEVICE_LOST:
        return "音频设备丢失/拔出";
    case VC_ERR_MEDIA_APM:
        return "APM 初始化失败";

    /* 网络错误 -300 ~ -399 */
    case VC_ERR_NET_ICE_FAILED:
        return "ICE 连接失败";
    case VC_ERR_NET_DTLS_FAILED:
        return "DTLS 握手失败";
    case VC_ERR_NET_SRTP:
        return "SRTP 错误";
    case VC_ERR_NET_DISCONNECTED:
        return "通话连接断开";

    default:
        return "未知错误";
    }
}
