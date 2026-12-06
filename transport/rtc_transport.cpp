/*
 * rtc_transport.cpp —— libdatachannel 传输封装
 *
 * 当前实现（局域网 host 直连）：
 *   - PeerConnection + 音频 Track；
 *     主叫：本地 offer 固定协商 Opus（PT=111，mid="audio"）；
 *     被叫：SetRemoteSdp(offer) 时由 libdatachannel 按远端 mid/PT 自动建 Track；
 *   - PT 与 mid 均从协商结果动态获取，不再硬编码进 RTP/ICE 路径；
 *   - RTCP：Track 挂 RtcpReceivingSession + RtcpSrReporter，收 RR/发 SR，
 *     由 MediaHandler 吞掉 RTCP，onMessage 只交付 RTP（审计 P2-1/P2-2）；
 *   - 统计：RFC 3550 接收序号算法（乱序/重复/回绕），RTT 取 RR 的 LSR/DLSR。
 *
 * 依赖 libdatachannel（CMake 必需，缺失 configure 报错）。
 */
#include "transport/rtc_transport.h"

#include "common/logger.h"
#include "transport/rtp_packet.h"

#include <rtc/rtc.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

namespace vc {
namespace {

constexpr size_t kMaxSdpLen = 256 * 1024;
constexpr size_t kMaxCandidateLen = 4 * 1024;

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
    bool last = false;
    {
        std::lock_guard<std::mutex> lk(g_ldc_mu);
        last = (--g_ldc_refs == 0);
    }
    /* Cleanup 会 join libdatachannel 线程：绝不能在持有 g_ldc_mu 时执行，
     * 否则回调线程内的销毁会与下一次 Create 互相等待（审计 P2-6） */
    if (last) {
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

uint32_t MakeSsrc() {
    std::random_device rd;
    uint32_t v = (static_cast<uint32_t>(rd()) << 16) ^ rd();
    return v == 0 ? 1u : v;
}

/* 当前系统时间（NTP 64 位：高 32 位秒 + 低 32 位小数） */
uint64_t NowNtp() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const uint64_t secs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(now).count());
    const uint64_t usecs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now -
                                                              std::chrono::seconds(secs))
            .count());
    constexpr uint64_t kNtpOffset = 2208988800ULL; /* 1900 -> 1970 */
    return ((secs + kNtpOffset) << 32) | ((usecs << 32) / 1000000ULL);
}

/* 从媒体描述中找 Opus PT */
int OpusPayloadType(const rtc::Description::Media& media, int fallback) {
    for (int pt : media.payloadTypes()) {
        if (!media.hasPayloadType(pt)) {
            continue;
        }
        const auto* map = media.rtpMap(pt);
        if (map != nullptr && map->format == "opus") {
            return pt;
        }
    }
    return fallback;
}

} // namespace

struct RtcTransport::Impl : public std::enable_shared_from_this<RtcTransport::Impl> {
    /* RTCP 观测器：链在 RtcpReceivingSession/RtcpSrReporter 之后，
     * incomingChain 中先于它们执行，可在 RR 被吞掉前计算 RTT（P2-2） */
    class RtcpObserver final : public rtc::MediaHandler {
    public:
        explicit RtcpObserver(std::weak_ptr<Impl> impl) : impl_(std::move(impl)) {}

        void incoming(rtc::message_vector& messages,
                      const rtc::message_callback& /*send*/) override {
            auto self = impl_.lock();
            if (!self) {
                return;
            }
            for (const auto& msg : messages) {
                if (!msg || msg->type != rtc::Message::Control ||
                    msg->size() < sizeof(rtc::RtcpHeader)) {
                    continue;
                }
                const auto* header = reinterpret_cast<const rtc::RtcpHeader*>(msg->data());
                if (header->payloadType() != 201 /* RR */ ||
                    header->lengthInBytes() > msg->size()) {
                    continue;
                }
                const auto* rr = reinterpret_cast<const rtc::RtcpRr*>(msg->data());
                const int count = header->reportCount();
                if (msg->size() < rtc::RtcpRr::SizeWithReportBlocks(static_cast<uint8_t>(count))) {
                    continue;
                }
                /* NTP 中间 32 位（LSR 的表示形式），用于 RTT 计算 */
                const uint32_t now_mid =
                    static_cast<uint32_t>((NowNtp() >> 16) & 0xFFFFFFFFu);
                for (int i = 0; i < count; i++) {
                    const auto* block = rr->getReportBlock(i);
                    if (block == nullptr) {
                        break;
                    }
                    const uint64_t lsr = block->getNTPOfSR();
                    if (lsr == 0) {
                        continue; /* 对端尚未收到本端 SR */
                    }
                    const uint32_t lsr_mid = static_cast<uint32_t>(lsr >> 16);
                    const uint32_t diff = now_mid - lsr_mid - block->delaySinceSR();
                    double rtt = static_cast<double>(static_cast<int32_t>(diff)) / 65536.0;
                    if (rtt < 0.0) {
                        rtt = 0.0;
                    }
                    if (rtt > 10.0) {
                        rtt = 10.0;
                    }
                    self->rtt_ms.store(static_cast<int>(std::lround(rtt * 1000.0)),
                                       std::memory_order_relaxed);
                }
            }
        }

    private:
        std::weak_ptr<Impl> impl_;
    };

    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> track;
    std::atomic<Listener*> listener{nullptr};
    bool global_ref = false;
    uint32_t local_ssrc = 0;
    std::atomic<bool> disconnected_notified{false};

    /* 被叫在 Track 建立前到达的候选，建立后按协商 mid 补挂（P1-2） */
    std::vector<std::string> pending_candidates;

    /* ICE restart 结果校验（P2-8） */
    bool restart_pending = false;
    std::string remote_ufrag;
    bool has_remote_ufrag = false;

    /* 接收侧统计：seq 跟踪仅 libdatachannel 处理线程访问；
     * 结果用原子发布，供控制/回调线程读取 */
    std::atomic<uint32_t> rx_packets{0};
    std::atomic<uint32_t> rx_expected{0};
    std::atomic<uint32_t> rx_lost{0};
    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<uint64_t> tx_bytes{0};
    std::atomic<int> rtt_ms{0};
    std::atomic<int> jitter_ms_i{0};

    /* RFC 3550 接收统计状态（仅处理线程） */
    bool stats_init = false;
    uint16_t stats_base_seq = 0;
    uint16_t stats_max_seq = 0;
    uint32_t stats_cycles = 0;
    uint32_t stats_received = 0;
    uint64_t seen_lo = 0; /* bit i = (max_seq - i) 已收到 */
    uint64_t seen_hi = 0;

    bool has_rtp = false;
    uint32_t last_rtp_ts = 0;
    int64_t last_arrival_ms = 0;
    double jitter_acc = 0.0;

    /* 码率窗口（仅 GetStats 调用线程访问，引擎侧串行） */
    std::chrono::steady_clock::time_point last_stats_tp{};
    uint64_t last_bytes_sent = 0;
    bool has_stats_window = false;

    void ShiftSeen(uint32_t n) {
        if (n >= 128) {
            seen_lo = seen_hi = 0;
        } else if (n >= 64) {
            seen_hi = seen_lo << (n - 64);
            seen_lo = 0;
        } else if (n > 0) {
            seen_hi = (seen_hi << n) | (seen_lo >> (64 - n));
            seen_lo <<= n;
        }
    }

    bool SeenBefore(uint32_t idx) const {
        return idx < 64 ? ((seen_lo >> idx) & 1u) != 0 : ((seen_hi >> (idx - 64)) & 1u) != 0;
    }

    void MarkSeen(uint32_t idx) {
        if (idx < 64) {
            seen_lo |= (uint64_t(1) << idx);
        } else if (idx < 128) {
            seen_hi |= (uint64_t(1) << (idx - 64));
        }
    }

    void PublishStats() {
        const uint32_t expected = stats_cycles + static_cast<uint32_t>(stats_max_seq) -
                                  static_cast<uint32_t>(stats_base_seq) + 1u;
        const uint32_t received = stats_received;
        rx_packets.store(received, std::memory_order_relaxed);
        rx_expected.store(expected, std::memory_order_relaxed);
        rx_lost.store(expected > received ? expected - received : 0,
                      std::memory_order_relaxed);
    }

    /* RFC 3550 序号跟踪：区分乱序/重复/回绕，迟到包回补丢失计数（P2-3） */
    void UpdateSeq(uint16_t seq) {
        constexpr uint32_t kSeqMod = 65536;
        constexpr uint16_t kMaxDropout = 3000;
        constexpr uint16_t kMaxMisorder = 100;

        if (!stats_init) {
            stats_init = true;
            stats_base_seq = stats_max_seq = seq;
            stats_cycles = 0;
            stats_received = 1;
            seen_lo = 1;
            seen_hi = 0;
            PublishStats();
            return;
        }

        const uint16_t udelta = static_cast<uint16_t>(seq - stats_max_seq);
        if (udelta < kMaxDropout) {
            if (udelta == 0) {
                return; /* 重复包 */
            }
            if (seq < stats_max_seq) {
                stats_cycles += kSeqMod; /* 序号回绕 */
            }
            ShiftSeen(udelta);
            seen_lo |= 1;
            stats_max_seq = seq;
            stats_received++;
        } else if (udelta <= static_cast<uint16_t>(kSeqMod - kMaxMisorder)) {
            /* 巨大跳变：视为对端重启，重新同步 */
            stats_base_seq = stats_max_seq = seq;
            stats_cycles = 0;
            stats_received = 1;
            seen_lo = 1;
            seen_hi = 0;
        } else {
            /* 乱序/迟到：落后 max_seq 不超过 kMaxMisorder */
            const uint16_t back = static_cast<uint16_t>(stats_max_seq - seq);
            if (back == 0) {
                return;
            }
            if (back < 128) {
                if (!SeenBefore(back)) {
                    MarkSeen(back);
                    stats_received++;
                }
            } else {
                stats_received++;
            }
        }
        PublishStats();
    }

    void UpdateJitter(uint32_t ts) {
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

    /* 解析 RTP 头更新统计；RTCP 与非法包直接跳过（P2-1） */
    void OnIncomingRtp(const uint8_t* data, std::size_t len) {
        if (data == nullptr || len < RtpPacket::kHeaderSize) {
            return;
        }
        if (RtpPacket::IsRtcp(data, len)) {
            return; /* RTCP 不参与 RTP 统计 */
        }
        uint16_t seq = 0;
        uint32_t ts = 0;
        if (!RtpPacket::ParseHeader(data, len, &seq, &ts, nullptr, nullptr, nullptr, nullptr,
                                    nullptr)) {
            return;
        }
        rx_bytes.fetch_add(len, std::memory_order_relaxed);
        UpdateSeq(seq);
        UpdateJitter(ts);
    }

    /* 挂接 Track：RTCP 处理器链 + 消息回调 + 补挂待处理候选 */
    void AttachTrack(const std::shared_ptr<rtc::Track>& t) {
        if (!t || track) {
            return;
        }

        const int pt = OpusPayloadType(t->description(), RtpPacket::kDefaultPayloadType);
        auto rtp_config = std::make_shared<rtc::RtpPacketizationConfig>(
            local_ssrc, "vc", static_cast<uint8_t>(pt & 0x7F), 48000);
        auto session = std::make_shared<rtc::RtcpReceivingSession>();
        auto sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_config);
        session->addToChain(sr_reporter);
        sr_reporter->addToChain(std::make_shared<RtcpObserver>(weak_from_this()));
        t->setMediaHandler(session);

        track = t;

        std::weak_ptr<Impl> weak = weak_from_this();
        t->onMessage([weak](rtc::message_variant data) {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            auto* bin = std::get_if<rtc::binary>(&data);
            if (bin == nullptr) {
                return;
            }
            const uint8_t* p = reinterpret_cast<const uint8_t*>(bin->data());
            const std::size_t n = bin->size();
            self->OnIncomingRtp(p, n);
            if (Listener* l = self->listener.load()) {
                l->OnRtpPacket(p, n);
            }
        });

        /* Track 建立后按协商 mid 补挂此前到达的候选 */
        const std::string mid = t->mid();
        auto pending = std::move(pending_candidates);
        pending_candidates.clear();
        for (const auto& cand : pending) {
            AddCandidate(cand, mid);
        }
    }

    int AddCandidate(const std::string& candidate, const std::string& mid) {
        try {
            pc->addRemoteCandidate(rtc::Candidate(candidate, mid));
            return VC_OK;
        } catch (const std::exception& e) {
            VC_LOGW("AddRemoteIceCandidate failed: %s", e.what());
            return VC_ERR_INVALID_ARG;
        }
    }
};

RtcTransport::RtcTransport() = default;
RtcTransport::~RtcTransport() { Close(); }

bool RtcTransport::IsOpen() const {
    return impl_ && impl_->pc && impl_->track && impl_->track->isOpen();
}

int RtcTransport::Create(const VCConfig& cfg, Listener* listener, bool as_answerer) {
    if (impl_) {
        return VC_ERR_INVALID_STATE; /* 已创建 */
    }
    if (listener == nullptr) {
        return VC_ERR_INVALID_ARG;
    }

    GlobalRef();
    auto impl = std::make_shared<Impl>();
    impl->global_ref = true;
    impl->local_ssrc = MakeSsrc();
    impl->listener.store(listener);

    try {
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

        impl->pc = std::make_shared<rtc::PeerConnection>(conf);

        if (!as_answerer) {
            /* 主叫：先建本地 Track（offer 使用 mid="audio" + Opus PT=111） */
            rtc::Description::Audio audio("audio", rtc::Description::Direction::SendRecv);
            audio.addOpusCodec(RtpPacket::kDefaultPayloadType,
                               "minptime=10;useinbandfec=1");
            impl->AttachTrack(impl->pc->addTrack(audio));
        }
        /* 被叫：远端 offer 到达时由 libdatachannel 按远端 mid/PT 自动建 Track */
        std::weak_ptr<Impl> weak = impl;
        impl->pc->onTrack([weak](std::shared_ptr<rtc::Track> t) {
            if (auto self = weak.lock()) {
                self->AttachTrack(t);
            }
        });

        impl->pc->onIceStateChange([weak](rtc::PeerConnection::IceState s) {
            if (auto self = weak.lock()) {
                if (Listener* l = self->listener.load()) {
                    l->OnIceState(MapIceState(s));
                }
            }
        });

        impl->pc->onLocalCandidate([weak](rtc::Candidate cand) {
            if (auto self = weak.lock()) {
                if (Listener* l = self->listener.load()) {
                    /* 传 "candidate:..." 行（不含 a= 前缀），便于 JSON 信令透传 */
                    l->OnIceCandidate(cand.candidate());
                }
            }
        });

        impl->pc->onStateChange([weak](rtc::PeerConnection::State s) {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            Listener* l = self->listener.load();
            if (l == nullptr) {
                return;
            }
            switch (s) {
            case rtc::PeerConnection::State::Connected:
                self->disconnected_notified.store(false, std::memory_order_relaxed);
                l->OnConnected();
                break;
            case rtc::PeerConnection::State::Disconnected:
            case rtc::PeerConnection::State::Failed:
            case rtc::PeerConnection::State::Closed:
                /* 正常关闭/失败/断开都收敛到唯一的 OnDisconnected（审计 P2-5）；
                 * ICE 状态变化会独立上报 Failed，避免重复失败链路 */
                if (!self->disconnected_notified.exchange(true, std::memory_order_relaxed)) {
                    l->OnDisconnected();
                }
                break;
            default:
                break;
            }
        });

        impl_ = std::move(impl);
        VC_LOGI("RtcTransport created (answerer=%d, ssrc=%u)", as_answerer ? 1 : 0,
                impl_->local_ssrc);
        return VC_OK;
    } catch (const std::exception& e) {
        VC_LOGE("RtcTransport::Create failed: %s", e.what());
        impl->listener.store(nullptr);
        impl->track.reset();
        impl->pc.reset();
        GlobalUnref();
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
        std::uniform_int_distribution<int> dist(0, 61);
        static const char kAlpha[] =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        auto rnd = [&](int n) {
            std::string s;
            for (int i = 0; i < n; i++) {
                s += kAlpha[dist(rd)];
            }
            return s;
        };
        rtc::LocalDescriptionInit init;
        init.iceUfrag = rnd(8);
        init.icePwd = rnd(24);
        impl_->restart_pending = true;
        impl_->pc->setLocalDescription(rtc::Description::Type::Offer, std::move(init));
        auto ld = impl_->pc->localDescription();
        if (!ld) {
            impl_->restart_pending = false;
            return VC_ERR_INTERNAL;
        }
        new_offer = std::string(*ld);
        impl_->pc->gatherLocalCandidates();
        VC_LOGI("ICE restart: new offer generated, len=%zu", new_offer.size());
        return VC_OK;
    } catch (const std::exception& e) {
        impl_->restart_pending = false;
        VC_LOGE("RestartIce failed: %s", e.what());
        return VC_ERR_INTERNAL;
    }
}

int RtcTransport::SetRemoteSdp(const std::string& sdp, bool as_offer) {
    if (!impl_ || !impl_->pc) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sdp.size() > kMaxSdpLen) {
        return VC_ERR_INVALID_ARG; /* 不可信信令输入上限（P2-7） */
    }
    try {
        rtc::Description desc(sdp, as_offer ? rtc::Description::Type::Offer
                                            : rtc::Description::Type::Answer);
        /* ICE restart answer 结果校验：必须携带新的 ICE 凭据（P2-8） */
        if (!as_offer && impl_->restart_pending) {
            const auto ufrag = desc.iceUfrag();
            const auto pwd = desc.icePwd();
            if (!ufrag || ufrag->empty() || !pwd || pwd->empty()) {
                VC_LOGW("ICE restart answer missing ice-ufrag/pwd");
                impl_->restart_pending = false;
                return VC_ERR_INVALID_ARG;
            }
            if (impl_->has_remote_ufrag && *ufrag == impl_->remote_ufrag) {
                VC_LOGW("ICE restart answer reused previous remote ufrag");
            }
        }

        impl_->pc->setRemoteDescription(std::move(desc));

        if (auto rd = impl_->pc->remoteDescription()) {
            if (auto ufrag = rd->iceUfrag()) {
                impl_->remote_ufrag = *ufrag;
                impl_->has_remote_ufrag = true;
            }
        }
        if (!as_offer) {
            impl_->restart_pending = false;
        }
        /* 被叫 Track 已由 onTrack 建立；此处补挂协商 mid 的候选 */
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
    if (candidate.size() > kMaxCandidateLen) {
        return VC_ERR_INVALID_ARG; /*（P2-7） */
    }
    /* 被叫可能先收到候选、后收到 offer：暂存，Track 建立后补挂（P1-2） */
    if (!impl_->track) {
        impl_->pending_candidates.push_back(candidate);
        return VC_OK;
    }
    return impl_->AddCandidate(candidate, impl_->track->mid());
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

    /* RTT：优先用 RTCP RR 的 LSR/DLSR 计算（纯媒体通道 rtt() 恒为空） */
    if (auto rtt = impl_->pc->rtt()) {
        out->rtt_ms = static_cast<int>(rtt->count());
    } else {
        out->rtt_ms = impl_->rtt_ms.load(std::memory_order_relaxed);
    }

    /* 丢包：RFC 3550 期望/接收计数（乱序已回补，重复不计） */
    const uint32_t expected = impl_->rx_expected.load(std::memory_order_relaxed);
    const uint32_t received = impl_->rx_packets.load(std::memory_order_relaxed);
    const uint32_t lost = impl_->rx_lost.load(std::memory_order_relaxed);
    if (expected > 0) {
        out->packet_loss = static_cast<float>(lost) / static_cast<float>(expected);
    }
    (void)received;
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

int RtcTransport::NegotiatedPayloadType() const {
    if (!impl_) {
        return RtpPacket::kDefaultPayloadType;
    }
    if (impl_->pc) {
        if (auto rd = impl_->pc->remoteDescription()) {
            for (int i = 0; i < rd->mediaCount(); i++) {
                auto media = rd->media(i);
                if (auto* m = std::get_if<rtc::Description::Media*>(&media)) {
                    if ((*m)->type() == "audio") {
                        const int pt = OpusPayloadType(**m, -1);
                        if (pt >= 0) {
                            return pt;
                        }
                    }
                }
            }
        }
    }
    if (impl_->track) {
        const int pt = OpusPayloadType(impl_->track->description(), -1);
        if (pt >= 0) {
            return pt;
        }
    }
    return RtpPacket::kDefaultPayloadType;
}

uint32_t RtcTransport::LocalSsrc() const { return impl_ ? impl_->local_ssrc : 0; }

void RtcTransport::Close() {
    auto impl = std::move(impl_);
    if (!impl) {
        return;
    }
    /* 先摘 listener：Close 返回后保证不再触发任何回调 */
    impl->listener.store(nullptr, std::memory_order_relaxed);
    try {
        if (impl->pc) {
            impl->pc->close();
        }
    } catch (const std::exception& e) {
        VC_LOGW("RtcTransport close: %s", e.what());
    }
    /* 析构 PeerConnection 会 join 其处理线程，此后无在途回调；
     * 回调闭包持有 weak_ptr，不会延长 Impl 生命周期（P2-4） */
    impl->track.reset();
    impl->pc.reset();
    if (impl->global_ref) {
        impl->global_ref = false;
        GlobalUnref();
    }
}

} // namespace vc
