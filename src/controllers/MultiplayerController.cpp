/**
 * @file MultiplayerController.cpp
 * @brief 「联机」页的控制器（见 .hpp）。
 */
#include "MultiplayerController.hpp"

#include "InlineMessage.hpp"
#include "MainWindow.hpp"
#include "MultiplayerNetworkDetail.hpp"
#include "MultiplayerSettingsPage.hpp"
#include "OverlayHost.hpp"
#include "TitleBar.hpp"
#include "auth/AccountStore.hpp"
#include "auth/AuthManager.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "download/ServerInstall.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/VersionManager.hpp"
#include "network/NetworkServerLink.hpp"
#include "server/ServerPropertiesForm.hpp"
#include "server/ServerRegistry.hpp"
#include "util/AppPaths.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QStandardPaths>
#include <QTabWidget>

#include <algorithm>

using MainWindowViewData::instanceCoverMark;
using MainWindowViewData::instanceLoaderName;
using Network::SessionRole;
using Network::SessionState;

namespace {

/// 比较用：去空白、大写。
QString normalizedCode(const QString &text) {
    QString code;
    for (const QChar c : text)
        if (!c.isSpace()) code.append(c.toUpper());
    return code;
}

constexpr int kFullCodeLength = 21;  // U/XXXX-XXXX-XXXX-XXXX

}  // namespace

MultiplayerController::MultiplayerController(MainWindow *owner)
    : QObject(owner),
      m_owner(*owner),
      m_page(owner->m_ui->getMultiplayerPage()),
      m_session(new Network::MultiplayerSessionController(this)),
      m_readClipboard([] { return QApplication::clipboard()->text(); }) {
    connectPage();
    connectSession();
    Network::MultiplayerConfigStore store;
    store.load();
    m_page->setDefaults(store.config().defaultAccessMode, store.config().defaultMaxPlayers);
    owner->installEventFilter(this);
    connect(owner->m_ui->getTabWidget(), &QTabWidget::currentChanged, this, [this](int index) {
        if (index == MainWindowUI::multiplayerTabIndex()) onPageShown();
    });
    connect(owner->m_serverWorkspace, &ServerWorkspaceController::statusChanged, this,
            [this](const QString &id, ServerModel::Status status) {
                syncServers();
                if (id == m_serverId && (status == ServerModel::Status::Running || status == ServerModel::Status::Starting))
                    m_page->setServerStopped(false);
            });
    connect(owner->m_serverWorkspace, &ServerWorkspaceController::externalStateChanged, this,
            [this](const QString &id) {
                syncServers();
                if (id == m_serverId)
                    m_page->setServerStopped(!m_owner.m_serverWorkspace->isExternalRunning(id) &&
                                             !m_owner.m_serverWorkspace->runningServerIds().contains(id));
            });
    // 排队处理：要等 ServerRunController 先判完会不会自动重启。
    connect(owner->m_serverWorkspace, &ServerWorkspaceController::exited, this,
            [this](const QString &id, int) { onServerExited(id); }, Qt::QueuedConnection);
}

// ---------------------------------------------------------------------------
// 接线
// ---------------------------------------------------------------------------

void MultiplayerController::connectPage() {
    using Page = MultiplayerPage;
    connect(m_page, &Page::installRequested, this, &MultiplayerController::installCore);
    connect(m_page, &Page::importRequested, this, &MultiplayerController::importCore);
    connect(m_page, &Page::cancelInstallRequested, this, [this] { m_session->cancelCoreInstall(); });
    connect(m_page, &Page::createRequested, this, &MultiplayerController::create);
    connect(m_page, &Page::joinRequested, this, [this](const QString &code) {
        QString problem;
        if (!Network::MultiplayerSessionController::isInviteCodeValid(code)) {
            problem = tr("邀请码无效，核对后重新输入。");
        } else if (m_session->joinRoom(code, m_owner.m_authManager->playerName(), &problem)) {
            m_seenCodes.insert(normalizedCode(code));
            return;
        }
        m_page->setJoinProblem(problem);
    });
    connect(m_page, &Page::inviteEdited, this, [this](const QString &text) {
        if (!text.isEmpty()) m_page->setClipboardOffer(QString());
        // 输够长度才判，输到一半不报错。
        if (normalizedCode(text).size() >= kFullCodeLength &&
            !Network::MultiplayerSessionController::isInviteCodeValid(text))
            m_page->setJoinProblem(tr("邀请码无效，核对后重新输入。"));
    });
    const auto seen = [this](const QString &code) { m_seenCodes.insert(normalizedCode(code)); };
    connect(m_page, &Page::clipboardAccepted, this, seen);
    connect(m_page, &Page::clipboardDismissed, this, seen);
    connect(m_page, &Page::probeRequested, this, &MultiplayerController::probe);
    connect(m_page, &Page::manageServersRequested, this, [this] {
        m_owner.setInstanceMode(MainWindowUI::InstanceMode::Server);
        m_owner.m_ui->getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
    });
    connect(m_page, &Page::leaveRequested, this, &MultiplayerController::leave);
    connect(m_page, &Page::launchRequested, this, &MultiplayerController::launch);
    connect(m_page, &Page::switchInstanceRequested, this, &MultiplayerController::switchInstance);
    connect(m_page, &Page::instanceChosen, this, &MultiplayerController::selectInstance);
    connect(m_page, &Page::worldChosen, this, [this](quint16 port) {
        QString problem;
        if (m_session->selectLanWorld(port, &problem)) setSharedServer(QString());
        else warn(tr("无法共享该世界"), problem);
    });
    connect(m_page, &Page::manualPortRequested, this, &MultiplayerController::askPort);
    connect(m_page, &Page::pickServerRequested, this, &MultiplayerController::pickServer);
    connect(m_page, &Page::changeSourceRequested, this, &MultiplayerController::changeSource);
    connect(m_page, &Page::startServerRequested, this, [this] {
        if (!m_serverId.isEmpty()) m_owner.m_serverRun->start(m_serverId);
    });
    connect(m_page, &Page::copyInviteRequested, this, [this] {
        m_seenCodes.insert(normalizedCode(m_room.inviteCode));  // 自己发出去的码，回到空闲页不再提示加入
        QApplication::clipboard()->setText(m_room.inviteCode);
    });
    connect(m_page, &Page::copyAddressRequested, this,
            [this] { QApplication::clipboard()->setText(m_room.localAddress); });
    connect(m_page, &Page::resetInviteRequested, this, [this] {
        if (!confirm(tr("重置邀请码"),
                     tr("当前邀请码立即失效，已加入的玩家将断开，需凭新邀请码加入。"), tr("重置")))
            return;
        QString problem;
        if (!m_session->resetInviteCode(&problem)) warn(tr("无法重置邀请码"), problem);
    });
    connect(m_page, &Page::joinRequestAnswered, this,
            [this](const QString &id, bool approve) { m_session->respondJoinRequest(id, approve); });
    connect(m_page, &Page::kickRequested, this, [this](const QString &id) { m_session->kickPeer(id); });
    connect(m_page, &Page::banRequested, this, [this](const QString &id) {
        QString name;
        for (const Network::MemberInfo &m : std::as_const(m_members))
            if (m.id == id) name = m.name;
        if (name.isEmpty()) name = tr("未知玩家");
        if (confirm(tr("拉黑玩家"), tr("「%1」将被移出房间，本次房间关闭前无法再次加入。").arg(name), tr("拉黑")))
            m_session->banPeer(id);
    });
    connect(m_page, &Page::reconnectRequested, this, [this] { m_session->reconnectNow(); });
    connect(m_page, &Page::retryRequested, this, [this] {
        QString problem;
        if (!m_session->retry(&problem)) warn(tr("无法重试"), problem);
    });
    connect(m_page, &Page::backRequested, this, [this] { m_session->resetToIdle(); });
    connect(m_page, &Page::networkDetailRequested, this, &MultiplayerController::openDetail);
    connect(m_page, &Page::exportLogsRequested, this, &MultiplayerController::exportLogs);
    connect(m_page, &Page::settingsRequested, this, &MultiplayerController::openSettings);
}

void MultiplayerController::useSession(Network::MultiplayerSessionController *session) {
    delete m_session;
    m_session = session;
    m_session->setParent(this);
    connectSession();
}

void MultiplayerController::connectSession() {
    using Session = Network::MultiplayerSessionController;
    connect(m_session, &Session::stateChanged, this,
            [this](SessionState, SessionState current, qint64) { onStateChanged(current); });
    connect(m_session, &Session::roomInfoUpdated, this, [this](const Network::RoomInfo &room) {
        m_room = room;
        syncOfflineAccount();
        m_page->setRoom(room);
        syncVersionNotice();
        syncDetail();
    });
    connect(m_session, &Session::membersUpdated, this, [this](const QList<Network::MemberInfo> &members) {
        m_members = members;
        m_page->setMembers(members);
        syncDetail();
    });
    connect(m_session, &Session::stepChanged, m_page, &MultiplayerPage::setStep);
    connect(m_session, &Session::lanWorldsUpdated, this, [this](const QList<Network::LanWorld> &worlds) {
        QList<MultiplayerPage::World> rows;
        for (const Network::LanWorld &w : worlds) rows.append({w.port, w.worldName});
        m_page->setWorlds(rows);
    });
    connect(m_session, &Session::joinRequestReceived, this, [this](const Network::JoinRequest &request) {
        m_page->addJoinRequest(request);
        QApplication::alert(&m_owner);  // 房主多半在游戏里，任务栏闪一下
    });
    connect(m_session, &Session::joinRequestExpired, m_page, &MultiplayerPage::removeJoinRequest);
    connect(m_session, &Session::reconnectProgress, m_page,
            [this](int attempt, int max, int next, const QString &) { m_page->setReconnect(attempt, max, next); });
    connect(m_session, &Session::errorOccurred, m_page, &MultiplayerPage::setError);
    connect(m_session, &Session::sessionEnded, this, [this](Network::EndReason reason, int seconds, int peak) {
        const bool serverStopped = m_serverStopped;
        m_serverStopped = false;
        // 自己结束的房间不摆结束页（那一页只有「返回」和「导出日志…」）：关房、离开、游戏退出后
        // 直接回空闲页。别人结束的（房主关房、重置邀请码、踢出、拉黑）照旧摆出来说明原因。
        if (!showsEndedPage(reason)) {
            m_session->resetToIdle();
            return;
        }
        m_page->setEnded(reason, serverStopped, seconds, peak);
    });
    connect(m_session, &Session::coreInstallProgress, this, [this](const Network::CoreInstallProgress &p) {
        m_page->setInstallProgress(p);
        syncSettingsCore(p.phase == Network::CoreInstallPhase::Downloading && p.totalBytes > 0
                             ? tr("正在下载 %1%").arg(p.receivedBytes * 100 / p.totalBytes)
                             : tr("正在安装"));
    });
    connect(m_session, &Session::coreInstallFinished, this, [this] { m_page->setInstallProblem(QString()); });
    connect(m_session, &Session::coreInstallFailed, this, [this](Network::MultiplayerErrorCode code, const QString &) {
        using Code = Network::MultiplayerErrorCode;
        const QString text = code == Code::CoreNotFound ? tr("下载未完成，检查网络后重试。")
                             : code == Code::CoreChecksumMismatch
                                 ? tr("文件校验不通过，重新下载或导入官方压缩包。")
                                 : tr("组件安装失败，重试或从本地导入。");
        m_page->setInstallProblem(text);
        // 原来的组件还在时页面已经回到空闲，准备页上那句看不到。
        if (m_session->state() != SessionState::CoreMissing) warn(tr("联机组件安装失败"), text);
    });
    connect(m_session, &Session::networkProbeUpdated, this, [this](bool ok) {
        m_page->setProbe(ok ? MultiplayerPage::Probe::Ok : MultiplayerPage::Probe::Failed);
    });

    m_room = m_session->roomInfo();
    m_members = m_session->members();
    m_page->setRoom(m_room);
    m_page->setMembers(m_members);
    onStateChanged(m_session->state());
}

void MultiplayerController::onStateChanged(SessionState state) {
    m_state = state;
    if (state == SessionState::Idle || state == SessionState::GuestConnecting) setSharedServer(QString());
    if (state == SessionState::HostPreparing || state == SessionState::GuestConnecting) {
        m_page->setWorlds({});
        m_page->setVersionNotice(QString());
    }
    if (state == SessionState::Ended || state == SessionState::Error) m_page->clearJoinRequests();
    m_page->setState(state);
    syncNavDot();
    if (state != SessionState::CoreInstalling) syncSettingsCore();
    if (state == SessionState::Idle && m_page->isVisible()) refreshIdle();
}

void MultiplayerController::syncNavDot() {
    using Dot = TitleBarButton::NavDot;
    Dot dot = Dot::None;
    switch (m_state) {
    case SessionState::HostActive:
    case SessionState::GuestActive: dot = Dot::Ok; break;
    case SessionState::HostPreparing:
    case SessionState::HostScanning:
    case SessionState::GuestConnecting:
    case SessionState::CoreInstalling: dot = Dot::Busy; break;
    case SessionState::Reconnecting: dot = Dot::Warn; break;
    case SessionState::Error: dot = Dot::Danger; break;
    default: break;
    }
    if (auto *nav = qobject_cast<TitleBarButton *>(
            m_owner.m_ui->titleBar()->navButton(MainWindowUI::multiplayerTabIndex())))
        nav->setNavDot(dot);
}

// ---------------------------------------------------------------------------
// 页面露出来时
// ---------------------------------------------------------------------------

bool MultiplayerController::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::WindowActivate && m_page->isVisible()) checkClipboard();
    return QObject::eventFilter(watched, event);
}

void MultiplayerController::onPageShown() {
    syncInstance();
    syncLaunching();
    syncOfflineAccount();
    refreshIdle();
}

void MultiplayerController::syncOfflineAccount() {
    m_page->setOfflineAccount(AccountStore::isOffline(AccountStore::activeUuid()));
}

void MultiplayerController::refreshIdle() {
    syncServers();
    if (!m_probed && m_state == SessionState::Idle) probe();
    checkClipboard();
}

void MultiplayerController::probe() {
    m_probed = true;
    m_page->setProbe(MultiplayerPage::Probe::Checking);
    m_session->probeNetwork();
}

QString MultiplayerController::clipboardOffer(const QString &text, bool inputEmpty, const QSet<QString> &seen) {
    // 只认整段就是邀请码的文本；太长的直接略过，不去解析别人的内容。
    if (!inputEmpty || text.size() > 64) return {};
    const QString code = normalizedCode(text);
    if (code.isEmpty() || seen.contains(code)) return {};
    return Network::MultiplayerSessionController::isInviteCodeValid(code) ? code : QString();
}

bool MultiplayerController::showsEndedPage(Network::EndReason reason) {
    using Reason = Network::EndReason;
    switch (reason) {
    case Reason::HostClosed:
    case Reason::InviteReset:
    case Reason::Kicked:
    case Reason::Banned:
        return true;
    case Reason::HostClosedBySelf:
    case Reason::LeftBySelf:
    case Reason::GameExited:
        break;
    }
    return false;
}

void MultiplayerController::checkClipboard() {
    m_page->setClipboardOffer(m_state == SessionState::Idle
                                  ? clipboardOffer(m_readClipboard(), m_page->inviteInput().isEmpty(), m_seenCodes)
                                  : QString());
}

QString MultiplayerController::homeInstance() const {
    const QComboBox *combo = m_owner.m_ui->getInstalledVersionCombo();
    return combo->currentIndex() < 0 ? QString() : combo->currentData().toString();
}

QString MultiplayerController::currentInstance() const {
    return m_instanceId.isEmpty() ? homeInstance() : m_instanceId;
}

Network::GameInfo MultiplayerController::gameInfoOf(const QString &id) const {
    if (id.isEmpty()) return {};
    Network::GameInfo info;
    info.instanceName = m_owner.instanceDisplayName(id);
    info.mcVersion = m_owner.m_versionManager->instanceDisplayGameVersion(id);
    info.loader = instanceLoaderName(m_owner.m_versionManager->displayParts(id), m_owner.m_versionManager,
                                     &info.loaderVersion);
    return info;
}

Network::GameInfo MultiplayerController::gameInfo() const { return gameInfoOf(currentInstance()); }

MultiplayerPage::Instance MultiplayerController::describeInstance(const QString &id) const {
    MultiplayerPage::Instance view;
    if (id.isEmpty()) return view;
    const Network::GameInfo info = gameInfoOf(id);
    view.id = id;
    view.name = info.instanceName;
    QStringList meta;
    if (!info.mcVersion.isEmpty()) meta << QStringLiteral("Minecraft %1").arg(info.mcVersion);
    if (!info.loader.isEmpty()) meta << QStringLiteral("%1 %2").arg(info.loader, info.loaderVersion).trimmed();
    view.meta = meta.join(QStringLiteral(" · "));
    view.icon = instanceCoverMark(m_owner.m_versionManager->displayParts(id), 64);
    return view;
}

QList<MultiplayerPage::Instance> MultiplayerController::instances() const {
    QList<MultiplayerPage::Instance> list;
    for (const MainWindowUI::HomePickerInstance &row : m_owner.currentFolderInstancePickerRows(QString()))
        list.append(describeInstance(row.id));
    return list;
}

void MultiplayerController::syncInstance() {
    const QList<MultiplayerPage::Instance> list = instances();
    // 选中的实例不在了（删了、换了游戏文件夹）：回到主页选中的那个。
    const bool kept = std::any_of(list.cbegin(), list.cend(),
                                  [this](const MultiplayerPage::Instance &item) { return item.id == m_instanceId; });
    if (!kept) m_instanceId = homeInstance();
    m_page->setInstances(list, m_instanceId);
    syncVersionNotice();
}

void MultiplayerController::syncLaunching() { m_page->setLaunching(m_owner.m_launchController->launchInProgress()); }

QList<MultiplayerPage::Server> MultiplayerController::servers() const {
    const QStringList running = m_owner.m_serverWorkspace->runningServerIds();
    QList<MultiplayerPage::Server> list;
    for (const QString &id : ServerRegistry::serverIds()) {
        const ServerModel::Info meta = ServerRegistry::readMeta(id);
        MultiplayerPage::Server server;
        server.id = id;
        server.name = meta.name.isEmpty() ? id : meta.name;
        server.meta = QStringList{meta.flavorKnown ? ServerInstall::flavorName(meta.flavor) : QString(), meta.gameVersion}
                          .join(QLatin1Char(' '))
                          .trimmed();
        server.port = Network::NetworkServerLink::readServerPort(ServerRegistry::workingDirectory(id), nullptr);
        server.running = running.contains(id) || m_owner.m_serverWorkspace->isExternalRunning(id);
        // 文件里没写时按游戏缺省（开启）算。
        server.onlineMode = ServerPropertiesForm::valueOf(ServerRegistry::readProperties(id),
                                                          *ServerPropertiesForm::fieldFor(QStringLiteral("online-mode")))
                                .compare(QLatin1String("true"), Qt::CaseInsensitive) == 0;
        list.append(server);
    }
    return list;
}

void MultiplayerController::syncServers() {
    if (m_page->isVisible()) m_page->setServers(servers());
}

void MultiplayerController::syncVersionNotice() {
    QString text;
    const QString id = currentInstance();
    if (m_room.role == SessionRole::Guest && !m_room.game.mcVersion.isEmpty() && !id.isEmpty()) {
        const Network::GameInfo mine = gameInfo();
        const bool same = (mine.mcVersion.isEmpty() || mine.mcVersion == m_room.game.mcVersion) &&
                          mine.loader.compare(m_room.game.loader, Qt::CaseInsensitive) == 0;
        if (!same) {
            const QString loader = m_room.game.loader.isEmpty()
                                       ? tr("原版")
                                       : QStringLiteral("%1 %2").arg(m_room.game.loader, m_room.game.loaderVersion).trimmed();
            text = tr("房主运行 Minecraft %1（%2），当前所选为「%3」。").arg(m_room.game.mcVersion, loader, mine.instanceName);
        }
    }
    m_page->setVersionNotice(text);
}

// ---------------------------------------------------------------------------
// 动作
// ---------------------------------------------------------------------------

void MultiplayerController::warn(const QString &title, const QString &text) {
    InlineMessage::warning(m_owner.m_ui->overlay(), title, text);
}

bool MultiplayerController::confirm(const QString &title, const QString &text, const QString &yes) {
    return InlineMessage::ask(m_owner.m_ui->overlay(), MessageKind::Question, title, text, {yes, tr("取消")}, 1, 0) == 0;
}

int MultiplayerController::otherMembers() const {
    return int(std::count_if(m_members.cbegin(), m_members.cend(), [](const Network::MemberInfo &m) { return !m.isSelf; }));
}

void MultiplayerController::installCore() {
    m_page->setInstallProblem(QString());
    QString problem;
    if (!m_session->installCore(&problem)) warn(tr("无法安装联机组件"), problem);
}

void MultiplayerController::importCore() {
    const QString path = QFileDialog::getOpenFileName(
        &m_owner, tr("导入联机组件"), QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        tr("EasyTier 压缩包 (*.zip)"));
    if (path.isEmpty()) return;
    m_page->setInstallProblem(QString());
    QString problem;
    if (!m_session->importCore(path, &problem)) warn(tr("无法安装联机组件"), problem);
}

void MultiplayerController::create(const MultiplayerPage::HostChoice &choice) {
    Network::HostRoomRequest request;
    request.playerName = m_owner.m_authManager->playerName();
    request.roomName = choice.roomName;
    request.accessMode = choice.accessMode;
    request.maxPlayers = choice.maxPlayers;
    request.game = gameInfo();
    if (choice.source != MultiplayerPage::Source::LanWorld) {
        request.source = Network::HostSource::Port;
        request.port = choice.port;
    }
    if (choice.source == MultiplayerPage::Source::Server) {
        request.source = Network::HostSource::Server;
        const ServerModel::Info meta = ServerRegistry::readMeta(choice.serverId);
        using Flavor = ServerInstall::Flavor;
        // 插件端对客户端来说就是原版，加载器留空。
        const bool modded = meta.flavorKnown && (meta.flavor == Flavor::Fabric || meta.flavor == Flavor::Forge ||
                                                 meta.flavor == Flavor::NeoForge || meta.flavor == Flavor::Quilt);
        request.game = {meta.gameVersion, modded ? ServerInstall::flavorName(meta.flavor) : QString(),
                        modded ? meta.loaderVersion : QString(), meta.name};
    }
    QString problem;
    if (!m_session->createHostRoom(request, &problem)) {
        warn(tr("无法创建房间"), problem);
        return;
    }
    setSharedServer(choice.serverId);
}

void MultiplayerController::leave() {
    const bool host = m_room.role == SessionRole::Host;
    if (m_state == SessionState::GuestConnecting ||
        ((m_state == SessionState::HostPreparing || m_state == SessionState::HostScanning) && otherMembers() == 0 &&
         !m_room.startedAt.isValid())) {
        m_session->resetToIdle();
        return;
    }
    if (host) {
        const int others = otherMembers();
        if (others > 0 &&
            !confirm(tr("关闭房间"),
                     tr("当前仍有 %1 名玩家在线。关闭后连接立即断开，邀请码失效。").arg(others), tr("关闭房间")))
            return;
        if (m_state != SessionState::Ended && m_state != SessionState::Error) m_session->closeRoom();
        return;
    }
    if (m_owner.m_launcherManager->runningCount() > 0 &&
        !confirm(tr("离开房间"), tr("游戏正在运行。离开后当前游戏将与房间断开连接。"), tr("离开房间")))
        return;
    if (m_state != SessionState::Ended && m_state != SessionState::Error) m_session->leaveRoom();
}

void MultiplayerController::launch() {
    const QString id = currentInstance();
    if (id.isEmpty()) {
        warn(tr("未选择实例"), tr("先在联机页选一个实例，再启动游戏。"));
        return;
    }
    // 启动联机页选的实例，主页下拉框不动。
    m_owner.m_launchController->startInstance(id);
}

void MultiplayerController::selectInstance(const QString &id) {
    if (id.isEmpty()) return;
    if (id != m_instanceId) {
        m_instanceId = id;
        syncInstance();
    }
    // 房主在房间里换了实例：把新的游戏信息带给房客。共享本地服务端时房客看的是服务端，不改。
    //
    // 选中的没变也要推一次：房间里的游戏信息可能不是按联机页选的实例算出来的 —— 建房时共享的是
    // 本地服务端、之后换了来源，或选中的实例被删掉后回到了主页那个 —— 这时再选同一个实例是把
    // 房间信息改回来的唯一办法，提前 return 就把它堵死了。
    const bool hosting = m_room.role == SessionRole::Host &&
                         (m_state == SessionState::HostPreparing || m_state == SessionState::HostScanning ||
                          m_state == SessionState::HostActive || m_state == SessionState::Reconnecting);
    if (!hosting || !m_serverId.isEmpty()) return;
    QString problem;
    if (!m_session->setHostGame(gameInfo(), &problem)) warn(tr("无法更新房间信息"), problem);
}

void MultiplayerController::switchInstance() {
    struct Row {
        QString id, text;
        bool match;
    };
    QList<Row> rows;
    const bool guest = m_room.role == SessionRole::Guest;
    for (const MainWindowUI::HomePickerInstance &row : m_owner.currentFolderInstancePickerRows(currentInstance())) {
        const QString version = m_owner.m_versionManager->instanceDisplayGameVersion(row.id);
        const QString loader =
            instanceLoaderName(m_owner.m_versionManager->displayParts(row.id), m_owner.m_versionManager);
        rows.append({row.id, QStringLiteral("%1 · %2").arg(row.title, row.subtitle),
                     version == m_room.game.mcVersion && loader.compare(m_room.game.loader, Qt::CaseInsensitive) == 0});
    }
    // 房客：和房主一致的排在前面，默认选中第一个；房主自己换实例不重排。
    if (guest) std::stable_partition(rows.begin(), rows.end(), [](const Row &row) { return row.match; });
    QStringList items;
    for (const Row &row : std::as_const(rows)) items << row.text;
    int picked = -1;
    if (items.isEmpty() ||
        !InlineMessage::pickFromList(m_owner.m_ui->overlay(), tr("切换实例"),
                                     guest && !rows.first().match ? tr("没有与房主版本和加载器一致的实例。") : QString(),
                                     items, 0, &picked))
        return;
    selectInstance(rows.at(picked).id);
}

void MultiplayerController::share(const QString &serverId, quint16 port) {
    QString problem;
    const bool bound = serverId.isEmpty() ? m_session->bindManualPort(port, &problem)
                                          : m_session->bindLocalServer(port, &problem);
    if (bound) setSharedServer(serverId);
    else warn(tr("无法共享该端口"), problem);
}

void MultiplayerController::askPort() {
    bool ok = false;
    const QString text = InlineMessage::getText(m_owner.m_ui->overlay(), tr("指定端口"),
                                                tr("世界或服务端在本机使用的端口，范围 1024–65535。"),
                                                QStringLiteral("25565"), &ok);
    if (!ok) return;
    const int port = text.trimmed().toInt();
    if (port < 1024 || port > 65535) {
        warn(tr("端口无效"), tr("端口应为 1024–65535 之间的整数。"));
        return;
    }
    share(QString(), quint16(port));
}

void MultiplayerController::pickServer() {
    const QList<MultiplayerPage::Server> list = servers();
    if (list.isEmpty()) {
        InlineMessage::information(m_owner.m_ui->overlay(), tr("暂无本地服务端"), tr("在「管理」的服务端页新建后即可选择。"));
        return;
    }
    QStringList items;
    for (const MultiplayerPage::Server &s : list)
        items << QStringLiteral("%1 · %2").arg(s.name, s.running ? tr("运行中") : tr("未运行"));
    int picked = -1;
    if (!InlineMessage::pickFromList(m_owner.m_ui->overlay(), tr("使用本地服务端"), QString(), items, 0, &picked)) return;
    const MultiplayerPage::Server &server = list.at(picked);
    if (server.port == 0) warn(tr("无法读取服务端端口"), tr("server.properties 中没有有效的 server-port，修改后重试。"));
    else share(server.id, server.port);
}

void MultiplayerController::changeSource() {
    int picked = -1;
    if (!InlineMessage::pickFromList(m_owner.m_ui->overlay(), tr("更换共享来源"), tr("已加入的玩家留在房间内，正在游戏中的需要重新进入。"),
                                     {tr("局域网世界"), tr("本地服务端"), tr("指定端口")}, 0, &picked))
        return;
    if (picked == 1) {
        pickServer();
    } else if (picked == 2) {
        askPort();
    } else {
        m_session->watchLanWorlds();
        setSharedServer(QString());
    }
}

void MultiplayerController::setSharedServer(const QString &serverId) {
    m_serverId = serverId;
    if (serverId.isEmpty()) {
        m_page->setSharedServer(QString());
        m_page->setServerStopped(false);
        return;
    }
    const QString name = ServerRegistry::readMeta(serverId).name;
    m_page->setSharedServer(name.isEmpty() ? serverId : name);
    m_page->setServerStopped(!m_owner.m_serverWorkspace->runningServerIds().contains(serverId) &&
                             !m_owner.m_serverWorkspace->isExternalRunning(serverId));
}

void MultiplayerController::onServerExited(const QString &serverId) {
    if (serverId != m_serverId || m_owner.m_serverWorkspace->runningServerIds().contains(serverId)) return;
    const bool live = m_state == SessionState::HostPreparing || m_state == SessionState::HostScanning ||
                      m_state == SessionState::HostActive || m_state == SessionState::Reconnecting;
    if (!live) return;
    Network::MultiplayerConfigStore store;
    store.load();
    // 崩溃后马上会自动重启的不关房，只提示。
    if (store.config().autoCloseOnGameExit && !m_owner.m_serverRun->restartPending(serverId)) {
        m_serverStopped = true;
        m_session->closeRoom();
    } else {
        m_page->setServerStopped(true);
    }
}

// ---------------------------------------------------------------------------
// 网络详情、日志、设置
// ---------------------------------------------------------------------------

void MultiplayerController::openDetail() {
    if (m_detail != nullptr) return;
    auto *box = new InlineMessageBox(MessageKind::Information, tr("网络详情"), QString(), {tr("关闭")}, 0, -1);
    if (auto *body = box->findChild<QWidget *>(InlineMessageBox::textScrollName())) body->hide();  // 没有正文，不留空行
    m_detail = new MultiplayerNetworkDetail(box);
    syncDetail();
    box->setCloseButtonSide(36);  // 默认的 28 在这张宽浮层上太小
    box->setContent(m_detail, 640);
    connect(m_detail, &MultiplayerNetworkDetail::copyRequested, this,
            [this] { QApplication::clipboard()->setText(m_session->diagnosticsSummary()); });
    connect(m_detail, &MultiplayerNetworkDetail::exportRequested, this, &MultiplayerController::exportLogs);
    m_owner.m_ui->overlay()->execPrompt(box);
    delete box;
}

void MultiplayerController::syncDetail() {
    if (m_detail != nullptr) m_detail->setContent(m_session->displayCoreVersion(), m_room, m_members);
}

void MultiplayerController::exportLogs() {
    const QString path = QFileDialog::getSaveFileName(
        &m_owner, tr("导出联机日志"),
        QDir(QStandardPaths::writableLocation(QStandardPaths::DesktopLocation))
            .filePath(QStringLiteral("multiplayer.log")),
        tr("文本文件 (*.log *.txt);;所有文件 (*)"));
    if (path.isEmpty()) return;
    QString problem;
    const bool ok = m_session->writeDiagnosticLog(path, m_session->diagnosticDetails(), &problem);
    const QString text = ok ? tr("已保存至 %1。").arg(QDir::toNativeSeparators(path)) : problem;
    if (m_detail != nullptr) m_detail->setNote(text);
    else if (ok) InlineMessage::information(m_owner.m_ui->overlay(), tr("日志已导出"), text);
    else warn(tr("无法导出日志"), text);
}

void MultiplayerController::openSettings() {
    m_owner.runWhenOverlayFree([this] {
        auto *page = new MultiplayerSettingsPage;
        m_settingsPage = page;
        Network::MultiplayerConfigStore store;
        store.load();
        page->setConfig(store.config());
        syncSettingsCore(m_state == SessionState::CoreInstalling ? tr("正在安装") : QString());
        connect(page, &MultiplayerSettingsPage::configEdited, this, &MultiplayerController::applyConfig);
        connect(page, &MultiplayerSettingsPage::reinstallRequested, this, &MultiplayerController::installCore);
        connect(page, &MultiplayerSettingsPage::importRequested, this, &MultiplayerController::importCore);
        connect(page, &QDialog::finished, page, &QObject::deleteLater);
        if (!m_owner.m_ui->overlay()->showPage(page, tr("联机设置"), MainWindowUI::multiplayerTabIndex())) delete page;
    });
}

void MultiplayerController::applyConfig(const Network::MultiplayerConfig &config) {
    Network::MultiplayerConfigStore store;
    store.load();
    const Network::MultiplayerConfig before = store.config();
    store.set(config);
    store.save();
    const Network::MultiplayerConfig after = store.config();
    if (m_settingsPage != nullptr) m_settingsPage->setConfig(after);
    if (after.defaultAccessMode != before.defaultAccessMode || after.defaultMaxPlayers != before.defaultMaxPlayers)
        m_page->setDefaults(after.defaultAccessMode, after.defaultMaxPlayers);
    if (after.broadcastWorldName != before.broadcastWorldName)
        m_session->setBroadcastWorldName(after.broadcastWorldName);
    if (after.discoveryNode != before.discoveryNode) probe();
}

void MultiplayerController::syncSettingsCore(const QString &progress) {
    if (m_settingsPage == nullptr) return;
    const QString version = m_session->displayCoreVersion();
    m_settingsPage->setCore(!progress.isEmpty() ? progress : !version.isEmpty() ? version : tr("未安装"),
                            !version.isEmpty(), !progress.isEmpty() || roomOpen());
}

// ---------------------------------------------------------------------------
// 退出
// ---------------------------------------------------------------------------

bool MultiplayerController::roomOpen() const {
    return m_state == SessionState::HostScanning || m_state == SessionState::HostActive ||
           m_state == SessionState::GuestActive || m_state == SessionState::Reconnecting;
}

int MultiplayerController::askQuit() {
    const int others = otherMembers();
    const QString text = m_room.role != SessionRole::Host ? tr("退出启动器后将离开当前房间。")
                         : others > 0 ? tr("退出启动器后房间将关闭，在线的 %1 名玩家会断开连接。").arg(others)
                                      : tr("退出启动器后房间将关闭，邀请码随即失效。");
    return InlineMessage::ask(m_owner.m_ui->overlay(), MessageKind::Question, tr("联机房间仍在运行"), text,
                              {tr("退出"), tr("取消")}, 1, 0);
}

void MultiplayerController::shutdown() {
    if (roomOpen() && m_room.role == SessionRole::Guest) m_session->leaveRoom();
    else if (roomOpen()) m_session->closeRoom();
    else if (m_state == SessionState::HostPreparing || m_state == SessionState::GuestConnecting) m_session->resetToIdle();
    else if (m_state == SessionState::CoreInstalling) m_session->cancelCoreInstall();
}
