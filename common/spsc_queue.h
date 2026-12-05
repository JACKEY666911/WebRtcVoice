#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace vc {

// 单生产者单消费者无锁环形队列（音频线程 <-> 网络线程交换 PCM）。
// 容量在构造时固定；TryPush / TryPop 不阻塞、热路径无内存分配。
// 注意：仅支持“一个生产者线程 + 一个消费者线程”的用法。
template <typename T>
class SpscQueue {
public:
    explicit SpscQueue(std::size_t capacity)
        : cap_(capacity + 1), buf_(capacity + 1), head_(0), tail_(0) {}

    /* 生产者侧：队列满返回 false */
    bool TryPush(const T& item) {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) % cap_;
        if (next == tail_.load(std::memory_order_acquire)) {
            return false;
        }
        buf_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    /* 消费者侧：队列空返回 false */
    bool TryPop(T& item) {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return false;
        }
        item = buf_[tail];
        tail_.store((tail + 1) % cap_, std::memory_order_release);
        return true;
    }

    bool Empty() const {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }

private:
    const std::size_t cap_;
    std::vector<T> buf_;
    std::atomic<std::size_t> head_; /* 写端：仅生产者修改 */
    std::atomic<std::size_t> tail_; /* 读端：仅消费者修改 */
};

} // namespace vc
