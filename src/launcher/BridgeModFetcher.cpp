/**
 * @file BridgeModFetcher.cpp
 * @brief WTFML Bridge 模组的联网那一半（见 .hpp）。
 *
 * 给用户看的原因只有那五句短的（`reason*` 那几句，定稿在任务书「步 148 审查」第 4 条的表里）；
 * Qt 的英文原文、错误码、HTTP 状态这些细节只进日志 —— 提示里冒出
 * 「无法下载游戏内提问模组（下载失败：Operation canceled）」这种句子，用户看不懂也做不了什么。
 */

#include "BridgeModFetcher.hpp"

#include "net/ControlGet.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>

namespace {

/// 清单的正文上限：一份清单只有几 KB，给到 256 KiB 是防着一份畸形响应把内存吃掉。
constexpr int kManifestBodyLimit = 256 * 1024;

/// 请求的样子：GitHub 的 Release 下载会跳到别的主机（`release-assets.githubusercontent.com`），
/// 所以要让 Qt 跟随重定向；内容可不可信不靠地址，靠清单里的大小与 SHA-256。
QNetworkRequest makeRequest(const QString &url) {
    const QUrl address(url);
    QNetworkRequest request(address);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    return request;
}

/// 给用户看的五句短原因（唯一出处）。
QString reasonTimeout() {
    return QCoreApplication::translate("BridgeMod", "连接超时");
}
QString reasonServer(int status) {
    return QCoreApplication::translate("BridgeMod", "服务器返回 %1").arg(status);
}
QString reasonNetwork() {
    return QCoreApplication::translate("BridgeMod", "网络连接失败");
}
QString reasonCheck() {
    return QCoreApplication::translate("BridgeMod", "文件校验未通过");
}
QString reasonDisk() {
    return QCoreApplication::translate("BridgeMod", "无法写入磁盘");
}

/// 这一发失败了没有，失败的话给用户哪一句短原因；成功回空串。
///
/// NOTE: HTTP 状态码先判 —— 404 这类错误在 Qt 看来是 `ContentNotFoundError`，但它对用户说的
/// 是"服务器返回 404"，比"网络连接失败"准确。被掐断（含我们自己的截止把回复 abort 掉）按
/// 超时算。
QString reasonForReply(const QNetworkReply *reply) {
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 400) return reasonServer(status);
    const auto error = reply->error();
    if (error == QNetworkReply::NoError) return {};
    if (error == QNetworkReply::TimeoutError || error == QNetworkReply::OperationCanceledError) {
        return reasonTimeout();
    }
    return reasonNetwork();
}

/// 日志里的那一行细节（英文、不翻译）。**不写落到的那个地址** —— 签名参数在里面。
QString describeReply(const QNetworkReply *reply, qint64 elapsedMs) {
    return QStringLiteral("error %1 (%2), http %3, %4 ms, http2 %5")
        .arg(int(reply->error()))
        .arg(reply->errorString())
        .arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt())
        .arg(elapsedMs)
        .arg(reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool() ? 1 : 0);
}

}  // namespace

namespace BridgeMod {

Fetcher::Fetcher(QNetworkAccessManager *network, QObject *parent)
    : QObject(parent), m_network(network) {}

Fetcher::~Fetcher() {
    cancel();
}

void Fetcher::cancel() {
    discard(m_manifestJob);
    discard(m_jarJob);
}

void Fetcher::discard(QPointer<QObject> &job) {
    if (job.isNull()) return;
    delete job.data();  // `ControlGet` 的析构会把还在飞的请求 abort 掉，回调不再发生
    job = nullptr;
}

void Fetcher::fetchManifest(int timeoutMs, ManifestDone done) {
    // 清单只认最后一次：上一次还没回来的那一发作废，免得旧的一份盖掉新的。
    discard(m_manifestJob);
    QElapsedTimer elapsed;
    elapsed.start();
    m_manifestJob = RequestBudget::ControlGet::start(
        this, m_network, makeRequest(manifestUrl()), qMax(1, timeoutMs),
        [done, elapsed](QNetworkReply *reply, const QString &jobError) {
            if (reply == nullptr) {
                qWarning().noquote() << "bridge mod: manifest request got no reply:" << jobError;
                done({}, reasonTimeout());
                return;
            }
            const QByteArray payload = reply->readAll();
            const QString reason = reasonForReply(reply);
            if (!reason.isEmpty()) {
                qWarning().noquote() << "bridge mod: manifest request failed:"
                                     << describeReply(reply, elapsed.elapsed());
                reply->deleteLater();
                done({}, reason);
                return;
            }
            reply->deleteLater();
            QString detail;
            const Manifest manifest = parseManifest(payload, &detail);
            if (!manifest.isValid()) {
                qWarning().noquote() << "bridge mod: manifest rejected:" << detail;
                done({}, reasonCheck());
                return;
            }
            QString saveDetail;
            if (!saveManifest(payload, &saveDetail)) {
                // 落盘失败不作废这一份：这一次用它，下一次再取（盘上那份旧的还在）。
                qWarning().noquote() << "bridge mod: manifest not saved:" << saveDetail;
            }
            done(manifest, {});
        },
        kManifestBodyLimit);
}

void Fetcher::downloadJar(const QString &modVersion, const File &file, const QString &artifact,
                          int timeoutMs, JarDone done) {
    if (!file.isValid()) {
        qWarning().noquote() << "bridge mod: manifest entry unusable for" << artifact << file.name
                             << file.sha256 << file.size;
        done(QString(), reasonCheck());
        return;
    }
    const QString url = jarUrl(modVersion, file.name);
    if (url.isEmpty()) {
        qWarning().noquote() << "bridge mod: unusable jar url for" << file.name << "version" << modVersion;
        done(QString(), reasonCheck());
        return;
    }
    discard(m_jarJob);
    QElapsedTimer elapsed;
    elapsed.start();
    m_jarJob = RequestBudget::ControlGet::start(
        this, m_network, makeRequest(url), qMax(1, timeoutMs),
        [done, file, artifact, elapsed](QNetworkReply *reply, const QString &jobError) {
            if (reply == nullptr) {
                qWarning().noquote() << "bridge mod: jar request got no reply:" << jobError;
                done(QString(), reasonTimeout());
                return;
            }
            const QByteArray payload = reply->readAll();
            const QString reason = reasonForReply(reply);
            if (!reason.isEmpty()) {
                qWarning().noquote() << "bridge mod: jar request failed for" << file.name << ":"
                                     << describeReply(reply, elapsed.elapsed());
                reply->deleteLater();
                done(QString(), reason);
                return;
            }
            reply->deleteLater();
            // 大小与哈希都要对上才落盘：地址跳到了哪台主机、发回来的是谁，都不作数。
            const QString digest =
                QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
            if (qint64(payload.size()) != file.size || digest != file.sha256) {
                qWarning().noquote() << "bridge mod: jar check failed for" << file.name << "expected"
                                     << file.size << file.sha256 << "got" << payload.size() << digest;
                done(QString(), reasonCheck());
                return;
            }
            QString placeDetail;
            const QString path = placeJar(artifact, payload, file.sha256, &placeDetail);
            if (path.isEmpty()) {
                qWarning().noquote() << "bridge mod: jar not written for" << artifact << ":"
                                     << placeDetail;
                done(QString(), reasonDisk());
                return;
            }
            done(path, {});
        },
        int(kMaxJarBytes) + 64 * 1024);
}

}  // namespace BridgeMod
