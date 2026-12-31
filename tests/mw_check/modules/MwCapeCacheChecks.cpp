#include "Support.hpp"

#include "auth/AccountStore.hpp"
#include "auth/AuthManager.hpp"
#include "auth/SkinApi.hpp"
#include "auth/TokenStore.hpp"
#include "controllers/PlayerSkinController.hpp"
#include "HudWindow.hpp"
#include "manage/PlayerSkinStore.hpp"
#include "support/RegionScope.hpp"

#include <QBuffer>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPointer>
#include <QPushButton>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

namespace {

/// 64×64 / 64×32 都能过 PlayerSkinStore::looksLikeSkinPng() 的纯色 PNG。
QByteArray capePngBytes(const QColor &color, int height = 64) {
    QImage image(64, height, QImage::Format_ARGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

void spinMs(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

/// sessionserver 的档案信封（properties 里那条 textures 的 value 是 base64）。
QByteArray skinEnvelope(const QString &uuid, const QString &name, const QString &skinUrl,
                        const QString &capeUrl) {
    QJsonObject textures;
    if (!skinUrl.isEmpty()) {
        textures.insert(QStringLiteral("SKIN"), QJsonObject{{QStringLiteral("url"), skinUrl}});
    }
    if (!capeUrl.isEmpty()) {
        textures.insert(QStringLiteral("CAPE"), QJsonObject{{QStringLiteral("url"), capeUrl}});
    }
    QJsonObject inner;
    inner.insert(QStringLiteral("textures"), textures);
    QJsonObject entry;
    entry.insert(QStringLiteral("name"), QStringLiteral("textures"));
    entry.insert(QStringLiteral("value"),
                 QString::fromLatin1(QJsonDocument(inner).toJson(QJsonDocument::Compact).toBase64()));
    QJsonObject root;
    root.insert(QStringLiteral("id"), uuid);
    root.insert(QStringLiteral("name"), name);
    root.insert(QStringLiteral("properties"), QJsonArray{entry});
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QJsonObject capeObject(const QString &id, const QString &alias, const QString &url, bool active) {
    QJsonObject object;
    object.insert(QStringLiteral("id"), id);
    object.insert(QStringLiteral("alias"), alias);
    object.insert(QStringLiteral("url"), url);
    object.insert(QStringLiteral("active"), active);
    return object;
}

QJsonArray minecraftCapes(const QList<QJsonObject> &capes) {
    QJsonArray array;
    for (const QJsonObject &cape : capes) array.append(cape);
    return array;
}

/// 产品要写出来的 `capes-<uuid>.json` 形状（version 1 + capes[]）。
QByteArray capesCacheFile(const QList<QJsonObject> &capes) {
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("capes"), minecraftCapes(capes));
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

QByteArray minecraftProfileJson(const QString &uuid, const QString &name,
                                const QList<QJsonObject> &capes) {
    QJsonArray array;
    for (const QJsonObject &cape : capes) {
        QJsonObject item;
        item.insert(QStringLiteral("id"), cape.value(QStringLiteral("id")));
        item.insert(QStringLiteral("alias"), cape.value(QStringLiteral("alias")));
        item.insert(QStringLiteral("url"), cape.value(QStringLiteral("url")));
        item.insert(QStringLiteral("state"),
                    cape.value(QStringLiteral("active")).toBool() ? QStringLiteral("ACTIVE")
                                                                  : QStringLiteral("INACTIVE"));
        array.append(item);
    }
    QJsonObject root;
    root.insert(QStringLiteral("id"), uuid);
    root.insert(QStringLiteral("name"), name);
    root.insert(QStringLiteral("skins"), QJsonArray());
    root.insert(QStringLiteral("capes"), array);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QString capeCachePathFor(const QString &uuid) {
    return AppPaths::skinsDir() + QLatin1Char('/') + QStringLiteral("capes-") + uuid +
           QStringLiteral(".json");
}

struct CapeFixtureServer {
    QTcpServer server;
    QString base;
    int totalHits = 0;
    int deviceCodeHits = 0;
    int tokenHits = 0;
    int chainProfileHits = 0;
    int minecraftProfileHits = 0;
    int sessionProfileHits = 0;
    int textureHits = 0;
    int capeWriteHits = 0;
    int tokenStatus = 200;
    QByteArray tokenBody = QByteArrayLiteral("{\"access_token\":\"ms-new\",\"refresh_token\":\"rt-new\",\"expires_in\":3600}");
    QByteArray chainProfileBody;
    QByteArray minecraftProfileBody = QByteArrayLiteral("{\"id\":\"\",\"name\":\"\",\"capes\":[]}");
    QByteArray sessionProfileBody;
    int sessionProfileStatus = 200;
    QHash<QByteArray, QByteArray> textures;
    int textureFailStatus = 429;
    int textureFailuresLeft = 0;
    bool holdMinecraftProfile = false;
    std::function<void()> releaseMinecraftProfile;

    bool start() {
        if (!server.listen(QHostAddress::LocalHost, 0)) return false;
        base = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (QTcpSocket *socket = server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [this, socket] { onReadyRead(socket); });
            }
        });
        return true;
    }

    void resetCounts() {
        totalHits = 0;
        deviceCodeHits = 0;
        tokenHits = 0;
        chainProfileHits = 0;
        minecraftProfileHits = 0;
        sessionProfileHits = 0;
        textureHits = 0;
        capeWriteHits = 0;
    }

    static void reply(QTcpSocket *socket, int status, const QByteArray &body,
                      const QByteArray &type = QByteArrayLiteral("application/json")) {
        if (socket == nullptr) return;
        const QByteArray reason = status == 200 ? QByteArrayLiteral("OK")
                                 : status == 400 ? QByteArrayLiteral("Bad Request")
                                 : status == 404 ? QByteArrayLiteral("Not Found")
                                                 : QByteArrayLiteral("Error");
        socket->write(QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' ' + reason +
                      QByteArrayLiteral("\r\nContent-Type: ") + type +
                      QByteArrayLiteral("\r\nContent-Length: ") +
                      QByteArray::number(body.size()) +
                      QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + body);
        socket->disconnectFromHost();
    }

    void onReadyRead(QTcpSocket *socket) {
        QByteArray buffer = socket->property("buffer").toByteArray() + socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            socket->setProperty("buffer", buffer);
            return;
        }
        int contentLength = 0;
        for (const QByteArray &line : buffer.left(headerEnd).split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.toLower().startsWith("content-length:")) {
                contentLength = trimmed.mid(15).trimmed().toInt();
            }
        }
        const QByteArray rest = buffer.mid(headerEnd + 4);
        if (rest.size() < contentLength) {
            socket->setProperty("buffer", buffer);
            return;
        }
        socket->setProperty("buffer", QByteArray());
        const QList<QByteArray> requestLine =
            buffer.left(buffer.indexOf("\r\n")).split(' ');
        const QByteArray method = requestLine.value(0);
        QByteArray path = requestLine.value(1);
        const int query = path.indexOf('?');
        if (query >= 0) path = path.left(query);
        ++totalHits;

        if (path == "/devicecode") {
            ++deviceCodeHits;
            reply(socket, 200,
                  QByteArrayLiteral("{\"device_code\":\"dc-1\",\"user_code\":\"ABCD-1234\","
                                    "\"verification_uri\":\"https://example.invalid/device\","
                                    "\"expires_in\":900,\"interval\":1}"));
            return;
        }
        if (path == "/token") {
            ++tokenHits;
            reply(socket, tokenStatus, tokenBody);
            return;
        }
        if (path == "/xbl" || path == "/xsts") {
            reply(socket, 200,
                  QByteArrayLiteral("{\"Token\":\"tok\",\"DisplayClaims\":{\"xui\":[{\"uhs\":\"u\"}]}}"));
            return;
        }
        if (path == "/mc") {
            reply(socket, 200,
                  QByteArrayLiteral("{\"access_token\":\"mc-login\",\"expires_in\":86400}"));
            return;
        }
        if (path == "/profile") {
            ++chainProfileHits;
            reply(socket, 200, chainProfileBody);
            return;
        }
        if (path == "/minecraft/profile") {
            ++minecraftProfileHits;
            if (holdMinecraftProfile) {
                QPointer<QTcpSocket> guarded(socket);
                const QByteArray body = minecraftProfileBody;
                releaseMinecraftProfile = [guarded, body]() {
                    if (guarded && guarded->state() == QAbstractSocket::ConnectedState) {
                        reply(guarded, 200, body);
                    }
                };
                return;
            }
            reply(socket, 200, minecraftProfileBody);
            return;
        }
        if (path == "/minecraft/profile/capes/active") {
            Q_UNUSED(method);
            ++capeWriteHits;
            reply(socket, 200, QByteArrayLiteral("{}"));
            return;
        }
        if (path.startsWith("/session/profile/")) {
            ++sessionProfileHits;
            reply(socket, sessionProfileStatus, sessionProfileBody);
            return;
        }
        if (path.startsWith("/texture/")) {
            ++textureHits;
            if (textureFailuresLeft > 0) {
                --textureFailuresLeft;
                reply(socket, textureFailStatus, QByteArrayLiteral("{}"));
                return;
            }
            if (textures.contains(path)) {
                reply(socket, 200, textures.value(path), QByteArrayLiteral("image/png"));
                return;
            }
            reply(socket, 404, QByteArrayLiteral("{}"));
            return;
        }
        reply(socket, 404, QByteArrayLiteral("{}"));
    }
};

void clearAccountState() {
    TokenStore::clear(TokenStore::microsoftKey());
    TokenStore::clear(TokenStore::minecraftKey());
    TokenStore::clear(TokenStore::accountsKey());
    TokenStore::clear(TokenStore::currentUuidKey());
}

void writeAccount(const QString &uuid, const QString &name, int expiresInSecs) {
    QJsonObject microsoft{{QStringLiteral("access_token"), QStringLiteral("ms-") + name},
                          {QStringLiteral("refresh_token"), QStringLiteral("rt-") + name}};
    QJsonObject minecraft{
        {QStringLiteral("access_token"), QStringLiteral("mc-") + name},
        {QStringLiteral("expires_at"),
         QDateTime::currentDateTimeUtc().addSecs(expiresInSecs).toString(Qt::ISODate)},
        {QStringLiteral("name"), name},
        {QStringLiteral("uuid"), uuid}};
    TokenStore::writeJson(TokenStore::microsoftKey(), microsoft);
    TokenStore::writeJson(TokenStore::minecraftKey(), minecraft);
    AccountStore::captureActive();
}

void writeCapeCache(const QString &uuid, const QList<QJsonObject> &capes) {
    QDir().mkpath(AppPaths::skinsDir());
    QFile file(capeCachePathFor(uuid));
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(capesCacheFile(capes));
    }
}

QJsonObject readCapeCacheRoot(const QString &uuid) {
    QFile file(capeCachePathFor(uuid));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

bool cacheActive(const QJsonObject &root, const QString &id) {
    for (const QJsonValue &value : root.value(QStringLiteral("capes")).toArray()) {
        const QJsonObject item = value.toObject();
        if (item.value(QStringLiteral("id")).toString() == id) {
            return item.value(QStringLiteral("active")).toBool();
        }
    }
    return false;
}

void openAccountPage(MainWindow &window) {
    QMetaObject::invokeMethod(&window, "onAccountSkinButtonClicked", Qt::DirectConnection);
    QApplication::processEvents();
    OverlayHost *host = window.findChild<OverlayHost *>();
    pumpUntil([host] { return host != nullptr && host->pageOpen(); }, 5000);
    QApplication::processEvents();
}

void closeAccountPage(MainWindow &window) {
    OverlayHost *host = window.findChild<OverlayHost *>();
    if (host != nullptr && host->isOpen()) host->closeOverlay();
    QApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

AccountSkinDialog *accountDialog(MainWindow &window) {
    return window.findChild<AccountSkinDialog *>();
}

QListWidget *capeListOf(MainWindow &window) {
    auto *dialog = accountDialog(window);
    return dialog != nullptr ? dialog->findChild<QListWidget *>(AccountSkinDialog::capeListName())
                             : nullptr;
}

QLabel *statusErrorOf(MainWindow &window) {
    auto *dialog = accountDialog(window);
    return dialog != nullptr
               ? dialog->findChild<QLabel *>(AccountSkinDialog::statusErrorLabelName())
               : nullptr;
}

}  // namespace

/// 披风列表缓存、后台选中项对齐、启动顺序与贴图重试的界面侧回归。
int MwCapeCacheChecks() {
    const RegionScope region(u"CN");
    const QString originalDir = AppPaths::minecraftDir();
    const QVariant foldersBefore = QSettings().value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = QSettings().value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant sessionBefore = QSettings().value(QStringLiteral("Launcher/SessionServerBase"));
    const QVariant textureBefore = QSettings().value(QStringLiteral("Launcher/TextureBase"));
    const QVariant servicesBefore = QSettings().value(QStringLiteral("Launcher/MinecraftServicesBase"));
    QTemporaryDir root;
    check(root.isValid(), "P0 披风缓存夹具的临时数据根目录建出来了");
    if (!root.isValid()) return 2;
    QSettings().setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    QSettings().setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    QSettings().sync();
    AppPaths::setMinecraftDir(root.path());
    QDir().mkpath(root.path() + QStringLiteral("/libraries"));
    QDir().mkpath(root.path() + QStringLiteral("/assets"));
    QDir().mkpath(root.path() + QStringLiteral("/versions"));

    CapeFixtureServer fixture;
    check(fixture.start(), "P0 本机假接口起得来（认证 / 披风列表 / 会话档案 / 贴图）");
    if (fixture.base.isEmpty()) return 2;
    // MainWindow 构造里的 applySettingsToUi() 会拿这三个设置项重新铺地址覆盖（产品永远为空，
    // 测试靠它们指到夹具）；和别的节一样走产品自己的设置键。
    QSettings().setValue(QStringLiteral("Launcher/SessionServerBase"),
                         fixture.base + QStringLiteral("/session/profile/"));
    QSettings().setValue(QStringLiteral("Launcher/TextureBase"), fixture.base);
    QSettings().setValue(QStringLiteral("Launcher/MinecraftServicesBase"), fixture.base);
    QSettings().sync();

    AuthManager::EndpointOverrides overrides;
    overrides.oauthDeviceCodeUrl = fixture.base + QStringLiteral("/devicecode");
    overrides.oauthTokenUrl = fixture.base + QStringLiteral("/token");
    overrides.xboxLiveAuthUrl = fixture.base + QStringLiteral("/xbl");
    overrides.xstsAuthUrl = fixture.base + QStringLiteral("/xsts");
    overrides.minecraftLoginUrl = fixture.base + QStringLiteral("/mc");
    overrides.minecraftProfileUrl = fixture.base + QStringLiteral("/profile");
    overrides.clientId = QStringLiteral("test-client-id");
    overrides.deviceCodePollIntervalMs = 10;
    overrides.deviceCodeSlowDownStepMs = 10;
    AuthManager::setEndpointOverridesForTest(overrides);
    SkinApi::setBaseUrlOverride(fixture.base);
    PlayerSkinStore::setEndpointOverrides(fixture.base + QStringLiteral("/session/profile/"),
                                          fixture.base);

    const QString skinUrl = fixture.base + QStringLiteral("/texture/skin-a");
    const QString cape1Url = fixture.base + QStringLiteral("/texture/cape-1");
    const QString cape2Url = fixture.base + QStringLiteral("/texture/cape-2");
    const QString capeNewUrl = fixture.base + QStringLiteral("/texture/cape-new");
    fixture.textures.insert(QByteArrayLiteral("/texture/skin-a"), capePngBytes(QColor(40, 200, 80)));
    fixture.textures.insert(QByteArrayLiteral("/texture/cape-1"), capePngBytes(QColor(220, 40, 40), 32));
    fixture.textures.insert(QByteArrayLiteral("/texture/cape-2"), capePngBytes(QColor(40, 80, 220), 32));
    fixture.textures.insert(QByteArrayLiteral("/texture/cape-new"), capePngBytes(QColor(220, 180, 40), 32));

    const auto primeCachedTextures = [&] {
        QDir().mkpath(AppPaths::skinsDir());
        for (const QString &url : {skinUrl, cape1Url, cape2Url, capeNewUrl}) {
            const QString path = PlayerSkinStore::cachePathForUrl(url);
            const QByteArray key =
                url.mid(url.indexOf(QStringLiteral("/texture/"))).toUtf8();
            const QByteArray bytes = fixture.textures.value(key);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) file.write(bytes);
        }
    };
    primeCachedTextures();

    // ---- P1 模拟重开启动器 + 令牌过期：直接展示硬盘里的列表，不报错、不续期 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 200;
        fixture.sessionProfileBody = skinEnvelope(QStringLiteral("c1111111111111111111111111111111"),
                                                  QStringLiteral("CapeA"), skinUrl, cape1Url);
        const QString uuid = QStringLiteral("c1111111111111111111111111111111");
        writeAccount(uuid, QStringLiteral("CapeA"), -3600);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true),
                              capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"),
                                         cape2Url, false)});
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        pumpUntil([&] {
            auto *list = capeListOf(w);
            return list != nullptr && list->count() >= 3;
        }, 1500);
        auto *list = capeListOf(w);
        auto *dialog = accountDialog(w);
        auto *err = statusErrorOf(w);
        check(list != nullptr && list->count() == 3,
              "P1 打开账号页直接看到硬盘里的两件披风（加上「不显示披风」共三格）",
              QString::number(list != nullptr ? list->count() : -1));
        check(err == nullptr || err->text().isEmpty() || !err->isVisibleTo(dialog),
              "P1 令牌过期用缓存时不显示错误提示",
              err != nullptr ? err->text() : QString());
        check(fixture.tokenHits == 0 && fixture.chainProfileHits == 0 &&
                  fixture.minecraftProfileHits == 0,
              "P1 令牌过期时既不自动续期、也不重新请求档案和披风列表",
              QStringLiteral("token=%1 chainProfile=%2 profile=%3")
                  .arg(fixture.tokenHits)
                  .arg(fixture.chainProfileHits)
                  .arg(fixture.minecraftProfileHits));
        closeAccountPage(w);
    }

    // ---- P2 没有任何缓存 + 令牌过期：自动续期一次并拿到列表（不另发列表请求） ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.tokenStatus = 200;
        fixture.tokenBody = QByteArrayLiteral("{\"access_token\":\"ms-new\",\"refresh_token\":\"rt-new\",\"expires_in\":3600}");
        const QString uuid = QStringLiteral("c2222222222222222222222222222222");
        fixture.chainProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("RenewB"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true),
             capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"), cape2Url, false)});
        fixture.minecraftProfileBody = minecraftProfileJson(uuid, QStringLiteral("RenewB"), {});
        writeAccount(uuid, QStringLiteral("RenewB"), -3600);
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        pumpUntil([&] {
            auto *list = capeListOf(w);
            return fixture.tokenHits >= 1 && list != nullptr && list->count() >= 3;
        }, 5000);
        auto *list = capeListOf(w);
        check(fixture.tokenHits == 1 && fixture.chainProfileHits == 1 &&
                  fixture.minecraftProfileHits == 0,
              "P2 没有缓存且令牌过期：自动续期一次，档案自带的披风列表直接用，不再另发列表请求",
              QStringLiteral("token=%1 chainProfile=%2 profile=%3")
                  .arg(fixture.tokenHits)
                  .arg(fixture.chainProfileHits)
                  .arg(fixture.minecraftProfileHits));
        check(list != nullptr && list->count() == 3,
              "P2 自动续期后账号页直接有披风列表",
              QString::number(list != nullptr ? list->count() : -1));
        check(QFile::exists(capeCachePathFor(uuid)),
              "P2 登录或续期拿到列表后写到硬盘",
              capeCachePathFor(uuid));
        closeAccountPage(w);
    }

    // ---- P3 自动续期失败只自动试一次，之后等手动点「刷新档案」 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.tokenStatus = 400;
        fixture.tokenBody = QByteArrayLiteral(
            "{\"error\":\"invalid_grant\",\"error_description\":\"AADSTS70000: expired refresh token\"}");
        const QString uuid = QStringLiteral("c3333333333333333333333333333333");
        writeAccount(uuid, QStringLiteral("FailC"), -3600);
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        pumpUntil([&] { return fixture.tokenHits >= 1; }, 5000);
        spinMs(150);
        auto *dialog = accountDialog(w);
        auto *err = statusErrorOf(w);
        check(fixture.tokenHits == 1,
              "P3 没有缓存且令牌过期：自动续期失败也只试一次",
              QString::number(fixture.tokenHits));
        check(err != nullptr && !err->text().isEmpty() && err->isVisibleTo(dialog),
              "P3 续期失败显示原因",
              err != nullptr ? err->text() : QString());
        closeAccountPage(w);
        openAccountPage(w);
        spinMs(200);
        check(fixture.tokenHits == 1,
              "P3 同一次运行里再次打开账号页不自动重试续期",
              QString::number(fixture.tokenHits));
        if (auto *refresh = dialog != nullptr ? dialog->findChild<QPushButton *>(
                                  AccountSkinDialog::refreshButtonName())
                                            : nullptr) {
            refresh->click();
            pumpUntil([&] { return fixture.tokenHits >= 2; }, 5000);
        }
        check(fixture.tokenHits == 2,
              "P3 点「刷新档案」才再次尝试续期",
              QString::number(fixture.tokenHits));
        closeAccountPage(w);
    }

    // ---- P4 列表里的穿着项同步到主页小人（公开档案取不到时也能穿上） ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        const QString uuid = QStringLiteral("c4444444444444444444444444444444");
        writeAccount(uuid, QStringLiteral("HomeD"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, false),
                              capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"),
                                         cape2Url, true)});
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("HomeD"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, false),
             capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"), cape2Url, true)});
        // 放一份没有披风的档案缓存：开窗先把皮肤画出来，披风要靠列表补上。
        QJsonObject profileCache;
        profileCache.insert(QStringLiteral("version"), 1);
        profileCache.insert(QStringLiteral("skin"), skinUrl);
        profileCache.insert(QStringLiteral("cape"), QString());
        profileCache.insert(QStringLiteral("variant"), QStringLiteral("classic"));
        QDir().mkpath(AppPaths::skinsDir());
        {
            QFile file(PlayerSkinStore::cachedProfilePath(uuid));
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                file.write(QJsonDocument(profileCache).toJson(QJsonDocument::Indented));
            }
        }
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        pumpUntil([&] {
            auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
            return viewer != nullptr && !viewer->cape().isNull() &&
                   viewer->cape().pixelColor(0, 0) == QColor(40, 80, 220);
        }, 4000);
        spinMs(200);
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(viewer != nullptr && !viewer->cape().isNull() &&
                  viewer->cape().pixelColor(0, 0) == QColor(40, 80, 220),
              "P4 披风列表取到后，列表里穿着的那件同步到主页小人",
              viewer != nullptr && !viewer->cape().isNull()
                  ? viewer->cape().pixelColor(0, 0).name()
                  : QStringLiteral("<无披风>"));
        closeAccountPage(w);
    }

    // ---- P5 后台查到当前披风换了 / 不在列表里 / 没穿披风 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 200;
        const QString uuid = QStringLiteral("c5555555555555555555555555555555");
        writeAccount(uuid, QStringLiteral("SyncE"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true),
                              capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"),
                                         cape2Url, false)});
        fixture.sessionProfileBody = skinEnvelope(uuid, QStringLiteral("SyncE"), skinUrl, cape2Url);
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *api = w.findChild<SkinApi *>();
        pumpUntil([&] {
            const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
            if (capes == nullptr) return false;
            for (const OwnedCape &cape : *capes) {
                if (cape.id == QStringLiteral("cape-2") && cape.active) return true;
            }
            return false;
        }, 4000);
        const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
        bool c1Active = true;
        bool c2Active = false;
        if (capes != nullptr) {
            for (const OwnedCape &cape : *capes) {
                if (cape.id == QStringLiteral("cape-1")) c1Active = cape.active;
                if (cape.id == QStringLiteral("cape-2")) c2Active = cape.active;
            }
        }
        check(capes != nullptr && !c1Active && c2Active,
              "P5 后台档案的当前披风换成列表里另一件：选中项跟着变",
              QStringLiteral("list=%1 c1=%2 c2=%3")
                  .arg(capes != nullptr)
                  .arg(c1Active)
                  .arg(c2Active));
        const QJsonObject root = readCapeCacheRoot(uuid);
        check(cacheActive(root, QStringLiteral("cape-2")) &&
                  !cacheActive(root, QStringLiteral("cape-1")),
              "P5 选中项变化写回硬盘");
        spinMs(200);
    }

    // ---- P6 后台档案的当前披风不在列表里：令牌有效时重取一次列表 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 200;
        const QString uuid = QStringLiteral("c6666666666666666666666666666666");
        writeAccount(uuid, QStringLiteral("NewF"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        fixture.sessionProfileBody = skinEnvelope(uuid, QStringLiteral("NewF"), skinUrl, capeNewUrl);
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("NewF"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, false),
             capeObject(QStringLiteral("cape-new"), QStringLiteral("New Cape"), capeNewUrl, true)});
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *api = w.findChild<SkinApi *>();
        pumpUntil([&] {
            const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
            if (capes == nullptr) return false;
            for (const OwnedCape &cape : *capes) {
                if (cape.id == QStringLiteral("cape-new")) return true;
            }
            return false;
        }, 4000);
        spinMs(250);
        const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
        bool hasNew = false;
        bool newActive = false;
        if (capes != nullptr) {
            for (const OwnedCape &cape : *capes) {
                if (cape.id == QStringLiteral("cape-new")) {
                    hasNew = true;
                    newActive = cape.active;
                }
            }
        }
        check(fixture.minecraftProfileHits == 1 && hasNew && newActive,
              "P6 当前披风不在列表里且令牌有效：自动重取一次列表并选中新披风",
              QStringLiteral("profileHits=%1 hasNew=%2 active=%3")
                  .arg(fixture.minecraftProfileHits)
                  .arg(hasNew)
                  .arg(newActive));
        QApplication::processEvents();
    }

    // ---- P7 后台档案说没穿披风：列表全部标为未选中 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 200;
        const QString uuid = QStringLiteral("c7777777777777777777777777777777");
        writeAccount(uuid, QStringLiteral("NoCapeG"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        fixture.sessionProfileBody = skinEnvelope(uuid, QStringLiteral("NoCapeG"), skinUrl, QString());
        MainWindow w;
        w.show();
        QApplication::processEvents();
        auto *api = w.findChild<SkinApi *>();
        pumpUntil([&] {
            const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
            if (capes == nullptr) return false;
            for (const OwnedCape &cape : *capes) {
                if (cape.active) return false;
            }
            return true;
        }, 4000);
        spinMs(200);
        const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
        bool anyActive = true;
        if (capes != nullptr) {
            anyActive = false;
            for (const OwnedCape &cape : *capes) anyActive = anyActive || cape.active;
        }
        const QJsonObject root = readCapeCacheRoot(uuid);
        check(capes != nullptr && !anyActive && !cacheActive(root, QStringLiteral("cape-1")),
              "P7 当前没穿披风：列表全部标为未选中并写回",
              QStringLiteral("anyActive=%1 cachedActive=%2")
                  .arg(anyActive)
                  .arg(cacheActive(root, QStringLiteral("cape-1"))));
    }

    // ---- P8 刚在启动器里换过披风：后台返回旧地址不能把选择改回去 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 200;
        const QString uuid = QStringLiteral("c8888888888888888888888888888888");
        writeAccount(uuid, QStringLiteral("HoldH"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true),
                              capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"),
                                         cape2Url, false)});
        fixture.sessionProfileBody =
            skinEnvelope(uuid, QStringLiteral("HoldH"), skinUrl, cape1Url);
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("HoldH"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true),
             capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"), cape2Url, false)});
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        pumpUntil([&] {
            auto *dialog = accountDialog(w);
            auto *list = capeListOf(w);
            auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
            return dialog != nullptr && dialog->capesOwner() == uuid && list != nullptr &&
                   list->count() >= 3 && viewer != nullptr && !viewer->skin().isNull() &&
                   viewer->skin().pixelColor(0, 0) == QColor(40, 200, 80);
        }, 4000);
        spinMs(150);
        dismissNextPrompt();
        QMetaObject::invokeMethod(&w, "onCapeSelectRequested", Qt::DirectConnection,
                                  Q_ARG(QString, QStringLiteral("cape-2")));
        pumpUntil([&] { return fixture.capeWriteHits >= 1; }, 3000);
        spinMs(200);
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(fixture.capeWriteHits >= 1 && viewer != nullptr && !viewer->cape().isNull() &&
                  viewer->cape().pixelColor(0, 0) == QColor(40, 80, 220),
              "P8 前提：在启动器里换成第二件披风后主页立刻穿上它",
              QStringLiteral("writes=%1 cape=%2 modal=%3/%4")
                  .arg(fixture.capeWriteHits)
                  .arg(viewer != nullptr && !viewer->cape().isNull()
                           ? viewer->cape().pixelColor(0, 0).name()
                           : QStringLiteral("<无披风>"))
                  .arg(g_modalTitle, g_modalText));
        PlayerSkinProfile stale;
        stale.skinUrl = skinUrl;
        stale.capeUrl = cape1Url;
        stale.variant = QStringLiteral("classic");
        for (int feed = 0; feed < 2; ++feed) {
            QMetaObject::invokeMethod(&w, "onSkinProfileReady", Qt::DirectConnection,
                                      Q_ARG(QString, uuid), Q_ARG(PlayerSkinProfile, stale));
            QApplication::processEvents();
        }
        spinMs(250);
        auto *api = w.findChild<SkinApi *>();
        const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
        bool c2Active = false;
        bool c1Active = true;
        if (capes != nullptr) {
            for (const OwnedCape &cape : *capes) {
                if (cape.id == QStringLiteral("cape-2")) c2Active = cape.active;
                if (cape.id == QStringLiteral("cape-1")) c1Active = cape.active;
            }
        }
        check(c2Active && !c1Active && viewer != nullptr && !viewer->cape().isNull() &&
                  viewer->cape().pixelColor(0, 0) == QColor(40, 80, 220),
              "P8 会话档案传播延迟返回旧地址时，列表选中项和主页披风都不回退",
              viewer != nullptr && !viewer->cape().isNull()
                  ? viewer->cape().pixelColor(0, 0).name()
                  : QStringLiteral("<无披风>"));
        closeAccountPage(w);
    }

    // ---- P9 档案没变但披风贴图没画上：下次同一份档案回来要重新取贴图 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        fixture.textureFailuresLeft = 1;
        fixture.textureFailStatus = 429;
        const QString uuid = QStringLiteral("c9999999999999999999999999999999");
        writeAccount(uuid, QStringLiteral("RetryI"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        // 先清掉披风贴图的缓存，让第一趟真的去下（429 = 不追，这样这一条只验重新取）。
        QFile::remove(PlayerSkinStore::cachePathForUrl(cape1Url));
        MainWindow w;
        w.show();
        QApplication::processEvents();
        spinMs(150);
        PlayerSkinProfile profile;
        profile.skinUrl = skinUrl;
        profile.capeUrl = cape1Url;
        profile.variant = QStringLiteral("classic");
        QMetaObject::invokeMethod(&w, "onSkinProfileReady", Qt::DirectConnection,
                                  Q_ARG(QString, uuid), Q_ARG(PlayerSkinProfile, profile));
        pumpUntil([&] { return fixture.textureHits >= 1; }, 3000);
        spinMs(200);
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        const int hitsAfterFirst = fixture.textureHits;
        check(viewer != nullptr && !viewer->skin().isNull() &&
                  viewer->skin().pixelColor(0, 0) == QColor(40, 200, 80) && viewer->cape().isNull(),
              "P9 前提：第一趟皮肤画上了、披风贴图没下下来",
              QStringLiteral("hits=%1 cape=%2")
                  .arg(hitsAfterFirst)
                  .arg(viewer != nullptr && !viewer->cape().isNull()));
        QMetaObject::invokeMethod(&w, "onSkinProfileReady", Qt::DirectConnection,
                                  Q_ARG(QString, uuid), Q_ARG(PlayerSkinProfile, profile));
        pumpUntil([&] {
            return fixture.textureHits > hitsAfterFirst && viewer != nullptr &&
                   !viewer->cape().isNull();
        }, 3000);
        spinMs(150);
        check(fixture.textureHits > hitsAfterFirst && viewer != nullptr &&
                  !viewer->cape().isNull() &&
                  viewer->cape().pixelColor(0, 0) == QColor(220, 40, 40),
              "P9 档案没变但披风没画上：同一份档案再来时重新取披风贴图并画出来",
              QStringLiteral("hits=%1 cape=%2")
                  .arg(fixture.textureHits)
                  .arg(viewer != nullptr && !viewer->cape().isNull()));
    }

    // ---- P10 构造函数返回时没有读缓存、没有发请求；首帧之后才加载 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        const QString uuid = QStringLiteral("caaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        writeAccount(uuid, QStringLiteral("DeferJ"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        QJsonObject profileCache;
        profileCache.insert(QStringLiteral("version"), 1);
        profileCache.insert(QStringLiteral("skin"), skinUrl);
        profileCache.insert(QStringLiteral("cape"), QString());
        profileCache.insert(QStringLiteral("variant"), QStringLiteral("classic"));
        QDir().mkpath(AppPaths::skinsDir());
        {
            QFile file(PlayerSkinStore::cachedProfilePath(uuid));
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                file.write(QJsonDocument(profileCache).toJson(QJsonDocument::Indented));
            }
        }
        MainWindow w;
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(viewer != nullptr && viewer->skin() == SkinModel::defaultSteveSkin(),
              "P10 MainWindow 构造函数返回时小人还是默认外观（没有读皮肤缓存）");
        check(fixture.sessionProfileHits == 0 && fixture.minecraftProfileHits == 0 &&
                  fixture.textureHits == 0,
              "P10 构造函数返回时一个皮肤/披风请求都没发",
              QStringLiteral("session=%1 profile=%2 texture=%3")
                  .arg(fixture.sessionProfileHits)
                  .arg(fixture.minecraftProfileHits)
                  .arg(fixture.textureHits));
        w.show();
        QApplication::processEvents();
        pumpUntil([&] {
            auto *v = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
            return v != nullptr && v->skin().pixelColor(0, 0) == QColor(40, 200, 80);
        }, 4000);
        viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(viewer != nullptr && viewer->skin().pixelColor(0, 0) == QColor(40, 200, 80),
              "P10 窗口显示、首帧画完后才加载并画上缓存里的皮肤",
              viewer != nullptr ? viewer->skin().pixelColor(0, 0).name() : QString());
    }

    // ---- P11 启动时令牌有效且没有披风列表缓存：窗口出来后后台取一次 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        const QString uuid = QStringLiteral("cbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        writeAccount(uuid, QStringLiteral("StartK"), 30 * 86400);
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("StartK"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true)});
        MainWindow w;
        check(fixture.minecraftProfileHits == 0 && fixture.tokenHits == 0,
              "P11 启动构造阶段不请求披风列表、也不续期");
        w.show();
        QApplication::processEvents();
        pumpUntil([&] { return fixture.minecraftProfileHits >= 1; }, 4000);
        check(fixture.minecraftProfileHits == 1 && fixture.tokenHits == 0,
              "P11 令牌有效且硬盘没有披风列表：窗口出来后后台取一次，不续期",
              QStringLiteral("profileHits=%1 tokenHits=%2")
                  .arg(fixture.minecraftProfileHits)
                  .arg(fixture.tokenHits));
        auto *api = w.findChild<SkinApi *>();
        pumpUntil([&] {
            const auto *capes = api != nullptr ? api->cachedCapes(uuid) : nullptr;
            return capes != nullptr && !capes->isEmpty();
        }, 3000);
        check(QFile::exists(capeCachePathFor(uuid)),
              "P11 后台取到的列表写到硬盘");
    }

    // ---- P12 登录拿到的披风列表直接落盘，不需要再发一笔请求 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        fixture.tokenStatus = 200;
        fixture.tokenBody = QByteArrayLiteral("{\"access_token\":\"ms-login\",\"refresh_token\":\"rt-login\",\"expires_in\":3600}");
        const QString uuid = QStringLiteral("cc000000000000000000000000000000");
        fixture.chainProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("LoginC"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true),
             capeObject(QStringLiteral("cape-2"), QStringLiteral("MineCon 2016"), cape2Url, false)});
        fixture.minecraftProfileBody = minecraftProfileJson(uuid, QStringLiteral("LoginC"), {});
        MainWindow w;
        w.show();
        QApplication::processEvents();
        openAccountPage(w);
        auto *auth = w.findChild<AuthManager *>();
        auto *api = w.findChild<SkinApi *>();
        // 不让登录卡打开（那也是一条提示，探针会把它当成要关的东西点掉）；这里只验登录链拿到的
        // 披风列表直接进缓存和账号页。
        if (auth != nullptr) {
            QObject::disconnect(auth, &AuthManager::deviceCodeReady, nullptr, nullptr);
        }
        check(auth != nullptr && auth->loginMicrosoft(), "P12 登录流程开得起来");
        dismissNextPrompt();
        pumpUntil([&] {
            return auth != nullptr && auth->loggedIn() &&
                   AccountStore::activeUuid() == uuid && !auth->loginInFlight() &&
                   QFile::exists(capeCachePathFor(uuid));
        }, 6000);
        const QString loginDetail =
            QStringLiteral("active=%1 profileHits=%2 device=%3 token=%4 chain=%5 loggedIn=%6 "
                           "inFlight=%7 modal=%8/%9")
                .arg(AccountStore::activeUuid())
                .arg(fixture.minecraftProfileHits)
                .arg(fixture.deviceCodeHits)
                .arg(fixture.tokenHits)
                .arg(fixture.chainProfileHits)
                .arg(auth != nullptr && auth->loggedIn())
                .arg(auth != nullptr && auth->loginInFlight())
                .arg(g_modalTitle, g_modalText);
        pumpUntil([&] {
            auto *list = capeListOf(w);
            return list != nullptr && list->count() >= 3;
        }, 3000);
        spinMs(150);
        auto *list = capeListOf(w);
        check(AccountStore::activeUuid() == uuid && fixture.minecraftProfileHits == 0,
              "P12 登录成功后的披风列表直接用档案响应，不另发 /minecraft/profile",
              loginDetail);
        check(list != nullptr && list->count() == 3,
              "P12 登录成功后账号页立刻有列表",
              QString::number(list != nullptr ? list->count() : -1));
        check(auth != nullptr && api != nullptr && api->cachedCapes(uuid, true) != nullptr,
              "P12 登录成功时刚存进来的列表没有被 discardCapes 删掉");
        closeAccountPage(w);
    }

    // ---- P13 换账号 / 登出后晚回来的列表不能把上一个人的披风画上去 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        fixture.holdMinecraftProfile = true;
        fixture.releaseMinecraftProfile = {};
        const QString uuid = QStringLiteral("cd000000000000000000000000000000");
        writeAccount(uuid, QStringLiteral("LateL"), 30 * 86400);
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("LateL"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true)});
        const QString offlineUuid = AccountStore::offlineUuidFor(QStringLiteral("LateB"));
        QString switchError;
        check(AccountStore::addOffline(QStringLiteral("LateB"), &switchError) &&
                  AccountStore::activate(uuid, &switchError),
              "P13 前提：列表里备好另一个账号并切回 LateL", switchError);
        MainWindow w;
        w.show();
        QApplication::processEvents();
        const bool requested = pumpUntil([&] { return bool(fixture.releaseMinecraftProfile); }, 3000);
        check(requested && fixture.minecraftProfileHits == 1,
              "P13 启动后的后台列表请求已经发出、还等在路上",
              QStringLiteral("requested=%1 hits=%2")
                  .arg(requested)
                  .arg(fixture.minecraftProfileHits));
        dismissNextPrompt();
        QMetaObject::invokeMethod(&w, "onAccountSwitchRequested", Qt::DirectConnection,
                                  Q_ARG(QString, offlineUuid));
        QApplication::processEvents();
        if (fixture.releaseMinecraftProfile) {
            std::exchange(fixture.releaseMinecraftProfile, {})();
        }
        spinMs(300);
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(AccountStore::activeUuid() == offlineUuid && viewer != nullptr &&
                  viewer->cape().isNull(),
              "P13 切到另一个账号后，晚回来的上一个人披风列表不画到主页",
              QStringLiteral("active=%1 cape=%2")
                  .arg(AccountStore::activeUuid())
                  .arg(viewer != nullptr && !viewer->cape().isNull()));
    }
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        fixture.holdMinecraftProfile = true;
        fixture.releaseMinecraftProfile = {};
        const QString uuid = QStringLiteral("ce000000000000000000000000000000");
        writeAccount(uuid, QStringLiteral("LateM"), 30 * 86400);
        fixture.minecraftProfileBody = minecraftProfileJson(
            uuid, QStringLiteral("LateM"),
            {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"), cape1Url, true)});
        MainWindow w;
        w.show();
        QApplication::processEvents();
        const bool requested = pumpUntil([&] { return bool(fixture.releaseMinecraftProfile); }, 3000);
        check(requested && fixture.minecraftProfileHits == 1,
              "P13b 启动后的后台列表请求已经发出、还等在路上",
              QStringLiteral("requested=%1 hits=%2")
                  .arg(requested)
                  .arg(fixture.minecraftProfileHits));
        AccountStore::logout();
        if (auto *auth = w.findChild<AuthManager *>()) auth->reloadStoredAccount();
        openAccountPage(w);
        QApplication::processEvents();
        if (fixture.releaseMinecraftProfile) {
            std::exchange(fixture.releaseMinecraftProfile, {})();
        }
        spinMs(300);
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(AccountStore::activeUuid().isEmpty() && viewer != nullptr &&
                  viewer->cape().isNull(),
              "P13b 登出后，晚回来的披风列表不画到主页",
              QStringLiteral("active=%1 cape=%2")
                  .arg(AccountStore::activeUuid())
                  .arg(viewer != nullptr && !viewer->cape().isNull()));
        closeAccountPage(w);
        fixture.holdMinecraftProfile = false;
    }

    // ---- P14 删除账号时把披风列表缓存文件一起删掉 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        const QString uuid = QStringLiteral("cfffffffffffffffffffffffffffffff");
        writeAccount(uuid, QStringLiteral("DeleteN"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        check(QFile::exists(capeCachePathFor(uuid)),
              "P14 前提：这个账号的披风列表缓存文件在盘上");
        MainWindow w;
        w.show();
        QApplication::processEvents();
        answerNextPrompt(0);
        QMetaObject::invokeMethod(&w, "onAccountRemoveRequested", Qt::DirectConnection,
                                  Q_ARG(QString, uuid));
        QApplication::processEvents();
        spinMs(150);
        check(!QFile::exists(capeCachePathFor(uuid)),
              "P14 删除账号后披风列表缓存文件也删掉", capeCachePathFor(uuid));
    }

    // ---- P15 直接进 HUD：HUD 先出来，之后也把缓存里的皮肤加载上 ----
    {
        clearAccountState();
        fixture.resetCounts();
        fixture.sessionProfileStatus = 404;
        const QString uuid = QStringLiteral("d1111111111111111111111111111111");
        writeAccount(uuid, QStringLiteral("HudP"), 30 * 86400);
        writeCapeCache(uuid, {capeObject(QStringLiteral("cape-1"), QStringLiteral("Migrator"),
                                         cape1Url, true)});
        QJsonObject profileCache;
        profileCache.insert(QStringLiteral("version"), 1);
        profileCache.insert(QStringLiteral("skin"), skinUrl);
        profileCache.insert(QStringLiteral("cape"), QString());
        profileCache.insert(QStringLiteral("variant"), QStringLiteral("classic"));
        QDir().mkpath(AppPaths::skinsDir());
        {
            QFile file(PlayerSkinStore::cachedProfilePath(uuid));
            if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                file.write(QJsonDocument(profileCache).toJson(QJsonDocument::Indented));
            }
        }
        MainWindow w;
        auto *viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(viewer != nullptr && viewer->skin() == SkinModel::defaultSteveSkin(),
              "P15 MainWindow 构造函数返回时还没读取皮肤缓存");
        w.showHud();
        QApplication::processEvents();
        pumpUntil([&] {
            auto *v = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
            return v != nullptr && v->skin().pixelColor(0, 0) == QColor(40, 200, 80);
        }, 4000);
        viewer = byObjectName<SkinViewer>(&w, MainWindowUI::skinViewerName());
        check(w.hudWindow() != nullptr && w.hudWindow()->isVisible() && viewer != nullptr &&
                  viewer->skin().pixelColor(0, 0) == QColor(40, 200, 80),
              "P15 直接进 HUD 时 HUD 先出来，随后缓存皮肤也加载上了",
              viewer != nullptr ? viewer->skin().pixelColor(0, 0).name() : QString());
    }

    clearAccountState();
    SkinApi::setBaseUrlOverride(QString());
    PlayerSkinStore::setEndpointOverrides({}, {});
    AuthManager::setEndpointOverridesForTest({});
    QSettings().setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    QSettings().setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    if (sessionBefore.isValid()) QSettings().setValue(QStringLiteral("Launcher/SessionServerBase"), sessionBefore);
    else QSettings().remove(QStringLiteral("Launcher/SessionServerBase"));
    if (textureBefore.isValid()) QSettings().setValue(QStringLiteral("Launcher/TextureBase"), textureBefore);
    else QSettings().remove(QStringLiteral("Launcher/TextureBase"));
    if (servicesBefore.isValid()) QSettings().setValue(QStringLiteral("Launcher/MinecraftServicesBase"), servicesBefore);
    else QSettings().remove(QStringLiteral("Launcher/MinecraftServicesBase"));
    QSettings().sync();
    AppPaths::setMinecraftDir(originalDir);
    return 0;
}
