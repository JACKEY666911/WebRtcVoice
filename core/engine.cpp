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

/* 输入长度上限（审计 P2-7）：拒绝畸形/超长输入，避免内存放大 */
constexpr std::size_t kMaxPeerIdLen = 256;
constexpr std::size_t kMaxSdpLen = 256 * 1024;
constexpr std::size_t kMaxCandidateLen = 4096;

bool TooLong(const char* s, std::size_t max) {
    return s != nullptr && std::strlen(s) > max;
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
    if (config_.codec_priority != 0) {
        /* 当前仅实现 Opus(0)；G.711 未实现，明确拒绝而不是静默按 Opus 运行 */
        VC_LOGE("unsupported codec_priority=%d (only 0=Opus)", config_.codec_priority);
        return VC_ERR_NOT_SUPPORTED;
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
        StopCallLocked();
        selftest_active_ = false;
        /* 复位通话残留状态，保证再次 Init 时引擎处于干净 idle（审计 P2-5） */
        current_call_ = 0;
        peer_id_.clear();
        muted_ = false;
        ice_restarting_ = false;
        ring_deadline_ms_.store(0);
        ice_deadline_ms_.store(0);
        sm_.ResetToIdle();
    }
    VC_LOGI("engine shutdown");
}

int Engine::MakeCall(const char* peer_id, VCCallHandle* out) {
    if (peer_id == nullptr || out == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (TooLong(peer_id, kMaxPeerIdLen)) {
        return VC_ERR_INVALID_ARG;
    }
    std::unique_lock<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() != VC_STATE_IDLE) {
        return VC_ERR_ALREADY_EXISTS; /* 单路约束 */
    }
    if (selftest_active_) {
        return VC_ERR_INVALID_STATE; /* 自检测试占用媒体链路 */
    }
    /* 未注入可用信令时不得静默发起"永远发不出 offer"的呼叫（审计 P2-6） */
    if (!has_signaling_ || signaling_.send_offer == nullptr) {
        return VC_ERR_INVALID_STATE;
    }

    *out = current_call_ = ++next_call_handle_;
    peer_id_ = peer_id;
    if (!sm_.Handle(CallEvent::MakeCall)) { /* idle -> calling */
        current_call_ = 0;
        return VC_ERR_INVALID_STATE;
    }
    VC_LOGI("make_call peer=%s call=%u", peer_id, static_cast<unsigned>(*out));

    /* 先迁移成功再执行动作（硬约束 4）：创建传输 + 生成 offer + 信令发出 */
    const uint64_t gen = transport_gen_.fetch_add(1, std::memory_order_relaxed) + 1;
    listener_ = std::make_unique<CallListener>(this, gen);
    transport_ = std::make_unique<RtcTransport>();
    const int crc = transport_->Create(config_, listener_.get(), /*as_answerer=*/false);
    if (crc != VC_OK) {
        transport_.reset();
        listener_.reset();
        sm_.Handle(CallEvent::Hangup);
        FinishCallLocked();
        return crc;
    }
    transport_active_ = true;

    std::string offer;
    int rc = transport_->CreateOffer(offer);
    if (rc != VC_OK) {
        StopCallLocked();
        sm_.Handle(CallEvent::Hangup);
        FinishCallLocked();
        return rc;
    }
    auto send_offer = signaling_.send_offer;
    void* ud = signaling_.user_data;
    std::string peer = peer_id_;
    const VCCallHandle call = *out;
    /* 锁外调用用户信令回调，避免用户重入引擎时死锁（审计 P1-1） */
    lk.unlock();
    const int send_rc = send_offer(peer.c_str(), offer.c_str(), ud);
    lk.lock();
    if (current_call_ != call) {
        return send_rc != 0 ? VC_ERR_SIG_SEND : VC_OK; /* 回调内已挂断/重入 */
    }
    if (send_rc != 0) {
        /* 信令发送失败回滚 */
        sm_.Handle(CallEvent::Hangup);
        StopCallLocked();
        FinishCallLocked();
        return VC_ERR_SIG_SEND;
    }
    /* 启动响铃超时（ring_timeout_ms） */
    ring_deadline_ms_.store(NowMs() + config_.ring_timeout_ms);

    return VC_OK;
}

int Engine::Answer(VCCallHandle call) {
    std::unique_lock<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    /* 无传输的来电只能停在 ringing：不得先迁到 connecting 再返回成功（审计 P1-5） */
    if (!transport_active_ || !transport_) {
        return VC_ERR_INVALID_STATE;
    }
    /* 无法回送 answer 时不得接听（审计 P2-6） */
    if (!has_signaling_ || signaling_.send_answer == nullptr) {
        return VC_ERR_INVALID_STATE;
    }
    if (!sm_.Handle(CallEvent::LocalAnswer)) { /* 仅 ringing 允许 */
        return VC_ERR_INVALID_STATE;
    }
    VC_LOGI("answer call=%u", static_cast<unsigned>(call));

    std::string answer;
    const int arc = transport_->CreateAnswer(answer);
    if (arc != VC_OK) {
        FailCallLocked(arc);
        return arc;
    }

    const bool has_signal = has_signaling_ && signaling_.send_answer != nullptr;
    auto send_answer = signaling_.send_answer;
    void* ud = signaling_.user_data;
    std::string peer = peer_id_;
    const VCCallHandle call_id = call;
    /* 锁外发送 answer，避免用户信令回调重入引擎造成死锁（审计 P1-1） */
    lk.unlock();
    const int send_rc = has_signal ? send_answer(peer.c_str(), answer.c_str(), ud) : 0;
    lk.lock();
    if (current_call_ != call_id || sm_.State() != VC_STATE_CONNECTING) {
        return send_rc != 0 ? VC_ERR_SIG_SEND : VC_OK; /* 发送期间被并发挂断 */
    }
    if (send_rc != 0) {
        FailCallLocked(VC_ERR_SIG_SEND);
        return VC_ERR_SIG_SEND;
    }

    const int mrc = StartMediaLocked(); /* 被叫接听即启动媒体链路 */
    if (mrc != VC_OK) {
        /* 设备/编解码不可用：通知对端后终止无媒体通话 */
        PostHangupLocked(mrc);
        FailCallLocked(mrc);
        return mrc;
    }
    ring_deadline_ms_.store(0);
    ice_deadline_ms_.store(NowMs() + config_.ice_timeout_ms);
    return VC_OK;
}

int Engine::Hangup(VCCallHandle call, int reason) {
    std::unique_lock<std::mutex> lk(mutex_);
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
    const bool has_signal = has_signaling_ && signaling_.send_hangup != nullptr;
    auto send_hangup = signaling_.send_hangup;
    void* ud = signaling_.user_data;
    std::string peer = peer_id_;
    StopCallLocked();
    FinishCallLocked();
    /* 锁外发送 hangup，避免持锁调用用户信令回调（审计 P1-1） */
    lk.unlock();
    if (has_signal) {
        send_hangup(peer.c_str(), reason, ud);
    }
    return VC_OK;
}

int Engine::FailCall(VCCallHandle call, int reason) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() == VC_STATE_IDLE) {
        return VC_ERR_INVALID_STATE;
    }
    if (call == 0 || call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    VC_LOGI("remote fail call=%u reason=%d", static_cast<unsigned>(call), reason);
    /* 对端已结束/拒接：不再回发 hangup，只派发 on_call_failed + CLOSED 并清理 */
    FailCallLocked(reason);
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

/* ---------- 本地自检（self-test） ---------- */

int Engine::StartSelfTest(int enable_ns, int enable_agc) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (selftest_active_) {
        return VC_OK; /* 幂等 */
    }
    if (current_call_ != 0) {
        return VC_ERR_INVALID_STATE; /* 通话中禁止自检 */
    }
    VCConfig cfg = config_;
    cfg.enable_aec = 0; /* 自检必须关 AEC，否则扬声器声音会被消除 */
    cfg.enable_ns = enable_ns ? 1 : 0;
    cfg.enable_agc = enable_agc ? 1 : 0;

    auto p = std::make_unique<MediaPipeline>();
    const int rc = p->Start(cfg, nullptr);
    if (rc != VC_OK) {
        VC_LOGW("selftest start failed rc=%d", rc);
        return rc;
    }
    p->SetVolume(volume_);
    pipeline_ = std::move(p);
    pipeline_raw_.store(pipeline_.get(), std::memory_order_release);
    selftest_active_ = true;
    VC_LOGI("selftest started (ns=%d agc=%d)", cfg.enable_ns, cfg.enable_agc);
    return VC_OK;
}

int Engine::StopSelfTest() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!selftest_active_) {
        return VC_OK; /* 幂等 */
    }
    pipeline_raw_.store(nullptr, std::memory_order_release);
    if (pipeline_) {
        pipeline_->Stop();
        pipeline_.reset();
    }
    selftest_active_ = false;
    VC_LOGI("selftest stopped");
    return VC_OK;
}

int Engine::GetAudioLevels(int* capture_level, int* render_level) {
    if (capture_level == nullptr && render_level == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (!selftest_active_) {
        return VC_ERR_INVALID_STATE;
    }
    MediaPipeline* p = pipeline_raw_.load(std::memory_order_acquire);
    if (p == nullptr) {
        return VC_ERR_INVALID_STATE;
    }
    if (capture_level != nullptr) {
        *capture_level = p->local_level();
    }
    if (render_level != nullptr) {
        *render_level = p->remote_level();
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

int Engine::SetSignalingConnected(int connected) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (callbacks_.on_signaling_conn != nullptr) {
        auto cb = callbacks_.on_signaling_conn;
        void* ud = callbacks_.user_data;
        const int state = connected ? 1 : 0;
        callback_thread_.Post([cb, state, ud]() { cb(state, ud); });
    }
    return VC_OK;
}

int Engine::OnIncomingCall(const char* peer_id, const char* sdp, VCCallHandle* out) {
    if (peer_id == nullptr || sdp == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (TooLong(peer_id, kMaxPeerIdLen) || TooLong(sdp, kMaxSdpLen)) {
        return VC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (sm_.State() != VC_STATE_IDLE) {
        return VC_ERR_SIG_BUSY; /* 通话中收到新来电按占线处理 */
    }
    if (selftest_active_) {
        return VC_ERR_INVALID_STATE; /* 自检测试占用媒体链路 */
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
    const uint64_t gen = transport_gen_.fetch_add(1, std::memory_order_relaxed) + 1;
    listener_ = std::make_unique<CallListener>(this, gen);
    transport_ = std::make_unique<RtcTransport>();
    const int crc = transport_->Create(config_, listener_.get(), /*as_answerer=*/true);
    if (crc != VC_OK) {
        transport_.reset();
        listener_.reset();
        FailCallLocked(crc);
        return crc;
    }
    transport_active_ = true;
    if (transport_->SetRemoteSdp(sdp, true) != VC_OK) {
        FailCallLocked(VC_ERR_INVALID_ARG);
        return VC_ERR_INVALID_ARG;
    }
    return VC_OK;
}

int Engine::OnRemoteSdp(VCCallHandle call, const char* sdp) {
    if (sdp == nullptr) {
        return VC_ERR_INVALID_ARG;
    }
    if (TooLong(sdp, kMaxSdpLen)) {
        return VC_ERR_INVALID_ARG;
    }
    std::unique_lock<std::mutex> lk(mutex_);
    if (!initialized_) {
        return VC_ERR_NOT_INITIALIZED;
    }
    if (call != current_call_) {
        return VC_ERR_INVALID_ARG;
    }
    if (sm_.State() == VC_STATE_CALLING) {
        /* 主叫收到被叫 answer：calling -> connecting */
        if (!transport_active_ || !transport_) {
            return VC_ERR_INVALID_STATE; /* 无传输不得停在半连接状态（审计 P1-5） */
        }
        if (!sm_.Handle(CallEvent::RemoteAnswer)) {
            return VC_ERR_INVALID_STATE;
        }
        if (transport_->SetRemoteSdp(sdp, false) != VC_OK) {
            FailCallLocked(VC_ERR_INVALID_ARG);
            return VC_ERR_INVALID_ARG;
        }
        const int mrc = StartMediaLocked(); /* 主叫收到 answer 后启动媒体链路 */
        if (mrc != VC_OK) {
            /* 设备/编解码不可用：通知对端后终止无媒体通话 */
            PostHangupLocked(mrc);
            FailCallLocked(mrc);
            return mrc;
        }
        ring_deadline_ms_.store(0);
        ice_deadline_ms_.store(NowMs() + config_.ice_timeout_ms);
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
                auto send_answer = signaling_.send_answer;
                void* ud = signaling_.user_data;
                std::string peer = peer_id_;
                /* 锁外发送，避免持锁调用用户信令回调（审计 P1-1） */
                lk.unlock();
                send_answer(peer.c_str(), answer.c_str(), ud);
                lk.lock();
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
    if (TooLong(cand, kMaxCandidateLen)) {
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
 * 每次通话一个 CallListener，携带代次；旧 transport 的迟到事件在执行时被丢弃。
 * ========================================================================== */

void Engine::CallListener::OnIceState(VCIceState state) {
    Engine* e = engine_;
    const uint64_t gen = gen_;
    e->callback_thread_.Post([e, gen, state]() {
        std::lock_guard<std::mutex> lk(e->mutex_);
        if (!e->initialized_ ||
            gen != e->transport_gen_.load(std::memory_order_acquire)) {
            return; /* 通话已结束或属于旧 transport */
        }
        e->HandleIceStateLocked(state);
    });
}

void Engine::CallListener::OnIceCandidate(const std::string& candidate) {
    Engine* e = engine_;
    const uint64_t gen = gen_;
    e->callback_thread_.Post([e, gen, candidate]() {
        std::string peer;
        int (*send_ice)(const char*, const char*, void*) = nullptr;
        void* ud = nullptr;
        {
            std::lock_guard<std::mutex> lk(e->mutex_);
            if (!e->initialized_ || e->current_call_ == 0 ||
                gen != e->transport_gen_.load(std::memory_order_acquire)) {
                return;
            }
            if (!e->has_signaling_ || e->signaling_.send_ice == nullptr) {
                return;
            }
            peer = e->peer_id_;
            send_ice = e->signaling_.send_ice;
            ud = e->signaling_.user_data;
        }
        /* 锁外调用用户信令回调（审计 P1-1） */
        if (send_ice(peer.c_str(), candidate.c_str(), ud) != 0) {
            VC_LOGW("send_ice failed, peer=%s", peer.c_str());
        }
    });
}

void Engine::CallListener::OnConnected() {
    Engine* e = engine_;
    const uint64_t gen = gen_;
    e->callback_thread_.Post([e, gen]() {
        std::lock_guard<std::mutex> lk(e->mutex_);
        if (!e->initialized_ || e->current_call_ == 0 ||
            gen != e->transport_gen_.load(std::memory_order_acquire)) {
            return; /* 迟到的 connected 事件不得串到新通话 */
        }
        e->HandleConnectedLocked();
    });
}

void Engine::CallListener::OnRtpPacket(const uint8_t* data, std::size_t len) {
    Engine* e = engine_;
    if (gen_ != e->transport_gen_.load(std::memory_order_acquire)) {
        return; /* 旧 transport 的包直接丢弃 */
    }
    /* 生命周期安全由 StopCallLocked 的顺序保证：先摘 pipeline_raw_ 并关闭
     * transport（join 本线程），之后才销毁管线，故此处指针必然有效。 */
    if (MediaPipeline* p = e->pipeline_raw_.load(std::memory_order_acquire)) {
        p->OnRtpPacket(data, len);
    }
}

void Engine::CallListener::OnDisconnected() {
    Engine* e = engine_;
    const uint64_t gen = gen_;
    e->callback_thread_.Post([e, gen]() {
        std::lock_guard<std::mutex> lk(e->mutex_);
        if (!e->initialized_ || e->current_call_ == 0 ||
            gen != e->transport_gen_.load(std::memory_order_acquire)) {
            return;
        }
        e->HandleDisconnectedLocked();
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
            /* 统一失败出口：关 transport、停管线、复位状态（审计 P0-2/P1-6） */
            FailCallLocked(VC_ERR_NET_ICE_FAILED);
        }
    }
}

void Engine::HandleConnectedLocked() {
    if (sm_.State() == VC_STATE_CONNECTING) {
        sm_.Handle(CallEvent::IceConnected); /* connecting -> connected */
        ice_deadline_ms_.store(0);           /* 清除连接超时，避免空操作回调（审计 P3-5） */
        VC_LOGI("call connected (ICE+DTLS ready)");
    }
    if (ice_restarting_) {
        ice_restarting_ = false;
        ice_deadline_ms_.store(0); /* ICE restart 完成，取消独立超时（审计 P2-8） */
        VC_LOGI("ICE restart completed");
    }
}

void Engine::HandleDisconnectedLocked() {
    const VCCallState s = sm_.State();
    if (s != VC_STATE_CONNECTED) {
        return;
    }
    /* 先尝试 ICE restart 保通话（网络切换），失败才判死 */
    if (!ice_restarting_ && transport_active_ && has_signaling_ &&
        signaling_.send_offer != nullptr) {
        std::string offer;
        if (transport_->RestartIce(offer) == VC_OK) {
            ice_restarting_ = true;
            /* ICE restart 独立超时：挂起不恢复时由 HandleIceTimeoutLocked 终止（审计 P2-8） */
            ice_deadline_ms_.store(NowMs() + config_.ice_timeout_ms);
            auto cb = signaling_.send_offer;
            void* ud = signaling_.user_data;
            std::string peer = peer_id_;
            const VCCallHandle call = current_call_;
            /* 已持锁：offer 发送投递到回调线程，失败后再回锁终止通话（审计 P1-1） */
            callback_thread_.Post([this, cb, peer = std::move(peer),
                                   offer = std::move(offer), ud, call]() {
                if (cb(peer.c_str(), offer.c_str(), ud) == 0) {
                    return;
                }
                std::lock_guard<std::mutex> lk(mutex_);
                if (!initialized_ || current_call_ != call ||
                    sm_.State() != VC_STATE_CONNECTED) {
                    return;
                }
                VC_LOGW("ICE restart offer send failed, closing call");
                FailCallLocked(VC_ERR_NET_DISCONNECTED);
            });
            VC_LOGI("network disconnected, ICE restart initiated");
            return;
        }
        VC_LOGW("ICE restart failed, closing call");
    }
    FailCallLocked(VC_ERR_NET_DISCONNECTED);
}

int Engine::StartMediaLocked() {
    if (pipeline_ || !transport_active_) {
        return VC_OK;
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
    /* 把协商结果交给管线：动态 PT 与 transport 一致的 SSRC（审计 P1-2 / P2-2） */
    pipeline_->SetLocalSsrc(transport_->LocalSsrc());
    pipeline_->SetPayloadType(transport_->NegotiatedPayloadType());
    const int rc = pipeline_->Start(config_, transport_.get());
    if (rc != VC_OK) {
        VC_LOGE("media pipeline start failed rc=%d", rc);
        pipeline_->Stop();
        pipeline_.reset();
        return rc;
    }
    pipeline_->SetMute(muted_);
    pipeline_->SetVolume(volume_);
    pipeline_raw_.store(pipeline_.get(), std::memory_order_release);
    return VC_OK;
}

void Engine::StopCallLocked() {
    /* 顺序关键（审计 P0-1/P1-6）：
     * 1) 代次自增：在途/排队事件立即失效；
     * 2) 摘 pipeline_raw_：新 RTP 回调直接跳过；
     * 3) 关闭 transport：join 网络线程，在途 OnRtpPacket 全部结束后才继续；
     * 4) 释放监听器并销毁管线，此时不可能再有回调引用管线。 */
    transport_gen_.fetch_add(1, std::memory_order_acq_rel);
    pipeline_raw_.store(nullptr, std::memory_order_release);
    if (transport_) {
        transport_->Close();
        transport_.reset();
    }
    transport_active_ = false;
    listener_.reset();
    if (pipeline_) {
        pipeline_->Stop();
        pipeline_.reset();
    }
}

void Engine::FailCallLocked(int errcode) {
    const VCCallState s = sm_.State();
    if (s == VC_STATE_IDLE || s == VC_STATE_CLOSED) {
        return;
    }
    /* 先派发失败原因，再派发 CLOSED，UI 不会先看到关闭再看到失败（审计 P2-12） */
    PostCallFailed(errcode);
    sm_.Handle(CallEvent::Failure);
    StopCallLocked();
    FinishCallLocked();
}

void Engine::PostHangupLocked(int reason) {
    if (!has_signaling_ || signaling_.send_hangup == nullptr) {
        return;
    }
    auto cb = signaling_.send_hangup;
    void* ud = signaling_.user_data;
    std::string peer = peer_id_;
    /* 投递到回调线程，避免持 mutex_ 调用用户信令回调（审计 P1-1） */
    callback_thread_.Post([cb, peer = std::move(peer), reason, ud]() {
        cb(peer.c_str(), reason, ud);
    });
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
        FailCallLocked(VC_ERR_SIG_NO_ANSWER);
    }
}

void Engine::HandleIceTimeoutLocked() {
    if (current_call_ == 0) {
        return;
    }
    const VCCallState s = sm_.State();
    if (s == VC_STATE_CONNECTING) {
        VC_LOGW("ice timeout, call=%u", static_cast<unsigned>(current_call_));
        FailCallLocked(VC_ERR_NET_ICE_FAILED);
    } else if (s == VC_STATE_CONNECTED && ice_restarting_) {
        /* ICE restart 长期未恢复：按断线处理（审计 P2-8） */
        VC_LOGW("ice restart timeout, call=%u", static_cast<unsigned>(current_call_));
        FailCallLocked(VC_ERR_NET_DISCONNECTED);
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
        /* 执行前复核通话身份：结束后不再派发旧通话的统计（审计 P2-10） */
        callback_thread_.Post([this, cb, call, stats, ud]() {
            {
                std::lock_guard<std::mutex> lk(mutex_);
                if (!initialized_ || current_call_ != call) {
                    return;
                }
            }
            cb(call, stats.get(), ud);
        });
    }
    if (callbacks_.on_audio_level != nullptr) {
        auto cb = callbacks_.on_audio_level;
        void* ud = callbacks_.user_data;
        const VCCallHandle call = current_call_;
        const int local = st.audio_level_local;
        const int remote = st.audio_level_remote;
        callback_thread_.Post([this, cb, call, local, remote, ud]() {
            {
                std::lock_guard<std::mutex> lk(mutex_);
                if (!initialized_ || current_call_ != call) {
                    return;
                }
            }
            cb(call, local, remote, ud);
        });
    }
}

void Engine::FinishCallLocked() {
    /* 先派发 closed -> idle，此时 current_call_ 仍保留，
     * 保证 on_call_state(IDLE) 的 call 与其他状态一致（审计 P2-10） */
    sm_.Handle(CallEvent::Reset);
    current_call_ = 0;
    peer_id_.clear();
    muted_ = false;
    ice_restarting_ = false;
    ring_deadline_ms_.store(0);
    ice_deadline_ms_.store(0);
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
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.Init(cb);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API void vc_engine_destroy(VCEngine* e) {
    try {
        delete e; /* NULL 安全；Engine::Shutdown 内部幂等 */
    } catch (...) {
        /* 析构不得把异常抛过 C ABI 边界 */
    }
}

VC_API const char* vc_version(void) { return VC_VERSION_STRING; }

/* ---------- 5.6 呼叫控制 ---------- */

VC_API int vc_make_call(VCEngine* e, const char* peer_id, VCCallHandle* out) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.MakeCall(peer_id, out);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_answer(VCEngine* e, VCCallHandle call) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.Answer(call);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_hangup(VCEngine* e, VCCallHandle call, int reason) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.Hangup(call, reason);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_fail_call(VCEngine* e, VCCallHandle call, int reason) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.FailCall(call, reason);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_mute(VCEngine* e, VCCallHandle call, int mute) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.SetMute(call, mute);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_volume(VCEngine* e, int level) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.SetVolume(level);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

/* ---------- 本地自检（self-test） ---------- */

VC_API int vc_start_selftest(VCEngine* e, int enable_ns, int enable_agc) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.StartSelfTest(enable_ns, enable_agc);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_stop_selftest(VCEngine* e) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.StopSelfTest();
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_get_audio_levels(VCEngine* e, int* capture_level, int* render_level) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.GetAudioLevels(capture_level, render_level);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

/* ---------- 5.7 信令注入 ---------- */

VC_API int vc_set_signaling(VCEngine* e, const VCSignaling* sig) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.SetSignaling(sig);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_signaling_connected(VCEngine* e, int connected) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.SetSignalingConnected(connected);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_on_remote_sdp(VCEngine* e, VCCallHandle call, const char* sdp) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.OnRemoteSdp(call, sdp);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_on_remote_ice(VCEngine* e, VCCallHandle call, const char* cand) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.OnRemoteIce(call, cand);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_on_incoming_call(VCEngine* e, const char* peer_id, const char* sdp,
                               VCCallHandle* out) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.OnIncomingCall(peer_id, sdp, out);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

/* ---------- 5.8 统计与日志 ---------- */

VC_API int vc_get_stats(VCEngine* e, VCCallHandle call, VCNetStats* out) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return e->impl.GetStats(call, out);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_log_level(VCEngine* e, int level) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        if (level < VC_LOG_VERBOSE || level > VC_LOG_NONE) {
            return VC_ERR_INVALID_ARG;
        }
        vc::Logger::Instance().SetLevel(level);
        return VC_OK;
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_log_callback(VCEngine* e, VCLogCallback cb, void* ud) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        vc::Logger::Instance().SetCallback(cb, ud);
        return VC_OK;
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

VC_API int vc_set_log_file(VCEngine* e, const char* path) {
    try {
        if (e == nullptr) {
            return VC_ERR_INVALID_ARG;
        }
        return vc::Logger::Instance().SetFile(path);
    } catch (...) {
        return VC_ERR_INTERNAL;
    }
}

} /* extern "C" */
