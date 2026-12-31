/**
 * @file HttpClient.hpp
 * @brief 同步 HTTP 请求，返回状态码、受限正文和按需解析的 JSON。
 * @note 从 AuthManager.cpp 里搬出来的。原来那套 `sendJson()` 是它文件内的匿名函数、只支持
 * GET/POST，够登录链用；换成皮肤/披风那几条接口之后要 PUT 和 DELETE，于是把它提出来
 * 共用 —— 不是为了少写代码，是为了**超时那一段只有一份**（"超时了要 abort、abort
 * 之后不能再去读正文"这种细节，抄第二遍必然抄漏一处，漏了就是偶发崩溃）。
 *
 * 为什么同步：调用方是界面上的一次点击，本来就等着一个结果（登录、换皮肤）。异步化只会让
 * 调用点多出一堆状态机。内嵌事件循环期间界面仍然会重画（Qt 在处理事件）。
 *
 * NOTE: 认 HTTP 响应和认网络失败是**两件事**（见 Reply 的字段）：4xx/5xx 的正文里往往带着
 * 具体的错误码，那比 Qt 那句 "server replied" 有用得多，所以拿到状态码就不算网络错误。
 */

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPair>
#include <QString>
#include <QUrl>
#include <QtGlobal>

#include <algorithm>
#include <atomic>

class QNetworkAccessManager;
class QNetworkReply;

class HttpClient {
public:
    enum class Verb { Get, Post, Put, Delete };
    enum class ResponseFormat { Json, Raw };

    /// 平台的批量版本查询也用这条通道；认证等小响应在各自的入口收紧。
    static constexpr int kDefaultMaxBodyBytes = 16 * 1024 * 1024;

    /// 超时、连接失败或超限时只返回错误，不交付半截正文或成功状态。
    struct Reply {
        int status = -1;
        QJsonObject json;
        QByteArray raw;
        /// 原始响应头（名字大小写按服务器发来的那份）。现在是第三方认证发现要读
        /// `X-Authlib-Injector-API-Location`。
        QList<QPair<QByteArray, QByteArray>> headers;
        QString networkError;
        bool bodyTooLarge = false;
        /// Qt 的 `QNetworkReply::NetworkError` 数值（0 = NoError）。诊断只认这个数，
        /// 不靠被本地化的错误字符串猜是哪一类断连。
        int errorCode = 0;
        bool ok() const { return status >= 200 && status < 300 && errorCode == QNetworkReply::NoError; }
    };

    /// 请求超时。**唯一出处**：登录链和外观接口都用它（15 秒）。
    static constexpr int kDefaultTimeoutMs = 15000;

    /// HTTP 429。
    ///
    /// NOTE: 它和别的 4xx/5xx **不是一回事** —— 它说的不是"这次请求哪儿写错了"，而是
    /// "你问得太勤了"。所以唯一该做的事是**等一等**：改参数没用，马上重试只会继续
    /// 被挡（两个调用方因此都不在收到它之后自动重发）。
    /// 判据和那句文案放在这里，是因为两个调用方看到的是同一句官方话。不集中在这里，
    /// 登录链和皮肤接口就会各写各的，把 `TOO_MANY_REQUESTS` 原样端给用户看，
    /// 看着像接口坏了。
    static constexpr int kStatusTooManyRequests = 429;

    /// HTTP 304：**没变**。
    ///
    /// 只有带了条件头（`If-None-Match` / `If-Modified-Since`）去问才可能出现这个码 ——
    /// 它说的不是"出错"，是"你要的东西还是你手上那份，我不再发一遍了"。所以它是**成功**
    /// 的一种，判据里不能掉进 `!okStatus()` 那个"失败"分支去（那会把"没变"当成"没取到"，
    /// 症状是作者没换图标、这一格反而被擦掉）。唯一用户是 ResourceStore 的图标核对那一发。
    static constexpr int kStatusNotModified = 304;

    /// 限流那一句（**唯一出处**）。@param what 这一步在做什么（"读取披风失败"这种），
    /// 拼在这句话最前头。
    static QString throttledText(const QString &what);

    /**
     * @brief 网络错误码对应的**短原因**（`连接超时` / `找不到服务器（域名解析失败）` / `网络连接失败`）。
     * @param errorCode Qt 的 `QNetworkReply::NetworkError` 数值（`Reply::errorCode` 那一格）。
     * @return `NoError`（0）回空串 —— 那种情况下 `networkFailureText()` 给的是本层自己写的那句。
     *
     * NOTE: 分档只有这一处，`networkFailureText()` 也是拿它的结果拼句子：智能体的联网工具
     * 只报原因、不说"该查什么"，用的是同一批句子。
     */
    static QString networkErrorReason(int errorCode);

    /**
     * @brief 网络层失败的一句中文（**唯一出处**）：按 Qt 的错误码分档，带上主机名和下一步。
     * @param reply 失败的那一发。@param url 请求地址（只取主机名给用户看）。
     * @param what 这一步在做什么（"XSTS 授权失败"这种），拼在最前头。
     * @return 一句能直接给用户看的话。`reply.errorCode` 为 0（本层自己写的那几句：排队超时、
     * 正文超限）时原样给出 `networkError`。
     *
     * NOTE: Qt 那句英文原文（`reply.networkError`）只留给日志，不端给用户 —— 用户照着
     * "Connection timed out" 什么都做不了；他要的是"卡在哪台机器、接下来该查什么"。
     */
    static QString networkFailureText(const Reply &reply, const QUrl &url, const QString &what);

    /**
     * @brief 这一发失败值不值得再试一次（`send()` / `sendRetrying()` / `sendWithRetries()` 共用）。
     *
     * 取消、4xx、证书失败、超限都不重试；429 也不重试（限流窗口要等下一次用户动作）。
     * 拿到响应头之后才断的传输超时（`status > 0`）不重试：半截正文重发没有意义；
     * 连接阶段的超时（`status <= 0`）按瞬时失败重试。
     */
    static bool isTransientReply(const Reply &reply);

    /**
     * @brief `send()` 的重试版：**每次尝试各自**用 @p timeoutMs，按 isTransientReply() 退避重试。
     * @param maxAttempts 最多发几发（>= 1）。
     *
     * 和 `sendRetrying()` 的区别就在预算怎么分：那一条是**整趟**一个预算（第一发能把它吃光，
     * 后面连试都没得试），这一条每一发都拿满自己的超时 —— 被丢包的机器上三发都发得出去。
     * 退避等待走事件循环（界面照常重画），不用 `QThread::msleep`。
     * 登录链和第三方认证那几发用它。
     */
    static Reply sendWithRetries(QNetworkAccessManager *manager, const QUrl &url, Verb verb,
                                 const QByteArray &body = QByteArray(),
                                 const QByteArray &contentType = QByteArray(),
                                 const QByteArray &bearer = QByteArray(),
                                 int timeoutMs = kDefaultTimeoutMs, int maxAttempts = 3,
                                 const QList<QPair<QByteArray, QByteArray>> &extraHeaders = {},
                                 int maxBodyBytes = kDefaultMaxBodyBytes,
                                 ResponseFormat format = ResponseFormat::Json);

    /**
     * @brief 发一个请求并同步等结果。
     * @param manager 用谁的 QNetworkAccessManager（调用方持有）。
     * @param url 地址。
     * @param verb 动作。DELETE 不带正文（这几种接口的 DELETE 都是"取消某种状态"）。
     * @param body 请求体；GET/DELETE 传空。
     * @param contentType 空则不加 Content-Type 头（GET 不需要）。
     * @param bearer 非空则加 Authorization: Bearer 头。
     * @param timeoutMs 见 kDefaultTimeoutMs。
     * @param extraHeaders 额外的请求头（**追加式**：放在最后，既有调用点一个字都不用改）。
     * 现在唯一的用户是 CurseForge 的 `x-api-key` —— 用户自己在设置里填了 key 时
     * 才带（见 ModpackImport::curseForgeApiBase 与 VersionManager::resolveCurseForgeFiles）。
     * NOTE: 名字里带连字符的头**必须**走 setRawHeader（QNetworkRequest 那几个枚举
     * 里没有它），这也正是这里收原始字节对而不是 QVariant 的原因。
     * @param maxBodyBytes 响应正文上限，按实际读取的字节数计，包含 HTTP 错误正文。
     * @param format 二进制和自行解析的调用方选 Raw，避免重复解析。
     * @return 见 Reply。超时会把请求 abort 掉（**之后别再去读那个 reply**）。
     */
    static Reply send(QNetworkAccessManager *manager, const QUrl &url, Verb verb,
                      const QByteArray &body = QByteArray(),
                      const QByteArray &contentType = QByteArray(),
                      const QByteArray &bearer = QByteArray(),
                      int timeoutMs = kDefaultTimeoutMs,
                      const QList<QPair<QByteArray, QByteArray>> &extraHeaders = {},
                      int maxBodyBytes = kDefaultMaxBodyBytes,
                      ResponseFormat format = ResponseFormat::Json,
                      const std::atomic<bool> *cancelled = nullptr);

    /// 对瞬时网络失败自动重试的 `send()`：`timeoutMs` 是**整趟**的预算（含排队、
    /// 每次尝试和退避等待），不会把 15 秒乘成 45 秒。最多 `maxAttempts` 次；
    /// 4xx、证书失败、超限和取消不重试，429 也不自动重试（限流窗口要等下一次用户动作）。
    static Reply sendRetrying(QNetworkAccessManager *manager, const QUrl &url, Verb verb,
                              const QByteArray &body = QByteArray(),
                              const QByteArray &contentType = QByteArray(),
                              const QByteArray &bearer = QByteArray(),
                              int timeoutMs = kDefaultTimeoutMs,
                              const QList<QPair<QByteArray, QByteArray>> &extraHeaders = {},
                              int maxBodyBytes = kDefaultMaxBodyBytes,
                              ResponseFormat format = ResponseFormat::Json,
                              int maxAttempts = 3,
                              const std::atomic<bool> *cancelled = nullptr);

    /// HTTP 重试判据的唯一出处（下载重试与限流退避共用）。定义放在头文件里，
    /// 只链 `DownloadRetryPolicy.hpp` 的验证目标（network_diag / 下载类测试）不必链 HttpClient.cpp。
    static bool transientError(int errorCode, int status) {
        if (status >= 400) {
            // Cloudflare / 网关那一层回的状态码：520–527、530、552 都不是「请求本身错了」，
            // 是上游那一跳（社区镜像、官方边缘节点）暂时不可用。按瞬时失败重试几次，
            // 免得用户看到一次 552 就以为资源没了。
            if (status >= 520 && status <= 527) return true;
            return status == 408 || status == 429 || status == 500 || status == 502 || status == 503 ||
                   status == 504 || status == 530 || status == 552;
        }
        const auto error = static_cast<QNetworkReply::NetworkError>(errorCode);
        return error == QNetworkReply::TimeoutError ||
               error == QNetworkReply::TemporaryNetworkFailureError ||
               error == QNetworkReply::RemoteHostClosedError ||
               error == QNetworkReply::ConnectionRefusedError ||
               error == QNetworkReply::HostNotFoundError ||
               error == QNetworkReply::NetworkSessionFailedError ||
               error == QNetworkReply::ProxyConnectionClosedError ||
               error == QNetworkReply::ProxyTimeoutError ||
               error == QNetworkReply::ProtocolFailure;
    }
    static bool sslHandshakeTransient(const QByteArray &errorString) {
        const QByteArray text = errorString.toLower();
        for (const char *hint : {"wrong version number", "unexpected eof", "unexpected message",
                                 "connection reset", "connection closed"}) {
            if (text.contains(hint)) return true;
        }
        return false;
    }
    static bool transientReply(const QNetworkReply *reply) {
        if (reply == nullptr) return false;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (transientError(int(reply->error()), status)) return true;
        return reply->error() == QNetworkReply::SslHandshakeFailedError &&
               sslHandshakeTransient(reply->errorString().toUtf8());
    }
    static int retryDelayMs(int attempts, const QByteArray &retryAfter) {
        if (attempts >= 3) return -1;
        bool ok = false;
        const auto seconds = retryAfter.trimmed().toLongLong(&ok);
        if (ok && seconds >= 0) {
            return int(std::clamp<qint64>(std::min<qint64>(seconds, 60) * 1000, 500, 60000));
        }
        const auto date = QDateTime::fromString(QString::fromLatin1(retryAfter), Qt::RFC2822Date);
        if (date.isValid()) {
            return int(std::clamp<qint64>(QDateTime::currentDateTimeUtc().msecsTo(date), 500, 60000));
        }
        return 500 * (1 << attempts);
    }
    static int throttleDelayMs(int attempts, const QByteArray &retryAfter) {
        if (attempts >= 3) return -1;
        if (!retryAfter.trimmed().isEmpty()) return retryDelayMs(attempts, retryAfter);
        return int(std::min<qint64>(8000, 2000LL << std::min(attempts, 2)));
    }
};
