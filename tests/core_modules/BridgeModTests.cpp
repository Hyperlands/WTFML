/**
 * @file BridgeModTests.cpp
 * @brief 游戏内提问（#204）的配套模组：清单解析、查盘、落盘、拼启动参数，以及按清单联网下载。
 *
 * 联网那两节用自己起的一台本机假服务器（127.0.0.1、随机端口）：地址由
 * `BridgeMod::setReleaseBaseOverride()` 换成它，一条都不出网。
 */

#include "Support.hpp"

#include "agent/AgentSettings.hpp"
#include "launcher/BridgeMod.hpp"
#include "launcher/BridgeModFetcher.hpp"
#include "util/AppPaths.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QScopeGuard>
#include <QSettings>
#include <QTcpServer>
#include <QTimer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>

#include <functional>
#include <memory>

namespace {

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/// 五个目标那五条，`files` 里每条都合格（名字、哈希、大小）。
QJsonObject goodFiles(const QHash<QString, QByteArray> &bodies) {
    QJsonObject files;
    for (auto it = bodies.cbegin(); it != bodies.cend(); ++it) {
        files.insert(it.key(),
                     QJsonObject{{QStringLiteral("name"),
                                  QStringLiteral("wtfml-bridge-%1-1.0.0.jar").arg(it.key())},
                                 {QStringLiteral("sha256"), sha256Hex(*it)},
                                 {QStringLiteral("size"), double(it->size())}});
    }
    return files;
}

QByteArray manifestPayload(const QJsonObject &files, const QJsonValue &protocol = 1,
                           const QString &version = QStringLiteral("1.0.0")) {
    QJsonObject root;
    root.insert(QStringLiteral("protocol"), protocol);
    root.insert(QStringLiteral("version"), version);
    root.insert(QStringLiteral("files"), files);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

/// 一条"其它都对、只坏一样"的清单：把 @p good 里的第 @p key 条改掉 @p field 那一格。
QByteArray payloadWith(const QJsonObject &good, const QString &key, const QString &field,
                       const QJsonValue &value) {
    QJsonObject files = good;
    QJsonObject entry = files.value(key).toObject();
    if (value.isUndefined()) {
        entry.remove(field);
    } else {
        entry.insert(field, value);
    }
    files.insert(key, entry);
    return manifestPayload(files);
}

/// 等 @p ready 成立（最多 @p timeoutMs）；期间排事件循环 —— 假服务器与 QNAM 都在这一条线程上。
bool waitUntil(const std::function<bool()> &ready, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (!ready()) {
        if (timer.elapsed() > timeoutMs) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return true;
}

/// 一台只答"按路径取文件"的假 Release（127.0.0.1、随机端口）。
///
/// NOTE: 正文按 `Content-Length` 收全了再答，答完带 `Connection: close` 关掉 —— 复用连接上
/// 只答一发的那种写法在第二个请求上会一声不响地不答（`tests/core_modules/Support.hpp` 的
/// `FakeCurseForgeApi` 那一节解释过同一件事）。
struct FakeReleaseServer {
    QTcpServer server;
    QHash<QString, QByteArray> bodies;  ///< 路径 → 正文
    QHash<QString, QString> redirects;  ///< 路径 → 跳到哪儿
    QStringList requested;              ///< 每一发问的路径（按到的次序）

    bool start() {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this]() {
            while (QTcpSocket *socket = server.nextPendingConnection()) {
                socket->setParent(&server);
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [this, socket]() { onReadyRead(socket); });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }

    /// 假 Release 的根：和真地址同一个形状（`…/<仓库>/releases`）。
    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1/releases").arg(server.serverPort()); }

    void onReadyRead(QTcpSocket *socket) {
        QByteArray buffer = socket->property("buffer").toByteArray() + socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            socket->setProperty("buffer", buffer);
            return;
        }
        const QByteArray head = buffer.left(headerEnd);
        socket->setProperty("buffer", QByteArray());
        QString path;
        for (const QByteArray &line : head.split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.startsWith(QByteArrayLiteral("GET "))) {
                // 只取路径那一截（去掉 `/releases` 前缀），查表用。
                const QString target = QString::fromUtf8(trimmed.split(' ').value(1));
                path = target.startsWith(QStringLiteral("/releases/")) ? target.mid(10) : target;
            }
        }
        requested << path;
        const QString location = redirects.value(path);
        if (!location.isEmpty()) {
            socket->write(QByteArrayLiteral("HTTP/1.1 302 Found\r\nLocation: ") + location.toUtf8() +
                          QByteArrayLiteral("\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
            socket->flush();
            socket->disconnectFromHost();
            return;
        }
        const QByteArray payload = bodies.value(path);
        const int status = bodies.contains(path) ? 200 : 404;
        socket->write(QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(status) + ' ' +
                      (status == 200 ? QByteArrayLiteral("OK") : QByteArrayLiteral("Not Found")) +
                      QByteArrayLiteral("\r\nContent-Type: application/octet-stream\r\nContent-Length: ") +
                      QByteArray::number(payload.size()) +
                      QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + payload);
        socket->flush();
        socket->disconnectFromHost();
    }
};


}  // namespace

void runBridgeModTests() {
    section("bridge mod: 清单解析、按需下载与查盘、拼参数");
    QTemporaryDir temp;
    check(temp.isValid(), "bridge：临时数据根");
    const QString previousOverride = AppPaths::localDataRootOverride();
    AppPaths::setLocalDataRootOverride(temp.path());
    const auto restoreDataRoot = qScopeGuard([previousOverride] {
        AppPaths::setLocalDataRootOverride(previousOverride);
        BridgeMod::setReleaseBaseOverride(QString());
    });

    // ---- 加载器键归一、清单键与制品名 ----
    check(BridgeMod::jarLoader(QStringLiteral("fabric-loader")) == QStringLiteral("fabric") &&
              BridgeMod::jarLoader(QStringLiteral("quilt-loader")) == QStringLiteral("fabric") &&
              BridgeMod::jarLoader(QStringLiteral("forge")) == QStringLiteral("forge") &&
              BridgeMod::jarLoader(QStringLiteral("neoforge")) == QStringLiteral("neoforge") &&
              BridgeMod::jarLoader(QString()).isEmpty() &&
              BridgeMod::jarLoader(QStringLiteral("optifine")).isEmpty(),
          "bridge：加载器键归一（Quilt 用 Fabric 的那一份，纯原版与 OptiFine 没有）");
    check(BridgeMod::manifestKey(QStringLiteral("fabric-loader"), QStringLiteral("1.21.1")) ==
                  QStringLiteral("fabric-1.21.1") &&
              BridgeMod::manifestKey(QStringLiteral("quilt-loader"), QStringLiteral("26.2")) ==
                  QStringLiteral("fabric-26.2") &&
              BridgeMod::manifestKey(QStringLiteral("neoforge"), QStringLiteral("1.21.1")) ==
                  QStringLiteral("neoforge-1.21.1") &&
              BridgeMod::manifestKey(QStringLiteral("fabric-loader"), QString()).isEmpty() &&
              BridgeMod::manifestKey(QStringLiteral("fabric-loader"), QStringLiteral("../x")).isEmpty() &&
              BridgeMod::manifestKey(QString(), QStringLiteral("26.2")).isEmpty(),
          "bridge：清单的键是 <加载器>-<Minecraft 版本>，不像路径段的版本不收");
    check(BridgeMod::artifactName(QStringLiteral("forge"), QStringLiteral("1.20.1")) ==
                  QStringLiteral("wtfml-bridge-forge-1.20.1") &&
              BridgeMod::artifactName(QStringLiteral("optifine"), QStringLiteral("1.20.1")).isEmpty(),
          "bridge：Maven 制品名不带模组版本");

    // ---- 发布版的地址固定在 GitHub ----
    check(BridgeMod::manifestUrl() ==
                  QStringLiteral(
                      "https://github.com/Hyperlands/WTFML-Bridge/releases/latest/download/index.json") &&
              BridgeMod::jarUrl(QStringLiteral("1.0.0"),
                                   QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar")) ==
                  QStringLiteral("https://github.com/Hyperlands/WTFML-Bridge/releases/download/v1.0.0/"
                                 "wtfml-bridge-fabric-1.21.1-1.0.0.jar"),
          "bridge：清单走 latest/download，jar 跟清单的版本走（不用 latest）",
          BridgeMod::jarUrl(QStringLiteral("1.0.0"), QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar")));
    check(BridgeMod::jarUrl(QStringLiteral("1.0.0"), QStringLiteral("../evil.jar")).isEmpty() &&
              BridgeMod::jarUrl(QStringLiteral("../1"), QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar"))
                  .isEmpty(),
          "bridge：带路径的版本号与文件名拼不出地址");

    // ---- 清单解析：一份正常的有五项 ----
    QHash<QString, QByteArray> jarBodies;
    jarBodies.insert(QStringLiteral("fabric-1.20.1"), QByteArray("PK\x03\x04" "fabric-1.20.1-bridge"));
    jarBodies.insert(QStringLiteral("fabric-1.21.1"), QByteArray("PK\x03\x04" "fabric-1.21.1-bridge"));
    jarBodies.insert(QStringLiteral("fabric-26.2"), QByteArray("PK\x03\x04" "fabric-26.2-bridge"));
    jarBodies.insert(QStringLiteral("forge-1.20.1"), QByteArray("PK\x03\x04" "forge-1.20.1-bridge"));
    jarBodies.insert(QStringLiteral("neoforge-1.21.1"), QByteArray("PK\x03\x04" "neoforge-1.21.1-bridge"));
    const QJsonObject good = goodFiles(jarBodies);
    {
        QString problem;
        const BridgeMod::Manifest manifest = BridgeMod::parseManifest(manifestPayload(good), &problem);
        const BridgeMod::File fabric = manifest.fileFor(QStringLiteral("fabric-1.21.1"));
        check(manifest.isValid() && manifest.protocol == 1 &&
                  manifest.version == QStringLiteral("1.0.0") && manifest.files.size() == 5 && problem.isEmpty(),
              "bridge 清单：正常的一份读出五项", problem);
        check(fabric.isValid() && fabric.name == QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar") &&
                  fabric.sha256 == sha256Hex(jarBodies.value(QStringLiteral("fabric-1.21.1"))) &&
                  fabric.size == jarBodies.value(QStringLiteral("fabric-1.21.1")).size(),
              "bridge 清单：文件名、哈希、大小三样都读对", fabric.name);
        check(!manifest.fileFor(QStringLiteral("fabric-1.22")).isValid(),
              "bridge 清单：没有这个键时回空值");

        // 多出来的字段（新模组往后加的那种）忽略，不影响解析。
        QJsonObject extended = good;
        QJsonObject entry = extended.value(QStringLiteral("fabric-26.2")).toObject();
        entry.insert(QStringLiteral("notes"), QStringLiteral("ignored"));
        extended.insert(QStringLiteral("fabric-26.2"), entry);
        QByteArray payload = manifestPayload(extended);
        payload.replace("\"protocol\":1", "\"protocol\":1,\"channel\":\"stable\"");
        check(BridgeMod::parseManifest(payload, &problem).files.size() == 5,
              "bridge 清单：不认识的字段忽略");
    }

    // ---- 清单解析：不合格的整份不用 ----
    {
        QString problem;
        const auto rejected = [&problem](const QByteArray &payload) {
            problem.clear();
            const BridgeMod::Manifest manifest = BridgeMod::parseManifest(payload, &problem);
            return !manifest.isValid() && !problem.isEmpty();
        };
        check(rejected(manifestPayload(good, 2)) && rejected(manifestPayload(good, QStringLiteral("1"))) &&
                  rejected(manifestPayload(good, QJsonValue())),
              "bridge 清单：protocol 不是 1 的整份不用", problem);
        check(rejected(manifestPayload(good, 1, QString())) &&
                  rejected(manifestPayload(good, 1, QStringLiteral("../1.0.0"))),
              "bridge 清单：版本号空着或带路径的不用", problem);

        const QString key = QStringLiteral("fabric-1.21.1");
        check(rejected(payloadWith(good, key, QStringLiteral("name"),
                                   QStringLiteral("../wtfml-bridge-fabric-1.21.1-1.0.0.jar"))) &&
                  rejected(payloadWith(good, key, QStringLiteral("name"),
                                       QStringLiteral("jars/wtfml-bridge-fabric-1.21.1-1.0.0.jar"))) &&
                  rejected(payloadWith(good, key, QStringLiteral("name"),
                                       QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar/../x.jar"))),
              "bridge 清单：文件名带路径的整份不用", problem);
        check(rejected(payloadWith(good, key, QStringLiteral("name"),
                                   QStringLiteral("wtfml-bridge-fabric-1.20.1-1.0.0.jar"))) &&
                  rejected(payloadWith(good, key, QStringLiteral("name"),
                                       QStringLiteral("wtfml-bridge-neoforge-1.21.1-1.0.0.jar"))) &&
                  rejected(payloadWith(good, key, QStringLiteral("name"), QStringLiteral("bridge.jar"))),
              "bridge 清单：名字和键对不上的整份不用", problem);
        check(rejected(payloadWith(good, key, QStringLiteral("sha256"), QString(63, QLatin1Char('a')))) &&
                  rejected(payloadWith(good, key, QStringLiteral("sha256"), QString(64, QLatin1Char('z')))) &&
                  rejected(payloadWith(good, key, QStringLiteral("sha256"), QString())),
              "bridge 清单：sha256 不是 64 位十六进制的整份不用", problem);
        check(rejected(payloadWith(good, key, QStringLiteral("size"), 0)) &&
                  rejected(payloadWith(good, key, QStringLiteral("size"), -1)) &&
                  rejected(payloadWith(good, key, QStringLiteral("size"), double(BridgeMod::kMaxJarBytes + 1))) &&
                  rejected(payloadWith(good, key, QStringLiteral("size"), 36150.5)) &&
                  rejected(payloadWith(good, key, QStringLiteral("size"), QStringLiteral("36150"))),
              "bridge 清单：大小越界（1 字节到 1 MiB 之外、带小数、不是数字）的整份不用", problem);
        check(!rejected(payloadWith(good, key, QStringLiteral("size"), 1)) &&
                  !rejected(payloadWith(good, key, QStringLiteral("size"), double(BridgeMod::kMaxJarBytes))),
              "bridge 清单：1 字节与 1 MiB 这两个边界收");
        // 键本身不像 `<加载器>-<Minecraft 版本>`：整份不用。
        QJsonObject oddKeys = good;
        QJsonObject entry = oddKeys.value(key).toObject();
        oddKeys.remove(key);
        oddKeys.insert(QStringLiteral("../fabric-1.21.1"), entry);
        check(rejected(manifestPayload(oddKeys)),
              "bridge 清单：键不像 <加载器>-<Minecraft 版本> 的整份不用", problem);
        check(rejected(QByteArray("not json at all")) && rejected(QByteArray("[]")) &&
                  rejected(QByteArray()) && rejected(manifestPayload(QJsonObject())),
              "bridge 清单：不是 JSON、不是对象、没有 files、files 是空的都不用", problem);
    }

    // ---- 清单落盘：不合格的一个字节都不写，合格的读得回来 ----
    {
        QString problem;
        check(!BridgeMod::saveManifest(manifestPayload(good, 2), &problem) && !problem.isEmpty() &&
                  !QFile::exists(BridgeMod::manifestPath()),
              "bridge 清单落盘：不合格的不写盘", problem);
        problem.clear();
        check(BridgeMod::saveManifest(manifestPayload(good), &problem) && problem.isEmpty(),
              "bridge 清单落盘：合格的写到 <根>/bridge-mod/index.json", problem);
        check(BridgeMod::manifestPath() ==
                  QDir::cleanPath(temp.path()) + QStringLiteral("/bridge-mod/index.json"),
              "bridge 清单：落在本地数据根下的 bridge-mod", BridgeMod::manifestPath());
        const BridgeMod::Manifest loaded = BridgeMod::loadManifest();
        check(loaded.isValid() && loaded.files.size() == 5 && loaded.version == QStringLiteral("1.0.0"),
              "bridge 清单落盘：读回来还是那五项");
    }

    // ---- 落盘到 Maven 目录、查盘 ----
    {
        const QString key = QStringLiteral("fabric-1.21.1");
        const QString artifact = QStringLiteral("wtfml-bridge-fabric-1.21.1");
        const QByteArray bytes = jarBodies.value(key);
        const QString hash = sha256Hex(bytes);
        const BridgeMod::File file = BridgeMod::parseManifest(manifestPayload(good)).fileFor(key);
        check(BridgeMod::mavenRoot() == QDir::cleanPath(temp.path()) + QStringLiteral("/bridge-mod"),
              "bridge 落盘：Maven 根在本地数据根下的 bridge-mod", BridgeMod::mavenRoot());

        // 盘上没有：installedJar 回空串（要向网上下）。
        check(BridgeMod::installedJar(artifact, file).isEmpty(), "bridge 查盘：还没落盘时找不到");

        QString problem;
        const QString placed = BridgeMod::placeJar(artifact, bytes, hash, &problem);
        const QString expected = QDir::toNativeSeparators(
            QDir::cleanPath(temp.path()) + QStringLiteral("/bridge-mod/wtfml/") + artifact + QLatin1Char('/') +
            hash.left(8) + QLatin1Char('/') + artifact + QLatin1Char('-') + hash.left(8) +
            QStringLiteral(".jar"));
        check(placed == expected && problem.isEmpty(),
              "bridge 落盘：按 Maven 目录摆（<根>/wtfml/<制品>/<哈希前 8 位>/<制品>-<哈希>.jar）", placed);
        QFile written(expected);
        check(written.open(QIODevice::ReadOnly) && written.readAll() == bytes, "bridge 落盘：写出来的内容一致");
        written.close();

        // 盘上有清单里那一份（大小与哈希都对）：直接用，不用联网。
        check(QFile::remove(expected + QStringLiteral(".verified")) && BridgeMod::latestJar(artifact).isEmpty(),
              "bridge 旧缓存：只有短哈希时不允许离线回退");
        const QString installed = BridgeMod::installedJar(artifact, file);
        check(installed == expected && !installed.isEmpty(),
              "bridge 查盘：清单里那份已在盘上就用它（不联网）", installed);
        check(BridgeMod::latestJar(artifact) == expected, "bridge 旧缓存：完整校验后可再次离线使用");

        // 已存在、大小一致、内容也对：不重写（看修改时间没动）。
        const QDateTime stamp = QDateTime::currentDateTime().addSecs(-120);
        {
            QFile stamped(expected);
            check(stamped.open(QIODevice::ReadWrite) &&
                      stamped.setFileTime(stamp, QFileDevice::FileModificationTime),
                  "bridge 落盘：把修改时间往前拨两分钟");
            stamped.close();
        }
        QString sameProblem;
        const QString same = BridgeMod::placeJar(artifact, bytes, hash, &sameProblem);
        check(same == expected && sameProblem.isEmpty() &&
                  QFileInfo(expected).lastModified().toMSecsSinceEpoch() == stamp.toMSecsSinceEpoch(),
              "bridge 落盘：已存在、大小与哈希都对就原样留着（不重写）", sameProblem);

        // 大小一样、内容不对：重写成对的那一份（只比大小就会一直留着一份写坏的）。
        QFile tamper(expected);
        const QByteArray marker(bytes.size(), 'x');
        check(tamper.open(QIODevice::WriteOnly) && tamper.write(marker) == marker.size(),
              "bridge 落盘：把落点改成同样大小的别的字节");
        tamper.close();
        check(BridgeMod::installedJar(artifact, file).isEmpty(),
              "bridge 查盘：大小对、哈希不对的那份不算已落盘");
        QString againProblem;
        const QString again = BridgeMod::placeJar(artifact, bytes, hash, &againProblem);
        QFile after(expected);
        check(again == expected && after.open(QIODevice::ReadOnly) && after.readAll() == bytes,
              "bridge 落盘：盘上那份大小一样而内容不对的重写", againProblem);
        after.close();
        check(BridgeMod::installedJar(artifact, file) == expected,
              "bridge 查盘：重写之后查盘又认得那一份");

        check(BridgeMod::placeJar(QStringLiteral("../x"), bytes, hash, &problem).isEmpty() &&
                  !problem.isEmpty(),
              "bridge 落盘：制品名带路径的不写", problem);
        check(BridgeMod::placeJar(artifact, QByteArray(), hash, &problem).isEmpty() && !problem.isEmpty(),
              "bridge 落盘：空内容不写", problem);
        check(BridgeMod::placeJar(artifact, bytes, QStringLiteral("short"), &problem).isEmpty() &&
                  !problem.isEmpty(),
              "bridge 落盘：哈希不是 64 位十六进制的不写", problem);
    }

    // ---- 下不动时拿盘上同一个键的旧版兜底 ----
    {
        const QString artifact = QStringLiteral("wtfml-bridge-forge-1.20.1");
        const QByteArray oldBytes = jarBodies.value(QStringLiteral("forge-1.20.1"));
        const QByteArray newBytes = oldBytes + QByteArray("v2");
        const QString oldHash = sha256Hex(oldBytes).left(8);
        const QString newHash = sha256Hex(newBytes).left(8);
        const QString oldPath = BridgeMod::placeJar(artifact, oldBytes, sha256Hex(oldBytes));
        // 把旧版那份的修改时间往前拨一分钟：两份的先后不靠写入的先后猜。
        QFile oldFile(oldPath);
        check(oldFile.open(QIODevice::ReadWrite) &&
                  oldFile.setFileTime(QDateTime::currentDateTime().addSecs(-60),
                                      QFileDevice::FileModificationTime),
              "bridge 旧版兜底：旧版那份的修改时间往前拨");
        oldFile.close();
        const QString newPath = BridgeMod::placeJar(artifact, newBytes, sha256Hex(newBytes));
        check(!oldPath.isEmpty() && !newPath.isEmpty() && oldHash != newHash,
              "bridge 旧版兜底：盘上摆两份不同的哈希", oldPath);
        const QString latest = BridgeMod::latestJar(artifact);
        check(latest == newPath, "bridge 旧版兜底：取最近写入的那一份", latest);

        // 写坏的那一份（目录名与内容哈希前 8 位对不上）跳过：拿坏的去启动比没有模组更难查。
        const QString brokenHash = QStringLiteral("deadbeef");
        const QString brokenDir = QDir::cleanPath(temp.path()) + QStringLiteral("/bridge-mod/wtfml/") +
                                  artifact + QLatin1Char('/') + brokenHash;
        check(QDir().mkpath(brokenDir), "bridge 旧版兜底：摆一份写坏的目录");
        QFile broken(brokenDir + QLatin1Char('/') + artifact + QLatin1Char('-') + brokenHash +
                     QStringLiteral(".jar"));
        const QByteArray brokenBytes("PK\x03\x04" "not-the-bytes-that-hash-says");
        check(broken.open(QIODevice::WriteOnly) && broken.write(brokenBytes) == brokenBytes.size() &&
                  broken.setFileTime(QDateTime::currentDateTime().addSecs(60),
                                     QFileDevice::FileModificationTime),
              "bridge 旧版兜底：写坏的那一份比好的那份更新");
        broken.close();
        check(sha256Hex(brokenBytes).left(8) != brokenHash, "bridge 旧版兜底：前提：内容哈希对不上目录名");
        const QString afterBroken = BridgeMod::latestJar(artifact);
        check(afterBroken == newPath, "bridge 旧版兜底：写坏的那一份跳过，仍取好的那一份", afterBroken);
        QFile receipt(newPath + QStringLiteral(".verified"));
        check(receipt.open(QIODevice::WriteOnly) && receipt.write("invalid") == 7,
              "bridge 生成一份损坏的校验记录");
        receipt.close();
        check(BridgeMod::latestJar(artifact) == oldPath,
              "bridge 短哈希目录仍匹配，完整校验记录损坏时跳过");
        check(BridgeMod::placeJar(artifact, oldBytes, sha256Hex(newBytes)).isEmpty(),
              "bridge 拒绝给内容不匹配的制品写校验记录");

        check(BridgeMod::latestJar(QStringLiteral("wtfml-bridge-fabric-1.20.1")).isEmpty(),
              "bridge 旧版兜底：一份都没有时回空串");
    }

    // ---- 玩家自己装在 mods 里：不附带，但端口与令牌照传 ----
    {
        const QString mods = temp.filePath(QStringLiteral("instance/mods"));
        check(!BridgeMod::installedInMods(mods), "bridge mods：目录还不存在时算没有");
        QDir().mkpath(mods);
        check(!BridgeMod::installedInMods(mods), "bridge mods：空目录算没有");
        QFile disabled(mods + QStringLiteral("/wtfml-bridge-fabric-1.21.1-1.0.0.jar.disabled"));
        check(disabled.open(QIODevice::WriteOnly) && disabled.write("jar") == 3, "bridge mods：摆一份禁用的");
        disabled.close();
        check(!BridgeMod::installedInMods(mods), "bridge mods：只有禁用的那一份算没有");
        QFile enabled(mods + QStringLiteral("/wtfml-bridge-fabric-1.21.1-1.0.0.jar"));
        check(enabled.open(QIODevice::WriteOnly) && enabled.write("jar") == 3, "bridge mods：摆一份启用的");
        enabled.close();
        check(BridgeMod::installedInMods(mods), "bridge mods：有启用的 wtfml-bridge-*.jar 就算玩家自己装了");
        check(!BridgeMod::installedInMods(QString()), "bridge mods：没给目录算没有");
    }

    // ---- 开关默认关 ----
    {
        QSettings().remove(AgentSettings::gameAskKey());
        check(!AgentSettings::gameAskEnabled(), "bridge 开关：默认是关");
        AgentSettings::setGameAskEnabled(true);
        check(AgentSettings::gameAskEnabled(), "bridge 开关：打开之后读回来是开");
        AgentSettings::setGameAskEnabled(false);
        check(!AgentSettings::gameAskEnabled(), "bridge 开关：关上之后读回来是关");
        QSettings().remove(AgentSettings::gameAskKey());
    }

    // ---- 启动参数拼接（纯函数）----
    {
        const QStringList base{
            QStringLiteral("-Xmx2G"), QStringLiteral("-cp"),
            QStringLiteral("libs/*;client.jar"), QStringLiteral("net.minecraft.client.main.Main"),
            QStringLiteral("--username"), QStringLiteral("Steve"), QStringLiteral("--gameDir"),
            QStringLiteral("D:/game")};
        const int mainAt = int(base.indexOf(QStringLiteral("net.minecraft.client.main.Main")));
        const QString fabricJar = QDir::toNativeSeparators(
            QStringLiteral("D:/WTFML/bridge-mod/wtfml/wtfml-bridge-fabric-26.2/abcd1234/"
                           "wtfml-bridge-fabric-26.2-abcd1234.jar"));
        const QStringList fabricArgs =
            BridgeMod::applyArguments(base, QStringLiteral("fabric-loader"), fabricJar);
        check(fabricArgs.size() == base.size() + 1 &&
                  fabricArgs.at(mainAt) == QStringLiteral("-Dfabric.addMods=") + fabricJar &&
                  fabricArgs.at(mainAt + 1) == QStringLiteral("net.minecraft.client.main.Main"),
              "bridge 参数：fabric 加 -Dfabric.addMods，排在主类之前",
              fabricArgs.join(QLatin1Char('|')));

        QStringList withFabric = base;
        withFabric.insert(1, QStringLiteral("-Dfabric.addMods=D:/mods/other.jar"));
        const QStringList mergedFabric =
            BridgeMod::applyArguments(withFabric, QStringLiteral("fabric-loader"), fabricJar);
        check(mergedFabric.size() == withFabric.size() &&
                  mergedFabric.contains(QStringLiteral("-Dfabric.addMods=D:/mods/other.jar") + QDir::listSeparator() + fabricJar),
              "bridge 参数：已有同名 -D 参数时用平台路径分隔符并进那一条",
              mergedFabric.join(QLatin1Char('|')));

        const QStringList quiltArgs =
            BridgeMod::applyArguments(base, QStringLiteral("quilt-loader"), fabricJar);
        check(quiltArgs.contains(QStringLiteral("-Dloader.addMods=") + fabricJar) &&
                  !quiltArgs.join(QLatin1Char('|')).contains(QStringLiteral("-Dfabric.addMods=")),
              "bridge 参数：Quilt 用 -Dloader.addMods",
              quiltArgs.join(QLatin1Char('|')));

        // 路径带中文：照 authlib-injector 的 -javaagent: 现有做法，整条一个参数、native 分隔符、不加引号。
        const QString chineseRoot = QDir::toNativeSeparators(
            QDir(QDir::tempPath()).absoluteFilePath(QStringLiteral("玩家/WTFML/bridge-mod")));
        const QString forgeJar = QDir::toNativeSeparators(
            chineseRoot + QStringLiteral("/wtfml/wtfml-bridge-forge-1.20.1/1a2b3c4d/"
                                         "wtfml-bridge-forge-1.20.1-1a2b3c4d.jar"));
        const QStringList forgeArgs =
            BridgeMod::applyArguments(base, QStringLiteral("forge"), forgeJar);
        check(forgeArgs.size() == base.size() + 4 &&
                  forgeArgs.at(forgeArgs.size() - 4) == QStringLiteral("--fml.mavenRoots") &&
                  forgeArgs.at(forgeArgs.size() - 3) == chineseRoot &&
                  forgeArgs.at(forgeArgs.size() - 2) == QStringLiteral("--fml.mods") &&
                  forgeArgs.at(forgeArgs.size() - 1) ==
                      QStringLiteral("wtfml:wtfml-bridge-forge-1.20.1:1a2b3c4d"),
              "bridge 参数：Forge 末尾加 --fml.mavenRoots 与 --fml.mods（中文路径原样一个参数）",
              forgeArgs.join(QLatin1Char('|')));

        const QString neoJar = QDir::toNativeSeparators(
            chineseRoot + QStringLiteral("/wtfml/wtfml-bridge-neoforge-1.21.1/9f8e7d6c/"
                                         "wtfml-bridge-neoforge-1.21.1-9f8e7d6c.jar"));
        QStringList withFml = base;
        withFml << QStringLiteral("--fml.mavenRoots") << QStringLiteral("D:/other-root")
                << QStringLiteral("--fml.mods") << QStringLiteral("other:mod:1.0");
        const QStringList neoArgs =
            BridgeMod::applyArguments(withFml, QStringLiteral("neoforge"), neoJar);
        check(neoArgs.size() == withFml.size() &&
                  neoArgs.contains(QStringLiteral("D:/other-root,") +
                                   chineseRoot) &&
                  neoArgs.contains(QStringLiteral("other:mod:1.0,wtfml:"
                                                  "wtfml-bridge-neoforge-1.21.1:9f8e7d6c")),
              "bridge 参数：已有 --fml.mavenRoots / --fml.mods 时用逗号并进去",
              neoArgs.join(QLatin1Char('|')));

        check(BridgeMod::applyArguments(base, QStringLiteral("optifine"), fabricJar) == base &&
                  BridgeMod::applyArguments(base, QString(), fabricJar) == base &&
                  BridgeMod::applyArguments(base, QStringLiteral("fabric-loader"), QString()) == base,
              "bridge 参数：不认识的加载器或没给 jar 时参数表原样不动");
    }

    // ---- 联网：本机假服务器（清单、跳转、下载、校验）----
    {
        FakeReleaseServer server;
        check(server.start(), "bridge 联网：本机假 Release 起得来");
        const QByteArray manifest = manifestPayload(good);
        server.bodies.insert(QStringLiteral("latest/download/index.json"), manifest);
        BridgeMod::setReleaseBaseOverride(server.baseUrl());
        check(BridgeMod::manifestUrl() == server.baseUrl() + QStringLiteral("/latest/download/index.json"),
              "bridge 联网：测试里地址换到了本机假服务器", BridgeMod::manifestUrl());

        QNetworkAccessManager network;
        // 先清掉盘上那份清单，验的是"当场取一次"。
        QFile::remove(BridgeMod::manifestPath());
        {
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            BridgeMod::Manifest fetched;
            QString problem;
            fetcher.fetchManifest(10000, [&](const BridgeMod::Manifest &value, const QString &failed) {
                fetched = value;
                problem = failed;
                done = true;
            });
            const bool finished = waitUntil([&done] { return done; });
            check(finished && problem.isEmpty() && fetched.files.size() == 5 && fetched.version == "1.0.0",
                  "bridge 联网：清单取下来并解析成五项", problem);
            check(BridgeMod::loadManifest().files.size() == 5 &&
                      server.requested.contains(QStringLiteral("latest/download/index.json")),
                  "bridge 联网：取到的清单同时落盘（QSaveFile）",
                  server.requested.join(QLatin1Char(',')));
        }

        // 跳转（GitHub 会跳到别的主机）：照样取得到。
        {
            server.bodies.insert(QStringLiteral("moved/index.json"), manifest);
            server.redirects.insert(QStringLiteral("latest/download/index.json"),
                                    server.baseUrl() + QStringLiteral("/moved/index.json"));
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString problem;
            BridgeMod::Manifest fetched;
            fetcher.fetchManifest(10000, [&](const BridgeMod::Manifest &value, const QString &failed) {
                fetched = value;
                problem = failed;
                done = true;
            });
            check(waitUntil([&done] { return done; }) && problem.isEmpty() && fetched.files.size() == 5,
                  "bridge 联网：清单地址跳转之后照样取得到", problem);
            server.redirects.clear();
        }

        // 清单取不到：不写盘、原因给出来（盘上原来那份旧的留着）。
        {
            server.bodies.remove(QStringLiteral("latest/download/index.json"));
            const bool hadManifest = QFile::exists(BridgeMod::manifestPath());
            QByteArray before;
            {
                QFile file(BridgeMod::manifestPath());
                if (file.open(QIODevice::ReadOnly)) before = file.readAll();
            }
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString problem;
            BridgeMod::Manifest fetched;
            fetcher.fetchManifest(10000, [&](const BridgeMod::Manifest &value, const QString &failed) {
                fetched = value;
                problem = failed;
                done = true;
            });
            QByteArray after;
            {
                QFile file(BridgeMod::manifestPath());
                if (file.open(QIODevice::ReadOnly)) after = file.readAll();
            }
            check(waitUntil([&done] { return done; }) && !problem.isEmpty() && !fetched.isValid(),
                  "bridge 联网：清单 404 时报原因、不给清单", problem);
            check(hadManifest && after == before, "bridge 联网：清单取不到时盘上那份旧的留着");
        }

        // jar：大小与哈希都对上才落盘。
        {
            const QString key = QStringLiteral("neoforge-1.21.1");
            const QString artifact = QStringLiteral("wtfml-bridge-neoforge-1.21.1");
            const BridgeMod::File file = BridgeMod::parseManifest(manifest).fileFor(key);
            const QString jarPath = QStringLiteral("download/v1.0.0/") + file.name;
            server.bodies.insert(jarPath, jarBodies.value(key));
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString path;
            QString problem;
            fetcher.downloadJar(QStringLiteral("1.0.0"), file, artifact, 10000,
                                [&](const QString &placed, const QString &failed) {
                                    path = placed;
                                    problem = failed;
                                    done = true;
                                });
            const QString hash = file.sha256.left(8);
            const QString expectedTail = QDir::toNativeSeparators(
                QStringLiteral("/wtfml/wtfml-bridge-neoforge-1.21.1/") + hash + QLatin1Char('/') +
                QStringLiteral("wtfml-bridge-neoforge-1.21.1-") + hash + QStringLiteral(".jar"));
            check(waitUntil([&done] { return done; }) && problem.isEmpty() && !path.isEmpty() &&
                      path.endsWith(expectedTail),
                  "bridge 联网：按清单下 jar 并落到 Maven 目录", path + QLatin1Char(' ') + problem);
            QFile placedFile(path);
            check(placedFile.open(QIODevice::ReadOnly) && placedFile.readAll() == jarBodies.value(key),
                  "bridge 联网：落盘的内容与清单里的哈希对得上");
            placedFile.close();
            check(BridgeMod::installedJar(artifact, file) == path,
                  "bridge 联网：下完之后查盘就认得那一份");
        }

        // 大小不对：不落盘。
        {
            const QString key = QStringLiteral("fabric-1.20.1");
            const QString artifact = QStringLiteral("wtfml-bridge-fabric-1.20.1");
            const BridgeMod::File file = BridgeMod::parseManifest(manifest).fileFor(key);
            const QString jarPath = QStringLiteral("download/v1.0.0/") + file.name;
            server.bodies.insert(jarPath, jarBodies.value(key) + QByteArray("extra"));
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString path;
            QString problem;
            fetcher.downloadJar(QStringLiteral("1.0.0"), file, artifact, 10000,
                                [&](const QString &placed, const QString &failed) {
                                    path = placed;
                                    problem = failed;
                                    done = true;
                                });
            check(waitUntil([&done] { return done; }) && path.isEmpty() && !problem.isEmpty(),
                  "bridge 联网：大小对不上的不落盘", problem);
            server.bodies.remove(jarPath);
            check(BridgeMod::installedJar(artifact, file).isEmpty(),
                  "bridge 联网：大小不对的那一发之后盘上仍然没有");
        }

        // 大小对、哈希不对：同样不落盘。
        {
            const QString key = QStringLiteral("fabric-26.2");
            const QString artifact = QStringLiteral("wtfml-bridge-fabric-26.2");
            const BridgeMod::File file = BridgeMod::parseManifest(manifest).fileFor(key);
            const QString jarPath = QStringLiteral("download/v1.0.0/") + file.name;
            const QByteArray wrong(jarBodies.value(key).size(), 'z');
            server.bodies.insert(jarPath, wrong);
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString path;
            QString problem;
            fetcher.downloadJar(QStringLiteral("1.0.0"), file, artifact, 10000,
                                [&](const QString &placed, const QString &failed) {
                                    path = placed;
                                    problem = failed;
                                    done = true;
                                });
            check(waitUntil([&done] { return done; }) && path.isEmpty() && !problem.isEmpty(),
                  "bridge 联网：哈希对不上的不落盘", problem);
            server.bodies.remove(jarPath);
            check(BridgeMod::installedJar(artifact, file).isEmpty(),
                  "bridge 联网：哈希不对的那一发之后盘上仍然没有");
        }

        // 地址不合法 / 没条目：当场按失败收场，一个请求都不发。
        {
            BridgeMod::Fetcher fetcher(&network);
            bool done = false;
            QString problem;
            int calls = 0;
            const int before = int(server.requested.size());
            fetcher.downloadJar(QStringLiteral("1.0.0"), BridgeMod::File(), QStringLiteral("whatever"), 10000,
                                [&](const QString &, const QString &failed) {
                                    problem = failed;
                                    done = true;
                                    ++calls;
                                });
            check(waitUntil([&done] { return done; }) && !problem.isEmpty() && calls == 1 &&
                      int(server.requested.size()) == before,
                  "bridge 联网：清单里没有的那一份不发请求就说不行", problem);
        }

        BridgeMod::setReleaseBaseOverride(QString());
    }
}
