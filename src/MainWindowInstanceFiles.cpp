/**
 * @file MainWindowInstanceFiles.cpp
 * @brief 实例文件与实例设置的读写接线：读一页、批量开关 / 删除、拷贝实例、导入存档、把设置落盘。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语是"某个实例目录里的东西"：`updateInstanceFiles()`（页键 → 哪一份页面数据）、
 * `toggleInstanceFiles()` / `deleteInstanceFiles()`、`copyInstanceTo()`（含后台拷贝）、
 * `importWorldInto()` / `renameInstanceWorld()`、`requestInstanceFileIcons()` /
 * `pushInstanceFileUpdates()`，以及实例设置落盘那一条 `applyInstanceSettings()`。
 * 从 `MainWindow.cpp` 分出来，"点了保存之后到底写了哪几个文件夹"只在一个文件里翻。
 *
 * 【判据不在这一层】
 *
 * 页键与页表的形状在 `InstanceSettingsDialog` / `InstanceFilesPage`；盘上的读写、事务登记
 * 与回收站在各自的 controller（`InstanceFileController` / `InstanceSettingsController` /
 * `InstanceTransferController`）；"哪些文件属于哪一页"的规则也在那边。
 */

#include "MainWindow.hpp"

// Linux 移植：相邻头文件引用使用 Windows 路径分隔符，Linux 编译需改用正斜杠。
#include "../ui/InlineMessage.hpp"
#include "../ui/InstanceFilesPage.hpp"
#include "../ui/InstanceSettingsDialog.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/InstanceFileController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "controllers/InstanceUpdateCheckController.hpp"
#include "controllers/ModUpdateController.hpp"
#include "controllers/ServerSettingsPageController.hpp"
#include "controllers/ServerRunController.hpp"
#include "controllers/ServerWorkspaceController.hpp"
#include "server/ServerContent.hpp"
#include "server/ServerProcess.hpp"
#include "server/ServerRegistry.hpp"
#include "server/ServerWriteGuard.hpp"
#include "controllers/InstanceSettingsController.hpp"
#include "controllers/InstanceTransferController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "manage/UpdateRollback.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/InstanceGroupStore.hpp"
#include "launcher/LauncherManager.hpp"
#include "manage/VersionManager.hpp"
#include "server/ServerInstallRun.hpp"
#include "tasks/TaskSnapshot.hpp"
#include "util/AppPaths.hpp"
#include "util/FileRename.hpp"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QRegularExpression>
#include "../ui/MainWindowUI.hpp"
#include <QTemporaryDir>
#include <QUrl>
#include <memory>

using namespace MainWindowViewData;

bool MainWindow::deleteInstanceFile(const QString &path) {
    return m_instanceFileController->remove(path);
}

bool MainWindow::removeInstanceFileUnasked(const QString &path, QString *problem) {
    return m_instanceFileController->removeUnasked(path, problem);
}

// ---------- 文件管理那几页的批量按钮----------
//
// 入口全是那一页发出的**一批路径**（见 `InstanceFilesPage::selectionBar()`）。三颗按钮
// 各自一件：更新 / 禁用·启用一把 / 删除一把。**全选 / 反选 / 取消**三颗不在这儿 —— 它们
// 只动选中集，一个字节的盘都不碰，所以那边自己就办了。
//
// 【为什么「更新」是一批下，不是一条一条走 `installResourceVersion()`】
// 逐条走做不到：`downloadResourceFiles()` 头一道闸就是 `downloadManager->isBusy()`，
// 第二发会被直接拒掉 —— 那一圈里只有第一条真下得动，剩下 N-1 条全是"已有下载任务正在
// 进行"的失败框。理由写在头文件那段里。

/// 排队中的一批「更新」的参数（点击时定死，开始时用）。
struct MainWindow::QueuedInstanceUpdate {
    QString server;
    std::function<bool()> reviewStillCurrent;
    QHash<QString, QPair<qint64, qint64>> stamps;
    QHash<QString, QString> originalHashes;
    QHash<QString, ResourceCatalog::VersionEntry> confirmedTargets;
    QString instanceId;
    QString instanceDir;
    QString gameRoot;
    QList<VersionManager::ResourceFile> files;
    QStringList relativePaths;
    QStringList updatedPaths;
    QString label;
    QHash<QString, QString> addedHashes;
};

namespace {
bool matchesModFile(const QString &path, qint64 size, const QString &sha1) {
    const QFileInfo info(path);
    if (size <= 0 || info.size() != size || !info.isFile() || info.isSymLink() || info.isJunction()) return false;
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha1);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) && file.error() == QFile::NoError &&
           QString::fromLatin1(hash.result().toHex()).compare(sha1, Qt::CaseInsensitive) == 0;
}
}

void MainWindow::updateInstanceFiles(const QString &instanceId, const QString &pageKey,
                                     const QStringList &paths, const ModUpdateReview &review) {
    if (instanceId.isEmpty() || paths.isEmpty()) {
        return;
    }
    // 落点由**页键**算（`mods` / `datapacks` / …，唯一出处在 instanceFileDirs()）。
    const bool serverScope = instanceId.startsWith(QStringLiteral("server:"));
    const QString server = serverScope ? instanceId.mid(7) : QString();
    QueuedInstanceUpdate request;
    request.reviewStillCurrent = review.stillCurrent;
    const auto &extras = review.extras;
    QString problem;
    if (serverScope) {
        if (server.isEmpty() || pageKey != QStringLiteral("mod") || !extras.isEmpty() ||
            !ServerWriteGuard::acquire(server, &problem) || !m_instanceUpdateCheck) {
            InlineMessage::warning(m_ui->overlay(), tr("更新失败"),
                problem.isEmpty() ? tr("文件位置已变化，请刷新后重试。") : problem);
            return;
        }
        request.server = server;
        for (const auto &path : paths) request.stamps.insert(path, m_instanceUpdateCheck->serverModStamp(path));
    } else {
        for (const auto &path : paths) {
            const QFileInfo info(path);
            request.stamps.insert(path, {info.size(), info.lastModified().toMSecsSinceEpoch()});
        }
    }
    for (const auto &v : m_instanceUpdateResults.value(instanceId).verdicts)
        if (request.stamps.contains(v.item.path)) request.originalHashes.insert(v.item.path, v.item.sha1);
    const QString instanceDir = serverScope ? ServerRegistry::workingDirectory(server) : AppPaths::versionDir(instanceId);
    const QString pageDir = serverScope ? QDir(instanceDir).filePath(QStringLiteral("mods"))
                                        : instanceFileDirs(instanceId).value(pageKey);
    if (!pageKey.isEmpty() && pageDir.isEmpty()) {
        // 正常走不到：这套东西只在那四个"能下载的"页上开（见 InstanceFilesPage）——
        // 但"哪几页"这个判据在 ui/ 那一边，这边不能假设递进来的键一定认得。
        InlineMessage::warning(m_ui->overlay(), tr("更新失败"),
                               tr("无法确定此页文件的下载目标。"));
        return;
    }
    // 一趟检测的结果（实例 id → 路径 → 换成哪一版）。**没查过 = 空表** —— 那时候一条都
    // 拼不出文件清单，下面那句会拦住（见那一段）。
    const QHash<QString, ResourceCatalog::VersionEntry> targets =
        m_instanceUpdateTargets.value(instanceId);

    // 共享下载器忙时不再拒绝，而是排进任务队列（#355）。回滚点挪到**开始时**才摆：
    // 排队期间用户还可能去动这几个文件，提前抄的那一份就不是更新前的样子了。
    QList<VersionManager::ResourceFile> files;
    QStringList skipped;
    /// 和 `files` **一一对应**的那两条：实例内相对路径（回滚点要它）和盘上那个绝对路径
    /// （收尾时按文件名找回来用）。**不是 `paths`** —— 那里面还夹着被跳过的那几条。
    QStringList relativePaths;
    QStringList updatedPaths;
    for (const QString &path : paths) {
        const auto it = targets.constFind(path);
        const ResourceCatalog::FileEntry *file =
            it == targets.constEnd() ? nullptr : it->primaryFile();
        if (serverScope) {
            static const QRegularExpression sha(QStringLiteral("\\A[0-9a-fA-F]{40}\\z"));
            const QFileInfo info(path);
            const QUrl url(file ? file->url : QString());
            if (!file || !file->unavailableNote.isEmpty() || !url.isValid() || url.host().isEmpty() ||
                (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("http")) ||
                !url.userInfo().isEmpty() || !file->filename.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) ||
                file->size <= 0 || !sha.match(file->sha1).hasMatch() || updatedPaths.contains(path) ||
                !m_instanceOutdatedPaths.value(instanceId).contains(path) ||
                !sha.match(request.originalHashes.value(path)).hasMatch() || !request.stamps.contains(path) ||
                !info.isAbsolute() || info.absolutePath() != QDir(pageDir).absolutePath() ||
                !ServerContent::isContentFileName(ServerContent::Kind::Mods, info.fileName()) ||
                !ServerWriteGuard::acquireFileInDirectory(server, pageDir, info.fileName(), &problem)) {
                InlineMessage::warning(m_ui->overlay(), tr("更新失败"),
                    problem.isEmpty() ? tr("文件「%1」已变化，请刷新后重试。").arg(info.fileName()) : problem);
                return;
            }
        }
        if (file == nullptr || file->url.isEmpty() || file->filename.isEmpty()) {
            // 两种来路合成一句：①这一条没在上一趟检测的结果里（用户是先勾上再点更新、
            // 而那份结果里没有它 —— 比如他勾的是一条"说不清"的）；②那一版接口没给地址
            // （CurseForge 的作者关掉了第三方分发）。
            skipped.append(QFileInfo(path).fileName());
            continue;
        }
        // 必须按**盘上这个文件自己的名字**就地换：按接口给的文件名下到"这一页那个
        // 目录"里的话，两家接口给的文件名常常和盘上那一个不一样（`sodium-fabric-0.6.13.jar`
        // vs `sodium-0.6.13.jar`）⇒ 换完之后盘上**多出一个 jar、旧的还在**，游戏同时加载
        // 两个同名模组那一类怪事就是从这儿来的，而且"按几次更新就多几份"。
        // NOTE: 这一条也让回滚点那本账成立 —— 它记的是**盘上这个文件**（相对路径），
        // 换个名字的话还原回去的就不是原来那一个了。
        const QFileInfo info(path);
        VersionManager::ResourceFile resourceFile;
        resourceFile.url = file->url;
        resourceFile.filename = info.fileName();
        resourceFile.dir = info.absolutePath();
        resourceFile.sha1 = file->sha1;
        resourceFile.size = file->size;
        files.append(resourceFile);
        // `relativePaths` 是**相对实例目录**那一条（`mods/foo.jar`，不是 `foo.jar`）——
        // 回滚点照着它去实例里找回原文件（见 UpdateRollback::create）。写成光文件名的
        // 话，回滚点会以为"原来没有这个文件"，撤销那一下做的就是**删掉它**。
        relativePaths.append(QDir(instanceDir).relativeFilePath(path));
        updatedPaths.append(path);
        if (!serverScope) request.confirmedTargets.insert(path, it.value());
    }
    if (files.isEmpty()) {
        // 一条都拼不出来：多半是**还没查过**（那一页上「可更新」的计数是 0、按钮本该是灰的，
        // 所以正常也走不到这儿）。说清下一步怎么办，别只是"没反应"。
        InlineMessage::warning(m_ui->overlay(), tr("更新失败"),
                               tr("未找到这些文件的可用更新。请在模组页重新检查更新。"));
        return;
    }
    if (!skipped.isEmpty()) {
        // 只记账不弹框：这一批**已经开起来了**，再插一个框等于让用户白点一次。
        appendLog(tr("以下项目未查到可更新的版本，未一并更新：%1").arg(skipped.join(QStringLiteral("、"))));
    }

    for (const auto &extra : extras) {
        const auto &item = extra.file;
        const QString path = QDir(pageDir).filePath(item.filename);
        const QString relative = QDir(instanceDir).relativeFilePath(path);
        if (!skipped.isEmpty() || !InstanceFiles::validateFileName(item.filename).isEmpty() ||
            !item.filename.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) ||
            updatedPaths.contains(path, Qt::CaseInsensitive) || QFileInfo::exists(path) ||
            QFileInfo::exists(path + QStringLiteral(".disabled"))) {
            InlineMessage::warning(m_ui->overlay(), tr("更新清单已变化"), tr("文件位置已变化，请刷新后重试。"));
            return;
        }
        VersionManager::ResourceFile file;
        file.filename = item.filename;
        file.dir = pageDir;
        file.sha1 = item.sha1;
        file.size = item.size;
        file.url = item.url;
        files.append(file);
        updatedPaths.append(path);
        relativePaths.append(relative);
        request.addedHashes.insert(relative, item.sha1.toLower());
    }

    // ---------- 这一批的名字 + 任务账本 ----------
    //
    // 名字里带上数量 —— 收尾那句要能自己说清是哪一批。★ 这个名字**同时是**账本认这一批的
    // 钥匙（见 m_updateBatch 那段）：下载器回来的只有"文件名"，而"文件名 → 第几步"这层
    // 对应关系只有这一处知道。
    const QString display = serverScope ? instanceId : instanceDisplayName(instanceId);
    const QString label = tr("「%1」中的 %2 个更新")
                              .arg(display)
                              .arg(files.size());
    // 一个资源一步（「更新任务显示每个资源的结果，不只显示总数」）。
    QList<Tasks::TaskStep> steps;
    for (int i = 0; i < files.size(); ++i) {
        steps.append({files.at(i).filename, Tasks::TaskStepState::Pending, QString()});
    }
    DownloadQueueController::Job job;
    job.kind = Tasks::TaskKind::Download;
    job.title = tr("更新「%1」的 %2 个模组").arg(display).arg(files.size());
    job.target = instanceId;
    job.steps = steps;
    // 同一批更新只排一次（排队期间「更新」按钮仍点得到）。
    job.reservedLabel = label;
    request.instanceId = instanceId;
    request.instanceDir = instanceDir;
    request.gameRoot = AppPaths::minecraftDir();
    request.files = files;
    request.relativePaths = relativePaths;
    request.updatedPaths = updatedPaths;
    request.label = label;
    job.start = [this, request](Tasks::TaskId task) { startInstanceUpdate(task, request); };
    QString queueProblem;
    bool waiting = false;
    if (m_downloadQueue->enqueue(std::move(job), &queueProblem, &waiting) == Tasks::invalidTaskId()) {
        InlineMessage::information(m_ui->overlay(), tr("无法加入任务队列"), queueProblem);
        return;
    }
    showStartNotice((waiting ? tr("「%1」的模组更新已加入队列，轮到后开始更新。")
                             : tr("已开始更新「%1」的模组，可在任务中心查看进度。"))
                        .arg(display));
}

void MainWindow::startInstanceUpdate(Tasks::TaskId task, const QueuedInstanceUpdate &request) {
    const QString &instanceId = request.instanceId;
    const QString &instanceDir = request.instanceDir;
    const QString &gameRoot = request.gameRoot;
    auto files = request.files;
    const QStringList &relativePaths = request.relativePaths;
    const QStringList &updatedPaths = request.updatedPaths;
    const QString &label = request.label;
    // 开始时只静默复核（#160）：实例被移除、游戏目录被换了就记失败，不弹框。
    QString problem;
    const auto server = request.server;
    const auto verifyServer = [this, &request]() -> QString {
        const QString id = request.server;
        const auto *process = m_serverWorkspace->process(id);
        if (m_serverRun->fileBusy(id) || m_serverRun->isStarting(id) || ServerRegistry::worldLockedExternally(id) ||
            (process && process->isRunning()) || (m_serverInstall && m_serverInstall->isRunning()))
            return MainWindowUI::serverSettingsRunningNote();
        QString why;
        if (QDir(AppPaths::minecraftDir()) != QDir(request.gameRoot) || !ServerWriteGuard::acquire(id, &why) ||
            QDir(ServerRegistry::workingDirectory(id)) != QDir(request.instanceDir))
            return tr("文件位置已变化，请刷新后重试。");
        const QDir mods(QDir(request.instanceDir).filePath(QStringLiteral("mods")));
        for (const auto &path : request.updatedPaths) {
            const QFileInfo info(path);
            const auto stamp = request.stamps.value(path);
            if (info.absolutePath() != mods.absolutePath() ||
                !ServerWriteGuard::acquireFileInDirectory(id, mods.absolutePath(), info.fileName(), &why) ||
                info.lastModified().toMSecsSinceEpoch() != stamp.second ||
                info.size() != stamp.first)
                return tr("文件「%1」已变化，请刷新后重试。").arg(info.fileName());
        }
        return {};
    };
    if (!server.isEmpty()) {
        problem = verifyServer();
    } else if (QDir(AppPaths::minecraftDir()) != QDir(gameRoot)) {
        problem = tr("游戏目录已切换，未开始更新。");
    } else if (QDir(AppPaths::versionDir(instanceId)) != QDir(instanceDir) || !QDir(instanceDir).exists()) {
        problem = tr("目标实例已移除，未开始更新。");
    } else if (installingVersionIds().contains(instanceId) ||
               (m_launcherManager && m_launcherManager->isVersionRunning(instanceId))) {
        problem = tr("请关闭游戏，并等待实例安装完成。");
    } else {
        for (const auto &path : updatedPaths) {
            const QFileInfo info(path);
            const auto stamp = request.stamps.constFind(path);
            if (!RestoreJournal::ordinaryPath(instanceDir, path) ||
                (stamp == request.stamps.cend()
                    ? info.exists() || QFileInfo::exists(path + QStringLiteral(".disabled"))
                    : !info.isFile() || info.size() != stamp->first ||
                      info.lastModified().toMSecsSinceEpoch() != stamp->second)) {
                problem = tr("文件「%1」已变化，请刷新后重试。").arg(info.fileName());
                break;
            }
        }
    }
    if (problem.isEmpty() && request.reviewStillCurrent && !request.reviewStillCurrent())
        problem = tr("模组清单、游戏版本或加载器已变化，请重新检查更新。");
    if (!problem.isEmpty()) {
        appendLog(tr("「%1」未更新：%2").arg(server.isEmpty() ? instanceDisplayName(instanceId) : instanceId, problem));
        finishTask(task, false, problem);
        return;
    }

    // ---------- 回滚点（「更新前创建轻量回滚点，失败时可恢复原文件」）----------
    //
    // **动手之前**摆好，摆不成就**整个停下来**（见 UpdateRollback::create 那段：用户是
    // 看着"能退回来"这句话才按下去的，抄不出来还硬更新比没有这个功能更糟）。
    // 排到这里时已经没有提示框可弹（#160），原因写进任务和日志。
    std::function<UpdatePublishResult(bool)> publish;
    std::function<bool()> ownsRollback;
    QString stagingName;
    if (!server.isEmpty() || !request.addedHashes.isEmpty()) {
        // 只下载到同盘独立目录，核验整批后发布，失败时先恢复主件。
        auto stage = std::make_shared<QTemporaryDir>(
            QDir(instanceDir).filePath(QStringLiteral(".wtfml-mod-update-XXXXXX")));
        if (!stage->isValid()) {
            finishTask(task, false, stage->errorString());
            return;
        }
        stagingName = QDir(stage->path()).dirName();
        for (auto &file : files) file.dir = stage->path();
        if (!server.isEmpty()) m_serverRun->setFileBusy(server, true);
        // 两端各自检查占用并持锁。客户端补前置时也需要整批暂存。
        const QString root = server.isEmpty() ? instanceDir : AppPaths::serverDir(server);
        publish = [request, stage, root](bool downloaded) -> UpdatePublishResult {
            const auto safe = [&](const QString &path) { return RestoreJournal::ordinaryPath(root, path); };
            if (!safe(stage->path())) {
                stage->setAutoRemove(false);
                return {tr("文件位置已变化，请刷新后重试。")};
            }
            if (!downloaded) return {tr("更新失败")};
            for (int i = 0; i < request.files.size(); ++i) {
                const auto &file = request.files.at(i);
                const QString live = request.updatedPaths.at(i);
                const QString update = stage->filePath(file.filename);
                if (!safe(live) || (request.stamps.contains(live)
                        ? !matchesModFile(live, request.stamps.value(live).first, request.originalHashes.value(live))
                        : QFileInfo::exists(live) || QFileInfo::exists(live + QStringLiteral(".disabled"))))
                    return {tr("文件「%1」已变化，请刷新后重试。").arg(file.filename)};
                if (!safe(update) || !matchesModFile(update, file.size, file.sha1))
                    return {tr("下载的「%1」未通过完整性校验，原文件未改变。").arg(file.filename)};
            }
            // 外部脚本可以在下载或核验期间启动服务端。发布前按入队时的目录再次检查。
            if (!request.server.isEmpty() && ServerRegistry::worldLockedInDirectory(root))
                return {MainWindowUI::serverSettingsRunningNote()};
            int saved = 0;
            QString issue;
            const auto original = [stage](int i) { return stage->filePath(QStringLiteral("%1.original").arg(i)); };
            for (int i = 0; i < request.files.size(); ++i) {
                const auto &file = request.files.at(i);
                const QString live = request.updatedPaths.at(i);
                if (!request.stamps.contains(live)) {
                    // 新前置没有原件。独占发布，外部同名文件出现时保留它。
                    const auto update = stage->filePath(file.filename);
                    if (!safe(live) || !safe(update) || QFileInfo::exists(live + QStringLiteral(".disabled")) ||
                        !FileRename::moveNoReplace(update, live)) {
                        issue = tr("无法替换「%1」，请检查文件是否被占用。").arg(file.filename);
                        break;
                    }
                    ++saved;
                    continue;
                }
                if (!safe(live) || !safe(original(i)) || !FileRename::moveNoReplace(live, original(i))) {
                    issue = tr("无法暂存「%1」，请检查文件是否被占用。").arg(file.filename);
                    break;
                }
                ++saved;
                // 等待读取句柄释放期间，外部工具也可能写入。先核对刚移出的原件再发布。
                if (!matchesModFile(original(i), request.stamps.value(live).first, request.originalHashes.value(live))) {
                    issue = tr("文件「%1」已变化，请刷新后重试。").arg(file.filename);
                    break;
                }
                const auto update = stage->filePath(file.filename);
                if (!safe(update) || !safe(live) || !FileRename::moveNoReplace(update, live)) {
                    issue = tr("无法替换「%1」，请检查文件是否被占用。").arg(file.filename);
                    break;
                }
            }
            if (issue.isEmpty()) return {};
            const auto hasOriginal = [&](int i) { return request.stamps.contains(request.updatedPaths.at(i)); };
            const bool restored = UpdateRollback::unwindStaged(saved, hasOriginal, [&](int i) {
                const auto &file = request.files.at(i);
                const auto live = request.updatedPaths.at(i);
                if (!safe(live) || !safe(original(i))) return false;
                if (QFileInfo::exists(live) && (!matchesModFile(live, file.size, file.sha1) ||
                    !FileRename::moveNoReplace(live, stage->filePath(file.filename)))) return false;
                return !hasOriginal(i) || FileRename::moveNoReplace(original(i), live);
            });
            if (!restored) {
                stage->setAutoRemove(false);
                return {tr("部分文件未能恢复，原文件保留在「%1」。").arg(stage->path()), true};
            }
            return {issue};
        };
    }
    if (server.isEmpty()) {
        QString rollbackProblem;
        // 第一次更新老实例时补齐稳定标识，分组和置顶也一起换键。
        const QString oldKey = instanceKey(instanceId);
        const QString owner = RestoreJournal::ordinaryPath(instanceDir, AppPaths::versionMetaPath(instanceId))
                                  ? m_versionManager->ensureInstanceId(instanceId) : QString();
        if (owner.isEmpty() || (m_groupStore && !m_groupStore->rekey(oldKey, owner, &rollbackProblem))) {
            if (rollbackProblem.isEmpty())
                rollbackProblem = tr("无法保存实例标识，请检查实例目录的写入权限。");
            finishTask(task, false, tr("无法为待更新文件创建回滚点，已取消更新。%1").arg(rollbackProblem));
            return;
        }
        QHash<QString, QString> afterHashes;
        for (qsizetype i = 0; i < request.files.size(); ++i)
            afterHashes.insert(relativePaths.at(i), request.files.at(i).sha1);
        const UpdateRollback::Snapshot snapshot =
            UpdateRollback::create(instanceDir, instanceId, relativePaths, &rollbackProblem,
                                   /*keepPrevious=*/true, request.addedHashes, afterHashes, task, stagingName, owner);
        if (!snapshot.isValid()) {
            appendLog(tr("「%1」未更新，创建回滚点失败（%2）。")
                          .arg(instanceDisplayName(instanceId), rollbackProblem));
            finishTask(task, false, tr("无法为待更新文件创建回滚点，已取消更新。%1").arg(rollbackProblem));
            return;
        }
        ownsRollback = [instanceId, owner, task, dir = snapshot.dir, created = snapshot.createdAt] {
            const auto point = UpdateRollback::read(instanceId);
            return point.isValid() && point.dir == dir && point.ownerId == owner &&
                   point.taskId == task && point.createdAt == created;
        };
        // 确认前已由来源识别读过摘要。复用快照摘要拦截同尺寸、同时间戳的外部替换。
        for (const auto &entry : snapshot.entries) {
            const auto path = QDir(instanceDir).filePath(entry.relativePath);
            const auto hash = request.originalHashes.value(path);
            if (!hash.isEmpty() && entry.sha1.compare(hash, Qt::CaseInsensitive) != 0) {
                if (ownsRollback()) UpdateRollback::discard(instanceId);
                finishTask(task, false, tr("文件「%1」已变化，请刷新后重试。").arg(entry.relativePath));
                return;
            }
        }
        appendLog(tr("更新前已保存回滚点：%1 个文件（%2）。")
                      .arg(snapshot.fileCount())
                      .arg(InstanceFilesPage::formatSize(snapshot.totalBytes())));

    }
    m_updateBatch = UpdateBatchRun{};
    m_updateBatch.publishStaged = publish;
    m_updateBatch.ownsRollback = ownsRollback;
    m_updateBatch.stagedClient = !request.addedHashes.isEmpty();
    if (m_updateBatch.stagedClient) markFileOperationBusy(instanceId);
    m_updateBatch.label = label;
    m_updateBatch.instanceId = instanceId;
    m_updateBatch.confirmedTargets = request.confirmedTargets;
    for (int i = 0; i < files.size(); ++i) {
        const QString name = files.at(i).filename;
        // 文件名 → 步骤下标。★ 同名多条时按**先后**取（`takeFirst()`），所以这里 append
        // 的顺序就是它们下完报回来的顺序。
        m_updateBatch.pendingSteps[name].append(i);
        // 文件名 → 盘上那条的路径（成功之后要从「可更新」名单里摘的**就是它**）。
        m_updateBatch.pathByFileName.insert(name, updatedPaths.value(i));
    }
    m_updateBatch.task = task;
    m_activityCenter->tasks()->setProgress(m_updateBatch.task, 0, static_cast<qint64>(files.size()));
    // 下载期间按原任务转发进度。收尾时清除归属，不能绕过模组预检和还原点直接重试下载。
    if (!publish) m_downloadTaskLedger->setOwner(m_updateBatch.task);

    appendLog(tr("正在更新 %1（%2）。")
                  .arg(label, QDir::toNativeSeparators(files.first().dir)));
    // `busyInstanceId` 给这个实例：正在往它的 `mods/` 里写文件（见 downloadResourceFiles
    // 里那段 —— 界面靠它把这一个实例从"能启动"里滤掉）。
    //
    // NOTE: 那个 `destinationDir` 形参现在只当**兜底**用（每条自己带 `dir`，见上面那段）；
    // 传第一条的目录 —— 它非空就行（那一处只判空）。
    if (!m_versionManager->downloadResourceFiles(files.first().dir, instanceId, label, files)) {
        if (publish) {
            if (m_updateBatch.task == task) finishUpdateBatch(false, tr("无法开始批量更新。"));
            return;
        }
        // 没开起来：账本里那一条**当场收尾**（它占着队列，留着后面的任务就永远等它），
        // 回滚点也一起撤掉（一个字节都没动过，留着只会让历史记录里那颗「撤销上一次更新」
        // 指向一次没发生的更新）。
        if (m_updateBatch.task != task) return; // 同步终态信号已经完成收尾。
        m_activityCenter->tasks()->fail(m_updateBatch.task, tr("无法开始批量更新。"));
        m_downloadTaskLedger->clearOwnerIf(m_updateBatch.task);
        m_updateBatch = UpdateBatchRun{};
        if (ownsRollback && ownsRollback()) UpdateRollback::discard(instanceId);
    }
    // NOTE: 这一批下完之后**不刷新那一页**。理由：换的是同一个文件名，列表上那一行
    // 一个字都不会变；而"可更新"那几颗计数在收尾时按**真换成功的**那几条摘掉
    // （见 finishUpdateBatch）。
}

void MainWindow::toggleInstanceFiles(const QStringList &paths, bool disable) {
    m_instanceFileController->toggleMany(paths, disable);
}

void MainWindow::deleteInstanceFiles(const QStringList &paths) {
    m_instanceFileController->removeMany(paths);
}

bool MainWindow::copyInstanceTo(const QString &sourceId, const QString &destGameFolder,
                                const QString &newName) {
    return m_instanceTransferController->copyInstance(sourceId, destGameFolder, newName);
}

void MainWindow::copyInstanceToInBackground(const QString &sourceId,
                                            const QString &destGameFolder,
                                            const QString &newName) {
    m_instanceTransferController->copyInstanceInBackground(sourceId, destGameFolder, newName);
}

bool MainWindow::importWorldInto(const QString &instanceId, const QString &worldDir,
                                 const QString &name) {
    return m_instanceTransferController->importWorld(instanceId, worldDir, name);
}

bool MainWindow::renameInstanceWorld(const QString &instanceId, const QString &worldDir,
                                     const QString &newName) {
    return m_instanceTransferController->renameWorld(instanceId, worldDir, newName);
}

// ---------- 「文件管理」那几页的图标----------
//
// 入口由 InstanceDialogController 调用；扫描状态、缓存和资源映射归 InstanceIconController。

void MainWindow::requestInstanceFileIcons(InstanceSettingsDialog *dialog, const QString &versionId) {
    m_instanceIconController->requestInstanceFileIcons(dialog, versionId);
}

void MainWindow::pushInstanceFileUpdates(InstanceSettingsDialog *dialog,
                                         const QString &instanceId) {
    if (dialog == nullptr) {
        // 这一页已经收掉了（或者压根没开着）——那就不递，盘上那份账照样记着
        // （下一次开这一页时由开页那条路补上，见调用点）。
        return;
    }
    // 键在不在 = **查过没有**，值是查出来可更新的那些路径。
    //
    // 这一份账（`m_instanceOutdatedPaths`）是**检查更新**那一趟的，不是图标那一套 ——
    // 所以留在这一层，不归 InstanceIconController。
    const auto it = m_instanceOutdatedPaths.constFind(instanceId);
    const bool checked = it != m_instanceOutdatedPaths.constEnd();
    // 箭头的悬停提示（当前 / 最新版本和发布时间）和右键更新日志的链接，取自同一趟检测的结论。
    QHash<QString, UpdateArrowInfo> info;
    if (checked) {
        const QString gameVersion =
            dependencyTargetFor(instanceId, ResourceCatalog::Source::Modrinth).gameVersion;
        const auto targets = m_instanceUpdateTargets.value(instanceId);
        for (const auto &verdict : m_instanceUpdateResults.value(instanceId).verdicts) {
            const auto target = targets.value(verdict.item.path);
            const auto key = UpdatePolicy::storeKey(AppPaths::versionDir(instanceId),
                                                    InstanceFilesPage::identityPath(verdict.item.path));
            const auto policy = UpdatePolicy::entryOf(m_modUpdates->policy(), instanceId, key);
            UpdateArrowInfo entry;
            entry.canIgnore = verdict.state == ModDependencies::UpdateState::Outdated && !target.id.isEmpty();
            entry.canPin = !verdict.item.sha1.isEmpty();
            entry.ignored = entry.canIgnore && policy.ignoreVersionId == target.id;
            entry.pinned = entry.canPin && policy.pinnedSha1 == verdict.item.sha1;
            if (verdict.state != ModDependencies::UpdateState::Outdated) {
                if (entry.canPin) info.insert(verdict.item.path, entry);
                continue;
            }
            entry.currentVersion = verdict.currentVersion.versionNumber;
            entry.currentAge = ResourceCatalog::relativeTimeText(verdict.currentVersion.datePublished);
            entry.latestVersion =
                target.versionNumber.isEmpty() ? verdict.latestVersionNumber : target.versionNumber;
            entry.latestAge = ResourceCatalog::relativeTimeText(target.datePublished);
            // 一条已装的模组只记着一个来源（检测时问到的那一家）：只有那一边有链接。
            if (verdict.item.source == ResourceCatalog::Source::Modrinth) {
                if (!verdict.item.projectId.isEmpty()) {
                    entry.modrinthChangelogUrl =
                        ResourceCatalog::projectPageUrl(ResourceCatalog::Source::Modrinth,
                                                        ResourceCatalog::Kind::Mod, verdict.item.projectId) +
                        QStringLiteral("/changelog") +
                        (gameVersion.isEmpty()
                             ? QString()
                             : QStringLiteral("?g=") + QString::fromLatin1(QUrl::toPercentEncoding(gameVersion)));
                }
            } else {
                // CurseForge 的网址按 slug 拼，slug 在文件页反查回来的那份命中里。
                QString key;
                const QString slug = m_instanceIconController->fileResourceIconKey(verdict.item.path, &key)
                                         ? m_resourceHits.value(key).slug
                                         : QString();
                const QString page = ResourceCatalog::projectPageUrl(
                    ResourceCatalog::Source::CurseForge, ResourceCatalog::Kind::Mod, slug);
                if (!page.isEmpty()) entry.curseforgeChangelogUrl = page + QStringLiteral("/files");
            }
            info.insert(verdict.item.path, entry);
        }
    }
    dialog->setFileUpdates(checked ? it.value() : QStringList(), checked, info);
}

bool MainWindow::applyInstanceSettings(const QString &versionId,
                                      InstanceSettingsDialog &dialog) {
    // 那一整套（补稳定 id → 搬归属键 → 拼字段 → 图标那几个字节 → 写 meta →
    // 判要不要重扫树 → 分组/置顶那三条规则）归 `InstanceSettingsController::apply()`。
    // 这一层剩下的是**只有它能做的那一半**：把对话框现读成一份 `Edit`（那些值），以及
    // 回答"它老家本来在哪一组"（`homeGroupIdOf()`，显示层那一套）。
    //
    // NOTE: 这个适配器只能留在这一层 —— `InstanceSettingsDialog` 是 `ui/` 的类型，而
    // controller 那一层不许 include `ui/`。所以"能验得了"这件事靠的是把 `Edit`
    // 切出来：`applyInstanceSettings()` 收对话框引用、验证工程驱动不了它，而
    // `apply()` 收的是纯值，验得了。
    const InstanceSettingsDialog::Override override = dialog.override();

    InstanceSettingsController::Edit edit;
    edit.java = toSettingsOverride(override);
    edit.extraJvmArgs = dialog.appendJvmArgs();
    edit.gameArgs = override.gameArgs;
    edit.window = toWindowOverride(override);
    edit.warnJavaMismatch = dialog.warnJavaMismatch();
    edit.iconChoice = dialog.iconChoice();
    edit.pickedIconPath = dialog.pickedIconPath();
    edit.pickedIconImage = dialog.pickedIconImage();
    // 这个常量住在 ui/ 那一侧（它是对话框上那一格显示成「本地那张」的判据）⇒ 从这里填进去，
    // controller 那边**不抄一份**。
    edit.localIconValue = InstanceSettingsDialog::localIconValue();
    edit.pageChoices = dialog.pageChoices();
    edit.pinned = dialog.pinned();
    edit.chosenGroupId = dialog.chosenGroupId();
    // "老家"要按版本分类现算 —— 那一位住在这一层（`homeGroupIdOf()`，实例树上那一行画在
    // 哪个组里用的也是它）。
    edit.homeGroupAtOpen =
        homeGroupIdOf(m_groupStore, instanceKey(versionId),
                      m_versionManager->displayParts(versionId), m_versionManager,
                      knownGroupIdsOf(m_groupStore));

    bool pickedIconStored = false;
    const bool ok = m_instanceSettings->apply(versionId, edit, &pickedIconStored);
    // 那张图**真落进实例目录了** ⇒ 让对话框忘掉源路径。留着的话，往后每一
    // 次"改了就写"（改个内存、勾个开关）都会**再从那个源文件抄一遍** —— 而那张图早就不
    // 需要了；用户把源文件挪走/删掉之后，下一次保存还会平白弹一句「图标没保存」（盘上
    // 明明已经是这张图）。meta 没写成（`!ok`）时**不清**：这一次等于没成，还得靠它重试。
    if (ok && pickedIconStored) {
        dialog.markPickedIconSaved();
    }
    return ok;
}
