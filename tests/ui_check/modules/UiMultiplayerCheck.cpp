// 「联机」页本身：各会话状态显示哪一页、按钮发什么命令、成员就地刷新、报错与结束的文字。
// 不立主窗口、不带后端；控制器的接线（确认框、剪贴板、服务端停止、关窗）在 MwMultiplayerCheck。
#include "Support.hpp"

#include "MultiplayerNetworkDetail.hpp"
#include "MultiplayerPage.hpp"
#include "MultiplayerSettingsPage.hpp"
#include "TitleBar.hpp"

#include <QAbstractButton>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>

using Network::ConnectStep;
using Network::EndReason;
using Network::LinkMode;
using Network::MultiplayerErrorCode;
using Network::SessionRole;
using Network::SessionState;

namespace {

constexpr auto kCode = "U/ABCD-EFGH-JKLM-NPQR";

void pump() {
    for (int i = 0; i < 3; ++i) QApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);  // 撤掉的行走的是 deleteLater
}

template <typename T = QPushButton> T *part(QWidget &root, const char *name) {
    return root.findChild<T *>(QString::fromLatin1(name));
}

/// 这一刻在页面上看得见。
bool shown(QWidget &root, const char *name) {
    const auto *w = part<QWidget>(root, name);
    return w != nullptr && w->isVisible();
}

QString textOf(QWidget &root, const char *name) {
    const auto *l = part<QLabel>(root, name);
    return l == nullptr ? QStringLiteral("<没有 %1>").arg(QLatin1String(name)) : l->text();
}

Network::RoomInfo hostRoom() {
    Network::RoomInfo room;
    room.role = SessionRole::Host;
    room.inviteCode = QString::fromLatin1(kCode);
    room.accessMode = QStringLiteral("code");
    room.maxPlayers = 8;
    return room;
}

Network::MemberInfo member(const QString &id, const QString &name, LinkMode link, qint64 ms = -1) {
    Network::MemberInfo m;
    m.id = id;
    m.name = name;
    m.link = link;
    m.latencyMs = ms;
    m.isSelf = link == LinkMode::Self;
    return m;
}

void enter(MultiplayerPage &page, SessionState state, ConnectStep step, const Network::RoomInfo &room) {
    page.setState(state);
    page.setStep(step);
    page.setRoom(room);
    pump();
}

}  // namespace

int UiMultiplayerCheck(QApplication &) {
    using Page = MultiplayerPage;

    // ---- 每个会话状态显示哪一页、页头右侧那颗写什么 ----
    {
        struct Row {
            SessionState state;
            SessionRole role;
            int pane;
            QString badge;
            QString leave;  // 空 = 不显示
        };
        const QList<Row> rows = {
            {SessionState::CoreMissing, SessionRole::None, Page::SetupPane, {}, {}},
            {SessionState::CoreInstalling, SessionRole::None, Page::SetupPane, {}, {}},
            {SessionState::Idle, SessionRole::None, Page::IdlePane, {}, {}},
            {SessionState::HostPreparing, SessionRole::Host, Page::RoomPane, QStringLiteral("准备中"), QStringLiteral("取消创建")},
            {SessionState::HostScanning, SessionRole::Host, Page::RoomPane, QStringLiteral("等待世界"), QStringLiteral("取消创建")},
            {SessionState::HostActive, SessionRole::Host, Page::RoomPane, QStringLiteral("房间运行中"), QStringLiteral("关闭房间")},
            {SessionState::GuestConnecting, SessionRole::Guest, Page::ConnectingPane, QStringLiteral("正在连接"), QStringLiteral("取消连接")},
            {SessionState::GuestActive, SessionRole::Guest, Page::RoomPane, QStringLiteral("已加入"), QStringLiteral("离开房间")},
            {SessionState::Reconnecting, SessionRole::Guest, Page::RoomPane, QStringLiteral("正在重连"), QStringLiteral("离开房间")},
            {SessionState::Reconnecting, SessionRole::Host, Page::RoomPane, QStringLiteral("正在重连"), QStringLiteral("关闭房间")},
            {SessionState::Error, SessionRole::Host, Page::ErrorPane, {}, {}},
            {SessionState::Ended, SessionRole::Host, Page::EndedPane, {}, {}},
        };
        Page page;
        page.resize(960, 700);
        page.show();
        for (const Row &row : rows) {
            Network::RoomInfo room = hostRoom();
            room.role = row.role;
            enter(page, row.state, ConnectStep::None, room);
            const bool leaveOk = shown(page, "multiplayerLeave") == !row.leave.isEmpty() &&
                                 (row.leave.isEmpty() || part(page, "multiplayerLeave")->text() == row.leave);
            check(page.currentPane() == row.pane && page.badgeText() == row.badge && leaveOk,
                  "联机：状态对应的页面、徽标和页头按钮",
                  QStringLiteral("状态 %1 → 页 %2 徽标「%3」").arg(int(row.state)).arg(page.currentPane()).arg(page.badgeText()));
        }
        int leaves = 0;
        QObject::connect(&page, &Page::leaveRequested, [&] { ++leaves; });
        enter(page, SessionState::HostActive, ConnectStep::HostReady, hostRoom());
        part(page, "multiplayerLeave")->click();
        check(leaves == 1, "联机：关闭房间发 leaveRequested");
    }

    // ---- 组件准备：下载、解压不能取消、失败重试 ----
    {
        Page page;
        page.resize(960, 700);
        page.show();
        page.setState(SessionState::CoreMissing);
        pump();
        check(shown(page, "multiplayerInstall") && shown(page, "multiplayerImport") && !shown(page, "multiplayerSetupBar"),
              "组件：没装时给下载和本地导入");
        int installs = 0, imports = 0, cancels = 0;
        QObject::connect(&page, &Page::installRequested, [&] { ++installs; });
        QObject::connect(&page, &Page::importRequested, [&] { ++imports; });
        QObject::connect(&page, &Page::cancelInstallRequested, [&] { ++cancels; });
        part(page, "multiplayerInstall")->click();
        part(page, "multiplayerImport")->click();
        page.setState(SessionState::CoreInstalling);
        page.setInstallProgress({Network::CoreInstallPhase::Downloading, 10 * 1024 * 1024, 31 * 1024 * 1024, 2 * 1024 * 1024});
        pump();
        const QString text = textOf(page, "multiplayerSetupText");
        check(shown(page, "multiplayerSetupBar") && text.contains(QStringLiteral("10.0 MB / 31.0 MB")) &&
                  text.contains(QStringLiteral("2.0 MB/s")) && !shown(page, "multiplayerInstall"),
              "组件：下载中显示已下载、总量和速度", text);
        part(page, "multiplayerCancelInstall")->click();
        page.setInstallProgress({Network::CoreInstallPhase::Extracting, 0, 0, -1});
        pump();
        check(!shown(page, "multiplayerCancelInstall"), "组件：解压阶段不给取消");
        check(installs == 1 && imports == 1 && cancels == 1, "组件：三个按钮各发各的命令");
        page.setState(SessionState::CoreMissing);
        page.setInstallProblem(QStringLiteral("下载未完成"));
        pump();
        check(shown(page, "multiplayerSetupProblem") && part(page, "multiplayerInstall")->text() == QStringLiteral("重试"),
              "组件：失败后写出原因，按钮改为重试");
    }

    // ---- 空闲：三种来源、默认值、加入、剪贴板提示 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        page.setDefaults(QStringLiteral("approval"), 5);
        page.setServers({{QStringLiteral("a"), QStringLiteral("甲服"), QStringLiteral("Paper 1.21.1"), 25565, false},
                         {QStringLiteral("b"), QStringLiteral("乙服"), QStringLiteral("Fabric 1.21.4"), 25570, true}});
        pump();
        Page::HostChoice created;
        QObject::connect(&page, &Page::createRequested, [&](const Page::HostChoice &c) { created = c; });
        QList<QPushButton *> sources = part<QWidget>(page, "multiplayerSources")->findChildren<QPushButton *>();
        part(page, "multiplayerCreate")->click();
        check(created.source == Page::Source::LanWorld && created.accessMode == QLatin1String("approval") && created.maxPlayers == 5,
              "建房：默认局域网世界，访问方式和人数取设置里的默认值");
        check(!shown(page, "multiplayerServerCombo") && !shown(page, "multiplayerPort") && !shown(page, "multiplayerRoomName"),
              "建房：服务端、端口两行按来源出现，房间选项默认收起");
        part(page, "multiplayerOptions")->click();
        pump();
        check(shown(page, "multiplayerRoomName") && shown(page, "multiplayerMaxPlayers"), "建房：房间选项可以展开");
        sources.at(1)->click();
        pump();
        part(page, "multiplayerCreate")->click();
        check(shown(page, "multiplayerServerCombo") && created.source == Page::Source::Server &&
                  created.serverId == QLatin1String("b") && created.port == 25570,
              "建房：本地服务端先选正在运行的那台，带上它的端口", created.serverId);
        check(!shown(page, "multiplayerOnlineModeNote"), "建房：服务端关着正版验证时不提示");
        page.setServers({{QStringLiteral("c"), QStringLiteral("丙服"), QStringLiteral("Paper 1.21.1"), 25565, false, true}});
        pump();
        check(textOf(page, "multiplayerOnlineModeNote") == QStringLiteral("该服务端已开启正版验证，仅微软账号可加入。") &&
                  shown(page, "multiplayerOnlineModeNote"),
              "建房：服务端开着正版验证时写明离线账号进不来");
        sources.at(0)->click();
        pump();
        check(!shown(page, "multiplayerOnlineModeNote"), "建房：换成别的来源后提示收起");
        sources.at(1)->click();
        page.setServers({});
        pump();
        check(!part(page, "multiplayerCreate")->isEnabled() && !shown(page, "multiplayerOnlineModeNote"),
              "建房：没有服务端时不能创建");
        sources.at(2)->click();
        part<QSpinBox>(page, "multiplayerPort")->setValue(30000);
        part(page, "multiplayerCreate")->click();
        check(created.source == Page::Source::Port && created.port == 30000 && created.serverId.isEmpty(), "建房：指定端口");

        auto *edit = part<QLineEdit>(page, "multiplayerInviteEdit");
        QString joined;
        QObject::connect(&page, &Page::joinRequested, [&](const QString &code) { joined = code; });
        check(!part(page, "multiplayerJoin")->isEnabled(), "加入：没填邀请码时按钮不可用");
        edit->setText(QStringLiteral(" u/abcd-efgh-jklm-npqr "));
        part(page, "multiplayerJoin")->click();
        check(joined == QStringLiteral("u/abcd-efgh-jklm-npqr"), "加入：发出输入的邀请码", joined);
        page.setJoinProblem(QStringLiteral("邀请码无效"));
        pump();
        check(shown(page, "multiplayerJoinProblem"), "加入：不合法就地提示");
        edit->setText(QStringLiteral("U/A"));
        pump();
        check(!shown(page, "multiplayerJoinProblem"), "加入：改动后提示收起");

        edit->clear();
        QString accepted, dismissed;
        QObject::connect(&page, &Page::clipboardAccepted, [&](const QString &c) { accepted = c; });
        QObject::connect(&page, &Page::clipboardDismissed, [&](const QString &c) { dismissed = c; });
        page.setClipboardOffer(QString::fromLatin1(kCode));
        pump();
        check(shown(page, "multiplayerClipboardOffer"), "剪贴板：有邀请码时露出提示行");
        part(page, "multiplayerClipboardFill")->click();
        pump();
        check(accepted == QLatin1String(kCode) && page.inviteInput() == QLatin1String(kCode) && joined != QLatin1String(kCode),
              "剪贴板：填入只写进输入框，不自动加入");
        page.setClipboardOffer(QString::fromLatin1(kCode));
        part<QAbstractButton>(page, "multiplayerClipboardDismiss")->click();
        check(dismissed == QLatin1String(kCode), "剪贴板：忽略发出被忽略的码");
        page.setProbe(Page::Probe::Failed);
        check(textOf(page, "multiplayerProbeText").contains(QStringLiteral("异常")) && part(page, "multiplayerProbe")->isEnabled(),
              "网络状态：检测失败时写明并可重测");
    }

    // ---- 联机页自己的实例：列表、选中项与换实例 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        QString chosen;
        QObject::connect(&page, &Page::instanceChosen, [&](const QString &id) { chosen = id; });
        const QList<Page::Instance> instances = {
            {QStringLiteral("a"), QStringLiteral("甲包"), QStringLiteral("Minecraft 1.21.4 · Fabric 0.16.9"), {}},
            {QStringLiteral("b"), QStringLiteral("乙包"), QStringLiteral("Minecraft 1.20.1"), {}}};
        page.setInstances(instances, QStringLiteral("b"));
        pump();
        auto *combo = part<QComboBox>(page, "multiplayerInstanceCombo");
        check(combo != nullptr && combo->count() == 2 && combo->currentData().toString() == QLatin1String("b") &&
                  textOf(page, "multiplayerCreateName") == QStringLiteral("乙包") && chosen.isEmpty(),
              "实例：下拉框列出实例并选中指定的那个，程序摆的不发信号");
        combo->setCurrentIndex(0);
        pump();
        check(chosen == QLatin1String("a"), "实例：在联机页换实例发出所选的那个", chosen);
        page.setInstances(instances, QStringLiteral("c"));
        pump();
        check(combo->currentIndex() == -1 && textOf(page, "multiplayerCreateName") == QStringLiteral("未选择实例") &&
                  !part(page, "multiplayerWaitLaunch")->isEnabled(),
              "实例：选中项不在列表里时按没选处理，不能启动");
        page.setInstances({}, QString());
        pump();
        check(combo->count() == 0 && !combo->isEnabled() && chosen == QLatin1String("a"),
              "实例：没有实例时下拉框不可用");
    }

    // ---- 房间里换实例：房主等世界与房客页各有一颗 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        int switches = 0;
        QObject::connect(&page, &Page::switchInstanceRequested, [&] { ++switches; });
        enter(page, SessionState::HostScanning, ConnectStep::HostWaitWorld, hostRoom());
        check(shown(page, "multiplayerWaitSwitch") && !shown(page, "multiplayerGuestSwitch"), "房主：等世界时可以换实例");
        part(page, "multiplayerWaitSwitch")->click();
        Network::RoomInfo guest;
        guest.role = SessionRole::Guest;
        enter(page, SessionState::GuestActive, ConnectStep::GuestFetchWorld, guest);
        check(shown(page, "multiplayerGuestSwitch") && !shown(page, "multiplayerWaitSwitch"), "房客：加入后可以换实例");
        part(page, "multiplayerGuestSwitch")->click();
        check(switches == 2, "房间：两颗切换实例都发命令", QString::number(switches));
    }

    // ---- 房主：等待世界、多个世界、遮盖邀请码、入房申请 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        Network::RoomInfo room = hostRoom();
        enter(page, SessionState::HostPreparing, ConnectStep::HostPrepareNetwork, room);
        check(!shown(page, "multiplayerInviteCode"), "房主：准备网络时邀请码还不能用，不显示");
        enter(page, SessionState::HostScanning, ConnectStep::HostWaitWorld, room);
        check(shown(page, "multiplayerInviteCode") && shown(page, "multiplayerWaitLaunch") && !shown(page, "multiplayerWorlds"),
              "房主：等待世界时有启动游戏和邀请码");
        page.setWorlds({{40001, QStringLiteral("世界一")}});
        pump();
        check(!shown(page, "multiplayerWorlds"), "房主：只有一个世界时不用选");
        page.setWorlds({{40001, QStringLiteral("世界一")}, {40002, QStringLiteral("世界二")}});
        pump();
        int chosen = 0;
        QObject::connect(&page, &Page::worldChosen, [&](quint16 port) { chosen = port; });
        const auto picks = page.findChildren<QPushButton *>(QStringLiteral("multiplayerPickWorld"));
        check(shown(page, "multiplayerWorlds") && picks.size() == 2, "房主：多个世界时逐个列出", QString::number(picks.size()));
        if (picks.size() == 2) picks.last()->click();
        check(chosen == 40002, "房主：选中的世界带端口发出", QString::number(chosen));

        room.worldName = QStringLiteral("世界二");
        room.gamePort = 40002;
        room.startedAt = QDateTime::currentDateTimeUtc().addSecs(-65);
        enter(page, SessionState::HostActive, ConnectStep::HostReady, room);
        check(textOf(page, "multiplayerInviteCode") == QLatin1String(kCode) && page.badgeText().contains(QStringLiteral("00:01:0")),
              "房主：运行中显示邀请码和时长", page.badgeText());
        part<QAbstractButton>(page, "multiplayerReveal")->click();
        const QString hidden = textOf(page, "multiplayerInviteCode");
        check(hidden.startsWith(QStringLiteral("U/")) && !hidden.contains(QStringLiteral("ABCD")), "房主：邀请码可以遮盖", hidden);

        QString answered;
        bool approved = false;
        QObject::connect(&page, &Page::joinRequestAnswered, [&](const QString &id, bool ok) { answered = id; approved = ok; });
        page.addJoinRequest({QStringLiteral("r1"), QString(), QDateTime::currentDateTimeUtc()});
        page.addJoinRequest({QStringLiteral("r2"), QStringLiteral("Alex"), QDateTime::currentDateTimeUtc()});
        pump();
        check(page.findChildren<QPushButton *>(QStringLiteral("multiplayerApprove")).size() == 2, "申请：每人一行");
        part(page, "multiplayerApprove")->click();
        check(answered == QLatin1String("r1") && approved, "申请：允许后带申请号发出", answered);
        page.removeJoinRequest(QStringLiteral("r2"));
        pump();
        check(!shown(page, "multiplayerApprove"), "申请：对方离开后提示收起");
    }

    {
        Page page;
        page.resize(960, 900);
        page.show();
        auto room = hostRoom();
        room.source = Network::HostSource::Server;
        room.hostReady = true;
        room.hostName = QStringLiteral("Steve");
        room.players = {0, 20, {}};
        enter(page, SessionState::HostActive, ConnectStep::HostReady, room);
        auto host = member("host", "Steve", LinkMode::Self);
        host.isHost = true;
        page.setMembers({host, member("guest", "Alex", LinkMode::Direct, 20)});
        pump();
        const auto list = [&] { return textOf(page, "multiplayerServerPlayers"); };
        check(shown(page, "multiplayerServerPlayers") && textOf(page, "multiplayerOnline") == "0 / 20" &&
                  !list().contains("Steve") && !list().contains("Alex") &&
                  page.findChildren<QAbstractButton *>("multiplayerMemberMenu").size() == 1 &&
                  part(page, "multiplayerMemberMenu")->isEnabled(),
              "服务端：空服显示零在线，房客的管理菜单仍可用");
        room.players = {3, 20, {"Alex", "Casey"}};
        page.setRoom(room);
        check(textOf(page, "multiplayerOnline") == "3 / 20" && list().contains("Casey") &&
                  list().contains(QStringLiteral("部分")) && !list().contains("Steve"),
              "服务端：使用实际人数，标明服务端只返回部分名单");
        room.players = {1, 20, {"Steve"}};
        room.role = SessionRole::Guest;
        enter(page, SessionState::GuestActive, ConnectStep::GuestFetchWorld, room);
        check(list() == "Steve" && !shown(page, "multiplayerMemberCount"),
              "服务端：房主确实进服时，房客只看到一名 Steve");
        room.players.names.clear();
        page.setRoom(room);
        check(list().contains(QStringLiteral("未公开")) && textOf(page, "multiplayerOnline") == "1 / 20",
              "服务端：隐藏名单时保留总人数");
        room.hostReady = false;
        page.setRoom(room);
        check(textOf(page, "multiplayerOnline") == QStringLiteral("—"), "服务端：失去响应后不保留旧人数");
        enter(page, SessionState::HostActive, ConnectStep::HostReady, hostRoom());
        check(!shown(page, "multiplayerServerPlayers") && textOf(page, "multiplayerOnline") == "2 / 8",
              "切回局域网世界后继续按房间成员计数");
    }

    // ---- 成员每 2 秒刷新：行沿用、焦点和操作按钮不丢 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        enter(page, SessionState::HostActive, ConnectStep::HostReady, hostRoom());
        Network::MemberInfo self = member(QStringLiteral("me"), QStringLiteral("Steve"), LinkMode::Self);
        self.isHost = true;
        page.setMembers({self, member(QStringLiteral("p1"), QStringLiteral("Alex"), LinkMode::Direct, 20),
                         member(QStringLiteral("p2"), QString(), LinkMode::Connecting)});
        pump();
        const auto menus = [&] { return page.findChildren<QAbstractButton *>(QStringLiteral("multiplayerMemberMenu")); };
        const auto menuOf = [&](const QString &name) {
            QPointer<QAbstractButton> found;
            for (QAbstractButton *b : menus())
                if (b->accessibleName().contains(name)) found = b;
            return found;
        };
        const QPointer<QAbstractButton> alex = menuOf(QStringLiteral("Alex"));
        check(menus().size() == 3 && alex != nullptr && menuOf(QStringLiteral("未知玩家")) != nullptr,
              "成员：每人一行，没有名字的显示「未知玩家」", QString::number(menus().size()));
        check(menuOf(QStringLiteral("Steve")) != nullptr && !menuOf(QStringLiteral("Steve"))->isEnabled(), "成员：自己没有踢出入口");
        page.activateWindow();
        if (alex) alex->setFocus(Qt::TabFocusReason);
        const bool focused = alex && page.focusWidget() == alex;
        page.setMembers({self, member(QStringLiteral("p1"), QStringLiteral("Alex"), LinkMode::Direct, 180)});
        pump();
        check(focused && alex && page.focusWidget() == alex && menus().size() == 2, "成员：刷新沿用同一行，键盘焦点还在",
              QString::number(menus().size()));
        QString kicked, banned;
        QObject::connect(&page, &Page::kickRequested, [&](const QString &id) { kicked = id; });
        QObject::connect(&page, &Page::banRequested, [&](const QString &id) { banned = id; });
        const auto pick = [&](const char *name) {
            if (alex) alex->click();
            pump();
            for (QWidget *w : QApplication::topLevelWidgets())
                if (auto *b = w->findChild<QPushButton *>(QString::fromLatin1(name)); b != nullptr && w->isVisible() && w->windowType() == Qt::Popup) {
                    // 菜单开着时刷新一次：菜单不能被关掉。
                    page.setMembers({self, member(QStringLiteral("p1"), QStringLiteral("Alex"), LinkMode::Direct, 21)});
                    pump();
                    if (w->isVisible()) b->click();
                    break;
                }
            pump();
        };
        pick("multiplayerKick");
        pick("multiplayerBan");
        check(kicked == QLatin1String("p1") && banned == QLatin1String("p1"), "成员：菜单在刷新中不关，踢出和拉黑带成员号",
              kicked + QLatin1Char('/') + banned);
        // 被踢的人换个地址重新进来：菜单操作的是新的那一位。
        banned.clear();
        page.setMembers({self});
        page.setMembers({self, member(QStringLiteral("p2"), QStringLiteral("Alex"), LinkMode::Direct, 20)});
        for (QAbstractButton *b : menus()) {
            if (!b->isVisible() || !b->isEnabled()) continue;
            b->click();
            break;
        }
        QApplication::processEvents();
        for (QWidget *w : QApplication::topLevelWidgets())
            if (auto *b = w->isVisible() && w->windowType() == Qt::Popup ? w->findChild<QPushButton *>(QStringLiteral("multiplayerBan")) : nullptr) {
                const QPointer<QWidget> menu = w;
                b->click();
                check(menu == nullptr || !menu->isVisible(), "成员：选完菜单立刻收起，不挡确认框");
                break;
            }
        check(banned == QLatin1String("p2"), "成员：重新进来的人用新的成员号", banned);
        pump();
        // 切走再回来，仍是当前状态。
        page.hide();
        page.show();
        pump();
        check(page.currentPane() == Page::RoomPane && menus().size() == 2, "切页回来仍是房间和成员");
    }

    // ---- 房客：四步、等批准、等世界、加入后 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        Network::RoomInfo room;
        room.role = SessionRole::Guest;
        enter(page, SessionState::GuestConnecting, ConnectStep::GuestConnectHost, room);
        check(textOf(page, "multiplayerGuestStep2") == QStringLiteral("已完成") &&
                  textOf(page, "multiplayerGuestStep3") == QStringLiteral("进行中") &&
                  textOf(page, "multiplayerGuestStep4") == QStringLiteral("等待中"),
              "房客：之前的步骤已完成，之后的在等待");
        room.awaitingApproval = true;
        page.setRoom(room);
        check(textOf(page, "multiplayerGuestStep3") == QStringLiteral("正在等待房主批准") &&
                  page.badgeText() == QStringLiteral("等待批准"),
              "房客：需要批准时写明在等房主", textOf(page, "multiplayerGuestStep3"));
        room.awaitingApproval = false;
        enter(page, SessionState::GuestConnecting, ConnectStep::GuestFetchWorld, room);
        check(textOf(page, "multiplayerGuestStep4") == QStringLiteral("正在等待房主打开世界") && page.currentPane() == Page::ConnectingPane,
              "房客：房主没打开世界时停在第四步，不算失败");
        room.localAddress = QStringLiteral("127.0.0.1:25565");
        enter(page, SessionState::GuestActive, ConnectStep::GuestFetchWorld, room);
        check(textOf(page, "multiplayerAddress") == room.localAddress && !shown(page, "multiplayerGuestMeta") &&
                  textOf(page, "multiplayerGuestTitle") == QStringLiteral("已加入房间") && !shown(page, "multiplayerVersionNotice"),
              "房客：房主信息为空时整项不显示", textOf(page, "multiplayerGuestTitle"));
        room.roomName = QStringLiteral("周末生存");
        room.game.mcVersion = QStringLiteral("1.21.4");
        page.setRoom(room);
        page.setVersionNotice(QStringLiteral("房主运行 Minecraft 1.21.4"));
        pump();
        check(textOf(page, "multiplayerGuestTitle") == room.roomName && shown(page, "multiplayerVersionNotice"),
              "房客：有房间名和版本提醒时显示");

        check(textOf(page, "multiplayerAddressText") == QStringLiteral("房主的世界未在运行，恢复后可继续进入"),
              "房客：房主关了世界、房间还在时写明", textOf(page, "multiplayerAddressText"));
        room.hostReady = true;
        page.setRoom(room);
        check(textOf(page, "multiplayerAddressText").contains(QStringLiteral("直接连接右侧地址")),
              "房客：广播失败时给出办法", textOf(page, "multiplayerAddressText"));
        room.lanAnnounced = true;
        page.setRoom(room);
        check(textOf(page, "multiplayerAddressText").contains(QStringLiteral("已出现在")) &&
                  shown(page, "multiplayerAddress") && shown(page, "multiplayerCopyAddress"),
              "房客：已进局域网列表，微软账号仍给直连地址", textOf(page, "multiplayerAddressText"));
        check(shown(page, "multiplayerAddressHint") &&
                  textOf(page, "multiplayerAddressHint").contains(QStringLiteral("直接连接")),
              "房客：地址下面写明在游戏里填哪个地址", textOf(page, "multiplayerAddressHint"));
        page.setOfflineAccount(true);
        pump();
        check(textOf(page, "multiplayerAddressText") == QStringLiteral("在游戏「多人游戏」的局域网列表中进入") &&
                  !shown(page, "multiplayerAddress") && !shown(page, "multiplayerCopyAddress"),
              "房客：离线账号只指向局域网列表，不给直连地址", textOf(page, "multiplayerAddressText"));
        check(!shown(page, "multiplayerAddressHint"), "房客：离线账号只走局域网列表时不提示填地址");
        room.lanAnnounced = false;
        page.setRoom(room);
        check(shown(page, "multiplayerAddress") && shown(page, "multiplayerCopyAddress"),
              "房客：没进局域网列表时离线账号也照常给地址");
        room.lanAnnounced = true;
        page.setRoom(room);
        page.setOfflineAccount(false);
        enter(page, SessionState::Reconnecting, ConnectStep::GuestFetchWorld, room);
        check(textOf(page, "multiplayerAddressText") == QStringLiteral("连接恢复后可继续使用"),
              "房客：重连期间不再写已出现在列表中", textOf(page, "multiplayerAddressText"));

        enter(page, SessionState::GuestActive, ConnectStep::GuestFetchWorld, room);
        Network::MemberInfo host = member(QStringLiteral("h"), QStringLiteral("Steve"), LinkMode::Direct, 31);
        host.isHost = true;
        const auto visibleTexts = [&page] {
            QStringList texts;
            for (const QLabel *l : page.findChildren<QLabel *>())
                if (l->isVisible()) texts << l->text();
            return texts;
        };
        page.setMembers({member(QStringLiteral("me"), QStringLiteral("Me"), LinkMode::Self), host,
                         member(QStringLiteral("o"), QStringLiteral("Alex"), LinkMode::Connecting, 77)});
        pump();
        const QStringList texts = visibleTexts();
        check(texts.contains(QStringLiteral("31 ms")) && !texts.contains(QStringLiteral("77 ms")) &&
                  !texts.contains(QStringLiteral("连接中")),
              "房客：其他房客不显示连接方式和延迟", texts.join(QLatin1Char('/')));
    }

    // ---- 报错与结束 ----
    {
        Page page;
        page.resize(960, 900);
        page.show();
        page.setRoom(hostRoom());
        bool allTexts = true;
        QStringList leaked;
        for (int code = 0; code <= int(MultiplayerErrorCode::Unknown); ++code) {
            Network::SessionError error;
            error.code = MultiplayerErrorCode(code);
            const auto [title, text] = Page::errorText(error);
            allTexts = allTexts && !title.isEmpty() && !text.isEmpty();
            for (const char *word : {"EasyTier", "NAT", "虚拟"})
                if ((title + text).contains(QString::fromUtf8(word))) leaked << title;
        }
        check(allTexts && leaked.isEmpty(), "报错：每个错误码都有原因和办法，不出现技术词", leaked.join(QLatin1Char('/')));
        Network::SessionError error;
        error.code = MultiplayerErrorCode::CoreStartFailed;
        error.message = QStringLiteral("无法绑定本机端口：<自动> & IPv4");
        page.setState(SessionState::Error);
        page.setError(error);
        int installs = 0, retries = 0;
        QObject::connect(&page, &Page::installRequested, [&] { ++installs; });
        QObject::connect(&page, &Page::retryRequested, [&] { ++retries; });
        part(page, "multiplayerRetry")->click();
        const QLabel *errorBody = part<QLabel>(page, "multiplayerErrorText");
        check(errorBody && errorBody->textFormat() == Qt::PlainText &&
                  errorBody->text().startsWith(error.message) &&
                  part(page, "multiplayerRetry")->text() == QStringLiteral("重新创建"),
              "报错：启动失败原因按原文显示，房主可以重新创建",
              textOf(page, "multiplayerErrorText"));
        error.message.clear();
        page.setError(error);
        check(textOf(page, "multiplayerErrorText") == Page::errorText(error).second,
              "报错：启动失败原因缺失时仅显示重试和日志入口指引");
        error.code = MultiplayerErrorCode::CoreChecksumMismatch;
        page.setError(error);
        part(page, "multiplayerRetry")->click();
        error.code = MultiplayerErrorCode::DirectConnectFailed;
        error.message = QStringLiteral("provider diagnostic");
        error.selfNat = QStringLiteral("Symmetric");
        error.hostNat = QStringLiteral("PortRestricted");
        page.setError(error);
        part(page, "multiplayerRetry")->click();
        check(installs == 1 && retries == 2, "报错：组件缺失或校验失败才重新安装，其余重试");
        const QString raw = textOf(page, "multiplayerErrorRaw");
        check(textOf(page, "multiplayerErrorText") == Page::errorText(error).second &&
                  raw.contains(error.message) &&
                  raw.contains(QStringLiteral("Symmetric")) && raw.contains(QStringLiteral("PortRestricted")) &&
                  !shown(page, "multiplayerErrorRaw"),
              "报错：直连失败的诊断和双方 NAT 留在默认折叠的技术详情", raw);

        page.setState(SessionState::Ended);
        page.setEnded(EndReason::HostClosedBySelf, true, 3725, 4);
        check(textOf(page, "multiplayerEndedTitle") == QStringLiteral("本地服务端已停止") &&
                  textOf(page, "multiplayerEndedText").contains(QStringLiteral("01:02:05")) &&
                  textOf(page, "multiplayerEndedText").contains(QStringLiteral("4 人")),
              "结束：服务端停止的原因、时长和最多人数", textOf(page, "multiplayerEndedText"));
        page.setEnded(EndReason::InviteReset, false, 3725, 4);
        check(textOf(page, "multiplayerEndedTitle") == QStringLiteral("邀请码已重置") &&
                  textOf(page, "multiplayerEndedText").startsWith(QStringLiteral("需凭新邀请码加入")) &&
                  textOf(page, "multiplayerEndedText").contains(QStringLiteral("01:02:05")) &&
                  textOf(page, "multiplayerEndedText").contains(QStringLiteral("4 人")),
              "结束：邀请码已重置的标题与说明，后面接时长和最多人数", textOf(page, "multiplayerEndedText"));
        page.setEnded(EndReason::Kicked, false, 0, 0);
        check(textOf(page, "multiplayerEndedTitle") == QStringLiteral("已被房主踢出") && !shown(page, "multiplayerEndedText"),
              "结束：没有时长和人数时整行不显示");
    }

    // ---- 导航轨状态点、设置子页 ----
    {
        TitleBarButton nav(TitleBarButton::Glyph::Text, Qt::gray, Qt::white);
        check(nav.navDot() == TitleBarButton::NavDot::None, "导航点：默认没有");
        nav.setNavDot(TitleBarButton::NavDot::Busy);
        check(nav.navDot() == TitleBarButton::NavDot::Busy, "导航点：可设");

        MultiplayerSettingsPage settings;
        Network::MultiplayerConfig config;
        config.defaultMaxPlayers = 6;
        config.defaultAccessMode = QStringLiteral("approval");
        settings.setConfig(config);
        check(settings.config().defaultMaxPlayers == 6 && settings.config().defaultAccessMode == QLatin1String("approval") &&
                  settings.config().discoveryNode == config.discoveryNode,
              "设置：填进去的和读出来的一致");
    }
    return 0;
}
