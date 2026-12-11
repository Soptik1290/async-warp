#include "core/Logger.h"
#include "core/Timer.h"

#include <Windows.h>
#include <cstdarg>
#include <cstdio>

namespace asyncwarp {

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

Logger::Logger()
    : m_startQpc(QpcNow()) {
}

void Logger::SetMirrorToStdout(bool enable) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_mirrorStdout = enable;
}

void Logger::Log(LogLevel level, const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    buf[sizeof(buf) - 1] = '\0';

    const double elapsed = QpcToSec(QpcNow() - m_startQpc);
    const char* tag = "INFO";
    if (level == LogLevel::Warn) tag = "WARN";
    else if (level == LogLevel::Error) tag = "ERR ";

    char debugLine[2200];
    snprintf(debugLine, sizeof(debugLine), "[AsyncWarp %7.3fs][%s] %s\n", elapsed, tag, buf);
    OutputDebugStringA(debugLine);

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_mirrorStdout) {
        std::fputs(debugLine, stdout);
        std::fflush(stdout);
    }

    if (m_entries.size() >= kMaxEntries) {
        m_entries.pop_front();
    }
    m_entries.push_back(LogEntry{ level, elapsed, std::string(buf) });
}

void Logger::Clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries.clear();
}

std::vector<LogEntry> Logger::Snapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::vector<LogEntry>(m_entries.begin(), m_entries.end());
}

} // namespace asyncwarp
