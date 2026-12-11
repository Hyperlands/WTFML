/**
 * @file AuthlibTests.cpp
 * @brief 第三方认证（Yggdrasil / authlib-injector）的验证。
 *
 * 这一节只碰纯逻辑与盘上的形状，**不联网**：地址规范化、元数据校验（含
 * `feature.enable_mojang_anti_features` 那道门槛）、凭据在活动槽与账号列表里的往返、
 * 以及启动时那条 `-javaagent:` 的拼法。真正的 /authserver 请求由本机假服务端那一套
 * 覆盖不到这一节 —— 不在这里重复造一个 HTTP 服务器。
 */

#include "Support.hpp"

#include "auth/AccountStore.hpp"
#include "auth/AuthlibClient.hpp"
#include "auth/TokenStore.hpp"

namespace {

QByteArray metadataWith(bool antiFeatures, bool publicKey = true) {
    QJsonObject object;
    object.insert(QStringLiteral("serverName"), QStringLiteral("LittleSkin"));
    object.insert(QStringLiteral("skinDomains"), QJsonArray{QStringLiteral("littleskin.cn")});
    if (publicKey) {
        object.insert(QStringLiteral("signaturePublickey"),
                      QStringLiteral("-----BEGIN PUBLIC KEY-----\nMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE\n-----END PUBLIC KEY-----"));
    }
    if (antiFeatures) {
        object.insert(QStringLiteral("feature.enable_mojang_anti_features"), true);
    }
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

AuthlibServer sampleServer() {
    AuthlibServer server;
    server.apiRoot = QUrl(QStringLiteral("https://littleskin.cn/api/yggdrasil"));
    server.serverName = QStringLiteral("LittleSkin");
    return server;
}

AuthlibSession sampleSession() {
    AuthlibSession session;
    session.accessToken = QStringLiteral("token-") + QString(64, QLatin1Char('a'));
    session.clientToken = QStringLiteral("11111111-2222-3333-4444-555555555555");
    session.name = QStringLiteral("Steve");
    session.uuid = QStringLiteral("0123456789abcdef0123456789abcdef");
    return session;
}

}  // namespace

void runAuthlibTests() {
    section("ZL. 第三方认证：地址规范化");
    {
        QString error;
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("littleskin.cn"), &error)
                  == QStringLiteral("https://littleskin.cn"),
              "ZL1 缺协议按 https 补全");
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("  https://littleskin.cn/api/yggdrasil/  "))
                  == QStringLiteral("https://littleskin.cn/api/yggdrasil"),
              "ZL2 去掉末尾斜杠与首尾空白");
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("http://littleskin.cn")).isEmpty(),
              "ZL3 拒绝 HTTP，不降级");
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("https://user:pw@littleskin.cn")).isEmpty(),
              "ZL4 拒绝带 userinfo 的地址");
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("https://littleskin.cn/?a=1")).isEmpty(),
              "ZL5 拒绝 query");
        check(AuthlibClient::normalizeApiRoot(QStringLiteral("https://littleskin.cn/#frag")).isEmpty(),
              "ZL6 拒绝 fragment");
        check(AuthlibClient::normalizeApiRoot(QString()).isEmpty(),
              "ZL7 空地址给一个明确的失败");
    }

    section("ZM. 第三方认证：元数据门槛");
    {
        const QUrl root(QStringLiteral("https://littleskin.cn/api/yggdrasil"));
        AuthlibServer server;
        QString error;
        check(AuthlibClient::parseServerMetadata(root, metadataWith(true), &server, &error),
              "ZM1 声明 anti-features + 公钥的元数据通过");
        check(server.serverName == QStringLiteral("LittleSkin") &&
                  server.apiRoot == root &&
                  server.skinDomains == QStringList{QStringLiteral("littleskin.cn")},
              "ZM2 serverName / apiRoot / skinDomains 读进来");

        AuthlibServer rejected;
        check(!AuthlibClient::parseServerMetadata(root, metadataWith(false), &rejected, &error) &&
                  error.contains(QStringLiteral("enable_mojang_anti_features")),
              "ZM3 没声明 anti-features 的服务器一律拒绝，报错点名那个字段");
        check(!AuthlibClient::parseServerMetadata(root, metadataWith(true, /*publicKey=*/false), &rejected,
                                                 &error),
              "ZM4 没有签名公钥的元数据拒绝");
        check(!AuthlibClient::parseServerMetadata(root, QByteArrayLiteral("not json"), &rejected, &error),
              "ZM5 非 JSON 拒绝");
        check(!AuthlibClient::parseServerMetadata(root, QByteArray(), &rejected, &error),
              "ZM6 空正文拒绝");
        check(AuthlibClient::parseServerMetadata(root, metadataWith(true), nullptr, &error),
              "ZM7 不接出参时也能只判通过与否");
    }

    section("ZN. 第三方认证：凭据形状与 agent 参数");
    {
        const AuthlibServer server = sampleServer();
        const AuthlibSession session = sampleSession();
        const QJsonObject payload = AuthlibClient::payload(server, session);
        check(AuthlibClient::isAuthlibPayload(payload), "ZN1 payload 带 kind=authlib");
        check(payload.value(QStringLiteral("api_root")).toString()
                  == QStringLiteral("https://littleskin.cn/api/yggdrasil") &&
                  payload.value(QStringLiteral("server_name")).toString() == QStringLiteral("LittleSkin"),
              "ZN2 api_root / server_name 落盘");

        AuthlibSession back;
        AuthlibServer serverBack;
        check(AuthlibClient::sessionFromPayload(payload, &back) &&
                  AuthlibClient::serverFromPayload(payload, &serverBack),
              "ZN3 同一份 payload 能读回来");
        check(back.accessToken == session.accessToken && back.clientToken == session.clientToken &&
                  back.name == session.name && back.uuid == session.uuid &&
                  serverBack.apiRoot == server.apiRoot && serverBack.serverName == server.serverName,
              "ZN4 往返之后逐字段相等");
        check(!AuthlibClient::sessionFromPayload(QJsonObject(), &back),
              "ZN5 空对象读不出会话");

        const QString jarPath = QStringLiteral("C:/wtfml/agent.jar");
        check(AuthlibClient::agentArgument(jarPath, server.apiRoot)
                  == QStringLiteral("-javaagent:%1=https://littleskin.cn/api/yggdrasil")
                         .arg(QDir::toNativeSeparators(jarPath)),
              "ZN6 -javaagent 带着 API 根（agent 自己去取元数据）");
        check(AuthlibClient::agentVersion() == QStringLiteral("1.2.8") &&
                  AuthlibClient::agentSha256().size() == 64,
              "ZN7 固定版本与哈希都在");
        check(AuthlibClient::agentJarPath().endsWith(
                  QStringLiteral("/authlib-injector/authlib-injector-1.2.8.jar")),
              "ZN8 agent 落在本地数据根下面");
    }

    section("ZO. 第三方认证：HTTP 失败分类");
    {
        AuthlibClient::Failure failure = AuthlibClient::Failure::None;
        const QString throttled = AuthlibClient::errorText(429, QByteArray(), &failure);
        check(failure == AuthlibClient::Failure::Network && !throttled.isEmpty(),
              "ZO1 429 归类为网络侧（等一会儿再试），不是账号问题");
        AuthlibClient::errorText(503, QByteArray(), &failure);
        check(failure == AuthlibClient::Failure::Network, "ZO2 5xx 归类为网络侧");
        const QString detail = AuthlibClient::errorText(
            403, QByteArrayLiteral("{\"errorMessage\":\"用户名或密码不正确\"}"), &failure);
        check(detail.contains(QStringLiteral("用户名或密码不正确")),
              "ZO3 403 把服务器那句正文带出来（给用户看的那句才是有用的）");
    }

    section("ZP. 第三方认证：账号列表与活动槽");
    {
        // 清干净：这一节要往真盘上写（模块入口已经把 QSettings 指到临时目录）。
        const QString previous = AccountStore::activeUuid();
        if (!previous.isEmpty()) {
            AccountStore::remove(previous);
        }

        const QJsonObject payload = AuthlibClient::payload(sampleServer(), sampleSession());
        const QString uuid = payload.value(QStringLiteral("uuid")).toString();
        QString error;
        check(AccountStore::addAuthlib(payload, &error), "ZP1 第三方凭据能写进活动槽与账号列表");
        check(AccountStore::activeUuid() == uuid, "ZP2 加完就是当前账号");
        check(AccountStore::isAuthlib(uuid) && !AccountStore::isOffline(uuid),
              "ZP3 认得出这是第三方账号，不是离线账号");

        SavedAccount account;
        check(AccountStore::find(uuid, &account) && account.authlib &&
                  account.serverName == QStringLiteral("LittleSkin") && account.name == QStringLiteral("Steve"),
              "ZP4 列表里带着 authlib 标记与服务器名");

        // 切到一个离线账号再切回来：第三方那条副本仍然能写回活动槽。
        check(AccountStore::addOffline(QStringLiteral("Alex"), &error), "ZP5 添加一个离线账号");
        check(!AccountStore::activeUuid().isEmpty() && AccountStore::isOffline(AccountStore::activeUuid()),
              "ZP6 当前账号换成离线那个");
        check(AccountStore::contains(uuid), "ZP7 列表里那条第三方账号还在");
        check(AccountStore::activate(uuid, &error), "ZP8 切回第三方账号");
        check(AccountStore::activeUuid() == uuid && AccountStore::isAuthlib(uuid),
              "ZP9 切回来之后活动槽里那份又是它");
        check(AuthlibClient::isAuthlibPayload(TokenStore::readJson(TokenStore::minecraftKey())),
              "ZP10 活动槽里那份带 kind=authlib");

        // 收进列表（刷新令牌那条路会调）：不许因为"没有微软那一半"被拒。
        QString capture;
        check(AccountStore::captureActive(&capture),
              "ZP11 第三方账号刷新之后能收回列表");
        check(AccountStore::needsRelogin(uuid) == false, "ZP12 刚登录的账号不需要重新登录");

        // 删掉两个账号，别把状态留给后面的用例。
        AccountStore::remove(AccountStore::offlineUuidFor(QStringLiteral("Alex")));
        AccountStore::remove(uuid);
        check(AccountStore::activeUuid().isEmpty(), "ZP13 删掉当前账号后活动槽跟着清空");
    }
}
