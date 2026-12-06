#pragma once

#include "webrtc_voice.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vc {

// libdatachannel 传输封装：
//   - PeerConnection 生命周期、SDP / ICE；
//   - RTP 音频 Track 收发（PT/mid 从协商结果动态获取）；
//   - RTCP SR/RR（libdatachannel 媒体处理器）与统计采集。
// 依赖 libdatachannel（CMake 必需，缺失 configure 报错）。
class RtcTransport {
public:
    // 传输事件：实现侧须投递到回调线程，不得直接触发用户回调。
    // 注意：回调运行在 libdatachannel 处理线程上，实现方不得在其中阻塞。
    struct Listener {
        virtual ~Listener() = default;
        virtual void OnIceState(VCIceState state) = 0;
        virtual void OnIceCandidate(const std::string& candidate) = 0;
        /* ICE+DTLS 传输面就绪（PeerConnection State::Connected），Engine 据此迁移 connected */
        virtual void OnConnected() = 0;
        virtual void OnRtpPacket(const uint8_t* data, std::size_t len) = 0;
        virtual void OnDisconnected() = 0;
    };

    RtcTransport();
    virtual ~RtcTransport();

    RtcTransport(const RtcTransport&) = delete;
    RtcTransport& operator=(const RtcTransport&) = delete;

    /* 创建 PeerConnection（cfg 提供 STUN/TURN，留空走 host 直连）。
     * as_answerer=false：主叫，立即创建本地音频 Track 用于 offer；
     * as_answerer=true ：被叫，Track 在 SetRemoteSdp(offer) 时按远端 mid/PT 自动创建。 */
    int Create(const VCConfig& cfg, Listener* listener, bool as_answerer = false);
    int CreateOffer(std::string& sdp);
    int CreateAnswer(std::string& sdp);
    /* ICE restart（网络切换）：换 ICE ufrag/pwd 重新生成 offer，
     * 输出新 offer 供信令重发；对端收到后走 answer 重协商 */
    int RestartIce(std::string& new_offer);
    /* as_offer=true：被叫收到主叫 offer；as_offer=false：主叫收到被叫 answer */
    int SetRemoteSdp(const std::string& sdp, bool as_offer);
    int AddRemoteIceCandidate(const std::string& candidate);
    int SendRtpPacket(const uint8_t* data, std::size_t len);
    int GetStats(VCNetStats* out);
    void Close(); /* 幂等；返回后保证不再触发任何 Listener 回调 */
    bool IsOpen() const;

    /* 协商后的 Opus PT（优先远端描述，其次本地 Track），未协商时返回默认 111 */
    int NegotiatedPayloadType() const;
    /* 本端 RTP SSRC（媒体管线必须复用，RTCP SR 统计依赖一致） */
    uint32_t LocalSsrc() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace vc
