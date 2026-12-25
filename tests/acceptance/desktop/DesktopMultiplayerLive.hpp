#pragma once
// 联机双端实测（--multiplayer-live host|guest --peer-dir <目录>）：两个进程各开一个主窗口，用真会话、真引擎，
// 从页面上点按钮走完整流程。要联网、要下载组件，只手动跑，跑法见 docs/dev/TESTING.md。
#include "DesktopMultiplayerShots.hpp"

#include <QClipboard>
#include <QElapsedTimer>
#include <QListWidget>
#include <QProcess>
#include <QSaveFile>
#include <QSpinBox>
#include <QTcpServer>
#include <QTcpSocket>

namespace MultiplayerLive {

using namespace MultiplayerShots;

class Live {
public:
    Live(MainWindow &window, const QString &root, const QString &peerDir, bool host)
        : w(window), m_root(root), m_peerDir(peerDir), m_role(host ? QStringLiteral("host") : QStringLiteral("guest")) {
        m_log.setFileName(root + QStringLiteral("/live.log"));
        if (!m_log.open(QIODevice::WriteOnly)) qFatal("cannot write live.log");
        m_clock.start();
        auto *s = session();
        QObject::connect(s, &Session::stateChanged, &w, [this](SessionState a, SessionState b, qint64) {
            log(QStringLiteral("state %1 -> %2").arg(Machine::stateKey(a), Machine::stateKey(b)));
        });
        QObject::connect(s, &Session::stepChanged, &w, [this](ConnectStep step) { log(QStringLiteral("step %1").arg(int(step))); });
        QObject::connect(s, &Session::membersUpdated, &w, [this](const QList<Network::MemberInfo> &members) {
            QStringList rows;
            for (const auto &m : members) rows << QStringLiteral("%1(%2,%3)").arg(m.name, m.virtualIp).arg(int(m.link));
            const QString line = QStringLiteral("members ") + rows.join(QLatin1Char(' '));
            if (std::exchange(m_lastMembers, line) != line) log(line);
        });
        QObject::connect(s, &Session::roomInfoUpdated, &w, [this](const Network::RoomInfo &r) {
            log(QStringLiteral("room ready=%1 lan=%2 approval=%3 port=%4 address=%5 world=%6")
                    .arg(r.hostReady).arg(r.lanAnnounced).arg(r.awaitingApproval).arg(r.gamePort).arg(r.localAddress, r.worldName));
        });
        QObject::connect(s, &Session::reconnectProgress, &w, [this](int n, int max, int ms, const QString &why) {
            log(QStringLiteral("reconnect %1/%2 in %3 ms: %4").arg(n).arg(max).arg(ms).arg(why));
        });
        QObject::connect(s, &Session::errorOccurred, &w, [this](const Network::SessionError &e) {
            log(QStringLiteral("error %1: %2").arg(Machine::errorKey(e.code), e.message));
        });
        QObject::connect(ui(), &MultiplayerPage::kickRequested, &w, [this](const QString &id) { log(QStringLiteral("page kick ") + id); });
        QObject::connect(ui(), &MultiplayerPage::banRequested, &w, [this](const QString &id) { log(QStringLiteral("page ban ") + id); });
    }

    // ---- 记录 ----
    void log(const QString &line) {
        m_log.write(QStringLiteral("%1 %2 %3\n").arg(m_clock.elapsed() / 1000.0, 8, 'f', 1).arg(m_role, line).toUtf8());
        m_log.flush();
    }
    bool check(bool ok, const QString &what, const QString &detail = QString()) {
        if (!ok) ++failures;
        log((ok ? QStringLiteral("PASS ") : QStringLiteral("FAIL ")) + what + (detail.isEmpty() ? QString() : QStringLiteral("  ") + detail));
        return ok;
    }
    template <typename Pred>
    bool waitFor(Pred pred, int seconds, const QString &what) {
        QElapsedTimer t;
        t.start();
        while (!pred() && t.elapsed() < seconds * 1000) idle(20);
        return check(pred(), what, QStringLiteral("%1 s").arg(t.elapsed() / 1000.0, 0, 'f', 1));
    }
    static void idle(int ms) {
        QEventLoop loop;
        QTimer::singleShot(ms, &loop, &QEventLoop::quit);
        loop.exec();
    }
    void shot(const QString &name) {
        idle(400);
        grab(name);
    }

    // ---- 和另一个进程对步子：一件事一个文件 ----
    void tell(const QString &name, const QString &text = QStringLiteral("ok")) {
        QSaveFile file(m_peerDir + QLatin1Char('/') + name);
        if (!file.open(QIODevice::WriteOnly) || file.write(text.toUtf8()) < 0 || !file.commit()) check(false, QStringLiteral("写 ") + name);
    }
    bool heard(const QString &name) const { return QFileInfo::exists(m_peerDir + QLatin1Char('/') + name); }
    QString hear(const QString &name, int seconds = 120) {
        const QString path = m_peerDir + QLatin1Char('/') + name;
        waitFor([&] { return heard(name); }, seconds, QStringLiteral("对方：") + name);
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
    }

    // ---- 界面 ----
    using Session = Network::MultiplayerSessionController;
    using Machine = Network::SessionStateMachine;
    Session *session() const { return controller(w)->session(); }
    SessionState state() const { return session()->state(); }
    MultiplayerPage *ui() const { return page(w); }
    template <typename T = QWidget>
    T *visible(const QString &name) const {
        for (T *item : ui()->findChildren<T *>(name))
            if (item->isVisible()) return item;
        return nullptr;
    }
    QString text(const char *name) const {
        const auto *l = visible<QLabel>(QString::fromLatin1(name));
        return l == nullptr ? QString() : l->text();
    }
    void press(const char *name) {
        auto *b = visible<QAbstractButton>(QString::fromLatin1(name));
        if (check(b != nullptr && b->isEnabled(), QStringLiteral("点 ") + QString::fromLatin1(name))) b->click();
    }
    /// 弹出菜单里的一项。
    void pressMenu(const char *name) {
        for (QWidget *top : QApplication::topLevelWidgets()) {
            // 只看弹出层：菜单是页面的子控件，从主窗口往下找会碰到上一张还没销毁的菜单。
            auto *row = top->isVisible() && top->windowType() == Qt::Popup ? top->findChild<QAbstractButton *>(QString::fromLatin1(name)) : nullptr;
            if (row == nullptr) continue;
            row->click();
            check(true, QStringLiteral("菜单 ") + QString::fromLatin1(name));
            return;
        }
        check(false, QStringLiteral("菜单 ") + QString::fromLatin1(name));
    }
    /// 接下来那个会挡住流程的对话框：填好、截图、按下写着 @p button 的那颗。要在触发它之前调用。
    void answerNext(const QString &button, const QString &shotName = QString(), int row = -1, const QString &input = QString()) {
        auto *timer = new QTimer(&w);
        timer->setInterval(300);
        QObject::connect(timer, &QTimer::timeout, &w, [=, this] {
            for (auto *box : w.findChildren<InlineMessageBox *>()) {
                if (!box->isVisible()) continue;
                if (auto *list = box->findChild<QListWidget *>(InlineMessageBox::listName()); list != nullptr && row >= 0) list->setCurrentRow(row);
                if (auto *edit = box->findChild<QLineEdit *>(InlineMessageBox::lineEditName()); edit != nullptr && !input.isEmpty()) edit->setText(input);
                if (!shotName.isEmpty()) grab(shotName);
                for (auto *b : box->findChildren<QPushButton *>()) {
                    if (b->text() != button) continue;
                    timer->stop();
                    timer->deleteLater();
                    check(true, QStringLiteral("对话框按「%1」").arg(button));
                    b->click();
                    return;
                }
            }
        });
        timer->start();
    }
    void memberMenu(const QString &name, const char *item) {
        for (auto *b : ui()->findChildren<QAbstractButton *>(QStringLiteral("multiplayerMemberMenu"))) {
            if (!b->isVisible() || !b->isEnabled() || !b->accessibleName().contains(name)) continue;
            b->click();
            idle(200);
            pressMenu(item);
            return;
        }
        check(false, QStringLiteral("成员菜单：") + name);
    }
    /// 像游戏那样连页面上显示的地址，看回显。
    bool play() const {
        const QString address = text("multiplayerAddress");
        QTcpSocket game;
        game.connectToHost(QHostAddress(address.section(QLatin1Char(':'), 0, 0)), address.section(QLatin1Char(':'), 1).toUShort());
        game.write("hello wtfml");
        QByteArray got;
        QElapsedTimer t;
        t.start();
        while (got.size() < 11 && t.elapsed() < 5000) {
            idle(20);
            got += game.readAll();
        }
        return got == "hello wtfml";
    }
    void killEngine() {
        const QString script = QStringLiteral("Get-CimInstance Win32_Process -Filter \"ParentProcessId=%1 AND Name='easytier-core.exe'\" | "
                                              "ForEach-Object { Stop-Process -Id $_.ProcessId -Force; $_.ProcessId }").arg(QCoreApplication::applicationPid());
        QProcess shell;
        shell.start(QStringLiteral("powershell"), {QStringLiteral("-NoProfile"), QStringLiteral("-Command"), script});
        QEventLoop loop;
        QObject::connect(&shell, &QProcess::finished, &loop, &QEventLoop::quit);
        loop.exec();
        const QString killed = QString::fromLatin1(shell.readAllStandardOutput()).trimmed();
        check(!killed.isEmpty(), QStringLiteral("结束自己的引擎"), killed);
    }
    void installCore() {
        waitFor([&] { return state() == SessionState::CoreMissing; }, 5, QStringLiteral("未装组件"));
        shot(QStringLiteral("a1-setup"));
        press("multiplayerInstall");
        waitFor([&] { return visible(QStringLiteral("multiplayerSetupBar")) != nullptr && text("multiplayerSetupText").contains(QLatin1Char('/')); }, 60,
                QStringLiteral("下载进度"));
        shot(QStringLiteral("a2-downloading"));
        waitFor([&] { return state() == SessionState::Idle || state() == SessionState::CoreMissing; }, 300, QStringLiteral("安装结束"));
        check(state() == SessionState::Idle, QStringLiteral("装好后进空闲页"), text("multiplayerSetupProblem"));
        waitFor([&] { return text("multiplayerProbeText") == MultiplayerPage::tr("网络正常"); }, 10, QStringLiteral("网络检测"));
        shot(QStringLiteral("a3-idle"));
    }

    MainWindow &w;
    int failures = 0;

private:
    void grab(const QString &name) {
        const QString path = QStringLiteral("%1/%2-%3.png").arg(m_root, name, m_role);
        check(w.grab().save(path), QStringLiteral("截图 ") + name);
    }
    QString m_root;
    QString m_peerDir;
    QString m_role;
    QString m_lastMembers;
    QFile m_log;
    QElapsedTimer m_clock;
};

/// 充当游戏的本机回显服务。
inline void serve(QTcpServer &server) {
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&server] {
        while (QTcpSocket *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] { socket->write(socket->readAll()); });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    });
}

inline void createRoom(Live &t, quint16 port, bool approval) {
    t.ui()->findChild<QWidget *>(QStringLiteral("multiplayerSources"))->findChildren<QPushButton *>().at(2)->click();
    t.ui()->findChild<QSpinBox *>(QStringLiteral("multiplayerPort"))->setValue(port);
    if (t.visible(QStringLiteral("multiplayerRoomName")) == nullptr) t.press("multiplayerOptions");
    Live::idle(300);
    t.ui()->findChild<QLineEdit *>(QStringLiteral("multiplayerRoomName"))->setText(QStringLiteral("周末生存"));
    for (auto *b : t.ui()->findChildren<QPushButton *>())
        if (b->isVisible() && b->text() == (approval ? MultiplayerPage::tr("需房主批准") : MultiplayerPage::tr("凭邀请码"))) b->click();
    t.shot(QStringLiteral("b0-create"));
    t.press("multiplayerCreate");
    t.waitFor([&] { return t.state() == SessionState::HostActive; }, 60, QStringLiteral("房间运行中"));
}

/// 从剪贴板提示行填入邀请码并加入。
inline void paste(Live &t, const QString &code) {
    QApplication::clipboard()->setText(code);
    QTabWidget *tabs = t.w.ui()->getTabWidget();
    tabs->setCurrentIndex(0);
    tabs->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
    Live::idle(600);
    if (t.visible(QStringLiteral("multiplayerClipboardFill")) != nullptr) t.press("multiplayerClipboardFill");
    else t.ui()->findChild<QLineEdit *>(QStringLiteral("multiplayerInviteEdit"))->setText(code);  // 用过的码不再提示，手动输入
    Live::idle(200);
}

inline void hostScript(Live &t) {
    QTcpServer game;
    serve(game);
    game.listen(QHostAddress::LocalHost, 0);
    const quint16 port = game.serverPort();
    const auto guests = [&] { return t.session()->members().size() - 1; };
    const auto approve = [&] {
        t.waitFor([&] { return t.visible(QStringLiteral("multiplayerApprove")) != nullptr; }, 90, QStringLiteral("出现入房申请"));
    };
    t.installCore();

    // b. 需房主批准
    createRoom(t, port, true);
    t.press("multiplayerCopyInvite");
    t.tell(QStringLiteral("code"), QApplication::clipboard()->text());
    approve();
    t.shot(QStringLiteral("b1-request"));
    t.hear(QStringLiteral("saw-pending"));
    t.press("multiplayerApprove");
    t.waitFor([&] { return guests() == 1; }, 30, QStringLiteral("房客进房"));
    t.hear(QStringLiteral("active"));
    t.shot(QStringLiteral("b2-active"));

    // d. 停服务、恢复、换来源
    game.close();
    t.waitFor([&] { return !t.session()->roomInfo().hostReady; }, 30, QStringLiteral("发现端口上没有服务"));
    t.shot(QStringLiteral("d1-silent"));
    t.hear(QStringLiteral("saw-silent"));
    game.listen(QHostAddress::LocalHost, port);
    t.hear(QStringLiteral("saw-back"));
    t.answerNext(QStringLiteral("确定"), QStringLiteral("d2-source"), 0);
    t.press("multiplayerMore");
    Live::idle(300);
    t.pressMenu("multiplayerMenuSource");
    t.waitFor([&] { return t.state() == SessionState::HostScanning; }, 10, QStringLiteral("回到等待世界"));
    t.shot(QStringLiteral("d3-waiting"));
    t.check(guests() == 1, QStringLiteral("换来源后房客仍在"));
    t.hear(QStringLiteral("saw-closed"));
    t.answerNext(QStringLiteral("确定"), QString(), -1, QString::number(port));
    t.press("multiplayerManualPort");
    t.waitFor([&] { return t.state() == SessionState::HostActive; }, 10, QStringLiteral("重新共享端口"));
    t.hear(QStringLiteral("saw-reopened"));

    // e. 引擎被杀。房客 12 秒没有应答才算断线，一起来就再杀，直到房客也进重连。
    t.killEngine();
    t.waitFor([&] { return t.state() == SessionState::Reconnecting; }, 20, QStringLiteral("房主进入重连"));
    t.shot(QStringLiteral("e1-reconnecting"));
    QElapsedTimer down;
    for (down.start(); !t.heard(QStringLiteral("saw-lost")) && down.elapsed() < 60000; Live::idle(100))
        if (t.state() == SessionState::HostActive) t.killEngine();
    t.waitFor([&] { return t.state() == SessionState::HostActive; }, 90, QStringLiteral("房主恢复"));
    t.hear(QStringLiteral("recovered"), 180);
    t.waitFor([&] { return guests() == 1; }, 30, QStringLiteral("恢复后房客仍在，没有重新申请"));
    t.shot(QStringLiteral("e2-recovered"));

    // c. 踢出、再进、拉黑
    const QString guest = t.session()->members().value(1).name;
    t.memberMenu(guest, "multiplayerKick");
    t.waitFor([&] { return guests() == 0; }, 20, QStringLiteral("踢出后成员移除"));
    approve();
    t.press("multiplayerApprove");
    t.waitFor([&] { return guests() == 1; }, 30, QStringLiteral("再次进房"));
    t.hear(QStringLiteral("active-again"));
    t.answerNext(MultiplayerController::tr("拉黑"), QStringLiteral("c1-ban"));
    t.memberMenu(guest, "multiplayerBan");
    t.waitFor([&] { return guests() == 0; }, 20, QStringLiteral("拉黑后成员移除"));
    t.hear(QStringLiteral("banned"), 180);

    // f. 重置邀请码、关闭房间
    t.press("multiplayerLeave");
    t.waitFor([&] { return t.state() == SessionState::Ended; }, 10, QStringLiteral("没有其他人时直接关房"));
    t.press("multiplayerEndedBack");
    createRoom(t, port, false);
    const QString first = t.session()->roomInfo().inviteCode;
    t.tell(QStringLiteral("code2"), first);
    t.waitFor([&] { return guests() == 1; }, 90, QStringLiteral("凭邀请码直接进房"));
    t.hear(QStringLiteral("active2"));
    t.answerNext(MultiplayerController::tr("重置"), QStringLiteral("f1-reset"));
    t.press("multiplayerMore");
    Live::idle(300);
    t.pressMenu("multiplayerMenuReset");
    t.waitFor([&] { return t.session()->roomInfo().inviteCode != first && t.state() == SessionState::HostActive && guests() == 0; }, 60,
              QStringLiteral("换了新邀请码，成员清空"));
    t.shot(QStringLiteral("f2-new-code"));
    t.tell(QStringLiteral("code3"), t.session()->roomInfo().inviteCode);
    t.waitFor([&] { return guests() == 1; }, 120, QStringLiteral("凭新邀请码进房"));
    t.hear(QStringLiteral("active3"));
    t.answerNext(MultiplayerController::tr("关闭房间"), QStringLiteral("f3-close"));
    t.press("multiplayerLeave");
    t.waitFor([&] { return t.state() == SessionState::Ended; }, 10, QStringLiteral("房主关房"));
    t.shot(QStringLiteral("f4-ended"));
    t.tell(QStringLiteral("host-done"));
    t.hear(QStringLiteral("guest-done"), 180);
}

inline void guestScript(Live &t) {
    const auto active = [&](const QString &what) {
        return t.waitFor([&] { return t.state() == SessionState::GuestActive; }, 90, what);
    };
    const auto address = [&] { return t.text("multiplayerAddressText"); };
    const auto says = [&](const QString &words, int seconds, const QString &what) {
        t.waitFor([&] { return address().contains(words); }, seconds, what);
    };
    t.installCore();
    const QString code = t.hear(QStringLiteral("code"), 400);
    paste(t, code);
    t.shot(QStringLiteral("b0-paste"));
    t.press("multiplayerJoin");
    t.waitFor([&] { return t.session()->roomInfo().awaitingApproval; }, 90, QStringLiteral("等房主批准"));
    t.check(t.text("multiplayerGuestStep3") == MultiplayerPage::tr("正在等待房主批准"), QStringLiteral("第三步写明在等批准"));
    t.shot(QStringLiteral("b1-pending"));
    t.tell(QStringLiteral("saw-pending"));
    active(QStringLiteral("已加入"));
    says(QStringLiteral("已出现在"), 5, QStringLiteral("进了局域网列表"));
    const QString local = t.text("multiplayerAddress");
    t.check(t.play(), QStringLiteral("经页面上的地址连通回显服务"), local);
    t.shot(QStringLiteral("b2-active"));
    t.tell(QStringLiteral("active"));

    says(QStringLiteral("房主的世界未在运行"), 40, QStringLiteral("服务停了，房客页写明"));
    t.check(t.state() == SessionState::GuestActive, QStringLiteral("房客留在房间"));
    t.shot(QStringLiteral("d1-silent"));
    t.tell(QStringLiteral("saw-silent"));
    says(QStringLiteral("已出现在"), 20, QStringLiteral("服务恢复"));
    t.check(t.play(), QStringLiteral("恢复后仍能连通"), t.text("multiplayerAddress"));
    t.tell(QStringLiteral("saw-back"));
    says(QStringLiteral("房主的世界未在运行"), 20, QStringLiteral("房主换来源，房客页写明"));
    t.shot(QStringLiteral("d3-waiting"));
    t.tell(QStringLiteral("saw-closed"));
    says(QStringLiteral("已出现在"), 20, QStringLiteral("房主重新共享"));
    t.check(t.play() && t.text("multiplayerAddress") == local, QStringLiteral("地址不变，仍能连通"), t.text("multiplayerAddress"));
    t.tell(QStringLiteral("saw-reopened"));

    t.waitFor([&] { return t.state() == SessionState::Reconnecting; }, 60, QStringLiteral("房客进入重连"));
    t.check(address() == MultiplayerPage::tr("连接恢复后可继续使用"), QStringLiteral("重连时的地址说明"), address());
    t.shot(QStringLiteral("e1-reconnecting"));
    t.tell(QStringLiteral("saw-lost"));
    t.waitFor([&] { return t.state() == SessionState::GuestActive; }, 180, QStringLiteral("房客恢复"));
    says(QStringLiteral("已出现在"), 10, QStringLiteral("恢复后重新进列表"));
    t.check(t.play() && t.text("multiplayerAddress") == local, QStringLiteral("恢复后地址不变，仍能连通"), t.text("multiplayerAddress"));
    t.shot(QStringLiteral("e2-recovered"));
    t.tell(QStringLiteral("recovered"));

    const auto ended = [&](const QString &title, const QString &shot, const QString &notes = QString()) {
        t.waitFor([&] { return t.state() == SessionState::Ended; }, 60, QStringLiteral("会话结束"));
        t.check(t.text("multiplayerEndedTitle") == title, QStringLiteral("结束原因"), t.text("multiplayerEndedTitle"));
        if (!notes.isEmpty()) {
            t.check(t.text("multiplayerEndedText").contains(notes), QStringLiteral("结束说明"),
                    t.text("multiplayerEndedText"));
        }
        t.shot(shot);
        t.press("multiplayerEndedBack");
        Live::idle(300);
    };
    ended(MultiplayerPage::tr("已被房主踢出"), QStringLiteral("c0-kicked"));
    paste(t, code);
    t.press("multiplayerJoin");
    active(QStringLiteral("批准后再次进房"));
    t.tell(QStringLiteral("active-again"));
    ended(MultiplayerPage::tr("已被房主拉黑"), QStringLiteral("c1-banned"));
    paste(t, code);
    t.press("multiplayerJoin");
    t.waitFor([&] { return t.state() == SessionState::Error; }, 90, QStringLiteral("拉黑后再加入：报错"));
    t.check(t.text("multiplayerErrorTitle") == MultiplayerPage::tr("已被房主拉黑"), QStringLiteral("报错原因"), t.text("multiplayerErrorTitle"));
    t.shot(QStringLiteral("c2-join-banned"));
    t.press("multiplayerErrorBack");
    t.tell(QStringLiteral("banned"));

    paste(t, t.hear(QStringLiteral("code2"), 180));
    t.press("multiplayerJoin");
    active(QStringLiteral("加入第二个房间"));
    t.tell(QStringLiteral("active2"));
    ended(MultiplayerPage::tr("邀请码已重置"), QStringLiteral("f2-reset"), MultiplayerPage::tr("需凭新邀请码加入"));
    paste(t, t.hear(QStringLiteral("code3"), 120));
    t.press("multiplayerJoin");
    active(QStringLiteral("凭新邀请码加入"));
    t.check(t.play(), QStringLiteral("新房间连通"));
    t.tell(QStringLiteral("active3"));
    ended(MultiplayerPage::tr("房主已关闭房间"), QStringLiteral("f4-ended"));

    // g. 格式合法、没有这个房间
    t.hear(QStringLiteral("host-done"));
    paste(t, Network::ScaffoldingCode::generate());
    t.press("multiplayerJoin");
    t.waitFor([&] { return t.state() == SessionState::Error; }, 60, QStringLiteral("找不到房主：报错"));
    t.check(t.text("multiplayerErrorTitle") == MultiplayerPage::tr("未找到房主"), QStringLiteral("报错原因"), t.text("multiplayerErrorTitle"));
    t.shot(QStringLiteral("g1-not-found"));
    t.tell(QStringLiteral("guest-done"));
}

inline void run(QApplication &app, MainWindow &window, const QString &root, const QString &role, const QString &peerDir) {
    window.resize(1280, 800);
    QTimer::singleShot(1200, &window, [&app, &window, root, role, peerDir] {
        const bool host = role == QLatin1String("host");
        window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        Live live(window, root, peerDir, host);
        if (host) hostScript(live);
        else guestScript(live);
        live.log(QStringLiteral("failures=%1").arg(live.failures));
        app.exit(live.failures == 0 ? 0 : 1);
    });
}

}  // namespace MultiplayerLive
