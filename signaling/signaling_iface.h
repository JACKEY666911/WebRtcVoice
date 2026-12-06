#pragma once

#include "webrtc_voice.h"

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace vc {

// 信令适配器内部接口。
// 核心库信令无关：发送经 vc_set_signaling() 注入的 VCSignaling 完成；
// 接收由宿主经 vc_on_incoming_call / vc_on_remote_sdp / vc_on_remote_ice 喂回引擎。
// 本接口是库内参考适配器（WebSocket+JSON）的抽象，不属于对外 C ABI。

// 接收侧汇点：由宿主/引擎侧实现
class SignalingSink {
public:
    virtual ~SignalingSink() = default;
    virtual void OnSignalingConnected(bool connected) = 0;
    /* 追加：鉴权结果（传输连通后由 login_ack 决定）；默认空实现保持既有实现兼容。
     * ok=false 时 code 为 VC_ERR_SIG_AUTH 或服务端返回码。 */
    virtual void OnSignalingAuth(bool ok, int code) {
        (void)ok;
        (void)code;
    }
    virtual void OnIncomingCall(const std::string& call_id, const std::string& from,
                                const std::string& sdp) = 0;
    virtual void OnRemoteAnswer(const std::string& call_id, const std::string& sdp) = 0;
    virtual void OnRemoteIce(const std::string& call_id, const std::string& candidate) = 0;
    virtual void OnRemoteHangup(const std::string& call_id, int reason) = 0;
    virtual void OnRemoteBusy(const std::string& call_id) = 0;
    /* 追加：对端拒接（VC_ERR_SIG_REJECTED 语义） */
    virtual void OnRemoteReject(const std::string& call_id) = 0;
};

// 信令通道：由参考适配器（signaling_adapter_ws.cpp）实现
class SignalingChannel {
public:
    virtual ~SignalingChannel() = default;

    virtual int Connect(const std::string& url, const std::string& user_id,
                        const std::string& token) = 0;
    virtual void Disconnect() = 0;

    virtual int SendOffer(const std::string& call_id, const std::string& to,
                          const std::string& sdp) = 0;
    virtual int SendAnswer(const std::string& call_id, const std::string& to,
                           const std::string& sdp) = 0;
    virtual int SendIce(const std::string& call_id, const std::string& to,
                        const std::string& candidate) = 0;
    virtual int SendHangup(const std::string& call_id, const std::string& to,
                           int reason) = 0;
    virtual int SendBusy(const std::string& call_id, const std::string& to) = 0;
    /* 拒接（默认实现返回发送失败，保持既有自定义通道兼容） */
    virtual int SendReject(const std::string& call_id, const std::string& to) {
        (void)call_id;
        (void)to;
        return VC_ERR_SIG_SEND;
    }

    virtual void SetSink(SignalingSink* sink) = 0;
};

// 参考适配器工厂（WebSocket+JSON 消息表）
std::unique_ptr<SignalingChannel> CreateWsSignalingAdapter();

// 引擎桥接（与引擎接线）：
//   - 发送侧：把 VCSignaling 的 peer 语义映射为 callId 交给 SignalingChannel；
//   - 接收侧：实现 SignalingSink，把对端消息喂回 vc_on_* 系列接口。
// 宿主用法：
//   auto ch = CreateWsSignalingAdapter();
//   EngineBridge bridge(engine, ch.get());   // 自动 SetSink
//   vc_set_signaling(engine, bridge.MakeSignaling());
//   ch->Connect(url, user_id, token);
class EngineBridge : public SignalingSink {
public:
    EngineBridge(VCEngine* engine, SignalingChannel* channel);
    ~EngineBridge() override;

    EngineBridge(const EngineBridge&) = delete;
    EngineBridge& operator=(const EngineBridge&) = delete;

    /* 返回可直接 vc_set_signaling() 的桥接结构（生命周期与本对象一致） */
    const VCSignaling* MakeSignaling();

    /* 发送侧实现（由 VCSignaling 静态入口转调） */
    int SendOfferImpl(const std::string& peer, const std::string& sdp);
    int SendAnswerImpl(const std::string& peer, const std::string& sdp);
    int SendIceImpl(const std::string& peer, const std::string& cand);
    int SendHangupImpl(const std::string& peer, int reason);

    /* SignalingSink */
    void OnSignalingConnected(bool connected) override;
    void OnSignalingAuth(bool ok, int code) override;
    void OnIncomingCall(const std::string& call_id, const std::string& from,
                        const std::string& sdp) override;
    void OnRemoteAnswer(const std::string& call_id, const std::string& sdp) override;
    void OnRemoteIce(const std::string& call_id, const std::string& candidate) override;
    void OnRemoteHangup(const std::string& call_id, int reason) override;
    void OnRemoteBusy(const std::string& call_id) override;
    void OnRemoteReject(const std::string& call_id) override;

private:
    std::string CallIdForPeer(const std::string& peer);
    void MapPeerCall(const std::string& peer, const std::string& call_id);
    /* 通话结束时清理 peer/call/handle 映射，避免 callId 无限增长与陈旧映射（审计 P1-3） */
    void ClearCall(const std::string& call_id);
    VCCallHandle HandleForCall(const std::string& call_id);

    VCEngine* engine_;
    SignalingChannel* channel_;
    std::mutex mu_;
    std::unordered_map<std::string, std::string> peer_to_call_;
    std::unordered_map<std::string, std::string> call_to_peer_;
    std::unordered_map<std::string, VCCallHandle> call_to_handle_;
    VCSignaling sig_ = {};
};

} // namespace vc
