#pragma once
// 「联机」页样张（--multiplayer-shots）：各会话状态的演示数据直接从会话的信号推进来，不起引擎、不联网。
#include "DesktopDesignShots.hpp"
#include "InlineMessage.hpp"
#include "MultiplayerPage.hpp"
#include "MultiplayerSettingsPage.hpp"
#include "OverlayHost.hpp"
#include "SettingsPageParts.hpp"
#include "TitleBar.hpp"
#include "controllers/MultiplayerController.hpp"
#include "network/ScaffoldingCode.hpp"
#include "server/ServerRegistry.hpp"
#include "util/AppPaths.hpp"

#include <QAbstractButton>
#include <QLineEdit>
#include <QPainter>
#include <QPointer>
#include <QTimer>

namespace MultiplayerShots {

using Network::ConnectStep;
using Network::EndReason;
using Network::LinkMode;
using Network::MultiplayerErrorCode;
using Network::SessionRole;
using Network::SessionState;

struct Shot {
    QString file;
    QString theme;
    QSize size;
    std::function<void(MainWindow &)> setup;
};

inline MultiplayerController *controller(MainWindow &w) { return w.findChild<MultiplayerController *>(); }
inline MultiplayerPage *page(MainWindow &w) { return w.findChild<MultiplayerPage *>(); }

inline void click(MainWindow &w, const char *name) {
    if (auto *b = page(w)->findChild<QAbstractButton *>(QString::fromLatin1(name))) b->click();
}

inline QString inviteCode() {
    static const QString code = Network::ScaffoldingCode::generate();
    return code;
}

inline void enter(MainWindow &w, SessionState state, ConnectStep step, const Network::RoomInfo &room,
                  const QList<Network::MemberInfo> &members = {}) {
    auto *s = controller(w)->session();
    emit s->stateChanged(SessionState::Idle, state, 0);
    emit s->stepChanged(step);
    emit s->membersUpdated(members);
    emit s->roomInfoUpdated(room);
}

inline void idle(MainWindow &w) {
    enter(w, SessionState::Idle, ConnectStep::None, {});
    emit controller(w)->session()->networkProbeUpdated(true);
    page(w)->setClipboardOffer(QString());
    page(w)->findChild<QLineEdit *>(QStringLiteral("multiplayerInviteEdit"))->clear();
}

inline Network::RoomInfo hostRoom(bool active) {
    Network::RoomInfo r;
    r.role = SessionRole::Host;
    r.roomName = QStringLiteral("周末生存");
    r.inviteCode = inviteCode();
    r.accessMode = QStringLiteral("approval");
    r.maxPlayers = 8;
    r.game = {QStringLiteral("1.21.4"), QStringLiteral("Fabric"), QStringLiteral("0.16.9"), QStringLiteral("春日生存")};
    if (active) {
        r.worldName = QStringLiteral("春日生存 - 新世界");
        r.gamePort = 52341;
        r.hostReady = true;
        r.startedAt = QDateTime::currentDateTimeUtc().addSecs(-5052);
    }
    return r;
}

inline Network::MemberInfo member(const char *name, LinkMode link, qint64 ms, const char *nat, int ip, bool host = false) {
    Network::MemberInfo m;
    m.id = QString::number(ip);
    m.name = QString::fromUtf8(name);
    m.link = link;
    m.latencyMs = ms;
    m.natType = QString::fromLatin1(nat);
    m.virtualIp = QStringLiteral("10.144.0.%1").arg(ip);
    m.isSelf = link == LinkMode::Self;
    m.isHost = host;
    return m;
}

inline QList<Network::MemberInfo> hostMembers() {
    return {member("Wanderer", LinkMode::Self, -1, "PortRestricted", 1, true),
            member("Alex", LinkMode::Direct, 23, "FullCone", 2),
            member("Notch_CN", LinkMode::Direct, 186, "PortRestricted", 3), member("", LinkMode::Connecting, -1, "", 4)};
}

inline Network::RoomInfo guestRoom(bool active) {
    Network::RoomInfo r;
    r.role = SessionRole::Guest;
    r.inviteCode = inviteCode();
    if (active) {
        r.roomName = QStringLiteral("周末生存");
        r.worldName = QStringLiteral("机械动力生存");
        r.hostName = QStringLiteral("Steve");
        r.localAddress = QStringLiteral("127.0.0.1:25565");
        r.lanAnnounced = true;
        r.hostReady = true;
        r.startedAt = QDateTime::currentDateTimeUtc().addSecs(-754);
        r.game = {QStringLiteral("1.21.1"), QStringLiteral("NeoForge"), QStringLiteral("21.1.77"), QStringLiteral("空岛生存")};
    }
    return r;
}

inline QList<Network::MemberInfo> guestMembers() {
    return {member("Wanderer", LinkMode::Self, -1, "PortRestricted", 3), member("Steve", LinkMode::Direct, 31, "FullCone", 1, true),
            member("Alex", LinkMode::Connecting, -1, "PortRestricted", 2)};
}

inline void hostActive(MainWindow &w) {
    enter(w, SessionState::HostPreparing, ConnectStep::HostPrepareNetwork, hostRoom(false));  // 新开一间：遮盖状态归零
    enter(w, SessionState::HostActive, ConnectStep::HostReady, hostRoom(true), hostMembers());
    emit controller(w)->session()->joinRequestReceived(
        {QStringLiteral("r1"), QStringLiteral("Creeper_01"), QDateTime::currentDateTimeUtc()});
}
inline void guestActive(MainWindow &w) {
    enter(w, SessionState::GuestActive, ConnectStep::GuestFetchWorld, guestRoom(true), guestMembers());
}
inline void error(MainWindow &w) {
    enter(w, SessionState::Error, ConnectStep::GuestConnectHost, guestRoom(false));
    Network::SessionError e;
    e.code = MultiplayerErrorCode::DirectConnectFailed;
    e.stage = QStringLiteral("join");
    e.message = QStringLiteral("打洞超时，未能与房主建立直连。");
    e.rawDetail = QStringLiteral("udp_hole_punch: timeout after 30s");
    e.selfNat = QStringLiteral("Symmetric");
    e.hostNat = QStringLiteral("PortRestricted");
    emit controller(w)->session()->errorOccurred(e);
}
/// 会阻塞的（确认框、详情浮层）排到下一拍再开。
inline void later(MainWindow &w, std::function<void()> fn) { QTimer::singleShot(50, &w, std::move(fn)); }

inline QList<Shot> shots() {
    const QSize wide(1280, 800), narrow(960, 720);
    QList<Shot> list;
    const auto dark = [&](const char *name, std::function<void(MainWindow &)> setup) {
        list.append({QStringLiteral("multiplayer-%1-dark.png").arg(QLatin1String(name)), QStringLiteral("dark"), wide, std::move(setup)});
    };
    const auto all = [&](const char *name, const std::function<void(MainWindow &)> &setup) {
        dark(name, setup);
        for (const char *theme : {"emerald", "ocean"})
            list.append({QStringLiteral("multiplayer-%1-%2.png").arg(QLatin1String(name), QLatin1String(theme)),
                         QString::fromLatin1(theme), wide, setup});
        list.append({QStringLiteral("multiplayer-%1-dark-960.png").arg(QLatin1String(name)), QStringLiteral("dark"), narrow, setup});
    };
    // 组件
    dark("setup", [](MainWindow &w) { enter(w, SessionState::CoreMissing, ConnectStep::None, {}); });
    dark("setup-downloading", [](MainWindow &w) {
        enter(w, SessionState::CoreInstalling, ConnectStep::None, {});
        emit controller(w)->session()->coreInstallProgress(
            {Network::CoreInstallPhase::Downloading, 12 * 1024 * 1024, 31 * 1024 * 1024, 3 * 1024 * 1024});
    });
    dark("setup-extracting", [](MainWindow &w) {
        enter(w, SessionState::CoreInstalling, ConnectStep::None, {});
        emit controller(w)->session()->coreInstallProgress({Network::CoreInstallPhase::Extracting, 0, 0, -1});
    });
    dark("setup-failed", [](MainWindow &w) {
        enter(w, SessionState::CoreMissing, ConnectStep::None, {});
        page(w)->setInstallProblem(MultiplayerController::tr("下载未完成，检查网络后重试。"));
    });
    // 空闲
    all("idle", [](MainWindow &w) { idle(w); });
    dark("idle-clipboard", [](MainWindow &w) {
        idle(w);
        page(w)->setClipboardOffer(inviteCode());
    });
    dark("idle-server", [](MainWindow &w) {
        idle(w);
        page(w)->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().at(1)->click();
    });
    dark("idle-options", [](MainWindow &w) {
        idle(w);
        page(w)->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().at(2)->click();
        click(w, "multiplayerOptions");
    });
    dark("idle-invalid", [](MainWindow &w) {
        idle(w);
        page(w)->findChild<QLineEdit *>(QStringLiteral("multiplayerInviteEdit"))->setText(QStringLiteral("U/0000-0000-0000-0001"));
        emit controller(w)->session()->networkProbeUpdated(false);
    });
    // 房主
    dark("host-preparing", [](MainWindow &w) {
        enter(w, SessionState::HostPreparing, ConnectStep::HostPrepareNetwork, hostRoom(false), {hostMembers().first()});
    });
    dark("host-scanning", [](MainWindow &w) {
        enter(w, SessionState::HostScanning, ConnectStep::HostWaitWorld, hostRoom(false), {hostMembers().first()});
    });
    dark("host-worlds", [](MainWindow &w) {
        enter(w, SessionState::HostScanning, ConnectStep::HostWaitWorld, hostRoom(false), {hostMembers().first()});
        Network::LanWorld a, b;
        a.port = 52341;
        a.worldName = QStringLiteral("春日生存 - 新世界");
        b.port = 52877;
        b.worldName = QStringLiteral("红石实验室");
        emit controller(w)->session()->lanWorldsUpdated({a, b});
    });
    all("host-active", hostActive);
    dark("host-masked", [](MainWindow &w) {
        hostActive(w);
        click(w, "multiplayerReveal");
    });
    dark("host-menu", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { click(w, "multiplayerMore"); });
    });
    dark("host-member-menu", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] {
            const auto menus = page(w)->findChildren<QAbstractButton *>(QStringLiteral("multiplayerMemberMenu"));
            for (QAbstractButton *b : menus)
                if (b->accessibleName().contains(QStringLiteral("Alex"))) b->click();
        });
    });
    dark("host-server-stopped", [](MainWindow &w) {
        Network::RoomInfo r = hostRoom(true);
        r.source = Network::HostSource::Port;
        r.worldName.clear();
        r.gamePort = 25565;
        enter(w, SessionState::HostActive, ConnectStep::HostReady, r, hostMembers());
        page(w)->setSharedServer(QStringLiteral("生存服"));
        page(w)->setServerStopped(true);
    });
    dark("host-port-silent", [](MainWindow &w) {
        Network::RoomInfo r = hostRoom(true);
        r.source = Network::HostSource::Port;
        r.worldName.clear();
        r.gamePort = 25565;
        r.hostReady = false;
        enter(w, SessionState::HostActive, ConnectStep::HostReady, r, hostMembers());
        page(w)->setSharedServer(QString());
        page(w)->setServerStopped(false);
    });
    dark("source-dialog", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { emit page(w)->changeSourceRequested(); });
    });
    // 房客
    dark("guest-connecting", [](MainWindow &w) {
        enter(w, SessionState::GuestConnecting, ConnectStep::GuestConnectHost, guestRoom(false));
    });
    dark("guest-approval", [](MainWindow &w) {
        Network::RoomInfo r = guestRoom(false);
        r.awaitingApproval = true;
        enter(w, SessionState::GuestConnecting, ConnectStep::GuestConnectHost, r);
    });
    dark("guest-wait-world", [](MainWindow &w) {
        enter(w, SessionState::GuestConnecting, ConnectStep::GuestFetchWorld, guestRoom(false));
    });
    all("guest-active", guestActive);
    dark("guest-microsoft", [](MainWindow &w) {
        guestActive(w);
        page(w)->setOfflineAccount(false);
    });
    dark("guest-offline", [](MainWindow &w) {
        guestActive(w);
        page(w)->setOfflineAccount(true);
    });
    dark("guest-minimal", [](MainWindow &w) {
        Network::RoomInfo r = guestRoom(false);
        r.localAddress = QStringLiteral("127.0.0.1:25565");
        r.hostReady = true;
        r.startedAt = QDateTime::currentDateTimeUtc().addSecs(-12);
        auto members = guestMembers();
        members[1].name.clear();
        enter(w, SessionState::GuestActive, ConnectStep::GuestFetchWorld, r, members);
    });
    dark("guest-world-closed", [](MainWindow &w) {
        Network::RoomInfo r = guestRoom(true);
        r.hostReady = r.lanAnnounced = false;
        r.worldName.clear();
        enter(w, SessionState::GuestActive, ConnectStep::GuestFetchWorld, r, guestMembers());
    });
    dark("guest-network-detail", [](MainWindow &w) {
        guestActive(w);
        later(w, [&w] { controller(w)->openDetail(); });
    });
    dark("reconnecting", [](MainWindow &w) {
        auto members = guestMembers();
        for (auto &m : members)
            if (!m.isSelf) m.link = LinkMode::Disconnected;
        enter(w, SessionState::Reconnecting, ConnectStep::GuestFetchWorld, guestRoom(true), members);
        emit controller(w)->session()->reconnectProgress(2, 5, 4000, QString());
    });
    // 报错、结束
    all("error", error);
    dark("error-detail", [](MainWindow &w) {
        error(w);
        if (auto *section = page(w)->findChild<SettingsParts::ExpandSection *>(QStringLiteral("multiplayerErrorDetail")))
            section->setExpanded(true, false);
    });
    dark("ended-host-closed", [](MainWindow &w) {
        enter(w, SessionState::Ended, ConnectStep::None, guestRoom(true));
        emit controller(w)->session()->sessionEnded(EndReason::HostClosed, 5052, 4);
    });
    dark("ended-kicked", [](MainWindow &w) {
        enter(w, SessionState::Ended, ConnectStep::None, guestRoom(true));
        emit controller(w)->session()->sessionEnded(EndReason::Kicked, 754, 3);
    });
    // 浮层与确认框
    const auto detail = [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { controller(w)->openDetail(); });
    };
    dark("network-detail", detail);
    list.append({QStringLiteral("multiplayer-network-detail-dark-960.png"), QStringLiteral("dark"), narrow, detail});
    dark("close-dialog", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { emit page(w)->leaveRequested(); });
    });
    dark("reset-dialog", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { emit page(w)->resetInviteRequested(); });
    });
    dark("ban-dialog", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { emit page(w)->banRequested(QStringLiteral("2")); });
    });
    // 真实触发要有游戏进程在跑；这里按 MultiplayerController::leave() 的原文摆同一个确认框。
    dark("leave-dialog", [](MainWindow &w) {
        guestActive(w);
        later(w, [&w] {
            InlineMessage::ask(w.ui()->overlay(), MessageKind::Question, MultiplayerController::tr("离开房间"),
                               MultiplayerController::tr("游戏正在运行。离开后当前游戏将与房间断开连接。"),
                               {MultiplayerController::tr("离开房间"), MultiplayerController::tr("取消")}, 1, 0);
        });
    });
    dark("quit-dialog", [](MainWindow &w) {
        hostActive(w);
        later(w, [&w] { controller(w)->askQuit(); });
    });
    // 设置
    all("settings", [](MainWindow &w) {
        idle(w);
        controller(w)->openSettings();
    });
    dark("settings-advanced", [](MainWindow &w) {
        idle(w);
        controller(w)->openSettings();
        if (auto *s = w.findChild<MultiplayerSettingsPage *>()) s->expandAdvanced();
    });
    dark("settings-advanced-installed", [](MainWindow &w) {
        idle(w);
        controller(w)->openSettings();
        if (auto *s = w.findChild<MultiplayerSettingsPage *>()) {
            s->expandAdvanced();
            s->setCore(QStringLiteral("2.6.4"), true, false);
        }
    });
    // 展开的导航轨：状态点在「联机」右端。
    dark("rail-expanded", [](MainWindow &w) {
        w.ui()->titleBar()->setCollapsed(false);
        hostActive(w);
    });
    return list;
}

inline void seedServer() {
    const QString id = QStringLiteral("survival");
    ServerModel::Info info;
    info.name = QStringLiteral("生存服");
    info.flavor = ServerInstall::Flavor::Paper;
    info.flavorKnown = true;
    info.gameVersion = QStringLiteral("1.21.1");
    if (!ServerRegistry::createServer(id, info, nullptr)) return;
    QFile file(QDir(AppPaths::serverDir(id)).filePath(QStringLiteral("server.properties")));
    if (file.open(QIODevice::WriteOnly)) file.write("server-port=25565\n");
}

inline void run(QApplication &app, MainWindow &window, const QString &root) {
    static const QList<Shot> list = [] {
        QList<Shot> all = shots();
        // 整套换主题、换尺寸重拍：WTFML_SHOT_THEME=emerald、WTFML_SHOT_SIZE=960x720。只取每个状态的基准那张。
        const QString theme = qEnvironmentVariable("WTFML_SHOT_THEME", QStringLiteral("dark"));
        const QStringList wxh = qEnvironmentVariable("WTFML_SHOT_SIZE").split(QLatin1Char('x'));
        if (qEnvironmentVariableIsSet("WTFML_SHOT_THEME") || wxh.size() == 2) {
            all.removeIf([](const Shot &shot) { return !shot.file.endsWith(QLatin1String("-dark.png")); });
            for (Shot &shot : all) {
                shot.theme = theme;
                if (wxh.size() == 2) shot.size = QSize(wxh.at(0).toInt(), wxh.at(1).toInt());
                shot.file.replace(QLatin1String("-dark.png"),
                                  QStringLiteral("-%1-%2.png").arg(theme).arg(shot.size.width()));
            }
        }
        const QString filter = qEnvironmentVariable("WTFML_SHOT_FILTER");
        if (!filter.isEmpty()) all.removeIf([&](const Shot &shot) { return !shot.file.contains(filter); });
        return all;
    }();
    static int index = 0;
    static QJsonArray report;
    static std::function<void()> step;
    seedServer();
    controller(window)->setClipboardReader([] { return QString(); });
    step = [&app, &window, root]() {
        if (index >= list.size()) {
            QFile out(root + QStringLiteral("/design-shots.json"));
            const bool ok = out.open(QIODevice::WriteOnly) &&
                            out.write(QJsonDocument(QJsonObject{{"devicePixelRatio", window.devicePixelRatioF()},
                                                                {"shots", report}}).toJson()) > 0;
            app.exit(ok ? 0 : 1);
            return;
        }
        const Shot shot = list.at(index++);
        Theme::setSpec(Theme::presetSpec(shot.theme));
        Theme::apply(app);
        window.showNormal();
        window.resize(shot.size);
        window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        shot.setup(window);
        QTimer::singleShot(300, &window, [&window, size = shot.size]() { window.resize(size); });
        QTimer::singleShot(1000, &window, [&window, root, shot]() {
            QPixmap image = window.grab();
            for (QWidget *top : QApplication::topLevelWidgets()) {
                if (!top->isVisible() || !top->objectName().startsWith(QLatin1String("multiplayerM"))) continue;
                QPainter painter(&image);
                painter.drawPixmap(window.mapFromGlobal(top->mapToGlobal(QPoint(0, 0))), top->grab());
                painter.end();
                top->close();
            }
            const bool saved = !image.isNull() && image.save(root + QLatin1Char('/') + shot.file);
            report.append(QJsonObject{{"file", shot.file}, {"saved", saved}});
            window.ui()->overlay()->evict();
            QTimer::singleShot(200, &window, [&window]() {
                window.ui()->overlay()->evict();
                // 折叠项还原，下一张从头摆。
                if (auto *options = page(window)->findChild<QAbstractButton *>(QStringLiteral("multiplayerOptions"));
                    options != nullptr && options->text() == MultiplayerPage::tr("收起"))
                    options->click();
                page(window)->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().first()->click();
                page(window)->setInstallProblem(QString());
                QTimer::singleShot(150, &window, step);
            });
        });
    };
    QTimer::singleShot(1200, &window, step);
}

}  // namespace MultiplayerShots
