#include "Support.hpp"

#include "agent/AgentSettings.hpp"
#include "agent/GameBridge.hpp"
#include "controllers/LaunchController.hpp"
#include "launcher/BridgeMod.hpp"

#include <QElapsedTimer>
#include <functional>

// ------------------------------------------------------------------
// 步 148：启动那一刻的 WTFML Bridge 模组按需下载（三条）。
//
// 走的是**产品那条路**（离屏起一个真 MainWindow，点「启动游戏」走到 `startGame()`），
// 和 MwRunStateLifecycleChecks 同一套夹具：离线账号（启动那道门是凭据）、一份摆在
// `versions/` 下的假实例、一个当 java 用的本进程副本（旁边有 `release` 文件）。
// 网络那头是本机的一台假 Release（127.0.0.1、随机端口），用
// `BridgeMod::setReleaseBaseOverride()` 把地址指过去 —— 一条都不出网。
//
// 三条：
//   ① 清单与 jar 都下到了：启动参数里有模组的参数，jar 落在 `bridge-mod/` 下；
//   ② 等待（清单还没回来）当中取消：立刻停下，不起进程；
//   ③ 下不动（服务器 404）：照常启动游戏，给一条不打断的提示。
// ------------------------------------------------------------------
namespace {

/// 假 Release：按路径答清单与 jar。`silent` 摆成"收下请求不答"（验取消），
/// `status` 摆成 404（验下不动）。`onRequest` 在收到一条请求时报出去（BM3 用它钉取消的时机）。
struct BridgeReleaseServer {
    QTcpServer server;
    QHash<QString, QByteArray> bodies;
    bool silent = false;
    int status = 200;
    QStringList requested;
    std::function<void(const QString &)> onRequest;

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

    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1/releases").arg(server.serverPort()); }

    void onReadyRead(QTcpSocket *socket) {
        QByteArray buffer = socket->property("buffer").toByteArray() + socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0) {
            socket->setProperty("buffer", buffer);
            return;
        }
        socket->setProperty("buffer", QByteArray());
        QString path;
        for (const QByteArray &line : buffer.left(headerEnd).split('\n')) {
            const QByteArray trimmed = line.trimmed();
            if (trimmed.startsWith(QByteArrayLiteral("GET "))) {
                const QString target = QString::fromUtf8(trimmed.split(' ').value(1));
                path = target.startsWith(QStringLiteral("/releases/")) ? target.mid(10) : target;
            }
        }
        requested << path;
        if (onRequest) onRequest(path);
        if (silent) return;  // 收下就完：验的是"等着的时候取消"
        const bool ok = status == 200 && bodies.contains(path);
        const QByteArray payload = ok ? bodies.value(path) : QByteArray();
        socket->write(QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(ok ? 200 : status) + ' ' +
                      (ok ? QByteArrayLiteral("OK") : QByteArrayLiteral("Error")) +
                      QByteArrayLiteral("\r\nContent-Type: application/octet-stream\r\nContent-Length: ") +
                      QByteArray::number(payload.size()) +
                      QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + payload);
        socket->flush();
        socket->disconnectFromHost();
    }
};

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

}  // namespace

int MwBridgeModLaunchChecks(const QDir &root, const QDir &versionsDir) {
    // ---- 现场：离线身份 + 配好一个模型服务（configurationProblem() 要空）+ 假 Release ----
    {
        QString offlineError;
        check(AccountStore::addOffline(QStringLiteral("bridgecheck"), &offlineError),
              "BM1 前提：离线账号（启动那条路的第一道门是凭据）", offlineError);
        AgentProviderProfile profile;
        profile.id = QStringLiteral("bridge-test");
        profile.baseUrl = QStringLiteral("http://127.0.0.1:3425/v1");
        profile.model = QStringLiteral("bridge-test-model");
        profile.authMode = QStringLiteral("none");
        QString problem;
        check(AgentSettings::saveProfile(profile, &problem), "BM1 前提：模型接口配好（本机 + 不认证）", problem);
        AgentSettings::setActiveProfileId(profile.id);
        AgentSettings::setGameAskEnabled(true);
    }
    // 理顺一个干净的数据根：清单和 jar 都不许有上一节留下的。
    const QString dataRoot = root.filePath(QStringLiteral("bridge-mod-data"));
    QDir(dataRoot).removeRecursively();
    QDir().mkpath(dataRoot);
    const QString previousDataRoot = AppPaths::localDataRootOverride();
    AppPaths::setLocalDataRootOverride(dataRoot);
    const auto restoreDataRoot =
        qScopeGuard([previousDataRoot] { AppPaths::setLocalDataRootOverride(previousDataRoot); });

    // ---- 假实例：目录名认得出是 Fabric 1.21.1（实例的加载器与 Minecraft 版本就是从它读的）----
    const QString id = QStringLiteral("fabric-loader-0.16.0-1.21.1");
    const QDir instanceDir(versionsDir.filePath(id));
    instanceDir.mkpath(QStringLiteral("."));
    writeFileAt(instanceDir.filePath(id + QStringLiteral(".jar")), QByteArrayLiteral("stub"));
    writeFileAt(instanceDir.filePath(id + QStringLiteral(".json")),
                QByteArrayLiteral("{\"id\":\"fabric-loader-0.16.0-1.21.1\",\"libraries\":[],"
                                  "\"mainClass\":\"net.minecraft.client.main.Main\","
                                  "\"javaVersion\":{\"majorVersion\":17}}"));
    // 假 java：本进程的一份副本 + 旁边的 release 文件（没有它探主版本会真去跑一次
    // `java.exe -version`）。被当 java 起的时候那个 exe 只静静地睡着，见 tests/mw_check/main.cpp。
    const QDir fakeJavaDir(root.filePath(QStringLiteral("java/bridge17")));
    fakeJavaDir.mkpath(QStringLiteral("bin"));
    const QString fakeJava = fakeJavaDir.filePath(QStringLiteral("bin/java.exe"));
    check(QFile::copy(QCoreApplication::applicationFilePath(), fakeJava), "BM1 前提：假 java 摆好了", fakeJava);
    writeFileAt(fakeJavaDir.filePath(QStringLiteral("release")), QByteArrayLiteral("JAVA_VERSION=\"17.0.12\"\n"));
    {
        QJsonObject meta;
        meta.insert(QStringLiteral("javaPath"), fakeJava);
        // 真实版本直接写在 meta 里（`instanceMinecraftVersion()` 的第一条路）。
        meta.insert(QStringLiteral("realVersion"), QStringLiteral("1.21.1"));
        writeFileAt(instanceDir.filePath(QStringLiteral("wtfml.meta")),
                    QJsonDocument(meta).toJson(QJsonDocument::Compact));
    }
    // checkPreLaunch 要求这两样在（缺了会去补全，那一趟要联网）。
    const QDir mcDir(root.filePath(QStringLiteral(".minecraft")));
    mcDir.mkpath(QStringLiteral("libraries/占位"));
    mcDir.mkpath(QStringLiteral("assets"));

    // ---- 假 Release：清单一项（fabric-1.21.1）+ 那个 jar ----
    BridgeReleaseServer server;
    check(server.start(), "BM1 前提：假 Release 起得来");
    const QByteArray jarBytes = QByteArray("PK\x03\x04" "bridge-mod-launch-test");
    const QString jarName = QStringLiteral("wtfml-bridge-fabric-1.21.1-1.0.0.jar");
    QJsonObject files;
    files.insert(QStringLiteral("fabric-1.21.1"),
                 QJsonObject{{QStringLiteral("name"), jarName},
                             {QStringLiteral("sha256"), sha256Hex(jarBytes)},
                             {QStringLiteral("size"), double(jarBytes.size())}});
    QJsonObject manifest;
    manifest.insert(QStringLiteral("protocol"), 1);
    manifest.insert(QStringLiteral("version"), QStringLiteral("1.0.0"));
    manifest.insert(QStringLiteral("files"), files);
    server.bodies.insert(QStringLiteral("latest/download/index.json"),
                         QJsonDocument(manifest).toJson(QJsonDocument::Compact));
    server.bodies.insert(QStringLiteral("download/v1.0.0/") + jarName, jarBytes);
    BridgeMod::setReleaseBaseOverride(server.baseUrl());
    const auto restoreRelease = qScopeGuard([] { BridgeMod::setReleaseBaseOverride(QString()); });

    // 每条都重摆一遍现场（数据根里的东西 + 弹窗收集）。
    const auto resetData = [&dataRoot] {
        QDir(dataRoot).removeRecursively();
        QDir().mkpath(dataRoot);
    };
    const auto openWindowAndLaunch = [&](MainWindow &w, const QString &label) -> int {
        w.show();
        QApplication::processEvents();
        QComboBox *combo = comboByObjectName(&w, MainWindowUI::installedVersionComboName());
        QMetaObject::invokeMethod(&w, "onVersionsFetched", Qt::DirectConnection,
                                  Q_ARG(QStringList, QStringList({id})));
        QApplication::processEvents();
        if (combo != nullptr && combo->findData(id) >= 0) {
            combo->setCurrentIndex(combo->findData(id));
            QApplication::processEvents();
        }
        check(combo != nullptr && selectedId(combo) == id, label + QStringLiteral(" 前提：选中了那个假实例"),
              combo != nullptr ? selectedId(combo) : QString());
        dismissNextPrompt();
        QMetaObject::invokeMethod(&w, "onStartButtonClicked", Qt::DirectConnection);
        QApplication::processEvents();
        return combo != nullptr ? 1 : 0;
    };
    const auto stopAll = [&](MainWindow &w) {
        auto *manager = w.findChild<LauncherManager *>();
        if (manager == nullptr) return;
        for (const LauncherManager::GameSession &game : manager->runningGames()) {
            w.markGameStopRequestedForTest(game.sessionId);
            manager->stopGame(game.sessionId);
        }
        pumpUntil([manager] { return manager->runningGames().isEmpty(); }, 8000);
        ++g_modalHandlerGeneration;  // 这一条压下去的那一发排发作废
    };

    // ---- ① 下到了：启动参数里有模组 ----
    {
        resetData();
        MainWindow w;
        openWindowAndLaunch(w, QStringLiteral("BM2"));
        auto *manager = w.findChild<LauncherManager *>();
        const QList<LauncherManager::GameSession> games =
            manager != nullptr ? manager->runningGames() : QList<LauncherManager::GameSession>();
        check(games.size() == 1 && g_modalText.isEmpty(),
              QStringLiteral("★ BM2 清单与 jar 都下到了：游戏起来了、没有弹框"),
              g_modalText.isEmpty() ? QStringLiteral("在跑 %1 份").arg(games.size())
                                    : g_modalTitle + QStringLiteral(" / ") + g_modalText);
        // jar 落在 bridge-mod 的 Maven 目录里。
        const QString artifact = QStringLiteral("wtfml-bridge-fabric-1.21.1");
        const QString hash = sha256Hex(jarBytes).left(8);
        const QString jarPath = dataRoot + QStringLiteral("/bridge-mod/wtfml/") + artifact + QLatin1Char('/') +
                                hash + QLatin1Char('/') + artifact + QLatin1Char('-') + hash +
                                QStringLiteral(".jar");
        check(readBytesAt(jarPath) == jarBytes, QStringLiteral("★ BM2 jar 落到了 bridge-mod 的 Maven 目录"),
              jarPath);
        check(QFile::exists(dataRoot + QStringLiteral("/bridge-mod/index.json")),
              QStringLiteral("BM2 清单也落盘了"));
        // 发出去的那条 java 命令行里有模组的参数（QProcess 记着的那份就是真的交付出去的）。
        QStringList delivered;
        if (manager != nullptr) {
            for (QProcess *process : manager->findChildren<QProcess *>()) {
                if (process != nullptr && process->arguments().contains(QStringLiteral("-cp"))) {
                    delivered = process->arguments();
                }
            }
        }
        const QString modArg = QStringLiteral("-Dfabric.addMods=") + QDir::toNativeSeparators(jarPath);
        check(delivered.contains(modArg),
              QStringLiteral("★ BM2 启动参数里有 -Dfabric.addMods=<bridge-mod 下那份 jar>"),
              delivered.join(QLatin1Char('|')));
        // 桥也是这一趟开出来的（端口与令牌只在带上了模组时才给游戏进程）。
        GameBridge *bridge = w.gameBridge();
        check(games.size() == 1 && bridge != nullptr &&
                  bridge->hasSession(GameBridge::sessionKey(games.constFirst().sessionId)),
              QStringLiteral("★ BM2 这一趟开了桥：会话已绑上（端口与令牌才传得出去）"));
        stopAll(w);
    }

    // ---- ② 等待中取消：立刻停下，不起进程 ----
    {
        resetData();
        server.silent = true;
        MainWindow w;
        LaunchController *launch = w.findChild<LaunchController *>();
        QElapsedTimer clock;
        bool requested = false;
        bool aborted = false;
        // 取消钉在「**启动那条路**的清单请求到了」那一刻：开窗、选实例、点启动要多久都算得进去，
        // 时间也只从那一刻起量（机器忙时开窗就可能超过几百毫秒，用固定毫秒数会赶在点启动之前到）。
        // 为什么要判 `isStarting()`：`MainWindow` 构造时就会在后台先取一次清单
        // （`refreshBridgeModManifest()`，「游戏内提问」开着就发）——假 Release 收到的第一条
        // `index.json` 是后台那条，那时候还没点「启动」，取消会被 `LaunchController` 每趟开头
        // 清旗子（`m_abortRequested = false`）冲掉；只认启动期间到的那一条。
        // 用 singleShot(0) 投递，不在收包回调里直接调回产品那一边。
        server.onRequest = [&](const QString &path) {
            if (requested || !path.endsWith(QStringLiteral("index.json"))) return;
            if (launch == nullptr || !launch->isStarting()) return;
            requested = true;
            clock.start();
            QTimer::singleShot(0, &w, [launch, &aborted] {
                aborted = true;
                if (launch != nullptr) launch->abortStart(LaunchController::StartCancelSource::TaskCenter);
            });
        };
        openWindowAndLaunch(w, QStringLiteral("BM3"));
        server.onRequest = nullptr;
        const qint64 elapsed = requested ? clock.elapsed() : -1;
        auto *manager = w.findChild<LauncherManager *>();
        check(requested, QStringLiteral("BM3 前提：启动期间假 Release 收到过清单请求（取消那一发才有落点）"),
              QStringLiteral("请求 %1 条 / 控制器 %2 / 取消送出 %3")
                  .arg(server.requested.size())
                  .arg(launch != nullptr)
                  .arg(aborted));
        check(requested && elapsed >= 0 && elapsed < 4000 && manager != nullptr &&
                  manager->runningGames().isEmpty(),
              QStringLiteral("★ BM3 等待当中取消：立刻停下（不等满 8 秒），不起进程"),
              QStringLiteral("%1 ms / 在跑 %2 份").arg(elapsed).arg(manager != nullptr
                                                                        ? manager->runningGames().size()
                                                                        : -1));
        check(g_modalText.isEmpty(), QStringLiteral("BM3 取消不弹框（用户自己按的）"), g_modalText);
        server.silent = false;
        ++g_modalHandlerGeneration;
    }

    // ---- ③ 下不动：照常启动，给一条不打断的提示 ----
    {
        resetData();
        server.status = 404;
        MainWindow w;
        openWindowAndLaunch(w, QStringLiteral("BM4"));
        auto *manager = w.findChild<LauncherManager *>();
        const QList<LauncherManager::GameSession> games =
            manager != nullptr ? manager->runningGames() : QList<LauncherManager::GameSession>();
        check(games.size() == 1, QStringLiteral("★ BM4 下不动时照常启动游戏"),
              QStringLiteral("在跑 %1 份").arg(games.size()));
        QStringList delivered;
        if (manager != nullptr) {
            for (QProcess *process : manager->findChildren<QProcess *>()) {
                if (process != nullptr && process->arguments().contains(QStringLiteral("-cp"))) {
                    delivered = process->arguments();
                }
            }
        }
        check(!delivered.join(QLatin1Char('|')).contains(QStringLiteral("-Dfabric.addMods=")),
              QStringLiteral("BM4 没带上模组（参数里没有 -Dfabric.addMods）"), delivered.join(QLatin1Char('|')));
        const auto *toast = w.findChild<QWidget *>(QStringLiteral("startNoticeToast"));
        const QString notice = toast != nullptr ? toast->accessibleName() : QString();
        check(notice == QStringLiteral("无法下载游戏内提问模组（服务器返回 404），本次将照常启动游戏。"),
              QStringLiteral("★ BM4 给一条不打断的提示：原因用短句、不露 Qt 的原文"), notice);
        stopAll(w);
        server.status = 200;
    }

    // 收尾：这个假实例别留给后面几节（下拉框里有它、`mods` 里没东西）。
    QDir(versionsDir.filePath(id)).removeRecursively();
    AgentSettings::setGameAskEnabled(false);
    QSettings().remove(AgentSettings::gameAskKey());
    return 0;
}
