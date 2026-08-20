#include "Logger.h"
#include <chrono>
#include <vector>
#include <cstring>
#include <ctime>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define mkdir(path) _mkdir(path)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define mkdir(path) mkdir(path, 0755)
#endif

// ── Static members ───────────────────────────────────────────
LogLevel Logger::s_level = LogLevel::Info;
bool Logger::s_statsEnabled = true;
std::deque<LogItem> Logger::s_buffer;
std::mutex Logger::s_bufferMutex;
std::mutex Logger::s_outputMutex;
FILE* Logger::s_logFile = nullptr;
uint64_t Logger::s_sequence = 0;
bool Logger::s_shutdown = false;

const char* Logger::catName(LogCategory c) {
    switch (c) {
        case LogCategory::Live:        return "Live";
        case LogCategory::LiveSession: return "Session";
        case LogCategory::Video:       return "Video";
        case LogCategory::Audio:       return "Audio";
        case LogCategory::Vod:         return "Vod";
        case LogCategory::Pusher:      return "Pusher";
        case LogCategory::Danmaku:     return "Danmaku";
        case LogCategory::UI:          return "UI";
        case LogCategory::Network:     return "Network";
        case LogCategory::Config:      return "Config";
        case LogCategory::FFmpeg:      return "FFmpeg";
        case LogCategory::Stats:       return "Stats";
        default: return "General";
    }
}

#ifdef _WIN32
uint32_t Logger::currentThreadId() {
    return static_cast<uint32_t>(GetCurrentThreadId());
}
#else
#include <pthread.h>
uint32_t Logger::currentThreadId() {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pthread_self()) & 0xFFFFFFFFu);
}
#endif

// ── File logging ─────────────────────────────────────────────
bool Logger::initFileLogging() {
    mkdir("logs");

    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char nameBuf[64];
    strftime(nameBuf, sizeof(nameBuf), "logs/player_%Y%m%d_%H%M%S.log", &tm);

    s_logFile = fopen(nameBuf, "a");
    if (!s_logFile) {
        fprintf(stderr, "[Logger][ERR] LOG_FILE_OPEN failed path=%s\n", nameBuf);
        return false;
    }
    fprintf(stderr, "[Logger][INF] LOG_FILE_OPEN path=%s\n", nameBuf);
    return true;
}

void Logger::shutdown() noexcept {
    if (s_shutdown) return;
    s_shutdown = true;

    std::lock_guard<std::mutex> lk(s_outputMutex);
    if (s_logFile) {
        fflush(s_logFile);
        fclose(s_logFile);
        s_logFile = nullptr;
    }
}

// ── Format record → single line ──────────────────────────────
std::string Logger::formatRecord(uint64_t seq, int64_t timeUs, uint32_t tid,
                                  LogCategory cat, LogLevel lv, const std::string& msg) {
    // Convert timeUs (system_clock epoch microseconds) to HH:MM:SS.mmm
    auto dur = std::chrono::microseconds(timeUs);
    auto tp = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(dur));
    std::time_t sec = std::chrono::system_clock::to_time_t(tp);
    auto ms = static_cast<int>((timeUs % 1'000'000) / 1'000);

    std::tm tm;
#ifdef _WIN32
    localtime_s(&tm, &sec);
#else
    localtime_r(&sec, &tm);
#endif

    char timePart[32];
    strftime(timePart, sizeof(timePart), "%H:%M:%S", &tm);

    // Build line
    char lineBuf[512];
    int n = snprintf(lineBuf, sizeof(lineBuf),
        "[%08llu][%s.%03d][tid=%u][%s][%s] ",
        (unsigned long long)seq, timePart, ms, tid,
        catName(cat),
        lv == LogLevel::Error ? "ERR" : lv == LogLevel::Warn ? "WRN" :
        lv == LogLevel::Debug ? "DBG" : "INF");

    std::string line(lineBuf, static_cast<size_t>(n));

    // Strip trailing newlines from message
    std::string clean = msg;
    while (!clean.empty() && (clean.back() == '\n' || clean.back() == '\r'))
        clean.pop_back();

    line += clean;
    line.push_back('\n');
    return line;
}

void Logger::writeRecordLocked(const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), stderr);
    if (s_logFile) std::fwrite(line.data(), 1, line.size(), s_logFile);
}

bool Logger::isImportant(LogLevel lv, const std::string& msg) {
    if (lv >= LogLevel::Error) return true;
    // Flush on lifecycle-critical messages
    if (msg.find("APP_EXEC_ENTER")    != std::string::npos) return true;
    if (msg.find("APP_EXEC_RETURNED") != std::string::npos) return true;
    if (msg.find("CORE_BEGIN_OPEN")   != std::string::npos) return true;
    if (msg.find("CORE_REQUEST_STOP") != std::string::npos) return true;
    if (msg.find("CORE_SEEK_TX_BEGIN")!= std::string::npos) return true;
    if (msg.find("CORE_SEEK_COMPLETE")!= std::string::npos) return true;
    if (msg.find("THREAD_EXIT")       != std::string::npos) return true;
    if (msg.find("VOD_DTOR")          != std::string::npos) return true;
    if (msg.find("LOG_SHUTDOWN")      != std::string::npos) return true;
    return false;
}

// ── Core log function ────────────────────────────────────────
void Logger::log(LogLevel lv, LogCategory cat, const char* fmt, va_list args) {
    if (s_shutdown) {
        // Degrade: write to stderr only, no ring buffer
        va_list a2; va_copy(a2, args);
        vfprintf(stderr, fmt, a2); va_end(a2);
        fputc('\n', stderr);
        return;
    }

    // Format message body with dynamic buffer
    std::string message;
    {
        va_list copy;
        va_copy(copy, args);
        int required = vsnprintf(nullptr, 0, fmt, copy);
        va_end(copy);

        if (required < 0) {
            message = "(format error)";
        } else if (required == 0) {
            message.clear();
        } else {
            std::vector<char> buf(static_cast<size_t>(required) + 1);
            va_copy(copy, args);
            vsnprintf(buf.data(), buf.size(), fmt, copy);
            va_end(copy);
            message.assign(buf.data(), static_cast<size_t>(required));
        }
    }

    uint32_t tid = currentThreadId();
    uint64_t seq;
    int64_t timeUs;
    std::string line;

    {
        std::lock_guard<std::mutex> lock(s_outputMutex);

        seq = ++s_sequence;
        auto now = std::chrono::system_clock::now();
        timeUs = std::chrono::duration_cast<std::chrono::microseconds>(
            now.time_since_epoch()).count();

        line = formatRecord(seq, timeUs, tid, cat, lv, message);
        writeRecordLocked(line);

        if (isImportant(lv, message)) {
            fflush(stderr);
            if (s_logFile) fflush(s_logFile);
        }

        // Ring buffer push inside output lock → sequence order = buffer order
        if (lv >= LogLevel::Warn || (lv == LogLevel::Info && cat != LogCategory::Stats)) {
            std::lock_guard<std::mutex> lk(s_bufferMutex);
            if (s_buffer.size() >= 500) s_buffer.pop_front();
            s_buffer.push_back({seq, lv, cat, message, timeUs, tid});
        }
    }
    // Both locks released — safe to notify Qt bridge
}

// ── Public API wrappers ──────────────────────────────────────
void Logger::info(const char* fmt, ...)  { if (s_level > LogLevel::Info) return; va_list a; va_start(a,fmt); log(LogLevel::Info,  LogCategory::General, fmt, a); va_end(a); }
void Logger::warn(const char* fmt, ...)  { if (s_level > LogLevel::Warn) return; va_list a; va_start(a,fmt); log(LogLevel::Warn,  LogCategory::General, fmt, a); va_end(a); }
void Logger::error(const char* fmt, ...) { va_list a; va_start(a,fmt); log(LogLevel::Error, LogCategory::General, fmt, a); va_end(a); }
void Logger::debug(const char* fmt, ...) { if (s_level > LogLevel::Debug) return; va_list a; va_start(a,fmt); log(LogLevel::Debug, LogCategory::General, fmt, a); va_end(a); }
void Logger::stats(const char* fmt, ...) { if (!s_statsEnabled) return;          va_list a; va_start(a,fmt); log(LogLevel::Info,  LogCategory::Stats,   fmt, a); va_end(a); }

void Logger::info(LogCategory c, const char* fmt, ...)  { if (s_level > LogLevel::Info) return; va_list a; va_start(a,fmt); log(LogLevel::Info,  c, fmt, a); va_end(a); }
void Logger::warn(LogCategory c, const char* fmt, ...)  { if (s_level > LogLevel::Warn) return; va_list a; va_start(a,fmt); log(LogLevel::Warn,  c, fmt, a); va_end(a); }
void Logger::error(LogCategory c, const char* fmt, ...) { va_list a; va_start(a,fmt); log(LogLevel::Error, c, fmt, a); va_end(a); }
void Logger::debug(LogCategory c, const char* fmt, ...) { if (s_level > LogLevel::Debug) return; va_list a; va_start(a,fmt); log(LogLevel::Debug, c, fmt, a); va_end(a); }

const std::deque<LogItem>& Logger::recentLogs() { return s_buffer; }
void Logger::clearBuffer() { std::lock_guard<std::mutex> lk(s_bufferMutex); s_buffer.clear(); }

std::deque<LogItem> Logger::copyRecentLogs() {
    std::lock_guard<std::mutex> lk(s_bufferMutex);
    return s_buffer;
}
