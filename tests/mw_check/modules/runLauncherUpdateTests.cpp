/**
 * @file runLauncherUpdateTests.cpp
 * @brief 启动器自动更新（#166）和真主窗口的接线。清单、下载与替换本身在 core-update。
 */
#include "Support.hpp"
#include "GameLogWindow.hpp"
#include "SettingsPageParts.hpp"
#include "controllers/GameSessionController.hpp"
#include "controllers/LauncherPreferencesController.hpp"
#include "update/LauncherUpdater.hpp"

#include <QTcpServer>
#include <QTcpSocket>

namespace {

/// 什么都回 404，只记下被要过哪些路径。
class NotFoundServer : public QTcpServer {
public:
    NotFoundServer() {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (auto *socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    paths.append(socket->readLine().split(' ').value(1));
                    socket->readAll();
                    socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                });
            }
        });
    }
    QByteArrayList paths;
};

void openAboutPage(MainWindow &window) {
    window.show();
    window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
    window.ui()->showSettingsCategory(QStringLiteral("about"));
    QApplication::processEvents();
}

QString statusText(MainWindow &window) {
    const auto *label = window.findChild<QLabel *>(QStringLiteral("aboutUpdateStatus"));
    return label ? label->text() : QString();
}

}  // namespace

void runLauncherUpdateTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir root(QCoreApplication::applicationDirPath() + QStringLiteral("/tmp-WTFML-update-XXXXXX"));
    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    // 主窗口构造时会按盘上那一份再设一次数据目录，两头都要改。
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root.path()}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root.path());
    sandbox.sync();
    AppPaths::setMinecraftDir(root.path());

    // GitHub 那条检查认不出当前版本就提前返回，不设版本号的话 T43U.2 什么都没验。
    const QString originalVersion = QCoreApplication::applicationVersion();
    QCoreApplication::setApplicationVersion(QStringLiteral("0.8.1"));

#ifdef Q_OS_LINUX
    {
        MainWindow window;
        openAboutPage(window);
        check(!window.ui()->launcherUpdateModeCombo()->isVisible() &&
                  window.ui()->aboutCheckUpdateButton()->isVisible() &&
                  window.ui()->launcherUpdateAction() == MainWindowUI::UpdateAction::Check,
              "T43U.0 Linux 只显示手动检查入口");
        window.close();
    }
#endif
    NotFoundServer server;
    LauncherUpdaterConfig config;
    config.currentVersion = QStringLiteral("0.8.1");
    config.paths = {root.filePath(QStringLiteral("app/launcher.exe")), root.filePath(QStringLiteral("app/WTFML/update"))};
    config.sources = {Update::Source::mirror(QStringLiteral("http://127.0.0.1:%1/up").arg(server.serverPort()))};
    config.publicKey = QByteArray(64, '\1');
    config.firstCheckMs = 60 * 60 * 1000;

    {
        MainWindow window(nullptr, config);
        openAboutPage(window);
        window.ui()->aboutCheckUpdateButton()->click();
        const bool answered = pumpUntil([&] { return statusText(window) == QStringLiteral("暂无可用的正式版本。"); }, 10000);
        auto *preferences = window.findChild<LauncherPreferencesController *>();
        check(answered && server.paths == QByteArrayList{"/up/update.json"},
              "T43U.1 能自动更新的构建：「检查更新」去查更新清单，结果画到「关于」页", statusText(window));
        check(preferences && preferences->findChild<QNetworkAccessManager *>() == nullptr,
              "T43U.2 能自动更新的构建：不再同时查 GitHub 发布接口");
        window.close();
    }

    // 上次已经下好一版、又是换上新版后的首次启动：一开窗就该看到这两样。
    writeFileAt(config.paths.staged(), "new launcher");
    Update::State state;
    state.stagedVersion = QStringLiteral("0.8.2");
    state.stagedTag = QStringLiteral("v0.8.2");
    state.stagedSha256 = Update::fileSha256(config.paths.staged());
    state.pendingVersion = config.currentVersion;
    Update::saveState(config.paths, state);
    const QString readyText = QStringLiteral("新版本 0.8.2 已就绪，将在退出启动器后替换。");

    const QString instanceId = QStringLiteral("1.20.1");
    makeInstalledVersion(QDir(root.path() + QStringLiteral("/versions")), instanceId);
    qint64 gamePid = 0;
    {
        MainWindow window(nullptr, config);
        openAboutPage(window);
        check(statusText(window) == readyText, "T43U.3 已下好的那一版开窗就显示", statusText(window));
        const auto *toast = dynamic_cast<SettingsParts::SavedToast *>(
            window.findChild<QWidget *>(QStringLiteral("startNoticeToast")));
        check(toast && toast->text() == QStringLiteral("启动器已更新至 0.8.1。"), "T43U.4 更新后首次启动有提示",
              toast ? toast->text() : QString());
        QComboBox *mode = window.ui()->launcherUpdateModeCombo();
        mode->setCurrentIndex(mode->findData(int(LauncherUpdateMode::Off)));
        check(statusText(window) == QStringLiteral("发现新版本 0.8.2。") && !Update::exitPlan().install,
              "T43U.5 改成「关闭」当场生效：退出时不再替换", statusText(window));
        window.ui()->aboutCheckUpdateButton()->click();  // 「下载更新」：还没查过清单，会先查一次
        check(pumpUntil([&] { return server.paths.size() == 2; }, 10000), "T43U.6 「下载更新」接到了更新核心");
        mode->setCurrentIndex(mode->findData(int(LauncherUpdateMode::Automatic)));
        window.close();
    }
    {
        MainWindow window(nullptr, config);
        openAboutPage(window);
        auto *manager = window.findChild<LauncherManager *>();
        auto *sessions = window.findChild<GameSessionController *>();
        check(manager && sessions && statusText(window) == readyText, "T43U.7 前提：主窗口就位，更新已就绪");
        if (manager && sessions) {
            EffectiveJavaSettings java;
            java.javaPath = QCoreApplication::applicationFilePath();
            const int session = manager->startGame({QStringLiteral("session-holder")}, java, instanceId, instanceId);
            pumpUntil([&] { return manager->session(session).processId > 0; }, 5000);
            gamePid = manager->session(session).processId;
            sessions->openGameLogForSession(session);
            QPointer<GameLogWindow> log = sessions->gameLogWindow(session);
            check(gamePid > 0 && log && log->isVisible(), "T43U.7 前提：游戏在跑，实时日志窗开着");
            QPushButton *restart = window.ui()->aboutCheckUpdateButton();

            g_modalTitle.clear();
            answerNextPrompt(1);
            restart->click();
            QApplication::processEvents();
            check(g_modalTitle == QStringLiteral("仍有程序正在运行") && window.isVisible() && !Update::exitPlan().restart &&
                      Update::exitPlan().install && log && log->isVisible() && manager->runningGames().size() == 1,
                  "T43U.8 「立即重启更新」后取消关窗：不重启，日志窗和游戏会话都在",
                  QStringLiteral("%1 restart=%2 log=%3").arg(g_modalTitle).arg(Update::exitPlan().restart)
                      .arg(log && log->isVisible()));

            answerNextPrompt(0);
            restart->click();
            pumpUntil([&] { return !window.isVisible(); }, 5000);
            QApplication::processEvents();
            check(!window.isVisible() && Update::exitPlan().restart && Update::exitPlan().install,
                  "T43U.9 确认后窗口关掉，退出时替换并重启");
            check((!log || !log->isVisible()) && !sessions->isKeepingLiveLogs() && manager->runningGames().isEmpty() &&
                      processAlive(gamePid),
                  "T43U.10 日志窗跟着关掉，游戏交出去继续运行",
                  QStringLiteral("log=%1 keeping=%2 running=%3").arg(log && log->isVisible())
                      .arg(sessions->isKeepingLiveLogs()).arg(manager->runningGames().size()));
        }
    }
    check(processAlive(gamePid), "T43U.11 窗口拆干净之后游戏还在运行");
    killProcess(gamePid);
    pumpUntil([&] { return !processAlive(gamePid); }, 5000);
    Update::exitPlan() = {};

    sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    sandbox.remove(QStringLiteral("launcher/updateMode"));
    sandbox.sync();
    QCoreApplication::setApplicationVersion(originalVersion);
    AppPaths::setMinecraftDir(originalDir);
}
