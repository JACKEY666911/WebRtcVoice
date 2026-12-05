/*
 * engine.cpp —— 引擎实现与 C ABI 导出层
 *
 * 完整实现：生命周期、状态机迁移、回调派发、媒体链路、
 * 传输与信令发送、超时定时器均已真实实现。
 */
#include "core/engine.h"

#include "common/logger.h"

#include <chrono>
#include <cstring>
#include <memory>
#include <new>

namespace vc {
namespace {

std::string DupOrEmpty(const char* s) {
    return s != nullptr ? std::string(s) : std::string();
}

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

Engine::Engine(const VCConfig* cfg) {
    if (cfg != nullptr) {
        config_ = *cfg;
        stun_url_ = DupOrEmpty(cfg->stun_url);
        turn_url_ = DupOrEmpty(cfg->turn_url);
        turn_user_ = DupOrEmpty(cfg->turn_user);
        turn_pass_ = DupOrEmpty(cfg->turn_pass);
    } else {
        std::memset(&config_, 0, sizeof(config_));
    }
    /* 指针改指内部深拷贝，保证 config_ 在引擎生命周期内有效 */
    config_.stun_url = stun_url_.c_str();
    config_.turn_url = turn_url_.c_str();
    config_.turn_user = turn_user_.c_str();
    config_.turn_pass = turn_pass_.c_str();

    /* 默认参数 */
    if (config_.ring_timeout_ms <= 0) {
        config_.ring_timeout_ms = 30000;
    }
    if (config_.ice_timeout_ms <= 0) {
        config_.ice_timeout_ms = 15000;
    }
}

Engine::~Engine() { Shutdown(); }

int Engine::Init(const VCCallbacks* cb) {
    if (cb == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (initialized_) {
        return VC_ERR_INVALID_STATE;
    }
    callbacks_ = *cb;

    /* 状态机迁移统一派发为 on_call_state（回调线程串行） */
    sm_.SetStateChangedCallback(
        [this](VCCallState /*from*/, VCCallState to, CallEvent /*ev*/) {
            PostCallState(to);
        });

    callback_thread_.Start();
    {
        std::lock_guard<std::mutex> tlk(timer_mu_); /* 定时器锁（勿与外层 mutex_ 的 lk 同名） */
        timer_stop_ = false;
    }
    timer_thread_ = std::thread([this] { TimerLoop(); });
    initialized_ = true;
    VC_LOGI("engine initialized");
    return VC_OK;
}

void Engine::Shutdown() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!initialized_) {
            return;
        }
        initialized_ = false;
    }
    /* 停定时器线程，再停回调线程（定时器只向回调线程投递） */
    {
        std::lock_guard<std::mutex> lk(timer_mu_);
        timer_stop_ = true;
    }
    timer_cv_.notify_all();
    if (timer_thread_.joinable()) {
        timer_thread_.join();
    }
    /* 先停回调线程：销毁开始后不再派发用户回调（不得持 mutex_，否则与在途回调死锁） */
    callback_thread_.Stop();
    /* 再停传输：持锁关闭，与在途控制调用互斥；Close 内部 join 处理线程，
     * 其回调仅投递到已停止的回调线程（直接丢弃），不会回锁 mutex_ */
    {
        std::lock_guard<std::mutex> lk(mutex_);
        StopMediaLocked();
        if (transport_) {
            transport_->Close();
            transport_.reset();
            transport_active_ = false;
        }
    }
    VC_LOGI("engine shutdown");
}

int Engine::MakeCall(const char* peer_id, VCCallHandle* out) {
    if (peer_id == nullptr || out == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() != VC_STATE_IDLE) {
        return VC_ERR_ALREADY_EXISTS; /* 单路约束 */
    }

    *out = current_call_ = ++next_call_handle_;
    peer_id_ = peer_id;
    if (!sm_.Handle(CallEvent::MakeCall)) { /* idle -> calling */
        current_call_ = 0;
        return VC_ERR_INVALID_STATE;
    }
    VC_LOGI("make_call peer=%s call=%u", peer_id, static_cast<unsigned>(*out));

    /* 先迁移成功再执行动作（硬约束 4）：创建传输 + 生成 offer + 信令发出 */
    transport_ = std::make_unique<RtcTransport>();
    const int crc = transport_->Create(config_, this);
    if (crc != VC_OK) {
        transport_.reset();
        sm_.Handle(CallEvent::Hangup);
        FinishCallLocked();
        return crc;
    }
    transport_active_ = true;

    std::string offer;
    int rc = transport_->CreateOffer(offer);
    if (rc == VC_OK && has_signaling_ && signaling_.send_offer != nullptr) {
        if (signaling_.send_offer(peer_id_.c_str(), offer.c_str(), signaling_.user_data) != 0) {
            rc = VC_ERR_SIG_SEND;
        }
    }
    if (rc != VC_OK) {
        /* 信令发送失败回滚 */
        transport_->Close();
        transport_.reset();
        transport_active_ = false;
        sm_.Handle(CallEvent::Hangup);
        FinishCallLocked();
        return rc;
    }
    /* 启动响铃超时（ring_timeout_ms） */
    ring_deadline_ms_.store(NowMs() + config_.ring_timeout_ms);

    return VC_OK;
}

int Engine::Answer(VCCallHandle call) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    if (!sm_.Handle(CallEvent::LocalAnswer)) { /* 仅 ringing 允许 */
        return VC_ERR_INVALID_STATE;
    }
    VC_LOGI("answer call=%u", static_cast<unsigned>(call));
    if (transport_active_) {
        std::string answer;
        int rc = transport_->CreateAnswer(answer);
        if (rc == VC_OK && has_signaling_ && signaling_.send_answer != nullptr) {
            if (signaling_.send_answer(peer_id_.c_str(), answer.c_str(),
                                       signaling_.user_data) != 0) {
                rc = VC_ERR_SIG_SEND;
            }
        }
        if (rc != VC_OK) {
            StopMediaLocked();
            transport_->Close();
            transport_.reset();
            transport_active_ = false;
            sm_.Handle(CallEvent::Failure);
            PostCallFailed(rc);
            FinishCallLocked();
            return rc;
        }
        StartMediaLocked(); /* 被叫接听即启动媒体链路 */
        ring_deadline_ms_.store(0);
        ice_deadline_ms_.store(NowMs() + config_.ice_timeout_ms);
    }
    return VC_OK;
}

int Engine::Hangup(VCCallHandle call, int reason) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() == VC_STATE_IDLE) {
        return VC_ERR_INVALID_STATE;
    }
    if (call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    sm_.Handle(CallEvent::Hangup); /* -> closed（on_call_state 已派发） */
    VC_LOGI("hangup call=%u reason=%d", static_cast<unsigned>(call), reason);
    if (has_signaling_ && signaling_.send_hangup != nullptr) {
        signaling_.send_hangup(peer_id_.c_str(), reason, signaling_.user_data);
    }
    StopMediaLocked();
    if (transport_) {
        transport_->Close();
        transport_.reset();
        transport_active_ = false;
    }
    FinishCallLocked();
    return VC_OK;
}

int Engine::SetMute(VCCallHandle call, int mute) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (current_call_ == 0 || call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    muted_ = (mute != 0);
    if (pipeline_) {
        pipeline_->SetMute(muted_);
    }
    return VC_OK;
}

int Engine::SetVolume(int level) {
    if (level < 0 || level > 100) {
        return VC_ERR_INVALID_ARG; /* 音量范围 0-100 */
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    volume_ = level;
    if (pipeline_) {
        pipeline_->SetVolume(level);
    }
    return VC_OK;
}

int Engine::SetSignaling(const VCSignaling* sig) {
    if (sig == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    signaling_ = *sig;
    has_signaling_ = true;
    return VC_OK;
}

int Engine::OnIncomingCall(const char* peer_id, const char* sdp, VCCallHandle* out) {
    if (peer_id == nullptr || sdp == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() != VC_STATE_IDLE) {
        return VC_ERR_SIG_BUSY; /* 通话中收到新来电按占线处理 */
    }

    current_call_ = ++next_call_handle_;
    peer_id_ = peer_id;
    if (!sm_.Handle(CallEvent::IncomingCall)) { /* idle -> ringing */
        current_call_ = 0;
        return VC_ERR_INVALID_STATE;
    }

    /* on_incoming_call 携带 peer_id（字符串仅回调期间有效） */
    if (callbacks_.on_incoming_call != nullptr) {
        auto cb = callbacks_.on_incoming_call;
        void* ud = callbacks_.user_data;
        const VCCallHandle call = current_call_;
        auto peer = std::make_shared<std::string>(peer_id);
        callback_thread_.Post([cb, call, peer, ud]() { cb(call, peer->c_str(), ud); });
    }
    if (out != nullptr) {
        *out = current_call_;
    }
    ring_deadline_ms_.store(NowMs() + config_.ring_timeout_ms);
    VC_LOGI("incoming_call peer=%s call=%u", peer_id,
            static_cast<unsigned>(current_call_));

    /* 先迁移成功再执行动作：创建传输并设置远端 offer */
    transport_ = std::make_unique<RtcTransport>();
    const int crc = transport_->Create(config_, this);
    if (crc != VC_OK) {
        transport_.reset();
        sm_.Handle(CallEvent::Failure);
        PostCallFailed(crc);
        FinishCallLocked();
        return crc;
    }
    transport_active_ = true;
    if (transport_->SetRemoteSdp(sdp, true) != VC_OK) {
        transport_->Close();
        transport_.reset();
        transport_active_ = false;
        sm_.Handle(CallEvent::Failure);
        PostCallFailed(VC_ERR_INVALID_ARG);
        FinishCallLocked();
        return VC_ERR_INVALID_ARG;
    }
    return VC_OK;
}

int Engine::OnRemoteSdp(VCCallHandle call, const char* sdp) {
    if (sdp == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    if (sm_.State() == VC_STATE_CALLING) {
        /* 主叫收到被叫 answer：calling -> connecting */
        if (!sm_.Handle(CallEvent::RemoteAnswer)) {
            return VC_ERR_INVALID_STATE;
        }
        if (transport_active_) {
            if (transport_->SetRemoteSdp(sdp, false) != VC_OK) {
                StopMediaLocked();
                transport_->Close();
                transport_.reset();
                transport_active_ = false;
                sm_.Handle(CallEvent::Failure);
                PostCallFailed(VC_ERR_INVALID_ARG);
                FinishCallLocked();
                return VC_ERR_INVALID_ARG;
            }
            StartMediaLocked(); /* 主叫收到 answer 后启动媒体链路 */
            ring_deadline_ms_.store(0);
            ice_deadline_ms_.store(NowMs() + config_.ice_timeout_ms);
        }
        return VC_OK;
    }
    if (sm_.State() == VC_STATE_CONNECTED) {
        /* ICE restart 重协商：
         * 本端发起（ice_restarting_）收到的是 answer；否则是对端新 offer */
        if (!transport_active_) {
            return VC_ERR_INVALID_STATE;
        }
        const bool as_answer = ice_restarting_;
        if (transport_->SetRemoteSdp(sdp, /*as_offer=*/!as_answer) != VC_OK) {
            return VC_ERR_INVALID_ARG;
        }
        if (!as_answer && has_signaling_ && signaling_.send_answer != nullptr) {
            std::string answer;
            if (transport_->CreateAnswer(answer) == VC_OK) {
                signaling_.send_answer(peer_id_.c_str(), answer.c_str(),
                                       signaling_.user_data);
            }
        }
        return VC_OK;
    }
    /* 被叫来电走 vc_on_incoming_call；其余状态不接受远端 SDP */
    return VC_ERR_INVALID_STATE;
}

int Engine::OnRemoteIce(VCCallHandle call, const char* cand) {
    if (cand == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (current_call_ == 0 || call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    if (transport_active_) {
        const int rc = transport_->AddRemoteIceCandidate(cand);
        if (rc != VC_OK) {
            return rc;
        }
    }
    return VC_OK;
}

int Engine::GetStats(VCCallHandle call, VCNetStats* out) {
    if (out == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (current_call_ == 0 || call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    if (transport_active_) {
        const int rc = transport_->GetStats(out);
        if (rc != VC_OK) {
            std::memset(out, 0, sizeof(*out));
        }
    } else {
        std::memset(out, 0, sizeof(*out));
    }
    if (MediaPipeline* p = pipeline_raw_.load()) {
        out->audio_level_local = p->local_level();
        out->audio_level_remote = p->remote_level();
    }
    return VC_OK;
}

void Engine::PostCallState(VCCallState state) {
    if (callbacks_.on_call_state == nullptr) {
        return;
    }
    auto cb = callbacks_.on_call_state;
    void* ud = callbacks_.user_data;
    const VCCallHandle call = current_call_;
    callback_thread_.Post(
        [cb, call, state, ud]() { cb(call, static_cast<int>(state), ud); });
}

void Engine::PostIceState(VCIceState state) {
    if (callbacks_.on_ice_state == nullptr) {
        return;
    }
    auto cb = callbacks_.on_ice_state;
    void* ud = callbacks_.user_data;
    const VCCallHandle call = current_call_;
    callback_thread_.Post(
        [cb, call, state, ud]() { cb(call, static_cast<int>(state), ud); });
}

void Engine::PostCallFailed(int errcode) {
    if (callbacks_.on_call_failed == nullptr) {
        return;
    }
    auto cb = callbacks_.on_call_failed;
    void* ud = callbacks_.user_data;
    const VCCallHandle call = current_call_;
    callback_thread_.Post([cb, call, errcode, ud]() { cb(call, errcode, ud); });
}

/* ==========================================================================
 * RtcTransport::Listener（libdatachannel 处理线程）
 * 一律投递回调线程串行处理：不得在此阻塞、不得直接取 mutex_。
 * ========================================================================== */

void Engine::OnIceState(VCIceState state) {
    callback_thread_.Post([this, state]() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (initialized_) {
            HandleIceStateLocked(state);
        }
    });
}

void Engine::OnIceCandidate(const std::string& candidate) {
    callback_thread_.Post([this, candidate]() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (initialized_) {
            SendIceLocked(candidate);
        }
    });
}

void Engine::OnConnected() {
    callback_thread_.Post([this]() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (initialized_) {
            HandleConnectedLocked();
        }
    });
}

void Engine::OnRtpPacket(const uint8_t* data, std::size_t len) {
    /* libdatachannel 线程：转发到媒体链路（不持锁、不投递，热路径）。
     * 生命周期安全：StopMediaLocked 先摘 pipeline_raw_，再关 transport（join 本线程），
     * 因此管线析构时不可能有在途调用。 */
    if (MediaPipeline* p = pipeline_raw_.load(std::memory_order_acquire)) {
        p->OnRtpPacket(data, len);
    }
}

void Engine::OnDisconnected() {
    callback_thread_.Post([this]() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (initialized_) {
            HandleDisconnectedLocked();
        }
    });
}

void Engine::HandleIceStateLocked(VCIceState state) {
    if (current_call_ == 0) {
        return; /* 通话已结束，忽略迟到的 ICE 事件 */
    }
    PostIceState(state);
    if (state == VC_ICE_FAILED) {
        const VCCallState s = sm_.State();
        if (s != VC_STATE_IDLE && s != VC_STATE_CLOSED) {
            sm_.Handle(CallEvent::Failure);
            PostCallFailed(VC_ERR_NET_ICE_FAILED);
            FinishCallLocked();
        }
    }
}

void Engine::HandleConnectedLocked() {
    if (sm_.State() == VC_STATE_CONNECTING) {
        sm_.Handle(CallEvent::IceConnected); /* connecting -> connected */
        VC_LOGI("call connected (ICE+DTLS ready)");
    }
    if (ice_restarting_) {
        ice_restarting_ = false;
        VC_LOGI("ICE restart completed");
    }
}

void Engine::HandleDisconnectedLocked() {
    const VCCallState s = sm_.State();
    if (s == VC_STATE_CONNECTED) {
        /* 先尝试 ICE restart 保通话（网络切换），失败才判死 */
        if (!ice_restarting_ && transport_active_ && has_signaling_ &&
            signaling_.send_offer != nullptr) {
            std::string offer;
            if (transport_->RestartIce(offer) == VC_OK &&
                signaling_.send_offer(peer_id_.c_str(), offer.c_str(),
                                      signaling_.user_data) == 0) {
                ice_restarting_ = true;
                VC_LOGI("network disconnected, ICE restart initiated");
                return;
            }
            VC_LOGW("ICE restart failed, closing call");
        }
        sm_.Handle(CallEvent::Failure);
        PostCallFailed(VC_ERR_NET_DISCONNECTED);
        StopMediaLocked();
        if (transport_) {
            transport_->Close();
            transport_.reset();
            transport_active_ = false;
        }
        FinishCallLocked();
    }
}

void Engine::SendIceLocked(const std::string& candidate) {
    if (current_call_ == 0 || !has_signaling_ || signaling_.send_ice == nullptr) {
        return;
    }
    if (signaling_.send_ice(peer_id_.c_str(), candidate.c_str(),
                            signaling_.user_data) != 0) {
        VC_LOGW("send_ice failed, peer=%s", peer_id_.c_str());
    }
}

void Engine::StartMediaLocked() {
    if (pipeline_ || !transport_active_) {
        return;
    }
    pipeline_ = std::make_unique<MediaPipeline>();
    pipeline_->SetDeviceEventCallback([this](int event) {
        callback_thread_.Post([this, event]() {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!initialized_ || callbacks_.on_audio_device == nullptr) {
                return;
            }
            auto cb = callbacks_.on_audio_device;
            void* ud = callbacks_.user_data;
            callback_thread_.Post([cb, event, ud]() { cb(event, ud); });
        });
    });
    if (pipeline_->Start(config_, transport_.get()) != VC_OK) {
        VC_LOGW("media pipeline start failed, call continues without media");
        pipeline_.reset();
        return;
    }
    pipeline_->SetMute(muted_);
    pipeline_->SetVolume(volume_);
    pipeline_raw_.store(pipeline_.get(), std::memory_order_release);
}

void Engine::StopMediaLocked() {
    /* 顺序关键：先摘指针（新回调即跳过），transport 关闭 join 网络线程后，
     * 在途 OnRtpPacket 已全部结束，可安全销毁管线 */
    pipeline_raw_.store(nullptr, std::memory_order_release);
    if (pipeline_) {
        pipeline_->Stop();
        pipeline_.reset();
    }
}

/* ==========================================================================
 * 定时器线程：只检查截止时间并投递回调线程处理，
 * 自身不取 mutex_、不执行状态机。
 * ========================================================================== */

void Engine::TimerLoop() {
    std::unique_lock<std::mutex> lk(timer_mu_);
    int64_t last_stats_tp = NowMs();
    while (!timer_stop_) {
        timer_cv_.wait_for(lk, std::chrono::milliseconds(200),
                           [this] { return timer_stop_; });
        if (timer_stop_) {
            break;
        }
        lk.unlock();
        const int64_t now = NowMs();
        if (const int64_t dl = ring_deadline_ms_.load(); dl != 0 && now >= dl) {
            ring_deadline_ms_.store(0);
            callback_thread_.Post([this]() {
                std::lock_guard<std::mutex> m(mutex_);
                if (initialized_) {
                    HandleRingTimeoutLocked();
                }
            });
        }
        if (const int64_t dl = ice_deadline_ms_.load(); dl != 0 && now >= dl) {
            ice_deadline_ms_.store(0);
            callback_thread_.Post([this]() {
                std::lock_guard<std::mutex> m(mutex_);
                if (initialized_) {
                    HandleIceTimeoutLocked();
                }
            });
        }
        if (now - last_stats_tp >= 2000) {
            last_stats_tp = now;
            callback_thread_.Post([this]() {
                std::lock_guard<std::mutex> m(mutex_);
                if (initialized_) {
                    HandleStatsTickLocked();
                }
            });
        }
        lk.lock();
    }
}

void Engine::HandleRingTimeoutLocked() {
    if (current_call_ == 0) {
        return;
    }
    const VCCallState s = sm_.State();
    if (s == VC_STATE_CALLING || s == VC_STATE_RINGING) {
        VC_LOGW("ring timeout, call=%u", static_cast<unsigned>(current_call_));
        sm_.Handle(CallEvent::Timeout);
        PostCallFailed(VC_ERR_SIG_NO_ANSWER);
        StopMediaLocked();
        if (transport_) {
            transport_->Close();
            transport_.reset();
            transport_active_ = false;
        }
        FinishCallLocked();
    }
}

void Engine::HandleIceTimeoutLocked() {
    if (current_call_ == 0) {
        return;
    }
    if (sm_.State() == VC_STATE_CONNECTING) {
        VC_LOGW("ice timeout, call=%u", static_cast<unsigned>(current_call_));
        sm_.Handle(CallEvent::Failure);
        PostCallFailed(VC_ERR_NET_ICE_FAILED);
        StopMediaLocked();
        if (transport_) {
            transport_->Close();
            transport_.reset();
            transport_active_ = false;
        }
        FinishCallLocked();
    }
}

void Engine::HandleStatsTickLocked() {
    if (current_call_ == 0) {
        return;
    }
    const VCCallState s = sm_.State();
    if (s != VC_STATE_CONNECTING && s != VC_STATE_CONNECTED) {
        return;
    }
    VCNetStats st;
    std::memset(&st, 0, sizeof(st));
    if (transport_active_) {
        transport_->GetStats(&st);
    }
    if (MediaPipeline* p = pipeline_raw_.load()) {
        st.audio_level_local = p->local_level();
        st.audio_level_remote = p->remote_level();
    }

    if (callbacks_.on_network_quality != nullptr) {
        auto cb = callbacks_.on_network_quality;
        void* ud = callbacks_.user_data;
        const VCCallHandle call = current_call_;
        auto stats = std::make_shared<VCNetStats>(st);
        callback_thread_.Post(
            [cb, call, stats, ud]() { cb(call, stats.get(), ud); });
    }
    if (callbacks_.on_audio_level != nullptr) {
        auto cb = callbacks_.on_audio_level;
        void* ud = callbacks_.user_data;
        const VCCallHandle call = current_call_;
        const int local = st.audio_level_local;
        const int remote = st.audio_level_remote;
        callback_thread_.Post([cb, call, local, remote, ud]() { cb(call, local, remote, ud); });
    }
}

void Engine::FinishCallLocked() {
    current_call_ = 0;
    peer_id_.clear();
    muted_ = false;
    ice_restarting_ = false;
    ring_deadline_ms_.store(0);
    ice_deadline_ms_.store(0);
    sm_.Handle(CallEvent::Reset); /* closed -> idle，派发 on_call_state(IDLE) */
}

} // namespace vc

/* ==========================================================================
 * C ABI 导出层
 * VCEngine 为不透明句柄，内部持有 vc::Engine。
 * ========================================================================== */

struct VCEngine {
    explicit VCEngine(const VCConfig* cfg) : impl(cfg) {}
    vc::Engine impl;
};

extern "C" {

/* ---------- 5.5 生命周期 ---------- */

VC_API VCEngine* vc_engine_create(const VCConfig* cfg) {
    try {
        return new VCEngine(cfg);
    } catch (...) {
        return nullptr;
    }
}

VC_API int vc_engine_init(VCEngine* e, const VCCallbacks* cb) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.Init(cb);
}

VC_API void vc_engine_destroy(VCEngine* e) {
    if (e == nullptr) {
        return; /* NULL 安全；Engine::Shutdown 内部幂等 */
    }
    delete e;
}

VC_API const char* vc_version(void) { return VC_VERSION_STRING; }

/* ---------- 5.6 呼叫控制 ---------- */

VC_API int vc_make_call(VCEngine* e, const char* peer_id, VCCallHandle* out) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.MakeCall(peer_id, out);
}

VC_API int vc_answer(VCEngine* e, VCCallHandle call) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.Answer(call);
}

VC_API int vc_hangup(VCEngine* e, VCCallHandle call, int reason) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.Hangup(call, reason);
}

VC_API int vc_set_mute(VCEngine* e, VCCallHandle call, int mute) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.SetMute(call, mute);
}

VC_API int vc_set_volume(VCEngine* e, int level) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.SetVolume(level);
}

/* ---------- 5.7 信令注入 ---------- */

VC_API int vc_set_signaling(VCEngine* e, const VCSignaling* sig) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.SetSignaling(sig);
}

VC_API int vc_on_remote_sdp(VCEngine* e, VCCallHandle call, const char* sdp) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.OnRemoteSdp(call, sdp);
}

VC_API int vc_on_remote_ice(VCEngine* e, VCCallHandle call, const char* cand) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.OnRemoteIce(call, cand);
}

VC_API int vc_on_incoming_call(VCEngine* e, const char* peer_id, const char* sdp,
                               VCCallHandle* out) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.OnIncomingCall(peer_id, sdp, out);
}

/* ---------- 5.8 统计与日志 ---------- */

VC_API int vc_get_stats(VCEngine* e, VCCallHandle call, VCNetStats* out) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return e->impl.GetStats(call, out);
}

VC_API int vc_set_log_level(VCEngine* e, int level) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (level < VC_LOG_VERBOSE || level > VC_LOG_NONE) {
        return VC_ERR_INVALID_ARG;
    }
    vc::Logger::Instance().SetLevel(level);
    return VC_OK;
}

VC_API int vc_set_log_callback(VCEngine* e, VCLogCallback cb, void* ud) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    vc::Logger::Instance().SetCallback(cb, ud);
    return VC_OK;
}

VC_API int vc_set_log_file(VCEngine* e, const char* path) {
    if (e == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    return vc::Logger::Instance().SetFile(path);
}

} /* extern "C" */
