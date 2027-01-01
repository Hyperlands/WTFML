/**
 * @file MainWindowModUpdates.cpp
 * @brief 模组更新检查、批量差异预览和下载收尾。检测结果留在文件列表，后台任务不会切换页面。
 */

#include "MainWindow.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/InlineMessage.hpp"
#include "../ui/InstanceFilesPage.hpp"
#include "../ui/InstanceSettingsDialog.hpp"
#include "../ui/MainWindowUI.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/PresetController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "controllers/DependencyPreview.hpp"
#include "download/ResourceStore.hpp"
#include "download/ServerInstall.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/VersionManager.hpp"
#include "manage/InstanceMetaFile.hpp"
#include "manage/UpdateRollback.hpp"
#include "manage/RestoreJournal.hpp"
#include "manage/ModpackInstallReport.hpp"
#include "util/AppPaths.hpp"
#include "OverlayHost.hpp"
#include <QCheckBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QUuid>
#include <QJsonDocument>
#include "controllers/ServerSettingsPageController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerContent.hpp"
#include "server/ServerRegistry.hpp"
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "controllers/ModUpdateController.hpp"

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

void MainWindow::rebuildInstanceOutdatedPaths(const QString &instanceId) {
    m_modUpdates->rebuildOutdatedPaths(instanceId);
}

bool MainWindow::saveUpdatePolicy() {
    return m_modUpdates->savePolicy();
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
    if (m_updateBatch.publishStaged && success) return; // 下载成功后还要核验并发布，不能提前写成功。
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
    if (run.publishStaged) {
        const QString id = run.stagedClient ? run.instanceId : run.instanceId.mid(7);
        const auto *process = run.stagedClient ? nullptr : m_serverWorkspace->process(id);
        const auto folder = run.stagedClient ? instanceFileDirs(id).value(QStringLiteral("mod"))
                                              : ServerContent::modsDir(ServerRegistry::workingDirectory(id));
        const bool idle = run.stagedClient ? !(m_launcherManager && m_launcherManager->isVersionRunning(id))
            : m_serverRun->fileBusy(id) && !m_serverRun->isStarting(id) && !(process && process->isRunning());
        const bool ready = idle && (!run.stagedClient || (run.ownsRollback && run.ownsRollback())) && success && !userCancelled && !run.failedSteps && !run.pathByFileName.isEmpty()
            && QFileInfo(run.pathByFileName.constBegin().value()).absolutePath() == QDir(folder).absolutePath();
        auto *watcher = new QFutureWatcher<UpdatePublishResult>(this);
        connect(watcher, &QFutureWatcher<UpdatePublishResult>::finished, this,
                [this, watcher, run, id, success, errorMessage, userCancelled] {
            const auto publication = watcher->result();
            QString issue = publication.problem;
            watcher->deleteLater();
            if (!run.stagedClient) m_serverRun->setFileBusy(id, false);
            if (!errorMessage.isEmpty() && !success) issue = errorMessage;
            const bool sameOwner = !run.stagedClient || (run.ownsRollback && run.ownsRollback());
            if (!sameOwner) issue = tr("文件位置已变化，请刷新后重试。");
            const bool ok = issue.isEmpty();
            auto *tasks = m_activityCenter->tasks();
            if (tasks->has(run.task)) {
                for (int i = 0; i < run.pathByFileName.size(); ++i)
                    tasks->setStepState(run.task, i, ok ? Tasks::TaskStepState::Done : Tasks::TaskStepState::Failed, issue);
            }
            // 下载和发布都在后台。换根后的同名实例不能接收旧任务的回滚点与检测状态。
            const auto currentFolder = run.stagedClient ? instanceFileDirs(id).value(QStringLiteral("mod"))
                : ServerContent::modsDir(ServerRegistry::workingDirectory(id));
            const bool sameFolder = sameOwner && !currentFolder.isEmpty() && !run.pathByFileName.isEmpty() &&
                QFileInfo(run.pathByFileName.constBegin().value()).absolutePath() == QDir(currentFolder).absolutePath();
            if (run.stagedClient && sameFolder) {
                UpdateBatchRun result = run;
                result.succeeded = ok ? run.pathByFileName.values() : QStringList{};
                result.failedSteps = ok ? 0 : run.pathByFileName.size();
                result.lines.clear();
                // 逆序恢复也失败时仍有文件待还原，保留本批还原点供历史页重试。
                const bool keep = ok || publication.rollbackIncomplete;
                if (!(keep ? UpdateRollback::commit(id) : UpdateRollback::discard(id)))
                    appendLog(tr("无法整理「%1」的回滚点，请检查磁盘和文件占用。").arg(id));
                releaseFileOperationBusy(id);
                finishClientModUpdates(result, ok, issue, userCancelled);
                return;
            }
            if (run.stagedClient) releaseFileOperationBusy(id);
            if (tasks->has(run.task)) {
                if (userCancelled) tasks->cancel(run.task);
                else finishTask(run.task, ok, issue);
            }
            appendLog(ok ? tr("更新「%1」已结束：已替换 %2 个，失败 %3 个。")
                .arg(run.instanceId).arg(run.pathByFileName.size()).arg(0)
                : tr("「%1」的更新未完成：%2").arg(run.instanceId, issue));
            if (!sameFolder) return;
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
        watcher->setFuture(QtConcurrent::run([publish = run.publishStaged, ready] { return publish(ready); }));
        return;
    }
    // 普通更新会逐个写入。部分成功也保留整批回滚点，全部失败时优先恢复已有的上一份。
    const auto point = UpdateRollback::read(run.instanceId);
    if (run.ownsRollback && run.ownsRollback() && point.isValid() && point.taskId == run.task && !run.pathByFileName.isEmpty() &&
        RestoreJournal::ordinaryPath(AppPaths::versionDir(run.instanceId), run.pathByFileName.cbegin().value())) {
        const bool skip = run.succeeded.isEmpty() && (!success || userCancelled || run.failedSteps)
            && QFileInfo::exists(point.dir + QStringLiteral(".previous"));
        if (!(skip ? UpdateRollback::discard(run.instanceId) : UpdateRollback::commit(run.instanceId)))
            appendLog(tr("无法整理「%1」的回滚点，请检查磁盘和文件占用。").arg(run.instanceId));
    }
    finishClientModUpdates(run, success, errorMessage, userCancelled);
}

void MainWindow::finishClientModUpdates(const UpdateBatchRun &run, bool success, const QString &errorMessage,
                                        bool userCancelled) {
    // 通用下载重试不会为模组重新校验原件、保存还原点或结算这一批。重试须重新选择更新。
    m_downloadTaskLedger->clearOwnerIf(run.task);
    if (userCancelled && m_activityCenter->tasks()->has(run.task)) {
        m_activityCenter->tasks()->cancel(run.task);
    } else if (m_activityCenter->tasks()->has(run.task)) {
        m_activityCenter->tasks()->setDetail(run.task, tr("已替换 %1 个，失败 %2 个。")
                                               .arg(run.succeeded.size())
                                               .arg(run.failedSteps));
        finishTask(run.task, success && run.failedSteps == 0,
                   run.failedSteps > 0 && !run.stagedClient ? tr("有 %1 个文件未能替换。").arg(run.failedSteps)
                                       : errorMessage);
    }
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
        m_instanceUpdateCheck->invalidateClientCheck(run.instanceId);
        // **真换成功的**那几条结论记「已是最新」（#143）：只从名单里摘的话，忽略 / 固定一动
        // 就按旧结论把它们算回「可更新」。失败的结论不动。
        QHash<QString, ResourceCatalog::VersionEntry> targets =
            m_instanceUpdateTargets.value(run.instanceId);
        const auto checked = m_instanceUpdateResults.find(run.instanceId);
        if (checked != m_instanceUpdateResults.end()) {
            for (ModDependencies::UpdateVerdict &verdict : checked->verdicts) {
                if (!run.succeeded.contains(verdict.item.path)) continue;
                const ResourceCatalog::VersionEntry target = run.confirmedTargets.value(verdict.item.path);
                const ResourceCatalog::FileEntry *file = target.primaryFile();
                if (file == nullptr) continue;
                verdict.item.currentVersion = verdict.currentVersion;  // 撤销时要退回的那一版
                verdict.item.sha1 = file->sha1.toLower();
                verdict.currentVersion = target;
                verdict.latestVersionId = target.id;
                verdict.latestVersionNumber = target.versionNumber;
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
    if (run.stagedClient && !success && !userCancelled) {
        InlineMessage::warning(m_ui->overlay(), tr("更新失败"), errorMessage);
    } else if (!userCancelled && (!success || run.failedSteps > 0)) {
        InlineMessage::warning(m_ui->overlay(), tr("部分更新文件未能替换"),
                               tr("有 %1 个文件未能替换。\n\n%2\n\n可在「维护 → 历史记录」中撤销上一次更新。")
                                   .arg(run.failedSteps)
                                   .arg(text));
    }
}

bool MainWindow::reviewModUpdates(QString instanceId, QStringList &paths, ModUpdateReview &review) {
    auto &extras = review.extras;
    const bool server = instanceId.startsWith(QStringLiteral("server:"));
    const QString serverId = server ? instanceId.mid(7) : QString();
    const auto directory = [this, server, serverId, instanceId] {
        return server ? ServerContent::modsDir(ServerRegistry::workingDirectory(serverId))
                      : instanceFileDirs(instanceId).value(QStringLiteral("mod"));
    };
    const auto readTarget = [this, server, serverId, instanceId] {
        if (!server) return dependencyTargetFor(instanceId, ResourceCatalog::Source::Modrinth);
        const auto entry = ServerRegistry::describe(serverId);
        ModDependencies::Target value;
        value.server = true;
        value.instanceId = instanceId;
        value.gameVersion = entry.gameVersion;
        value.loader = ServerInstall::flavorToken(entry.flavor);
        return value;
    };
    // 在线清单可能尚未收录新版本，解析结果会回落到目录名。另读原始字段，
    // 也能发现外部工具在相同修改时间内写回等长的加载器版本。
    const auto readTargetMeta = [server, instanceId]() -> QStringList {
        if (server) return {};
        const auto path = AppPaths::versionMetaPath(instanceId);
        if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), path)) return {};
        InstanceMetaFile::Status status{};
        const auto meta = InstanceMetaFile::read(path, &status);
        if (status != InstanceMetaFile::Status::Ok && status != InstanceMetaFile::Status::Missing) return {};
        return {meta.value(QStringLiteral("instanceId")).toString(),
                meta.value(QStringLiteral("realVersion")).toString(),
                meta.value(QStringLiteral("loaderName")).toString(),
                meta.value(QStringLiteral("loaderVersion")).toString()};
    };
    const auto targetMeta = readTargetMeta();
    auto target = readTarget();
    target.requestConsumer = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString folder = directory();
    if (folder.isEmpty() || !QFileInfo(folder).isDir()) return false;
    const QDir mods(folder);
    const auto targets = m_instanceUpdateTargets.value(instanceId);
    const auto results = m_instanceUpdateResults.value(instanceId).verdicts;
    QHash<QString, ModDependencies::UpdateVerdict> byPath;
    for (const auto &entry : results) byPath.insert(entry.item.path, entry);
    const auto offered = [&](const QString &path) {
        return m_instanceOutdatedPaths.value(instanceId).contains(path);
    };
    const auto valid = [&](const QString &path) {
        const QFileInfo info(path);
        const auto version = targets.value(path);
        const auto *file = version.primaryFile();
        return info.isFile() && !info.isSymLink() && !info.isJunction() &&
               !info.fileName().endsWith(InstanceFilesPage::disabledSuffix(), Qt::CaseInsensitive) &&
               info.absolutePath() == mods.absolutePath() && file && !file->url.isEmpty() &&
               offered(path) && byPath.contains(path) &&
               byPath.value(path).state == ModDependencies::UpdateState::Outdated;
    };
    // 模组页全选可能包括未查到更新、固定和忽略项。余下的候选若已移位，整批重新预览。
    paths.removeDuplicates();
    paths.removeIf([&](const auto &path) { return !targets.contains(path) || !offered(path); });
    if (std::any_of(paths.cbegin(), paths.cend(), [&](const auto &path) { return !valid(path); })) {
        InlineMessage::warning(m_ui->overlay(), tr("更新清单已变化"), tr("文件位置已变化，请刷新后重试。"));
        return false;
    }
    if (paths.isEmpty()) {
        if (server) checkServerModUpdates(serverId);
        InlineMessage::information(m_ui->overlay(), tr("无可用更新"), tr("所选项无可安装的更新，请先检查更新。"));
        return false;
    }
    // 改过主类/JVM 参数的整合包（lwjgl3ify 一类）：换模组可能让启动配置对不上，先确认。
    if (!server) {
        bool customLaunch = false;
        QFile versionJson(InstanceFiles::jsonPath(instanceId));
        if (versionJson.open(QIODevice::ReadOnly)) {
            const QString mainClass = QJsonDocument::fromJson(versionJson.readAll())
                .object().value(QStringLiteral("mainClass")).toString();
            static const QSet<QString> standard{
                QStringLiteral("net.minecraft.client.main.Main"),
                QStringLiteral("net.minecraft.launchwrapper.Launch"),
                QStringLiteral("cpw.mods.bootstraplauncher.BootstrapLauncher"),
                QStringLiteral("net.fabricmc.loader.launch.knot.KnotClient"),
                QStringLiteral("org.quiltmc.loader.impl.launch.knot.KnotClient"),
                QStringLiteral("cpw.mods.modlauncher.Launcher"),
                QStringLiteral("net.fabricmc.loader.impl.launch.knot.KnotClient")};
            customLaunch = !mainClass.isEmpty() && !standard.contains(mainClass);
        }
        if (customLaunch
            && !InlineMessage::question(
                m_ui->overlay(), QCoreApplication::translate("ModUpdateController", "此整合包含自定义启动配置"),
                QCoreApplication::translate("ModUpdateController", "更新所选模组可能影响主类、JVM 参数或专用库，导致实例无法启动。\n\n建议先备份实例。确认继续？"),
                QCoreApplication::translate("ModUpdateController", "仍要继续"), QCoreApplication::translate("ModUpdateController", "取消"), false)) {
            return false;
        }
    }

    // 保留项也可能声明对待换版本的约束。先显示本次检查结果，缺失的加载器声明在后台核对。
    const auto inventory = [folder] {
        QHash<QString, QPair<qint64, qint64>> result;
        for (const auto &info : QDir(folder).entryInfoList(QDir::Files | QDir::Hidden))
            result.insert(info.absoluteFilePath(), {info.size(), info.lastModified().toMSecsSinceEpoch()});
        return result;
    };
    const auto stamps = inventory();
    QList<ModDependencies::PlannedMod> rows;
    QHash<ResourceCatalog::Source, QHash<QString, QString>> versions;
    auto *report = new DependencyPreview(m_resourceStore, QStringLiteral("modUpdateDifferenceText"));
    for (const auto &entry : results) {
        auto &names = report->names[entry.item.source];
        names.remember(entry.item.projectId, entry.item.currentVersion, entry.item.title);
        names.remember(entry.item.projectId, entry.currentVersion);
        names.remember(entry.item.projectId, targets.value(entry.item.path));
    }
    for (auto it = stamps.cbegin(); it != stamps.cend(); ++it) {
        if (it.key().endsWith(InstanceFilesPage::disabledSuffix(), Qt::CaseInsensitive)) continue;
        const auto entry = byPath.value(it.key());
        const bool selected = paths.contains(it.key());
        auto project = entry.item.projectId;
        auto source = entry.item.source;
        auto name = entry.item.title;
        if (!server && project.isEmpty()) {
            QString key;
            if (m_instanceIconController->fileResourceIconKey(it.key(), &key)) {
                const auto hit = m_resourceHits.value(key);
                project = hit.projectId;
                source = hit.source;
                name = hit.title;
            }
        }
        if (project.isEmpty() && !selected) continue;
        const auto version = selected ? targets.value(it.key()) :
            (entry.currentVersion.id.isEmpty() ? entry.item.currentVersion : entry.currentVersion);
        rows.append({source, project, version, selected});
        versions[source].insert(project, version.id);
        report->names[source].remember(project, version, name);
        if (selected) report->observe(source, entry.currentVersion);
    }
    QHash<ResourceCatalog::Source, QSet<QString>> changed;
    for (const auto &row : std::as_const(rows))
        if (row.changed) changed[row.source].insert(row.projectId);
    for (const auto &row : std::as_const(rows)) {
        QSet<QString> missing;
        for (const auto &dep : row.version.dependencies) {
            if (row.changed || changed.value(row.source).contains(dep.projectId)) report->observe(row.source, dep);
            if (row.changed && dep.required() && !versions.value(row.source).contains(dep.projectId))
                missing.insert(dep.projectId);
        }
        // 本轮目标版来自平台，沿用它自己的加载器，不能拿项目支持范围代替发行版。
        if (!missing.isEmpty() && row.version.loaders.size() >= 2 && !target.loader.isEmpty()) {
            ModDependencies::InstalledItem item;
            item.source = row.source;
            item.projectId = row.projectId;
            item.currentVersion = row.version;
            report->observeScope(item, missing);
        }
    }
    for (const auto &row : std::as_const(rows)) report->observeInstalled(row.source, row.projectId, row.version);
    QStringList lines;
    ModDependencies::ChangePlan base;
    QList<ModDependencies::PlannedMod> scopedRows;
    const auto rebuild = [&] {
        lines.clear();
        // 先按每行自己的平台做裁剪。异步检查只拿值副本，两个平台的同号项目不能共用声明。
        scopedRows = rows;
        for (auto &row : scopedRows)
            row.version.dependencies = report->scopeFor(row.source, row.version, target.loader).applicable;
        for (const auto &path : paths) {
            const auto entry = byPath.value(path);
            const auto source = entry.item.source;
            auto version = targets.value(path);
            auto current = entry.currentVersion;
            const auto scope = report->scopeFor(source, version, target.loader);
            version.dependencies = scope.applicable;
            current.dependencies = report->scopeFor(source, current, target.loader).applicable;
            lines.append(tr("%1\n%2\n目标文件：%3\n%4")
                .arg(QFileInfo(path).fileName(), ModDependencies::updateDifferenceText(
                    current, version, versions.value(source), report->names.value(source)),
                    version.primaryFile()->filename,
                    ModDependencies::updateCompatibilityLine(version, target.loader, target.gameVersion)));
            for (const auto &filtered : scope.filtered)
                lines.append(QCoreApplication::translate("ModDependencies", "%1 [当前加载器不适用] %2")
                    .arg(report->names.value(source).project(filtered.dependency.projectId), filtered.reason));
        }
        base = ModDependencies::reviewChanges(scopedRows, target, {}, report->names);
    };
    QString message = tr("将更新 %1 项。请核对目标版本与前置变化。").arg(paths.size());
    if (server) message.prepend(tr("服务端：%1").arg(serverId) + QLatin1Char('\n'));
    if (!server && ModpackInstallReport::installedOrigin(AppPaths::versionDir(instanceId)).isPack())
        message += QLatin1Char('\n') + tr("这是整合包实例。单独更新模组可能影响兼容性，建议优先查看整合包的新版本。");
    InlineMessageBox preview(MessageKind::Question, server ? tr("更新服务端模组") : tr("模组更新差异"),
        message, {tr("确认更新"), tr("取消")}, 0, -1);
    preview.setResponsiveSize(0.74, 0.80, 580, 960, 440, 760);
    preview.setContent(report);
    QCheckBox *complete = nullptr;
    QHash<QString, QList<ResourceCatalog::VersionEntry>> answers;
    QHash<QString, QString> waiting;
    QStringList failures;
    QObject scope;
    quint64 generation = 0;
    const auto present = [&](const ModDependencies::ChangePlan &plan, bool query) {
        QStringList details = plan.conflicts + plan.notes;
        bool blocked = !plan.conflicts.isEmpty();
        extras.clear();
        if (query) {
            details += failures;
            blocked |= !failures.isEmpty() || !plan.notes.isEmpty() || !plan.pending.isEmpty();
            QSet<QString> occupied;
            for (auto it = stamps.cbegin(); it != stamps.cend(); ++it)
                occupied.insert(QFileInfo(it.key()).fileName().toCaseFolded());
            for (const auto &extra : plan.downloads) {
                const auto &file = extra.file;
                const auto name = file.filename.toCaseFolded();
                static const QRegularExpression hash(QStringLiteral("\\A[0-9a-fA-F]{40}\\z"));
                if (!InstanceFiles::validateFileName(file.filename).isEmpty() || !name.endsWith(QStringLiteral(".jar")) ||
                    !file.unavailableNote.isEmpty() || !hash.match(file.sha1).hasMatch() || file.size <= 0 ||
                    occupied.contains(name) || occupied.contains(name + QStringLiteral(".disabled"))) {
                    blocked = true;
                    details.append(tr("无法添加 %1，请检查重名文件、禁用项或下载信息。").arg(file.filename));
                    continue;
                }
                occupied.insert(name);
                details.append(tr("添加前置 %1（%2）").arg(file.filename, extra.title));
            }
            if (!blocked) extras = plan.downloads;
        }
        if (!report->checkingScope() && !plan.pending.isEmpty() && (!query || (failures.isEmpty() && plan.conflicts.isEmpty() && plan.notes.isEmpty()))) {
            details.prepend(query ? tr("正在检查必需前置…") :
                tr("有 %1 个必需前置未在已识别的模组中找到，请确认已安装。").arg(plan.pending.size()));
        }
        QString status;
        if (!plan.conflicts.isEmpty()) {
            const QString advice = plan.resolution.isEmpty()
                ? tr("请返回调整所选模组，解决冲突后再更新。") : plan.resolution;
            status = tr("无法确认更新：%1\n%2").arg(plan.conflicts.first(), advice);
        } else if (blocked && query) {
            if (!failures.isEmpty()) status = tr("前置查询失败。请稍后重试，或取消勾选并自行核对前置。");
            else if (!plan.notes.isEmpty()) status = tr("前置资料不完整。请取消勾选并自行核对前置。");
            else if (!plan.pending.isEmpty()) status = tr("正在检查必需前置，完成后才能确认更新。");
            else status = tr("无法添加前置。请检查同名文件、禁用项和下载信息。");
        }
        report->showStatus(status);
        preview.buttonAt(0)->setEnabled(!blocked);
        preview.buttonAt(0)->setToolTip(status.toHtmlEscaped());
        report->showReport((details + lines).join(QStringLiteral("\n\n")));
        if (!query || !waiting.isEmpty() || !failures.isEmpty() || !plan.conflicts.isEmpty() ||
            plan.pending.isEmpty() || !plan.notes.isEmpty()) return;
        // 请求只归这个预览所有。缓存命中也可能同步回调，先登记全部钥匙。
        const auto batch = plan.pending.mid(0, 6);
        for (const auto &request : batch) waiting.insert(request.lookup.requestKey, request.key);
        for (const auto &request : batch)
            m_resourceStore->fetchVersions(request.lookup.requestKey, request.lookup.dependency.projectId,
                                            request.source, target.gameVersion, target.loader,
                                            /*allPages=*/request.source == ResourceCatalog::Source::CurseForge);
    };
    const auto refresh = [&] {
        const auto turn = ++generation;
        if (complete) complete->setVisible(!base.pending.isEmpty());
        const bool query = complete && complete->isChecked() && !base.pending.isEmpty();
        if (query && report->checkingScope()) {
            preview.buttonAt(0)->setEnabled(false);
            report->showStatus(QCoreApplication::translate("DependencyPreview", "正在核对前置适用的加载器…"));
            return;
        }
        if (!query || answers.isEmpty()) {
            present(base, query);
            return;
        }
        // 网络回复含完整发行清单。排序、锁版收敛和间接依赖展开只持有值副本。
        preview.buttonAt(0)->setEnabled(false);
        report->showStatus(tr("正在检查必需前置，完成后才能确认更新。"));
        auto *watcher = new QFutureWatcher<ModDependencies::ChangePlan>(&scope);
        connect(watcher, &QFutureWatcher<ModDependencies::ChangePlan>::finished, &scope,
                [&, watcher, turn] {
            watcher->deleteLater();
            if (turn == generation) present(watcher->result(), true);
        });
        watcher->setFuture(QtConcurrent::run([rows = scopedRows, target, answers, names = report->names] {
            return ModDependencies::reviewChanges(rows, target, answers, names);
        }));
    };
    connect(m_resourceStore, &ResourceStore::versionsFinished, &scope,
            [&](const QString &key, const QList<ResourceCatalog::VersionEntry> &choices, const QString &error, int) {
        if (!waiting.contains(key)) return;
        const QString project = waiting.take(key);
        if (!error.isEmpty()) failures.append(tr("%1：%2").arg(project, error));
        else answers.insert(project, choices);
        if (waiting.isEmpty()) QTimer::singleShot(0, &scope, [&, turn = generation] {
            if (turn == generation) refresh();
        });
    });
    const auto cancel = [&] {
        const auto keys = waiting.keys();
        waiting.clear();
        for (const auto &key : keys) m_resourceStore->cancelVersions(key);
    };
    report->prepare(m_resourceHits, m_resourceVersions, [&] {
        rebuild();
        if (waiting.isEmpty()) refresh();
    }, m_projectTitles);
    rebuild();
    if (!server && !base.pending.isEmpty() && base.conflicts.isEmpty())
        complete = preview.setCheckBox(tr("检查并补全必需前置"));
    if (complete) connect(complete, &QCheckBox::toggled, &scope, [&](bool on) {
        if (!on) { cancel(); failures.clear(); }
        refresh();
    });
    refresh();
    m_ui->overlay()->execPrompt(&preview);
    report->cancelLookups();
    ++generation;
    cancel();
    if (preview.clickedIndex() != 0 || !preview.buttonAt(0)->isEnabled()) return false;
    if (!server && (installingVersionIds().contains(instanceId) ||
                    (m_launcherManager && m_launcherManager->isVersionRunning(instanceId)))) {
        InlineMessage::warning(m_ui->overlay(), tr("暂时无法更新"), tr("请关闭游戏，并等待实例安装完成。"));
        return false;
    }
    // 队列可能晚于预览窗口关闭才开始，只按值保留核对所需的上下文。
    review.stillCurrent = [directory, readTarget, readTargetMeta, targetMeta, server, inventory, folder, stamps,
                           version = target.gameVersion, loader = target.loader] {
        const auto now = readTarget();
        return directory() == folder && (server || (!targetMeta.isEmpty() && readTargetMeta() == targetMeta)) &&
               now.gameVersion == version && now.loader == loader &&
               inventory() == stamps;
    };
    const auto current = m_instanceUpdateTargets.value(instanceId);
    if (!review.stillCurrent() || std::any_of(paths.cbegin(), paths.cend(), [&](const auto &path) {
            const auto before = targets.value(path);
            const auto after = current.value(path);
            const auto *file = after.primaryFile();
            return !valid(path) || !file || after.id != before.id || file->size != before.primaryFile()->size ||
                   file->sha1 != before.primaryFile()->sha1 || file->url != before.primaryFile()->url;
        })) {
        InlineMessage::warning(m_ui->overlay(), tr("更新清单已变化"),
            tr("检测结果或本地文件在确认期间发生变化，请重新查看清单。"));
        return false;
    }
    return true;
}
