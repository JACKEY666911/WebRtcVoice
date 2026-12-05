#include "common/callback_thread.h"

namespace vc {

CallbackThread::~CallbackThread() { Stop(); }

void CallbackThread::Start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) {
        return;
    }
    stop_ = false;
    running_ = true;
    thread_ = std::thread(&CallbackThread::Run, this);
}

void CallbackThread::Stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_) {
            return;
        }
        stop_ = true;
        queue_.clear(); /* 销毁开始后不再派发用户回调 */
        cv_.notify_all();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lk(mu_);
    running_ = false;
}

void CallbackThread::Post(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || !running_) {
            return;
        }
        queue_.push_back(std::move(fn));
    }
    cv_.notify_one();
}

void CallbackThread::Run() {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
            if (stop_) {
                return;
            }
            fn = std::move(queue_.front());
            queue_.pop_front();
        }
        /* 用户回调：约定不得阻塞 */
        if (fn) {
            fn();
        }
    }
}

} // namespace vc
