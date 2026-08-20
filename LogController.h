#pragma once

#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <QSet>
#include <QStringList>
#include <atomic>

class LogController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool paused READ paused WRITE setPaused NOTIFY pausedChanged)
    Q_PROPERTY(QVariantList logs READ logs NOTIFY logsChanged)
    Q_PROPERTY(QString minLevel READ minLevel WRITE setMinLevel NOTIFY minLevelChanged)
    Q_PROPERTY(QStringList categories READ categories CONSTANT)
    Q_PROPERTY(QStringList enabledCategories READ enabledCategories NOTIFY categoriesChanged)

public:
    explicit LogController(QObject* parent = nullptr);

    bool paused() const { return m_paused; }
    void setPaused(bool p);

    QVariantList logs() const { return m_logs; }

    QString minLevel() const { return m_minLevel; }
    void setMinLevel(const QString& level);

    QStringList categories() const;
    QStringList enabledCategories() const;

    Q_INVOKABLE void refresh();
    Q_INVOKABLE void clear();
    Q_INVOKABLE void setCategoryEnabled(const QString& cat, bool enabled);
    Q_INVOKABLE bool isCategoryEnabled(const QString& cat) const;

signals:
    void pausedChanged();
    void logsChanged();
    void minLevelChanged();
    void categoriesChanged();

private:
    QTimer*   m_timer = nullptr;
    bool      m_paused = false;
    QString   m_minLevel = "info";
    QSet<QString> m_disabledCats;  // categories NOT shown
    QVariantList m_logs;
};
