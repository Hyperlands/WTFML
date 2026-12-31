/**
 * @file MwMultiplayerCheck.cpp
 * @brief 真 MainWindow 上的联机接线：建房到关闭、确认框、剪贴板提示、服务端停止、设置子页、关窗确认。
 *
 * 会话用真的 `MultiplayerSessionController`，底下换成假引擎（不起进程、不联网）。
 * 页面自己在各状态下显示什么由 ui_check 的 UiMultiplayerCheck 量。
 */
#include "Support.hpp"
#include "SignalWiring.hpp"

#include "InlineMessage.hpp"
#include "MultiplayerPage.hpp"
#include "MultiplayerSettingsPage.hpp"
#include "OverlayHost.hpp"
#include "TitleBar.hpp"
#include "controllers/MultiplayerController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "network/NetworkBackend.hpp"
#include "network/NetworkManager.hpp"
#include "network/NetworkRuntimeManager.hpp"
#include "network/ScaffoldingCode.hpp"
#include "server/ServerRegistry.hpp"
#include "util/AppPaths.hpp"
#include "util/ZipUtil.hpp"

#include <QClipboard>
#include <QComboBox>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>

using Network::SessionState;

namespace {

/// 假引擎：只推状态和快照。
class FakeEngine final : public Network::NetworkBackend {
public:
    Network::EngineKind kind() const override { return Network::EngineKind::EasyTier; }
    Network::BackendCapabilities capabilities() const override {
        Network::BackendCapabilities c;
        c.peerList = true;
        c.p2pOnlyMode = true;
        return c;
    }
    bool start(const Network::RoomConfig &, QString *) override {
        m_running = true;
        emit stateChanged(Network::RoomState::Starting);
        return true;
    }
    void stop() override {
        m_running = false;
        emit stateChanged(Network::RoomState::Stopped);
    }
    Network::NetworkSnapshot snapshot() const override { return m_snapshot; }
    bool processRunning() const override { return m_running; }
    void addPortForward(const Network::PortForwardRule &, std::function<void(bool, const QString &)> done) override { done(true, {}); }
    void removePortForward(const Network::PortForwardRule &, std::function<void()> done) override { done(); }
    void inboundSources(quint16, std::function<void(bool, const QStringList &)> done) override { done(true, {}); }
    void push(const Network::NetworkSnapshot &snapshot) {
        m_snapshot = snapshot;
        emit stateChanged(snapshot.state);
        emit snapshotChanged(snapshot);
    }

private:
    bool m_running = false;
    Network::NetworkSnapshot m_snapshot;
};

/// 装好假组件的会话。寿命要长过主窗口。
struct Fixture {
    QTemporaryDir dir;
    std::unique_ptr<Network::NetworkRuntimeManager> runtime;
    std::unique_ptr<Network::NetworkManager> manager;
    QPointer<FakeEngine> engine;

    Fixture() {
        using Runtime = Network::NetworkRuntimeManager;
        QList<ZipUtil::ZipSource> entries;
        for (const QString &name : {Runtime::coreBinaryName(), Runtime::cliBinaryName()}) {
            QFile file(dir.filePath(name));
            check(file.open(QIODevice::WriteOnly) && file.write("x") == 1, "夹具：写假组件");
            entries.append(ZipUtil::ZipSource{name, file.fileName()});
        }
        const QString zip = dir.filePath(QStringLiteral("rt.zip"));
        QString problem;
        check(ZipUtil::createZip(zip, entries, &problem), "夹具：打包假组件", problem);
        QFile archive(zip);
        check(archive.open(QIODevice::ReadOnly), "夹具：读回组件包");
        Network::RuntimePackage package;
        package.version = QStringLiteral("v1.0.0");
        package.sha256 = QString::fromLatin1(QCryptographicHash::hash(archive.readAll(), QCryptographicHash::Sha256).toHex());
        archive.close();
        const QString root = dir.filePath(QStringLiteral("runtime"));
        runtime = std::make_unique<Runtime>(root);
        check(runtime->installFromArchive(zip, package, &problem), "夹具：装假组件", problem);
        manager = std::make_unique<Network::NetworkManager>(dir.filePath(QStringLiteral("rooms")), root);
        manager->setBackendFactory([this]() -> std::unique_ptr<Network::NetworkBackend> {
            auto made = std::make_unique<FakeEngine>();
            engine = made.get();
            return made;
        });
    }

    /// 网络就绪，节点表里连着一个发现节点（房主要等节点才进运行中）。
    void ready() {
        Network::NetworkSnapshot snapshot;
        snapshot.state = Network::RoomState::NetworkReady;
        snapshot.localVirtualIp = QStringLiteral("10.144.0.1");
        Network::PeerInfo node;
        node.hostname = QStringLiteral("PublicServer");
        node.state = Network::PeerState::P2p;
        snapshot.peers.append(node);
        if (engine) engine->push(snapshot);
        QCoreApplication::processEvents();
    }
};

void settle() {
    for (int i = 0; i < 4; ++i) QCoreApplication::processEvents();
}

void writeServer(const QString &id, const QString &name, int port) {
    ServerModel::Info info;
    info.name = name;
    info.gameVersion = QStringLiteral("1.21.1");
    info.flavorKnown = true;
    QString problem;
    check(ServerRegistry::createServer(id, info, &problem), "夹具：建服务端", problem);
    QFile file(QDir(AppPaths::serverDir(id)).filePath(QStringLiteral("server.properties")));
    check(file.open(QIODevice::WriteOnly) && file.write(QByteArray("server-port=") + QByteArray::number(port)) > 0,
          "夹具：写服务端端口");
}

/// 一个「看起来已安装」的实例：名字、实际版本和加载器写在 wtfml.meta 里。
void writeInstance(const QString &id, const QString &name, const QString &realVersion, const QString &loader) {
    const QString dir = AppPaths::versionDir(id);
    QDir().mkpath(dir);
    writeFileAt(dir + QLatin1Char('/') + id + QStringLiteral(".json"),
                QJsonDocument(QJsonObject{{QStringLiteral("id"), id},
                                          {QStringLiteral("type"), QStringLiteral("release")}})
                    .toJson(QJsonDocument::Compact));
    writeFileAt(dir + QLatin1Char('/') + id + QStringLiteral(".jar"), QByteArrayLiteral("mp-jar"));
    writeFileAt(dir + QStringLiteral("/wtfml.meta"),
                QJsonDocument(QJsonObject{{QStringLiteral("name"), name},
                                          {QStringLiteral("realVersion"), realVersion},
                                          {QStringLiteral("loaderName"), loader}})
                    .toJson(QJsonDocument::Compact));
}

}  // namespace

int MwMultiplayerCheck(QApplication &) {
    const QString idA = QStringLiteral("mp-inst-a");
    const QString idB = QStringLiteral("mp-inst-b");
    writeInstance(idA, QStringLiteral("甲包"), QStringLiteral("1.21.4"), QStringLiteral("Fabric"));
    writeInstance(idB, QStringLiteral("乙包"), QStringLiteral("1.20.1"), QString());
    Fixture f;
    writeServer(QStringLiteral("mp-server"), QStringLiteral("生存服"), 25571);
    // MainWindow 构造时会获取游戏版本清单。给测试窗口接上本机接口，关闭每日一言。
    FakeNetwork startupNetwork;
    if (!startupNetwork.start()) return 2;
    installFakeNetworkSettings(startupNetwork);
    QSettings().setValue(QStringLiteral("Launcher/DailyQuote"), false);
    MainWindow window;
    window.resize(1280, 800);
    window.show();
    settle();

    auto *controller = window.findChild<MultiplayerController *>();
    auto *page = window.findChild<MultiplayerPage *>();
    auto *workspace = window.findChild<ServerWorkspaceController *>();
    check(controller != nullptr && page != nullptr && workspace != nullptr, "接线：控制器、页面、服务端工作区都在");
    if (controller == nullptr || page == nullptr || workspace == nullptr) return 0;

    QString clipboard;
    controller->setClipboardReader([&clipboard] { return clipboard; });
    controller->useSession(new Network::MultiplayerSessionController(f.manager.get(), f.runtime.get()));
    const auto session = [&] { return controller->session(); };
    const auto click = [&](const char *name) {
        auto *b = page->findChild<QAbstractButton *>(QString::fromLatin1(name));
        check(b != nullptr && b->isVisible() && b->isEnabled(), "按钮在页面上可点", QString::fromLatin1(name));
        if (b != nullptr) b->click();
        settle();
    };
    QTabWidget *tabs = window.ui()->getTabWidget();
    auto *nav = qobject_cast<TitleBarButton *>(window.ui()->titleBar()->navButton(MainWindowUI::multiplayerTabIndex()));
    using Dot = TitleBarButton::NavDot;

    // 每个信号都有接收方（按钮发了命令却没人接的那类问题）。
    {
        const QStringList loose = unconnectedSignalsUnder(page);
        check(loose.isEmpty(), "接线：联机页每个信号都有接收方", loose.join(QStringLiteral(", ")));
    }

    // ---- 剪贴板规则 ----
    const QString code = Network::ScaffoldingCode::generate();
    {
        const auto offer = [](const QString &text, bool empty = true, const QSet<QString> &seen = {}) {
            return MultiplayerController::clipboardOffer(text, empty, seen);
        };
        check(offer(code) == code && offer(QStringLiteral("  %1\n").arg(code.toLower())) == code,
              "剪贴板：合法邀请码才提示，忽略大小写和首尾空白");
        check(offer(QStringLiteral("来玩 %1").arg(code)).isEmpty() && offer(QStringLiteral("U/ABC")).isEmpty() &&
                  offer(QString()).isEmpty() && offer(QString(5000, QLatin1Char('A'))).isEmpty(),
              "剪贴板：夹在句子里、不完整、空的和很长的都不提示");
        check(offer(code, false).isEmpty() && offer(code, true, {code}).isEmpty(), "剪贴板：输入框有字或处理过的码不提示");

        using Reason = Network::EndReason;
        check(!MultiplayerController::showsEndedPage(Reason::HostClosedBySelf) &&
                  !MultiplayerController::showsEndedPage(Reason::LeftBySelf) &&
                  !MultiplayerController::showsEndedPage(Reason::GameExited) &&
                  MultiplayerController::showsEndedPage(Reason::HostClosed) &&
                  MultiplayerController::showsEndedPage(Reason::InviteReset) &&
                  MultiplayerController::showsEndedPage(Reason::Kicked) &&
                  MultiplayerController::showsEndedPage(Reason::Banned),
              "结束页：自己结束的不摆，别人结束的才摆出来说明原因");

        auto *box = page->findChild<QWidget *>(QStringLiteral("multiplayerClipboardOffer"));
        clipboard = code;
        settle();
        check(box->isHidden(), "剪贴板：没进联机页时不提示");
        tabs->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        settle();
        check(page->currentPane() == MultiplayerPage::IdlePane && box->isVisible(), "剪贴板：进入联机页后提示");
        click("multiplayerClipboardDismiss");
        tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
        tabs->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        settle();
        check(!box->isVisible(), "剪贴板：忽略过的码不再提示");
        clipboard.clear();
    }

    // ---- 邀请码不合法：就地提示，不建会话 ----
    {
        auto *edit = page->findChild<QLineEdit *>(QStringLiteral("multiplayerInviteEdit"));
        edit->setText(QStringLiteral("U/0000-0000-0000-0001"));
        settle();
        auto *problem = page->findChild<QLabel *>(QStringLiteral("multiplayerJoinProblem"));
        check(problem->isVisible() && !problem->text().isEmpty() && session()->state() == SessionState::Idle,
              "加入：输够长度但不合法时就地提示");
        edit->setText(QStringLiteral(" %1 ").arg(code.toLower()));
        settle();
        check(!problem->isVisible(), "加入：小写带空格的合法码不报错", problem->text());
        edit->clear();
    }

    // ---- 联机页自己选实例：不跟随主页，建房和房间里换实例都用它 ----
    {
        QComboBox *home = window.ui()->getInstalledVersionCombo();
        auto *combo = page->findChild<QComboBox *>(QStringLiteral("multiplayerInstanceCombo"));
        window.refreshInstalledVersionsForTest();
        tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
        tabs->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        settle();
        const int rowA = home->findData(idA);
        const int rowB = home->findData(idB);
        check(combo != nullptr && rowA >= 0 && rowB >= 0 && combo->count() >= 2 &&
                  combo->currentData().toString() == home->currentData().toString(),
              "实例：联机页默认选中主页那一个",
              combo != nullptr ? combo->currentData().toString() : QStringLiteral("没有下拉框"));
        if (combo != nullptr && rowA >= 0 && rowB >= 0) {
            combo->setCurrentIndex(combo->findData(idB));
            settle();
            home->setCurrentIndex(rowA);
            settle();
            check(combo->currentData().toString() == idB && session()->state() == SessionState::Idle,
                  "实例：主页换版本，联机页的选中项不变", combo->currentData().toString());
            page->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().at(2)->click();
            settle();
            click("multiplayerCreate");
            f.ready();
            check(session()->state() == SessionState::HostActive &&
                      session()->roomInfo().game.instanceName == home->itemText(rowB),
                  "实例：建房带上联机页选的实例", session()->roomInfo().game.instanceName);
            emit page->instanceChosen(idA);
            settle();
            check(session()->state() == SessionState::HostActive &&
                      session()->roomInfo().game.instanceName == home->itemText(rowA),
                  "实例：房主在房间里换实例，房间的游戏信息跟着变", session()->roomInfo().game.instanceName);
            // 再选同一个：房间信息可能不是按联机页选的实例算出来的（建房时共享的是本地服务端、之后换了
            // 来源；选中的实例被删掉后回到了主页那个），这一下是把它改回来的唯一办法。
            int pushed = 0;
            const QMetaObject::Connection link =
                QObject::connect(session(), &Network::MultiplayerSessionController::roomInfoUpdated, &window,
                                 [&pushed](const Network::RoomInfo &) { ++pushed; });
            emit page->instanceChosen(idA);
            settle();
            QObject::disconnect(link);
            check(pushed > 0 && session()->roomInfo().game.instanceName == home->itemText(rowA),
                  "实例：再选同一个实例也把房间信息推给房客", QString::number(pushed));
            click("multiplayerLeave");
            check(session()->state() == SessionState::Idle && page->currentPane() == MultiplayerPage::IdlePane,
                  "实例：收尾回到空闲");
        }
    }

    // ---- 共享本地服务端：建房、复制、关闭房间要确认 ----
    const auto host = [&](int source) {
        page->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().at(source)->click();
        settle();
        click("multiplayerCreate");
    };
    host(1);
    check(session()->state() == SessionState::HostPreparing && session()->roomInfo().gamePort == 25571 &&
              session()->roomInfo().source == Network::HostSource::Server &&
              nav != nullptr && nav->navDot() == Dot::Busy,
          "建房：本地服务端用 server.properties 里的端口，导航点为准备中", QString::number(session()->roomInfo().gamePort));
    f.ready();
    // 房主只认连着信息口的人；这里不起房客，直接给界面两名没有名字的成员。
    QList<Network::MemberInfo> members = session()->members();
    for (int i = 2; i < 4; ++i) {
        Network::MemberInfo guest;
        guest.id = QString::number(i);
        members.append(guest);
    }
    emit session()->membersUpdated(members);
    settle();
    check(session()->state() == SessionState::HostActive && nav->navDot() == Dot::Ok &&
              page->findChild<QLabel *>(QStringLiteral("multiplayerFact"))->text() == QStringLiteral("生存服"),
          "建房：网络就绪后运行中，写出共享的服务端");
    check(page->findChild<QWidget *>(QStringLiteral("multiplayerServerNotice"))->isVisible(), "服务端没在运行时提示");
    check(page->findChild<QLabel *>(QStringLiteral("multiplayerOnline"))->text() == QStringLiteral("—") &&
              page->findChild<QLabel *>(QStringLiteral("multiplayerMemberCount"))->text().contains(QLatin1Char('2')),
          "建房：没有服务端状态时不把房主与两名房客当作游戏在线玩家");
    {
        const QString before = QApplication::clipboard()->text();
        click("multiplayerCopyInvite");
        check(QApplication::clipboard()->text() == session()->roomInfo().inviteCode, "复制邀请码");
        QApplication::clipboard()->setText(before);
    }

    tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
    window.resize(960, 700);
    settle();
    tabs->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
    settle();
    check(session()->state() == SessionState::HostActive && page->currentPane() == MultiplayerPage::RoomPane,
          "切页、改窗口大小后仍是运行中的房间");

    const auto answered = [&](int choice, const std::function<void()> &action) {
        PromptAnswerer answerer({choice});
        answerer.start();
        action();
        settle();
        answerer.stop();
        return answerer.answered;
    };
    {
        const auto asked = answered(1, [&] { click("multiplayerLeave"); });
        check(asked.size() == 1 && asked.first().text.contains(QStringLiteral("2 名玩家")) &&
                  session()->state() == SessionState::HostActive,
              "关闭房间：有其他成员时先问，取消不关");
    }
    {
        const QString old = session()->roomInfo().inviteCode;
        auto asked = answered(1, [&] { emit page->resetInviteRequested(); });
        check(asked.size() == 1 && asked.first().text.contains(QStringLiteral("新邀请码")) &&
                  session()->roomInfo().inviteCode == old,
              "重置邀请码：先说明已加入的人会断开，取消不换");
        const QString guest = members.last().id;
        asked = answered(1, [&] { emit page->banRequested(guest); });
        check(asked.size() == 1 && asked.first().text.contains(QStringLiteral("未知玩家")), "拉黑：先问，没有名字的写「未知玩家」");
    }

    // ---- 关窗：房间开着先问 ----
    {
        const auto asked = answered(1, [&] { window.close(); });
        check(asked.size() == 1 && asked.first().title == QStringLiteral("联机房间仍在运行") && window.isVisible() &&
                  session()->state() == SessionState::HostActive,
              "关窗：房间运行中先确认，取消后窗口和房间都在",
              asked.isEmpty() ? QStringLiteral("没有提示") : asked.first().title);
    }

    // ---- 服务端停止：按「游戏退出自动关房」决定 ----
    const auto setAutoClose = [](bool on) {
        Network::MultiplayerConfigStore store;
        store.load();
        Network::MultiplayerConfig config = store.config();
        config.autoCloseOnGameExit = on;
        store.set(config);
        store.save();
    };
    setAutoClose(false);
    emit workspace->exited(QStringLiteral("mp-server"), 0);
    settle();
    check(session()->state() == SessionState::HostActive &&
              page->findChild<QWidget *>(QStringLiteral("multiplayerServerNotice"))->isVisible(),
          "服务端停止：没开自动关房时只提示，房间保留");
    setAutoClose(true);
    emit workspace->exited(QStringLiteral("别的服务端"), 0);
    settle();
    check(session()->state() == SessionState::HostActive, "服务端停止：别的服务端不影响房间");
    emit workspace->exited(QStringLiteral("mp-server"), 0);
    settle();
    check(session()->state() == SessionState::Idle && page->currentPane() == MultiplayerPage::IdlePane &&
              nav->navDot() == Dot::None,
          "服务端停止：开着自动关房时关闭房间，直接回空闲页，不摆结束页");

    // ---- 准备阶段取消不问；没有其他人时关闭不问 ----
    host(2);
    {
        const auto asked = answered(0, [&] { click("multiplayerLeave"); });
        check(asked.isEmpty() && session()->state() == SessionState::Idle, "取消创建：直接回空闲，不确认");
    }
    host(2);
    f.ready();
    {
        const auto asked = answered(0, [&] { click("multiplayerLeave"); });
        check(asked.isEmpty() && session()->state() == SessionState::Idle &&
                  page->currentPane() == MultiplayerPage::IdlePane,
              "关闭房间：只有自己时不确认，关房后直接回空闲页");
    }

    // ---- 设置子页：改动存盘并回填建房默认值 ----
    {
        controller->openSettings();
        settle();
        auto *settings = window.findChild<MultiplayerSettingsPage *>();
        check(settings != nullptr && settings->isVisible(), "联机设置打开");
        if (settings != nullptr) {
            const QStringList loose = unconnectedSignalsUnder(settings);
            check(loose.isEmpty(), "接线：联机设置每个信号都有接收方", loose.join(QStringLiteral(", ")));
            Network::MultiplayerConfig config = settings->config();
            config.defaultMaxPlayers = 12;
            config.defaultAccessMode = QStringLiteral("approval");
            emit settings->configEdited(config);
            Network::MultiplayerConfigStore store;
            store.load();
            check(store.config().defaultMaxPlayers == 12 && page->hostChoice().maxPlayers == 12 &&
                      page->hostChoice().accessMode == QLatin1String("approval"),
                  "联机设置：存盘，并用作下次建房的默认值");
            settings->reject();
            settle();
        }
    }

    // ---- 确认退出后房间关闭 ----
    host(2);
    f.ready();
    check(session()->state() == SessionState::HostActive, "关窗前房间在运行");
    controller->shutdown();
    check(session()->state() == SessionState::Idle && !controller->roomOpen(), "退出收尾：房间已关闭");
    check(startupNetwork.hits.value(QStringLiteral("/version_manifest_v2.json")) > 0,
          "#521 窗口启动时从本机模拟服务获取版本列表");
    return 0;
}
