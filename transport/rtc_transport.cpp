/*
 * rtc_transport.cpp —— libdatachannel 传输封装
 *
 * 当前实现（局域网 host 直连）：
 *   - PeerConnection + 音频 Track（mid="audio"，Opus/48000，RFC 7587 PT=111）；
 *   - SDP offer/answer 生成与远端设置、ICE 候选交换；
 *   - ICE 状态映射为 VCIceState 经 Listener 上抛（Engine 侧再投递回调线程）；
 *   - 统计：RTT 取 libdatachannel rtt()，丢包/抖动由接收侧 RTP 头解析估算。
 *
 * 依赖 libdatachannel（CMake 必需，缺失 configure 报错）。
 */
#include "transport/rtc_transport.h"

#include "common/logger.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <random>

namespace vc {
namespace {

/* 全局初始化引用计数：首个 Create 预热，最后一个 Close 清理全局线程池 */
std::mutex g_ldc_mu;
int g_ldc_refs = 0;

void GlobalRef() {
    std::lock_guard<std::mutex> lk(g_ldc_mu);
    if (g_ldc_refs++ == 0) {
        rtc::Preload();
    }
}

void GlobalUnref() {
    std::lock_guard<std::mutex> lk(g_ldc_mu);
    if (--g_ldc_refs == 0) {
        rtc::Cleanup().wait();
    }
}

VCIceState MapIceState(rtc::PeerConnection::IceState s) {
    switch (s) {
    case rtc::PeerConnection::IceState::New: return VC_ICE_NEW;
    case rtc::PeerConnection::IceState::Checking: return VC_ICE_CHECKING;
    case rtc::PeerConnection::IceState::Connected: return VC_ICE_CONNECTED;
    case rtc::PeerConnection::IceState::Completed: return VC_ICE_COMPLETED;
    case rtc::PeerConnection::IceState::Disconnected: return VC_ICE_DISCONNECTED;
    case rtc::PeerConnection::IceState::Failed: return VC_ICE_FAILED;
    case rtc::PeerConnection::IceState::Closed: return VC_ICE_CLOSED;
    }
    return VC_ICE_NEW;
}

uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

} // namespace

struct RtcTransport::Impl {
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> track;
    std::atomic<Listener*> listener{nullptr};
    bool global_ref = false;

    /* 接收侧 RTP 统计：seq 跟踪仅 libdatachannel 处理线程访问；
     * 计数用原子，供控制/回调线程读 */
    std::atomic<uint32_t> rx_packets{0};
    std::atomic<uint32_t> rx_lost{0};
    std::atomic<int> jitter_ms_i{0};
    bool has_seq = false;
    uint16_t last_seq = 0;
    uint32_t seq_cycles = 0;   /* 序号回绕累计 */
    bool has_rtp = false;
    uint32_t last_rtp_ts = 0;
    int64_t last_arrival_ms = 0;
    double jitter_acc = 0.0;

    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<uint64_t> tx_bytes{0};

    /* 码率窗口（仅 GetStats 调用线程访问） */
    std::chrono::steady_clock::time_point last_stats_tp{};
    uint64_t last_bytes_sent = 0;
    bool has_stats_window = false;

    /* 解析 RTP 头（RFC 3550 简化版）估算丢包与抖动 */
    void OnIncomingRtp(const uint8_t* data, std::size_t len) {
        if (len < 12 || (data[0] >> 6) != 2) {
            return; /* 非 RTPv2，忽略 */
        }
        const uint16_t seq = ReadBe16(data + 2);
        const uint32_t ts = ReadBe32(data + 4);

        if (!has_seq) {
            has_seq = true;
            last_seq = seq;
        } else {
            const int16_t delta = static_cast<int16_t>(seq - last_seq);
            if (delta > 0) {
                if (seq < last_seq) {
                    seq_cycles += 65536u; /* 序号回绕 */
                }
                /* 跳号视为丢包（乱序到达会补回，不做重排） */
                if (delta > 1) {
                    rx_lost.fetch_add(static_cast<uint32_t>(delta - 1),
                                      std::memory_order_relaxed);
                }
                last_seq = seq;
            }
        }
        rx_packets.fetch_add(1, std::memory_order_relaxed);

        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        if (has_rtp) {
            /* Opus 48kHz：timestamp 差 / 48 = 帧间隔（ms） */
            const double ts_ms =
                static_cast<double>(static_cast<uint32_t>(ts - last_rtp_ts)) / 48.0;
            const double d = std::fabs(static_cast<double>(now - last_arrival_ms) - ts_ms);
            jitter_acc += (d - jitter_acc) / 16.0; /* RFC 3550 指数平滑 */
            jitter_ms_i.store(static_cast<int>(jitter_acc), std::memory_order_relaxed);
        }
        has_rtp = true;
        last_rtp_ts = ts;
        last_arrival_ms = now;
    }
};

RtcTransport::RtcTransport() = default;
RtcTransport::~RtcTransport() { Close(); }

bool RtcTransport::IsOpen() const {
    return impl_ && impl_->pc && impl_->track && impl_->track->isOpen();
}

int RtcTransport::Create(const VCConfig& cfg, Listener* listener) {
    if (impl_ && impl_->pc) {
        return VC_ERR_INVALID_STATE; /* 已创建 */
    }
    if (listener == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    impl_->listener.store(listener);

    try {
        GlobalRef();
        impl_->global_ref = true;

        rtc::Configuration conf;
        /* 留空走 host 直连；填 stun_url/turn_url 即启用 STUN/TURN */
        if (cfg.stun_url != nullptr && cfg.stun_url[0] != '\0') {
            conf.iceServers.emplace_back(cfg.stun_url);
        }
        if (cfg.turn_url != nullptr && cfg.turn_url[0] != '\0') {
            rtc::IceServer server(cfg.turn_url); // 解析 "turn:host:port" 形式
            server.username = cfg.turn_user != nullptr ? cfg.turn_user : "";
            server.password = cfg.turn_pass != nullptr ? cfg.turn_pass : "";
            conf.iceServers.push_back(std::move(server));
        }
        /* 控制面驱动协商与候选收集，避免自动协商抢发 answer */
        conf.disableAutoNegotiation = true;
        conf.disableAutoGathering = true;

        impl_->pc = std::make_shared<rtc::PeerConnection>(conf);

        /* 音频 Track：mid="audio"，Opus 48kHz PT=111（RFC 7587） */
        rtc::Description::Audio audio("audio", rtc::Description::Direction::SendRecv);
        audio.addOpusCodec(111, "minptime=10;useinbandfec=1");
        impl_->track = impl_->pc->addTrack(audio);

        Impl* impl = impl_.get();
        impl_->track->onMessage([impl](rtc::message_variant data) {
            auto* bin = std::get_if<rtc::binary>(&data);
            if (bin == nullptr) {
                return;
            }
            const uint8_t* p = reinterpret_cast<const uint8_t*>(bin->data());
            impl->OnIncomingRtp(p, bin->size());
            if (Listener* l = impl->listener.load()) {
                l->OnRtpPacket(p, bin->size());
            }
        });

        impl_->pc->onIceStateChange([impl](rtc::PeerConnection::IceState s) {
            if (Listener* l = impl->listener.load()) {
                l->OnIceState(MapIceState(s));
            }
        });

        impl_->pc->onLocalCandidate([impl](rtc::Candidate cand) {
            if (Listener* l = impl->listener.load()) {
                /* 传 "candidate:..." 行（不含 a= 前缀），便于 JSON 信令透传 */
                l->OnIceCandidate(cand.candidate());
            }
        });

        impl_->pc->onStateChange([impl](rtc::PeerConnection::State s) {
            Listener* l = impl->listener.load();
            if (l == nullptr) {
                return;
            }
            switch (s) {
            case rtc::PeerConnection::State::Connected:
                l->OnConnected();
                break;
            case rtc::PeerConnection::State::Failed:
                l->OnIceState(VC_ICE_FAILED);
                l->OnDisconnected();
                break;
            case rtc::PeerConnection::State::Disconnected:
                l->OnDisconnected();
                break;
            default:
                break;
            }
        });

        VC_LOGI("RtcTransport created");
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("RtcTransport::Create failed: %s", e.what());
        impl_->track.reset();
        impl_->pc.reset();
        if (impl_->global_ref) {
            GlobalUnref();
            impl_->global_ref = false;
        }
        impl_->listener.store(nullptr);
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::CreateOffer(std::string& sdp) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    try {
        impl_->pc->setLocalDescription(rtc::Description::Type::Offer);
        auto ld = impl_->pc->localDescription();
        if (!ld) {
            return VC_ERR_INTERNAL;
        }
        sdp = std::string(*ld);
        impl_->pc->gatherLocalCandidates();
        VC_LOGI("local offer generated, len=%zu", sdp.size());
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("CreateOffer failed: %s", e.what());
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::CreateAnswer(std::string& sdp) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    try {
        impl_->pc->setLocalDescription(rtc::Description::Type::Answer);
        auto ld = impl_->pc->localDescription();
        if (!ld) {
            return VC_ERR_INTERNAL;
        }
        sdp = std::string(*ld);
        impl_->pc->gatherLocalCandidates();
        VC_LOGI("local answer generated, len=%zu", sdp.size());
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("CreateAnswer failed: %s", e.what());
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::RestartIce(std::string& new_offer) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    try {
        /* 生成新 ICE ufrag/pwd（RFC 8445 ICE restart 语义） */
        std::random_device rd;
        auto rnd = [&rd](int n) {
            static const char kAlpha[] =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
            std::string s;
            for (int i = 0; i < n; i++) {
                s += kAlpha[rd() % (sizeof(kAlpha) - 1)];
            }
            return s;
        };
        rtc::LocalDescriptionInit init;
        init.iceUfrag = rnd(8);
        init.icePwd = rnd(24);
        impl_->pc->setLocalDescription(rtc::Description::Type::Unspec, std::move(init));
        auto ld = impl_->pc->localDescription();
        if (!ld) {
            return VC_ERR_INTERNAL;
        }
        new_offer = std::string(*ld);
        impl_->pc->gatherLocalCandidates();
        VC_LOGI("ICE restart: new offer generated, len=%zu", new_offer.size());
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("RestartIce failed: %s", e.what());
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::SetRemoteSdp(const std::string& sdp, bool as_offer) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    try {
        rtc::Description desc(sdp, as_offer ? rtc::Description::Type::Offer
                                            : rtc::Description::Type::Answer);
        impl_->pc->setRemoteDescription(std::move(desc));
        VC_LOGI("remote %s set, len=%zu", as_offer ? "offer" : "answer", sdp.size());
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("SetRemoteSdp failed: %s", e.what());
        return VC_ERR_INVALID_ARG;
    }
}

int RtcTransport::AddRemoteIceCandidate(const std::string& candidate) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    try {
        rtc::Candidate cand(candidate, "audio");
        impl_->pc->addRemoteCandidate(std::move(cand));
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGW("AddRemoteIceCandidate failed: %s", e.what());
        return VC_ERR_INVALID_ARG;
    }
}

int RtcTransport::SendRtpPacket(const uint8_t* data, std::size_t len) {
    if (!impl_ || !impl_->track) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (!impl_->track->isOpen()) {
        return VC_ERR_INVALID_STATE; /* DTLS/SRTP 未就绪 */
    }
    try {
        impl_->track->send(reinterpret_cast<const std::byte*>(data), len);
        impl_->tx_bytes.fetch_add(len, std::memory_order_relaxed);
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGW("SendRtpPacket failed: %s", e.what());
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::GetStats(VCNetStats* out) {
    if (out == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    std::memset(out, 0, sizeof(*out));

    /* RTT：libdatachannel 的 rtt()/bytesSent() 仅经 SctpTransport（DataChannel）提供，
     * 纯媒体通道拿不到。当前留 0，待接 RTCP SR/RR 后计算。 */
    if (auto rtt = impl_->pc->rtt()) {
        out->rtt_ms = static_cast<int>(rtt->count());
    }

    /* 丢包 / 抖动：接收侧 RTP 头估算 */
    const uint32_t expected = impl_->rx_packets + impl_->rx_lost;
    if (expected > 0) {
        out->packet_loss = static_cast<float>(impl_->rx_lost) / static_cast<float>(expected);
    }
    out->jitter_ms = impl_->jitter_ms_i.load(std::memory_order_relaxed);

    /* 发送码率：自计数 tx_bytes 差分窗口（bytesSent 对纯媒体通道恒为 0） */
    const uint64_t sent = impl_->tx_bytes.load(std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now();
    if (impl_->has_stats_window) {
        const double dt = std::chrono::duration<double>(now - impl_->last_stats_tp).count();
        if (dt > 0.01 && sent >= impl_->last_bytes_sent) {
            out->bitrate_kbps =
                static_cast<int>((sent - impl_->last_bytes_sent) * 8.0 / dt / 1000.0);
        }
    }
    impl_->last_stats_tp = now;
    impl_->last_bytes_sent = sent;
    impl_->has_stats_window = true;

    /* 粗略 MOS 估算（E-model 简化，系数待实测校准） */
    double mos = 4.5 - 15.0 * out->packet_loss - out->jitter_ms / 120.0 -
                 out->rtt_ms / 1500.0;
    if (mos < 1.0) {
        mos = 1.0;
    }
    if (mos > 4.5) {
        mos = 4.5;
    }
    out->mos = static_cast<float>(mos);
    return VC_OK;
}

void RtcTransport::Close() {
    if (!impl_) {
        return;
    }
    /* 先摘 listener：Close 返回后保证不再触发任何回调 */
    impl_->listener.store(nullptr);
    try {
        if (impl_->pc) {
            impl_->pc->close();
        }
    } catch (const std::exception& e) {
        VC_LOGW("RtcTransport close: %s", e.what());
    }
    /* 析构 PeerConnection 会 join 其处理线程，此后无在途回调 */
    impl_->track.reset();
    impl_->pc.reset();
    if (impl_->global_ref) {
        GlobalUnref();
        impl_->global_ref = false;
    }
}

} // namespace vc

