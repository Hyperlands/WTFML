/**
 * @file ModUpdateController.cpp
 * @brief 维护忽略与固定策略，预览、校验并恢复最近一批模组更新。
 */
#include "controllers/ModUpdateController.hpp"
#include <QCoreApplication>
#include "manage/InstanceFiles.hpp"
#include "controllers/LaunchController.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "controllers/ActivityCenterController.hpp"

#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "InlineMessage.hpp"
#include "InstanceFilesPage.hpp"
#include "InstanceSettingsDialog.hpp"
#include "controllers/DependencyPreview.hpp"
#include "OverlayHost.hpp"
#include "download/ModDependencies.hpp"
#include "manage/UpdateRollback.hpp"
#include "util/AppPaths.hpp"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QTimer>

ModUpdateController::ModUpdateController(MainWindow *owner) : QObject(owner), m_owner(*owner) {}

void ModUpdateController::rebuildOutdatedPaths(const QString &instanceId) {
    if (instanceId.isEmpty()) {
        return;
    }
    // 没查过 = 什么都不动。★ **不能**在那儿写一个空名单："键在不在 = 查过没有"（见
    // m_instanceOutdatedPaths 那段），塞一个空表进去等于替用户说了一句"查过了，都是最新"。
    const auto result = m_owner.m_instanceUpdateResults.constFind(instanceId);
    if (result == m_owner.m_instanceUpdateResults.constEnd()) {
        return;
    }
    const QString instanceDir = AppPaths::versionDir(instanceId);

    QStringList outdatedPaths;
    for (const ModDependencies::UpdateVerdict &verdict : result.value().verdicts) {
        if (verdict.state != ModDependencies::UpdateState::Outdated) {
            continue;
        }
        // 判据**只此一处**（见 UpdatePolicy 文件头：忽略记的是"那一版"、固定记的是"那一份"）。
        // 钥匙先摘掉 `.disabled` —— 和文件管理页那把钥匙逐字同一个（`identityPath()`）。
        const UpdatePolicy::Entry entry = UpdatePolicy::entryOf(
            m_policy, instanceId,
            UpdatePolicy::storeKey(instanceDir, InstanceFilesPage::identityPath(verdict.item.path)));
        if (UpdatePolicy::suppressed(entry, verdict.item.sha1, verdict.latestVersionId)
            != UpdatePolicy::Suppress::None) {
            continue;
        }
        outdatedPaths.append(verdict.item.path);
    }
    m_owner.m_instanceOutdatedPaths.insert(instanceId, outdatedPaths);

}

bool ModUpdateController::dropChangedPins(const QString &instanceId, QHash<QString, QString> observed) {
    // 检查会跳过禁用和不可读文件，撤销也只返回实际恢复的文件。缺项应按「内容未知」处理。
    const auto previous = m_policy.byInstance.value(instanceId);
    for (auto it = previous.cbegin(); it != previous.cend(); ++it)
        if (!observed.contains(it.key())) observed.insert(it.key(), QString());
    return UpdatePolicy::dropStalePins(m_policy, instanceId, observed) > 0;
}

bool ModUpdateController::savePolicy() {
    QString problem;
    if (UpdatePolicy::save(m_policy, UpdatePolicy::storePath(), &problem)) {
        return true;
    }
    // 写不成**只写日志**：用户按的是一颗"以后别提示我"，弹一个"存不进去"的框除了让他分心
    // 以外没有下一步可做 —— 而那一份记录在这一次会话里仍然是生效的（内存里那份还在）。
    m_owner.appendLog(MainWindow::tr("无法保存模组更新设置：%1").arg(problem));
    return false;
}

void ModUpdateController::setIgnored(const QString &instanceId, const QString &path, bool ignored) {
    if (instanceId.isEmpty() || path.isEmpty()) {
        return;
    }
    const QString key = UpdatePolicy::storeKey(
        AppPaths::versionDir(instanceId), InstanceFilesPage::identityPath(path));
    if (key.isEmpty()) {
        return;  // 不在实例目录底下（正常走不到）：宁可不记，也不拿一个空键去混记录
    }
    // 要忽略的是**要换上的那一版**（不是"这个项目"）—— 那一版的 id 从上一趟检测的原始
    // 结论里取（`m_instanceUpdateTargets` 那一份是**全部**可更新的，忽略过的那条也在里面）。
    QString targetVersionId;
    if (ignored) {
        const QHash<QString, ResourceCatalog::VersionEntry> targets =
            m_owner.m_instanceUpdateTargets.value(instanceId);
        const auto it = targets.constFind(path);
        if (it != targets.constEnd()) {
            targetVersionId = it.value().id;
        }
        if (targetVersionId.isEmpty()) {
            // 拼不出"要换成哪一版"就**不许记这一条**：记下去的是"忽略某一版"，而那一版是谁
            // 都不知道 —— 那样记出来的记录永远对不上任何一次检测（等于一颗点了没反应的按钮）。
            InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法忽略此项"),
                                   MainWindow::tr("未找到可固定的版本。请重新检查更新。"));
            return;
        }
    }
    UpdatePolicy::setIgnored(m_policy, instanceId, key, ignored ? targetVersionId : QString());
    savePolicy();
    m_owner.appendLog(
        ignored ? MainWindow::tr("%1 的此版本将不再提示更新。")
                      .arg(QFileInfo(path).fileName())
                : MainWindow::tr("%1 已恢复更新提示。").arg(QFileInfo(path).fileName()));
    rebuildOutdatedPaths(instanceId);
}

void ModUpdateController::setPinned(const QString &instanceId, const QString &path, bool pinned) {
    if (instanceId.isEmpty() || path.isEmpty()) {
        return;
    }
    const QString key = UpdatePolicy::storeKey(
        AppPaths::versionDir(instanceId), InstanceFilesPage::identityPath(path));
    if (key.isEmpty()) {
        return;
    }
    // 固定记的是**盘上那一份现在的内容 sha1**（见 UpdatePolicy 文件头：判据手上只有 sha1）。
    // 算不出来（文件读不动）就**不许记** —— 记一条空 sha1 等于记了一条永远判不出来的记录。
    QString sha1;
    if (pinned) {
        for (const ModDependencies::UpdateVerdict &verdict :
             m_owner.m_instanceUpdateResults.value(instanceId).verdicts) {
            if (verdict.item.path == path) {
                sha1 = verdict.item.sha1;
                break;
            }
        }
        if (sha1.isEmpty()) {
            InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无法固定此项"),
                                   MainWindow::tr("无法读取文件或计算其 SHA-1，因此无法固定此版本。"));
            return;
        }
    }
    UpdatePolicy::setPinned(m_policy, instanceId, key, pinned ? sha1 : QString());
    savePolicy();
    m_owner.appendLog(
        pinned ? MainWindow::tr("%1 已固定在此版本，将不再提示更新。")
                     .arg(QFileInfo(path).fileName())
               : MainWindow::tr("%1 已取消固定。").arg(QFileInfo(path).fileName()));
    rebuildOutdatedPaths(instanceId);
}

bool ModUpdateController::undo(QString instanceId, QPointer<InstanceSettingsDialog> page) {
    if (!page || instanceId.isEmpty() || page->instanceId() != instanceId) return false;
    bool hasSnapshot = false;
    QString problem;
    const UpdateRollback::Snapshot snapshot =
        UpdateRollback::read(instanceId, &hasSnapshot, &problem);
    if (!hasSnapshot || snapshot.instanceId != instanceId) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("无可撤销的更新"),
                               problem.isEmpty() ? MainWindow::tr("此实例无回滚点。") : problem);
        return false;
    }
    const QString target = AppPaths::versionDir(instanceId);
    const auto idle = [&] {
        if (m_owner.m_updateBatch.instanceId != instanceId &&
            !m_owner.installingVersionIds().contains(instanceId) &&
            !m_owner.runningVersionIds().contains(instanceId) &&
            !(m_owner.m_launchController && m_owner.m_launchController->isStarting())) return true;
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("暂时无法更新"),
                               MainWindow::tr("请关闭游戏，并等待实例安装完成。"));
        return false;
    };
    if (!idle()) return false;
    const auto when = snapshot.createdAt.toLocalTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    // 与批量更新使用同一个弹窗和明细组件。只读本地清单，即使断网也能撤销。
    QStringList paths;
    bool legacy = false;
    for (const auto &entry : snapshot.entries) {
        legacy |= entry.existed && entry.afterSha1.isEmpty();
        paths << (entry.existed ? MainWindow::tr("恢复原文件 · %1") : MainWindow::tr("移除新增文件 · %1"))
                     .arg(entry.relativePath);
    }
    const auto text = MainWindow::tr("将撤销「%1」在 %2 的更新。\n恢复 %3 个文件，移除新增的 %4 个文件。")
        .arg(m_owner.instanceDisplayName(instanceId), when)
        .arg(snapshot.fileCount()).arg(snapshot.addedCount());
    InlineMessageBox preview(MessageKind::Warning, MainWindow::tr("撤销上一次更新"), text,
                             {MainWindow::tr("撤销"), MainWindow::tr("取消")}, 1, -1);
    preview.setResponsiveSize(0.74, 0.80, 580, 960, 440, 760);
    auto *report = new DependencyPreview(nullptr, QStringLiteral("modUndoDifferenceText"));
    report->showReport(paths.join(QLatin1Char('\n')));
    if (legacy) report->showStatus(MainWindow::tr("旧版还原点可能覆盖手动修改，请先核对文件。"));
    preview.setContent(report);
    m_owner.m_ui->overlay()->execPrompt(&preview);
    if (preview.clickedIndex() != 0 || !page || !page->isVisible() || !idle()) return false;

    // 弹窗期间实例、游戏目录及还原点均可能变化，确认时重读。
    const auto current = UpdateRollback::read(instanceId);
    if (page->instanceId() != instanceId || QDir(target) != QDir(AppPaths::versionDir(instanceId)) ||
        current.dir != snapshot.dir ||
        UpdateRollback::manifestToJson(current) != UpdateRollback::manifestToJson(snapshot)) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("更新清单已变化"),
                               MainWindow::tr("文件位置已变化，请刷新后重试。"));
        return false;
    }
    auto *activity = m_owner.m_activityCenter;
    const auto title = MainWindow::tr("撤销「%1」的更新").arg(m_owner.instanceDisplayName(instanceId));
    const auto task = activity->begin(Tasks::TaskKind::Other, title, instanceId);
    const UpdateRollback::RestoreResult result = UpdateRollback::restore(snapshot, target);
    if (result.restored || result.removed)
        m_owner.m_instanceUpdateCheck->invalidateClientCheck(instanceId);
    if (dropChangedPins(instanceId, result.restoredSha1)) savePolicy();
    const bool consumed = result.ok() && UpdateRollback::consume(snapshot);
    const auto summary = MainWindow::tr("还原点 %1 · 恢复 %2 个，移除 %3 个。")
        .arg(when).arg(result.restored).arg(result.removed);
    const auto problemText = result.ok() && !consumed
        ? MainWindow::tr("文件已恢复，但未能整理还原点。请检查磁盘和文件占用。")
        : result.problems.join(QLatin1Char('\n'));
    // 任务历史只持久化标题和失败摘要，详细文件名仅保留在本次会话中。
    activity->tasks()->setTitleAndTarget(task, title + QStringLiteral(" · ") + summary, instanceId);
    if (consumed) {
        activity->tasks()->succeed(task, paths.join(QLatin1Char('\n')));
    } else {
        activity->tasks()->setDetail(task, paths.join(QLatin1Char('\n')));
        activity->finish(task, false, problemText, false);
    }
    m_owner.appendLog(MainWindow::tr("撤销「%1」上一次更新：恢复 %2 个、删除 %3 个、失败 %4 个。")
                          .arg(m_owner.instanceDisplayName(instanceId))
                          .arg(result.restored)
                          .arg(result.removed)
                          .arg(result.failed));
    if (!result.ok()) {
        // **一条失败不影响其余**（见 UpdateRollback::restore 那段）：照实说清现在是半新半旧，
        // 并且**留着回滚点**（下一次再按还能把没退回去的那几条退回来）。
        InlineMessage::warning(
            m_owner.m_ui->overlay(), MainWindow::tr("部分文件回滚失败"),
            MainWindow::tr("已恢复 %1 个文件，移除 %2 个文件，%3 个文件操作失败。\n\n%4\n\n回滚点已保留，可重试。")
                .arg(result.restored)
                .arg(result.removed)
                .arg(result.failed)
                .arg(result.problems.join(QStringLiteral("\n"))));
    } else if (!consumed) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("撤销上一次更新"), problemText);
    } else {
        m_owner.appendLog(
            MainWindow::tr("「%1」已恢复到更新前的状态。").arg(m_owner.instanceDisplayName(instanceId)));
    }
    // 放回去的那几条结论翻回「有新版本」，目标就是刚撤掉的那一版（#143）。
    const auto checked = m_owner.m_instanceUpdateResults.find(instanceId);
    if (checked == m_owner.m_instanceUpdateResults.end()) {
        // 从历史记录直接撤销时没有联网结果。空列表不能证明其它固定版本已经失效。
        return true;
    }
    {
        const QDir instanceDir(AppPaths::versionDir(instanceId));
        if (result.removed > 0) {
            checked->verdicts.removeIf([&](const ModDependencies::UpdateVerdict &v) {
                for (const auto &entry : snapshot.entries) {
                    if (!entry.existed && entry.relativePath == instanceDir.relativeFilePath(v.item.path)
                        && !QFileInfo::exists(v.item.path)) {
                        m_owner.m_instanceUpdateTargets[instanceId].remove(v.item.path);
                        return true;
                    }
                }
                return false;
            });
        }
        for (ModDependencies::UpdateVerdict &verdict : checked->verdicts) {
            const auto sha1 =
                result.restoredSha1.constFind(instanceDir.relativeFilePath(verdict.item.path));
            if (sha1 == result.restoredSha1.constEnd()) continue;
            // 连续撤销时，缓存的上一版不一定是这次恢复的文件。只有摘要一致才复用其依赖。
            const auto matches = [&](const ResourceCatalog::VersionEntry &version) {
                for (const auto &file : version.files)
                    if (file.sha1.compare(*sha1, Qt::CaseInsensitive) == 0) return true;
                return false;
            };
            const auto undone = verdict.currentVersion;
            const auto restored = matches(verdict.item.currentVersion) ? verdict.item.currentVersion :
                (matches(undone) ? undone : ResourceCatalog::VersionEntry{});
            verdict.item.sha1 = *sha1;
            verdict.item.currentVersion = restored;
            verdict.currentVersion = restored;
            if (verdict.state != ModDependencies::UpdateState::UpToDate) continue;
            if (matches(undone)) continue;
            m_owner.m_instanceUpdateTargets[instanceId].insert(verdict.item.path, undone);
            verdict.state = ModDependencies::UpdateState::Outdated;
            verdict.newerCount = 1;
        }
    }
    rebuildOutdatedPaths(instanceId);
    return true;
}
