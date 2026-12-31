#pragma once
// 智能体页真窗口样张（--agent-shots，#280 C1-2）：无会话空状态、急救进行中且 Auto-safe 已开、
// 崩溃转发后的「是否开启 Auto-safe」确认框、计划审批卡（带「执行时单独确认」）、
// 「从快照恢复…」里智能体修复前备份一行与点开后的还原确认框。
// 会话、计划与备份都是写进隔离目录的演示数据，模型是不收尾的假客户端，不发请求。开发工具，不进启动器。
// 环境变量 WTFML_SHOT_FILTER 只拍文件名含这段的；WTFML_SHOT_LANG=en 时文件名带 -en。
#include "DesktopDesignShots.hpp"
#include "ActivityPopover.hpp"
#include "AgentApprovalCard.hpp"
#include "AgentPage.hpp"
#include "AgentSecretEdit.hpp"
#include "AgentSettingsPage.hpp"
#include "InlineMessage.hpp"
#include "MainWindowPageLayout.hpp"
#include "OverlayHost.hpp"
#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/AgentController.hpp"
#include "controllers/BackupController.hpp"
#include "download/ModDependencies.hpp"

#include <QEnterEvent>
#include <QHoverEvent>
#include <QJsonArray>
#include <QLocale>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QToolButton>

namespace AgentShots {

struct Shot {
    QString file;
    QString theme;
    std::function<QWidget *(MainWindow &)> setup;
};

inline void prepareController(MainWindow &w, bool streaming) {
    AgentController *controller = w.agentController();
    if (streaming) controller->setModelClientForTest(new DesignShots::StreamingAgentClient(&w));
    AgentProviderProfile profile;
    profile.id = QStringLiteral("shot");
    profile.name = QStringLiteral("示例服务");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("example-model");
    controller->applyProfileForTest(profile, QStringLiteral("sk-example"));
}

/// 空状态与计划卡走页面直灌（和设计稿对照同一路），再把两颗胶囊按主界面的样子摆出来。
inline AgentPage *seededPage(MainWindow &w, const QString &state) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    auto *page = w.findChild<AgentPage *>();
    if (page == nullptr) return nullptr;
    DesignShots::seedAgent(*page, state);
    page->setWorkflowStatus(QString());
    page->setPermissionMode(QStringLiteral("auto"));
    page->setStrictEgressHint(false);
    page->setReasoningLevels({{QString(), QCoreApplication::translate("AgentController", "不发送")},
                              {QStringLiteral("low"), QCoreApplication::translate("AgentController", "低")}},
                             QString());
    return page;
}

inline QWidget *emptyState(MainWindow &w) {
    seededPage(w, QStringLiteral("empty"));
    return &w;
}

/// 急救进行中：走真控制器（askAboutCrash 另起急救会话），再点开 Auto-safe。
inline QWidget *rescueRunning(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    prepareController(w, true);
    if (auto *page = w.findChild<AgentPage *>()) page->setStrictEgressHint(false);  // 底栏样张点亮过
    const QVariant suppressed = qApp->property("wtfml.suppressAgentPrompt");
    qApp->setProperty("wtfml.suppressAgentPrompt", true);
    w.agentController()->askAboutCrash(QStringLiteral("实例：机械动力 Create\n退出码：0xC0000005（内存访问冲突）"),
                                       QStringLiteral("create"));
    qApp->setProperty("wtfml.suppressAgentPrompt", suppressed);
    w.agentController()->setPermissionMode(AgentPermissionMode::Auto);
    return &w;
}

/// #317 E5 样张 1：智能体页输入框，默认档（自动审批）。
inline QWidget *e5ComposerDefault(MainWindow &w) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page != nullptr) {
        page->setPermissionMode(QStringLiteral("auto"));
        page->setReasoningLevels({}, QString());
    }
    return &w;
}

/// #317 E5 样张 2：权限档下拉菜单展开。
inline QWidget *e5PermissionMenu(MainWindow &w) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page != nullptr) {
        page->setPermissionMode(QStringLiteral("auto"));
        page->setReasoningLevels({}, QString());
        QTimer::singleShot(500, page, [page] { page->openPermissionMenu(); });
    }
    return &w;
}

/// #317 E5 样张 3：会话里有一张「已自动执行」卡。
inline QWidget *e5AutoExecutedCard(MainWindow &w) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page != nullptr) {
        page->setPermissionMode(QStringLiteral("full"));
        page->setReasoningLevels({}, QString());
        AgentView::AutoExecutedCard card;
        card.id = QStringLiteral("shot-e5-auto-1");
        card.toolName = QStringLiteral("repair.finish");
        card.displayName = QStringLiteral("提交修复修改");
        card.summary = QStringLiteral("已将隔离副本中验证通过的 2 处配置修改应用到原实例，写前已自动备份。");
        card.undoLabel = QStringLiteral("还原");
        card.canUndo = true;
        page->upsertAutoExecutedCard(card);
    }
    return &w;
}

/// 输入框底栏：权限档 + 思考档 + 「严格外发已开」同时在，按给定窗口大小拍；@p menu 为真展开思考档菜单。
inline QWidget *composerBar(MainWindow &w, const QSize &size, bool menu) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    page->hideApproval();
    page->setPermissionMode(QStringLiteral("full"));
    page->setStrictEgressHint(true);
    page->setReasoningLevels({{QString(), QCoreApplication::translate("AgentController", "不发送")},
                              {QStringLiteral("low"), QCoreApplication::translate("AgentController", "低")},
                              {QStringLiteral("medium"), QCoreApplication::translate("AgentController", "中")},
                              {QStringLiteral("high"), QCoreApplication::translate("AgentController", "高")}},
                             QStringLiteral("high"));
    // run() 在 0 与 300ms 各摆一次 1280×800，改尺寸要排在它们之后。
    QTimer::singleShot(600, &w, [&w, size] { w.resize(size); });
    if (menu) QTimer::singleShot(900, page, [page] { page->openReasoningMenu(); });
    return &w;
}

/// 崩溃转发后的确认框：askAboutCrash 卡在询问框的嵌套事件循环里，排到下一拍调（同 i141）。
inline QWidget *crashPrompt(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    QTimer::singleShot(0, &w, [&w] {
        prepareController(w, true);
        const QVariant suppressed = qApp->property("wtfml.suppressAgentPrompt");
        qunsetenv("WTFML_SUPPRESS_AGENT_PROMPT");
        qApp->setProperty("wtfml.suppressAgentPrompt", false);
        w.agentController()->askAboutCrash(QStringLiteral("实例：机械动力 Create\n退出码：0xC0000005（内存访问冲突）"),
                                           QStringLiteral("create"));
        qApp->setProperty("wtfml.suppressAgentPrompt", suppressed);
    });
    return &w;
}

/// 计划审批卡：步骤是演示数据，逐次确认标记走真的 alwaysConfirm。
inline QWidget *planCard(MainWindow &w) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    struct Step {
        const char *tool;
        const char *reason;
        QJsonObject arguments;
    };
    // 步骤说明是模型写的文字；英文样张里换成英文演示句。
    const bool en = qgetenv("WTFML_SHOT_LANG") == "en";
    const auto pick = [en](const char *zh, const char *english) { return en ? english : zh; };
    const QList<Step> steps{
        {"repair.begin", pick("复制实例到隔离工作区", "Copy the instance into an isolated workspace"), {}},
        {"fs.write", pick("把光影配置里的分辨率调回默认", "Reset the shader resolution to default"),
         {{"path", "config/iris.properties"}}},
        {"settings.set", pick("去掉导致崩溃的 JVM 参数", "Remove the JVM argument that causes the crash"),
         {{"key", "args.extraJvm"}, {"value", "-Xmx4G"}}},
        {"loader.install", pick("补装缺失的 Fabric Loader", "Install the missing Fabric Loader"), {{"loader", "fabric"}}},
        {"repair.verify", pick("测试启动并检查日志", "Test launch and check the log"), {}},
    };
    const QString goal = en ? QStringLiteral("Fix the startup crash caused by the shader pack")
                            : QStringLiteral("修复光影包导致的启动崩溃");
    QString preview = (en ? QStringLiteral("Goal: ") : QStringLiteral("目标：")) + goal + QLatin1Char(10);
    QJsonArray confirm;
    QJsonArray planSteps;
    int index = 1;
    for (const Step &step : steps) {
        preview += QStringLiteral("%1. %2 — %3\n").arg(index++).arg(QString::fromLatin1(step.tool),
                                                                    QString::fromUtf8(step.reason));
        if (!step.arguments.isEmpty())
            preview += QString::fromUtf8(QJsonDocument(step.arguments).toJson(QJsonDocument::Compact)) + QLatin1Char('\n');
        Agent::ToolCall call;
        call.name = QString::fromLatin1(step.tool);
        call.arguments = step.arguments;
        confirm.append(AgentApprovalPolicy::alwaysConfirm(call));
        planSteps.append(
            QJsonObject{{QStringLiteral("tool"), call.name},
                        {QStringLiteral("arguments"), step.arguments},
                        {QStringLiteral("reason"), QString::fromUtf8(step.reason)},
                        {QStringLiteral("verify"), call.name == QLatin1String("repair.verify")}});
    }
    const QJsonObject plan{{QStringLiteral("goal"), goal}, {QStringLiteral("steps"), planSteps}};
    page->showApproval(QJsonObject{
        {QStringLiteral("approvalId"), QStringLiteral("plan-demo")},
        {QStringLiteral("displayName"),
         QCoreApplication::translate("AgentWorkflowEngine", "修复计划")},
        {QStringLiteral("target"), QStringLiteral("机械动力 Create")},
        {QStringLiteral("summary"), goal},
        {QStringLiteral("preview"), preview.trimmed()},
        {QStringLiteral("backupHint"),
         QCoreApplication::translate(
             "AgentWorkflowEngine",
             "开启 Auto-safe 后，授权范围内的步骤自动执行。其他操作仍受权限和审批限制。")},
        {QStringLiteral("egress"),
         QJsonObject{{QStringLiteral("kind"), QStringLiteral("workflow-plan")},
                     {QStringLiteral("reason"),
                      QCoreApplication::translate("AgentWorkflowEngine", "计划不含文件内容")}}},
        {QStringLiteral("confirmEachTime"), confirm},
        {QStringLiteral("plan"), plan}});
    return &w;
}

/// 审批卡六种样子（#209）：单步写入、修复计划、平台查询首次确认、联网来源、play「安装并启动」、
/// 安装资源（带前置行）。
/// 请求走真的 AgentApprovalPolicy::request（档位字段与真卡一致），文字是演示数据。
inline QWidget *approvalCard(MainWindow &w, const QString &kind) {
    if (kind == QLatin1String("plan")) return planCard(w);
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    const auto egress = [](const char *kindKey, const QString &reason) {
        return QJsonObject{{QStringLiteral("kind"), QString::fromLatin1(kindKey)},
                           {QStringLiteral("decision"), QStringLiteral("confirm")},
                           {QStringLiteral("reason"), reason}};
    };
    QJsonObject request;
    if (kind == QLatin1String("write")) {
        request = AgentApprovalPolicy::request(
            QStringLiteral("fs.write"), QStringLiteral("写入文件"),
            QStringLiteral("config/iris.properties"),
            QStringLiteral("写入 config/iris.properties（58 → 51 字节）"), QString(),
            QStringLiteral("--- 当前内容\n+++ 写入内容\n- shaderPack=Complementary\n- "
                           "maxShadowRenderDistance=32\n"
                           "+ shaderPack=\n+ maxShadowRenderDistance=12"),
            QCoreApplication::translate(
                "AgentFileToolEngine",
                "写入前会先备份，可在实例设置「备份与操作」页的「从快照恢复…」中还原。"),
            egress("local", QCoreApplication::translate(
                                      "AgentEgressPolicy", "需逐次确认；确认后仅发送脱敏片段。")));
    } else if (kind == QLatin1String("platform")) {
        request = AgentApprovalPolicy::request(
            QStringLiteral("mods.analyzeCompatibility"), QStringLiteral("模组兼容性分析"),
            QStringLiteral("机械动力 Create"),
            QStringLiteral("分析模组兼容性：212 个文件（1.20.1 Forge）"),
            QStringLiteral("先在本地读取每个 JAR 的声明（不联网）；平台查询仅发送 "
                           "SHA-1，不发送文件名，结果按哈希缓存。"
                           "使用 offline=true / platform=false "
                           "可仅做本地分析。确认后，本会话内的平台查询不再询问。"),
            QString(), QStringLiteral("平台查询仅发送 SHA-1；本地分析不写入文件。"),
            egress("platform-query",
                   QStringLiteral("向 Modrinth 发送 212 个模组文件的 SHA-1，不发送文件名")));
    } else if (kind == QLatin1String("web")) {
        request = AgentApprovalPolicy::request(
            QStringLiteral("web.fetch"), QStringLiteral("抓取网页"),
            QStringLiteral("www.curseforge.com"),
            QStringLiteral(
                "抓取网页：https://www.curseforge.com/minecraft/mc-mods/iris-shaders/files"),
            QStringLiteral("https://www.curseforge.com/minecraft/mc-mods/iris-shaders/files"),
            QString(), QStringLiteral("仅连接公网地址，不跟随至内网；结果按不可信内容处理。"),
            egress("web", QStringLiteral("请求将发送至第三方站点 www.curseforge.com")));
    } else if (kind == QLatin1String("install")) {
        const auto tr = [](const char *text) {
            return QCoreApplication::translate("AgentLauncherTools", text);
        };
        const auto row = [](const char *key, const QString &label, const QString &value) {
            return QJsonObject{{QStringLiteral("key"), QString::fromLatin1(key)},
                               {QStringLiteral("label"), label},
                               {QStringLiteral("value"), value}};
        };
        request = AgentApprovalPolicy::request(
            QStringLiteral("resources.install"), tr("安装资源"), QString(),
            tr("将「%1」%2 安装到「%3」。")
                .arg(QStringLiteral("Iris Shaders"), QStringLiteral("1.7.2+1.20.1"),
                     QStringLiteral("机械动力 Create")),
            QString(), QString(), tr("只新增文件，不覆盖已有文件；安装后可撤销。"),
            QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                        {QStringLiteral("decision"), QStringLiteral("auto")},
                        {QStringLiteral("reason"), tr("安装只写本机目录")}});
        request.insert(QStringLiteral("approveText"), tr("安装"));
        request.insert(QStringLiteral("denyText"), tr("取消"));
        request.insert(
            QStringLiteral("rows"),
            QJsonArray{row("kind", tr("类型"), QStringLiteral("模组")),
                       row("version", tr("版本"), QStringLiteral("1.7.2+1.20.1")),
                       row("dependencies", tr("前置"),
                           QStringLiteral("Sodium 0.5.8、Fabric API 0.92.2")),
                       row("size", tr("下载大小"), QLocale().formattedDataSize(4830000)),
                       row("source", tr("来源"), QStringLiteral("Modrinth"))});
    } else {
        request = QJsonObject{
            {QStringLiteral("play"),
             QJsonObject{
                 {QStringLiteral("instanceName"), QStringLiteral("机械动力：飞升之上")},
                 {QStringLiteral("minecraftVersion"), QStringLiteral("1.18.2")},
                 {QStringLiteral("loader"),
                  QJsonObject{{QStringLiteral("type"), QStringLiteral("Forge")},
                              {QStringLiteral("version"), QStringLiteral("40.2.4")}}},
                 {QStringLiteral("modpack"), QStringLiteral("Create: Above and Beyond 1.3")},
                 {QStringLiteral("source"), QStringLiteral("CurseForge")},
                 {QStringLiteral("downloadSize"), 412000000.0}}}};
    }
    request.insert(QStringLiteral("approvalId"), QStringLiteral("approval-") + kind);
    page->showApproval(request);
    return &w;
}

inline void seedRepairBackup() {
    static bool done = false;
    if (done) return;
    done = true;
    QString id, problem;
    const QList<BackupFiles::FilePayload> files{
        {QStringLiteral("config/iris.properties"), QByteArray("shaderPack=Complementary\n")},
        {QStringLiteral("options.txt"), QByteArray("renderDistance:12\n")}};
    const QJsonArray settings{QJsonObject{{QStringLiteral("key"), QStringLiteral("args.extraJvm")},
                                          {QStringLiteral("old"), QStringLiteral("-Xmx4G")},
                                          {QStringLiteral("new"), QStringLiteral("-Xmx1G")}}};
    AgentBackups::write(QString(AgentBackups::kTriggerRepair), QStringLiteral("create"), QStringLiteral("demo"),
                        QStringLiteral("光影包开了就闪退"), QString(), files, &id, nullptr, &problem,
                        {QStringLiteral("mods/fix.jar")}, settings, QStringLiteral("tx-demo"));
}

inline void seedInstallBackup() {
    static bool done = false;
    if (done) return;
    done = true;
    QString id, problem;
    AgentBackups::writeResourceInstall(
        QStringLiteral("spring"), QStringLiteral("demo-install"), QStringLiteral("装钠模组"),
        QStringLiteral("Sodium"),
        {QStringLiteral("mods/sodium-fabric-0.6.5.jar"), QStringLiteral("mods/fabric-api-0.114.0.jar")},
        {{QStringLiteral("mods/sodium-fabric-0.6.5.jar"), QStringLiteral("0123456789abcdef0123456789abcdef01234567")},
         {QStringLiteral("mods/fabric-api-0.114.0.jar"), QStringLiteral("fedcba9876543210fedcba9876543210fedcba98")}},
        &id, &problem);
}

/// 点掉当前提示框的默认（没有默认就第一颗）按钮。
inline void clickPrompt(MainWindow &w) {
    for (auto *box : w.ui()->overlay()->findChildren<InlineMessageBox *>()) {
        if (box->isHidden()) continue;
        const auto buttons = box->findChildren<QPushButton *>();
        QPushButton *pick = buttons.isEmpty() ? nullptr : buttons.first();
        for (QPushButton *b : buttons) if (b->isDefault()) pick = b;
        if (pick != nullptr) pick->click();
        return;
    }
}

/// 「从快照恢复…」：@p confirm 为假拍选择框；为真先点掉选择框，再拍点开后的还原确认框。
inline QWidget *restorePicker(MainWindow &w, bool confirm) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    DesignShots::seedHome(w);
    seedRepairBackup();
    QTimer::singleShot(0, &w, [&w, confirm] {
        if (confirm) QTimer::singleShot(500, &w, [&w] { clickPrompt(w); });
        if (auto *backup = w.findChild<BackupController *>()) backup->restoreInstance(QStringLiteral("create"));
    });
    return &w;
}

/// 「从快照恢复…」：撤销智能体安装（D2-4a）。
inline QWidget *installUndoPicker(MainWindow &w, bool confirm) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    DesignShots::seedHome(w);
    seedInstallBackup();
    QTimer::singleShot(0, &w, [&w, confirm] {
        if (confirm) QTimer::singleShot(500, &w, [&w] { clickPrompt(w); });
        if (auto *backup = w.findChild<BackupController *>()) backup->restoreInstance(QStringLiteral("spring"));
    });
    return &w;
}

inline void simulateHover(QWidget *widget) {
    if (widget == nullptr) return;
    widget->setAttribute(Qt::WA_UnderMouse, true);
    const QPointF center(widget->rect().center());
    const QPointF global(widget->mapToGlobal(widget->rect().center()));
    QEnterEvent enter(center, center, global);
    QApplication::sendEvent(widget, &enter);
    QHoverEvent hover(QEvent::HoverEnter, center, global, QPointF(-1, -1));
    QApplication::sendEvent(widget, &hover);
    widget->update();
}

/// #525 界面小修样张：思考过程（悬停/展开）与工具卡详情（悬停/展开）。
inline QWidget *hudFixAgentToggle(MainWindow &w, bool toolCard, bool expanded) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    page->hideApproval();
    AgentView::Message ask;
    ask.id = QStringLiteral("fix-m1");
    ask.user = true;
    ask.content = QStringLiteral("我想玩 ATM10");
    AgentView::Message answer;
    answer.id = QStringLiteral("fix-m2");
    answer.reasoning = QStringLiteral(
        "先查已安装实例列表，确认本机没有 ATM10。接着在 CurseForge 搜索 All the Mods 10，拉取最新正式版 8.6 并核对加载器 NeoForge 21.1.266 与 Minecraft 1.21.1。");
    answer.content = QStringLiteral("已找到 All the Mods 10（ATM10）8.6，准备安装并启动。");
    page->setMessages({ask, answer});
    AgentView::ToolCard card;
    card.id = QStringLiteral("fix-t1");
    card.title = QStringLiteral("查看整合包版本");
    card.summary = QStringLiteral("CurseForge · 49 个版本");
    card.detail = QStringLiteral("All the Mods 10 - 8.6 · 1.21.1 · NeoForge · 196.3 MB");
    card.status = AgentView::ToolCardStatus::Done;
    page->setToolCards({card});
    page->showEmptyState(false);
    QTimer::singleShot(450, &w, [page, toolCard, expanded] {
        const QString name = toolCard ? QStringLiteral("agentToolToggle")
                                      : QStringLiteral("agentReasoningToggle");
        for (auto *btn : page->findChildren<QToolButton *>(name)) {
            if (!btn->isVisible()) continue;
            if (expanded) {
                btn->setChecked(true);
            } else {
                btn->setChecked(false);
                simulateHover(btn);
            }
            break;
        }
    });
    return &w;
}

/// #525 界面小修样张：智能体设置「诊断」分组。
inline QWidget *hudFixSettingsDiag(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    w.agentController()->openSettingsFromHud();
    QTimer::singleShot(450, &w, [&w] {
        if (auto *settings = w.ui()->overlay()->findChild<AgentSettingsPage *>()) {
            if (auto *scroll = settings->findChild<QScrollArea *>()) {
                if (auto *diag = settings->findChild<QWidget *>(QStringLiteral("agentRepairCasesToggle"))) {
                    scroll->ensureWidgetVisible(diag, 0, 80);
                } else if (QScrollBar *bar = scroll->verticalScrollBar()) {
                    bar->setValue(bar->maximum());
                }
            }
        }
    });
    return &w;
}

/// #525 界面小修样张：任务中心两条模组更新检查（同一实例）。
inline QWidget *hudFixTaskCenter(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    w.ui()->overlay()->evict();
    if (auto *activity = w.findChild<ActivityCenterController *>()) {
        activity->tasks()->clearFinished();
        const QString instanceId = QStringLiteral("Hyperlands 26.2 client");
        const QString title = QCoreApplication::translate("MainWindow", "模组更新检查 / %1").arg(instanceId);
        const auto t1 = activity->begin(Tasks::TaskKind::UpdateCheck, title, instanceId);
        activity->tasks()->succeed(t1, ModDependencies::updateSummaryText(124, 53) +
                                           QStringLiteral("1 个模组未能检查。\nFoo：无法获取版本列表。"));
        const auto t2 = activity->begin(Tasks::TaskKind::UpdateCheck, title, instanceId);
        activity->tasks()->succeed(t2, ModDependencies::updateSummaryText(124, 54) +
                                           QStringLiteral("1 个模组未能检查。\nBar：无法获取版本列表。"));
    }
    QTimer::singleShot(250, &w, [&w] {
        if (auto *s = w.ui()->getTaskSummaryButton()) s->click();
        QTimer::singleShot(250, &w, [&w] {
            ActivityPopover::openAllIn(&w);
            if (QWidget *p = w.findChild<QWidget *>(ActivityPopover::objectNameValue()); p && p->isVisible())
                p->close();
        });
    });
    return &w;
}

/// #525 R2 对照样张：日志筛选钮悬停一颗已勾选的。
inline QWidget *hudFixR2GameLogHover(MainWindow &w) {
    Q_UNUSED(w);
    auto *log = new GameLogWindow(QStringLiteral("春日生存"), nullptr);
    log->appendText(QStringLiteral(
        "[12:00:01] [main/DEBUG]: Resolving mixin targets for 42 mods\n"
        "[12:00:02] [main/INFO]: Loading Minecraft 1.21.4 with Fabric Loader 0.16.9\n"
        "[12:00:03] [main/WARN]: Mod sodium uses a deprecated mixin config\n"
        "[12:00:05] [Render thread/ERROR]: Failed to load texture minecraft:textures/misc/unknown.png\n"
        "[12:00:07] [Render thread/FATAL]: Uncaught exception in render loop\n"));
    log->resize(960, 600);
    log->show();
    QTimer::singleShot(450, log, [log] {
        if (auto *btn = log->getFilterButton(GameLogWindow::LogLevel::Error)) {
            if (!btn->isChecked()) btn->setChecked(true);
            simulateHover(btn);
        }
    });
    return log;
}

/// #525 R2 对照样张：模组列表行尾图标与页眉文件夹钮同时悬停（顺带打印两处 sizeHint 供回归断言核对）。
inline QWidget *hudFixR2ModsRowFolderHover(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    w.ui()->overlay()->evict();
    DesignShots::seedHome(w);
    const QString mods = AppPaths::versionDir(QStringLiteral("create")) + QStringLiteral("/mods/");
    QDir().mkpath(mods);
    for (const char *name : {"appleskin-forge-2.5.1.jar", "create-1.20.1-0.5.1.f.jar",
                             "jei-1.20.1-forge-15.3.0.4.jar", "journeymap-5.9.18.jar"}) {
        QFile file(mods + QLatin1String(name));
        if (!file.exists() && file.open(QIODevice::WriteOnly)) file.write("stub");
    }
    QMetaObject::invokeMethod(&w, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                              Q_ARG(QString, QStringLiteral("mod")));
    QTimer::singleShot(500, &w, [&w] {
        InstanceSettingsDialog *dialog = nullptr;
        for (auto *one : w.findChildren<InstanceSettingsDialog *>())
            if (one->isVisible()) dialog = one;
        if (dialog == nullptr) return;
        QToolButton *folder = dialog->findChild<QToolButton *>(QStringLiteral("instanceHeaderFolder"));
        simulateHover(folder);
        InstanceFilesPage *files = dialog->filesPage(QStringLiteral("mod"));
        if (files != nullptr && files->list() != nullptr && files->list()->count() > 0) {
            const QRect delRect = files->rowActionRect(0, InstanceFilesPage::RowAction::Delete);
            const QPoint center = delRect.center();
            QWidget *vp = files->list()->viewport();
            QMouseEvent move(QEvent::MouseMove, QPointF(center), QPointF(vp->mapToGlobal(center)),
                             Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(vp, &move);
            vp->update();
            const QSize probe = delRect.size();
            const QSize folderHint = folder != nullptr ? folder->sizeHint() : QSize();
            std::fprintf(stdout, "R2_SIZEHINT m_buttonProbe=%dx%d instanceHeaderFolder=%dx%d\n",
                         probe.width(), probe.height(), folderHint.width(), folderHint.height());
            std::fflush(stdout);
        }
    });
    return &w;
}

/// #525 R2 对照样张：智能体设置顶部的密钥眼睛钮（悬停 / 勾选）。
inline QWidget *hudFixR2SecretEye(MainWindow &w, bool checked) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    prepareController(w, false);
    w.agentController()->openSettingsFromHud();
    QTimer::singleShot(450, &w, [&w, checked] {
        if (auto *settings = w.ui()->overlay()->findChild<AgentSettingsPage *>()) {
            if (auto *scroll = settings->findChild<QScrollArea *>()) {
                if (QScrollBar *bar = scroll->verticalScrollBar()) bar->setValue(0);
            }
            if (auto *secret = settings->findChild<AgentSecretEdit *>()) {
                secret->setText(QStringLiteral("sk-demo-525-visible-key"));
                if (QToolButton *eye = secret->revealButton()) {
                    eye->setChecked(checked);
                    if (!checked) simulateHover(eye);
                }
            }
        }
    });
    return &w;
}

/// #525 R2 对照样张：「更改图标」浮层展开，含选中态与悬停态。
inline QWidget *hudFixR2IconPicker(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    w.ui()->overlay()->evict();
    DesignShots::seedHome(w);
    QMetaObject::invokeMethod(&w, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                              Q_ARG(QString, InstanceSettingsDialog::overviewCategoryKey()));
    QTimer::singleShot(450, &w, [&w] {
        InstanceSettingsDialog *dialog = nullptr;
        for (auto *one : w.findChildren<InstanceSettingsDialog *>())
            if (one->isVisible()) dialog = one;
        if (dialog == nullptr) return;
        if (auto *change = dialog->findChild<QAbstractButton *>(InstanceSettingsDialog::changeIconButtonName()))
            change->click();
        QTimer::singleShot(200, &w, [dialog] {
            if (auto *btn0 = dialog->findChild<QToolButton *>(InstanceSettingsDialog::iconCandidateButtonName(0)))
                btn0->setChecked(true);
            if (auto *btn1 = dialog->findChild<QToolButton *>(InstanceSettingsDialog::iconCandidateButtonName(1)))
                simulateHover(btn1);
        });
    });
    return &w;
}

/// #525 R2 对照样张：智能体会话搜索框（有文字、清除钮悬停）。
inline QWidget *hudFixR2SearchClearHover(MainWindow &w) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    QTimer::singleShot(450, &w, [page] {
        page->openSessionDrawer();
        if (auto *search = page->findChild<QLineEdit *>(QStringLiteral("agentSessionSearch"))) {
            search->setText(QStringLiteral("光影"));
            QApplication::processEvents();
            QToolButton *clearBtn = nullptr;
            for (auto *btn : search->findChildren<QToolButton *>()) {
                if (!btn->isVisible()) continue;
                if (clearBtn == nullptr || btn->geometry().right() > clearBtn->geometry().right()) clearBtn = btn;
            }
            simulateHover(clearBtn);
        }
    });
    return &w;
}

/// #535 单 I 对照样张：工具卡展开详情（原始数据收起 / 原始数据展开），会话标题与对话一致。
inline QWidget *hudFixIToolRaw(MainWindow &w, bool expandRaw) {
    AgentPage *page = seededPage(w, QStringLiteral("chat"));
    if (page == nullptr) return &w;
    page->hideApproval();
    page->setTitle(QStringLiteral("安装 ATM10"));
    AgentView::Message ask;
    ask.id = QStringLiteral("i-m1");
    ask.user = true;
    ask.content = QStringLiteral("我想玩 ATM10");
    AgentView::Message answer;
    answer.id = QStringLiteral("i-m2");
    answer.content = QStringLiteral("已找到 All the Mods 10（ATM10）8.6，准备安装并启动。");
    page->setMessages({ask, answer});
    AgentView::ToolCard card;
    card.id = QStringLiteral("i-t1");
    card.title = QStringLiteral("查看整合包版本");
    card.summary = QStringLiteral("CurseForge · 49 个版本");
    card.detail = QStringLiteral(
        "All the Mods 10 - 8.6 · 2026-11-14 · 196.3 MB\n"
        "All the Mods 10 - 8.5 · 2026-11-02 · 195.8 MB\n"
        "共 49 个版本");
    card.rawDetail = QStringLiteral(
        "{\n"
        "  \"source\": \"curseforge\",\n"
        "  \"projectId\": \"925200\",\n"
        "  \"count\": 49,\n"
        "  \"versions\": [\n"
        "    {\n"
        "      \"name\": \"All the Mods 10 - 8.6\",\n"
        "      \"gameVersion\": \"1.21.1\",\n"
        "      \"loader\": \"NeoForge\",\n"
        "      \"fileSize\": 205884168,\n"
        "      \"datePublished\": \"2026-11-14T18:22:00Z\"\n"
        "    }\n"
        "  ]\n"
        "}");
    card.status = AgentView::ToolCardStatus::Done;
    page->setToolCards({card});
    page->showEmptyState(false);
    QTimer::singleShot(450, &w, [page, expandRaw] {
        for (auto *btn : page->findChildren<QToolButton *>(QStringLiteral("agentToolToggle"))) {
            if (!btn->isVisible()) continue;
            btn->setChecked(true);
            break;
        }
        if (expandRaw) {
            QApplication::processEvents();
            for (auto *rawBtn : page->findChildren<QToolButton *>(QStringLiteral("agentToolRawToggle"))) {
                if (!rawBtn->isVisible()) continue;
                rawBtn->setChecked(true);
                break;
            }
        }
    });
    return &w;
}

inline QList<Shot> shots() {
    QList<Shot> list;
    const QString lang = qgetenv("WTFML_SHOT_LANG") == "en" ? QStringLiteral("-en") : QString();
    const bool en = !lang.isEmpty();
    const auto suffix = [&lang](const QString &theme) {
        return QLatin1Char('-') + (theme == QLatin1String("dark") ? QStringLiteral("dark") : QStringLiteral("light")) + lang +
               QStringLiteral(".png");
    };
    // 英文只拍浅色。走真控制器的两张（急救进行中、崩溃确认框）留到最后：假模型一直在往页面里吐字，
    // 不能让它污染前面直灌页面的几张。
    for (const QString theme : {QStringLiteral("emerald"), QStringLiteral("dark")}) {
        if (en && theme == QLatin1String("dark")) continue;
        if (!en) list.append({"1-empty" + suffix(theme), theme, emptyState});
        list.append({"4-plan-card" + suffix(theme), theme, planCard});
        list.append({"5a-restore-picker" + suffix(theme), theme, [](MainWindow &w) { return restorePicker(w, false); }});
        list.append({"5b-restore-confirm" + suffix(theme), theme, [](MainWindow &w) { return restorePicker(w, true); }});
        list.append({"6a-install-undo-picker" + suffix(theme), theme, [](MainWindow &w) { return installUndoPicker(w, false); }});
        list.append({"6b-install-undo-confirm" + suffix(theme), theme, [](MainWindow &w) { return installUndoPicker(w, true); }});
    }
    // 审批卡六种（#209）：浅、深各一张；单步写入另拍落日海崖，三套主题齐。
    if (!en) {
        for (const QString theme :
             {QStringLiteral("emerald"), QStringLiteral("dark"), QStringLiteral("ocean")}) {
            for (const QString kind :
                 {QStringLiteral("write"), QStringLiteral("plan"), QStringLiteral("platform"),
                  QStringLiteral("web"), QStringLiteral("play"), QStringLiteral("install")}) {
                if (theme == QLatin1String("ocean") && kind != QLatin1String("write")) continue;
                list.append(
                    {"6-approval-" + kind + QLatin1Char('-') + theme + QStringLiteral(".png"),
                     theme, [kind](MainWindow &w) { return approvalCard(w, kind); }});
            }
        }
    }
    // 输入框底栏：默认与最小窗口，中英文、深浅色都拍。
    for (const QString theme : {QStringLiteral("emerald"), QStringLiteral("dark")}) {
        using namespace MainWindowPageLayout;
        for (const QSize size : {QSize(kMainWindowDefaultWidth, kMainWindowDefaultHeight),
                                 QSize(kMainWindowMinWidth, kMainWindowMinHeight)}) {
            list.append({QStringLiteral("8-composer-%1").arg(size.width()) + suffix(theme), theme,
                         [size](MainWindow &w) { return composerBar(w, size, false); }});
        }
        list.append({"8-composer-reasoning-menu" + suffix(theme), theme, [](MainWindow &w) {
                         return composerBar(w, QSize(kMainWindowDefaultWidth, kMainWindowDefaultHeight), true);
                     }});
    }
    for (const QString theme : {QStringLiteral("emerald"), QStringLiteral("dark")}) {
        if (en && theme == QLatin1String("dark")) continue;
        list.append({"2-rescue-autosafe" + suffix(theme), theme, rescueRunning});
        if (!en) list.append({"3-crash-prompt" + suffix(theme), theme, crashPrompt});
    }
    if (!en) {
        list.append({"7a-reasoning-hover-dark.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, false, false); }});
        list.append({"7b-reasoning-expanded-dark.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, false, true); }});
        list.append({"7c-tool-hover-dark.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, true, false); }});
        list.append({"7d-tool-expanded-dark.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, true, true); }});
        list.append({"7e-agent-settings-diag-dark.png", QStringLiteral("dark"), hudFixSettingsDiag});
        list.append({"7f-task-center-update-check-dark.png", QStringLiteral("dark"), hudFixTaskCenter});
        list.append({"r2-1a-reasoning-hover.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, false, false); }});
        list.append({"r2-1b-reasoning-expanded.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, false, true); }});
        list.append({"r2-1c-tool-hover.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, true, false); }});
        list.append({"r2-1d-tool-expanded.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixAgentToggle(w, true, true); }});
        list.append({"r2-2-gamelog-filter-hover.png", QStringLiteral("dark"), hudFixR2GameLogHover});
        list.append({"r2-3-mods-row-folder-hover.png", QStringLiteral("dark"), hudFixR2ModsRowFolderHover});
        list.append({"r2-4a-secret-eye-hover.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixR2SecretEye(w, false); }});
        list.append({"r2-4b-secret-eye-checked.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixR2SecretEye(w, true); }});
        list.append({"r2-5-icon-picker-hover.png", QStringLiteral("dark"), hudFixR2IconPicker});
        list.append({"r2-6-search-clear-hover.png", QStringLiteral("dark"), hudFixR2SearchClearHover});
        list.append({"i-1-tool-detail-expanded.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixIToolRaw(w, false); }});
        list.append({"i-2-tool-raw-expanded.png", QStringLiteral("dark"),
                     [](MainWindow &w) { return hudFixIToolRaw(w, true); }});
        // #317 E5 权限档界面三张样张（中文默认浅色主题）。
        list.append({"e5-1-composer-default.png", QStringLiteral("emerald"), e5ComposerDefault});
        list.append({"e5-2-permission-menu.png", QStringLiteral("emerald"), e5PermissionMenu});
        list.append({"e5-3-auto-executed-card.png", QStringLiteral("emerald"), e5AutoExecutedCard});
    } else {
        // #317 E5 英文界面菜单展开样张。
        list.append({"e5-2en-permission-menu.png", QStringLiteral("emerald"), e5PermissionMenu});
    }
    return list;
}

inline void run(QApplication &app, MainWindow &window, const QString &root) {
    static const QList<Shot> list = [] {
        QList<Shot> all = shots();
        const QString filter = qEnvironmentVariable("WTFML_SHOT_FILTER");
        if (!filter.isEmpty()) all.removeIf([&](const Shot &shot) { return !shot.file.contains(filter); });
        return all;
    }();
    static int index = 0;
    static QJsonArray report;
    static std::function<void()> step;
    step = [&app, &window, root]() {
        if (index >= list.size()) {
            QFile out(root + QStringLiteral("/agent-shots.json"));
            const bool ok = out.open(QIODevice::WriteOnly) &&
                            out.write(QJsonDocument(QJsonObject{{"shots", report}}).toJson()) > 0;
            app.exit(ok ? 0 : 1);
            return;
        }
        const Shot shot = list.at(index++);
        Theme::setSpec(Theme::presetSpec(shot.theme));
        Theme::apply(app);
        window.showNormal();
        window.resize(1280, 800);
        QPointer<QWidget> target = shot.setup(window);
        QTimer::singleShot(300, &window, [&window]() { window.resize(1280, 800); });
        QTimer::singleShot(1400, &window, [&window, root, shot, target]() {
            QPixmap shotImage = target ? target->grab() : QPixmap();
            if (target == &window) {
                if (auto *iconMenu = window.findChild<QWidget *>(InstanceSettingsDialog::iconMenuName());
                    iconMenu != nullptr && iconMenu->isVisible()) {
                    QPainter painter(&shotImage);
                    painter.drawPixmap(window.mapFromGlobal(iconMenu->mapToGlobal(QPoint(0, 0))), iconMenu->grab());
                    iconMenu->close();
                }
                if (auto *agentPage = window.findChild<AgentPage *>()) {
                    for (QWidget *menu : {agentPage->permissionMenu(), agentPage->reasoningMenu()}) {
                        if (menu == nullptr || !menu->isVisible()) continue;
                        QPainter painter(&shotImage);
                        painter.drawPixmap(window.mapFromGlobal(menu->mapToGlobal(QPoint(0, 0))), menu->grab());
                        menu->close();
                    }
                }
            }
            const bool saved = !shotImage.isNull() && shotImage.save(root + QLatin1Char('/') + shot.file);
            report.append(QJsonObject{{"file", shot.file}, {"saved", saved}});
            if (target && target != &window) {
                target->close();
                target->deleteLater();
            }
            window.ui()->overlay()->evict();
            QTimer::singleShot(300, &window, [&window]() {
                window.ui()->overlay()->evict();
                QTimer::singleShot(200, &window, step);
            });
        });
    };
    QTimer::singleShot(1200, &window, step);
}

}  // namespace AgentShots
