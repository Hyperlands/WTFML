#include "Support.hpp"
#include "TaskDetailPage.hpp"
#include "controllers/TaskDetailController.hpp"
#include "tasks/TaskHistory.hpp"
#include <QSettings>
#include <filesystem>

int MwActivitySelectionCheck() {

        QTemporaryDir fixture(QDir::current().filePath(QStringLiteral(".activity-check-XXXXXX")));
        if (!fixture.isValid()) return 2;
        // 这个独立入口早于 mw_check 的通用设置隔离。工具箱下载目录与账本只写入夹具。
        QCoreApplication::setOrganizationName(QStringLiteral("WTFML-activity-check"));
        QCoreApplication::setApplicationName(QStringLiteral("WTFML-activity-check"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, fixture.filePath("settings"));
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, fixture.filePath("system-settings"));
        AppPaths::setLauncherDataRootOverride(fixture.filePath(QStringLiteral("launcher")));
        AppPaths::setMinecraftDir(fixture.filePath(QStringLiteral("game")));
        int failures = 0;
        const auto expect = [&failures](bool ok, const char *message) {
            check(ok, message);
            if (!ok) ++failures;
        };
        {
            const QString instance = AppPaths::versionDir(QStringLiteral("Same"));
            const QString server = AppPaths::serverDir(QStringLiteral("Same"));
            const QString downloads = fixture.filePath(QStringLiteral("downloads"));
            const QString outside = fixture.filePath(QStringLiteral("downloads-other"));
            const QString child = downloads + QStringLiteral("/a b");
            const QString file = downloads + QStringLiteral("/file.txt");
            expect(QDir().mkpath(instance) && QDir().mkpath(server) && QDir().mkpath(child) &&
                       QDir().mkpath(outside), "create separate task targets");
            writeFileAt(file, "ordinary file");
            QSettings().setValue(QStringLiteral("Toolbox/DownloadDirectory"), downloads);
            const auto restoredTask = [](Tasks::TaskKind kind, const QString &target) {
                Tasks::TaskSnapshot task;
                task.id = 1;
                task.kind = kind;
                task.state = Tasks::TaskState::Failed;
                task.targetId = target;
                return Tasks::fromJson(Tasks::toJson({task})).value(0);
            };
            const auto resolve = [&](Tasks::TaskKind kind, const QString &target) {
                return TaskDetailController::targetDirectory(restoredTask(kind, target));
            };
            using Kind = Tasks::TaskKind;
            expect(resolve(Kind::Launch, "Same") == InstanceFiles::canonicalPath(instance) &&
                       resolve(Kind::ServerLaunch, "Same") == InstanceFiles::canonicalPath(server),
                   "history distinguishes game and server targets with the same name");
            expect(resolve(Kind::Download, child) == InstanceFiles::canonicalPath(child) &&
                       resolve(Kind::Download, instance) == InstanceFiles::canonicalPath(instance) &&
                       resolve(Kind::Download, {}) == InstanceFiles::canonicalPath(AppPaths::minecraftDir()),
                   "history allows configured downloads and game folders");
            expect(resolve(Kind::Download, file).isEmpty() && resolve(Kind::Download, outside).isEmpty() &&
                       resolve(Kind::Download, downloads + "/missing").isEmpty() &&
                       resolve(Kind::Download, downloads + "/../downloads-other").isEmpty() &&
                       resolve(Kind::Download, "//invalid.example/share").isEmpty() &&
                       resolve(Kind::Download, ":/icons").isEmpty(),
                   "history rejects files, missing folders, sibling paths, traversal and nonlocal targets");
            expect(resolve(Kind::Launch, "../servers/Same").isEmpty() &&
                       resolve(Kind::ServerLaunch, "../versions/Same").isEmpty() &&
                       resolve(Kind::Launch, child).isEmpty(),
                   "only a single safe path segment is a valid instance or server id");
            auto live = restoredTask(Kind::Download, outside);
            expect(live.fromHistory, "history provenance is assigned when parsing a task");
            live.fromHistory = false;
            expect(TaskDetailController::targetDirectory(live) == InstanceFiles::canonicalPath(outside),
                   "the current download can use a one-off user-selected directory");
            live.targetId = file;
            expect(TaskDetailController::targetDirectory(live).isEmpty(), "even live downloads cannot open files");
            const QString link = downloads + QStringLiteral("/redirect");
            std::error_code linkError;
            std::filesystem::create_directory_symlink(QFileInfo(outside).filesystemFilePath(),
                                                      QFileInfo(link).filesystemFilePath(), linkError);
            if (!linkError) {
                expect(QDir().mkpath(outside + "/nested") && resolve(Kind::Download, link + "/nested").isEmpty(),
                       "a link in an intermediate directory cannot escape the download root");
            }
        }
        {
            ActivityCenterController updates;
            // 按稳定的 TaskKind::UpdateCheck 识别，不依赖中文标题前缀。
            const auto id = updates.begin(Tasks::TaskKind::UpdateCheck, QStringLiteral("Mod update check / Demo"),
                                          QStringLiteral("demo-inst"));
            updates.finish(id, false, QStringLiteral("A：这一版不在列表里（可能不是给这个实例的，或者作者已经删了它）。\nB：读取失败"), false);
            const auto item = updates.item(updates.tasks()->snapshot(id), false, false, false);
            expect(item.errorSummary == QStringLiteral("更新检查结果可能不完整"), "update-check failures are recognised by TaskKind regardless of title");
            expect(item.detail.contains(QStringLiteral("A：当前文件版本不在兼容版本列表中。")) &&
                   item.detail.contains(QStringLiteral("B：读取失败")), "update-check details preserve the first mod and formalise wording");
            // 同实例再发一条不同结果：旧记录与旧未读失败标记一并被替换，只留最新一条。
            const auto id2 = updates.begin(Tasks::TaskKind::UpdateCheck, QStringLiteral("Mod update check / Demo"),
                                           QStringLiteral("demo-inst"));
            updates.tasks()->succeed(id2, QStringLiteral("已检查 3 个模组，1 个有新版本。1 个模组未能检查。"));
            expect(updates.tasks()->finished().size() == 1 && updates.tasks()->finished().first().id == id2 &&
                       !updates.isUnreadFailure(id),
                   "newer update-check for the same instance replaces previous finished record and clears stale unread failure");
        }
        {
            const QString previous = AppPaths::minecraftDir();
            AppPaths::setMinecraftDir(fixture.filePath(QStringLiteral("repair-root")));
            const QString id = QStringLiteral("RepairTest");
            ActivityCenterController repairs;
            const auto task = repairs.begin(Tasks::TaskKind::Import, QStringLiteral("Import"), id);
            repairs.finish(task, false, QStringLiteral("missing"), false);
            auto canRepair = [&] { return repairs.item(repairs.tasks()->snapshot(task), false, false, false)
                .capabilities.repairImport; };
            expect(!canRepair(), "missing report does not expose repair action");
            writeFileAt(InstanceFiles::importMarkerPath(id), "{}");
            writeFileAt(AppPaths::versionDir(id) + QStringLiteral("/wtfml.import-report.json"), "{}");
            expect(canRepair(), "failed import with report and unfinished marker exposes repair action");
            TaskDetailPage details;
            auto item = repairs.item(repairs.tasks()->snapshot(task), false, false, false);
            details.setTask(item);
            auto *button = details.findChild<QPushButton *>(QStringLiteral("taskDetailRepairImport"));
            expect(button && !button->isHidden(), "repair capability creates a visible detail action");
            bool requested = false;
            QObject::connect(&details, &TaskDetailPage::actionRequested, &details,
                [&](const QString &key, TaskDetailPage::Action action) {
                    requested = key == item.key && action == TaskDetailPage::Action::RepairImport;
                });
            if (button) button->click();
            expect(requested, "repair detail button dispatches the original task key and explicit repair action");
            TaskCenterPanel panel(nullptr, [&] { return QList<TaskCenter::Item>{item}; },
                {}, {}, nullptr, true);
            bool panelRequested = false;
            panel.setRowActionHandler([&](const QString &key, TaskCenter::RowAction action) {
                panelRequested = key == item.key && action == TaskCenter::RowAction::RepairImport;
            });
            panel.resize(1000, 500);
            panel.showEmbedded();
            auto *row = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            if (row) {
                const QPointF local(row->rect().center());
                const QPointF global(row->mapToGlobal(local.toPoint()));
                QMouseEvent press(QEvent::MouseButtonPress, local, global,
                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(row, &press);
            }
            QPushButton *panelButton = nullptr;
            for (auto *candidate : panel.findChildren<QPushButton *>())
                if (candidate->text() == QStringLiteral("补齐文件")) panelButton = candidate;
            expect(panelButton != nullptr, "selected task shows repair action in embedded task center");
            if (panelButton) panelButton->click();
            expect(panelRequested, "embedded repair action dispatches the selected task key");
            const auto unrelated = repairs.begin(Tasks::TaskKind::Download, QStringLiteral("Download"), id);
            repairs.finish(unrelated, false, QStringLiteral("error"), false);
            expect(!repairs.item(repairs.tasks()->snapshot(unrelated), false, false, false).capabilities.repairImport,
                "non-import task never borrows an instance repair action");
            QFile::remove(InstanceFiles::importMarkerPath(id));
            expect(!canRepair(), "finished import no longer exposes stale repair action");
            details.setTask(repairs.item(repairs.tasks()->snapshot(task), false, false, false));
            button = details.findChild<QPushButton *>(QStringLiteral("taskDetailRepairImport"));
            expect(button && button->isHidden(), "repair button hides when unfinished marker disappears");
            AppPaths::setMinecraftDir(previous);
        }
        const QString path = fixture.filePath(QStringLiteral("tasks.json"));
        ActivityCenterController activity;
        activity.tasks()->setHistoryPath(path);
        const auto speedTask = activity.begin(Tasks::TaskKind::Download, QStringLiteral("Speed"));
        activity.setTransferSpeed(speedTask, 1048576);
        expect(activity.item(activity.tasks()->snapshot(speedTask), false, false, false).bytesText.contains("/s"),
               "game download speed remains visible when total byte size is unknown");
        activity.finish(speedTask, true, QString(), false);
        expect(activity.transferSpeed(speedTask) < 0, "finished tasks do not retain a stale live speed");
        const auto failed = activity.begin(Tasks::TaskKind::Crash, QStringLiteral("Game error"), QStringLiteral("crash-instance"),
            {{QStringLiteral("登录"), Tasks::TaskStepState::Done, {}},
             {QStringLiteral("检查"), Tasks::TaskStepState::Running, {}},
             {QStringLiteral("启动"), Tasks::TaskStepState::Pending, {}}});
        activity.finish(failed, false, QStringLiteral("crash"), false);
        const auto other = activity.begin(Tasks::TaskKind::Download, QStringLiteral("Other error"));
        activity.finish(other, false, QStringLiteral("network"), false);
        expect(activity.markSeen(QString::number(failed)), "visible failure clears unread indication");
        expect(!activity.item(activity.tasks()->snapshot(failed), false, false, false).attentionAcknowledged,
               "viewport visibility does not resolve attention");
        {
            ActivityCenterController seenOnly;
            seenOnly.tasks()->setHistoryPath(path);
            seenOnly.loadHistory();
            expect(!seenOnly.isUnreadFailure(failed) && !seenOnly.isUnreadFailure(other) &&
                       !seenOnly.item(seenOnly.tasks()->snapshot(failed), false, false, false).attentionAcknowledged &&
                       !seenOnly.item(seenOnly.tasks()->snapshot(other), false, false, false).attentionAcknowledged,
                   "restart does not restore red-dot unread failures; old failures still need attention");
            expect(seenOnly.collapsedSummary(QDateTime::currentDateTime(), 10 * 60 * 1000).attentionCount == 2 &&
                       !seenOnly.collapsedSummary(QDateTime::currentDateTime(), 10 * 60 * 1000).hasFailure,
                   "restart leaves attention count intact without reviving the old red dot");
            // 只补与本次会话无关的操作。崩溃报告内容、重试参数和会话映射都不在历史里。
            const auto restarted = seenOnly.item(seenOnly.tasks()->snapshot(failed), false, false, false);
            expect(restarted.capabilities.openLog && restarted.capabilities.openTarget &&
                       restarted.capabilities.openCrashDir,
                   "restart restores the session-independent actions of a failed task (open log / target / crash folder)");
            expect(!restarted.capabilities.retry && !restarted.capabilities.recover &&
                       !restarted.capabilities.cancel && !restarted.capabilities.openAgentSession &&
                       !restarted.capabilities.exportReport,
                   "restart does not restore retry / recover / cancel / agent session / crash report export");
            // 崩溃那一项读回来之后照样能交给智能体：内存里那笔记录没了，账本上那几行（实例 id、
            // 退出码、原因）还在，`CrashReportController::agentHandoff()` 退到那一行拼摘要。
            expect(restarted.capabilities.askAgent,
                   "restart keeps the ask-agent action on a crash task (ledger row is enough to forward)");
            auto stale = seenOnly.tasks()->snapshot(failed);
            stale.gameScope.clear();
            expect(!seenOnly.item(stale, false, false, false).capabilities.askAgent,
                   "legacy crash without root identity cannot select the home instance");
            stale.gameScope = Tasks::currentGameScope();
            stale.targetId.clear();
            expect(!seenOnly.item(stale, false, false, false).capabilities.askAgent,
                   "crash without target cannot select the home instance");
        }
        activity.markAllViewed();
        expect(!activity.item(activity.tasks()->snapshot(failed), false, false, false).attentionAcknowledged,
               "opening the task center does not acknowledge error attention");
        expect(activity.markViewed(QString::number(failed)), "viewing a failed task acknowledges its attention");
        expect(activity.item(activity.tasks()->snapshot(failed), false, false, false).attentionAcknowledged &&
                   !activity.item(activity.tasks()->snapshot(other), false, false, false).attentionAcknowledged,
               "attention acknowledgment is scoped to a single task");
        expect(activity.tasks()->snapshot(failed).state == Tasks::TaskState::Failed,
               "acknowledging an error never changes its failure result");
        expect(activity.tasks()->snapshot(failed).steps.size() == 3 &&
                   activity.tasks()->snapshot(failed).steps.at(0).state == Tasks::TaskStepState::Done &&
                   activity.tasks()->snapshot(failed).steps.at(1).state == Tasks::TaskStepState::Failed &&
                   activity.tasks()->snapshot(failed).steps.at(2).state == Tasks::TaskStepState::Pending,
               "failure retains workflow and marks only the active stage failed");
        const auto active = activity.begin(Tasks::TaskKind::Other, QStringLiteral("Active"));
        expect(!activity.markViewed(QString::number(active)) && !activity.markViewed(QStringLiteral("invalid")),
               "viewing active tasks or invalid keys does not acknowledge attention");
        ActivityCenterController restored;
        restored.tasks()->setHistoryPath(path);
        restored.loadHistory();
        expect(restored.item(restored.tasks()->snapshot(failed), false, false, false).attentionAcknowledged,
               "acknowledged attention survives history reload");
        expect(restored.tasks()->snapshot(active).state == Tasks::TaskState::Interrupted &&
                   restored.markViewed(QString::number(active)), "interrupted tasks can be acknowledged on viewing");
        // C2：「清除已完成」把行删了，**没看过的失败**那一份必须跟着收窄 ——
        // 否则 `markViewed()` 再也没有出口（它要求 `has(id)`），面板里一行不剩、底栏那颗
        // 红点却挂到重启为止。触发它不需要特殊操作：面板停在「进行中」或搜索没命中那一行
        // 时点「清除已完成」即可。顺带钉住"收窄之后要有人重画底栏"（clearFinished 里那一发
        // `activityChanged`）—— 少了它，红点要等账本下一次变动才灭。
        //
        // 位置摆在最后：`clearFinished()` 会把前面那些终态行从账本里删掉，而上面
        // `restored` 那几条读的正是盘上那些行。
        {
            const auto c2 = activity.begin(Tasks::TaskKind::Download, QStringLiteral("C2 error"));
            activity.finish(c2, false, QStringLiteral("boom"), false);
            expect(activity.isUnreadFailure(c2), "C2 前提：那一条失败还没被看过");
            int activityEmissions = 0;
            const QMetaObject::Connection counter = QObject::connect(
                &activity, &ActivityCenterController::activityChanged, &activity,
                [&activityEmissions] { ++activityEmissions; });
            activity.clearFinished();
            expect(activity.tasks()->has(active) && activity.tasks()->finished().isEmpty(),
                   "clearing finished history keeps current work and removes every terminal state");
            expect(!activity.tasks()->has(c2),
                   "C2 「清除已完成」把终态那一条收掉了");
            expect(!activity.isUnreadFailure(c2),
                   "C2 行没了，「没看过的失败」也跟着摘掉（红点的出处不再指着一个不存在的号）");
            expect(!activity.collapsedSummary(QDateTime::currentDateTime(), 10 * 60 * 1000).hasFailure,
                   "C2 收起态摘要里那颗红点真的灭了");
            expect(activityEmissions >= 1,
                   "C2 收窄之后自己再发一发 activityChanged（底栏立刻重画，不等下一次变动）");
            QObject::disconnect(counter);
        }
        // C3：每一类任务的默认能力表 —— **不能取消的必须说清为什么**。
        //
        // 用户看到的是详情页上"没有取消按钮"或者一颗按下去没反应的按钮；那份
        // `cancelBlockedReason` 是唯一一句解释（`TaskCenterPanel` 把它摆在详情页上）。
        // 判据两条，缺一条都会让那句话变成"有时候有、有时候没有"：
        // ① 允许取消的那四类（下载 / 安装 / 导入 / 启动）**不许**带这句话 —— 否则详情页
        //    会一边露着「取消」、一边写着"这一项不支持取消"。启动那一类从进程起来之前就
        //    允许取消（流程在下一个检查点停下，见 `LaunchController::abortStart()`），
        //    起来之后那颗由 `MainWindow::cancelLaunch()` 改成停会话。
        // ② 明确不支持取消的那四类必须带一句非空的人话。
        // 崩溃报告与 `Other` 是兜底/终态档（`Other` 里真正长命的那些 —— 迁移、升级副本
        // —— 由各自的执行器覆盖能力表并自己写原因，见 InstanceDialogController），
        // 默认表对它们不表态。
        {
            const auto reasonOf = [](Tasks::TaskKind kind) {
                return ActivityCenterController::defaultCapabilities(kind).cancelBlockedReason;
            };
            const auto canCancelOf = [](Tasks::TaskKind kind) {
                return ActivityCenterController::defaultCapabilities(kind).canCancel;
            };
            for (Tasks::TaskKind kind : {Tasks::TaskKind::Download, Tasks::TaskKind::Install,
                                         Tasks::TaskKind::Import, Tasks::TaskKind::Launch}) {
                expect(canCancelOf(kind) && reasonOf(kind).isEmpty(),
                       qPrintable(QStringLiteral("C3 允许取消的那一类（%1）不带「为什么不能取消」")
                                      .arg(int(kind))));
            }
            for (Tasks::TaskKind kind : {Tasks::TaskKind::Export, Tasks::TaskKind::Backup,
                                         Tasks::TaskKind::Java, Tasks::TaskKind::Integrity}) {
                expect(!canCancelOf(kind) && !reasonOf(kind).trimmed().isEmpty(),
                       qPrintable(QStringLiteral("C3 不支持取消的那一类（%1）**写清了原因**")
                                      .arg(int(kind))));
            }
        }
        return failures == 0 ? 0 : 1;
    
    return 0;
}

