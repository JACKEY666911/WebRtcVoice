/*
 * statemachine_test.cpp —— 呼叫状态机全迁移单测
 *
 * 穷举 6 状态 × 11 事件 = 66 组合：
 *   - 迁移表内组合：Handle 返回 true、目标状态正确、回调携带 (from,to,ev)；
 *   - 表外组合：Handle 返回 false、状态不变、无回调。
 * 另验证完整呼叫生命周期路径（主叫/被叫/超时/失败/拒接/占线/反复拨挂）。
 */
#include "core/call_statemachine.h"

#include <cstdio>

using namespace vc;

namespace {

struct Expected {
    VCCallState from;
    CallEvent ev;
    VCCallState to;
};

/* 与 call_statemachine.cpp 迁移表一致 */
constexpr Expected kTable[] = {
    {VC_STATE_IDLE, CallEvent::MakeCall, VC_STATE_CALLING},
    {VC_STATE_IDLE, CallEvent::IncomingCall, VC_STATE_RINGING},
    {VC_STATE_CALLING, CallEvent::RemoteAnswer, VC_STATE_CONNECTING},
    {VC_STATE_RINGING, CallEvent::LocalAnswer, VC_STATE_CONNECTING},
    {VC_STATE_CONNECTING, CallEvent::IceConnected, VC_STATE_CONNECTED},
    {VC_STATE_CALLING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_CONNECTING, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_CONNECTED, CallEvent::Hangup, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Reject, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Busy, VC_STATE_CLOSED},
    {VC_STATE_CALLING, CallEvent::Timeout, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Timeout, VC_STATE_CLOSED},
    {VC_STATE_CALLING, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_RINGING, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_CONNECTING, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_CONNECTED, CallEvent::Failure, VC_STATE_CLOSED},
    {VC_STATE_CLOSED, CallEvent::Reset, VC_STATE_IDLE},
};

constexpr CallEvent kAllEvents[] = {
    CallEvent::MakeCall,    CallEvent::IncomingCall, CallEvent::RemoteAnswer,
    CallEvent::LocalAnswer, CallEvent::IceConnected, CallEvent::Hangup,
    CallEvent::Reject,      CallEvent::Busy,         CallEvent::Timeout,
    CallEvent::Failure,     CallEvent::Reset,
};

constexpr VCCallState kAllStates[] = {
    VC_STATE_IDLE, VC_STATE_CALLING, VC_STATE_RINGING,
    VC_STATE_CONNECTING, VC_STATE_CONNECTED, VC_STATE_CLOSED,
};

const Expected* Lookup(VCCallState from, CallEvent ev) {
    for (const auto& t : kTable) {
        if (t.from == from && t.ev == ev) {
            return &t;
        }
    }
    return nullptr;
}

int g_fail = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        ++g_fail;
    }
}

/* 把状态机置于指定状态（走合法路径，失败即测试自身错误） */
bool GotoState(CallStateMachine& sm, VCCallState target) {
    switch (target) {
    case VC_STATE_IDLE: return true;
    case VC_STATE_CALLING: return sm.Handle(CallEvent::MakeCall);
    case VC_STATE_RINGING: return sm.Handle(CallEvent::IncomingCall);
    case VC_STATE_CONNECTING:
        return sm.Handle(CallEvent::MakeCall) && sm.Handle(CallEvent::RemoteAnswer);
    case VC_STATE_CONNECTED:
        return sm.Handle(CallEvent::MakeCall) && sm.Handle(CallEvent::RemoteAnswer) &&
               sm.Handle(CallEvent::IceConnected);
    case VC_STATE_CLOSED:
        return sm.Handle(CallEvent::MakeCall) && sm.Handle(CallEvent::Hangup);
    }
    return false;
}

} // namespace

int main() {
    printf("WebRtcVoice state machine test\n");

    /* ---- 1. 穷举 66 组合 ---- */
    int valid = 0, invalid = 0;
    for (VCCallState from : kAllStates) {
        for (CallEvent ev : kAllEvents) {
            CallStateMachine sm;
            if (!GotoState(sm, from)) {
                printf("FAIL: cannot reach state %d\n", static_cast<int>(from));
                ++g_fail;
                continue;
            }
            const Expected* exp = Lookup(from, ev);

            int cb_count = 0;
            VCCallState cb_from = VC_STATE_IDLE, cb_to = VC_STATE_IDLE;
            CallEvent cb_ev = CallEvent::MakeCall;
            sm.SetStateChangedCallback(
                [&](VCCallState f, VCCallState t, CallEvent e) {
                    ++cb_count;
                    cb_from = f;
                    cb_to = t;
                    cb_ev = e;
                });

            const bool ok = sm.Handle(ev);
            if (exp != nullptr) {
                ++valid;
                Check(ok, "valid transition should succeed");
                Check(sm.State() == exp->to, "transition target mismatch");
                Check(cb_count == 1, "callback should fire once");
                Check(cb_from == from && cb_to == exp->to && cb_ev == ev,
                      "callback args mismatch");
            } else {
                ++invalid;
                Check(!ok, "invalid transition should be rejected");
                Check(sm.State() == from, "state must not change on rejected event");
                Check(cb_count == 0, "no callback on rejected event");
            }
        }
    }
    printf("  exhaustive: %d valid + %d invalid combos checked\n", valid, invalid);
    if (valid != static_cast<int>(sizeof(kTable) / sizeof(kTable[0]))) {
        printf("FAIL: valid combo count mismatch\n");
        ++g_fail;
    }

    /* ---- 2. 完整生命周期路径 ---- */
    { /* 主叫成功全路径 */
        CallStateMachine sm;
        Check(sm.Handle(CallEvent::MakeCall) && sm.State() == VC_STATE_CALLING, "caller path 1");
        Check(sm.Handle(CallEvent::RemoteAnswer) && sm.State() == VC_STATE_CONNECTING,
              "caller path 2");
        Check(sm.Handle(CallEvent::IceConnected) && sm.State() == VC_STATE_CONNECTED,
              "caller path 3");
        Check(sm.Handle(CallEvent::Hangup) && sm.State() == VC_STATE_CLOSED, "caller path 4");
        Check(sm.Handle(CallEvent::Reset) && sm.State() == VC_STATE_IDLE, "caller path 5");
    }
    { /* 被叫成功全路径 */
        CallStateMachine sm;
        Check(sm.Handle(CallEvent::IncomingCall) && sm.State() == VC_STATE_RINGING,
              "callee path 1");
        Check(sm.Handle(CallEvent::LocalAnswer) && sm.State() == VC_STATE_CONNECTING,
              "callee path 2");
        Check(sm.Handle(CallEvent::IceConnected) && sm.State() == VC_STATE_CONNECTED,
              "callee path 3");
        Check(sm.Handle(CallEvent::Failure) && sm.State() == VC_STATE_CLOSED, "callee path 4");
        Check(sm.Handle(CallEvent::Reset) && sm.State() == VC_STATE_IDLE, "callee path 5");
    }
    { /* 拒接 / 占线 / 超时 / 未建立即失败 */
        CallStateMachine sm;
        sm.Handle(CallEvent::IncomingCall);
        Check(sm.Handle(CallEvent::Reject) && sm.State() == VC_STATE_CLOSED, "reject");
        sm.Handle(CallEvent::Reset);
        sm.Handle(CallEvent::IncomingCall);
        Check(sm.Handle(CallEvent::Busy) && sm.State() == VC_STATE_CLOSED, "busy");
        sm.Handle(CallEvent::Reset);
        sm.Handle(CallEvent::MakeCall);
        Check(sm.Handle(CallEvent::Timeout) && sm.State() == VC_STATE_CLOSED, "timeout");
        sm.Handle(CallEvent::Reset);
        sm.Handle(CallEvent::MakeCall);
        Check(sm.Handle(CallEvent::Failure) && sm.State() == VC_STATE_CLOSED, "failure");
        sm.Handle(CallEvent::Reset);
        sm.Handle(CallEvent::IncomingCall);
        Check(sm.Handle(CallEvent::Failure) && sm.State() == VC_STATE_CLOSED,
              "incoming init failure");
    }
    { /* 反复拨挂 10 轮 */
        CallStateMachine sm;
        for (int i = 0; i < 10; i++) {
            Check(sm.Handle(CallEvent::MakeCall) && sm.Handle(CallEvent::RemoteAnswer) &&
                      sm.Handle(CallEvent::IceConnected) && sm.Handle(CallEvent::Hangup) &&
                      sm.Handle(CallEvent::Reset),
                  "repeat dial round");
        }
    }

    if (g_fail == 0) {
        printf("state machine test done: ALL PASS\n");
        return 0;
    }
    printf("state machine test FAILED: %d issues\n", g_fail);
    return 1;
}
