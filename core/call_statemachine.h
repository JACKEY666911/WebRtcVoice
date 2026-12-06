#pragma once

#include "webrtc_voice.h"

#include <functional>

namespace vc {

// 呼叫状态机事件
enum class CallEvent {
    MakeCall,     // idle -> calling（主叫发起）
    IncomingCall, // idle -> ringing（被叫来电）
    RemoteAnswer, // calling -> connecting（主叫收到 answer）
    LocalAnswer,  // ringing -> connecting（被叫接听）
    IceConnected, // connecting -> connected（ICE+DTLS 建立）
    Hangup,       // 活动状态 -> closed（挂断）
    Reject,       // ringing -> closed（拒接）
    Busy,         // ringing -> closed（占线）
    Timeout,      // calling/ringing -> closed（响铃/无应答超时）
    Failure,      // 活动状态 -> closed（ICE/DTLS/媒体失败）
    Reset,        // closed -> idle（通话结束后复位）
};

// 呼叫状态机：只负责状态迁移的合法性判定与执行，不含任何媒体/信令动作；
// 动作由 Engine 在迁移成功后执行。本类自身不加锁，由 Engine 的锁保护。
class CallStateMachine {
public:
    using StateChangedCallback =
        std::function<void(VCCallState from, VCCallState to, CallEvent ev)>;

    CallStateMachine() = default;

    VCCallState State() const { return state_; }

    /* 尝试迁移：当前状态不允许该事件时返回 false（调用方应返回 VC_ERR_INVALID_STATE） */
    bool Handle(CallEvent ev);

    void SetStateChangedCallback(StateChangedCallback cb) { on_changed_ = std::move(cb); }

    /* 强制回到 idle 且不派发回调：仅用于引擎销毁/重新初始化时清理残留状态 */
    void ResetToIdle() { state_ = VC_STATE_IDLE; }

private:
    VCCallState state_ = VC_STATE_IDLE;
    StateChangedCallback on_changed_;
};

} // namespace vc
