#pragma once
#include <QObject>
#include <QNetworkAccessManager>
#include <QVariantList>
#include <QStringList>

// 点播 API 客户端: 视频列表 + 分类
class VodApiClient : public QObject {
    Q_OBJECT
public:
    explicit VodApiClient(QObject* parent = nullptr)
        : QObject(parent), m_nam(new QNetworkAccessManager(this)) {}

    void fetchVideoList(const QString& category = QString());
    void fetchCategories();

signals:
    void videoListReady(const QVariantList& videoList);
    void categoriesReady(const QStringList& categories);
    void fetchFailed(const QString& errorMsg);

private:
    QNetworkAccessManager* m_nam;
};
