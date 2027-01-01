/**
 * @file MicrosoftLoginTests.cpp
 * @brief 微软登录（设备代码流程）与令牌刷新策略的验证。
 *
 * 这一节只碰认证层：一条本机模拟服务端（127.0.0.1、随机端口）代替 login.microsoftonline.com，
 * 设备代码端点、令牌端点、Xbox/XSTS/Minecraft 那几步全都指到它上面。不联网、不打开浏览器、
 * 不碰用户真实的账号文件（QSettings 由模块入口重定向到临时目录，见 accounts_main.cpp）。
 *
 * 设备代码的节奏（轮询间隔、`slow_down` 的增量）由 EndpointOverrides 压到毫秒级：
 * 产品路径照 RFC 8628 走 5 秒，测试照毫秒走 —— 否则一轮"等代码 → 成功"要跑好几秒。
 */

#include "Support.hpp"
#include "support/RegionScope.hpp"
#include "auth/AccountStore.hpp"
#include "auth/AuthlibClient.hpp"
#include "auth/AuthManager.hpp"
#include "auth/TokenStore.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>

namespace {

/// 设备代码端点 / 令牌端点 / Xbox 那条链共用的假服务端。
///
/// NOTE: 每一发都**按 Content-Length 收全了再答、答完带 `Connection: close`**。理由和
/// Support.hpp 里那个 FakeCurseForgeApi 一样：QNetworkAccessManager 会把连接留着复用，
/// 一个连接上只答一发的写法在第二发上会一声不响地不答，那一发就得等满 15 秒超时。
struct MockLoginServer {
    QTcpServer server;
    QByteArray deviceCodeBody =
        QByteArrayLiteral("{\"device_code\":\"dc-1\",\"user_code\":\"ABCD-1234\","
                          "\"verification_uri\":\"https://example.invalid/device\","
                          "\"expires_in\":900,\"interval\":5}");
    /// `/token` 的答复，按到达次序取（比脚本长的按最后一条算）。
    /// 空的那一条 = **不回正文、直接断开**，客户端看到的就是网络错误。
    QList<QByteArray> tokenBodies;
    QList<int> tokenStatuses;  ///< 与 tokenBodies 一一对应；缺省 400
    int deviceCodeHits = 0;
    int profileStatus = 200;
    int entitlementHits = 0;
    int entitlementStatus = 200;
    bool entitlementHasSession = false;
    QByteArray entitlementBody = R"({"items":[]})";
    QByteArray profileBody = R"({"id":"11111111111111111111111111111111","name":"Alice"})";
    /// `/devicecode` 的答复延迟多少毫秒（默认 0 = 立刻答）。
    ///
    /// 用它演"申请代码的那一发还在路上，这一轮就被取消 / 被新一轮替换"：那一发是**同步**
    /// 等的（sendJson 里是内嵌事件循环），所以等待期间定时器和别的信号照样跑得到。
    int deviceCodeDelayMs = 0;
    int tokenHits = 0;
    int totalHits = 0;                     ///< 每一发请求（不管哪条路径）都算一次
    int xstsHits = 0;                      ///< /xsts 被问了几次
    int xstsFailures = 0;                  ///< 还要让前几发 /xsts 直接断开（演瞬时失败）
    QList<QByteArray> deviceCodeRequests;  ///< 每一发申请代码的请求体（原样字节）
    QStringList tokenDeviceCodes;          ///< 每一发轮询带的 device_code
    QList<qint64> tokenTimes;              ///< 每一发轮询到达的时刻（毫秒）

    bool start() {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (QTcpSocket *sock = server.nextPendingConnection()) {
                sock->setParent(&server);
                QObject::connect(sock, &QTcpSocket::readyRead, sock,
                                 [this, sock] { onReadyRead(sock); });
                QObject::connect(sock, &QTcpSocket::disconnected, sock, &QTcpSocket::deleteLater);
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    QString baseUrl() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    }

    void setTokenScript(const QList<QByteArray> &bodies, const QList<int> &statuses = {}) {
        tokenBodies = bodies;
        tokenStatuses = statuses;
        // 换脚本 = 换一场戏，从第一发重新数（否则上一场问过几发会把这一场挤到脚本外）。
        tokenHits = 0;
    }

    static void reply(QTcpSocket *sock, int status, const QByteArray &body) {
        sock->write(QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' ' +
                    (status == 200 ? QByteArrayLiteral("OK") : QByteArrayLiteral("Bad Request")) +
                    QByteArrayLiteral("\r\nContent-Type: application/json\r\nContent-Length: ") +
                    QByteArray::number(body.size()) +
                    QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + body);
        sock->disconnectFromHost();
    }

    void onReadyRead(QTcpSocket *sock) {
        QByteArray buffer = sock->property("buffer").toByteArray() + sock->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            sock->setProperty("buffer", buffer);
            return;
        }
        int length = 0;
        for (const QByteArray &line : buffer.left(headerEnd).split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.toLower().startsWith("content-length:")) {
                length = trimmed.mid(15).trimmed().toInt();
            }
        }
        const QByteArray rest = buffer.mid(headerEnd + 4);
        if (rest.size() < length) {
            sock->setProperty("buffer", buffer);
            return;
        }
        sock->setProperty("buffer", QByteArray());
        const QByteArray path = buffer.left(buffer.indexOf("\r\n")).split(' ').value(1);
        const QByteArray body = rest.left(length);
        ++totalHits;

        if (path == "/devicecode") {
            ++deviceCodeHits;
            deviceCodeRequests << body;
            if (deviceCodeDelayMs > 0) {
                // 晚点再答。socket 用 QPointer 看着：调用方可能在等待期间就把连接放掉了。
                QPointer<QTcpSocket> socket(sock);
                const QByteArray payload = deviceCodeBody;
                QTimer::singleShot(deviceCodeDelayMs, &server, [socket, payload] {
                    if (socket) {
                        reply(socket, 200, payload);
                    }
                });
                return;
            }
            reply(sock, 200, deviceCodeBody);
            return;
        }
        if (path == "/token") {
            const int index = tokenHits;
            ++tokenHits;
            tokenTimes << QDateTime::currentMSecsSinceEpoch();
            tokenDeviceCodes << formValue(body, "device_code");
            if (index >= tokenBodies.size() || tokenBodies.at(index).isEmpty()) {
                // 脚本用完了 / 这一条就是要"网络错误"：不回，直接断。
                sock->disconnectFromHost();
                return;
            }
            reply(sock, tokenStatuses.value(index, 400), tokenBodies.at(index));
            return;
        }
        if (path == "/xbl") {
            reply(sock, 200,
                  QByteArrayLiteral("{\"Token\":\"xbl-tok\",\"DisplayClaims\":{\"xui\":[{\"uhs\":\"u123\"}]}}"));
            return;
        }
        if (path == "/xsts") {
            ++xstsHits;
            if (xstsFailures > 0) {
                --xstsFailures;
                // 不回正文、直接断开：客户端看到的是网络错误（重试那一层该认出它）。
                sock->disconnectFromHost();
                return;
            }
            reply(sock, 200,
                  QByteArrayLiteral("{\"Token\":\"xsts-tok\",\"DisplayClaims\":{\"xui\":[{\"uhs\":\"u123\"}]}}"));
            return;
        }
        if (path == "/mc") {
            reply(sock, 200, QByteArrayLiteral("{\"access_token\":\"mc-device\",\"expires_in\":86400}"));
            return;
        }
        if (path == "/entitlements/mcstore") {
            ++entitlementHits;
            entitlementHasSession = buffer.startsWith("GET ") &&
                                    buffer.left(headerEnd).toLower().contains("authorization: bearer mc-device");
            reply(sock, entitlementStatus, entitlementBody);
            return;
        }
        if (path == "/profile") {
            reply(sock, profileStatus, profileBody);
            return;
        }
        reply(sock, 404, QByteArrayLiteral("{}"));
    }

    /// 从 form-urlencoded 的正文里取一个字段（百分号解码回来）。
    static QString formValue(const QByteArray &body, const char *key) {
        for (const QByteArray &pair : body.split('&')) {
            const int equals = pair.indexOf('=');
            if (equals > 0 && pair.left(equals) == QByteArray(key)) {
                return QUrl::fromPercentEncoding(pair.mid(equals + 1));
            }
        }
        return QString();
    }

    AuthManager::EndpointOverrides overrides(int pollIntervalMs, int slowDownStepMs) const {
        AuthManager::EndpointOverrides value;
        value.oauthDeviceCodeUrl = baseUrl() + QStringLiteral("/devicecode");
        value.oauthTokenUrl = baseUrl() + QStringLiteral("/token");
        value.xboxLiveAuthUrl = baseUrl() + QStringLiteral("/xbl");
        value.xstsAuthUrl = baseUrl() + QStringLiteral("/xsts");
        value.minecraftLoginUrl = baseUrl() + QStringLiteral("/mc");
        value.minecraftProfileUrl = baseUrl() + QStringLiteral("/profile");
        value.clientId = QStringLiteral("test-client-id");
        value.deviceCodePollIntervalMs = pollIntervalMs;
        value.deviceCodeSlowDownStepMs = slowDownStepMs;
        return value;
    }
};

/// 把 AuthManager 发出来的东西记下来，并能在等结果时把事件循环叫醒。
struct LoginProbe {
    QStringList succeeded;
    QStringList failed;
    QStringList started;
    /// 每一组设备代码长这样：`userCode|verificationUri|expiresInSecs`。
    QStringList deviceCodes;
    QEventLoop *loop = nullptr;

    void attach(AuthManager &auth) {
        QObject::connect(&auth, &AuthManager::loginStarted, &auth,
                         [this] { started << QStringLiteral("started"); });
        QObject::connect(&auth, &AuthManager::deviceCodeReady, &auth,
                         [this](const QString &code, const QUrl &uri, int secs) {
                             deviceCodes << QStringLiteral("%1|%2|%3")
                                                .arg(code, uri.toString())
                                                .arg(secs);
                         });
        QObject::connect(&auth, &AuthManager::loginSucceeded, &auth,
                         [this](const QString &name) {
                             succeeded << name;
                             if (loop != nullptr) loop->quit();
                         });
        QObject::connect(&auth, &AuthManager::loginFailed, &auth,
                         [this](const QString &message) {
                             failed << message;
                             if (loop != nullptr) loop->quit();
                         });
    }

    int outcomes() const { return int(succeeded.size() + failed.size()); }
};

/// 等这一轮给出结果（成功或失败），超时也返回 —— 超时本身就是一条要断言的失败。
void waitOneRound(AuthManager &auth, LoginProbe &probe, int timeoutMs = 8000) {
    if (!auth.loginInFlight() || probe.outcomes() > 0) {
        return;
    }
    QEventLoop loop;
    probe.loop = &loop;
    QTimer guard;
    guard.setSingleShot(true);
    QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
    guard.start(timeoutMs);
    loop.exec();
    probe.loop = nullptr;
}

/// 让事件循环转一会儿（"取消之后再也没有请求"那一条要等够几个轮询间隔）。
void spinFor(int milliseconds) {
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}

void clearCachedCredentials() {
    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
#ifdef Q_OS_LINUX
    QSettings().remove(QStringLiteral("MicrosoftAccountRecovery"));
    QSettings().remove(QStringLiteral("OfflineAccounts"));
#endif
}

/// 账号列表里这个账号那份副本的 refresh_token（列表里没有这个人就空串）。
QString listedRefreshToken(const QString &uuid) {
    const QJsonArray accounts =
        TokenStore::readJson(TokenStore::accountsKey()).value(QStringLiteral("accounts")).toArray();
    for (const QJsonValue &value : accounts) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("uuid")).toString() == uuid) {
            return item.value(QStringLiteral("microsoft"))
                .toObject()
                .value(QStringLiteral("refresh_token"))
                .toString();
        }
    }
    return QString();
}

QByteArray pendingBody() {
    return QByteArrayLiteral("{\"error\":\"authorization_pending\","
                             "\"error_description\":\"AADSTS70016: pending\"}");
}

QByteArray oauthErrorBody(const char *code, const char *description) {
    return QByteArrayLiteral("{\"error\":\"") + code +
           QByteArrayLiteral("\",\"error_description\":\"") + description + QByteArrayLiteral("\"}");
}

QByteArray successBody(const char *refreshToken) {
    return QByteArrayLiteral("{\"access_token\":\"ms-device\",\"refresh_token\":\"") +
           refreshToken + QByteArrayLiteral("\",\"expires_in\":3600}");
}

/// 一条脚本反复答同一个答复（"一直 pending 到底"那种戏：这一轮要由取消或本地到期收尾，
/// 不是被脚本用光 —— 脚本用光在 MockLoginServer 里是"网络错误"）。
void setRepeatedTokenScript(MockLoginServer &mock, const QByteArray &body, int status, int count) {
    QList<QByteArray> bodies;
    QList<int> statuses;
    for (int i = 0; i < count; ++i) {
        bodies << body;
        statuses << status;
    }
    mock.setTokenScript(bodies, statuses);
}

}  // namespace

#ifdef Q_OS_LINUX
void runFreshMicrosoftLoginTest() {
    MockLoginServer mock;
    const bool listening = mock.start();
    check(listening, "Fresh Microsoft sign-in has an isolated local service");
    if (!listening) return;
    mock.setTokenScript({successBody("rt-fresh-profile")}, {200});
    AuthManager::setEndpointOverridesForTest(mock.overrides(40, 40));
    AuthManager auth;
    LoginProbe probe;
    probe.attach(auth);
    check(!AccountStore::hasAccountsToUnlock() && auth.loginMicrosoft() && probe.deviceCodes.size() == 1,
          "A fresh profile opens Microsoft authorization without any saved account");
    waitOneRound(auth, probe);
    check(probe.succeeded == QStringList{QStringLiteral("Alice")} && probe.failed.isEmpty() &&
              auth.loggedIn() && AccountStore::contains(AccountStore::activeUuid()) &&
              TokenStore::rawValue(TokenStore::microsoftKey()).startsWith("WTFML-PROTECTED-1\nWTFML-GCM-1\n"),
          "The first completed Microsoft login creates protected storage and an active account",
          probe.failed.join(QLatin1Char(',')));
    AuthManager::setEndpointOverridesForTest({});
    clearCachedCredentials();
}
#endif

void runMicrosoftLoginTests() {
    section("ZA. 微软登录的构建配置");

    if (!AuthManager::loginConfigurationError().isEmpty()) {
        AuthManager auth;
        QString failure;
        int failures = 0;
        QObject::connect(&auth, &AuthManager::loginFailed, &auth, [&](const QString &message) {
            failure = message;
            ++failures;
        });
        check(!auth.loginMicrosoft() && !auth.loginInFlight(),
              "ZA0 缺少登录构建配置时拒绝开启授权，不进入等待状态");
        check(failures == 1 && failure == AuthManager::loginConfigurationError(),
              "ZA0 同步给出一次可读的配置错误，界面可以恢复按钮");
        const RegionScope region(u"US");
        check(AuthManager::loginConfigurationError().contains(QStringLiteral("支持微软登录的版本")),
              "ZA0 受限地区未验证账号时，缺少配置的版本提示使用支持微软登录的版本");
    }

    // ---- ZB. 按需刷新策略（6 小时窗口）、失败分类与「需要重新登录」状态 ----
    section("ZB. 凭据按需刷新策略与失败分类");
    {
        using Kind = AuthManager::RefreshFailureKind;
        check(AuthManager::classifyRefreshFailure(-1, QStringLiteral("Connection refused")) == Kind::Network &&
                  AuthManager::classifyRefreshFailure(0, QString()) == Kind::Network &&
                  AuthManager::classifyRefreshFailure(429, QString()) == Kind::Network &&
                  AuthManager::classifyRefreshFailure(503, QString()) == Kind::Network &&
                  AuthManager::classifyRefreshFailure(400, QString(), QStringLiteral("temporarily_unavailable")) ==
                      Kind::Network,
              "ZB1 网络超时/连接失败/429/5xx 分类为 Network");
        check(AuthManager::classifyRefreshFailure(400, QString(), QStringLiteral("invalid_grant")) ==
                      Kind::ReloginRequired &&
                  AuthManager::classifyRefreshFailure(400, QString(), QStringLiteral("interaction_required")) ==
                      Kind::ReloginRequired &&
                  AuthManager::classifyRefreshFailure(401, QString()) == Kind::ReloginRequired,
              "ZB1 invalid_grant / interaction_required / 401 分类为 ReloginRequired");
        check(AuthManager::classifyRefreshFailure(403, QString()) == Kind::Other &&
                  AuthManager::classifyRefreshFailure(404, QString()) == Kind::Other,
              "ZB1 403/404 等非网络/非刷新失效错误分类为 Other");
    }

    // 搭建本机模拟认证服务，验证真实 HTTP 刷新链
    {
        MockLoginServer mock;
        check(mock.start(), "ZB2 本机模拟认证服务启动成功");
        mock.setTokenScript({successBody("rt-new")}, {200});
        AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));

        const QString uuidA = QStringLiteral("11111111111111111111111111111111");
        const QString uuidB = QStringLiteral("22222222222222222222222222222222");
        clearCachedCredentials();

        const auto seedAccount = [](const QString &uuid, const QString &name,
                                    const QString &mcToken, int secsLeft) {
            QJsonObject ms{{QStringLiteral("access_token"), QStringLiteral("ms-") + name},
                           {QStringLiteral("refresh_token"), QStringLiteral("rt-") + name}};
            QJsonObject mc{{QStringLiteral("access_token"), mcToken},
                           {QStringLiteral("expires_at"),
                            QDateTime::currentDateTimeUtc().addSecs(secsLeft).toString(Qt::ISODate)},
                           {QStringLiteral("name"), name},
                           {QStringLiteral("uuid"), uuid}};
            if (!TokenStore::writeJson(TokenStore::microsoftKey(), ms) ||
                !TokenStore::writeJson(TokenStore::minecraftKey(), mc)) {
                return false;
            }
#ifdef Q_OS_LINUX
            // 测试前一段可能仍选中离线账号。模拟在线登录时也要选中在线槽。
            if (!AccountStore::selectOnlineSlot(uuid)) return false;
#endif
            return AccountStore::captureActive();
        };

        // 1) 剩余 > 6 小时：不刷新、0 个请求
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-fresh"),
                          AuthManager::tokenRefreshWindowSecs + 3600),
              "ZB2 准备剩余 > 6h 的账号 Alice");
        AuthManager auth;
        QString err;
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-fresh") && mock.totalHits == 0 &&
                  auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::None,
              "ZB2 剩余 > 6h 时直接返回旧令牌且不发网络请求", err);

        // 2) 剩余 < 6 小时（但未过期，例如剩 5 小时）：触发刷新
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-expiring"),
                          AuthManager::tokenRefreshWindowSecs - 3600),
              "ZB3 准备剩余 5h（< 6h 但未过期）的账号 Alice");
        mock.totalHits = 0;
        err.clear();
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-device") && mock.totalHits == 5 &&
                  !auth.needsRelogin() && !AccountStore::needsRelogin(uuidA),
              "ZB3 剩余 < 6h 时按统一策略触发完整链刷新（令牌 + XBL + XSTS + MC + 档案）", err);

        // 3) 网络不通（关闭端口）+ 盘上令牌还剩 30 分钟：沿用现有令牌，不降级成离线
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-keep-local"), 1800),
              "ZB4 准备剩余 30 分钟的账号 Alice");
        QTcpServer deadPort;
        check(deadPort.listen(QHostAddress::LocalHost, 0), "ZB4 分配一个临时关闭端口");
        const quint16 closedPort = deadPort.serverPort();
        deadPort.close();
        AuthManager::EndpointOverrides deadOverrides = mock.overrides(50, 50);
        deadOverrides.oauthTokenUrl = QStringLiteral("http://127.0.0.1:%1/token").arg(closedPort);
        AuthManager::setEndpointOverridesForTest(deadOverrides);
        err.clear();
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-keep-local") && !err.isEmpty() &&
                  auth.usedExistingToken() &&
                  auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::Network &&
                  !auth.needsRelogin() && !AccountStore::needsRelogin(uuidA) && auth.loggedIn(),
              "ZB4 刷新失败（网络）且令牌未过期：沿用现有令牌，不置需要重新登录", err);
        check(err.contains(QStringLiteral("代理")) && err.contains(QStringLiteral("127.0.0.1")) &&
                  !err.contains(QStringLiteral("Connection refused")),
              "ZB4 网络失败给的是中文 + 主机名 + 代理提示，不端 Qt 的英文原文", err);

        // 3b) 同样断网，但令牌已经过期：没有可沿用的，按失败交回
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-expired"), -60),
              "ZB4b 准备已过期的账号 Alice");
        err.clear();
        check(auth.loadSavedToken(&err).isEmpty() && !err.isEmpty() && !auth.usedExistingToken() &&
                  auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::Network &&
                  !auth.needsRelogin() && !AccountStore::needsRelogin(uuidA) &&
                  auth.savedAccessToken() == QStringLiteral("mc-expired"),
              "ZB4b 令牌已过期且刷新失败：按 Network 交回，不置需要重新登录", err);

        // 4) 微软返回 invalid_grant：分类为 ReloginRequired，标记「需要重新登录」，切走再切回仍保留
        AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));
        int reloginChanges = 0;  // 标记真变化才发 needsReloginChanged()，账号页靠它刷新列表
        QObject::connect(&auth, &AuthManager::needsReloginChanged, &auth, [&reloginChanges] { ++reloginChanges; });
        mock.setTokenScript({oauthErrorBody("invalid_grant", "AADSTS70000: expired refresh token")}, {400});
        err.clear();
        SavedAccount foundA;
        check(auth.loadSavedToken(&err).isEmpty() &&
                  auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::ReloginRequired &&
                  auth.needsRelogin() && AccountStore::needsRelogin(uuidA) &&
                  AccountStore::find(uuidA, &foundA) && foundA.needsRelogin,
              "ZB5 invalid_grant 分类为 ReloginRequired 并持久化「需要重新登录」状态", err);
        check(reloginChanges == 1, "ZB5 打上标记发一次 needsReloginChanged()", QString::number(reloginChanges));

        // 添加另一个健康账号 B 并切过去；再切回 A 时应恢复「需要重新登录」查询结果
        check(seedAccount(uuidB, QStringLiteral("Bob"), QStringLiteral("mc-bob"), 86400),
              "ZB5 准备健康账号 Bob");
        auth.reloadStoredAccount();
        check(!auth.needsRelogin() && !AccountStore::needsRelogin(uuidB) &&
                  AccountStore::needsRelogin(uuidA),
              "ZB5 切到 Bob 后 AuthManager::needsRelogin() 为 false，Alice 仍保持标记");
        check(AccountStore::activate(uuidA), "ZB5 切回 Alice");
        auth.reloadStoredAccount();
        check(auth.needsRelogin() && AccountStore::needsRelogin(uuidA),
              "ZB5 切回 Alice 并 reloadStoredAccount() 后仍能查出需要重新登录");

        // 5) 再次刷新成功（模拟重新登录 / 续期恢复）：清除「需要重新登录」标记
        mock.setTokenScript({successBody("rt-new")}, {200});
        err.clear();
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-device") &&
                  !auth.needsRelogin() && !AccountStore::needsRelogin(uuidA) &&
                  AccountStore::find(uuidA, &foundA) && !foundA.needsRelogin,
              "ZB6 重新刷新成功后清除「需要重新登录」状态", err);
        check(reloginChanges == 2, "ZB6 清掉标记再发一次 needsReloginChanged()", QString::number(reloginChanges));

        // 6) XSTS 头一发被掐断：重试一次就成功（单发不重试的话整趟刷新就没了）
        AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-retry"), 1800),
              "ZB7 准备剩余 30 分钟的账号 Alice");
        mock.setTokenScript({successBody("rt-new")}, {200});
        mock.xstsHits = 0;
        mock.xstsFailures = 1;
        err.clear();
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-device") && mock.xstsHits == 2,
              "ZB7 XSTS 头一发断连之后重试成功", err);
        mock.xstsFailures = 0;

        // 7) 微软那一步换新成功、链断在 XSTS：账号列表里那份 refresh_token 要跟着换成新的
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-chain-fail"), 1800),
              "ZB8 准备剩余 30 分钟的账号 Alice");
        mock.setTokenScript({successBody("rt-rotated")}, {200});
        mock.xstsFailures = 99;  // 链永远走不完
        err.clear();
        check(auth.loadSavedToken(&err) == QStringLiteral("mc-chain-fail") && !err.isEmpty() &&
                  auth.usedExistingToken() &&
                  auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::Network,
              "ZB8 链断在 XSTS：沿用现有令牌", err);
        mock.xstsFailures = 0;
        check(listedRefreshToken(uuidA) == QStringLiteral("rt-rotated"),
              "ZB8 微软那份换新之后，账号列表里的 refresh_token 跟着更新",
              listedRefreshToken(uuidA));

        // 8) 切走再切回：活动槽里那张更新的 refresh_token 要先进列表，不能被旧的那张盖回去
        check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-switch"), 86400),
              "ZB9 准备账号 Alice");
        check(TokenStore::writeJson(
                  TokenStore::microsoftKey(),
                  QJsonObject{{QStringLiteral("access_token"), QStringLiteral("ms-new")},
                              {QStringLiteral("refresh_token"), QStringLiteral("rt-newer")}}),
              "ZB9 活动槽换成一张更新的 refresh_token（刷新到一半失败的那种状态）");
        check(AccountStore::activate(uuidB), "ZB9 切到 Bob");
        check(AccountStore::activate(uuidA), "ZB9 切回 Alice");
        check(listedRefreshToken(uuidA) == QStringLiteral("rt-newer") &&
                  TokenStore::readJson(TokenStore::microsoftKey())
                          .value(QStringLiteral("refresh_token"))
                          .toString() == QStringLiteral("rt-newer"),
              "ZB9 切回来之后活动槽与列表里都是那张新的", listedRefreshToken(uuidA));

        check(mock.entitlementHits == 0, "大陆登录和刷新不新增权益请求");
        clearCachedCredentials();
        check(AccountStore::addOffline(QStringLiteral("LocalUser")), "大陆可以直接使用离线账号");
        const QString local = AccountStore::activeUuid();
        check(!RegionPolicy::restrictedFor(u"CN") && !RegionPolicy::restrictedFor(u"cn"),
              "大陆地区码不区分大小写");
#ifdef Q_OS_LINUX
        check(!RegionPolicy::restrictedForLocale(u"zh_CN.UTF-8") &&
                  !RegionPolicy::restrictedForLocale(u"en_CN@custom") &&
                  RegionPolicy::restrictedForLocale(u"zh_TW.UTF-8") &&
                  RegionPolicy::restrictedForLocale(u"zh") &&
                  RegionPolicy::restrictedForLocale(u"C.UTF-8") &&
                  RegionPolicy::restrictedForLocale(u"en_US.UTF-8@foo_CN"),
              "Linux 仅按区域设置的显式地区判断，不使用语言、编码或修饰符");
#endif
        for (const auto *country : {u"HK", u"MO", u"TW", u"US", u"XX", u"001", u"", u"zh-CN"}) {
            const RegionScope region(country);
            check(!AccountStore::offlineRestriction().isEmpty() && AccountStore::activeUuid().isEmpty() &&
                      !AccountStore::activate(local) && !AccountStore::addOffline(QStringLiteral("OtherUser")) &&
                      AccountStore::accounts().size() == 1,
                  "非大陆或未知地区不恢复、切换或新建离线账号，保留原记录", QString::fromUtf16(country));
        }
        check(AccountStore::activeUuid() == local, "切回大陆后原离线选择仍在");
        const auto thirdPartyFor = [](const QString &uuid) {
            return AuthlibClient::payload(
                {QUrl(QStringLiteral("https://example.invalid/")), QStringLiteral("Test")},
                {QStringLiteral("third-party"), QStringLiteral("client"), QStringLiteral("Bob"), uuid});
        };
        const auto refresh = [&](int status, const QByteArray &body) {
            err.clear();
            mock.setTokenScript({successBody("rt-renewed")}, {200});
            mock.entitlementStatus = status;
            mock.entitlementBody = body;
            auth.reloadStoredAccount();
            return auth.refreshMinecraftToken(&err);
        };
        {
            const RegionScope region(u"US");
            check(seedAccount(uuidA, QStringLiteral("Alice"), QStringLiteral("mc-old"), 10) &&
                      !AccountStore::offlineRestriction().isEmpty(),
                  "旧缓存有游戏档案但没有验证记录，不能开启离线账号");
            check(refresh(503, "{}") && mock.entitlementHits == 1 && mock.entitlementHasSession &&
                      !AccountStore::offlineRestriction().isEmpty(),
                  "权益服务暂不可用时保留在线登录，首次验证不放行", err);
            check(refresh(200, R"({"items":[{"name":"game_minecraft"},{}]})") &&
                      !AccountStore::offlineRestriction().isEmpty(),
                  "权益列表含损坏的条目时不授予新资格", err);
            check(refresh(200, R"({"items":[{"name":"game_minecraft_bedrock"}]})") &&
                      !AccountStore::activate(local) && AccountStore::activeUuid() == uuidA,
                  "其他版权益不解锁离线账号，拒绝切换后当前身份不变");
            check(refresh(200, R"({"items":[{"name":"game_minecraft"}]})") &&
                      AccountStore::offlineRestriction().isEmpty(),
                  "微软档案和 Java 版权益验证通过后可使用离线账号", err);
            check(refresh(503, "{}") && AccountStore::offlineRestriction().isEmpty(),
                  "临时服务失败保留该账号上次成功验证结果");
            check(refresh(200, R"({"items":[{}]})") && AccountStore::offlineRestriction().isEmpty() &&
                      refresh(200, R"({"error":"unavailable","items":[]})") &&
                      AccountStore::offlineRestriction().isEmpty(),
                  "损坏的权益条目或错误答复不能撤销已验证资格", err);
            AuthManager::setEndpointOverridesForTest(deadOverrides);
            check(!auth.refreshMinecraftToken(&err) &&
                      auth.lastRefreshFailureKind() == AuthManager::RefreshFailureKind::Network &&
                      AccountStore::offlineRestriction().isEmpty(),
                  "微软刷新端点断网时保留已验证资格");
            AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));
            check(refresh(200, R"({"items":[]})") && !AccountStore::offlineRestriction().isEmpty(),
                  "服务明确返回无权益时恢复限制");
            check(refresh(200, R"({"items":[{"name":"product_minecraft"}]})") &&
                      AccountStore::offlineRestriction().isEmpty(), "Java 版产品权益也有效");
            // 新账号走设备代码登录，和主窗口一样在登录成功后把活动凭据收入列表。
            mock.profileBody = R"({"id":"22222222222222222222222222222222","name":"Bob"})";
            mock.setTokenScript({successBody("rt-bob")}, {200});
            AuthManager second;
            LoginProbe probe;
            probe.attach(second);
            const int beforeLogin = mock.entitlementHits;
            check(second.loginMicrosoft(), "启动第二个微软账号的设备代码登录");
            waitOneRound(second, probe);
            check(probe.succeeded == QStringList{QStringLiteral("Bob")} &&
                      mock.entitlementHits == beforeLogin + 1 && AccountStore::captureActive() &&
                      AccountStore::activeUuid() == uuidB && AccountStore::contains(uuidA),
                  "设备代码登录也查询权益，两个微软账号分别保存验证记录");
            const int hits = mock.totalHits;
            check(AccountStore::logout() && AccountStore::activate(local) &&
                      AccountStore::addOffline(QStringLiteral("OtherUser")) &&
                      !AccountStore::activeUuid().isEmpty() && mock.totalHits == hits,
                  "已验证账号只需保留在本机，退出后也能断网新建、切换并恢复离线身份");
            const QString other = AccountStore::activeUuid();
            check(AccountStore::remove(uuidA) && AccountStore::activeUuid() == other &&
                      AccountStore::offlineRestriction().isEmpty() && mock.totalHits == hits,
                  "移除一个已验证账号后，另一个仍允许继续使用当前离线身份");
            err.clear();
            check(!AccountStore::addAuthlib(thirdPartyFor(uuidB), &err) && !err.isEmpty() &&
                      AccountStore::activeUuid() == other && AccountStore::offlineRestriction().isEmpty() &&
                      listedRefreshToken(uuidB) == QStringLiteral("rt-bob") && mock.totalHits == hits,
                  "第三方角色与已保存的微软账号同 UUID 时保留离线选择和微软凭据");
            err.clear();
            check(AccountStore::remove(uuidB) && AccountStore::activeUuid().isEmpty() &&
                      AccountStore::contains(local) && !AccountStore::activate(local, &err) && !err.isEmpty() &&
                      !AccountStore::addOffline(QStringLiteral("LockedUser")) && mock.totalHits == hits,
                  "删除最后一个已验证账号立即撤销离线选择并保留离线记录");
        }
        check(AccountStore::activeUuid().isEmpty() && AccountStore::activate(local),
              "删除最后一个已验证账号后没有遗留自动恢复的选择");
        {
            const RegionScope region(u"HK");
            auto thirdParty = thirdPartyFor(uuidB);
            thirdParty.insert(AccountStore::javaEntitlementField, true);
            const int hits = mock.totalHits;
            check(AccountStore::addAuthlib(thirdParty) && AccountStore::isAuthlib(uuidB) &&
                      !AccountStore::offlineRestriction().isEmpty() && !AccountStore::activate(local),
                  "第三方账号即使带有相同 UUID 和权益字段也不能授予离线资格");
            check(!AccountStore::acceptsIdentity(uuidB, {}, &err) && AccountStore::isAuthlib(uuidB),
                  "同 UUID 的微软账号不能直接覆盖第三方身份");
            check(AccountStore::remove(uuidB) &&
                      seedAccount(uuidB, QStringLiteral("Bob"), QStringLiteral("mc-old"), 10) &&
                      !AccountStore::isAuthlib(uuidB) && !AccountStore::offlineRestriction().isEmpty() &&
                      !AccountStore::addOffline(QStringLiteral("LockedUser")) && mock.totalHits == hits,
                  "同 UUID 的微软账号不会继承第三方凭据上的权益字段");
        }
        {
            // 三种身份共用同一 UUID，确认拒绝替换发生在清除活动凭据之前。
            const RegionScope region(u"US");
            clearCachedCredentials();
            const QString name = QStringLiteral("SharedId");
            const QString shared = AccountStore::offlineUuidFor(name);
            mock.profileBody = QJsonDocument(QJsonObject{{QStringLiteral("id"), shared},
                                                        {QStringLiteral("name"), name}}).toJson();
            check(seedAccount(shared, name, QStringLiteral("mc-shared"), 10) &&
                      refresh(200, R"({"items":[{"name":"game_minecraft"}]})") &&
                      AccountStore::offlineRestriction().isEmpty(),
                  "准备与离线角色同 UUID 的已验证微软账号", err);
            const auto ms = TokenStore::rawValue(TokenStore::microsoftKey());
            const auto mc = TokenStore::rawValue(TokenStore::minecraftKey());
            const auto protectedAccountIntact = [&] {
                return !ms.isEmpty() && !mc.isEmpty() && AccountStore::activeUuid() == shared &&
                       TokenStore::rawValue(TokenStore::microsoftKey()) == ms &&
                       TokenStore::rawValue(TokenStore::minecraftKey()) == mc &&
                       listedRefreshToken(shared) == QStringLiteral("rt-renewed") &&
                       AccountStore::offlineRestriction().isEmpty();
            };
            err.clear();
            check(!AccountStore::addOffline(name, &err) && !err.isEmpty() && protectedAccountIntact(),
                  "添加同 UUID 的离线账号不能替换已验证微软账号或清空活动凭据");
            err.clear();
            check(!AccountStore::addAuthlib(thirdPartyFor(shared), &err) && !err.isEmpty() &&
                      protectedAccountIntact(),
                  "添加同 UUID 的第三方账号不能替换已验证微软账号或清空活动凭据");
            check(AccountStore::addAuthlib(thirdPartyFor(uuidA)), "不同 UUID 的第三方角色可正常添加");
            const auto original = TokenStore::rawValue(TokenStore::minecraftKey());
            err.clear();
            check(!AccountStore::addAuthlib(thirdPartyFor(shared), &err) && !err.isEmpty() &&
                      AccountStore::activeUuid() == uuidA &&
                      TokenStore::rawValue(TokenStore::minecraftKey()) == original &&
                      listedRefreshToken(shared) == QStringLiteral("rt-renewed"),
                  "第三方切换到已验证微软账号的 UUID 时保留原第三方角色和微软凭据");
            err.clear();
            check(TokenStore::writeJson(TokenStore::minecraftKey(), thirdPartyFor(shared)) &&
                      !AccountStore::captureActive(&err) && !err.isEmpty() &&
                      listedRefreshToken(shared) == QStringLiteral("rt-renewed") &&
                      AccountStore::offlineRestriction().isEmpty(),
                  "直接保存同 UUID 的第三方凭据也不能覆盖已验证的微软账号");
            check(TokenStore::writeRaw(TokenStore::minecraftKey(), original), "恢复第三方角色凭据");
            {
                const RegionScope mainland(u"CN");
                check(!AccountStore::addAuthlib(thirdPartyFor(shared)) && !AccountStore::isAuthlib(shared) &&
                          AccountStore::activeUuid() == uuidA && listedRefreshToken(shared) == QStringLiteral("rt-renewed"),
                      "大陆地区同样保留同 UUID 的微软账号");
            }
            check(AccountStore::offlineRestriction().isEmpty() && AccountStore::remove(shared) &&
                      !AccountStore::offlineRestriction().isEmpty(), "移除已验证微软账号后第三方账号不具有离线资格");
        }
        AuthManager::setEndpointOverridesForTest({});
        clearCachedCredentials();
    }

    // ---- ZC. 设备代码流程：申请代码、轮询、失败分类、取消 ----
    section("ZC. 微软登录设备代码流程");
    {
        MockLoginServer mock;
        check(mock.start(), "ZC0 本机模拟登录服务启动成功");
        clearCachedCredentials();

        // 1) pending、pending、成功：loginSucceeded 发出，refresh_token 落盘
        {
            mock.deviceCodeHits = 0;
            mock.tokenHits = 0;
            mock.deviceCodeRequests.clear();
            mock.tokenDeviceCodes.clear();
            mock.tokenTimes.clear();
            mock.setTokenScript({pendingBody(), pendingBody(), successBody("rt-device")},
                                {400, 400, 200});
            AuthManager::setEndpointOverridesForTest(mock.overrides(40, 120));

            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC1 登录流程开得起来");
            check(probe.started.size() == 1 && probe.deviceCodes.size() == 1 &&
                      probe.deviceCodes.first() ==
                          QStringLiteral("ABCD-1234|https://example.invalid/device|900"),
                  "ZC1 先发 loginStarted，再带出 user_code / 验证页 / 有效期",
                  probe.deviceCodes.join(QLatin1Char(',')));
            check(auth.loginInFlight(), "ZC1 拿到代码后处于等待状态（轮询已排上）");
            check(!mock.deviceCodeRequests.isEmpty() &&
                      mock.deviceCodeRequests.first().contains("client_id=test-client-id") &&
                      mock.deviceCodeRequests.first().contains("offline_access") &&
                      mock.deviceCodeRequests.first().contains("XboxLive.signin"),
                  "ZC1 申请代码提交了 client_id 与 XboxLive.signin offline_access",
                  QString::fromLatin1(mock.deviceCodeRequests.value(0)));

            waitOneRound(auth, probe);
            check(probe.succeeded == QStringList{QStringLiteral("Alice")} &&
                      probe.failed.isEmpty(),
                  "ZC1 两发 pending 之后成功，发出 loginSucceeded",
                  probe.failed.join(QLatin1Char(',')));
            check(mock.tokenHits == 3, "ZC1 令牌端点一共问到 3 次（两发 pending + 一发成功）",
                  QString::number(mock.tokenHits));
            check(!mock.tokenDeviceCodes.isEmpty() &&
                      std::all_of(mock.tokenDeviceCodes.cbegin(), mock.tokenDeviceCodes.cend(),
                                  [](const QString &code) { return code == QStringLiteral("dc-1"); }),
                  "ZC1 每一发轮询都带着同一组 device_code", mock.tokenDeviceCodes.join(QLatin1Char(',')));
            const QJsonObject stored = TokenStore::readJson(TokenStore::microsoftKey());
            check(stored.value(QStringLiteral("refresh_token")).toString() ==
                          QStringLiteral("rt-device") &&
                      stored.value(QStringLiteral("access_token")).toString() ==
                          QStringLiteral("ms-device"),
                  "ZC1 refresh_token 按和原来同一段代码落盘");
            check(auth.loggedIn() && auth.playerName() == QStringLiteral("Alice") &&
                      TokenStore::readJson(TokenStore::minecraftKey())
                              .value(QStringLiteral("access_token"))
                              .toString() == QStringLiteral("mc-device"),
                  "ZC1 走完 Xbox/Minecraft 那条链，Minecraft 令牌与玩家名都落了盘");
            check(!auth.loginInFlight(), "ZC1 收尾之后不再处于等待状态");
        }

#ifdef Q_OS_LINUX
        {
            clearCachedCredentials();
            check(!AccountStore::hasAccountsToUnlock() && AccountStore::unlockSavedOnlineAccounts().isEmpty(),
                  "Fresh settings offer a new login without requiring saved accounts");
            const QByteArray unreadable =
                QByteArrayLiteral("WTFML-PROTECTED-1\nWTFML-GCM-1\n") + QByteArray(64, 'x');
            const QStringList keys{TokenStore::accountsKey(), TokenStore::microsoftKey(),
                                   TokenStore::minecraftKey()};
            for (const QString &key : keys) check(TokenStore::writeRaw(key, unreadable), "Seed unreadable saved credentials");
            const QString offlineName = QStringLiteral("OfflineFixture");
            check(AccountStore::addOffline(offlineName), "Keep an offline account active during recovery");
            check(AccountStore::hasAccountsToUnlock(), "Unreadable old accounts expose recovery");
            const auto stillOriginal = [&] {
                for (const QString &key : keys) {
                    if (TokenStore::rawValue(key) != unreadable) return false;
                }
                return QSettings().value(QStringLiteral("MicrosoftAccountRecovery")).toList().isEmpty();
            };

            mock.setTokenScript({pendingBody()}, {400});
            AuthManager::setEndpointOverridesForTest(mock.overrides(40, 40));
            {
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(auth.loginMicrosoft() && probe.deviceCodes.size() == 1,
                      "Old unreadable credentials do not block opening the new authorization flow");
                auth.cancelLogin();
                check(stillOriginal() && probe.outcomes() == 0,
                      "Cancelling new authorization leaves previous credentials unchanged");
            }

            mock.profileStatus = 404;
            mock.setTokenScript({successBody("rt-recovery-attempt")}, {200});
            AuthManager::setEndpointOverridesForTest(mock.overrides(40, 40));
            {
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(auth.loginMicrosoft() && probe.deviceCodes.size() == 1 && stillOriginal(),
                      "Unreadable old accounts do not block requesting a Microsoft device code");
                waitOneRound(auth, probe);
                check(probe.failed.size() == 1 && probe.succeeded.isEmpty() && stillOriginal() &&
                          AccountStore::activeUuid() == AccountStore::offlineUuidFor(offlineName),
                      "A failed game profile check leaves all previous credentials and identity intact");
            }

            mock.profileStatus = 200;
            mock.setTokenScript({successBody("rt-new-login")}, {200});
            {
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(auth.loginMicrosoft() && probe.deviceCodes.size() == 1 && stillOriginal(),
                      "A subsequent new sign-in starts without changing the old ciphertext");
                waitOneRound(auth, probe);
                const QString uuid = QStringLiteral("11111111111111111111111111111111");
                check(probe.succeeded == QStringList{QStringLiteral("Alice")} && probe.failed.isEmpty() &&
                          auth.loggedIn() && AccountStore::activeUuid() == uuid &&
                          AccountStore::contains(uuid) &&
                          TokenStore::readJson(TokenStore::microsoftKey()).value(QStringLiteral("refresh_token")) ==
                              QStringLiteral("rt-new-login"),
                      "Completed new sign-in stores both credentials and makes the new Microsoft account current",
                      probe.failed.join(QLatin1Char(',')));
                auto backups = QSettings().value(QStringLiteral("MicrosoftAccountRecovery")).toList();
                const QVariantMap old = backups.value(0).toMap();
                check(backups.size() == 1 && std::all_of(keys.cbegin(), keys.cend(), [&](const QString &key) {
                          return old.value(key).toByteArray() == unreadable;
                      }), "All three original ciphertext values are archived byte-for-byte");
                check(AccountStore::hasAccountsToUnlock() && AccountStore::unlockSavedOnlineAccounts().isEmpty() &&
                          !AccountStore::restoreSavedOnlineAccounts().isEmpty() && AccountStore::activeUuid() == uuid,
                      "Still unreadable backups do not affect the new signed-in account");

                const QString otherUuid = QStringLiteral("22222222222222222222222222222222");
                const QJsonObject archivedList{
                    {QStringLiteral("accounts"), QJsonArray{QJsonObject{
                        {QStringLiteral("uuid"), otherUuid}, {QStringLiteral("name"), QStringLiteral("Bob")},
                        {QStringLiteral("microsoft"), TokenStore::readJson(TokenStore::microsoftKey())},
                        {QStringLiteral("minecraft"), QJsonObject{{QStringLiteral("uuid"), otherUuid},
                              {QStringLiteral("name"), QStringLiteral("Bob")}}}
                    }}}
                };
                backups.append(QVariantMap{{TokenStore::accountsKey(), TokenStore::encodeJson(archivedList)}});
                QSettings().setValue(QStringLiteral("MicrosoftAccountRecovery"), backups);
                AccountStore::restoreSavedOnlineAccounts();
                check(AccountStore::contains(otherUuid) && AccountStore::activeUuid() == uuid &&
                          QSettings().value(QStringLiteral("MicrosoftAccountRecovery")).toList() == QVariantList{old},
                      "A readable backup is merged into the list without changing the active account");
            }
            clearCachedCredentials();
        }
#endif

        // 2) slow_down：间隔按增量变长（RFC 8628 §3.5）
        {
            mock.tokenHits = 0;
            mock.tokenTimes.clear();
            mock.setTokenScript({oauthErrorBody("slow_down", "AADSTS70016: slow down"),
                                 successBody("rt-slow")},
                                {400, 200});
            AuthManager::setEndpointOverridesForTest(mock.overrides(50, 200));

            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC2 slow_down 那一轮开得起来");
            waitOneRound(auth, probe);
            check(probe.succeeded.size() == 1 && probe.failed.isEmpty(),
                  "ZC2 slow_down 不是失败：等够之后照样成功");
            check(mock.tokenTimes.size() == 2, "ZC2 令牌端点被问到 2 次",
                  QString::number(mock.tokenTimes.size()));
            if (mock.tokenTimes.size() == 2) {
                const qint64 gap = mock.tokenTimes.at(1) - mock.tokenTimes.at(0);
                check(gap >= 180, "ZC2 slow_down 之后间隔至少加了一个增量（200ms）",
                      QStringLiteral("间隔 %1 ms").arg(gap));
            }
        }

        // 3) 拒绝授权 / 代码过期（服务端判的）/ 代码过期（本地到期）
        {
            struct Case {
                const char *label;
                QByteArray body;
                QString expected;
            };
            const QList<Case> cases{
                {"ZC3 轮询恰好达到 256 KiB",
                 oauthErrorBody("authorization_declined", "declined").leftJustified(256 * 1024, ' '),
                 QStringLiteral("已拒绝授权，登录已取消。")},
                {"ZC3 轮询超限一字节",
                 oauthErrorBody("authorization_declined", "declined").leftJustified(256 * 1024 + 1, ' '),
                 QStringLiteral("微软登录响应过大，已停止登录。")},
                {"ZC3 用户拒绝授权", oauthErrorBody("authorization_declined", "declined"),
                 QStringLiteral("已拒绝授权，登录已取消。")},
                {"ZC4 代码过期（expired_token）",
                 oauthErrorBody("expired_token", "AADSTS70019: code expired"),
                 QStringLiteral("登录代码已过期，请重新登录。")},
                {"ZC4 代码过期（bad_verification_code）",
                 oauthErrorBody("bad_verification_code", "bad code"),
                 QStringLiteral("登录代码已过期，请重新登录。")},
            };
            for (const Case &item : cases) {
                mock.tokenHits = 0;
                mock.setTokenScript({item.body}, {400});
                AuthManager::setEndpointOverridesForTest(mock.overrides(40, 40));
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(auth.loginMicrosoft(), QString::fromUtf8(item.label) + " 那一轮开得起来");
                waitOneRound(auth, probe);
                check(probe.succeeded.isEmpty() && probe.failed == QStringList{item.expected} &&
                          !auth.loginInFlight(),
                      QString::fromUtf8(item.label) + " 给出定稿那句话",
                      probe.failed.join(QLatin1Char(',')));
            }

            {
                const QByteArray original = mock.deviceCodeBody;
                mock.deviceCodeBody = original.leftJustified(256 * 1024 + 1, ' ');
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(!auth.loginMicrosoft() && !auth.loginInFlight() && probe.deviceCodes.isEmpty() &&
                          probe.failed == QStringList{QStringLiteral("微软登录响应过大，已停止登录。")},
                      "ZC4 申请设备码响应超限，未发出设备码");
                mock.deviceCodeBody = original;
            }

            // 本地到期：服务端一直答 pending，代码自己过期之后就不再发请求
            mock.tokenHits = 0;
            mock.deviceCodeBody =
                QByteArrayLiteral("{\"device_code\":\"dc-short\",\"user_code\":\"SHORT-1\","
                                  "\"verification_uri\":\"https://example.invalid/device\","
                                  "\"expires_in\":1,\"interval\":1}");
            // 一路 pending 到底：这一轮该由**本地时钟**收尾，不是被脚本用光（脚本用光
            // 在下面是"网络错误"，会把结论换成另一句话）。
            setRepeatedTokenScript(mock, pendingBody(), 400, 40);
            AuthManager::setEndpointOverridesForTest(mock.overrides(100, 100));
            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft() &&
                      probe.deviceCodes.first().endsWith(QStringLiteral("|1")),
                  "ZC5 有效期 1 秒那一轮开得起来");
            waitOneRound(auth, probe);
            check(probe.failed == QStringList{QStringLiteral("登录代码已过期，请重新登录。")},
                  "ZC5 超过 expires_in 之后不再轮询，直接说代码过期",
                  probe.failed.join(QLatin1Char(',')));
            check(mock.tokenHits > 0 && mock.tokenHits < 20,
                  "ZC5 过期之前按间隔问到过几次，过期之后停手",
                  QString::number(mock.tokenHits));
            mock.deviceCodeBody =
                QByteArrayLiteral("{\"device_code\":\"dc-1\",\"user_code\":\"ABCD-1234\","
                                  "\"verification_uri\":\"https://example.invalid/device\","
                                  "\"expires_in\":900,\"interval\":5}");
        }

        // 4) 安全拦截 / 账号被封
        {
            struct Case {
                const char *label;
                QByteArray body;
                QString expected;
            };
            const QList<Case> cases{
                {"ZC6 账号安全拦截",
                 oauthErrorBody("invalid_grant",
                                "AADSTS70000: Account security interrupt, contact support"),
                 QStringLiteral("该账号因安全原因无法登录，请前往微软账户页面查看详情。")},
                {"ZC7 账号被封（service abuse）",
                 oauthErrorBody("invalid_request", "service abuse detected"),
                 QStringLiteral("该账号已被微软封禁，无法登录。")},
            };
            for (const Case &item : cases) {
                mock.tokenHits = 0;
                mock.setTokenScript({item.body}, {400});
                AuthManager::setEndpointOverridesForTest(mock.overrides(40, 40));
                AuthManager auth;
                LoginProbe probe;
                probe.attach(auth);
                check(auth.loginMicrosoft(), QString::fromUtf8(item.label) + " 那一轮开得起来");
                waitOneRound(auth, probe);
                check(probe.succeeded.isEmpty() && probe.failed == QStringList{item.expected},
                      QString::fromUtf8(item.label) + " 给出定稿那句话",
                      probe.failed.join(QLatin1Char(',')));
            }
        }

        // 5) 取消：之后服务端再也收不到请求，也不发任何信号
        {
            mock.tokenHits = 0;
            setRepeatedTokenScript(mock, pendingBody(), 400, 40);
            AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));
            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC8 取消那一轮开得起来");
            waitOneRound(auth, probe, 300);  // 让它先真的轮询几发
            check(mock.tokenHits > 0 && auth.loginInFlight(),
                  "ZC8 取消之前确实在轮询", QString::number(mock.tokenHits));
            const int hitsBeforeCancel = mock.tokenHits;
            const int outcomesBeforeCancel = probe.outcomes();
            auth.cancelLogin();
            check(!auth.loginInFlight(), "ZC8 取消之后立刻不再是等待状态");
            spinFor(250);
            check(mock.tokenHits == hitsBeforeCancel,
                  "ZC8 取消之后服务端再也收不到请求",
                  QStringLiteral("%1 → %2").arg(hitsBeforeCancel).arg(mock.tokenHits));
            check(probe.outcomes() == outcomesBeforeCancel,
                  "ZC8 取消之后不发成功也不发失败信号");
            auth.cancelLogin();
            check(!auth.loginInFlight() && probe.outcomes() == outcomesBeforeCancel,
                  "ZC8 重复取消是安全的，也不补发任何信号");
        }

        // 6) 断开复用连接时 Qt 可能在传输层自动重发。用完整的 503 响应精确计数应用层重试。
        {
            mock.tokenHits = 0;
            setRepeatedTokenScript(mock, QByteArrayLiteral("{}"), 503, 5);
            AuthManager::setEndpointOverridesForTest(mock.overrides(30, 30));
            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC9 网络错误那一轮开得起来");
            waitOneRound(auth, probe);
            check(mock.tokenHits == 4,
                  "ZC9 头一次失败之后重试 3 次（一共问了 4 次）", QString::number(mock.tokenHits));
            check(probe.succeeded.isEmpty() && probe.failed.size() == 1 &&
                      probe.failed.first().startsWith(QStringLiteral("无法连接微软登录服务：")),
                  "ZC9 第四次仍失败就发 loginFailed 并说明连不上",
                  probe.failed.join(QLatin1Char(',')));
            check(!auth.loginInFlight(), "ZC9 放弃之后不再是等待状态");
        }
        {
            mock.tokenHits = 0;
            setRepeatedTokenScript(mock, oauthErrorBody("unexpected_error", "temporarily unavailable"), 400, 5);
            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC9a 未知 OAuth 错误轮询开始");
            waitOneRound(auth, probe);
            check(mock.tokenHits == 4 && !auth.loginInFlight() && probe.succeeded.isEmpty() &&
                      probe.failed.size() == 1 && probe.failed.first().contains(QStringLiteral("temporarily unavailable")),
                  "ZC9a 未知 OAuth 错误连续出现时最多重试三次", QString::number(mock.tokenHits));
        }

        // 7) 登录中再调一次：只留新的一轮
        {
            mock.deviceCodeHits = 0;
            mock.tokenHits = 0;
            mock.tokenDeviceCodes.clear();
            setRepeatedTokenScript(mock, pendingBody(), 400, 40);
            AuthManager::setEndpointOverridesForTest(mock.overrides(50, 50));
            mock.deviceCodeBody =
                QByteArrayLiteral("{\"device_code\":\"dc-first\",\"user_code\":\"FIRST-1\","
                                  "\"verification_uri\":\"https://example.invalid/device\","
                                  "\"expires_in\":900,\"interval\":5}");
            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            check(auth.loginMicrosoft(), "ZC10 第一轮开得起来");
            spinFor(120);  // 让第一轮真的轮询几发
            check(mock.tokenHits > 0, "ZC10 第一轮已经在轮询", QString::number(mock.tokenHits));

            mock.deviceCodeBody =
                QByteArrayLiteral("{\"device_code\":\"dc-second\",\"user_code\":\"SECOND-2\","
                                  "\"verification_uri\":\"https://example.invalid/device\","
                                  "\"expires_in\":900,\"interval\":5}");
            const int hitsBeforeRestart = mock.tokenHits;
            check(auth.loginMicrosoft(), "ZC10 登录中再调一次登录也开得起来（旧的一轮让位）");
            check(mock.deviceCodeHits == 2 && probe.deviceCodes.size() == 2 &&
                      probe.started.size() == 2,
                  "ZC10 申请了第二组代码，界面收到第二条 deviceCodeReady",
                  QString::number(mock.deviceCodeHits));
            check(probe.outcomes() == 0, "ZC10 换轮时不把旧那一轮当成失败");
            spinFor(200);
            check(mock.tokenHits > hitsBeforeRestart, "ZC10 新一轮在轮询",
                  QString::number(mock.tokenHits));
            // 不从 hitsBeforeRestart 起算：旧一轮最后那发轮询可能已经发到线上，本机模拟服务端
            // 要到申请新代码的同步等待里才把它记下来，于是它落在计数之后。改成从第一发
            // dc-second 起算，只看换了轮之后新那组代码被怎么问。
            const QStringList &codes = mock.tokenDeviceCodes;
            const auto firstNew =
                std::find(codes.cbegin(), codes.cend(), QStringLiteral("dc-second"));
            const QStringList tail = firstNew == codes.cend()
                                         ? QStringList()
                                         : codes.mid(int(firstNew - codes.cbegin()));
            check(!tail.isEmpty() &&
                      std::all_of(tail.cbegin(), tail.cend(), [](const QString &code) {
                          return code == QStringLiteral("dc-second");
                      }),
                  "ZC10 换轮之后只问新那组 device_code", tail.join(QLatin1Char(',')));
            auth.cancelLogin();
            check(probe.outcomes() == 0 && !auth.loginInFlight(),
                  "ZC10 取消之后仍然一个结果都没发");
            mock.deviceCodeBody =
                QByteArrayLiteral("{\"device_code\":\"dc-1\",\"user_code\":\"ABCD-1234\","
                                  "\"verification_uri\":\"https://example.invalid/device\","
                                  "\"expires_in\":900,\"interval\":5}");
        }

        // 8) 申请代码那一发还在等的时候被取消：回来之后什么都不做
        //
        // 申请代码是**同步**等结果的（sendJson 里是内嵌事件循环），所以"等它的这 300 ms"
        // 里用户照样点得到取消。答复回来时这一轮已经作废：不许写 device_code、不许发
        // deviceCodeReady、不许排轮询，也不许发成功/失败。
        {
            // ZC10 取消前的最后一发轮询可能还在路上。让它继续落到原端口，不计入本轮。
            MockLoginServer cancelled;
            check(cancelled.start(), "ZC11 使用独立的本机模拟端口");
            cancelled.deviceCodeDelayMs = 300;
            setRepeatedTokenScript(cancelled, pendingBody(), 400, 40);
            AuthManager::setEndpointOverridesForTest(cancelled.overrides(40, 40));

            AuthManager auth;
            LoginProbe probe;
            probe.attach(auth);
            // 50 ms 时取消：那时 devicecode 那一发还没回来（服务端 300 ms 后才答）。
            QTimer::singleShot(50, &auth, [&auth] { auth.cancelLogin(); });
            const bool started = auth.loginMicrosoft();
            check(!started, "ZC11 申请代码期间被取消：loginMicrosoft() 返回 false");
            check(cancelled.deviceCodeHits == 1 && cancelled.tokenHits == 0,
                  "ZC11 只问了那一发申请代码，令牌端点一次都没问",
                  QStringLiteral("devicecode=%1 token=%2")
                      .arg(cancelled.deviceCodeHits)
                      .arg(cancelled.tokenHits));
            check(probe.deviceCodes.isEmpty() && probe.failed.isEmpty() &&
                      probe.succeeded.isEmpty(),
                  "ZC11 取消之后不发 deviceCodeReady，也不发成功或失败",
                  probe.deviceCodes.join(QLatin1Char(',')) + QStringLiteral("|") +
                      probe.failed.join(QLatin1Char(',')));
            check(!auth.loginInFlight(), "ZC11 答复回来之后不再是等待状态");
            spinFor(200);  // 再等一会儿：万一有人偷偷排了轮询，这里会露出请求
            check(cancelled.tokenHits == 0, "ZC11 之后也没有任何轮询发出去",
                  QString::number(cancelled.tokenHits));
        }

        AuthManager::setEndpointOverridesForTest({});
        clearCachedCredentials();
    }

    // ---- ZE. 登录和续期拿到档案后把 capes[] 交给披风列表缓存（不另发请求） ----
    {
        MockLoginServer mock;
        check(mock.start(), "ZE 本机模拟登录服务启动成功");
        clearCachedCredentials();
        const QString uuid = QStringLiteral("22222222222222222222222222222222");
        const QString capeUrl = QStringLiteral("https://textures.minecraft.net/texture/ze-cape");
        mock.profileBody =
            QStringLiteral(R"JSON({"id":"%1","name":"Zed","skins":[],"capes":[)JSON"
                           R"JSON({"id":"ze-cape","alias":"Ze Cape","url":"%2","state":"ACTIVE"}]})JSON")
                .arg(uuid, capeUrl)
                .toUtf8();
        mock.setTokenScript({successBody("rt-ze")}, {200});
        AuthManager::setEndpointOverridesForTest(mock.overrides(30, 30));
        AuthManager auth;
        LoginProbe probe;
        probe.attach(auth);
        QList<QPair<QString, QByteArray>> fetched;
        QObject::connect(&auth, &AuthManager::playerProfileFetched, &auth,
                         [&](const QString &accountUuid, const QByteArray &body) {
                             fetched.append({accountUuid, body});
                         });
        check(auth.loginMicrosoft(), "ZE 登录流程开得起来");
        waitOneRound(auth, probe);
        check(probe.succeeded == QStringList{QStringLiteral("Zed")} && fetched.size() == 1 &&
                  fetched.first().first == uuid &&
                  fetched.first().second.contains("ze-cape"),
              "ZE 登录成功后发出档案响应（带 capes[]）",
              fetched.isEmpty() ? QStringLiteral("<没信号>")
                                : QString::fromUtf8(fetched.first().second));
        SkinApi api;
        if (!fetched.isEmpty()) {
            api.storeCapesFromProfile(fetched.first().first, fetched.first().second);
        }
        const QList<OwnedCape> *cached = api.cachedCapes(uuid, /*freshOnly=*/true);
        check(cached != nullptr && cached->size() == 1 &&
                  cached->first().id == QStringLiteral("ze-cape") &&
                  cached->first().alias == QStringLiteral("Ze Cape") &&
                  cached->first().active &&
                  QFile::exists(SkinApi::cachedCapesPath(uuid)),
              "ZE 登录拿到的披风列表进了缓存并落盘，不需要另发列表请求",
              QString::number(cached != nullptr ? cached->size() : -1));

        // 续期走同一条链：档案里的新披风列表同样交出来
        clearCachedCredentials();
        {
            QJsonObject ms{{QStringLiteral("access_token"), QStringLiteral("ms-old")},
                           {QStringLiteral("refresh_token"), QStringLiteral("rt-old")}};
            QJsonObject mc{{QStringLiteral("access_token"), QStringLiteral("mc-old")},
                           {QStringLiteral("expires_at"),
                            QDateTime::currentDateTimeUtc().addSecs(-3600).toString(Qt::ISODate)},
                           {QStringLiteral("name"), QStringLiteral("Zed")},
                           {QStringLiteral("uuid"), uuid}};
            check(TokenStore::writeJson(TokenStore::microsoftKey(), ms) &&
                      TokenStore::writeJson(TokenStore::minecraftKey(), mc) &&
                      AccountStore::captureActive(),
                  "ZE 准备已过期账号 Zed");
        }
        api.deleteCachedCapes(uuid);
        mock.profileBody =
            QStringLiteral(R"JSON({"id":"%1","name":"Zed","capes":[)JSON"
                           R"JSON({"id":"ze-cape-2","alias":"Ze Cape 2","url":"%2","state":"ACTIVE"}]})JSON")
                .arg(uuid, capeUrl)
                .toUtf8();
        mock.setTokenScript({successBody("rt-ze-2")}, {200});
        auth.reloadStoredAccount();
        const int beforeRefresh = fetched.size();
        QString refreshError;
        check(auth.refreshMinecraftToken(&refreshError), "ZE 续期成功", refreshError);
        check(fetched.size() == beforeRefresh + 1 &&
                  fetched.last().first == uuid &&
                  fetched.last().second.contains("ze-cape-2"),
              "ZE 续期成功后也把档案响应交出来",
              fetched.isEmpty() ? QStringLiteral("<没信号>")
                                : QString::fromUtf8(fetched.last().second));
        api.storeCapesFromProfile(uuid, fetched.last().second);
        const QList<OwnedCape> *renewed = api.cachedCapes(uuid, /*freshOnly=*/true);
        check(renewed != nullptr && renewed->size() == 1 &&
                  renewed->first().id == QStringLiteral("ze-cape-2") &&
                  QFile::exists(SkinApi::cachedCapesPath(uuid)),
              "ZE 续期后的列表更新缓存与硬盘，不需要另发列表请求");
        QFile::remove(SkinApi::cachedCapesPath(uuid));
        AuthManager::setEndpointOverridesForTest({});
        clearCachedCredentials();
    }
}
