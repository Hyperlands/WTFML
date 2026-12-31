/**
 * @file MwHudChecks.cpp
 * @brief 真 MainWindow 上的 HUD 接线：两种形态互斥、自动展开、托盘、置顶、默认位置、▷、登录卡、「启动后」，
 *        以及 B7：输入框交给智能体（hud* 信号、停止提示、会话分段、展开选中）和装完自动启动的进度。
 *
 * HudWindow 本身（外形、列表、拖动、临时挪位）在 ui_check 的 UiHudChecks 里量，这里只量它和主窗口之间那几条线。
 */

#include "Support.hpp"

#include "AgentApprovalCard.hpp"
#include "ActivityPopover.hpp"
#include "AgentPage.hpp"
#include "HudConversation.hpp"
#include "HudScale.hpp"
#include "HudWindow.hpp"
#include "InlineMessage.hpp"
#include "MicrosoftLoginPrompt.hpp"
#include "OverlayHost.hpp"
#include "TitleBar.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/AgentSettings.hpp"
#include "auth/AccountStore.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/AgentPlayHostImpl.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/PlayAfterInstall.hpp"
#include "tasks/TaskManager.hpp"
#include "settings/LauncherSettings.hpp"
#include "util/AppPaths.hpp"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QScreen>
#include <QSystemTrayIcon>

void runGameAskChecks(MainWindow &window);  // GameAskChecks.cpp

namespace {

bool waitUntil(const std::function<bool()> &done, int timeoutMs = 5000) {
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return done();
}

void settle() {
    for (int i = 0; i < 3; ++i) QCoreApplication::processEvents();
}

/// 一个"看起来已安装"的实例：installedVersions() 只认 <id>/<id>.jar。
void writeInstance(const QString &id) {
    const QString dir = AppPaths::versionDir(id);
    QDir().mkpath(dir);
    writeFileAt(dir + QLatin1Char('/') + id + QStringLiteral(".json"),
                QJsonDocument(QJsonObject{{QStringLiteral("id"), id},
                                          {QStringLiteral("type"), QStringLiteral("release")}})
                    .toJson(QJsonDocument::Compact));
    writeFileAt(dir + QLatin1Char('/') + id + QStringLiteral(".jar"), QByteArrayLiteral("hud-jar"));
}

/// 假模型：流两段字后回完；`holdNext` 时只流不回（停在半路，给「停止」用）。
class HudFakeModel : public AgentModelClient {
public:
    using AgentModelClient::AgentModelClient;
    void start(const Agent::ModelRequest &request) override {
        ++starts;
        const bool hold = holdNext;
        holdNext = false;
        if (toolNext || !toolNameNext.isEmpty()) {  // 先调一次工具，下一轮再回正文
            const QString tool = toolNameNext.isEmpty() ? QStringLiteral("play.instances") : toolNameNext;
            toolNext = false;
            toolNameNext.clear();
            const int seq = ++toolSeq;
            QTimer::singleShot(0, this, [this, request, tool, seq] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.status = Agent::MessageStatus::Complete;
                Agent::ToolCall call;
                call.id = QStringLiteral("hud-u3-call-%1").arg(seq);
                call.name = tool;
                reply.message.toolCalls.append(call);
                emit finished(request.requestId, reply);
            });
            return;
        }
        if (textToolNext) {  // #293-3：同一轮里既有正文又调工具
            textToolNext = false;
            QTimer::singleShot(0, this, [this, request] {
                emit textDelta(request.requestId, QStringLiteral("先看看"));
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content = QStringLiteral("先看看");
                reply.message.status = Agent::MessageStatus::Complete;
                Agent::ToolCall call;
                call.id = QStringLiteral("hud-293-call");
                call.name = QStringLiteral("play.instances");
                reply.message.toolCalls.append(call);
                emit finished(request.requestId, reply);
            });
            return;
        }
        QTimer::singleShot(0, this, [this, request, hold] {
            emit textDelta(request.requestId, QStringLiteral("好的，"));
            if (hold) {
                heldRequestId = request.requestId;
                return;
            }
            emit textDelta(request.requestId, QStringLiteral("要装哪个版本？"));
            Agent::ModelReply reply;
            reply.message.role = Agent::Role::Assistant;
            reply.message.content = QStringLiteral("好的，要装哪个版本？");
            reply.message.status = Agent::MessageStatus::Complete;
            emit finished(request.requestId, reply);
        });
    }
    void finishHeld() {
        if (heldRequestId.isEmpty()) return;
        const QString id = std::exchange(heldRequestId, QString());
        emit textDelta(id, QStringLiteral("要装哪个版本？"));
        Agent::ModelReply reply;
        reply.message.role = Agent::Role::Assistant;
        reply.message.content = QStringLiteral("好的，要装哪个版本？");
        reply.message.status = Agent::MessageStatus::Complete;
        emit finished(id, reply);
    }
    void cancel(const QString &) override {}
    void testConnection(const Agent::ModelRequest &request) override {
        emit connectionTested(request.requestId, true, 200, QString());
    }
    int starts = 0;
    int toolSeq = 0;
    bool holdNext = false;
    bool toolNext = false;
    QString toolNameNext;
    QString heldRequestId;
    /// 同一轮里先吐正文再带一个工具调用（#293-3 的复现形状）。
    bool textToolNext = false;
};

/// 在 HUD 输入框里打一句回车（走 HudWindow 自己的提交路径）。
void submitOnHud(HudWindow *hud, const QString &text) {
    auto *input = hud->findChild<QLineEdit *>(QStringLiteral("hudInput"));
    if (input == nullptr) return;
    input->setText(text);
    QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QCoreApplication::sendEvent(input, &press);
}

QString labelText(QWidget *root, const QString &name) {
    auto *label = root->findChild<QLabel *>(name);
    return label != nullptr ? label->text() : QStringLiteral("<无 %1>").arg(name);
}

/// 主覆盖层上那条提示的框（没有就是空）。
InlineMessageBox *promptOn(OverlayHost *overlay) {
    return overlay->findChild<InlineMessageBox *>();
}

}  // namespace

int MwHudChecks(QApplication &app) {
    Q_UNUSED(app);
    const QString idA = QStringLiteral("1.20.1-HudA");
    const QString idB = QStringLiteral("1.21-HudB");
    writeInstance(idA);
    writeInstance(idB);
    {
        LauncherSettings seed;
        seed.setStartupView(StartupView::Hud);
        // 拔掉副屏之后留下的位置：不在任何屏幕上。
        seed.setHudAnchor(QPoint(-99999, -99999));
    }

    // MainWindow 构造时会获取游戏版本清单。给测试窗口接上本机接口，关闭每日一言。
    FakeNetwork startupNetwork;
    if (!startupNetwork.start()) return 2;
    installFakeNetworkSettings(startupNetwork);
    QSettings().setValue(QStringLiteral("Launcher/DailyQuote"), false);
    // 离屏平台的屏幕只有 800×800：按 2560×1440 算大小，HUD 才是原尺寸。
    HudScale::setScreensForTest({{QRect(0, 0, 2560, 1440), QGuiApplication::primaryScreen()->availableGeometry()}});
    MainWindow window;
    HudWindow *hud = window.hudWindow();
    OverlayHost *overlay = window.ui()->overlay();
    check(hud != nullptr && window.trayIcon() != nullptr, "HUD-0 主窗口建好时 HUD 与托盘图标都在");
    if (hud == nullptr || window.trayIcon() == nullptr) return 0;

    // ---------- 启动时打开 HUD：设置行 ↔ 存储 ----------
    check(window.startsInHud(), "HUD-1 「启动时打开」存的是 HUD 时 startsInHud() 为真");
    QComboBox *startup = window.ui()->getStartupViewCombo();
    check(startup != nullptr && startup->currentData().toString() == QStringLiteral("hud"),
          "HUD-1 设置页「启动时打开」那一行读出存储里的 HUD",
          startup != nullptr ? startup->currentData().toString() : QString());
    if (startup != nullptr) {
        startup->setCurrentIndex(startup->findData(QStringLiteral("full")));
        check(LauncherSettings().startupView() == StartupView::Full && !window.startsInHud(),
              "HUD-1 设置行改成「完整界面」：另起一个读盘者读到 Full");
        startup->setCurrentIndex(startup->findData(QStringLiteral("hud")));
        check(LauncherSettings().startupView() == StartupView::Hud, "HUD-1 改回 HUD 也落盘");
    }

    // ---------- 显示 HUD：默认位置、置顶、不占任务栏 ----------
    window.showHud();
    settle();
    check(hud->isVisible() && !window.isVisible() && window.activeSurface() == hud,
          "HUD-2 showHud：HUD 显示、完整界面藏着、当前形态是 HUD");
    const QRect avail = window.screen()->availableGeometry();
    check(hud->anchor() == HudWindow::defaultAnchor(avail),
          "HUD-2 存下的位置不在任何屏幕上：回到默认位置",
          QStringLiteral("%1,%2").arg(hud->anchor().x()).arg(hud->anchor().y()));
    check(hud->anchor().x() == avail.left() + avail.width() / 2 &&
              hud->anchor().y() - HudWindow::kHeight / 2 == avail.top() + avail.height() / 3,
          "HUD-2 默认位置：水平居中，胶囊中线在可用区高度三分之一处");
    check(hud->windowFlags().testFlag(Qt::Tool) && hud->isPinned(),
          "HUD-2 HUD 是工具窗（不占任务栏按钮）且置顶");

    // ---------- 拖动后记住位置 ----------
    const QPoint dragged = HudWindow::defaultAnchor(avail) + QPoint(-30, 40);
    hud->setAnchor(dragged);
    emit hud->dragFinished();
    check(LauncherSettings().hudAnchor() == dragged, "HUD-3 拖动结束：位置落盘");

    // ---------- 展开 / 收起互斥 ----------
    window.expandToFull();
    settle();
    check(window.isVisible() && !hud->isVisible() && window.activeSurface() == &window,
          "HUD-4 expandToFull：完整界面显示、HUD 藏起");
    QAbstractButton *hudSwitch = window.ui()->titleBar()->hudButton();
    check(hudSwitch != nullptr && hudSwitch->isEnabled(), "HUD-4 标题栏有「切换到 HUD」且可点");
    if (hudSwitch != nullptr) hudSwitch->click();
    settle();
    check(hud->isVisible() && !window.isVisible(), "HUD-4 点「切换到 HUD」回到 HUD");
    check(hud->anchor() == dragged, "HUD-4 再次显示时仍在拖过去的位置");

    // ---------- 自动展开 ----------
    overlay->openPage(QStringLiteral("hud-probe-page"));
    settle();
    check(window.isVisible() && !hud->isVisible(), "HUD-5 HUD 显示时主覆盖层开页 → 自动展开完整界面");
    overlay->closeOverlay();
    settle();

    window.showHud();
    settle();
    bool expandedBeforeLoop = false;
    bool switchDisabled = false;
    {
        // 定时器必须挂在这一块的 guard 上：挂在 window 上的 3000 ms 兜底在提示收掉后还活着，
        // 3 秒后会撞上后面 B-4 / B-9 刚弹出的提示、把它提前拒掉（hud-window 偶发红的根因）。
        QObject guard;
        // 不能按绝对时间（50 ms）采样：慢机器上"提示已摆出来"和"标题栏那颗被置灰"
        // 不在同一拍上，CI 上就会偶发红（HUD-5）。改成等提示真的出现再采样，采样完
        // 才 reject。
        QTimer probe;
        probe.setInterval(10);
        QObject::connect(&probe, &QTimer::timeout, &guard, [&] {
            if (promptOn(overlay) == nullptr) return;
            expandedBeforeLoop = window.isVisible() && !hud->isVisible();
            switchDisabled = hudSwitch != nullptr && !hudSwitch->isEnabled();
            probe.stop();
            if (InlineMessageBox *box = promptOn(overlay)) box->reject();
        });
        probe.start();
        QTimer::singleShot(3000, &guard, [&] {  // 兜底：别让嵌套循环卡死整个模块
            probe.stop();
            if (InlineMessageBox *box = promptOn(overlay)) box->reject();
        });
        InlineMessage::information(overlay, QStringLiteral("hud-probe"), QStringLiteral("body"));
        probe.stop();
    }
    settle();
    check(expandedBeforeLoop, "HUD-5 HUD 显示时主覆盖层弹提示：等回答期间完整界面已显示");
    check(switchDisabled, "HUD-5 提示开着时「切换到 HUD」置灰");
    check(hudSwitch != nullptr && hudSwitch->isEnabled(), "HUD-5 提示收掉后「切换到 HUD」恢复可点");

    // 收在托盘里的 HUD 也一样展开。
    window.showHud();
    settle();
    emit hud->minimizeRequested();
    settle();
    overlay->openPage(QStringLiteral("hud-probe-page-2"));
    settle();
    check(window.isVisible() && !hud->isVisible(), "HUD-5 HUD 收在托盘时主覆盖层开页 → 也展开完整界面");
    overlay->closeOverlay();
    settle();

    // ---------- 托盘 ----------
    window.showHud();
    settle();
    emit hud->minimizeRequested();
    settle();
    check(!hud->isVisible() && !window.isVisible(), "HUD-6 HUD 的「–」：收进托盘，两种界面都不显示");
    emit window.trayIcon()->activated(QSystemTrayIcon::Trigger);
    settle();
    check(hud->isVisible() && !window.isVisible(), "HUD-6 托盘左键：回到收起前的 HUD");

    window.expandToFull();
    settle();
    emit window.ui()->titleBar()->minimizeRequested();
    settle();
    check(!window.isHidden() && window.isMinimized() && !hud->isVisible(),
          "HUD-6 完整界面的最小化：保留窗口，进入最小化状态");
    emit window.trayIcon()->activated(QSystemTrayIcon::Trigger);
    settle();
    check(window.isVisible() && !window.isMinimized() && !hud->isVisible(),
          "HUD-6 托盘左键：恢复完整界面");

    // 任务栏和 Win+M 走系统最小化，恢复时保留原来的窗口状态。
    for (const bool maximized : {false, true}) {
        const QString tag = maximized ? QStringLiteral("（之前最大化）") : QString();
        window.setWindowState(maximized ? Qt::WindowMaximized : Qt::WindowNoState);
        settle();
        window.setWindowState(window.windowState() | Qt::WindowMinimized);
        settle();
        check(!window.isHidden() && window.isMinimized() && !hud->isVisible(),
              QStringLiteral("HUD-6 系统最小化完整界面：保留最小化窗口%1").arg(tag));
        window.setWindowState(window.windowState() & ~Qt::WindowMinimized);
        settle();
        check(window.isVisible() && !window.isMinimized() && window.isMaximized() == maximized,
              QStringLiteral("HUD-6 系统恢复：退出最小化，最大化与否照旧%1").arg(tag),
              QStringLiteral("state %1").arg(int(window.windowState())));
    }
    window.setWindowState(Qt::WindowNoState);
    settle();

    QStringList menuTexts;
    if (QMenu *menu = window.trayIcon()->contextMenu()) {
        for (QAction *action : menu->actions()) {
            if (!action->isSeparator()) menuTexts.append(action->text());
        }
    }
    check(menuTexts == QStringList({QStringLiteral("打开 HUD"), QStringLiteral("打开完整界面"),
                                    QStringLiteral("退出")}),
          "HUD-6 托盘右键菜单：打开 HUD / 打开完整界面 / 退出", menuTexts.join(QLatin1Char('|')));

    // ---------- 游戏运行期间取消置顶 ----------
    window.showHud();
    settle();
    window.syncHudPinnedForTest(1);
    check(!hud->isPinned() && hud->isVisible(), "HUD-7 有游戏在跑：HUD 取消置顶，仍显示");
    window.syncHudPinnedForTest(0);
    check(hud->isPinned() && hud->isVisible(), "HUD-7 游戏全部退出：恢复置顶");

    // ---------- 智能体配置状态 ----------
    AgentController *agent = window.agentController();
    emit agent->configuredChanged(true);
    check(hud->agentConfigured(), "HUD-8 configuredChanged(true)：HUD 输入框可写");
    emit agent->configuredChanged(false);
    auto *hudInput = hud->findChild<QLineEdit *>(QStringLiteral("hudInput"));
    auto *hudHint = hud->findChild<QLabel *>(QStringLiteral("hudEnterHint"));
    check(!hud->agentConfigured() && hudInput != nullptr && !hudInput->isReadOnly() &&
              hudHint != nullptr && hudHint->isHidden(),
          "HUD-8 configuredChanged(false)：HUD 输入框回到本地实例搜索且隐藏右侧提示");

    // ---------- 没账号：登录卡摆在 HUD 里 ----------
    QMetaObject::invokeMethod(&window, "onDeviceCodeReady", Qt::DirectConnection,
                              Q_ARG(QString, QStringLiteral("HUDCODE1")),
                              Q_ARG(QUrl, QUrl(QStringLiteral("https://example.invalid/device"))),
                              Q_ARG(int, 900));
    settle();
    check(hud->isVisible() && !window.isVisible() && hud->overlay()->promptOpen() && !overlay->isOpen(),
          "HUD-9 HUD 显示时登录卡摆在 HUD 自己的覆盖层，不展开完整界面");
    if (auto *prompt = window.findChild<MicrosoftLoginPrompt *>()) {
        emit prompt->cancelled();
        prompt->close();
    }
    if (hud->overlay()->isOpen()) hud->overlay()->closeOverlay();
    settle();

    // ---------- ▷ → launchInstance ----------
    QString accountError;
    check(AccountStore::addOffline(QStringLiteral("HudTester"), &accountError), "HUD-10 加一个离线账号", accountError);
    check(waitUntil([&] { return hud->instanceCount() == 2; }), "HUD-10 两个实例灌进 HUD",
          QString::number(hud->instanceCount()));
    QComboBox *combo = window.ui()->getInstalledVersionCombo();
    auto *launch = window.findChild<LaunchController *>();
    check(combo != nullptr && launch != nullptr, "HUD-10 下拉框与启动控制器都在");
    if (combo != nullptr && launch != nullptr) {
        const QString target = combo->currentData().toString() == idA ? idB : idA;
        // 把那面"启动正走在半路"的旗立起来：onStartButtonClicked() 走到开头就返回，不真起游戏。
        launch->setStartingForTest(true);
        emit hud->launchRequested(target);
        check(hud->isStarting(), "HUD-10 点 ▷ 之后 HUD 立刻进入启动中");
        check(waitUntil([&] { return !hud->isStarting(); }), "HUD-10 启动那一趟走完，HUD 退出启动中");
        check(combo->currentData().toString() == target, "HUD-10 ▷ 走 launchInstance：下拉框切到那个实例",
              combo->currentData().toString());
        launch->setStartingForTest(false);

        // 未配置 API：本地搜索回车只切当前实例，不触发启动；随后点 ▷ 才启动该实例。
        const QString other = combo->currentData().toString() == idA ? idB : idA;
        if (hudInput != nullptr) {
            hudInput->setText(other);
            settle();
            QKeyEvent enterPress(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QCoreApplication::sendEvent(hudInput, &enterPress);
            settle();
            check(combo->currentData().toString() == other && !hud->isStarting(),
                  "HUD-10b 未配置本地搜索回车：切到目标实例但不启动", combo->currentData().toString());
            launch->setStartingForTest(true);
            if (auto *playBtn = hud->findChild<QAbstractButton *>(QStringLiteral("hudPlay"))) playBtn->click();
            check(hud->isStarting(), "HUD-10b 选中后再点 ▷：进入启动中");
            check(waitUntil([&] { return !hud->isStarting(); }), "HUD-10b 点 ▷ 启动流程走完");
            launch->setStartingForTest(false);
        }
    }

    // ---------- 「启动后」作用在当前形态上 ----------
    QComboBox *behaviour = window.ui()->getLauncherBehaviourCombo();
    for (const LauncherBehaviour mode : {LauncherBehaviour::Minimize, LauncherBehaviour::CloseAndRestore}) {
        int row = behaviour == nullptr ? -1 : behaviour->findData(QVariant::fromValue(mode));
        if (row < 0 && behaviour != nullptr) row = behaviour->findData(int(mode));
        check(row >= 0, "HUD-11 「启动后」下拉里有这一档", QString::number(int(mode)));
        if (row < 0) continue;
        behaviour->setCurrentIndex(row);
        window.showHud();
        settle();
        window.applyLauncherBehaviourAfterLaunchForTest();
        settle();
        check(!hud->isVisible() && !window.isVisible(), "HUD-11 HUD 是当前形态时「启动后」把 HUD 收起",
              QString::number(int(mode)));
        window.restoreFromTray();
        settle();
        check(hud->isVisible() && !window.isVisible(), "HUD-11 恢复（托盘 / 游戏退出）回到 HUD",
              QString::number(int(mode)));
    }

    // ---------- HUD 收到关窗事件 → 主窗口 closeEvent ----------
    if (launch != nullptr) {
        window.showHud();
        settle();
        // 启动正在半路：closeEvent 会问「正在启动」，答「继续启动」就不关。
        launch->setStartingForTest(true);
        QString heading;
        {
            QObject guard;  // 同上：定时器随这一块收掉，不留 3000 ms 兜底去拒后面的提示
            QTimer::singleShot(50, &guard, [&] {
                InlineMessageBox *box = promptOn(overlay);
                if (box == nullptr) return;
                if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) heading = title->text();
                if (auto *keep = box->findChild<QPushButton *>(InlineMessageBox::buttonName(1))) keep->click();
            });
            QTimer::singleShot(3000, &guard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) box->reject();
            });
            QCloseEvent closeEvent;
            QCoreApplication::sendEvent(hud, &closeEvent);
        }
        settle();
        check(heading.contains(QStringLiteral("正在启动")),
              "HUD-12 向 HUD 发关窗事件：走到主窗口 closeEvent（问「正在启动」）", heading);
        // 答「继续启动」= 不关。这次确认是提示撑开的，提示收掉之后按 #4 **回到 HUD**
        // （`promptClosed` 里那一发排到下一轮，`settle()` 把那一轮转完再断言）。
        settle();
        check(hud->isVisible() && !window.isVisible(),
              "HUD-12 要确认时自动展开完整界面；答「继续启动」后回到 HUD 且不退出",
              hud->isVisible() ? QStringLiteral("hud") : QStringLiteral("full"));
        launch->setStartingForTest(false);
    }

    // ================= B7：输入框交给「启动游戏」 =================
    auto *model = new HudFakeModel(&window);  // 跟着窗口走：窗口析构时控制器可能还碰它
    agent->setModelClientForTest(model);
    AgentProviderProfile profile;
    profile.id = QStringLiteral("hud-b7");
    profile.name = QStringLiteral("假服务");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("fake-model");
    agent->applyProfileForTest(profile, QStringLiteral("sk-hud-b7-0000000000"));
    window.showHud();
    settle();
    check(hud->agentConfigured(), "B7-0 配好 API 后 HUD 输入框可写");
    HudConversation *conv = hud->conversation();
    const auto loopIs = [&](AgentLoop::State state) {
        return waitUntil([&] { return agent->loop() != nullptr && agent->loop()->state() == state; });
    };

    // ---- 1. 提交 → sendFromHud；hudMessage / hudStreaming 回到 HUD ----
    model->holdNext = true;
    submitOnHud(hud, QStringLiteral("装一个整合包"));
    check(loopIs(AgentLoop::State::Requesting) && !agent->currentSessionId().isEmpty(),
          "B7-1 HUD 回车：无会话时建出当前会话并发出请求");
    check(waitUntil([&] { return labelText(conv, QStringLiteral("hudAssistantLine")).contains(QStringLiteral("好的")); }),
          "B7-1 流式回话（hudMessage）显示在 HUD", labelText(conv, QStringLiteral("hudAssistantLine")));
    check(labelText(conv, QStringLiteral("hudUserLine")) == QStringLiteral("装一个整合包") &&
              conv->state() == HudAgentState::Thinking,
          "B7-1 用户那句在 HUD 上，状态 Thinking（▷ 位是「停止」）",
          QString::number(int(conv->state())));

    // ---- 2. 工具状态行：进行中「<名>…」，空串收起 ----
    conv->setStatusHoldMs(0);  // 这里只验接线，每次至少停多久由 UiHudChecks 验
    emit agent->hudToolStatus(QStringLiteral("搜索整合包"));
    check(!conv->statusIndicator()->isHidden() && conv->statusIndicator()->toolTip() == QStringLiteral("搜索整合包"),
          "B7-2 hudToolStatus：指示器悬停提示是「搜索整合包」", conv->statusIndicator()->toolTip());
    emit agent->hudToolStatus(QString());
    check(!conv->statusIndicator()->isHidden() && conv->statusIndicator()->toolTip().isEmpty(),
          "B7-2 hudToolStatus 空串：提示清空，指示器还在（要等出字或收流才收起）", conv->statusIndicator()->toolTip());

    // ---- 确认卡（hudApproval / hudApprovalHidden） ----
    emit agent->hudApproval(QJsonObject{{QStringLiteral("id"), QStringLiteral("hud-approval")},
                                        {QStringLiteral("tool"), QStringLiteral("fs.read")},
                                        {QStringLiteral("summary"), QStringLiteral("读一个文件")}});
    check(!conv->approvalCard()->isHidden() && conv->state() == HudAgentState::Confirming,
          "B7-2 hudApproval：HUD 摆出确认卡，进 Confirming");
    emit agent->hudApprovalHidden();
    check(conv->approvalCard()->isHidden() && conv->state() == HudAgentState::Thinking,
          "B7-2 hudApprovalHidden：卡收起，回到 Thinking", QString::number(int(conv->state())));

    // ---- 3. 停止：控制器那句提示，不是失败 ----
    const QString firstSession = agent->currentSessionId();
    if (auto *play = hud->findChild<QAbstractButton *>(QStringLiteral("hudPlay"))) play->click();
    settle();
    check(agent->loop()->state() == AgentLoop::State::Cancelled, "B7-3 HUD 点「停止」：控制器停下这一轮");
    auto *endExpand = conv->findChild<QPushButton *>(QStringLiteral("hudEndExpand"));
    check(conv->state() == HudAgentState::Cancelled && conv->state() != HudAgentState::Failed,
          "B7-3 停止后是 Cancelled，不进 Failed", QString::number(int(conv->state())));
    check(!conv->endLine()->isHidden() &&
              conv->endLine()->text() == QCoreApplication::translate("AgentController", "已停止生成，已保留收到的部分。") &&
              endExpand != nullptr && endExpand->isHidden(),
          "B7-3 停止后显示控制器那句提示（hudNotice），不带「打开完整界面」", conv->endLine()->text());

    // ---- 4. 终态之后再提交：续接当前会话（#317 E6）；Asking 时提交也继续用同一条 ----
    submitOnHud(hud, QStringLiteral("装 1.21 原版"));
    check(loopIs(AgentLoop::State::Completed), "B7-4 停止后再提交：请求跑完");
    const QString secondSession = agent->currentSessionId();
    check(!secondSession.isEmpty() && secondSession == firstSession,
          "B7-4 Cancelled 之后的提交续接同一会话（#317 E6）", secondSession);
    check(conv->state() == HudAgentState::Asking, "B7-4 只回了文字：Asking", QString::number(int(conv->state())));
    submitOnHud(hud, QStringLiteral("最新版"));
    check(waitUntil([&] { return model->starts >= 3; }) && loopIs(AgentLoop::State::Completed),
          "B7-4 Asking 时回答：请求跑完");
    check(agent->currentSessionId() == secondSession, "B7-4 Asking 时的提交接着用同一条会话");

    // ---- 5. 智能体页点新对话清空 HUD 浮层；展开直接切到智能体页且保持当前会话 ----
    if (auto *page = window.findChild<AgentPage *>(QStringLiteral("agentPage"))) emit page->newSessionRequested();
    settle();
    const QString newSession = agent->currentSessionId();
    check(!newSession.isEmpty() && newSession != secondSession &&
              conv->state() == HudAgentState::Idle && !conv->hasContent(),
          "B7-5 完整界面另开新对话：HUD 浮层清空、回到 Idle",
          QStringLiteral("state=%1 content=%2").arg(int(conv->state())).arg(conv->hasContent()));
    window.ui()->getTabWidget()->setCurrentIndex(0);
    window.showHud();
    settle();
    if (auto *brand = hud->findChild<QAbstractButton *>(QStringLiteral("hudBrand"))) brand->click();
    settle();
    check(window.isVisible() && window.ui()->getTabWidget()->currentIndex() == 0,
          "B7-5 品牌标：回到进入 HUD 前的主页，不跳智能体页",
          QString::number(window.ui()->getTabWidget()->currentIndex()));
    window.ui()->getTabWidget()->setCurrentIndex(0);
    window.showHud();
    settle();
    emit hud->expandRequested();
    settle();
    check(window.isVisible() && window.ui()->getTabWidget()->currentIndex() == MainWindowUI::agentTabIndex(),
          "B7-5 展开：完整界面切到智能体页", QString::number(window.ui()->getTabWidget()->currentIndex()));
    check(agent->currentSessionId() == newSession, "B7-5 展开：保持智能体页当前会话，不再切回旧 HUD 会话",
          agent->currentSessionId());

    // ---- E6 补充：换会话清浮层、Done 终态续接、无会话新建、在飞切换窗口不停、不可用会话回退 ----
    {
        // (1) 智能体页换回旧会话 → HUD 浮层清空，不回放旧消息。
        window.showHud();
        settle();
        submitOnHud(hud, QStringLiteral("先说一句"));
        check(loopIs(AgentLoop::State::Completed), "E6-1 HUD 先跑完一句");
        check(conv->hasContent(), "E6-1 HUD 浮层当前有内容");
        agent->selectSessionForTest(secondSession);
        settle();
        check(agent->currentSessionId() == secondSession &&
                  conv->state() == HudAgentState::Idle && !conv->hasContent(),
              "E6-1 智能体页换会话后，HUD 浮层清空且不回放旧消息",
              QStringLiteral("state=%1 content=%2").arg(int(conv->state())).arg(conv->hasContent()));

        // (2) 一段到了 Done 终态之后再提交：续接同一会话，浮层开新段。
        hud->setLaunchResult(true);
        settle();
        check(conv->state() == HudAgentState::Done, "E6-2 先进入 Done 终态");
        const QString beforeDoneSubmit = agent->currentSessionId();
        submitOnHud(hud, QStringLiteral("终态后续接"));
        check(loopIs(AgentLoop::State::Completed), "E6-2 Done 终态后续接请求跑完");
        check(agent->currentSessionId() == beforeDoneSubmit,
              "E6-2 Done 终态后再提交仍是同一会话", agent->currentSessionId());

        // (3) 回合在跑时在 HUD 与完整界面（及其他页签）之间切换：回合不停。
        model->holdNext = true;
        submitOnHud(hud, QStringLiteral("在飞切换测试"));
        check(loopIs(AgentLoop::State::Requesting), "E6-3 回合进入 Requesting");
        window.expandToFull();
        window.ui()->getTabWidget()->setCurrentIndex(0);
        settle();
        check(agent->loop()->busy(), "E6-3 切到完整界面主页：回合不停");
        window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
        settle();
        window.showHud();
        settle();
        check(agent->loop()->busy(), "E6-3 再切回 HUD：回合仍不停");
        model->finishHeld();
        check(loopIs(AgentLoop::State::Completed), "E6-3 切换来回后回合正常跑完");

        // (4) 没有会话时 HUD 提交会新建一条，并成为智能体页当前会话。
        QList<AgentSessionMeta> allMetas;
        agent->sessionStore()->list(&allMetas, nullptr);
        for (const AgentSessionMeta &meta : allMetas) agent->deleteSessionForTest(meta.id);
        settle();
        check(agent->currentSessionId().isEmpty() && !conv->hasContent(),
              "E6-4 清空全部会话后当前无会话且 HUD 浮层为空");
        submitOnHud(hud, QStringLiteral("从零发起一句"));
        check(loopIs(AgentLoop::State::Completed), "E6-4 无会话时 HUD 提交跑完");
        const QString createdFromEmpty = agent->currentSessionId();
        check(!createdFromEmpty.isEmpty() &&
                  agent->page() != nullptr && agent->page()->currentSessionId() == createdFromEmpty,
              "E6-4 无会话时 HUD 新建会话，且即为智能体页当前会话", createdFromEmpty);

        // (5) 当前会话不可用（已归档）时：另建空会话并切过去，HUD 出一行「已新建会话。」。
        {
            const QString metaPath = agent->sessionStore()->sessionsDir() + QLatin1Char('/') +
                                     createdFromEmpty + QStringLiteral(".meta.json");
            QFile metaFile(metaPath);
            if (metaFile.open(QIODevice::ReadOnly)) {
                QJsonObject metaObj = QJsonDocument::fromJson(metaFile.readAll()).object();
                metaFile.close();
                metaObj.insert(QStringLiteral("archived"), true);
                if (metaFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    metaFile.write(QJsonDocument(metaObj).toJson());
                    metaFile.close();
                }
            }
            agent->selectSessionForTest(createdFromEmpty);
            settle();
            submitOnHud(hud, QStringLiteral("归档会话上发一句"));
            check(loopIs(AgentLoop::State::Completed), "E6-5 不可用会话回退后请求跑完");
            check(!agent->currentSessionId().isEmpty() && agent->currentSessionId() != createdFromEmpty &&
                      !conv->endLine()->isHidden() &&
                      conv->endLine()->text() == QCoreApplication::translate("AgentController", "已新建会话。"),
                  "E6-5 不可用会话自动新建并切换，HUD 提示「已新建会话。」",
                  agent->currentSessionId() + QLatin1Char('|') + conv->endLine()->text());
        }

        // (6) autoExecuted → hudNotice 仅在 HUD 可见时显示。
        {
            window.expandToFull();
            settle();
            hud->resetConversation();
            AgentApprovalPolicy::AutoExecutedRecord recHidden;
            recHidden.id = QStringLiteral("e6-auto-hidden");
            recHidden.toolName = QStringLiteral("workflow.submitPlan");
            recHidden.displayName = QStringLiteral("提交修复计划");
            recHidden.summary = QStringLiteral("隐藏时不提示");
            agent->recordAutoExecutedForTest(recHidden);
            settle();
            check(conv->endLine()->isHidden() ||
                      !conv->endLine()->text().contains(QStringLiteral("隐藏时不提示")),
                  "E6-6 HUD 不可见时，autoExecuted 不在 HUD 显示通知", conv->endLine()->text());

            window.showHud();
            settle();
            AgentApprovalPolicy::AutoExecutedRecord recVisible = recHidden;
            recVisible.id = QStringLiteral("e6-auto-visible");
            recVisible.summary = QStringLiteral("可见时才提示");
            agent->recordAutoExecutedForTest(recVisible);
            settle();
            check(!conv->endLine()->isHidden() &&
                      conv->endLine()->text().contains(QStringLiteral("可见时才提示")),
                  "E6-6 HUD 可见时，autoExecuted 在 HUD 显示通知", conv->endLine()->text());
        }
    }

    // ---- U3（#557）：「忙」只有循环自己那一个定义，小方整轮不中途收起 ----
    {
        if (auto *page = window.findChild<AgentPage *>(QStringLiteral("agentPage"))) emit page->newSessionRequested();
        window.showHud();
        settle();
        conv->setStatusHoldMs(0);  // 停留时长由 UiHudChecks 验；这里不让它替「收起」打掩护
        check(conv->state() == HudAgentState::Idle && !conv->hasContent(),
              "U3-0 另开新对话后 HUD 浮层已清空");
        const QString u3Session = agent->currentSessionId();
        bool shown = true;
        QList<bool> streaming;
        QList<AgentLoop::State> endedIn;
        int earlyAsking = 0;
        bool thinkingSeen = false;
        const auto linkStreaming = QObject::connect(agent, &AgentController::hudStreaming, agent, [&](bool on) {
            // 相邻重复的「忙」不算；开头的「不忙」是新会话 updateHeader() 那一发（HUD 自己忽略），也不算。
            if (streaming.isEmpty() ? !on : streaming.constLast() == on) return;
            streaming.append(on);
            if (!on) endedIn.append(agent->loop()->state());
        });
        const auto linkState = QObject::connect(conv, &HudConversation::stateChanged, conv, [&](HudAgentState state) {
            if (state == HudAgentState::Thinking) thinkingSeen = true;
            // 回车之后、循环还没收尾就回到 Asking = 中途漏了（收尾那一发循环已是 Completed）
            if (thinkingSeen && state == HudAgentState::Asking && agent->loop()->state() != AgentLoop::State::Completed) ++earlyAsking;
        });
        // 完整智能体页：工具执行那一刻仍是「停止」、不亮「发送」（循环的 stateChanged 先到控制器、后到这里）。
        auto *agentPage = window.findChild<AgentPage *>(QStringLiteral("agentPage"));
        auto *stopButton = agentPage != nullptr ? agentPage->findChild<QPushButton *>(QStringLiteral("agentStopButton")) : nullptr;
        auto *sendButton = agentPage != nullptr ? agentPage->findChild<QPushButton *>(QStringLiteral("agentSendButton")) : nullptr;
        int toolRuns = 0;
        bool pageStopShown = true;
        const auto linkTool = QObject::connect(agent->loop(), &AgentLoop::stateChanged, agent, [&](AgentLoop::State state) {
            if (state != AgentLoop::State::ExecutingTool) return;
            ++toolRuns;
            pageStopShown = pageStopShown && stopButton != nullptr && sendButton != nullptr &&
                            !stopButton->isHidden() && stopButton->isEnabled() && sendButton->isHidden();
        });
        model->toolNext = true;
        submitOnHud(hud, QStringLiteral("有哪些实例"));
        // U3-1：回车后一个事件都不转，小方就已经亮着；新会话的 updateHeader() 那一发「不忙」不能把它收掉。
        shown = !conv->statusIndicator()->isHidden() && conv->state() == HudAgentState::Thinking;
        check(shown && agent->currentSessionId() == u3Session,
              "U3-1 HUD 回车当下：小方亮着、状态 Thinking 且沿用当前会话",
              QStringLiteral("%1 / %2").arg(shown).arg(int(conv->state())));
        check(loopIs(AgentLoop::State::Completed) && model->starts >= 2, "U3-2 带工具的一轮：跑完（调一次工具、再回正文）",
              QString::number(model->starts));
        settle();
        // U3-2：整轮只有一次「忙」、一次「不忙」，「不忙」到的时候循环已经收尾；中途没有回过 Asking。
        check(streaming == QList<bool>{true, false} && endedIn == QList<AgentLoop::State>{AgentLoop::State::Completed},
              "U3-2 调工具的一轮：hudStreaming 整轮只有 [忙, 不忙]，不忙在收尾时才发",
              QStringLiteral("%1 个转折，收在 %2").arg(streaming.size()).arg(endedIn.isEmpty() ? -1 : int(endedIn.constFirst())));
        check(earlyAsking == 0 && thinkingSeen && conv->state() == HudAgentState::Asking,
              "U3-2 调工具的一轮：中途没回过 Asking，收尾后才是 Asking", QString::number(earlyAsking));
        QObject::disconnect(linkStreaming);
        QObject::disconnect(linkState);
        QObject::disconnect(linkTool);
        check(toolRuns == 1 && pageStopShown, "U3-2 完整智能体页：工具执行期间仍是「停止」、「发送」不亮",
              QStringLiteral("工具 %1 次 / 停止仍在 %2").arg(toolRuns).arg(pageStopShown));

        // #293-3：同一轮里既有正文又调工具时，终稿落盘后攒着的流式快照必须当场丢掉；
        // 否则 50ms 后定时器到点，把同一条消息再推一次，HUD 出字就收起工具状态小方。
        // 判据：这条 assistant 消息的「Complete」推送只能有一次。
        {
            int completePushes = 0;
            const auto linkPush = QObject::connect(agent, &AgentController::hudMessage, agent,
                                                   [&](AgentView::Message message) {
                                                       if (message.user) return;
                                                       if (message.status == AgentView::MessageStatus::Complete &&
                                                           message.content.contains(QStringLiteral("先看看"))) {
                                                           ++completePushes;
                                                       }
                                                   });
            model->textToolNext = true;
            submitOnHud(hud, QStringLiteral("看看有哪些实例"));
            check(waitUntil([&] { return agent->loop()->state() == AgentLoop::State::Completed; }),
                  "#293-3 正文 + 工具的一轮跑完");
            // 合并窗口 50ms：bug 的那一发会在这个窗口之后到；等够再数。
            waitUntil([] { return false; }, 200);
            check(completePushes == 1, "#293-3 正文 + 工具那一轮：终稿只推给 HUD 一次",
                  QString::number(completePushes));
            QObject::disconnect(linkPush);
        }

        // U3-3：发不出去（线路没配好）时 HUD 收尾成失败，原因就是控制器那句；不是停在「正在想」。
        AgentProviderProfile broken = profile;
        broken.id = QStringLiteral("hud-u3-nokey");  // 没存过密钥
        agent->applyProfileForTest(broken, QString());
        hud->setAgentConfigured(true);  // 模拟 HUD 还没来得及知道线路坏了：输入框仍可写
        const QString problem = QCoreApplication::translate("AgentController", "无可用的 API Key，请先在设置中配置。");
        submitOnHud(hud, QStringLiteral("再来一次"));
        settle();
        check(conv->state() == HudAgentState::Failed && conv->statusIndicator()->isHidden() &&
                  !conv->endLine()->isHidden() && conv->endLine()->text() == problem,
              "U3-3 发不出去：HUD 进 Failed、小方收起、收尾行就是那句原因",
              QStringLiteral("%1 / %2").arg(int(conv->state())).arg(conv->endLine()->text()));
        // 复原：换回好线路，关掉 onSend 顺手开的设置页。
        agent->applyProfileForTest(profile, QStringLiteral("sk-hud-b7-0000000000"));
        overlay->closeOverlay();
        settle();
    }

    // ---- 6. 装完自动启动：进度、取消、启动结果都到 HUD ----
    auto *activity = window.findChild<ActivityCenterController *>();
    auto *after = window.findChild<PlayAfterInstall *>();
    check(activity != nullptr && after != nullptr, "B7-6 任务中心与 PlayAfterInstall 都在");
    if (activity != nullptr && after != nullptr && launch != nullptr) {
        Tasks::TaskManager *tasks = activity->tasks();
        window.showHud();
        settle();
        const auto installTask = [&] {
            const Tasks::TaskId id = tasks->begin(
                Tasks::TaskKind::Install, QStringLiteral("安装 %1").arg(idA), idA,
                {Tasks::TaskStep{QStringLiteral("下载模组"), Tasks::TaskStepState::Running, QString()}});
            after->watch(id, idA);
            return id;
        };
        const Tasks::TaskId cancelled = installTask();
        tasks->setProgress(cancelled, 37, 100);
        check(conv->state() == HudAgentState::Installing &&
                  labelText(conv, QStringLiteral("hudProgressTitle")) == QStringLiteral("安装 %1").arg(idA) &&
                  labelText(conv, QStringLiteral("hudProgressStep")) == QStringLiteral("下载模组") &&
                  conv->progressBar()->maximum() == 0,
              "B7-6 安装进度到 HUD：标题、步骤原文、进度条流光（37% 不显示）",
              labelText(conv, QStringLiteral("hudProgressTitle")) + QLatin1Char('|') +
                  QString::number(conv->progressBar()->maximum()));
        tasks->cancel(cancelled);
        check(conv->state() == HudAgentState::Cancelled && conv->endLine()->text() == QStringLiteral("已取消安装。"),
              "B7-6 任务中心取消：HUD「已取消安装。」", conv->endLine()->text());

        // 装成功 → 「启动 <实例>」；新建的启动任务被认领，成功 → Done。
        launch->setStartingForTest(true);  // 回调里那一趟 launchInstance 走到开头就返回，不真起游戏
        const Tasks::TaskId installed = installTask();
        tasks->succeed(installed);
        check(conv->state() == HudAgentState::Launching &&
                  labelText(conv, QStringLiteral("hudProgressTitle")) == QStringLiteral("启动 %1").arg(idA),
              "B7-6 装成功：HUD 立刻进「启动 <实例>」", labelText(conv, QStringLiteral("hudProgressTitle")));
        const Tasks::TaskId launched = tasks->begin(
            Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA,
            {Tasks::TaskStep{QStringLiteral("校验登录状态"), Tasks::TaskStepState::Done, QString()},
             Tasks::TaskStep{QStringLiteral("检查启动文件"), Tasks::TaskStepState::Running, QString()}});
        check(labelText(conv, QStringLiteral("hudProgressStep")) == QStringLiteral("检查启动文件") &&
                  conv->progressBar()->maximum() == 0,
              "B7-6 启动进度到 HUD：步骤原文、进度条流光（50% 不显示）", QString::number(conv->progressBar()->maximum()));
        tasks->succeed(launched);
        settle();
        check(conv->state() == HudAgentState::Done, "B7-6 启动任务成功：HUD 进 Done", QString::number(int(conv->state())));

        // 启动任务失败：对话区一行原因，列表上方那条失败行不重复。
        const Tasks::TaskId installed2 = installTask();
        tasks->succeed(installed2);
        const Tasks::TaskId failedLaunch =
            tasks->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA);
        tasks->fail(failedLaunch, QStringLiteral("找不到可用的 Java"));
        settle();
        auto *failRow = hud->findChild<QWidget *>(QStringLiteral("hudFailRow"));
        check(conv->state() == HudAgentState::Failed && conv->endLine()->text() == QStringLiteral("找不到可用的 Java") &&
                  failRow != nullptr && failRow->isHidden(),
              "B7-6 启动失败：HUD Failed 带原因，▷ 那条失败行不重复", conv->endLine()->text());

        // 回调那一趟早退、一个启动任务都没建：按失败收尾，不卡在「启动」。
        const Tasks::TaskId installed3 = installTask();
        tasks->succeed(installed3);
        check(waitUntil([&] { return conv->state() == HudAgentState::Failed; }) &&
                  !conv->endLine()->text().isEmpty(),
              "B7-6 启动早退没建任务：HUD 按失败收尾", conv->endLine()->text());

        // ---- 7. play.launch（智能体启动已有实例）：同一套认领，启动中 → 成功 / 失败 / 早退（#453） ----
        AgentPlayHostImpl *host = window.agentPlayHostForTest();
        check(host != nullptr, "B7-7 「启动游戏」宿主在");
        if (host != nullptr) {
            int answered = 0;
            const auto done = [&answered](bool, const QString &) { ++answered; };
            QString problem;
            check(host->launch(idA, done, &problem) &&
                      conv->state() == HudAgentState::Launching &&
                      labelText(conv, QStringLiteral("hudProgressTitle")) == QStringLiteral("启动 %1").arg(idA),
                  "B7-7 play.launch：排队之前 HUD 就进「启动 <实例>」",
                  problem + labelText(conv, QStringLiteral("hudProgressTitle")));
            const Tasks::TaskId ok = tasks->begin(
                Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA,
                {Tasks::TaskStep{QStringLiteral("校验登录状态"), Tasks::TaskStepState::Done, QString()},
                 Tasks::TaskStep{QStringLiteral("检查启动文件"), Tasks::TaskStepState::Running, QString()}});
            check(labelText(conv, QStringLiteral("hudProgressStep")) == QStringLiteral("检查启动文件") &&
                      conv->progressBar()->maximum() == 0,
                  "B7-7 play.launch 的启动任务被认领：步骤到 HUD、进度条流光",
                  QString::number(conv->progressBar()->maximum()));
            tasks->succeed(ok);
            check(waitUntil([&] { return answered == 1; }) && conv->state() == HudAgentState::Done,
                  "B7-7 启动中 → 成功：HUD 进 Done（回调那一趟走完也不改）", QString::number(int(conv->state())));

            host->launch(idA, done, &problem);
            const Tasks::TaskId bad =
                tasks->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA);
            tasks->fail(bad, QStringLiteral("内存不足，无法创建 Java 虚拟机"));
            check(waitUntil([&] { return answered == 2; }) && conv->state() == HudAgentState::Failed &&
                      conv->endLine()->text() == QStringLiteral("内存不足，无法创建 Java 虚拟机"),
                  "B7-7 启动中 → 失败：HUD 显示任务的失败原因", conv->endLine()->text());

            host->launch(idA, done, &problem);
            check(conv->state() == HudAgentState::Launching, "B7-7 第三次：又进「启动中」");
            check(waitUntil([&] { return answered == 3; }) && conv->state() == HudAgentState::Failed &&
                      conv->endLine()->text() ==
                          QCoreApplication::translate("AgentPlayHostImpl", "启动没有完成，原因见任务中心。"),
                  "B7-7 早退一个任务都没建：HUD 显示兜底句", conv->endLine()->text());
        }

        // ---- #315：点 ▷ 直接启动成功也会自动收起正开着的对话浮层；已收起时不顶开 ----
        {
            const int origLaunchMs = hud->launchAutoCollapseMs();
            const int origTaskMs = hud->taskAutoCollapseMs();
            hud->setAutoCollapseMs(120, 240);
            window.showHud();
            settle();
            submitOnHud(hud, QStringLiteral("随便聊聊"));
            check(loopIs(AgentLoop::State::Completed), "315-▷ 前提：对话浮层正开着");
            settle();
            check(hud->belowPanel()->isVisible() && !hud->isConversationCollapsed(),
                  "315-▷ 前提：纯聊天后浮层保持展开");
            const Tasks::TaskId directOk =
                tasks->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA);
            tasks->succeed(directOk);
            settle();
            check(conv->state() == HudAgentState::Done, "315-▷ 直接启动成功：进 Done",
                  QString::number(int(conv->state())));
            check(waitUntil([&] { return !hud->belowPanel()->isVisible() && hud->isConversationCollapsed(); }, 1500),
                  "315-▷ 直接启动成功：停留满 N 后对话浮层自动收起");

            // 已经收起时再直接启动成功，不把旧对话顶开。
            const Tasks::TaskId directOk2 =
                tasks->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA);
            tasks->succeed(directOk2);
            settle();
            check(!hud->belowPanel()->isVisible() && hud->isConversationCollapsed(),
                  "315-▷ 浮层已收起时再直接启动成功：不把旧对话顶开");

            // 风险分级接线：只读（ReadOnly）与联网读（NetworkRead）不收起，写入（Write）与外部 MCP（ExternalMcp）收起。
            const auto runToolTurn = [&](const QString &toolName, const QString &prompt) {
                model->toolNameNext = toolName;
                submitOnHud(hud, prompt);
                return loopIs(AgentLoop::State::Completed);
            };
            check(runToolTurn(QStringLiteral("play.instances"), QStringLiteral("有哪些实例")),
                  "315-风险 ReadOnly：play.instances 回合跑完");
            settle();
            waitUntil([] { return false; }, 360);
            check(!conv->usedTool() && hud->belowPanel()->isVisible() && !hud->isConversationCollapsed(),
                  "315-风险 ReadOnly：只跑只读工具的 Asking 不自动收起");

            check(runToolTurn(QStringLiteral("play.modpackVersions"), QStringLiteral("查版本")),
                  "315-风险 NetworkRead：play.modpackVersions 回合跑完");
            settle();
            waitUntil([] { return false; }, 360);
            check(!conv->usedTool() && hud->belowPanel()->isVisible() && !hud->isConversationCollapsed(),
                  "315-风险 NetworkRead：只跑联网读工具的 Asking 不自动收起");

            check(runToolTurn(QStringLiteral("fs.write"), QStringLiteral("改配置")),
                  "315-风险 Write：fs.write 回合跑完");
            settle();
            check(conv->usedTool(), "315-风险 Write：标记为会改动状态");
            check(waitUntil([&] { return !hud->belowPanel()->isVisible() && hud->isConversationCollapsed(); }, 1500),
                  "315-风险 Write：跑过写入工具的 Asking 停留满 N 后自动收起");

            check(runToolTurn(QStringLiteral("mcp__demo__act"), QStringLiteral("外部工具")),
                  "315-风险 ExternalMcp：mcp 工具回合跑完");
            settle();
            check(conv->usedTool(), "315-风险 ExternalMcp：外部工具按会改算");
            check(waitUntil([&] { return !hud->belowPanel()->isVisible() && hud->isConversationCollapsed(); }, 1500),
                  "315-风险 ExternalMcp：跑过外部 MCP 工具的 Asking 停留满 N 后自动收起");

            hud->setAutoCollapseMs(origLaunchMs, origTaskMs);
        }

        // ================= 单 B：装完之后（#1 / #2 / #4 / #8 / #9 / #11） =================

        // ---- B-1 被「装完就启动」盯着的导入不弹完成弹窗，结果回到对话（#1） ----
        {
            while (overlay->isOpen()) overlay->closeOverlay();
            settle();
            // ① 前提：没被盯着的那一趟照旧弹「整合包已安装」，这条弹窗确实会来。
            bool sawCompletePrompt = false;
            QString completeTitle;
            QObject scopeGuard;
            QTimer::singleShot(50, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) {
                    if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) {
                        completeTitle = title->text();
                    }
                    sawCompletePrompt = true;
                    box->reject();
                }
            });
            QTimer::singleShot(3000, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) box->reject();
            });
            window.simulateModpackImportFinishedForTest(
                idB, QStringLiteral("整合包「B」已安装为实例「%1」。").arg(idB));
            waitUntil([] { return false; }, 300);
            check(sawCompletePrompt && completeTitle == QStringLiteral("整合包已安装"),
                  "B-1 前提：没被「装完就启动」盯着的导入照旧弹「整合包已安装」", completeTitle);

            // ② 被盯着的那一趟：装完不弹，结果由 HUD 和对话说。
            // 次序照真机：装完那一刻先建出启动任务（同一轮里、事件还没跑），导入收尾随后到，
            // 启动任务最后才有结果 —— 收尾那一下正落在「装完就启动那一段」里面。
            const Tasks::TaskId watchedInstall = installTask();  // 里面已经 watch(idA)
            tasks->succeed(watchedInstall);
            const Tasks::TaskId brokenLaunch =
                tasks->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 %1").arg(idA), idA);
            sawCompletePrompt = false;
            completeTitle.clear();
            QTimer::singleShot(50, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) {
                    sawCompletePrompt = true;
                    box->reject();
                }
            });
            window.simulateModpackImportFinishedForTest(
                idA, QStringLiteral("整合包「A」已安装为实例「%1」。").arg(idA));
            waitUntil([] { return false; }, 300);
            check(!sawCompletePrompt,
                  "B-1 被「装完就启动」盯着的导入装完不弹「整合包已安装」（HUD 与对话负责报告）");

            // ③ 那一次启动失败：HUD 会话里多一句结果，原因原样。
            tasks->fail(brokenLaunch, QStringLiteral("找不到可用的 Java 21"));
            settle();
            QString noted;
            for (QLabel *bubble : conv->findChildren<QLabel *>(QStringLiteral("hudAssistantLine"))) {
                if (bubble->text().contains(QStringLiteral("没有启动"))) noted = bubble->text();
            }
            check(noted.contains(QStringLiteral("没有启动")) &&
                      noted.contains(QStringLiteral("找不到可用的 Java 21")),
                  "B-1 启动失败：HUD 会话里多出一条「…已装好，但没有启动：原因」", noted);
        }

        // ---- B-1b 被盯着的导入失败也不弹「导入失败」，原因只到 HUD 和对话（#1） ----
        {
            while (overlay->isOpen()) overlay->closeOverlay();
            window.showHud();
            settle();
            // ① 前提：没被盯着的手工导入照旧弹「导入失败」。
            bool sawFailPrompt = false;
            QString failTitle;
            QObject scopeGuard;
            QTimer::singleShot(50, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) {
                    if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) {
                        failTitle = title->text();
                    }
                    sawFailPrompt = true;
                    box->reject();
                }
            });
            QTimer::singleShot(3000, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) box->reject();
            });
            window.simulateModpackImportFailedForTest(idB, QStringLiteral("磁盘满了"));
            waitUntil([] { return false; }, 300);
            check(sawFailPrompt && failTitle == QStringLiteral("导入失败"),
                  "B-1b 前提：没被盯着的导入失败照旧弹「导入失败」", failTitle);

            // ② 被盯着的那一趟：不弹框，原因进 HUD 的会话（任务中心的记录照旧）。
            const QString reason = QStringLiteral("Java 21 下载失败：连接中断");
            const Tasks::TaskId failedInstall = installTask();  // 里面已经 watch(idA)
            tasks->fail(failedInstall, reason);
            sawFailPrompt = false;
            failTitle.clear();
            QTimer::singleShot(50, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) {
                    sawFailPrompt = true;
                    if (auto *title = box->findChild<QLabel *>(InlineMessageBox::titleLabelName())) {
                        failTitle = title->text();
                    }
                    box->reject();
                }
            });
            window.simulateModpackImportFailedForTest(idA, reason);
            waitUntil([] { return false; }, 300);
            check(!sawFailPrompt, "B-1b 被「装完就启动」盯着的导入失败不弹「导入失败」", failTitle);
            QString failedNote;
            for (QLabel *bubble : conv->findChildren<QLabel *>(QStringLiteral("hudAssistantLine"))) {
                if (bubble->text().contains(QStringLiteral("安装失败"))) failedNote = bubble->text();
            }
            check(failedNote.contains(QStringLiteral("安装失败")) && failedNote.contains(reason),
                  "B-1b 失败原因回到 HUD 会话里，原样带出", failedNote);
        }

        // ---- B-2 装好但没登录：HUD 登录行写「尚未登录账号」+「登录」；账号就绪后收掉（#2 / 2C #3） ----
        {
            window.showHud();
            settle();
            emit after->launchNeedsLogin(idA);
            settle();
            check(!conv->loginRow()->isHidden() &&
                      labelText(conv, QStringLiteral("hudLoginText")) == QStringLiteral("尚未登录账号") &&
                      conv->findChild<QPushButton *>(QStringLiteral("hudLoginButton")) != nullptr,
                  "B-2 装好但没登录：HUD 登录行显示「尚未登录账号」+「登录」",
                  labelText(conv, QStringLiteral("hudLoginText")));
            window.onAccountReady();
            settle();
            check(conv->loginRow()->isHidden(), "B-2 账号就绪之后那一行收掉");
        }

        // ---- 2C-3 装好且内存偏低 + 未登录：内存提示只在对话里出现一次，不在 HUD 收尾行重复 ----
        {
            window.showHud();
            settle();
            const auto countMemoryBubbles = [&] {
                int n = 0;
                for (QLabel *bubble : conv->findChildren<QLabel *>(QStringLiteral("hudAssistantLine"))) {
                    if (bubble->text().contains(QStringLiteral("GB 内存"))) ++n;
                }
                return n;
            };
            const int beforeBubbles = countMemoryBubbles();
            after->setAccountReadyProbe([] { return false; });
            after->setMemoryProbe([](const QString &) {
                PlayAfterInstall::MemoryFacts facts;
                facts.recommendedMb = 8192;
                facts.effectiveMb = 4096;
                facts.autoMemory = false;
                // 本机放不下 8 GB（上限 3200）：走「只提醒、不改设置」那一支，
                // 免得这一格顺手改了测试实例的内存（单 A 的 #2）。
                facts.availableMb = 4000;
                return facts;
            });
            const Tasks::TaskId memInstall = installTask();
            tasks->succeed(memInstall);
            settle();
            const int addedBubbles = countMemoryBubbles() - beforeBubbles;
            const bool endHasMemory =
                !conv->endLine()->isHidden() && conv->endLine()->text().contains(QStringLiteral("GB 内存"));
            check(!endHasMemory && addedBubbles == 1,
                  "2C-3 内存提示只在 HUD 对话区出现一次，不重复出现在收尾行",
                  QStringLiteral("addedBubbles=%1 endHidden=%2 endText=%3")
                      .arg(addedBubbles)
                      .arg(conv->endLine()->isHidden())
                      .arg(conv->endLine()->text()));
            check(!conv->loginRow()->isHidden() &&
                      labelText(conv, QStringLiteral("hudLoginText")) == QStringLiteral("尚未登录账号"),
                  "2C-3 装好未登录流程中登录行写「尚未登录账号」",
                  labelText(conv, QStringLiteral("hudLoginText")));
            after->setAccountReadyProbe([] { return true; });
            after->setMemoryProbe({});
            window.onAccountReady();
            settle();
        }

        // ---- B-4 HUD 被提示撑开之后回得去（#4） ----
        {
            window.showHud();
            settle();
            {
                QObject guard1;
                QTimer::singleShot(50, &guard1, [&] {
                    if (InlineMessageBox *box = promptOn(overlay)) box->reject();
                });
                QTimer::singleShot(3000, &guard1, [&] {
                    if (InlineMessageBox *box = promptOn(overlay)) box->reject();
                });
                InlineMessage::information(overlay, QStringLiteral("b4-probe"), QStringLiteral("body"));
            }
            settle();
            settle();
            check(window.activeSurface() == hud && hud->isVisible() && !window.isVisible(),
                  "B-4 提示收掉之后回到 HUD（不再一去不回）",
                  window.activeSurface() == hud ? QStringLiteral("hud") : QStringLiteral("full"));

            // 用户在提示开着的时候自己切到完整界面：不要把他拉回 HUD。
            window.showHud();
            settle();
            {
                QObject guard2;
                QTimer::singleShot(50, &guard2, [&] {
                    window.expandToFull();
                    if (InlineMessageBox *box = promptOn(overlay)) box->reject();
                });
                QTimer::singleShot(3000, &guard2, [&] {
                    if (InlineMessageBox *box = promptOn(overlay)) box->reject();
                });
                InlineMessage::information(overlay, QStringLiteral("b4-probe-2"), QStringLiteral("body"));
            }
            settle();
            settle();
            check(window.isVisible() && !hud->isVisible() && window.activeSurface() == &window,
                  "B-4 中途自己展开完整界面：提示收掉后停在完整界面",
                  QStringLiteral("window.visible=%1 hud.visible=%2 active=%3")
                      .arg(window.isVisible())
                      .arg(hud->isVisible())
                      .arg(window.activeSurface() == &window ? QStringLiteral("window")
                           : window.activeSurface() == hud   ? QStringLiteral("hud")
                                                             : QStringLiteral("other")));
        }

        // ---- B-9 摆提示之前先收起任务中心（#9） ----
        {
            QObject scopeGuard;
            // 底栏中间那格弹的是 `ActivityPopover`（Qt::Popup 独立窗口），它压在主窗口的提示上面。
            window.expandToFull();
            settle();
            auto *summary = window.findChild<QPushButton *>(MainWindowUI::taskSummaryButtonName());
            check(summary != nullptr, "B-9 前提：底栏中间那格（任务摘要）在");
            if (summary != nullptr) summary->click();
            settle();
            QPointer<QWidget> popover = window.findChild<QWidget *>(ActivityPopover::objectNameValue());
            check(!popover.isNull() && popover->isVisible(), "B-9 前提：任务中心浮动面板开着");
            bool panelHiddenWhilePrompt = false;
            QTimer::singleShot(50, &scopeGuard, [&] {
                panelHiddenWhilePrompt = popover.isNull() || !popover->isVisible();
                if (InlineMessageBox *box = promptOn(overlay)) box->reject();
            });
            QTimer::singleShot(3000, &scopeGuard, [&] {
                if (InlineMessageBox *box = promptOn(overlay)) box->reject();
            });
            InlineMessage::information(overlay, QStringLiteral("b9-probe"), QStringLiteral("body"));
            settle();
            check(panelHiddenWhilePrompt, "B-9 弹提示之前先收起任务中心面板（它压不住提示）");
        }

        // ---- B-8 / B-11 胶囊跟着主页选中项切换；名字用玩家起的那个（#8、#11） ----
        {
            const QString packId = QStringLiteral("ATM10");
            const QString dir = AppPaths::versionDir(packId);
            QDir().mkpath(dir);
            writeFileAt(dir + QLatin1Char('/') + packId + QStringLiteral(".json"),
                        QJsonDocument(QJsonObject{{QStringLiteral("id"), packId},
                                                  {QStringLiteral("type"), QStringLiteral("release")}})
                            .toJson(QJsonDocument::Compact));
            writeFileAt(dir + QLatin1Char('/') + packId + QStringLiteral(".jar"), QByteArrayLiteral("hud-jar"));
            // wtfml.meta 里那三格就是 displayParts() 读的：名字、实际版本、加载器。
            writeFileAt(dir + QStringLiteral("/wtfml.meta"),
                        QJsonDocument(QJsonObject{{QStringLiteral("name"), packId},
                                                  {QStringLiteral("realVersion"), QStringLiteral("1.21.1")},
                                                  {QStringLiteral("loaderName"), QStringLiteral("NeoForge")}})
                            .toJson(QJsonDocument::Compact));
            window.refreshInstalledVersionsForTest();
            settle();

            auto *page = window.findChild<AgentPage *>(QStringLiteral("agentPage"));
            auto *chip = page == nullptr ? nullptr
                                         : page->findChild<QLabel *>(QStringLiteral("agentInstanceValue"));
            QComboBox *home = window.ui()->getInstalledVersionCombo();
            check(chip != nullptr && home != nullptr && home->findData(packId) >= 0,
                  "B-8 前提：实例胶囊、主页下拉框、新实例都在");
            if (chip != nullptr && home != nullptr && home->findData(packId) >= 0) {
                home->setCurrentIndex(home->findData(idA));
                settle();
                const QString chipBefore = chip->text();
                home->setCurrentIndex(home->findData(packId));
                settle();
                check(chip->text() == packId && chipBefore != chip->text(),
                      "B-11 主页选中项一换，胶囊就跟着换（不用重进页面）",
                      chipBefore + QStringLiteral(" → ") + chip->text());
                check(chip->text() == packId,
                      "B-8 智能体侧的实例名就是玩家起的「ATM10」，不带「-1.21.1-NeoForge」",
                      chip->text());
                // 收尾：把主页选中项放回原来那个实例，再删掉临时实例。
                home->setCurrentIndex(home->findData(idA));
                settle();
            }
            QDir(AppPaths::versionDir(packId)).removeRecursively();
            window.refreshInstalledVersionsForTest();
            settle();
        }

        launch->setStartingForTest(false);
    }

    runGameAskChecks(window);

    window.expandToFull();
    settle();
    check(startupNetwork.hits.value(QStringLiteral("/version_manifest_v2.json")) > 0,
          "#521 窗口启动时从本机模拟服务获取版本列表");
    return 0;
}
