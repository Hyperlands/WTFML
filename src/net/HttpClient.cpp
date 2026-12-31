/**
 * @file HttpClient.cpp
 * @brief 同步 HTTP 的实现（见 .hpp）。
 */

#include "HttpClient.hpp"
#include "RequestBudget.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QPointer>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QThread>
#include <QTimer>

#include <algorithm>

namespace {
QByteArray headerValue(const QList<QPair<QByteArray, QByteArray>> &headers,
                       const char *name) {
    const QByteArray wanted(name);
    for (const auto &header : headers) {
        if (header.first.trimmed().compare(wanted, Qt::CaseInsensitive) == 0) {
            return header.second.trimmed();
        }
    }
    return QByteArray();
}

} // namespace

HttpClient::Reply HttpClient::send(QNetworkAccessManager *manager, const QUrl &url, Verb verb,
                                   const QByteArray &body, const QByteArray &contentType,
                                   const QByteArray &bearer, int timeoutMs,
                                   const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                   int maxBodyBytes, ResponseFormat format,
                                   const std::atomic<bool> *cancelled) {
    Reply result;
    const auto isCancelled = [cancelled] {
        return cancelled != nullptr && cancelled->load(std::memory_order_relaxed);
    };
    if (isCancelled()) {
        result.errorCode = QNetworkReply::OperationCanceledError;
        result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
        return result;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    QPointer<QNetworkAccessManager> alive(manager);
    auto lease = RequestBudget::tryAcquire(RequestBudget::Lane::Control);
    if (!lease && alive && timeoutMs > 0) {
        QEventLoop waiting;
        QTimer poll;
        poll.setInterval(25);
        QObject::connect(&poll, &QTimer::timeout, &waiting, [&] {
            lease = RequestBudget::tryAcquire(RequestBudget::Lane::Control);
            if (lease || !alive || isCancelled() || elapsed.elapsed() >= timeoutMs) waiting.quit();
        });
        QObject::connect(manager, &QObject::destroyed, &waiting, &QEventLoop::quit);
        poll.start();
        waiting.exec();
    }
    if (isCancelled()) {
        result.errorCode = QNetworkReply::OperationCanceledError;
        result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
        return result;
    }
    if (!alive || !lease || elapsed.elapsed() >= timeoutMs) {
        result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
        return result;
    }
    QNetworkRequest request{url};
    // 凭据/API Key 只允许留在原源；跨源重定向由 Qt 直接拒绝，避免把 Authorization、
    // x-api-key 和 POST 正文（密码、refresh_token、device_code）转发到另一台主机。
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::SameOriginRedirectPolicy);
    if (!contentType.isEmpty()) {
        request.setHeader(QNetworkRequest::ContentTypeHeader, QString::fromLatin1(contentType));
    }
    request.setRawHeader("Accept", "application/json");
    if (!bearer.isEmpty()) {
        request.setRawHeader("Authorization", QByteArray("Bearer ") + bearer);
    }
    // 额外的头放在最后设置：调用方明确给了什么就照原样盖上去（上面那几个是默认值）。
    for (const QPair<QByteArray, QByteArray> &header : extraHeaders) {
        request.setRawHeader(header.first, header.second);
    }

    QNetworkReply *reply = nullptr;
    switch (verb) {
        case Verb::Get:
            reply = manager->get(request);
            break;
        case Verb::Post:
            reply = manager->post(request, body);
            break;
        case Verb::Put:
            reply = manager->put(request, body);
            break;
        case Verb::Delete:
            // 这几种接口的 DELETE 都是"取消某种状态"，没有正文。
            reply = manager->sendCustomRequest(request, QByteArrayLiteral("DELETE"), QByteArray());
            break;
    }

    RequestBudget::attach(reply, lease);
    const QPointer<QNetworkReply> pending(reply);
    QEventLoop loop;
    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);
    // 解压后的长度和分块响应都不能靠 Content-Length 判。多留一个字节区分
    // 「恰好收满」与「仍有下文」，收尾也用同一条判据。
    constexpr qint64 chunkSize = 64 * 1024;
    const qint64 limit = qMax(0, maxBodyBytes);
    reply->setReadBufferSize(qMin(chunkSize, limit + 1));
    const auto drain = [&] {
        while (!result.bodyTooLarge && pending && pending->isReadable() && pending->bytesAvailable() > 0) {
            const qint64 remaining = limit - result.raw.size();
            const QByteArray chunk = pending->read(qMin(chunkSize, remaining + 1));
            if (chunk.isEmpty()) break;
            if (chunk.size() > remaining) {
                result.bodyTooLarge = true;
                loop.quit();
                break;
            }
            result.raw += chunk;
        }
    };
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, drain);
    QObject::connect(reply, &QObject::destroyed, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&timeoutTimer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timeoutTimer.start(qMax(1, timeoutMs - int(elapsed.elapsed())));
    QTimer cancelTimer;
    if (cancelled != nullptr) {
        cancelTimer.setInterval(100);
        QObject::connect(&cancelTimer, &QTimer::timeout, &loop, [&] {
            if (isCancelled()) loop.quit();
        });
        cancelTimer.start();
    }
    drain();
    if (pending && !pending->isFinished() && !result.bodyTooLarge && !isCancelled()) loop.exec();
    if (pending && pending->isFinished()) drain();

    if (result.bodyTooLarge || !pending || !pending->isFinished() || isCancelled()) {
        const bool wasCancelled = isCancelled();
        if (pending && !pending->isFinished()) pending->abort();
        if (pending) pending->deleteLater();
        result.raw.clear();
        if (result.bodyTooLarge) {
            result.networkError = QObject::tr("服务器响应超过 %1 字节上限，已停止读取。").arg(limit);
        } else if (wasCancelled) {
            result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
            result.errorCode = QNetworkReply::OperationCanceledError;
        } else {
            result.networkError = pending ? QObject::tr("连接超时。")
                                          : QObject::tr("等待网络请求超时或请求已取消。");
            // 本层的截止到点：按「连接阶段的超时」记一笔，调用方据此决定要不要再试一次
            // （见 isTransientReply()）。不记的话重试那一层看不出它是超时。
            result.errorCode = QNetworkReply::TimeoutError;
        }
        return result;
    }

    result.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    // 原始响应头。第三方认证（`X-Authlib-Injector-API-Location`）要按头做发现，
    // 而这里原本只有状态码和正文 —— 加这一行比在别处再写一套 GET 省一份超时与预算的重复。
    result.headers = reply->rawHeaderPairs();
    result.errorCode = int(reply->error());
    const bool incomplete = result.status >= 200 && result.status < 300 && !result.ok();
    if (incomplete) result.raw.clear();
    if (format == ResponseFormat::Json) result.json = QJsonDocument::fromJson(result.raw).object();
    // 保留 HTTP 失败响应的正文。成功状态也可能在正文收完前断开。
    if (result.status <= 0 || incomplete) {
        result.networkError = reply->errorString();
    }
    reply->deleteLater();
    return result;
}

HttpClient::Reply HttpClient::sendRetrying(QNetworkAccessManager *manager, const QUrl &url,
                                          Verb verb, const QByteArray &body,
                                          const QByteArray &contentType, const QByteArray &bearer,
                                          int timeoutMs,
                                          const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                          int maxBodyBytes, ResponseFormat format,
                                          int maxAttempts,
                                          const std::atomic<bool> *cancelled) {
    Reply result;
    QElapsedTimer elapsed;
    elapsed.start();
    const int attempts = qMax(1, maxAttempts);
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
            result.errorCode = QNetworkReply::OperationCanceledError;
            result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
            return result;
        }
        const int remaining = timeoutMs > 0 ? timeoutMs - int(elapsed.elapsed()) : timeoutMs;
        if (timeoutMs > 0 && remaining <= 0) {
            if (result.networkError.isEmpty()) {
                result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
            }
            return result;
        }
        result = send(manager, url, verb, body, contentType, bearer, remaining, extraHeaders,
                      maxBodyBytes, format, cancelled);
        if (result.ok() || attempt + 1 >= attempts) return result;
        if (result.status == kStatusTooManyRequests || !isTransientReply(result)) return result;
        const int delay = retryDelayMs(attempt, headerValue(result.headers, "Retry-After"));
        if (delay < 0) return result;
        if (timeoutMs > 0 && timeoutMs - int(elapsed.elapsed()) <= delay + 100) return result;
        if (cancelled != nullptr) {
            int waited = 0;
            while (waited < delay) {
                if (cancelled->load(std::memory_order_relaxed)) {
                    result.errorCode = QNetworkReply::OperationCanceledError;
                    result.networkError = QObject::tr("等待网络请求超时或请求已取消。");
                    return result;
                }
                const int step = qMin(50, delay - waited);
                QThread::msleep(static_cast<unsigned long>(step));
                waited += step;
            }
        } else {
            QThread::msleep(static_cast<unsigned long>(delay));
        }
    }
    return result;
}

QString HttpClient::throttledText(const QString &what) {
    // NOTE: 官方 429 的正文长这样：
    // {"path":"…","errorType":"TOO_MANY_REQUESTS","error":"TOO_MANY_REQUESTS","status":429}
    // 那个大写下划线的错误码**不端给用户**（和 401/403/404 那几句同一个口径：
    // 能照着做的那句话才给用户看）。用户要知道的只有两件事：现在先别再试了，
    // 以及这**不是**他的账号或者网络出了问题 —— 不然他会去换账号、重登，
    // 那两件事都不会让服务器少挡一会儿。
    return QObject::tr("%1：请求频率过高，服务器已暂时限制访问（HTTP 429）。\n请等待一两分钟后重试。")
        .arg(what);
}

bool HttpClient::isTransientReply(const Reply &reply) {
    // 取消停在当前尝试；拿到响应头之后才断的传输超时也停在当前尝试（半截正文重发没有意义）。
    // 连接阶段的超时（没有状态码）按瞬时失败重试。
    if (reply.errorCode == QNetworkReply::OperationCanceledError) return false;
    if (reply.status > 0 && reply.status < 400 && reply.errorCode == QNetworkReply::TimeoutError) {
        return false;
    }
    if (transientError(reply.errorCode, reply.status)) return true;
    return reply.errorCode == QNetworkReply::SslHandshakeFailedError &&
           sslHandshakeTransient(reply.networkError.toUtf8());
}

QString HttpClient::networkErrorReason(int errorCode) {
    const auto error = static_cast<QNetworkReply::NetworkError>(errorCode);
    if (error == QNetworkReply::NoError) {
        return QString();
    }
    switch (error) {
    case QNetworkReply::TimeoutError:
        return QCoreApplication::translate("HttpClient", "连接超时");
    case QNetworkReply::HostNotFoundError:
        return QCoreApplication::translate("HttpClient", "找不到服务器（域名解析失败）");
    case QNetworkReply::ConnectionRefusedError:
        return QCoreApplication::translate("HttpClient", "服务器拒绝连接");
    case QNetworkReply::RemoteHostClosedError:
        return QCoreApplication::translate("HttpClient", "连接被对方关闭");
    case QNetworkReply::ProxyNotFoundError:
    case QNetworkReply::ProxyConnectionRefusedError:
    case QNetworkReply::ProxyConnectionClosedError:
    case QNetworkReply::ProxyTimeoutError:
    case QNetworkReply::ProxyAuthenticationRequiredError:
        return QCoreApplication::translate("HttpClient", "代理不可用");
    case QNetworkReply::SslHandshakeFailedError:
        return QCoreApplication::translate("HttpClient", "TLS 握手失败");
    case QNetworkReply::TemporaryNetworkFailureError:
        return QCoreApplication::translate("HttpClient", "网络暂时不可用");
    default:
        return QCoreApplication::translate("HttpClient", "网络连接失败");
    }
}

QString HttpClient::networkFailureText(const Reply &reply, const QUrl &url, const QString &what) {
    const auto error = static_cast<QNetworkReply::NetworkError>(reply.errorCode);
    if (error == QNetworkReply::NoError) {
        // 本层自己写的那几句（排队超时 / 正文超限）已经是中文，原样给出。
        return QCoreApplication::translate("HttpClient", "%1：%2").arg(what, reply.networkError);
    }
    const QString reason = networkErrorReason(reply.errorCode);
    const QString host = url.host();
    const QString where =
        host.isEmpty() ? QString() : QCoreApplication::translate("HttpClient", "（%1）").arg(host);
    return QCoreApplication::translate(
               "HttpClient", "%1：%2%3。\n请检查网络连接或代理设置（设置 → 下载 → 代理）后重试。")
        .arg(what, reason, where);
}

HttpClient::Reply HttpClient::sendWithRetries(QNetworkAccessManager *manager, const QUrl &url,
                                              Verb verb, const QByteArray &body,
                                              const QByteArray &contentType, const QByteArray &bearer,
                                              int timeoutMs, int maxAttempts,
                                              const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                              int maxBodyBytes, ResponseFormat format) {
    Reply result;
    const int attempts = qMax(1, maxAttempts);
    for (int attempt = 0; attempt < attempts; ++attempt) {
        result = send(manager, url, verb, body, contentType, bearer, timeoutMs, extraHeaders,
                      maxBodyBytes, format);
        if (result.ok() || attempt + 1 >= attempts) return result;
        if (result.status == kStatusTooManyRequests || !isTransientReply(result)) return result;
        const int delay = retryDelayMs(attempt, headerValue(result.headers, "Retry-After"));
        if (delay < 0) return result;
        // 退避等在事件循环里：这一发是同步的（界面等着结果），但界面照常重画。
        QEventLoop loop;
        QTimer::singleShot(delay, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return result;
}
