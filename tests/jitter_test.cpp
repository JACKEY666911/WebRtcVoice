/*
 * jitter_test.cpp —— 抖动缓冲重排/去重/预缓冲/丢包跳过/序号回绕
 *
 * 审计报告 P1-1：原实现只是 SPSC FIFO，乱序包直接播放、不预缓冲，
 * 网络抖动时会出现顺序错乱和开播咔哒。本测试用确定性用例锁住新行为。
 */
#include "audio/jitter_buffer.h"

#include <cstdio>

namespace {

int g_fail = 0;

void Check(bool cond, const char* what, int line) {
    if (!cond) {
        std::printf("FAIL: %s (line %d)\n", what, line);
        ++g_fail;
    }
}

#define CHECK(cond) Check((cond), #cond, __LINE__)

vc::AudioFrame MakeFrame(int16_t v) {
    vc::AudioFrame f;
    f.data[0] = v;
    f.data[1] = v;
    return f;
}

/* 一个 20ms RTP 包含 2 个 10ms 帧 */
void PushPair(vc::JitterBuffer& jb, uint16_t seq, int16_t base) {
    jb.Push(seq, 0, MakeFrame(base));
    jb.Push(seq, 1, MakeFrame(static_cast<int16_t>(base + 1)));
}

/* 乱序到达仍按序号输出 */
void TestReorder() {
    vc::JitterBuffer jb(64, 3);
    PushPair(jb, 1, 10);
    PushPair(jb, 3, 30);
    PushPair(jb, 2, 20);

    vc::AudioFrame f;
    const int16_t expect[] = {10, 11, 20, 21, 30, 31};
    for (int16_t e : expect) {
        CHECK(jb.Pop(f));
        CHECK(f.data[0] == e);
    }
    CHECK(!jb.Pop(f));
}

/* 重复包只播一次 */
void TestDedup() {
    vc::JitterBuffer jb(64, 2);
    PushPair(jb, 1, 10);
    PushPair(jb, 1, 90); /* 重复序号，内容不同也应被丢弃 */
    vc::AudioFrame f;
    CHECK(jb.Pop(f) && f.data[0] == 10);
    CHECK(jb.Pop(f) && f.data[0] == 11);
    CHECK(!jb.Pop(f));
}

/* 未达预缓冲不出声 */
void TestPrebuffer() {
    vc::JitterBuffer jb(64, 3);
    vc::AudioFrame f;
    CHECK(!jb.Pop(f)); /* 无数据 */
    PushPair(jb, 1, 10); /* 仅 2 帧，未达 3 */
    CHECK(!jb.Pop(f));
    PushPair(jb, 2, 20); /* 累计 4 帧，达到预缓冲 */
    CHECK(jb.Pop(f) && f.data[0] == 10);
}

/* 缺包时每个 10ms 帧只跳过一次，不连续输出多帧 PLC；后续帧仍能输出 */
void TestLossSkip() {
    vc::JitterBuffer jb(64, 1);
    PushPair(jb, 1, 10);
    vc::AudioFrame f;
    CHECK(jb.Pop(f) && f.data[0] == 10);
    CHECK(jb.Pop(f) && f.data[0] == 11);

    /* seq 2 丢失，直接推 seq 3 */
    PushPair(jb, 3, 30);
    int misses = 0;
    bool got = false;
    for (int i = 0; i < 10; ++i) {
        if (jb.Pop(f)) {
            got = true;
            break;
        }
        ++misses;
    }
    CHECK(got);
    CHECK(f.data[0] == 30);
    /* 一个 20ms 包缺失 = 两帧，应恰好两次 Pop 未取到帧 */
    CHECK(misses == 2);
}

/* 16 位序号回绕后仍保持顺序 */
void TestWrap() {
    vc::JitterBuffer jb(64, 1);
    PushPair(jb, 65534, 10);
    PushPair(jb, 65535, 30);
    PushPair(jb, 0, 50);
    PushPair(jb, 1, 70);

    vc::AudioFrame f;
    const int16_t expect[] = {10, 11, 30, 31, 50, 51, 70, 71};
    for (int16_t e : expect) {
        CHECK(jb.Pop(f));
        CHECK(f.data[0] == e);
    }
}

} // namespace

int main() {
    TestReorder();
    TestDedup();
    TestPrebuffer();
    TestLossSkip();
    TestWrap();

    if (g_fail != 0) {
        std::printf("jitter: %d check(s) FAILED\n", g_fail);
        return 1;
    }
    std::printf("jitter: OK\n");
    return 0;
}
