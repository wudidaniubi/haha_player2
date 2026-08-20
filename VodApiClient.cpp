#include "VodApiClient.h"
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonParseError>
#include <QUrl>
#include <QUrlQuery>

static const QString BASE_URL = "http://192.168.247.130:5000";

void VodApiClient::fetchVideoList(const QString& category)
{
    QString url = BASE_URL + "/api/vod_list";
    if (!category.isEmpty()) {
        QUrl qurl(url); QUrlQuery query;
        query.addQueryItem("category", category);
        qurl.setQuery(query); url = qurl.toString();
    }
    QNetworkReply* reply = m_nam->get(QNetworkRequest(QUrl(url)));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit fetchFailed("视频列表请求失败: " + reply->errorString()); return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isObject() || doc.object().value("code").toInt() != 200) {
            emit fetchFailed("视频列表错误"); return;
        }
        QJsonArray arr = doc.object().value("data").toArray();
        QVariantList list;
        for (int i = 0; i < arr.size(); i++) {
            QJsonObject obj = arr.at(i).toObject();
            QVariantMap m;
            m["title"] = obj.value("title").toString();
            m["play_url"] = obj.value("play_url").toString();
            m["category"] = obj.value("category").toString();
            list.append(m);
        }
        emit videoListReady(list);
    });
}

void VodApiClient::fetchCategories()
{
    QNetworkReply* reply = m_nam->get(QNetworkRequest(QUrl(BASE_URL + "/api/categories")));
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit fetchFailed("分类请求失败: " + reply->errorString()); return;
        }
        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        if (!doc.isObject() || doc.object().value("code").toInt() != 200) {
            emit fetchFailed("分类错误"); return;
        }
        QStringList list;
        for (auto v : doc.object().value("data").toArray())
            list.append(v.toString());
        emit categoriesReady(list);
    });
}
