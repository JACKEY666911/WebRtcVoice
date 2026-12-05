#pragma once

#include "webrtc_voice.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vc {

// libdatachannel 传输封装：
//   - PeerConnection 生命周期、SDP / ICE；
//   - RTP 音频 Track 收发；
//   - 统计采集（RTT / 丢包 / 抖动 -> VCNetStats）。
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

    /* 创建 PeerConnection + 音频 Track（cfg 提供 STUN/TURN，留空走 host 直连） */
    int Create(const VCConfig& cfg, Listener* listener);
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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vc
