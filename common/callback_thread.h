#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace vc {

// 回调线程：所有用户回调投递到本线程串行派发，保证不重入。
// 状态存放在 shared_ptr 中：允许在回调线程内部调用 Stop()（例如用户在回调里
// 销毁引擎）——此时 detach 自身而不是 join 自身，线程退出过程中不会再访问
// 已销毁的 CallbackThread 成员。
class CallbackThread {
public:
    CallbackThread();
    ~CallbackThread();

    CallbackThread(const CallbackThread&) = delete;
    CallbackThread& operator=(const CallbackThread&) = delete;

    void Start();
    void Stop();
    /* 投递回调；队列达到上限（1024）时丢弃最新事件并计数，防止用户回调变慢时
     * 事件无限堆积。控制面事件不应依赖本队列做可靠传输。 */
    void Post(std::function<void()> fn);
    uint64_t DroppedCount() const { return dropped_.load(std::memory_order_relaxed); }

private:
    struct State {
        static constexpr std::size_t kMaxPending = 1024;
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;
        bool running = false;
        bool stop = false;
    };

    static void Run(std::shared_ptr<State> state);

    std::shared_ptr<State> state_;
    std::mutex join_mu_; /* 串行化 thread_ 的启动/停止 */
    std::thread thread_;
    std::atomic<uint64_t> dropped_{0}; /* 因队列满被丢弃的事件数（观测用） */
};

} // namespace vc
