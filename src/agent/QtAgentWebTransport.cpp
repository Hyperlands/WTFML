/**
 * @file QtAgentWebTransport.cpp
 * @brief 联网工具的 HTTP 实现（见 .hpp）。
 */

#include "QtAgentWebTransport.hpp"

#include "net/HttpClient.hpp"

#include <QHostInfo>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkProxyFactory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>

QString hostHeaderFor(const QUrl &url) {
    QString host = url.host();
    const int defaultPort = url.scheme() == QStringLiteral("https") ? 443 : 80;
    if (url.port() > 0 && url.port() != defaultPort) {
        host += QStringLiteral(":%1").arg(url.port());
    }
    return host;
}

QtAgentWebTransport::QtAgentWebTransport(QObject *parent) : QObject(parent) {
    m_direct = new QNetworkAccessManager(this);
    m_direct->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
    // 不设代理就是跟随进程级代理（`LauncherPreferencesController::syncDownloadProxy()` 装的 `LauncherProxyFactory`）。
    m_proxied = new QNetworkAccessManager(this);
}

bool QtAgentWebTransport::usesProxy(const QUrl &url) {
    const QList<QNetworkProxy> proxies = QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(url));
    return !proxies.isEmpty() && proxies.constFirst().type() != QNetworkProxy::NoProxy;
}

void QtAgentWebTransport::abortAll() {
    for (const QNetworkAccessManager *manager : {m_direct, m_proxied}) {
        for (QNetworkReply *reply : manager->findChildren<QNetworkReply *>()) reply->abort();
    }
}

void QtAgentWebTransport::resolve(const QString &host, ResolveCallback done) {
    QHostInfo::lookupHost(host, this, [done](const QHostInfo &info) {
        if (info.error() != QHostInfo::NoError) {
            // `info.errorString()` 是英文（`Host not found` 之类），端给玩家也做不了什么；
            // 用 `HttpClient` 那一句（句子和译文只留一处）。
            if (done) {
                done(false, {},
                     HttpClient::networkErrorReason(int(QNetworkReply::HostNotFoundError)));
            }
            return;
        }
        QList<QHostAddress> addresses = info.addresses();
        if (addresses.isEmpty()) {
            if (done) done(false, {}, tr("域名无法解析为有效地址。"));
            return;
        }
        if (done) done(true, addresses, QString());
    });
}

void QtAgentWebTransport::send(const AgentHttpRequest &request, ResponseCallback done) {
    QNetworkRequest networkRequest(request.url);
    networkRequest.setRawHeader("User-Agent", "WTFML-Agent/1");
    // 不写的话 Qt 会按 Windows 的语言设置自动补一条，等于把玩家的语言告诉对方。
    networkRequest.setRawHeader("Accept-Language", "*");
    for (const auto &header : request.headers) {
        networkRequest.setRawHeader(header.first, header.second);
    }
    // 连的是已校验的 IP 时，Host 头与 TLS 主机名校验都用原 host（pinned-IP）。
    if (!request.hostHeader.isEmpty()) {
        networkRequest.setRawHeader("Host", request.hostHeader.toUtf8());
        networkRequest.setPeerVerifyName(request.peerVerifyName);
        // HTTP/2 的 `:authority` 取自网址（这里是 IP），上面那条 Host 头不起作用，服务器会拒绝。
        networkRequest.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    }
    networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                               QNetworkRequest::ManualRedirectPolicy);
    // 不留 Cookie：各次请求之间不该能被对方串起来。
    networkRequest.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    networkRequest.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);

    QNetworkAccessManager *manager = request.followProxy ? m_proxied : m_direct;
    QNetworkReply *reply = manager->sendCustomRequest(networkRequest, request.method, request.body);
    // 总时限：`setTransferTimeout()` 只管「多久没收到数据」，慢慢滴字节的服务器能一直拖下去。
    QTimer::singleShot(request.timeoutMs, reply, [reply] { reply->abort(); });
    auto shared = std::make_shared<AgentHttpResponse>();
    connect(reply, &QNetworkReply::readyRead, this, [reply, shared] {
        const QByteArray chunk = reply->readAll();
        if (shared->body.size() + chunk.size() > AgentWebPolicy::kMaxResponseBytes) {
            shared->truncated = true;
            const qint64 room = AgentWebPolicy::kMaxResponseBytes - shared->body.size();
            if (room > 0) shared->body += chunk.left(int(room));
            reply->abort();
            return;
        }
        shared->body += chunk;
    });
    connect(reply, &QNetworkReply::finished, this, [reply, shared, done] {
        shared->body += reply->readAll();
        if (shared->body.size() > AgentWebPolicy::kMaxResponseBytes) {
            shared->body.truncate(int(AgentWebPolicy::kMaxResponseBytes));
            shared->truncated = true;
        }
        const QVariant status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        shared->status = status.isValid() ? status.toInt() : 0;
        shared->contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
        if (reply->hasRawHeader("Location")) {
            shared->location = QString::fromUtf8(reply->rawHeader("Location"));
        }
        const QNetworkReply::NetworkError error = reply->error();
        if (error != QNetworkReply::NoError && error != QNetworkReply::OperationCanceledError) {
            // 没有 HTTP 状态码才是"请求连不上"：`AgentWebTools` 按状态码自己说 HTTP 4xx，
            // 而 Qt 的英文原文（`Connection timed out` 之类）玩家照着什么都做不了，换成
            // `HttpClient` 那一份中文短原因。有状态码的照旧。
            shared->error = shared->status > 0
                                ? reply->errorString()
                                : HttpClient::networkErrorReason(int(error));
        } else if (error == QNetworkReply::OperationCanceledError && !shared->truncated) {
            shared->error = tr("请求超时或已取消。");
        }
        shared->ok = shared->error.isEmpty();
        reply->deleteLater();
        if (done) done(*shared);
    });
}
