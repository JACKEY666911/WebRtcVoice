#pragma once

#include "webrtc_voice.h"

#include "audio/media_pipeline.h"
#include "common/callback_thread.h"
#include "core/call_statemachine.h"
#include "transport/rtc_transport.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace vc {

// 引擎内部实现（C 接口 VCEngine 的 PIMPL 目标侧）。
// 完整实现：生命周期 / 状态机 / 回调派发 / 媒体链路 / 超时定时器 /
// ICE restart 触发均已接真实 transport、pipeline 与信令发送。
// 所有公开方法内部加锁，可在任意线程调用。
class Engine : public RtcTransport::Listener {
public:
    explicit Engine(const VCConfig* cfg);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    int Init(const VCCallbacks* cb);
    void Shutdown(); /* 幂等 */

    /* 呼叫控制 */
    int MakeCall(const char* peer_id, VCCallHandle* out);
    int Answer(VCCallHandle call);
    int Hangup(VCCallHandle call, int reason);
    int SetMute(VCCallHandle call, int mute);
    int SetVolume(int level);

    /* 信令注入与喂入 */
    int SetSignaling(const VCSignaling* sig);
    int OnIncomingCall(const char* peer_id, const char* sdp, VCCallHandle* out);
    int OnRemoteSdp(VCCallHandle call, const char* sdp);
    int OnRemoteIce(VCCallHandle call, const char* cand);

    /* 统计 */
    int GetStats(VCCallHandle call, VCNetStats* out);

    /* RtcTransport::Listener：运行在 libdatachannel 处理线程。
     * 约束：不得阻塞、不得直接取 mutex_（会与持锁调用 Close 的线程死锁），
     * 一律投递到回调线程串行处理。 */
    void OnIceState(VCIceState state) override;
    void OnIceCandidate(const std::string& candidate) override;
    void OnConnected() override;
    void OnRtpPacket(const uint8_t* data, std::size_t len) override;
    void OnDisconnected() override;

    /* 以下 *Locked 方法在回调线程上执行，须持有 mutex_ */
    void HandleIceStateLocked(VCIceState state);
    void HandleConnectedLocked();
    void HandleDisconnectedLocked();
    void SendIceLocked(const std::string& candidate);
    void PostIceState(VCIceState state);
    void PostCallFailed(int errcode);

    void PostCallState(VCCallState state);
    void FinishCallLocked(); /* closed -> idle 复位，调用方须持有 mutex_ */

    /* 媒体链路。StartMediaLocked/StopMediaLocked 须持 mutex_；
     * 停止顺序：先摘 pipeline_raw_，再关 transport（join 网络线程），最后停管线。 */
    void StartMediaLocked();
    void StopMediaLocked();

    /* 超时与周期上报：定时器线程只投递回调线程处理 */
    void TimerLoop();
    void HandleRingTimeoutLocked();
    void HandleIceTimeoutLocked();
    void HandleStatsTickLocked();

    std::thread timer_thread_;
    std::mutex timer_mu_;
    std::condition_variable timer_cv_;
    bool timer_stop_ = false;
    std::atomic<int64_t> ring_deadline_ms_{0};
    std::atomic<int64_t> ice_deadline_ms_{0};

    std::unique_ptr<RtcTransport> transport_;
    bool transport_active_ = false;
    bool ice_restarting_ = false; /* 断线后 ICE restart 进行中 */
    std::unique_ptr<MediaPipeline> pipeline_;
    std::atomic<MediaPipeline*> pipeline_raw_{nullptr};

    std::mutex mutex_;
    bool initialized_ = false;

    /* 配置（字符串深拷贝，生命周期与引擎一致） */
    VCConfig config_ = {};
    std::string stun_url_;
    std::string turn_url_;
    std::string turn_user_;
    std::string turn_pass_;

    VCCallbacks callbacks_ = {};
    VCSignaling signaling_ = {};
    bool has_signaling_ = false;

    CallbackThread callback_thread_;
    CallStateMachine sm_;

    VCCallHandle current_call_ = 0;
    VCCallHandle next_call_handle_ = 0;
    std::string peer_id_;
    bool muted_ = false;
    int volume_ = 100;
};

} // namespace vc
