#pragma once

#include "webrtc_voice.h"

#include <cstdio>
#include <mutex>

// 内部日志模块：
//   - 级别过滤、可选回调输出、可选落盘；线程安全。
//   - 注意：音频线程上不允许打日志（无阻塞约束）。
namespace vc {

class Logger {
public:
    static Logger& Instance();

    /* 以下配置均为进程级全局（Logger 单例），与引擎句柄无关：
     * 多引擎共享同一日志级别/回调/文件。 */
    void SetLevel(int level); /* VCLogLevel */
    int  Level() const;
    void SetCallback(VCLogCallback cb, void* ud); /* 回调在锁外调用，可安全再写日志（防重入） */
    int  SetFile(const char* path); /* NULL/空串表示关闭落盘；文件存活到进程退出或再次 SetFile */
    void Write(int level, const char* fmt, ...);

private:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    mutable std::mutex mu_;
    int level_ = VC_LOG_INFO;
    VCLogCallback cb_ = nullptr;
    void* cb_ud_ = nullptr;
    std::FILE* file_ = nullptr;
};

} // namespace vc

#define VC_LOGV(...) ::vc::Logger::Instance().Write(VC_LOG_VERBOSE, __VA_ARGS__)
#define VC_LOGD(...) ::vc::Logger::Instance().Write(VC_LOG_DEBUG, __VA_ARGS__)
#define VC_LOGI(...) ::vc::Logger::Instance().Write(VC_LOG_INFO, __VA_ARGS__)
#define VC_LOGW(...) ::vc::Logger::Instance().Write(VC_LOG_WARN, __VA_ARGS__)
#define VC_LOGE(...) ::vc::Logger::Instance().Write(VC_LOG_ERROR, __VA_ARGS__)
