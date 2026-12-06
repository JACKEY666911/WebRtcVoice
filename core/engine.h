#pragma once

#include "webrtc_voice.h"

#include "audio/media_pipeline.h"
#include "common/callback_thread.h"
#include "core/call_statemachine.h"
#include "transport/rtc_transport.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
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
class Engine {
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
    /* 本端判定当前通话失败（如对端 busy/reject）：不发送 hangup，只走失败回调与清理 */
    int FailCall(VCCallHandle call, int reason);
    int SetMute(VCCallHandle call, int mute);
    int SetVolume(int level);

    /* 音频设备自检（与通话互斥）：采集 -> APM -> 播放，验证麦克风/扬声器接入 */
    int StartSelfTest(int enable_ns, int enable_agc);
    int StopSelfTest();
    int GetAudioLevels(int* capture_level, int* render_level);

    /* 信令注入与喂入 */
    int SetSignaling(const VCSignaling* sig);
    /* 由信令适配器上报连接状态，触发 on_signaling_conn（审计 P2-13） */
    int SetSignalingConnected(int connected);
    int OnIncomingCall(const char* peer_id, const char* sdp, VCCallHandle* out);
    int OnRemoteSdp(VCCallHandle call, const char* sdp);
    int OnRemoteIce(VCCallHandle call, const char* cand);

    /* 统计 */
    int GetStats(VCCallHandle call, VCNetStats* out);

    /* RtcTransport::Listener 适配器：每次通话新建，携带 transport 代次。
     * 运行在 libdatachannel 处理线程；不得阻塞、不得直接取 mutex_。
     * 旧 transport 排队/在途的事件因代次不匹配而被丢弃，避免串到新通话。 */
    class CallListener : public RtcTransport::Listener {
    public:
        CallListener(Engine* engine, uint64_t gen) : engine_(engine), gen_(gen) {}
        void OnIceState(VCIceState state) override;
        void OnIceCandidate(const std::string& candidate) override;
        void OnConnected() override;
        void OnRtpPacket(const uint8_t* data, std::size_t len) override;
        void OnDisconnected() override;

    private:
        Engine* engine_;
        uint64_t gen_;
    };

    /* 以下 *Locked 方法在回调线程上执行，须持有 mutex_ */
    void HandleIceStateLocked(VCIceState state);
    void HandleConnectedLocked();
    void HandleDisconnectedLocked();
    void PostIceState(VCIceState state);
    void PostCallFailed(int errcode);

    void PostCallState(VCCallState state);
    void FinishCallLocked(); /* closed -> idle 复位，调用方须持有 mutex_ */

    /* 通话终止唯一出口（持锁调用）：先失效并摘除管线指针 -> 关闭 transport
     * （join 网络线程，确保在途 OnRtpPacket 已结束）-> 再销毁管线 -> 释放监听器。
     * 该顺序是 P0-1（OnRtpPacket 与管线析构竞争）的结构性保证。 */
    void StopCallLocked();
    /* 失败终止：状态机 Failure -> on_call_failed -> StopCallLocked -> Finish。 */
    void FailCallLocked(int errcode);
    /* 持锁快照信令参数，投递到回调线程发送 hangup（避免持锁调用用户回调）。 */
    void PostHangupLocked(int reason);

    /* 媒体链路。StartMediaLocked 须持 mutex_；编解码/APM/音频设备不可用时
     * 返回错误码，调用方须终止通话。 */
    int StartMediaLocked();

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
    std::unique_ptr<CallListener> listener_;
    std::atomic<uint64_t> transport_gen_{0}; /* transport 代次：丢弃旧 transport 的迟到事件 */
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
    bool selftest_active_ = false; /* 自检占用 pipeline_，与通话互斥 */
};

} // namespace vc
