#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace vc {

// 回调线程：所有用户回调投递到本线程串行派发，保证不重入。
// Stop() 清空未派发事件并等待线程退出（引擎销毁后不再触发用户回调）。
class CallbackThread {
public:
    CallbackThread() = default;
    ~CallbackThread();

    CallbackThread(const CallbackThread&) = delete;
    CallbackThread& operator=(const CallbackThread&) = delete;

    void Start();
    void Stop();
    void Post(std::function<void()> fn);

private:
    void Run();

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::thread thread_;
    bool running_ = false;
    bool stop_ = false;
};

} // namespace vc
