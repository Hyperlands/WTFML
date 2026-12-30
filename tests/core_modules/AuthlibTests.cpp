/**
 * @file AuthlibTests.cpp
 * @brief 第三方认证（Yggdrasil / authlib-injector）的验证。
 *
 * 这一节用内存回复，**不联网**：地址规范化、标准与兼容元数据校验、凭据在活动槽与账号列表里的往返、
 * 以及启动时那条 `-javaagent:` 的拼法。真正的 /authserver 请求由本机假服务端那一套
 * 覆盖不到这一节 —— 不在这里重复造一个 HTTP 服务器。
 */

#include "Support.hpp"

#include "auth/AccountStore.hpp"
#include "auth/AuthlibClient.hpp"
#include "auth/TokenStore.hpp"
#include "net/HttpClient.hpp"
#include "net/RequestBudget.hpp"

#include <QNetworkAccessManager>
#include <QNetworkReply>

namespace {

// 不给 Content-Length，最后一块只发 finished，验证收尾和 readyRead 共用同一份预算。
class AuthlibMemoryReply final : public QNetworkReply {
public:
    AuthlibMemoryReply(QObject *parent, const QNetworkRequest &request, int status,
                       QList<QByteArray> parts)
        : QNetworkReply(parent), m_parts(std::move(parts)) {
        setRequest(request);
        setUrl(request.url());
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QTimer::singleShot(0, this, &AuthlibMemoryReply::deliver);
    }

    void abort() override {
        aborted = true;
        setFinished(true);
        emit finished();
    }
    qint64 bytesAvailable() const override { return m_data.size(); }
    void setDiscovery(const QByteArray &address) {
        setRawHeader("X-Authlib-Injector-API-Location", address);
    }
    bool aborted = false;

private:
    void deliver() {
        if (isFinished()) return;
        if (!m_parts.isEmpty()) m_data += m_parts.takeFirst();
        if (m_parts.isEmpty()) {
            setFinished(true);
            emit finished();
        } else {
            emit readyRead();
            QTimer::singleShot(0, this, &AuthlibMemoryReply::deliver);
        }
    }
    qint64 readData(char *out, qint64 maxSize) override {
        const auto count = qMin(maxSize, bytesAvailable());
        std::copy_n(m_data.constData(), count, out);
        m_data.remove(0, count);
        return count;
    }
    QList<QByteArray> m_parts;
    QByteArray m_data;
};

class AuthlibMemoryNetwork final : public QNetworkAccessManager {
public:
    QList<QByteArray> parts;
    QByteArray discovery;
    int requests = 0;
    int status = 200;
    AuthlibMemoryReply *last = nullptr;

private:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override {
        last = new AuthlibMemoryReply(this, request, status, parts);
        if (++requests == 1 && !discovery.isEmpty()) last->setDiscovery(discovery);
        return last;
    }
};

QByteArray metadataWith(bool antiFeatures, bool publicKey = true, bool nestedMeta = false) {
    QJsonObject object;
    QJsonObject meta;
    meta.insert(QStringLiteral("serverName"), QStringLiteral("LittleSkin"));
    meta.insert(QStringLiteral("skinDomains"), QJsonArray{QStringLiteral("littleskin.cn")});
    if (publicKey) {
        object.insert(QStringLiteral("signaturePublickey"),
                      QStringLiteral("-----BEGIN PUBLIC KEY-----\nMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAE\n-----END PUBLIC KEY-----"));
    }
    if (antiFeatures) {
        (nestedMeta ? meta : object).insert(QStringLiteral("feature.enable_mojang_anti_features"), true);
    }
    if (nestedMeta) object.insert(QStringLiteral("meta"), meta);
    else {
        object.insert(QStringLiteral("serverName"), meta.value(QStringLiteral("serverName")));
        object.insert(QStringLiteral("skinDomains"), meta.value(QStringLiteral("skinDomains")));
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
        check(AuthlibClient::parseServerMetadata(root, metadataWith(true, true, true), &server, &error),
              "ZM1 标准 meta 结构声明 anti-features + 公钥的元数据通过");
        check(server.serverName == QStringLiteral("LittleSkin") &&
                  server.apiRoot == root &&
                  server.skinDomains == QStringList{QStringLiteral("littleskin.cn")} &&
                  server.antiFeaturesEnabled,
              "ZM2 meta 里的 serverName / apiRoot / skinDomains / anti-features 读进来");

        AuthlibServer legacy;
        check(AuthlibClient::parseServerMetadata(root, metadataWith(false), &legacy, &error) &&
                  legacy.serverName == QStringLiteral("LittleSkin") && !legacy.antiFeaturesEnabled,
              "ZM3 兼容根级字段，未声明 anti-features 的服务器交给登录确认页提示风险");
        AuthlibServer mua;
        check(AuthlibClient::parseServerMetadata(
                  QUrl(QStringLiteral("https://skin.mualliance.ltd/api/union/yggdrasil")),
                  R"({"signaturePublicKey":"-----BEGIN PUBLIC KEY-----\nkey\n-----END PUBLIC KEY-----"})",
                  &mua, &error) && mua.serverName == QStringLiteral("skin.mualliance.ltd") &&
                  !mua.antiFeaturesEnabled,
              "ZM4 MUA 只有签名公钥的元数据也能识别");
        AuthlibServer rejected;
        check(!AuthlibClient::parseServerMetadata(root, metadataWith(true, /*publicKey=*/false), &rejected,
                                                 &error),
              "ZM5 没有签名公钥的元数据拒绝");
        check(!AuthlibClient::parseServerMetadata(root, QByteArrayLiteral("not json"), &rejected, &error),
              "ZM6 非 JSON 拒绝");
        check(!AuthlibClient::parseServerMetadata(root, QByteArray(), &rejected, &error),
              "ZM7 空正文拒绝");
        check(AuthlibClient::parseServerMetadata(root, metadataWith(true), nullptr, &error),
              "ZM8 不接出参时也能只判通过与否");
    }

    section("ZM. 第三方认证：同步响应限长");
    {
        AuthlibMemoryNetwork network;
        const auto root = sampleServer().apiRoot;
        network.parts = {QByteArrayLiteral("{}")};
        const auto policyReply = HttpClient::send(&network, root, HttpClient::Verb::Get);
        check(policyReply.ok() && network.last != nullptr &&
                  network.last->request().attribute(QNetworkRequest::RedirectPolicyAttribute).toInt() ==
                      int(QNetworkRequest::SameOriginRedirectPolicy),
              "ZM0 带凭据的同步请求只允许同源重定向，跨源重定向会被拒绝");
        const int before = RequestBudget::snapshot().control;
        const auto send = [&](int limit, HttpClient::ResponseFormat format) {
            return HttpClient::send(&network, root, HttpClient::Verb::Get, {}, {}, {}, 2000,
                                    {}, limit, format);
        };
        network.parts = {R"({"a":)", "1}"};
        const auto exact = send(7, HttpClient::ResponseFormat::Json);
        check(exact.ok() && exact.json.value("a").toInt() == 1 && exact.raw.size() == 7,
              "ZM8 分块正文恰好达限，正常解析 JSON");
        const auto raw = send(7, HttpClient::ResponseFormat::Raw);
        check(raw.ok() && raw.raw == exact.raw && raw.json.isEmpty(),
              "ZM9 原始字节模式保留完整正文，不自动解析 JSON");
        const auto overflow = send(6, HttpClient::ResponseFormat::Json);
        check(!overflow.ok() && overflow.bodyTooLarge && !overflow.networkError.isEmpty() &&
                  overflow.raw.isEmpty() && overflow.json.isEmpty(),
              "ZM10 收尾超过一字节也拒绝，不交付半截正文");
        network.status = 403;
        network.parts = {"ab", "cd", "ef"};
        const auto rejected = send(3, HttpClient::ResponseFormat::Json);
        check(rejected.bodyTooLarge && network.last->aborted && rejected.raw.isEmpty(),
              "ZM11 错误响应分块累计超限会在 finished 前中止");
        network.status = 200;
        network.parts = {metadataWith(true).leftJustified(AuthlibClient::kMaxMetadataBytes, ' '), " ", " "};
        QString error;
        AuthlibClient::Failure failure;
        check(!AuthlibClient::resolveServer(&network, root.toString(), nullptr, &error, &failure) &&
                  network.last->aborted && !error.isEmpty() && failure == AuthlibClient::Failure::Other,
              "ZM12 认证发现用 512 KiB 的专用上限");
        check(RequestBudget::snapshot().control == before, "ZM13 响应超限后归还请求额度");
    }

    section("ZM. 第三方认证：确认地址与会话绑定");
    {
        const AuthlibServer original = sampleServer();
        const QString root = original.apiRoot.toString();
        const auto payload = AuthlibClient::payload(original, sampleSession());
        AuthlibSession session;
        check(AuthlibClient::sessionFromPayload(payload, &session) && session.apiRoot == original.apiRoot,
              "ZM14 从旧凭据的 api_root 恢复会话绑定");
        for (const auto &target : {QByteArray("https://another.example/auth"), QByteArray("/other")}) {
            AuthlibMemoryNetwork network;
            network.discovery = target;
            network.parts = {metadataWith(true)};
            AuthlibClient::Failure failure{};
            QString error;
            AuthlibServer server;
            check(!AuthlibClient::resolveServer(&network, root, &server, &error, &failure,
                                                AuthlibClient::Resolution::Confirmed) &&
                      failure == AuthlibClient::Failure::Other && !error.isEmpty() && network.requests == 1,
                  "ZM15 确认后拒绝变更主机或路径，不访问新地址");
            network.requests = 0;
            check(AuthlibClient::resolveServer(&network, root, &server, &error, &failure) &&
                      server.apiRoot != original.apiRoot && network.requests == 2,
                  "ZM16 首次发现仍允许返回不同地址供用户确认");
            bool valid = true;
            check(!AuthlibClient::validate(&network, server, session, &valid, &error, &failure) &&
                      !valid && !AuthlibClient::refresh(&network, server, session, nullptr, &error, &failure),
                  "ZM17 不能向变更后的地址发送验证或续期请求");
            AuthlibClient::invalidate(&network, server, session);
            check(network.requests == 2, "ZM18 验证、续期、撤销均未发送凭据");
            network.status = 204;
            check(AuthlibClient::validate(&network, original, session, &valid, &error, &failure) &&
                      valid && network.requests == 3, "ZM19 原地址仍能验证会话");
        }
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
        // 选中离线账号时再登录一个新第三方账号：登录成功必须切到新的在线账号，
        // 不能只写活动槽、当前仍停在离线记录上。
        AuthlibSession secondSession = sampleSession();
        secondSession.name = QStringLiteral("Second");
        secondSession.uuid = QStringLiteral("abcdef0123456789abcdef0123456789");
        const QJsonObject secondPayload = AuthlibClient::payload(sampleServer(), secondSession);
        const QString secondUuid = secondPayload.value(QStringLiteral("uuid")).toString();
        check(AccountStore::addAuthlib(secondPayload, &error),
              "ZP6a 离线账号选中时可以保存新的第三方登录");
        check(AccountStore::activeUuid() == secondUuid && AccountStore::isAuthlib(secondUuid) &&
                  !AccountStore::isOffline(secondUuid),
              "ZP6b 从离线账号发起第三方登录后当前账号切到新账号",
              AccountStore::activeUuid());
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

        const auto oldList = TokenStore::rawValue(TokenStore::accountsKey());
        const auto oldToken = TokenStore::rawValue(TokenStore::minecraftKey());
        QJsonObject other = payload;
        other.insert("api_root", QStringLiteral("https://another.example/yggdrasil"));
        check(!AccountStore::addAuthlib(other, &error) && !error.isEmpty() &&
                  !AccountStore::acceptsIdentity(uuid, {}, &error),
              "ZP14 第三方和不同服务器、微软账号之间都不共用 UUID");
#ifdef Q_OS_LINUX
        check(!AccountStore::saveMicrosoftLogin(stubMicrosoftPayload(QStringLiteral("rt-collision")),
                                               stubMinecraftPayload(uuid, QStringLiteral("Alice")), &error) &&
                  !error.isEmpty() && AccountStore::activeUuid() == uuid &&
                  TokenStore::rawValue(TokenStore::accountsKey()) == oldList &&
                  TokenStore::rawValue(TokenStore::minecraftKey()) == oldToken,
              "ZP14a Linux 微软新登录无法替换同 UUID 的第三方账号");
#endif
        other.insert("uuid", AccountStore::offlineUuidFor(QStringLiteral("Alex")));
        check(!AccountStore::addAuthlib(other, &error) &&
                  TokenStore::rawValue(TokenStore::accountsKey()) == oldList &&
                  TokenStore::rawValue(TokenStore::minecraftKey()) == oldToken &&
                  AccountStore::activeUuid() == uuid,
              "ZP15 第三方账号不能覆盖离线账号，冲突时列表和活动凭据原样保留");
        other = payload;
        other.insert("access_token", QStringLiteral("replacement-access-token"));
        check(AccountStore::addAuthlib(other, &error) &&
                  TokenStore::readJson(TokenStore::minecraftKey()) == other,
              "ZP16 同一服务器登录同一账号仍可更新令牌");

        // 删掉三个账号，别把状态留给后面的用例。
        AccountStore::remove(AccountStore::offlineUuidFor(QStringLiteral("Alex")));
        AccountStore::remove(secondUuid);
        AccountStore::remove(uuid);
        check(AccountStore::activeUuid().isEmpty(), "ZP13 删掉当前账号后活动槽跟着清空");

        putActiveCredentials(QStringLiteral("ZP17"), uuid, QStringLiteral("Alice"), QStringLiteral("rt-before"));
        check(AccountStore::captureActive(&error), "ZP17 保存模拟微软账号");
        const auto ms = TokenStore::rawValue(TokenStore::microsoftKey());
        const auto mc = TokenStore::rawValue(TokenStore::minecraftKey());
        const auto list = TokenStore::rawValue(TokenStore::accountsKey());
        check(!AccountStore::addAuthlib(payload, &error) &&
                  TokenStore::rawValue(TokenStore::microsoftKey()) == ms &&
                  TokenStore::rawValue(TokenStore::minecraftKey()) == mc &&
                  TokenStore::rawValue(TokenStore::accountsKey()) == list,
              "ZP18 第三方登录不能替换同 UUID 的微软账号，两个活动槽均未改变");
        AccountStore::remove(uuid);
    }
}
