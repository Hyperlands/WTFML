/**
 * @file ServerVersionProbe.hpp
 * @brief 服务端表单与原版安装共用的版本详情请求。删除作业会取消当前请求和后续换源。
 */
#pragma once

#include "download/DownloadManager.hpp"
#include "download/DownloadRetryPolicy.hpp"
#include "download/ServerInstall.hpp"
#include "download/VersionMetadata.hpp"
#include "net/ControlGet.hpp"
#include <utility>

namespace ServerInstallRun {

// 早期版本允许只有客户端。缺少 downloads 或 server 条目损坏时不能缓存为「暂无对应服务端」。
inline bool hasServerMetadata(const QJsonObject &version, const QString &expectedId) {
    // 兼容不写 id 的本地文件。联网结果已由 VersionMetadata::parse 强制核对 id。
    const auto id = version.value(QStringLiteral("id"));
    if (!id.isUndefined() && id.toString() != expectedId) return false;
    const auto downloads = version.value(QStringLiteral("downloads"));
    if (!downloads.isObject()) return false;
    if (!downloads.toObject().contains(QStringLiteral("server"))) return true;
    const QUrl url(ServerInstall::vanillaServerDownload(version).url);
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty() &&
           (url.scheme() == QLatin1String("https") || url.scheme() == QLatin1String("http"));
}

inline QString metadataError(QNetworkReply *reply, const QString &jobError,
                             int limit = RequestBudget::kDefaultBodyLimit) {
    if (!reply) return jobError;
    if (reply->property(RequestBudget::kBodyTooLargeProperty).toBool() ||
        reply->bytesAvailable() > limit) {
        return QObject::tr("服务器响应超过 %1 字节上限，已停止读取。").arg(limit);
    }
    if (reply->property(RequestBudget::kDeadlineExpiredProperty).toBool() ||
        reply->error() == QNetworkReply::ProxyTimeoutError) {
        return DownloadRetryPolicy::displayError(QNetworkReply::TimeoutError, {});
    }
    return reply->error() == QNetworkReply::NoError
               ? QString()
               : DownloadRetryPolicy::displayError(reply->error(), reply->errorString());
}

class ServerVersionProbe final : public QObject {
public:
    using Completion = std::function<void(const QJsonDocument &, const QString &)>;

    ServerVersionProbe(QObject *owner, QNetworkAccessManager *network, const MinecraftVersion &version,
                       const QStringList &urls, Completion completion,
                       int timeoutMs = HttpClient::kDefaultTimeoutMs, std::function<void()> onFallback = {})
        : QObject(owner), m_network(network), m_version(version.id),
          m_sha1(VersionMetadata::sha1FromVersionUrl(version.url)), m_backup(urls.value(1)),
          m_completion(std::move(completion)), m_timeoutMs(timeoutMs), m_onFallback(std::move(onFallback)) {
        request(urls.value(0));
    }

private:
    void request(const QString &url) {
        QNetworkRequest req{QUrl(url)};
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
        RequestBudget::ControlGet::start(
            this, m_network, req, m_timeoutMs,
            [this](QNetworkReply *reply, const QString &jobError) {
                QString error = metadataError(reply, jobError, DownloadManager::kMaxVersionMetadataBytes);
                QJsonDocument doc;
                if (reply && error.isEmpty()) {
                    doc = VersionMetadata::parse(reply->readAll(), m_version, m_sha1, error);
                    if (!error.isEmpty() || !hasServerMetadata(doc.object(), m_version)) {
                        error = QCoreApplication::translate("ServerInstallController",
                            "版本信息不完整或校验失败，请刷新版本列表后重试。");
                    }
                }
                if (reply) reply->deleteLater();
                if (!error.isEmpty() && !m_backup.isEmpty()) {
                    m_firstError = error;
                    request(std::exchange(m_backup, QString()));
                    if (auto notify = std::move(m_onFallback)) notify();
                    return;
                }
                if (!error.isEmpty() && !m_firstError.isEmpty()) {
                    error = QCoreApplication::translate("ServerInstallController",
                        "首选源和备用源均失败。\n首选源：%1\n备用源：%2").arg(m_firstError, error);
                }
                auto done = std::move(m_completion);
                deleteLater();
                done(error.isEmpty() ? doc : QJsonDocument{}, error);
            }, DownloadManager::kMaxVersionMetadataBytes);
    }

    QPointer<QNetworkAccessManager> m_network;
    QString m_version;
    QString m_sha1;
    QString m_backup;
    QString m_firstError;
    Completion m_completion;
    int m_timeoutMs;
    std::function<void()> m_onFallback;
};

}  // namespace ServerInstallRun
