#pragma once

#include "../util/RegionPolicy.hpp"

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>

// 默认 GET/HEAD 会自动跟随跨站重定向。受限地区在 Qt 发出下一跳之前再检查一次，
// 保留原来的 HTTP → HTTPS 单向升级限制，也不放宽已有的同源或手动重定向策略。
namespace DownloadRequest {

// abort() 也用于用户取消。收尾时只允许策略拦下的请求继续走合规备用地址。
inline constexpr char kBlockedMirrorProperty[] = "wtfmlBlockedMirror";

inline bool allowsRedirect(const QUrl &previous, const QUrl &next) {
    const bool safeScheme = next.scheme() == QLatin1String("https") ||
                            (previous.scheme() == QLatin1String("http") && next.scheme() == QLatin1String("http"));
    return safeScheme && !RegionPolicy::blocksMirror(next);
}

inline QNetworkReply *send(QNetworkAccessManager *manager, QNetworkRequest request,
                           QNetworkAccessManager::Operation operation = QNetworkAccessManager::GetOperation) {
    const auto dispatch = [&] {
        return operation == QNetworkAccessManager::HeadOperation ? manager->head(request) : manager->get(request);
    };
    if (!RegionPolicy::restricted() ||
        request.attribute(QNetworkRequest::RedirectPolicyAttribute, manager->redirectPolicy()).toInt() !=
            QNetworkRequest::NoLessSafeRedirectPolicy) {
        return dispatch();
    }
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
    auto *reply = dispatch();
    QObject::connect(reply, &QNetworkReply::redirected, reply,
                     [reply, previous = request.url()](const QUrl &target) mutable {
        const QUrl next = previous.resolved(target);
        if (!allowsRedirect(previous, next)) {
            if (RegionPolicy::blocksMirror(next)) reply->setProperty(kBlockedMirrorProperty, true);
            reply->abort();
            return;
        }
        previous = next;
        reply->redirectAllowed();
    });
    return reply;
}

}  // namespace DownloadRequest
