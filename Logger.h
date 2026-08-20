#pragma once
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <string>
#include <deque>
#include <mutex>
#include <chrono>

enum class LogLevel { Debug = -1, Info = 0, Warn = 1, Error = 2 };

enum class LogCategory {
    General, Live, LiveSession, Video, Audio, Vod, Pusher,
    Danmaku, UI, Network, Config, FFmpeg, Stats
};

struct LogItem {
    uint64_t    sequence{0};
    LogLevel    level;
    LogCategory category;
    std::string message;
    int64_t     timeUs;        // system_clock epoch microseconds
    uint32_t    threadId{0};
};

struct Logger {
    // Old API (default General)
    static void info(const char* fmt, ...);
    static void warn(const char* fmt, ...);
    static void error(const char* fmt, ...);
    static void debug(const char* fmt, ...);
    static void stats(const char* fmt, ...);

    // New API (with category)
    static void info(LogCategory cat, const char* fmt, ...);
    static void warn(LogCategory cat, const char* fmt, ...);
    static void error(LogCategory cat, const char* fmt, ...);
    static void debug(LogCategory cat, const char* fmt, ...);

    static void setLevel(LogLevel lv)   { s_level = lv; }
    static void setStatsEnabled(bool e) { s_statsEnabled = e; }

    // Init / shutdown
    static bool initFileLogging();
    static void shutdown() noexcept;

    // Ring buffer (pure C++, no Qt)
    static const std::deque<LogItem>& recentLogs();
    static void clearBuffer();
    static std::deque<LogItem> copyRecentLogs();
    static const char* catName(LogCategory c);

private:
    static LogLevel s_level;
    static bool s_statsEnabled;
    static std::deque<LogItem> s_buffer;
    static std::mutex s_bufferMutex;

    // Output: mutex + file
    static std::mutex s_outputMutex;
    static FILE* s_logFile;
    static uint64_t s_sequence;
    static bool s_shutdown;

    static void log(LogLevel lv, LogCategory cat, const char* fmt, va_list args);
    static std::string formatRecord(uint64_t seq, int64_t timeUs, uint32_t tid,
                                     LogCategory cat, LogLevel lv, const std::string& msg);
    static void writeRecordLocked(const std::string& line);
    static uint32_t currentThreadId();
    static bool isImportant(LogLevel lv, const std::string& msg);
};
