#pragma once

#include <atomic>
#include <cstddef>
#include <vector>

namespace vc {

// 单生产者单消费者无锁环形队列（音频线程 <-> 网络线程交换 PCM）。
// 容量在构造时固定并向上取整为 2 的幂（索引用位与，避免取模）；
// TryPush / TryPop 不阻塞、热路径无内存分配。
// head_ / tail_ 分处不同缓存行，避免生产者与消费者伪共享。
// 注意：仅支持“一个生产者线程 + 一个消费者线程”的用法。
template <typename T>
class SpscQueue {
public:
    explicit SpscQueue(std::size_t capacity)
        : mask_(NextPow2(capacity + 1) - 1), buf_(mask_ + 1) {}

    /* 生产者侧：队列满返回 false */
    bool TryPush(const T& item) {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & mask_;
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
        tail_.store((tail + 1) & mask_, std::memory_order_release);
        return true;
    }

    bool Empty() const {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }

private:
    static std::size_t NextPow2(std::size_t n) {
        std::size_t p = 1;
        while (p < n) {
            p <<= 1;
        }
        return p;
    }

    const std::size_t mask_;
    std::vector<T> buf_;
    alignas(64) std::atomic<std::size_t> head_{0}; /* 写端：仅生产者修改 */
    alignas(64) std::atomic<std::size_t> tail_{0}; /* 读端：仅消费者修改 */
};

} // namespace vc
