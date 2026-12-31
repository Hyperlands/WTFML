/**
 * @file AuthlibClient.cpp
 * @brief 第三方认证客户端（见 .hpp）。
 */

#include "AuthlibClient.hpp"

#include "../net/HttpClient.hpp"
#include "../util/AppPaths.hpp"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QSaveFile>
#include <QUuid>

namespace {

// 固定版本。README 是唯一的用法出处，下载地址的 tag 必须和这里逐字一致 —— 版本号和
// SHA-256 一起改，只改一个的后果是"每次启动都重新下载、而且永远校验不过"。
constexpr char kAgentVersion[] = "1.2.8";
constexpr char kAgentSha256[] =
    "9c7f4343e6c82034958ffb48c14a2cb0c85928be7283103ce17da00c6d5a7b10";
// 350 KB 左右；给一个上限，避免"上游把地址卖了"之后把几百 MB 读进内存。
constexpr int kMaxAgentBytes = 8 * 1024 * 1024;
// 元数据、validate、refresh 这几发最多发几次（瞬时失败时）。登录那一发不走这条，见 postAuth()。
constexpr int kAuthAttempts = 3;

// 登录与续期可能返回多个角色，留出比服务器元数据更大的限额。
// 成功时取角色，失败时只取错误详情，两条分支各自解析一次。
//
// `retry` = 瞬时失败（超时、连接被掐、5xx）时再试几次。密码那一发（authenticate）**不重试**：
// 重发一次密码可能让服务器把它算成又一次失败尝试，凭空多一次锁号风险。
HttpClient::Reply postAuth(QNetworkAccessManager *manager, const QUrl &url, const QJsonObject &body,
                           bool retry = false) {
    constexpr int maxBytes = 2 * 1024 * 1024;
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
    if (retry) {
        return HttpClient::sendWithRetries(manager, url, HttpClient::Verb::Post, payload,
                                           QByteArrayLiteral("application/json"), {},
                                           HttpClient::kDefaultTimeoutMs, kAuthAttempts, {}, maxBytes,
                                           HttpClient::ResponseFormat::Raw);
    }
    return HttpClient::send(manager, url, HttpClient::Verb::Post, payload,
                            QByteArrayLiteral("application/json"), {}, HttpClient::kDefaultTimeoutMs,
                            {}, maxBytes, HttpClient::ResponseFormat::Raw);
}

/// 响应头查找（名字大小写不敏感；HttpClient 交回来的是原始字节对）。
QByteArray headerValue(const HttpClient::Reply &reply, const QByteArray &name) {
    for (const auto &header : reply.headers) {
        if (header.first.compare(name, Qt::CaseInsensitive) == 0) {
            return header.second.trimmed();
        }
    }
    return {};
}

/// 网络层失败那句给用户的话。Qt 的英文原文（`reply.networkError`）只进日志 —— 和
/// `AuthManager::httpFailureText()` 同一个口径：端给用户的是「卡在哪台机器、接下来查什么」。
/// 少了这一行的话，第三方登录失败时日志里连一句原因都没有，用户报上来只有一句中文。
QString networkFailure(const HttpClient::Reply &reply, const QUrl &url, const QString &what) {
    const QString tag = QStringLiteral("网络层失败：");  // i18n-ignore
    qWarning().noquote() << what << tag << reply.networkError;
    return HttpClient::networkFailureText(reply, url, what);
}

/// 元数据里那个开关的键名。**只有一处**写它，避免标准字段与兼容字段拼错。
constexpr char kAntiFeaturesKey[] = "feature.enable_mojang_anti_features";

QString jsonDetail(const QByteArray &raw) {
    const QJsonObject object = QJsonDocument::fromJson(raw).object();
    QString detail = object.value(QStringLiteral("errorMessage")).toString().trimmed();
    if (detail.size() > 200) {
        detail = detail.left(200);
    }
    return detail;
}

}  // namespace

QString AuthlibClient::normalizeApiRoot(const QString &input, QString *error) {
    const auto fail = [error](const QString &message) {
        if (error != nullptr) {
            *error = message;
        }
        return QString();
    };

    QString text = input.trimmed();
    if (text.isEmpty()) {
        return fail(tr("请填写认证服务器地址。"));
    }
    // 用户填 `littleskin.cn` 这种也要收：缺协议就按 HTTPS 补，绝不降级成 HTTP。
    if (!text.contains(QStringLiteral("://"))) {
        text.prepend(QStringLiteral("https://"));
    }
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid()) {
        return fail(tr("认证服务器地址不是合法的网址。"));
    }
    if (url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0) {
        return fail(tr("认证服务器地址必须以 https:// 开头。"));
    }
    if (url.host().isEmpty()) {
        return fail(tr("认证服务器地址缺少主机名。"));
    }
    // 带着用户名密码的地址会让这一串进日志、进命令行；query / fragment 不是 API 根的一部分。
    if (!url.userInfo().isEmpty()) {
        return fail(tr("认证服务器地址里不能带用户名或密码。"));
    }
    if (url.hasQuery() || url.hasFragment()) {
        return fail(tr("认证服务器地址不能带 ? 或 # 后面的内容。"));
    }
    QString normalized = url.toString(QUrl::FullyEncoded);
    while (normalized.endsWith(QLatin1Char('/'))) {
        normalized.chop(1);
    }
    return normalized;
}

bool AuthlibClient::parseServerMetadata(const QUrl &apiRoot, const QByteArray &raw,
                                        AuthlibServer *out, QString *error) {
    const auto fail = [error](const QString &message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };

    if (raw.isEmpty()) {
        return fail(tr("认证服务器没有返回内容。"));
    }
    if (raw.size() > kMaxMetadataBytes) {
        return fail(tr("认证服务器返回的内容过大，已停止读取。"));
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return fail(tr("认证服务器返回的不是可识别的 JSON。"));
    }
    const QJsonObject object = document.object();

    // 签名公钥：authlib-injector 拿它校验服务器签发的 profile 属性。没有它的服务器不是
    // 一台可用的认证服务器（后面换皮肤、立档案都会失败），当场拒掉比启动时再炸好。
    QString publicKey = object.value(QStringLiteral("signaturePublickey")).toString().trimmed();
    if (publicKey.isEmpty()) {
        // MUA 的历史接口使用了 JavaScript 常见的 `PublicKey` 大写写法，SJMC / Blessing
        // Skin 则使用 authlib-injector 文档里的 `Publickey`。两种字段含义相同。
        publicKey = object.value(QStringLiteral("signaturePublicKey")).toString().trimmed();
    }
    if (!publicKey.startsWith(QStringLiteral("-----BEGIN PUBLIC KEY-----"))) {
        return fail(tr("认证服务器没有提供签名公钥，无法使用。"));
    }

    // authlib-injector 的标准元数据把展示字段放在 meta 中，但 MUA 等较早的服务只返回
    // 签名公钥，或者把字段放在根对象。两种写法都兼容，安全边界由调用方在未声明时提示。
    const QJsonObject meta = object.value(QStringLiteral("meta")).toObject();
    const auto stringField = [&meta, &object](const QString &key) {
        const QString nested = meta.value(key).toString().trimmed();
        return nested.isEmpty() ? object.value(key).toString().trimmed() : nested;
    };
    const auto arrayField = [&meta, &object](const QString &key) {
        const QJsonArray nested = meta.value(key).toArray();
        return nested.isEmpty() ? object.value(key).toArray() : nested;
    };
    AuthlibServer server;
    server.apiRoot = apiRoot;
    server.serverName = stringField(QStringLiteral("serverName"));
    if (server.serverName.isEmpty()) {
        server.serverName = apiRoot.host();
    }
    for (const QJsonValue &value : arrayField(QStringLiteral("skinDomains"))) {
        const QString domain = value.toString().trimmed();
        if (!domain.isEmpty()) {
            server.skinDomains.append(domain);
        }
    }
    server.antiFeaturesEnabled =
        meta.value(QLatin1String(kAntiFeaturesKey)).toBool(false) ||
        object.value(QLatin1String(kAntiFeaturesKey)).toBool(false);
    if (out != nullptr) {
        *out = server;
    }
    return true;
}

bool AuthlibClient::resolveServer(QNetworkAccessManager *manager, const QString &input,
                                  AuthlibServer *out, QString *error, Failure *failure,
                                  Resolution mode) {
    const auto fail = [error, failure](const QString &message, Failure kind) {
        if (error != nullptr) {
            *error = message;
        }
        if (failure != nullptr) {
            *failure = kind;
        }
        return false;
    };

    if (failure != nullptr) {
        *failure = Failure::None;
    }
    QString normalized = normalizeApiRoot(input, error);
    if (normalized.isEmpty()) {
        if (failure != nullptr) {
            *failure = Failure::Other;
        }
        return false;
    }
    QUrl current(normalized);

    // 发现规则：任意地址都可以用 `X-Authlib-Injector-API-Location` 指到真正的 API 根。
    // 逐跳校验（每一跳都重新过 normalizeApiRoot 那套规则），最多 3 跳 —— 正常只有一跳，
    // 有环或者被人摆了一串跳转时在这里停住。
    for (int hop = 0; hop < 3; ++hop) {
        const HttpClient::Reply reply = HttpClient::sendWithRetries(
            manager, current, HttpClient::Verb::Get, {}, {}, {}, HttpClient::kDefaultTimeoutMs,
            kAuthAttempts, {}, kMaxMetadataBytes, HttpClient::ResponseFormat::Raw);
        if (reply.bodyTooLarge) {
            return fail(tr("认证服务器返回的内容过大，已停止读取。"), Failure::Other);
        }
        if (!reply.networkError.isEmpty()) {
            return fail(networkFailure(reply, current, tr("无法连接认证服务器")),
                        Failure::Network);
        }
        if (reply.status == HttpClient::kStatusTooManyRequests || reply.status >= 500) {
            return fail(errorText(reply.status, reply.raw, failure), Failure::Network);
        }

        const QByteArray location = headerValue(reply, QByteArrayLiteral("X-Authlib-Injector-API-Location"));
        if (!location.isEmpty()) {
            const QUrl next = current.resolved(QUrl(QString::fromUtf8(location)));
            const QString nextRoot = normalizeApiRoot(next.toString(), error);
            if (nextRoot.isEmpty()) {
                if (failure != nullptr) {
                    *failure = Failure::Other;
                }
                return false;
            }
            if (mode == Resolution::Confirmed && QUrl(nextRoot) != current) {
                return fail(tr("认证服务器地址已变更，请重新确认地址并登录。"), Failure::Other);
            }
            current = QUrl(nextRoot);
            continue;
        }

        if (reply.status != 200) {
            return fail(errorText(reply.status, reply.raw, failure), Failure::Other);
        }
        return parseServerMetadata(current, reply.raw, out, error);
    }
    return fail(tr("认证服务器地址跳转次数过多，已停止。"), Failure::Other);
}

bool AuthlibClient::login(QNetworkAccessManager *manager, const AuthlibServer &server,
                          const QString &username, const QString &password, AuthlibSession *out,
                          QString *error, Failure *failure) {
    if (failure != nullptr) {
        *failure = Failure::None;
    }
    if (!server.isValid()) {
        if (error != nullptr) {
            *error = tr("认证服务器信息不完整。");
        }
        if (failure != nullptr) {
            *failure = Failure::Other;
        }
        return false;
    }
    // clientToken 是这台机器这一份会话的标识：登录时发一个随机值，续期时原样带上。
    const QString clientToken = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QJsonObject body;
    body.insert(QStringLiteral("agent"), QJsonObject{{QStringLiteral("name"), QStringLiteral("Minecraft")},
                                                     {QStringLiteral("version"), 1}});
    body.insert(QStringLiteral("username"), username);
    body.insert(QStringLiteral("password"), password);
    body.insert(QStringLiteral("clientToken"), clientToken);
    body.insert(QStringLiteral("requestUser"), false);

    QUrl url = server.apiRoot;
    url.setPath(server.apiRoot.path() + QStringLiteral("/authserver/authenticate"));
    const HttpClient::Reply reply = postAuth(manager, url, body);
    if (reply.bodyTooLarge) {
        if (error != nullptr) *error = tr("认证服务器返回的内容过大，已停止读取。");
        if (failure != nullptr) *failure = Failure::Other;
        return false;
    }
    if (!reply.networkError.isEmpty()) {
        if (error != nullptr) {
            *error = networkFailure(reply, url, tr("无法连接认证服务器"));
        }
        if (failure != nullptr) {
            *failure = Failure::Network;
        }
        return false;
    }
    if (reply.status != 200) {
        // 403 在这一步的含义是"用户名或密码不对"（Yggdrasil 的 ForbiddenOperationException），
        // 不是"令牌过期" —— 所以分类是 Rejected，别让调用方去提示"重新登录"。
        if (error != nullptr) {
            *error = errorText(reply.status, reply.raw);
        }
        if (failure != nullptr) {
            *failure = reply.status == 403 || reply.status == 401 ? Failure::Rejected
                                                                : Failure::Other;
        }
        return false;
    }

    const QJsonObject answer = QJsonDocument::fromJson(reply.raw).object();
    AuthlibSession session;
    session.apiRoot = server.apiRoot;
    session.accessToken = answer.value(QStringLiteral("accessToken")).toString();
    session.clientToken = answer.value(QStringLiteral("clientToken")).toString();
    if (session.clientToken.isEmpty()) {
        session.clientToken = clientToken;  // 服务器没换它就用我们发出去的那个
    }
    const QJsonObject profile = answer.value(QStringLiteral("selectedProfile")).toObject();
    session.name = profile.value(QStringLiteral("name")).toString();
    session.uuid = profile.value(QStringLiteral("id")).toString();
    if (session.accessToken.isEmpty() || session.uuid.isEmpty() || session.name.isEmpty()) {
        // 没有角色时 selectedProfile 是 null：这不是登录失败，是"这个账号还没建角色"。
        if (error != nullptr) {
            *error = (answer.contains(QStringLiteral("availableProfiles")) &&
                      answer.value(QStringLiteral("availableProfiles")).toArray().isEmpty())
                         ? tr("该账号在此认证服务器上尚无角色，请先到服务器网页创建角色。")
                         : tr("认证服务器返回的登录信息不完整。");
        }
        if (failure != nullptr) {
            *failure = Failure::Other;
        }
        return false;
    }
    if (out != nullptr) {
        *out = session;
    }
    return true;
}

bool AuthlibClient::matchesSession(const AuthlibServer &server, const AuthlibSession &session,
                                   QString *error, Failure *failure) {
    if (server.isValid() && session.apiRoot.scheme() == QLatin1String("https") &&
        server.apiRoot == session.apiRoot) {
        return true;
    }
    if (failure) *failure = Failure::Other;
    if (error) *error = tr("认证服务器地址已变更，请重新确认地址并登录。");
    return false;
}

bool AuthlibClient::refresh(QNetworkAccessManager *manager, const AuthlibServer &server,
                            const AuthlibSession &session, AuthlibSession *out, QString *error,
                            Failure *failure) {
    if (!matchesSession(server, session, error, failure)) return false;
    if (failure != nullptr) {
        *failure = Failure::None;
    }
    QJsonObject body;
    body.insert(QStringLiteral("accessToken"), session.accessToken);
    body.insert(QStringLiteral("clientToken"), session.clientToken);
    body.insert(QStringLiteral("requestUser"), false);

    QUrl url = server.apiRoot;
    url.setPath(server.apiRoot.path() + QStringLiteral("/authserver/refresh"));
    const HttpClient::Reply reply = postAuth(manager, url, body, /*retry=*/true);
    if (reply.bodyTooLarge) {
        if (error != nullptr) *error = tr("认证服务器返回的内容过大，已停止读取。");
        if (failure != nullptr) *failure = Failure::Other;
        return false;
    }
    if (!reply.networkError.isEmpty()) {
        if (error != nullptr) {
            *error = networkFailure(reply, url, tr("无法连接认证服务器"));
        }
        if (failure != nullptr) {
            *failure = Failure::Network;
        }
        return false;
    }
    if (reply.status != 200) {
        if (error != nullptr) {
            *error = errorText(reply.status, reply.raw);
        }
        if (failure != nullptr) {
            *failure = (reply.status == 403 || reply.status == 401) ? Failure::ReloginRequired
                                                                   : Failure::Other;
        }
        return false;
    }

    const QJsonObject answer = QJsonDocument::fromJson(reply.raw).object();
    AuthlibSession next = session;
    next.accessToken = answer.value(QStringLiteral("accessToken")).toString();
    const QString rotated = answer.value(QStringLiteral("clientToken")).toString();
    if (!rotated.isEmpty()) {
        next.clientToken = rotated;
    }
    // 角色可能被服务端换掉（同一账号下换了角色），有就跟着换。
    const QJsonObject profile = answer.value(QStringLiteral("selectedProfile")).toObject();
    if (!profile.value(QStringLiteral("id")).toString().isEmpty()) {
        next.uuid = profile.value(QStringLiteral("id")).toString();
        next.name = profile.value(QStringLiteral("name")).toString(next.name);
    }
    if (next.accessToken.isEmpty()) {
        if (error != nullptr) {
            *error = tr("认证服务器返回的新令牌不完整。");
        }
        if (failure != nullptr) {
            *failure = Failure::Other;
        }
        return false;
    }
    if (out != nullptr) {
        *out = next;
    }
    return true;
}

bool AuthlibClient::validate(QNetworkAccessManager *manager, const AuthlibServer &server,
                             const AuthlibSession &session, bool *valid, QString *error,
                             Failure *failure) {
    if (failure != nullptr) {
        *failure = Failure::None;
    }
    if (valid != nullptr) {
        *valid = false;
    }
    if (!matchesSession(server, session, error, failure)) return false;
    QJsonObject body;
    body.insert(QStringLiteral("accessToken"), session.accessToken);
    body.insert(QStringLiteral("clientToken"), session.clientToken);

    QUrl url = server.apiRoot;
    url.setPath(server.apiRoot.path() + QStringLiteral("/authserver/validate"));
    const HttpClient::Reply reply = postAuth(manager, url, body, /*retry=*/true);
    if (reply.bodyTooLarge) {
        if (error != nullptr) *error = tr("认证服务器返回的内容过大，已停止读取。");
        if (failure != nullptr) *failure = Failure::Other;
        return false;
    }
    if (!reply.networkError.isEmpty()) {
        if (error != nullptr) {
            *error = networkFailure(reply, url, tr("无法连接认证服务器"));
        }
        if (failure != nullptr) {
            *failure = Failure::Network;
        }
        return false;
    }
    // 204 = 还能用；403 = 已经失效（**不是**错误，是一次成功的"否"）。
    if (reply.status == 204) {
        if (valid != nullptr) {
            *valid = true;
        }
        return true;
    }
    if (reply.status == 403 || reply.status == 401) {
        if (valid != nullptr) {
            *valid = false;
        }
        return true;
    }
    if (error != nullptr) {
        *error = errorText(reply.status, reply.raw, failure);
    }
    return false;
}

void AuthlibClient::invalidate(QNetworkAccessManager *manager, const AuthlibServer &server,
                               const AuthlibSession &session) {
    if (!matchesSession(server, session, nullptr, nullptr) || session.accessToken.isEmpty()) {
        return;
    }
    QJsonObject body;
    body.insert(QStringLiteral("accessToken"), session.accessToken);
    body.insert(QStringLiteral("clientToken"), session.clientToken);
    QUrl url = server.apiRoot;
    url.setPath(server.apiRoot.path() + QStringLiteral("/authserver/invalidate"));
    // 结果没人等：删账号 / 重新登录都要往下走，撤不掉只是那枚令牌在服务器上多活一会儿。
    const HttpClient::Reply reply = postAuth(manager, url, body);
    if (!reply.networkError.isEmpty()) {
        qInfo().noquote() << "撤销第三方令牌失败（不影响本地删除）：" << reply.networkError;  // i18n-ignore
    }
}

QString AuthlibClient::errorText(int status, const QByteArray &raw, Failure *failure) {
    if (failure != nullptr) {
        *failure = Failure::Other;
    }
    if (status == HttpClient::kStatusTooManyRequests) {
        if (failure != nullptr) {
            *failure = Failure::Network;
        }
        return HttpClient::throttledText(tr("认证服务器"));
    }
    if (status >= 500) {
        if (failure != nullptr) {
            *failure = Failure::Network;
        }
        return tr("认证服务器暂时不可用（HTTP %1），请稍后再试。").arg(status);
    }
    const QString detail = jsonDetail(raw);
    if (status == 403 || status == 401) {
        return detail.isEmpty() ? tr("认证服务器拒绝了这次请求。")
                                : tr("认证服务器拒绝了这次请求：%1").arg(detail);
    }
    return detail.isEmpty() ? tr("认证服务器返回了 HTTP %1。").arg(status)
                            : tr("认证服务器返回了 HTTP %1：%2").arg(status).arg(detail);
}

// ============================ 盘上那份凭据 ============================

bool AuthlibClient::isAuthlibPayload(const QJsonObject &payload) {
    return payload.value(QStringLiteral("kind")).toString() == QLatin1String("authlib");
}

QJsonObject AuthlibClient::payload(const AuthlibServer &server, const AuthlibSession &session) {
    QJsonObject payload;
    // `kind` 是第三方账号和微软账号的分界：活动槽里那份凭据往下走哪条路全靠它。
    payload.insert(QStringLiteral("kind"), QStringLiteral("authlib"));
    payload.insert(QStringLiteral("access_token"), session.accessToken);
    payload.insert(QStringLiteral("client_token"), session.clientToken);
    payload.insert(QStringLiteral("name"), session.name);
    payload.insert(QStringLiteral("uuid"), session.uuid);
    payload.insert(QStringLiteral("api_root"), server.apiRoot.toString());
    payload.insert(QStringLiteral("server_name"), server.serverName);
    return payload;
}

bool AuthlibClient::sessionFromPayload(const QJsonObject &payload, AuthlibSession *out) {
    AuthlibServer server;
    if (!isAuthlibPayload(payload) || !serverFromPayload(payload, &server)) {
        return false;
    }
    AuthlibSession session;
    session.apiRoot = server.apiRoot;
    session.accessToken = payload.value(QStringLiteral("access_token")).toString();
    session.clientToken = payload.value(QStringLiteral("client_token")).toString();
    session.name = payload.value(QStringLiteral("name")).toString();
    session.uuid = payload.value(QStringLiteral("uuid")).toString();
    if (session.accessToken.isEmpty() || session.name.isEmpty() || session.uuid.isEmpty()) {
        return false;
    }
    if (out != nullptr) {
        *out = session;
    }
    return true;
}

bool AuthlibClient::serverFromPayload(const QJsonObject &payload, AuthlibServer *out) {
    AuthlibServer server;
    const QString address = payload.value(QStringLiteral("api_root")).toString();
    if (QUrl(address).scheme() != QLatin1String("https")) return false;
    server.apiRoot = QUrl(normalizeApiRoot(address));
    server.serverName = payload.value(QStringLiteral("server_name")).toString();
    if (!server.apiRoot.isValid() || server.apiRoot.scheme() != QLatin1String("https")) {
        return false;
    }
    if (server.serverName.isEmpty()) {
        server.serverName = server.apiRoot.host();
    }
    if (out != nullptr) {
        *out = server;
    }
    return true;
}

// ============================ Java Agent ============================

QString AuthlibClient::agentVersion() { return QString::fromLatin1(kAgentVersion); }

QString AuthlibClient::agentSha256() { return QString::fromLatin1(kAgentSha256); }

QString AuthlibClient::agentJarPath() {
    return AppPaths::localDataRoot() + QStringLiteral("/authlib-injector/authlib-injector-%1.jar")
                                           .arg(agentVersion());
}

QString AuthlibClient::localAgentJar() {
    const QString path = agentJarPath();
    const QByteArray want = agentSha256().toLatin1();
    // 盘上那份先按哈希认：改过 / 下了一半的文件都不能拿去当 agent。
    QFile existing(path);
    // 先按大小挡一道：盘上那个位置放着一个大文件时（不是我们下的），整份读进内存算哈希
    // 没有任何意义 —— 超过上限的一律当"不是这个版本的 agent"。
    if (!existing.exists() || existing.size() > kMaxAgentBytes || !existing.open(QIODevice::ReadOnly)) {
        return QString();
    }
    const QByteArray digest = QCryptographicHash::hash(existing.readAll(), QCryptographicHash::Sha256).toHex();
    return digest == want ? path : QString();
}

QString AuthlibClient::ensureAgentJar(QNetworkAccessManager *manager, QString *error,
                                      Failure *failure) {
    if (failure != nullptr) {
        *failure = Failure::None;
    }
    const auto fail = [error, failure](const QString &message, Failure kind) {
        if (error != nullptr) {
            *error = message;
        }
        if (failure != nullptr) {
            *failure = kind;
        }
        return QString();
    };

    const QString path = agentJarPath();
    const QByteArray want = agentSha256().toLatin1();
    const QString cached = localAgentJar();
    if (!cached.isEmpty()) {
        return cached;
    }

    // 下载地址是 GitHub 的 release 资源，会 302 到 objects.githubusercontent.com。
    // QNetworkAccessManager 一般会自己跟，但「跟不跟」取决于它的重定向策略，而这条路的
    // 失败样式（一句 HTTP 302）对用户毫无信息量 —— 这里自己跟，最多 3 跳，只收 https。
    QUrl url(QStringLiteral("https://github.com/yushijinhun/authlib-injector/releases/download/v%1/"
                            "authlib-injector-%1.jar")
                 .arg(agentVersion()));
    // 350 KB 的文件：15 秒的默认超时对国内网络偏紧，这里放到 60 秒。
    HttpClient::Reply reply;
    for (int hop = 0; hop < 4; ++hop) {
        reply = HttpClient::send(manager, url, HttpClient::Verb::Get, {}, {}, {}, 60 * 1000,
                                 {}, kMaxAgentBytes, HttpClient::ResponseFormat::Raw);
        if (reply.networkError.isEmpty() && reply.status >= 300 && reply.status < 400) {
            const QByteArray location = headerValue(reply, QByteArrayLiteral("Location"));
            if (!location.isEmpty()) {
                const QUrl next = url.resolved(QUrl(QString::fromUtf8(location)));
                if (next.scheme() != QLatin1String("https")) {
                    return fail(tr("下载 authlib-injector 失败：跳转到了非 HTTPS 地址。"),
                                Failure::Other);
                }
                url = next;
                continue;
            }
        }
        break;
    }
    if (!reply.networkError.isEmpty()) {
        // 下载不下来是网络类（可以重试、可以先沿用现有凭据），不是账号或配置问题。
        return fail(networkFailure(reply, url, tr("下载 authlib-injector 失败")),
                    Failure::Network);
    }
    if (reply.status != 200) {
        return fail(tr("下载 authlib-injector 失败（HTTP %1）。").arg(reply.status), Failure::Network);
    }
    if (reply.raw.size() <= 0 || reply.raw.size() > kMaxAgentBytes) {
        return fail(tr("下载到的 authlib-injector 大小不对。"), Failure::Other);
    }
    const QByteArray digest =
        QCryptographicHash::hash(reply.raw, QCryptographicHash::Sha256).toHex();
    if (digest != want) {
        return fail(tr("下载到的 authlib-injector 校验和不符，已停止使用。"), Failure::Other);
    }

    if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
        return fail(tr("无法创建 authlib-injector 目录。"), Failure::Other);
    }
    // 半截文件绝不能让下一次启动拿去当 agent：先写临时文件，最后一次改名。
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return fail(tr("无法写入 authlib-injector（%1）。").arg(file.errorString()), Failure::Other);
    }
    if (file.write(reply.raw) != reply.raw.size() || !file.commit()) {
        return fail(tr("写入 authlib-injector 失败（%1）。").arg(file.errorString()), Failure::Other);
    }
    return path;
}

QString AuthlibClient::agentArgument(const QString &jarPath, const QUrl &apiRoot) {
    if (jarPath.isEmpty() || !apiRoot.isValid()) {
        return {};
    }
    // agent 的选项就是认证服务器的 API 根（REAME 里 `-javaagent:{jar}={地址}` 那一条）。
    // 路径走 QProcess 的 argv，不经过 shell，所以带空格也不用加引号。
    return QStringLiteral("-javaagent:%1=%2")
        .arg(QDir::toNativeSeparators(jarPath), apiRoot.toString(QUrl::FullyEncoded));
}
