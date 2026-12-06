/*
 * signaling_adapter_ws.cpp —— WebSocket+JSON 信令参考适配器
 *
 *   - 基于 libdatachannel rtc::WebSocket，按信令消息表收发 JSON；
 *   - 断线指数退避重连 1s/2s/4s…上限 30s，状态经
 *     SignalingSink::OnSignalingConnected 上报；
 *   - 心跳保活（25s 周期 heartbeat，长连接判活）；
 *   - EngineBridge 把适配器与核心引擎双向接线（发送映射 callId、接收喂回 vc_on_*）。
 *
 * 依赖 libdatachannel 与 nlohmann-json（CMake 必需，缺失 configure 报错）。
 */
#include "signaling/signaling_iface.h"

#include "common/logger.h"

#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace vc {
namespace {

constexpr int kHeartbeatMs = 25000;
constexpr int kHeartbeatCheckMs = 5000;
constexpr int kHeartbeatTimeoutMs = 60000;
constexpr int kBackoffBaseMs = 1000;
constexpr int kBackoffMaxMs = 30000;

/* 不可信服务端输入上限（与引擎侧保持一致，审计 P2-7） */
constexpr size_t kMaxMessageBytes = 1024 * 1024;
constexpr size_t kMaxCallIdLen = 128;
constexpr size_t kMaxPeerLen = 256;
constexpr size_t kMaxSdpLen = 256 * 1024;
constexpr size_t kMaxCandidateLen = 4 * 1024;

std::string NewCallId() {
    static std::mutex rng_mu;
    static std::mt19937_64 rng{std::random_device{}()};
    std::lock_guard<std::mutex> lk(rng_mu);
    std::ostringstream oss;
    oss << std::hex << rng() << rng();
    return oss.str();
}

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/* JSON 取值助手：类型不符时返回 false/默认值，避免 value() 抛 type_error（审计 P2-6） */
bool JsonString(const nlohmann::json& j, const char* key, std::string& out) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) {
        return false;
    }
    out = it->get<std::string>();
    return true;
}

int JsonInt(const nlohmann::json& j, const char* key, int fallback) {
    auto it = j.find(key);
    if (it == j.end()) {
        return fallback;
    }
    if (it->is_number_integer()) {
        return it->get<int>();
    }
    if (it->is_number_unsigned()) {
        return static_cast<int>(it->get<unsigned int>());
    }
    return fallback;
}

bool JsonBool(const nlohmann::json& j, const char* key, bool fallback) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

/* WebSocket 回调线程标记：回调内调用 Disconnect 时不得 join 工作线程
 * （可能等待回调返回而形成死锁），改为 detach 后由线程自行退出。 */
thread_local bool t_in_ws_callback = false;

struct WsCallbackScope {
    WsCallbackScope() { t_in_ws_callback = true; }
    ~WsCallbackScope() { t_in_ws_callback = false; }
};

/* Sink 回调线程标记：回调内 SetSink(nullptr) 不得等待自身（审计 P2-8） */
thread_local bool t_in_sink_callback = false;

struct SinkCallbackScope {
    SinkCallbackScope() { t_in_sink_callback = true; }
    ~SinkCallbackScope() { t_in_sink_callback = false; }
};

} // namespace

class WsSignalingAdapter : public SignalingChannel {
public:
    WsSignalingAdapter() = default;
    ~WsSignalingAdapter() override { Disconnect(); }

    int Connect(const std::string& url, const std::string& user_id,
                const std::string& token) override {
        /* 明文 ws:// 会暴露登录 token：显式告警，生产环境应使用 wss://（审计 P2-10） */
        if (url.rfind("ws://", 0) == 0 && !token.empty()) {
            VC_LOGW("signaling uses plaintext ws:// with token; use wss:// in production");
        }
        std::lock_guard<std::mutex> lk(mu_);
        url_ = url;
        user_ = user_id;
        token_ = token;
        stopping_.store(false);
        backoff_ms_.store(kBackoffBaseMs);
        hb_sent_ms_.store(0);
        if (!worker_started_) {
            worker_started_ = true;
            const uint64_t session = session_.fetch_add(1) + 1;
            worker_ = std::thread([this, session] { Run(session); });
            hb_ = std::thread([this, session] { HeartbeatLoop(session); });
        } else {
            /* 已有会话：仅更新凭据并唤醒退避等待；已建立的连接不会被主动断开，
             * 新参数在下次重连时生效（审计 P3-2）。 */
            reconfigure_.store(true);
            cv_.notify_all();
        }
        return VC_OK;
    }

    void Disconnect() override {
        std::thread worker;
        std::thread hb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_.load()) {
                return; /* 幂等 */
            }
            stopping_.store(true);
            session_.fetch_add(1); /* 使旧会话回调/线程全部失效 */
            cv_.notify_all();
            worker_started_ = false; /* 允许 Disconnect 后再次 Connect（审计 P1-1） */
            worker = std::move(worker_);
            hb = std::move(hb_);
            /* 不驻留凭据：token 先覆写再释放（审计 P3-3） */
            std::fill(token_.begin(), token_.end(), '\0');
            token_.clear();
            user_.clear();
            url_.clear();
            reconfigure_.store(false);
        }
        /* 回调线程内不得 join（会等待自身/回调返回），detach 后由线程自行退出（审计 P1-2） */
        const auto self = std::this_thread::get_id();
        auto reap = [self](std::thread& t) {
            if (!t.joinable()) {
                return;
            }
            if (t_in_ws_callback || t.get_id() == self) {
                t.detach();
            } else {
                t.join();
            }
        };
        reap(worker);
        reap(hb);
        {
            std::lock_guard<std::mutex> lk(send_mu_);
            ws_.reset();
        }
        connected_.store(false);
        ReportDisconnected();
    }

    int SendOffer(const std::string& call_id, const std::string& to,
                  const std::string& sdp) override {
        nlohmann::json j;
        j["type"] = "call";
        j["callId"] = call_id;
        j["to"] = to;
        j["sdp"] = sdp;
        return SendJson(j);
    }

    int SendAnswer(const std::string& call_id, const std::string& to,
                   const std::string& sdp) override {
        nlohmann::json j;
        j["type"] = "answer";
        j["callId"] = call_id;
        j["to"] = to;
        j["sdp"] = sdp;
        return SendJson(j);
    }

    int SendIce(const std::string& call_id, const std::string& to,
                const std::string& candidate) override {
        nlohmann::json j;
        j["type"] = "ice";
        j["callId"] = call_id;
        j["to"] = to;
        j["candidate"] = candidate;
        return SendJson(j);
    }

    int SendHangup(const std::string& call_id, const std::string& to,
                   int reason) override {
        nlohmann::json j;
        j["type"] = "hangup";
        j["callId"] = call_id;
        j["to"] = to;
        j["reason"] = reason;
        return SendJson(j);
    }

    int SendBusy(const std::string& call_id, const std::string& to) override {
        nlohmann::json j;
        j["type"] = "busy";
        j["callId"] = call_id;
        j["to"] = to;
        return SendJson(j);
    }

    int SendReject(const std::string& call_id, const std::string& to) override {
        nlohmann::json j;
        j["type"] = "reject";
        j["callId"] = call_id;
        j["to"] = to;
        return SendJson(j);
    }

    void SetSink(SignalingSink* sink) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            sink_ = sink;
        }
        /* SetSink(nullptr) 等待在途回调结束，保证宿主销毁桥接对象时无 UAF（审计 P2-8）；
         * 在 sink 回调内调用时跳过等待（锁已由当前回调持有）。 */
        if (sink == nullptr && !t_in_sink_callback) {
            std::lock_guard<std::mutex> lk(sink_call_mu_);
        }
    }

private:
    int SendJson(const nlohmann::json& j) {
        std::string s = j.dump();
        std::shared_ptr<rtc::WebSocket> ws;
        {
            std::lock_guard<std::mutex> lk(send_mu_);
            if (!connected_.load() || !ws_) {
                return VC_ERR_SIG_SEND;
            }
            ws = ws_; /* 持锁拷贝：Run 线程清空/析构不会与发送竞争（审计 P0-1） */
        }
        try {
            if (!ws->send(std::move(s))) {
                return VC_ERR_SIG_SEND;
            }
        } catch (const std::exception& e) {
            VC_LOGW("ws send failed: %s", e.what());
            return VC_ERR_SIG_SEND;
        }
        return VC_OK;
    }

    /* 统一 sink 分发：持有 sink_call_mu_ 直至回调返回，SetSink(nullptr) 据此等待
     * 在途回调结束；sink 指针在锁内读取，避免悬垂（审计 P2-8）。 */
    template <typename Fn>
    void Dispatch(Fn&& fn) {
        if (t_in_sink_callback) {
            return; /* 回调内再次分发会重入宿主，直接抑制；状态在回调返回后生效 */
        }
        std::lock_guard<std::mutex> call_lk(sink_call_mu_);
        SignalingSink* sink = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            sink = sink_;
        }
        if (sink == nullptr) {
            return;
        }
        SinkCallbackScope scope;
        fn(*sink);
    }

    void ReportConnected(bool connected) {
        if (connected) {
            if (reported_connected_.exchange(true)) {
                return; /* 去重：已上报过 connected */
            }
            Dispatch([](SignalingSink& s) { s.OnSignalingConnected(true); });
        } else {
            if (!reported_connected_.exchange(false)) {
                return; /* 去重：未上报过或已上报 disconnected */
            }
            Dispatch([](SignalingSink& s) { s.OnSignalingConnected(false); });
        }
    }

    void ReportDisconnected() { ReportConnected(false); }

    void ReportAuth(bool ok, int code) {
        Dispatch([ok, code](SignalingSink& s) { s.OnSignalingAuth(ok, code); });
    }

    void Run(uint64_t session) {
        bool first_attempt = true;
        while (true) {
            if (stopping_.load() || session_.load() != session) {
                return;
            }
            if (!first_attempt) {
                const int backoff_ms = backoff_ms_.load();
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms),
                                 [this, session] {
                                     return stopping_.load() || session_.load() != session ||
                                            reconfigure_.load();
                                 });
                    if (stopping_.load() || session_.load() != session) {
                        return;
                    }
                }
                /* 主动 Connect 触发的唤醒不增加退避（审计 P3-1） */
                if (!reconfigure_.load()) {
                    backoff_ms_.store(std::min(backoff_ms * 2, kBackoffMaxMs));
                }
            }
            first_attempt = false;
            reconfigure_.store(false);

            std::string url;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (session_.load() != session) {
                    return;
                }
                url = url_;
            }

            auto ws = std::make_shared<rtc::WebSocket>();
            rtc::WebSocket* raw = ws.get();
            {
                std::lock_guard<std::mutex> lk(send_mu_);
                if (session_.load() != session) {
                    return;
                }
                ws_ = ws; /* 与 SendJson 的拷贝在同一把锁下交接（P0-1） */
            }
            std::atomic<bool> closed{false};
            ws->onOpen([this, session]() {
                WsCallbackScope scope;
                if (session_.load() != session) {
                    return;
                }
                connected_.store(true);
                last_rx_ms_.store(NowMs());
                hb_sent_ms_.store(0);
                /* 登录（token 不落日志）；鉴权结果经 OnSignalingAuth 单独上报 */
                nlohmann::json j;
                j["type"] = "login";
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    j["userId"] = user_;
                    j["token"] = token_;
                }
                SendJson(j);
                VC_LOGI("signaling transport connected, waiting login_ack");
                ReportConnected(true);
            });
            ws->onMessage([this, session](rtc::message_variant data) {
                WsCallbackScope scope;
                if (session_.load() != session) {
                    return;
                }
                last_rx_ms_.store(NowMs());
                auto* str = std::get_if<std::string>(&data);
                if (str != nullptr) {
                    if (str->size() > kMaxMessageBytes) {
                        VC_LOGW("signaling: message too large (%zu)", str->size());
                        return;
                    }
                    HandleMessage(*str);
                    return;
                }
                auto* bin = std::get_if<rtc::binary>(&data);
                if (bin != nullptr) {
                    if (bin->size() > kMaxMessageBytes) {
                        VC_LOGW("signaling: message too large (%zu)", bin->size());
                        return;
                    }
                    HandleMessage(
                        std::string(reinterpret_cast<const char*>(bin->data()), bin->size()));
                }
            });
            ws->onClosed([this, &closed, session]() {
                WsCallbackScope scope;
                if (session_.load() != session) {
                    return;
                }
                connected_.store(false);
                closed.store(true);
                cv_.notify_all();
                VC_LOGW("signaling closed");
                ReportDisconnected();
            });
            ws->onError([this, &closed, session](std::string err) {
                WsCallbackScope scope;
                if (session_.load() != session) {
                    return;
                }
                VC_LOGW("signaling error: %s", err.c_str());
                connected_.store(false);
                closed.store(true);
                cv_.notify_all();
                ReportDisconnected(); /* 某些错误路径不触发 onClosed（审计 P2-5） */
            });

            try {
                ws->open(url);
            } catch (const std::exception& e) {
                VC_LOGW("ws open failed: %s", e.what());
                if (session_.load() == session) {
                    connected_.store(false);
                }
                std::lock_guard<std::mutex> lk(send_mu_);
                if (ws_.get() == raw) {
                    ws_.reset();
                }
                if (session_.load() != session) {
                    return;
                }
                continue;
            }

            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this, &closed, session] {
                    return stopping_.load() || session_.load() != session || closed.load();
                });
            }
            /* 会话已被新连接取代时不得回写共享状态 */
            if (session_.load() == session) {
                connected_.store(false);
            }
            try {
                ws->close();
            } catch (...) {
            }
            {
                std::lock_guard<std::mutex> lk(send_mu_);
                if (ws_.get() == raw) {
                    ws_.reset();
                }
            }
            if (session_.load() != session) {
                return;
            }
        }
    }

    /* 心跳超时/鉴权失败时主动断开当前 WS，促使 Run 重连（审计 P2-3） */
    void ForceReconnect() {
        std::shared_ptr<rtc::WebSocket> ws;
        {
            std::lock_guard<std::mutex> lk(send_mu_);
            ws = ws_;
        }
        if (!ws) {
            return;
        }
        try {
            ws->close();
        } catch (...) {
        }
    }

    void HandleMessage(const std::string& text) {
        if (text.size() > kMaxMessageBytes) {
            VC_LOGW("signaling: message too large (%zu)", text.size());
            return;
        }
        nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object()) {
            VC_LOGW("signaling: bad json");
            return;
        }
        std::string type;
        if (!JsonString(j, "type", type) || type.empty() || type.size() > 32) {
            VC_LOGW("signaling: missing/invalid type");
            return;
        }
        if (type == "heartbeat") {
            nlohmann::json ack;
            ack["type"] = "heartbeat_ack";
            SendJson(ack);
            return;
        }
        if (type == "heartbeat_ack" || type == "presence") {
            return;
        }
        if (type == "login_ack") {
            if (JsonBool(j, "ok", false)) {
                backoff_ms_.store(kBackoffBaseMs); /* 成功后退避复位（审计 P2-4） */
                VC_LOGI("signaling login ok");
                ReportAuth(true, VC_OK);
            } else {
                const int code = JsonInt(j, "code", VC_ERR_SIG_AUTH);
                VC_LOGE("signaling login rejected (code=%d)",
                        code != 0 ? code : VC_ERR_SIG_AUTH);
                ReportAuth(false, code != 0 ? code : VC_ERR_SIG_AUTH);
                ForceReconnect(); /* 交给 Run 重连并重新登录 */
            }
            return;
        }

        std::string call_id;
        if (!JsonString(j, "callId", call_id) || call_id.empty() ||
            call_id.size() > kMaxCallIdLen) {
            VC_LOGW("signaling: invalid callId for type=%s", type.c_str());
            return;
        }

        if (type == "incoming_call") {
            std::string from;
            std::string sdp;
            if (!JsonString(j, "from", from) || from.empty() || from.size() > kMaxPeerLen ||
                !JsonString(j, "sdp", sdp) || sdp.empty() || sdp.size() > kMaxSdpLen) {
                VC_LOGW("signaling: invalid incoming_call payload");
                return;
            }
            Dispatch([&](SignalingSink& s) { s.OnIncomingCall(call_id, from, sdp); });
        } else if (type == "answer") {
            std::string sdp;
            if (!JsonString(j, "sdp", sdp) || sdp.empty() || sdp.size() > kMaxSdpLen) {
                VC_LOGW("signaling: invalid answer payload");
                return;
            }
            Dispatch([&](SignalingSink& s) { s.OnRemoteAnswer(call_id, sdp); });
        } else if (type == "ice") {
            std::string candidate;
            if (!JsonString(j, "candidate", candidate) || candidate.empty() ||
                candidate.size() > kMaxCandidateLen) {
                VC_LOGW("signaling: invalid ice payload");
                return;
            }
            Dispatch([&](SignalingSink& s) { s.OnRemoteIce(call_id, candidate); });
        } else if (type == "hangup") {
            const int reason = JsonInt(j, "reason", 0);
            Dispatch([&](SignalingSink& s) { s.OnRemoteHangup(call_id, reason); });
        } else if (type == "busy") {
            Dispatch([&](SignalingSink& s) { s.OnRemoteBusy(call_id); });
        } else if (type == "reject") {
            Dispatch([&](SignalingSink& s) { s.OnRemoteReject(call_id); });
        } else {
            VC_LOGW("signaling: unknown type=%s", type.c_str());
        }
    }

    void HeartbeatLoop(uint64_t session) {
        int64_t next_send = NowMs() + kHeartbeatMs;
        while (true) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(kHeartbeatCheckMs),
                             [this, session] {
                                 return stopping_.load() || session_.load() != session;
                             });
                if (stopping_.load() || session_.load() != session) {
                    return;
                }
            }
            const int64_t now = NowMs();
            if (session_.load() != session) {
                return;
            }
            const int64_t sent = hb_sent_ms_.load();
            /* 已发心跳但此后无任何入站消息 → 判定半开连接（审计 P2-3） */
            if (sent != 0 && last_rx_ms_.load() < sent && now - sent > kHeartbeatTimeoutMs) {
                VC_LOGW("signaling heartbeat timeout, reconnecting");
                hb_sent_ms_.store(0);
                ForceReconnect();
                next_send = now + kHeartbeatMs;
                continue;
            }
            if (!connected_.load()) {
                hb_sent_ms_.store(0);
                next_send = now + kHeartbeatMs;
                continue;
            }
            if (now >= next_send) {
                nlohmann::json j;
                j["type"] = "heartbeat";
                j["ts"] = now;
                hb_sent_ms_.store(SendJson(j) == VC_OK ? now : 0);
                next_send = now + kHeartbeatMs;
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> stopping_{true};
    std::atomic<uint64_t> session_{0}; /* 会话代次：Disconnect/重连后旧线程与回调自动失效 */
    std::atomic<bool> reconfigure_{false}; /* Connect 更新凭据后唤醒退避等待 */
    bool worker_started_ = false;
    std::thread worker_;
    std::thread hb_;

    std::string url_;
    std::string user_;
    std::string token_;
    SignalingSink* sink_ = nullptr;

    std::mutex send_mu_;
    std::shared_ptr<rtc::WebSocket> ws_; /* 与 SendJson 在同一锁下交接（审计 P0-1） */
    std::atomic<bool> connected_{false};
    std::atomic<bool> reported_connected_{false}; /* OnSignalingConnected 去重 */

    std::atomic<int> backoff_ms_{kBackoffBaseMs}; /* 登录成功后复位（审计 P2-4） */
    std::atomic<int64_t> last_rx_ms_{0};          /* 最近一次入站消息时刻 */
    std::atomic<int64_t> hb_sent_ms_{0};          /* 未确认心跳的发送时刻，0 表示无 */

    /* SetSink(nullptr) 与在途 sink 回调的交接锁（审计 P2-8） */
    std::mutex sink_call_mu_;
};

/* ==========================================================================
 * EngineBridge：适配器 <-> 核心引擎接线
 * ========================================================================== */

namespace {

/* VCSignaling 静态入口：ud = EngineBridge* */
int BridgeSendOffer(const char* peer, const char* sdp, void* ud) {
    auto* b = static_cast<EngineBridge*>(ud);
    return b->SendOfferImpl(peer, sdp);
}
int BridgeSendAnswer(const char* peer, const char* sdp, void* ud) {
    auto* b = static_cast<EngineBridge*>(ud);
    return b->SendAnswerImpl(peer, sdp);
}
int BridgeSendIce(const char* peer, const char* cand, void* ud) {
    auto* b = static_cast<EngineBridge*>(ud);
    return b->SendIceImpl(peer, cand);
}
int BridgeSendHangup(const char* peer, int reason, void* ud) {
    auto* b = static_cast<EngineBridge*>(ud);
    return b->SendHangupImpl(peer, reason);
}

} // namespace

EngineBridge::EngineBridge(VCEngine* engine, SignalingChannel* channel)
    : engine_(engine), channel_(channel) {
    sig_.send_offer = BridgeSendOffer;
    sig_.send_answer = BridgeSendAnswer;
    sig_.send_ice = BridgeSendIce;
    sig_.send_hangup = BridgeSendHangup;
    sig_.user_data = this;
    if (channel_ != nullptr) {
        channel_->SetSink(this);
    }
}

EngineBridge::~EngineBridge() {
    if (channel_ != nullptr) {
        channel_->SetSink(nullptr);
    }
}

const VCSignaling* EngineBridge::MakeSignaling() { return &sig_; }

std::string EngineBridge::CallIdForPeer(const std::string& peer) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = peer_to_call_.find(peer);
    return it != peer_to_call_.end() ? it->second : std::string();
}

void EngineBridge::MapPeerCall(const std::string& peer, const std::string& call_id) {
    std::lock_guard<std::mutex> lk(mu_);
    peer_to_call_[peer] = call_id;
    call_to_peer_[call_id] = peer;
}

void EngineBridge::ClearCall(const std::string& call_id) {
    std::lock_guard<std::mutex> lk(mu_);
    call_to_handle_.erase(call_id);
    auto pit = call_to_peer_.find(call_id);
    if (pit == call_to_peer_.end()) {
        return;
    }
    const std::string peer = pit->second;
    auto it = peer_to_call_.find(peer);
    if (it != peer_to_call_.end() && it->second == call_id) {
        peer_to_call_.erase(it);
    }
    call_to_peer_.erase(pit);
}

VCCallHandle EngineBridge::HandleForCall(const std::string& call_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = call_to_handle_.find(call_id);
    return it != call_to_handle_.end() ? it->second : 0;
}

/* 发送侧实现（供静态入口调用） */
int EngineBridge::SendOfferImpl(const std::string& peer, const std::string& sdp) {
    /* 已有映射则复用 callId：ICE restart 的 send_offer 必须沿用同一通话（审计 P1-3） */
    std::string call_id = CallIdForPeer(peer);
    if (call_id.empty()) {
        call_id = NewCallId();
    }
    MapPeerCall(peer, call_id);
    return channel_ != nullptr ? channel_->SendOffer(call_id, peer, sdp) : VC_ERR_SIG_SEND;
}
int EngineBridge::SendAnswerImpl(const std::string& peer, const std::string& sdp) {
    const std::string call_id = CallIdForPeer(peer);
    if (call_id.empty() || channel_ == nullptr) {
        return VC_ERR_SIG_SEND;
    }
    return channel_->SendAnswer(call_id, peer, sdp);
}
int EngineBridge::SendIceImpl(const std::string& peer, const std::string& cand) {
    const std::string call_id = CallIdForPeer(peer);
    if (call_id.empty() || channel_ == nullptr) {
        return VC_ERR_SIG_SEND;
    }
    return channel_->SendIce(call_id, peer, cand);
}
int EngineBridge::SendHangupImpl(const std::string& peer, int reason) {
    const std::string call_id = CallIdForPeer(peer);
    if (call_id.empty() || channel_ == nullptr) {
        ClearCall(call_id);
        return VC_ERR_SIG_SEND;
    }
    const int rc = channel_->SendHangup(call_id, peer, reason);
    ClearCall(call_id); /* 本端发起挂断后释放映射 */
    return rc;
}

/* 接收侧：喂回引擎 */
void EngineBridge::OnSignalingConnected(bool connected) {
    VC_LOGI("signaling conn %s", connected ? "up" : "down");
}

void EngineBridge::OnSignalingAuth(bool ok, int code) {
    if (ok) {
        VC_LOGI("signaling auth ok");
        return;
    }
    VC_LOGE("signaling auth failed (code=%d)", code);
    if (engine_ != nullptr) {
        vc_set_signaling_connected(engine_, 0); /* 鉴权失败立即视为信令不可用（审计 P2-1） */
    }
}

void EngineBridge::OnIncomingCall(const std::string& call_id, const std::string& from,
                                  const std::string& sdp) {
    MapPeerCall(from, call_id);
    VCCallHandle handle = 0;
    const int rc = vc_on_incoming_call(engine_, from.c_str(), sdp.c_str(), &handle);
    if (rc != VC_OK) {
        /* 任何接入失败（占线/非法状态等）都回执，避免对端响铃到超时 */
        if (channel_ != nullptr) {
            channel_->SendBusy(call_id, from);
        }
        ClearCall(call_id);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        call_to_handle_[call_id] = handle;
    }
}

void EngineBridge::OnRemoteAnswer(const std::string& call_id, const std::string& sdp) {
    vc_on_remote_sdp(engine_, HandleForCall(call_id), sdp.c_str());
}

void EngineBridge::OnRemoteIce(const std::string& call_id, const std::string& candidate) {
    vc_on_remote_ice(engine_, HandleForCall(call_id), candidate.c_str());
}

void EngineBridge::OnRemoteHangup(const std::string& call_id, int reason) {
    const VCCallHandle h = HandleForCall(call_id);
    if (h != 0) {
        vc_hangup(engine_, h, reason);
    }
    ClearCall(call_id);
}

void EngineBridge::OnRemoteBusy(const std::string& call_id) {
    const VCCallHandle h = HandleForCall(call_id);
    if (h != 0) {
        vc_fail_call(engine_, h, VC_ERR_SIG_BUSY); /* 透传失败原因（审计 P2 补充） */
    }
    ClearCall(call_id);
}

void EngineBridge::OnRemoteReject(const std::string& call_id) {
    const VCCallHandle h = HandleForCall(call_id);
    if (h != 0) {
        vc_fail_call(engine_, h, VC_ERR_SIG_REJECTED);
    }
    ClearCall(call_id);
}

std::unique_ptr<SignalingChannel> CreateWsSignalingAdapter() {
    return std::unique_ptr<SignalingChannel>(new WsSignalingAdapter());
}

} // namespace vc

