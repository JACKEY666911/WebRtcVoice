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
#include <cstring>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace vc {
namespace {

constexpr int kHeartbeatMs = 25000;
constexpr int kBackoffBaseMs = 1000;
constexpr int kBackoffMaxMs = 30000;

std::string NewCallId() {
    static std::mt19937_64 rng{std::random_device{}()};
    std::ostringstream oss;
    oss << std::hex << rng() << rng();
    return oss.str();
}

} // namespace

class WsSignalingAdapter : public SignalingChannel {
public:
    WsSignalingAdapter() = default;
    ~WsSignalingAdapter() override { Disconnect(); }

    int Connect(const std::string& url, const std::string& user_id,
                const std::string& token) override {
        std::lock_guard<std::mutex> lk(mu_);
        url_ = url;
        user_ = user_id;
        token_ = token;
        stopping_ = false;
        if (!worker_started_) {
            worker_started_ = true;
            worker_ = std::thread([this] { Run(); });
            hb_ = std::thread([this] { HeartbeatLoop(); });
        } else {
            cv_.notify_all(); /* 唤醒重连等待，立即重试 */
        }
        return VC_OK;
    }

    void Disconnect() override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_) {
                return;
            }
            stopping_ = true;
            cv_.notify_all();
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        if (hb_.joinable()) {
            hb_.join();
        }
        ReportConnected(false);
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

    int SendReject(const std::string& call_id, const std::string& to) {
        nlohmann::json j;
        j["type"] = "reject";
        j["callId"] = call_id;
        j["to"] = to;
        return SendJson(j);
    }

    void SetSink(SignalingSink* sink) override {
        std::lock_guard<std::mutex> lk(mu_);
        sink_ = sink;
    }

private:
    int SendJson(const nlohmann::json& j) {
        std::string s = j.dump();
        std::lock_guard<std::mutex> lk(send_mu_);
        if (!connected_.load() || ws_ == nullptr) {
            return VC_ERR_SIG_SEND;
        }
        try {
            if (!ws_->send(std::move(s))) {
                return VC_ERR_SIG_SEND;
            }
        } catch (const std::exception& e) {
            VC_LOGW("ws send failed: %s", e.what());
            return VC_ERR_SIG_SEND;
        }
        return VC_OK;
    }

    void ReportConnected(bool connected) {
        SignalingSink* sink = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            sink = sink_;
        }
        if (sink != nullptr) {
            sink->OnSignalingConnected(connected);
        }
    }

    void Run() {
        int backoff_ms = kBackoffBaseMs;
        while (true) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                if (stopping_) {
                    return;
                }
                cv_.wait_for(lk, std::chrono::milliseconds(backoff_ms),
                             [this] { return stopping_; });
                if (stopping_) {
                    return;
                }
            }
            backoff_ms = std::min(backoff_ms * 2, kBackoffMaxMs);

            rtc::WebSocket ws;
            ws_ = &ws;
            bool closed = false;
            ws.onOpen([this, &ws]() {
                connected_.store(true);
                /* 登录（token 不落日志） */
                nlohmann::json j;
                j["type"] = "login";
                j["userId"] = user_;
                j["token"] = token_;
                try {
                    ws.send(j.dump());
                } catch (...) {
                }
                VC_LOGI("signaling connected");
                ReportConnected(true);
            });
            ws.onMessage([this, &ws](rtc::message_variant data) {
                auto* str = std::get_if<std::string>(&data);
                if (str == nullptr) {
                    auto* bin = std::get_if<rtc::binary>(&data);
                    if (bin != nullptr) {
                        std::string tmp(reinterpret_cast<const char*>(bin->data()), bin->size());
                        HandleMessage(tmp, ws);
                    }
                    return;
                }
                HandleMessage(*str, ws);
            });
            ws.onClosed([this, &closed]() {
                connected_.store(false);
                closed = true;
                cv_.notify_all();
                VC_LOGW("signaling closed");
                ReportConnected(false);
            });
            ws.onError([this, &closed](std::string /*err*/) {
                connected_.store(false);
                closed = true;
                cv_.notify_all();
            });

            try {
                ws.open(url_);
            } catch (const std::exception& e) {
                VC_LOGW("ws open failed: %s", e.what());
                connected_.store(false);
                continue;
            }

            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&ws, &closed, this] { return stopping_ || closed || !ws.isOpen(); });
            }
            connected_.store(false);
            try {
                ws.close();
            } catch (...) {
            }
            ws_ = nullptr;
        }
    }

    void HandleMessage(const std::string& text, rtc::WebSocket& ws) {
        nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object()) {
            VC_LOGW("signaling: bad json");
            return;
        }
        const std::string type = j.value("type", "");
        SignalingSink* sink = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            sink = sink_;
        }
        if (type == "heartbeat") {
            nlohmann::json ack;
            ack["type"] = "heartbeat_ack";
            try {
                ws.send(ack.dump());
            } catch (...) {
            }
            return;
        }
        if (type == "heartbeat_ack" || type == "presence") {
            return;
        }
        if (type == "login_ack") {
            if (!j.value("ok", false)) {
                VC_LOGE("signaling login rejected");
            }
            return;
        }
        if (sink == nullptr) {
            return;
        }
        const std::string call_id = j.value("callId", "");
        if (type == "incoming_call") {
            sink->OnIncomingCall(call_id, j.value("from", ""), j.value("sdp", ""));
        } else if (type == "answer") {
            sink->OnRemoteAnswer(call_id, j.value("sdp", ""));
        } else if (type == "ice") {
            sink->OnRemoteIce(call_id, j.value("candidate", ""));
        } else if (type == "hangup") {
            sink->OnRemoteHangup(call_id, j.value("reason", 0));
        } else if (type == "busy") {
            sink->OnRemoteBusy(call_id);
        } else if (type == "reject") {
            sink->OnRemoteReject(call_id);
        }
    }

    void HeartbeatLoop() {
        while (true) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(kHeartbeatMs),
                             [this] { return stopping_; });
                if (stopping_) {
                    return;
                }
            }
            if (connected_.load()) {
                nlohmann::json j;
                j["type"] = "heartbeat";
                j["ts"] = static_cast<int64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
                SendJson(j);
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    bool stopping_ = true;
    bool worker_started_ = false;
    std::thread worker_;
    std::thread hb_;

    std::string url_;
    std::string user_;
    std::string token_;
    SignalingSink* sink_ = nullptr;

    std::mutex send_mu_;
    rtc::WebSocket* ws_ = nullptr; /* 仅用于判空，发送经 send_mu_ 串行 */
    std::atomic<bool> connected_{false};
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

VCCallHandle EngineBridge::HandleForCall(const std::string& call_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = call_to_handle_.find(call_id);
    return it != call_to_handle_.end() ? it->second : 0;
}

/* 发送侧实现（供静态入口调用） */
int EngineBridge::SendOfferImpl(const std::string& peer, const std::string& sdp) {
    const std::string call_id = NewCallId();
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
        return VC_ERR_SIG_SEND;
    }
    return channel_->SendHangup(call_id, peer, reason);
}

/* 接收侧：喂回引擎 */
void EngineBridge::OnSignalingConnected(bool connected) {
    VC_LOGI("signaling conn %s", connected ? "up" : "down");
}

void EngineBridge::OnIncomingCall(const std::string& call_id, const std::string& from,
                                  const std::string& sdp) {
    MapPeerCall(from, call_id);
    VCCallHandle handle = 0;
    const int rc = vc_on_incoming_call(engine_, from.c_str(), sdp.c_str(), &handle);
    if (rc == VC_ERR_SIG_BUSY && channel_ != nullptr) {
        channel_->SendBusy(call_id, from); /* 占线回 busy */
        return;
    }
    if (rc == VC_OK) {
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
}

void EngineBridge::OnRemoteBusy(const std::string& call_id) {
    const VCCallHandle h = HandleForCall(call_id);
    if (h != 0) {
        vc_hangup(engine_, h, VC_ERR_SIG_BUSY);
    }
}

void EngineBridge::OnRemoteReject(const std::string& call_id) {
    const VCCallHandle h = HandleForCall(call_id);
    if (h != 0) {
        vc_hangup(engine_, h, VC_ERR_SIG_REJECTED);
    }
}

std::unique_ptr<SignalingChannel> CreateWsSignalingAdapter() {
    return std::unique_ptr<SignalingChannel>(new WsSignalingAdapter());
}

} // namespace vc

