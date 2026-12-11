#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace asyncwarp {

enum class LogLevel {
    Info,
    Warn,
    Error
};

struct LogEntry {
    LogLevel level = LogLevel::Info;
    double timeSec = 0.0;
    std::string message;
};

class Logger {
public:
    static Logger& Instance();

    void SetMirrorToStdout(bool enable);
    void Log(LogLevel level, const char* fmt, ...);
    void Clear();

    std::vector<LogEntry> Snapshot() const;

private:
    Logger();

    mutable std::mutex m_mutex;
    std::deque<LogEntry> m_entries;
    int64_t m_startQpc = 0;
    bool m_mirrorStdout = false;
    static constexpr size_t kMaxEntries = 500;
};

#define AW_LOG_INFO(...)  ::asyncwarp::Logger::Instance().Log(::asyncwarp::LogLevel::Info, __VA_ARGS__)
#define AW_LOG_WARN(...)  ::asyncwarp::Logger::Instance().Log(::asyncwarp::LogLevel::Warn, __VA_ARGS__)
#define AW_LOG_ERROR(...) ::asyncwarp::Logger::Instance().Log(::asyncwarp::LogLevel::Error, __VA_ARGS__)

} // namespace asyncwarp
