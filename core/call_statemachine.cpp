#include "core/call_statemachine.h"

namespace vc {
namespace {

struct Transition {
    VCCallState from;
    CallEvent ev;
    VCCallState to;
};

// 状态迁移表
//   idle ──主叫──► calling ─┐
//     ▲                     ├──► connecting(ICE+DTLS) ──► connected ──► closed
//     └──被叫──► ringing ───┘                                │
//                 └──拒接/超时──► closed                      └──挂断──► closed
constexpr Transition kTransitions[] = {
    /* 建立路径 */
    {VC_STATE_IDLE, CallEvent::MakeCall, VC_STATE_CALLING},
    {VC_STATE_IDLE, CallEvent::IncomingCall, VC_STATE_RINGING},
    {VC_STATE_CALLING, CallEvent::RemoteAnswer, VC_STATE_CONNECTING},
    {VC_STATE_RINGING, CallEvent::LocalAnswer, VC_STATE_CONNECTING},
    {VC_STATE_CONNECTING, CallEvent::IceConnected, VC_STATE_CONNECTED},

    /* 结束路径：挂断 */
    {VC_STATE_CALLING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_CONNECTING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_CONNECTED, CallEvent::Hangup, VC_STATE_CLOSED},

    /* 结束路径：被叫侧拒接 / 占线 */
    {VC_STATE_RINGING, CallEvent::Reject, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Busy, VC_STATE_CLOSED},

    /* 结束路径：超时（响铃无应答等） */
    {VC_STATE_CALLING, CallEvent::Timeout, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Timeout, VC_STATE_CLOSED},

    /* 结束路径：失败（ICE/DTLS/媒体，进入 connecting 后的超时也走此事件） */
    {VC_STATE_CALLING, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Failure, VC_STATE_CLOSED}, /* 来电初始化失败（传输/SDP） */
    {VC_STATE_CONNECTING, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_CONNECTED, CallEvent::Failure, VC_STATE_CLOSED},

    /* 复位：closed -> idle（通话结束后回到初始状态） */
    {VC_STATE_CLOSED, CallEvent::Reset, VC_STATE_IDLE},
};

} // namespace

bool CallStateMachine::Handle(CallEvent ev) {
    for (const auto& t : kTransitions) {
        if (t.from == state_ && t.ev == ev) {
            const VCCallState from = state_;
            state_ = t.to;
            if (on_changed_) {
                on_changed_(from, state_, ev);
            }
            return true;
        }
    }
    return false;
}

} // namespace vc
