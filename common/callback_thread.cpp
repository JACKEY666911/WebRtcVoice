#include "common/callback_thread.h"

namespace vc {

CallbackThread::CallbackThread() : state_(std::make_shared<State>()) {}

CallbackThread::~CallbackThread() { Stop(); }

void CallbackThread::Start() {
    std::lock_guard<std::mutex> jl(join_mu_);
    std::lock_guard<std::mutex> sl(state_->mu);
    if (state_->running) {
        return;
    }
    state_->stop = false;
    state_->running = true;
    thread_ = std::thread(&CallbackThread::Run, state_);
}

void CallbackThread::Stop() {
    std::thread doomed;
    {
        std::lock_guard<std::mutex> jl(join_mu_);
        const std::shared_ptr<State> st = state_;
        {
            std::lock_guard<std::mutex> sl(st->mu);
            if (!st->running) {
                return;
            }
            const bool self =
                thread_.joinable() && thread_.get_id() == std::this_thread::get_id();
            st->stop = true;
            st->queue.clear(); /* 销毁开始后不再派发用户回调 */
            st->cv.notify_all();
            if (self) {
                /* 回调线程内销毁引擎：join 自身会死锁。detach 后由 Run 自行退出，
                 * Run 持有 state 的 shared_ptr，不依赖 CallbackThread 对象存活。 */
                thread_.detach();
                st->running = false;
                return;
            }
        }
        if (thread_.joinable()) {
            doomed = std::move(thread_);
        }
    }
    if (doomed.joinable()) {
        doomed.join();
    }
    std::lock_guard<std::mutex> sl(state_->mu);
    state_->running = false;
}

void CallbackThread::Post(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    const std::shared_ptr<State> st = state_;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->stop || !st->running) {
            return;
        }
        if (st->queue.size() >= State::kMaxPending) {
            /* 丢弃最新事件：保护内存与回调延迟，不阻塞生产者（审计 P2-4） */
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        st->queue.push_back(std::move(fn));
    }
    st->cv.notify_one();
}

void CallbackThread::Run(std::shared_ptr<State> st) {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(st->mu);
            st->cv.wait(lk, [&st] { return st->stop || !st->queue.empty(); });
            if (st->stop) {
                return;
            }
            fn = std::move(st->queue.front());
            st->queue.pop_front();
        }
        /* 用户回调：约定不得阻塞 */
        if (fn) {
            fn();
        }
    }
}

} // namespace vc
