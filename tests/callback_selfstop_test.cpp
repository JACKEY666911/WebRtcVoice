/*
 * callback_selfstop_test.cpp —— 回调线程自杀防护回归（审计 P1-3）
 *
 * 用户在回调内销毁引擎时，CallbackThread::Stop 会由回调线程自身调用。
 * 旧实现会 join 自身造成死锁；修复后必须能正常返回，且后续析构不崩溃。
 */
#include "common/callback_thread.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

int main() {
    /* P2-4：队列上限——消费者被阻塞时狂投递，必须丢弃而不是无限增长 */
    {
        vc::CallbackThread overflow;
        overflow.Start();
        std::atomic<bool> release{false};
        overflow.Post([&release]() {
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        for (int i = 0; i < 2000; ++i) {
            overflow.Post([]() {});
        }
        const uint64_t dropped = overflow.DroppedCount();
        release.store(true);
        overflow.Stop();
        if (dropped == 0) {
            printf("FAIL: callback queue did not apply overflow policy\n");
            return 1;
        }
        printf("callback queue dropped=%llu\n",
               static_cast<unsigned long long>(dropped));
    }

    auto* ct = new vc::CallbackThread();
    ct->Start();

    std::atomic<bool> stopped{false};
    ct->Post([ct, &stopped]() {
        ct->Stop(); /* 回调线程内停止自身 */
        stopped.store(true);
    });

    for (int i = 0; i < 200 && !stopped.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!stopped.load()) {
        printf("FAIL: self-stop did not return (deadlock)\n");
        delete ct;
        return 1;
    }

    /* 此时回调线程已处于退出流程，销毁对象不得崩溃或挂起 */
    delete ct;
    printf("callback_selfstop: OK\n");
    return 0;
}
