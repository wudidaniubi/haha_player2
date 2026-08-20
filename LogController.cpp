#include "LogController.h"
#include "Logger.h"
#include <QDateTime>
#include <chrono>
#include <utility>

// ── helpers ──
static const char* levelName(int lv) {
    switch (lv) {
        case -1: return "debug";
        case  0: return "info";
        case  1: return "warn";
        case  2: return "error";
        default: return "info";
    }
}

static int levelFromStr(const QString& s) {
    if (s == "debug") return -1;
    if (s == "warn")  return  1;
    if (s == "error") return  2;
    return 0; // info
}

LogController::LogController(QObject* parent)
    : QObject(parent)
{
    // Default: hide Stats (high-frequency), FFmpeg (internal noise)
    m_disabledCats.insert("Stats");
    m_disabledCats.insert("FFmpeg");

    m_timer = new QTimer(this);
    m_timer->setInterval(500);
    connect(m_timer, &QTimer::timeout, this, &LogController::refresh);
    m_timer->start();
}

void LogController::setPaused(bool p) {
    if (m_paused == p) return;
    m_paused = p;
    emit pausedChanged();
}

void LogController::setMinLevel(const QString& level) {
    if (m_minLevel == level) return;
    m_minLevel = level;
    emit minLevelChanged();
    refresh();
}

QStringList LogController::categories() const {
    return {
        "General", "Live", "Session", "Video", "Audio",
        "Vod", "Pusher", "Danmaku", "UI", "Network",
        "Config", "FFmpeg", "Stats"
    };
}

QStringList LogController::enabledCategories() const {
    QStringList all = categories();
    QStringList enabled;
    for (const auto& c : std::as_const(all))
        if (!m_disabledCats.contains(c)) enabled.append(c);
    return enabled;
}

void LogController::setCategoryEnabled(const QString& cat, bool enabled) {
    if (enabled)
        m_disabledCats.remove(cat);
    else
        m_disabledCats.insert(cat);
    emit categoriesChanged();
    refresh();
}

bool LogController::isCategoryEnabled(const QString& cat) const {
    return !m_disabledCats.contains(cat);
}

void LogController::clear() {
    Logger::clearBuffer();
    m_logs.clear();
    emit logsChanged();
}

void LogController::refresh() {
    if (m_paused) return;

    auto all = Logger::copyRecentLogs();
    int minLv = levelFromStr(m_minLevel);

    QVariantList out;
    out.reserve((int)all.size());

    for (const auto& item : all) {
        // Level filter
        if (static_cast<int>(item.level) < minLv) continue;
        // Category filter
        const char* cn = Logger::catName(item.category); // declared public in Logger.h
        if (m_disabledCats.contains(QString::fromUtf8(cn))) continue;

        QVariantMap entry;
        // Format time as local HH:mm:ss.zzz from UTC epoch microseconds
        auto us = item.timeUs;
        auto epochMs = us / 1000;
        QDateTime utcDt = QDateTime::fromMSecsSinceEpoch(epochMs, Qt::UTC);
        QDateTime localDt = utcDt.toLocalTime();
        entry["time"]    = localDt.toString(QStringLiteral("HH:mm:ss.zzz"));
        entry["category"] = QString::fromUtf8(cn);
        int ilv = static_cast<int>(item.level);
        entry["level"]      = QString::fromUtf8(levelName(ilv));
        entry["levelShort"] = ilv == 2 ? "ERR" : ilv == 1 ? "WRN" : ilv == -1 ? "DBG" : "INF";
        entry["message"]  = QString::fromStdString(item.message);
        entry["sequence"] = static_cast<qulonglong>(item.sequence);
        entry["threadId"] = item.threadId;

        out.append(entry);
    }

    m_logs = out;
    emit logsChanged();
}
