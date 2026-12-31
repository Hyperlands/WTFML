/**
 * @file MainWindowUpdateCenter.cpp
 * @brief 实例更新检测与更新中心：检测那一趟、可更新名单、更新中心那一页、换文件与收尾。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语是"这个实例有哪些资源有新版本、要不要换"。它是一条**顺序不能换**的链
 * （分节横幅里写着）：检测（`checkInstanceUpdates()` + 那几发回调）→ 可更新名单
 * （`rebuildInstanceOutdatedPaths()` / `saveUpdatePolicy()`）→ 更新中心那一页
 * （`openUpdateCenter()` / `updateCenterReportForPage()`）→ 换文件
 * （`onUpdateBatchFileFinished()` / `finishUpdateBatch()`）。分出来之后，一条链的全部
 * 环节在一个文件里按顺序摆着。
 *
 * 【两条说死的规矩】
 *
 * - 检测这一趟**不自动下载、不自动改盘、不问"要不要更新"** —— 报告里只说事实。
 * - 收尾之后**再开一次更新中心**走 `openPageWhenIdle()`：后台收的尾可能跑了好几分钟，
 *   用户早翻走了，不驱逐他正看着的那一页。
 *
 * 【判据不在这一层】
 *
 * 检测与阈值在 `InstanceUpdateCheckController`，名单与策略在 `UpdateCenterController`，
 * 换文件的账在 `DownloadTaskLedgerController`；"可更新"的键来自 `installedModKeys()`。
 */

#include "MainWindow.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/InlineMessage.hpp"
#include "../ui/InstanceFilesPage.hpp"
#include "../ui/InstanceSettingsDialog.hpp"
#include "../ui/MainWindowUI.hpp"
#include "../ui/UpdateCenterPage.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/PresetController.hpp"
#include "controllers/ResourceInstallController.hpp"
#include "controllers/ServerSettingsPageController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerContent.hpp"
#include "server/ServerRegistry.hpp"
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "controllers/UpdateCenterController.hpp"

#include <QFileInfo>
#include <QSet>
#include <QTimer>

using namespace MainWindowViewData;

// ============================ 实例更新检测 ============================
//
// 【这一趟在做什么（顺序不能换）】
//
// 【为什么别的事都不做】
//
// 不自动下载、不自动改盘、不问"要不要更新" —— 要的是"检测"。报告里只说事实
// （哪几个有新版本、最新的那一版叫什么），后面那一步是他自己的事。

void MainWindow::checkInstanceUpdates(const QString &instanceId, InstanceSettingsDialog *dialog,
                                     const QStringList &selectedPaths) {
    m_instanceUpdateCheck->checkInstanceUpdates(instanceId, dialog, selectedPaths);
}

void MainWindow::onUpdateCheckLookupFinished(const InstanceIconLookup::Result &result,
                                            const QString &instanceId) {
    m_instanceUpdateCheck->onUpdateCheckLookupFinished(result, instanceId);
}

// 更新检测：**按钥匙发那一发"问这个项目的版本列表"**（一把钥匙一发）。
//
// 单独一个函数的缘由是它有两个调用点 —— 反查那一趟回来时对 `itemsByKey` 里每把钥匙发一遍，
// 以及批量那一发回来时给"退回问 CurseForge"的那些补发（见 `onUpdateCheckLatestFinished()`）。
// 两处要发的东西是**逐字同一句**，抄第二份的话迟早有一边忘了带上来源。
void MainWindow::requestUpdateCheckVersions(const QString &requestKey) {
    m_instanceUpdateCheck->requestUpdateCheckVersions(requestKey);
}

void MainWindow::onUpdateCheckLatestFinished(
    const QString &requestKey, const QHash<QString, ResourceCatalog::VersionEntry> &latest,
    const QString &problem) {
    m_instanceUpdateCheck->onUpdateCheckLatestFinished(requestKey, latest, problem);
}

void MainWindow::onUpdateCheckVersionsFinished(const QString &requestKey,
                                              const QList<ResourceCatalog::VersionEntry> &versions,
                                              const QString &problem) {
    m_instanceUpdateCheck->onUpdateCheckVersionsFinished(requestKey, versions, problem);
}

// 参数**按值收**（别改回 `const QString &`）：下面那句 `m_updateCheck =
// UpdateCheckRun{}` 会把这个成员清空，而 `onUpdateCheckVersionsFinished` 那边递进来的
// 正是 `m_updateCheck.instanceId` **本身** —— 按引用收的话，函数体第一句就把自己这个参数
// 指的那块 QString 抹成空的，于是整份名单记在**空键**底下（`m_instanceOutdatedPaths`）。
// 症状非常有欺骗性：**当着一页的面筛得出来**（那一趟是拿 `run.instanceId` 直接递过去的，
// 而 `run` 是赋值前拷出来的），关掉这一页再进来就永远筛不出东西、还重新挂着「还没有查过
// 更新」—— 而那一趟明明刚跑完。屏幕上看不出任何异常，日志也是干净的。
// QString 是隐式共享的，按值收不多拷一个字节的正文。
void MainWindow::finishUpdateCheck(QString instanceId) {
    m_instanceUpdateCheck->finishUpdateCheck(instanceId);
}

// ===========================================================================
// 更新中心
// ===========================================================================
//
// 这一段现在只剩两条薄壳：那一页的**全部状态**（"忽略 / 固定"那一本账、页面对象、开页时
// 记下的实例 id）以及把它翻成动作的那几条，都在 `controllers/UpdateCenterController`
// （检测那一趟自己另有一层，见 `controllers/InstanceUpdateCheckController`）。
//
// 【为什么还留着这两条壳】
//
// 按名字叫它们的**不止这里**：检测收尾那条路要清一遍过期的固定、再把「可更新」名单重算
// 一次（`InstanceUpdateCheckController::finishUpdateCheck()`）。壳的意思只是"主窗口仍然认
// 这个名字"，实现随状态一起搬走了 —— 状态和动它的那几条在同一个 .cpp 里。

void MainWindow::rebuildInstanceOutdatedPaths(const QString &instanceId) {
    m_updateCenter->rebuildOutdatedPaths(instanceId);
}

bool MainWindow::saveUpdatePolicy() {
    return m_updateCenter->savePolicy();
}

void MainWindow::setInstanceMode(MainWindowUI::InstanceMode mode) {
    if (m_ui != nullptr) {
        m_ui->setInstanceMode(mode);  // 停在哪一页 + 谁勾着（唯一出处）
    }
    m_instanceMode = mode;
    if (mode == MainWindowUI::InstanceMode::Server) {
        // 切到服务端那一页时顺手重扫一遍：盘上那个 servers/ 可能刚被别的东西动过
        // （用户在资源管理器里删了一个、或者拖进来一个装好的）。
        refreshServerList();

    }
}

// ---------- 服务端那一页的接线 ----------
// 列表怎么重扫、行怎么点、控制台怎么开、设置页那几组动作、修 / 删 / 起停，以及「新建服务端」
// 那一页，都在 `src/MainWindowServer.cpp`（同一个类，另一个翻译单元）。


// 这两条是「更新中心」那一页在**主窗口这一侧**的入口：状态和动作都在
// `controllers/UpdateCenterController`（见那一段的说明）。
void MainWindow::openUpdateCenter(const QString &instanceId) {
    m_updateCenter->open(instanceId);
}

UpdateCenterPage::Report MainWindow::updateCenterReportForPage(const QString &instanceId) const {
    return m_updateCenter->reportFor(instanceId);
}

void MainWindow::onUpdateBatchFileFinished(const QString &label, const QString &fileName,
                                           bool success, const QString &errorMessage) {
    if (m_updateBatch.label.isEmpty() || m_updateBatch.label != label) {
        return;  // 不是这一批（别的一批资源下载也在发同一个信号）
    }
    QList<int> &pending = m_updateBatch.pendingSteps[fileName];
    if (pending.isEmpty()) {
        return;  // 这一条不在我们登记过的名单里（正常走不到）
    }
    const int index = pending.takeFirst();
    if (m_activityCenter->tasks()->has(m_updateBatch.task)) {
        m_activityCenter->tasks()->setStepState(m_updateBatch.task, index,
                                    success ? Tasks::TaskStepState::Done
                                            : Tasks::TaskStepState::Failed,
                                    success ? QString() : errorMessage);
    }
    if (success) {
        const QString path = m_updateBatch.pathByFileName.value(fileName);
        if (!path.isEmpty()) {
            m_updateBatch.succeeded.append(path);
        }
        m_updateBatch.lines.append(tr("• %1：已替换为新版本").arg(fileName));
    } else {
        ++m_updateBatch.failedSteps;
        m_updateBatch.lines.append(
            tr("• %1：替换失败：%2").arg(fileName, errorMessage));
    }
}

void MainWindow::finishUpdateBatch(bool success, const QString &errorMessage) {
    const UpdateBatchRun run = m_updateBatch;
    m_updateBatch = UpdateBatchRun{};
    if (run.label.isEmpty()) {
        return;
    }
    // 取消和真失败走同一条终态信号（见 `DownloadTaskLedgerController::userCancelInFlight()`）——
    // 用户按了取消就记 Cancelled，不记 Failed、不点亮底栏那颗"没看过的失败"红点。
    const bool userCancelled = !success && m_downloadTaskLedger->userCancelInFlight();
    if (run.finishServerMods) {
        const QString id = run.instanceId.mid(7);
        const auto *process = m_serverWorkspace->process(id);
        const auto folder = ServerContent::modsDir(ServerRegistry::workingDirectory(id));
        const bool ready = success && !userCancelled && !run.failedSteps && m_serverRun->fileBusy(id)
            && !m_serverRun->isStarting(id) && !(process && process->isRunning())
            && !run.pathByFileName.isEmpty()
            && QFileInfo(run.pathByFileName.constBegin().value()).absolutePath() == QDir(folder).absolutePath();
        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this,
                [this, watcher, run, id, success, errorMessage, userCancelled] {
            QString issue = watcher->result();
            watcher->deleteLater();
            m_serverRun->setFileBusy(id, false);
            if (!errorMessage.isEmpty() && !success) issue = errorMessage;
            const bool ok = issue.isEmpty();
            auto *tasks = m_activityCenter->tasks();
            if (tasks->has(run.task)) {
                for (int i = 0; i < run.pathByFileName.size(); ++i)
                    tasks->setStepState(run.task, i, ok ? Tasks::TaskStepState::Done : Tasks::TaskStepState::Failed, issue);
                if (userCancelled) tasks->cancel(run.task);
                else finishTask(run.task, ok, issue);
            }
            appendLog(ok ? tr("更新「%1」已结束：已替换 %2 个，失败 %3 个。")
                .arg(run.instanceId).arg(run.pathByFileName.size()).arg(0)
                : tr("「%1」的更新未完成：%2").arg(run.instanceId, issue));
            m_instanceUpdateTargets.remove(run.instanceId);
            m_instanceUpdateResults.remove(run.instanceId);
            m_instanceOutdatedPaths.remove(run.instanceId);
            if (m_serverSettings->isShowing(id)) {
                m_serverSettings->refreshRunStateIfShowing(id);
                refreshServerContent();
                pushServerModUpdates(id);
                checkServerModUpdates(id);
                if (!ok && !userCancelled) InlineMessage::warning(m_ui->overlay(), tr("更新失败"), issue);
            }
        });
        watcher->setFuture(QtConcurrent::run([publish = run.finishServerMods, ready] { return publish(ready); }));
        return;
    }
    if (userCancelled && m_activityCenter->tasks()->has(run.task)) {
        m_activityCenter->tasks()->cancel(run.task);
    } else if (m_activityCenter->tasks()->has(run.task)) {
        m_activityCenter->tasks()->setDetail(run.task, tr("已替换 %1 个，失败 %2 个。")
                                               .arg(run.succeeded.size())
                                               .arg(run.failedSteps));
        finishTask(run.task, success && run.failedSteps == 0,
                   run.failedSteps > 0 ? tr("有 %1 个文件未能替换。").arg(run.failedSteps)
                                       : errorMessage);
    }
    // finishTask() 认领过就会自己清掉；这一段是"那一件已经不在账本里"的兜底，
    // 别让重试资格留在一次已经收尾的更新上（见 `clearOwnerIf()`）。
    m_downloadTaskLedger->clearOwnerIf(run.task);
    appendLog(success ? tr("更新「%1」已结束：已替换 %2 个，失败 %3 个。")
                            .arg(instanceDisplayName(run.instanceId))
                            .arg(run.succeeded.size())
                            .arg(run.failedSteps)
                      : tr("「%1」的更新未完成：%2").arg(instanceDisplayName(run.instanceId), errorMessage));
    // 「不只显示总数」：**逐个资源**写进去（日志里那一行一行就是每个资源的结果）。
    for (const QString &line : run.lines) {
        appendLog(QStringLiteral("  ") + line);
    }

    if (!run.succeeded.isEmpty()) {
        // **真换成功的**那几条结论记「已是最新」（#143）：只从名单里摘的话，忽略 / 固定一动
        // 就按旧结论把它们算回「可更新」。失败的结论不动。
        QHash<QString, ResourceCatalog::VersionEntry> targets =
            m_instanceUpdateTargets.value(run.instanceId);
        const auto checked = m_instanceUpdateResults.find(run.instanceId);
        if (checked != m_instanceUpdateResults.end()) {
            for (ModDependencies::UpdateVerdict &verdict : checked->verdicts) {
                if (!run.succeeded.contains(verdict.item.path)) continue;
                const ResourceCatalog::VersionEntry target = targets.value(verdict.item.path);
                const ResourceCatalog::FileEntry *file = target.primaryFile();
                if (file == nullptr) continue;
                verdict.item.currentVersion = verdict.currentVersion;  // 撤销时要退回的那一版
                verdict.item.sha1 = file->sha1.toLower();
                verdict.currentVersion = target;
                verdict.state = ModDependencies::UpdateState::UpToDate;
                verdict.newerCount = 0;
            }
        }
        // 那一份"换成哪一版"的账也一起摘（同一次动，见 m_instanceUpdateTargets 那段）。
        for (const QString &path : run.succeeded) {
            targets.remove(path);
        }
        m_instanceUpdateTargets.insert(run.instanceId, targets);
        rebuildInstanceOutdatedPaths(run.instanceId);
        // 开着的实例页拿的是旧名单，摘完要重递（#143）；只递给这个实例自己那一页。
        for (auto *dialog : findChildren<InstanceSettingsDialog *>()) {
            if (dialog->instanceId() == run.instanceId) {
                pushInstanceFileUpdates(dialog, run.instanceId);
            }
        }
    }

    const QString text = run.lines.isEmpty() ? errorMessage : run.lines.join(QLatin1Char('\n'));
    if (!success || run.failedSteps > 0) {
        InlineMessage::warning(m_ui->overlay(), tr("部分更新文件未能替换"),
                               tr("有 %1 个文件未能替换。\n\n%2\n\n可在「更新中心」中撤销上一次更新。")
                                   .arg(run.failedSteps)
                                   .arg(text));
    }
    // 收尾之后**再开一次更新中心**：用户刚按的就是它上面那一颗，他下一步要么看看剩下的
    // 那几条、要么撤销（失败了的话）。这是后台收的尾（下载可能跑了好几分钟，用户早翻到
    // 别的页去了）⇒ 走 `openPageWhenIdle()`：**不驱逐**他正看着的那一页，等它收干净再开。
    const QString instanceId = run.instanceId;
    openPageWhenIdle([this, instanceId] { openUpdateCenter(instanceId); });

    if (run.checkNewDependencies && !userCancelled && !run.succeeded.isEmpty()
        && m_resourceInstall != nullptr) {
        QList<ResourceInstallController::SourceModUpdates> updatesBySource;
        const auto appendPair = [&updatesBySource](ResourceCatalog::Source source,
                                                   ModDependencies::UpdatedVersionPair pair) {
            for (auto &bucket : updatesBySource) {
                if (bucket.source == source) {
                    bucket.pairs.append(std::move(pair));
                    return;
                }
            }
            updatesBySource.append({source, {std::move(pair)}});
        };
        QSet<QString> extraInstalledKeys;
        for (const QString &path : run.succeeded) {
            const auto metaIt = run.modMetaByPath.constFind(path);
            if (metaIt == run.modMetaByPath.constEnd()) {
                continue;
            }
            if (!metaIt->projectId.isEmpty()) {
                extraInstalledKeys.insert(projectTitleKey(metaIt->source, metaIt->projectId));
            }
            appendPair(metaIt->source, {metaIt->previousVersion, metaIt->targetVersion});
        }
        for (const auto &verdict : m_instanceUpdateResults.value(instanceId).verdicts) {
            if (verdict.item.projectId.isEmpty() || !QFileInfo(verdict.item.path).isFile()
                || verdict.item.path.endsWith(InstanceFilesPage::disabledSuffix(),
                                              Qt::CaseInsensitive)) {
                continue;
            }
            extraInstalledKeys.insert(projectTitleKey(verdict.item.source, verdict.item.projectId));
        }
        if (!updatesBySource.isEmpty()) {
            QTimer::singleShot(0, this, [this, instanceId, updatesBySource, extraInstalledKeys] {
                if (m_resourceInstall != nullptr) {
                    m_resourceInstall->checkMissingDependenciesForUpdates(
                        instanceId, updatesBySource, extraInstalledKeys);
                }
            });
        }
    }
}

