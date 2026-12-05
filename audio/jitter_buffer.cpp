#include "audio/jitter_buffer.h"

// JitterBuffer 当前为头文件内联实现（无锁队列薄封装）。
// TODO(Flash): 增加目标深度控制（欠载/过载时平滑调整）；
// TODO(Flash): 替换为 WebRTC NetEq。

namespace vc {
namespace {

/* 占位：保证本编译单元非空，后续实现落在此文件 */
[[maybe_unused]] inline void JitterBufferPlaceholder() {}

} // namespace
} // namespace vc
