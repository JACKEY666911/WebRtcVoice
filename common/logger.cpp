#include "common/logger.h"

#include <cstdarg>
#include <cstdio>

namespace vc {

Logger& Logger::Instance() {
    static Logger inst;
    return inst;
}

Logger::~Logger() {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

void Logger::SetLevel(int level) {
    std::lock_guard<std::mutex> lk(mu_);
    level_ = level;
}

int Logger::Level() const {
    std::lock_guard<std::mutex> lk(mu_);
    return level_;
}

void Logger::SetCallback(VCLogCallback cb, void* ud) {
    std::lock_guard<std::mutex> lk(mu_);
    cb_ = cb;
    cb_ud_ = ud;
}

int Logger::SetFile(const char* path) {
    std::lock_guard<std::mutex> lk(mu_);
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
    if (path == nullptr || path[0] == '\0') {
        return VC_OK; /* 关闭落盘 */
    }
    file_ = std::fopen(path, "a");
    return file_ != nullptr ? VC_OK : VC_ERR_INVALID_ARG;
}

void Logger::Write(int level, const char* fmt, ...) {
    VCLogCallback cb = nullptr;
    void* cb_ud = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (level < level_) {
            return;
        }
        /* 锁内只做快照：用户回调必须在锁外执行（审计 P2-2） */
        cb = cb_;
        cb_ud = cb_ud_;
    }

    char body[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    static const char* kNames[] = {"V", "D", "I", "W", "E"};
    const char* name =
        (level >= VC_LOG_VERBOSE && level <= VC_LOG_ERROR) ? kNames[level] : "?";

    char line[1200];
    std::snprintf(line, sizeof(line), "[WebRtcVoice][%s] %s", name, body);

    if (cb != nullptr) {
        /* 防重入：回调内再写日志时跳过回调，避免无限递归 */
        static thread_local bool in_callback = false;
        if (!in_callback) {
            in_callback = true;
            cb(level, line, cb_ud);
            in_callback = false;
        }
    }

    /* 文件写入在锁内完成，避免与 SetFile 的 fclose 竞态；此处不调用用户代码 */
    std::lock_guard<std::mutex> lk(mu_);
    if (file_ != nullptr) {
        std::fprintf(file_, "%s\n", line);
        std::fflush(file_);
    }
}

} // namespace vc
