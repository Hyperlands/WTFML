#include "controllers/ResourceInstallController.hpp"
#include <QCoreApplication>

#include <QDir>
#include <QComboBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QSet>
#include <QSettings>
#include <QStringList>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>

#include "MainWindow.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/ImportController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "controllers/ResourcePageController.hpp"
#include "download/ModDependencies.hpp"
#include "download/ModNameIndex.hpp"
#include "download/DownloadCheckpoint.hpp"
#include "download/ResourceStore.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/ModpackExport.hpp"
#include "manage/ModpackImport.hpp"
#include "manage/VersionManager.hpp"
#include "presets/InstalledModInventory.hpp"
#include "server/ServerRegistry.hpp"
#include "settings/LauncherSettings.hpp"
#include "tasks/TaskManager.hpp"
#include "InlineMessage.hpp"
#include "InstanceSettingsDialog.hpp"
#include "MainWindowUI.hpp"
#include "OverlayHost.hpp"
#include "util/AppPaths.hpp"

using MainWindowViewData::loaderGroupKey;

namespace {
struct DependencyIdentity {
    QString projectKey;
    QString versionId;
};

QString dependencyProjectKey(ResourceCatalog::Source source, const QString &projectId) {
    return ResourceCatalog::sourceKey(source) + QLatin1Char(':') + projectId;
}

Presets::InstalledModInventory readDependencyInventory(
    const QString &root, const QHash<QString, DependencyIdentity> &byHash,
    ResourceCatalog::Source source, const QString &modrinthBase,
    const QString &curseForgeKey, const QString &curseForgeBase) {
    auto inventory = Presets::scanInstalledMods(root, nullptr);
    if (!inventory.problem.isEmpty()) return inventory;
    const QString prefix = dependencyProjectKey(source, {});
    QStringList unknownHashes;
    QHash<QString, quint32> fingerprints;
    QList<quint32> requestedFingerprints;
    for (auto &file : inventory.files) {
        const auto match = byHash.constFind(file.sha1);
        if (match != byHash.cend() && !match->projectKey.isEmpty()) {
            file.projectKey = match->projectKey;
            file.versionId = match->versionId;
        }
        if (file.projectKey.startsWith(prefix)) continue;
        file.projectKey.clear();
        file.versionId.clear();
        if (source == ResourceCatalog::Source::Modrinth) {
            unknownHashes.append(file.sha1);
        } else {
            ModpackExport::FileHashes hashes;
            if (DownloadCheckpoint::safePath(file.path) &&
                ModpackExport::hashFile(file.path, true, &hashes, nullptr) &&
                hashes.fingerprintOk && hashes.sha1 == file.sha1) {
                fingerprints.insert(file.sha1, hashes.fingerprint);
                requestedFingerprints.append(hashes.fingerprint);
            }
        }
    }
    if (unknownHashes.isEmpty() && requestedFingerprints.isEmpty()) return inventory;

    VersionManager worker;
    worker.setModrinthApiBaseOverride(modrinthBase);
    worker.setCurseForgeApiKey(curseForgeKey);
    worker.setCurseForgeApiBaseOverride(curseForgeBase);
    QHash<QString, ModpackExport::ModrinthHit> modrinth;
    QHash<quint32, ModpackExport::CurseForgeHit> curseForge;
    if (source == ResourceCatalog::Source::Modrinth) {
        inventory.problem = worker.lookupModrinthVersionFiles(unknownHashes, &modrinth);
    } else {
        inventory.problem = worker.lookupCurseForgeFingerprints(requestedFingerprints, &curseForge);
    }
    for (auto &file : inventory.files) {
        if (!file.projectKey.isEmpty()) continue;
        if (source == ResourceCatalog::Source::Modrinth) {
            const auto hit = modrinth.constFind(file.sha1);
            if (hit != modrinth.cend() && !hit->projectId.isEmpty()) {
                file.projectKey = prefix + hit->projectId;
                file.versionId = hit->versionId;
            }
        } else {
            const auto fingerprint = fingerprints.constFind(file.sha1);
            if (fingerprint == fingerprints.cend()) continue;
            const auto hit = curseForge.constFind(*fingerprint);
            if (hit != curseForge.cend() && hit->projectId > 0 &&
                (hit->sha1.isEmpty() || hit->sha1.compare(file.sha1, Qt::CaseInsensitive) == 0)) {
                file.projectKey = prefix + QString::number(hit->projectId);
                file.versionId = hit->fileId > 0 ? QString::number(hit->fileId) : QString();
            }
        }
    }
    return inventory;
}

bool occupiedDownloadPath(const QString &path) {
    const QFileInfo info(path);
    return info.exists() || info.isSymLink() || info.isJunction();
}
}

struct ResourceInstallController::QueuedDownload {
    QString destinationDir;
    QString instanceId;
    QString label;
    QList<VersionManager::ResourceFile> files;
    InstallTarget target;
    QString gameRoot;
    // 整合包一键安装那一单（modpackPath 空 = 普通资源）。
    QString modpackPath;
    QString confirmedName;
    QString projectIconId;
    QString displayTitle;
    ModpackImport::Origin packOrigin;
    int dependencyCount = 0;
    QString dependencyDir;
    bool dependenciesOnly = false;  // 只补前置：提示换一句
    bool preserveExisting = false;
    QStringList otherModFileNames;
    // 服务端包那一单（serverPackPath 空 = 不是）。下完解压成一台服务端，不进实例目录。
    QString serverPackPath;
    QString serverPackName;
    QString serverPackTitle;
};

ResourceInstallController::ResourceInstallController(MainWindow *owner) : QObject(owner), m_owner(*owner) {
    // 无界面安装只在自己搜的时候接这一发；界面上的搜索回复由 `ResourceSearchController`
    // 按它自己的钥匙认（两边的钥匙都带自己的消费方名字，不会互相顶掉）。
    if (m_owner.m_resourceStore != nullptr) {
        connect(m_owner.m_resourceStore, &ResourceStore::searchFinished, this,
                &ResourceInstallController::onHeadlessSearchFinished);
    }
}

std::optional<ResourceInstallController::InstallTarget>
ResourceInstallController::selectTarget(ResourceCatalog::Kind kind,
                                        const ResourceCatalog::VersionEntry &version) {
    MainWindow &owner = m_owner;
    if (kind == ResourceCatalog::Kind::Modpack) {
        return InstallTarget{AppPaths::modpackCacheDir(), {}, {}};
    }

    const QString folder = ResourceCatalog::folderForKind(kind);
    if (folder.isEmpty()) {
        return std::nullopt;
    }
    const QString defaultId = owner.resourceDownloadDefaultInstanceId();
    const QDir versionsDir(AppPaths::versionsDir());
    if (owner.m_settings->downloadAutoIntoInstance()) {
        auto rows = owner.currentFolderInstancePickerRows(defaultId);
        for (auto &row : rows) {
            const QString game = owner.m_versionManager->instanceGameVersion(row.id);
            if (!game.isEmpty() && !version.gameVersions.isEmpty() &&
                !version.gameVersions.contains(game)) {
                row.subtitle += QStringLiteral(" · ") + MainWindow::tr("版本不符");
            }
            if (kind == ResourceCatalog::Kind::Mod && !version.loaders.isEmpty()) {
                const bool compatible = std::any_of(version.loaders.cbegin(), version.loaders.cend(),
                    [&row](const QString &loader) { return loaderGroupKey(loader) == row.loaderKey; });
                if (!compatible) row.subtitle += QStringLiteral(" · ") + MainWindow::tr("加载器不符");
            }
        }
        bool otherFolder = false;
        const QString selectedId = owner.m_ui->chooseResourceDownloadInstance(rows, &otherFolder);
        if (!otherFolder) {
            if (selectedId.isEmpty()) return std::nullopt;
            const QString instanceDir = versionsDir.filePath(selectedId);
            return InstallTarget{QDir(instanceDir).filePath(folder), selectedId, instanceDir};
        }
    }

    const QString instanceDir = defaultId.isEmpty() ? QString() : versionsDir.filePath(defaultId);
    const QString defaultDir = instanceDir.isEmpty() ? AppPaths::minecraftDir()
                                                     : QDir(instanceDir).filePath(folder);
    const QString chosen = QFileDialog::getExistingDirectory(
        &owner, MainWindow::tr("目标文件夹"), defaultDir);
    if (chosen.isEmpty()) {
        return std::nullopt;
    }
    if (!instanceDir.isEmpty() && QDir(chosen) == QDir(defaultDir)) {
        return InstallTarget{chosen, defaultId, instanceDir};
    }
    return InstallTarget{chosen, {}, {}};
}

bool ResourceInstallController::targetStillAvailable(const InstallTarget &target) {
    if (target.instanceId.isEmpty()
        || (QDir(AppPaths::versionDir(target.instanceId)) == QDir(target.instanceDirectory)
            && QDir(target.instanceDirectory).exists())) {
        return true;
    }
    InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("目标实例已不可用"),
                           MainWindow::tr("游戏目录已切换或该实例已移除，请重新选择下载目标。"));
    return false;
}

void ResourceInstallController::install(ResourceCatalog::Kind kind, QString displayTitle,
                                        ResourceCatalog::VersionEntry version,
                                        ResourceCatalog::Source source, const QString &projectIconId) {
    if (m_installing || m_check.active) {
        return;
    }
    const QScopedValueRollback installing(m_installing, true);
    MainWindow &owner = m_owner;
    const bool reviewInstalled = kind == ResourceCatalog::Kind::Mod && owner.m_downloadReturn.valid() &&
        owner.m_downloadReturn.pageKey == InstanceSettingsDialog::filesDownloadPageKey(
            ResourceCatalog::kindKey(ResourceCatalog::Kind::Mod));
    const auto destination = selectTarget(kind, version);
    if (!destination || !targetStillAvailable(*destination)) {
        return;
    }
    const QString &instanceId = destination->instanceId;
    if (kind == ResourceCatalog::Kind::Mod && !instanceId.isEmpty() &&
        !ModDependencies::supportsRuntime(version, false)) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
            QCoreApplication::translate("ModDependencies", "%1 仅适用于另一端。").arg(displayTitle));
        return;
    }
    // 判据：这一版声明的必装前置里，**目标实例还缺哪几个**（`ModDependencies` 那边算，
    // 纯函数）。一条不缺就走下面那一句 —— 那时候**一个请求都不多发**。
    //
    // NOTE: 资源包 / 数据包**不看**：它们那一版列的是 `minecraft` / `datapack`（游戏本体），
    // 那和"前置"不是一回事；整合包更不用 —— 它的依赖在清单里，本来就是整个包一起装。
    if ((kind == ResourceCatalog::Kind::Mod || kind == ResourceCatalog::Kind::Shader) &&
        !instanceId.isEmpty() && owner.m_settings->warnMissingDependencies()) {
        // 光影的**豁免**：这个实例已经能跑光影了（加载器是 OptiFine，或者
        // mods/ 里已经有 iris / oculus / optifine）⇒ 整段跳过。
        // 理由：Modrinth 上光影项目声明的前置就是 `iris`（OptiFine 那一支还有的写
        // `optifine`），而**装了 OptiFine 的人不需要 iris** —— 不豁免的话，他每下一次光影
        // 都被劝着装一个用不上的前置。判据直接借现成的 `instanceShaderUsable()`
        // （整段词匹配那一条也在它里面，不在这儿再写一遍）。
        const bool shaderAlreadyUsable =
            kind == ResourceCatalog::Kind::Shader && owner.instanceShaderUsable(instanceId);
        if (!shaderAlreadyUsable) {
            const ModDependencies::Target target = owner.dependencyTargetFor(instanceId, source);
            const bool pinned = std::any_of(version.dependencies.cbegin(), version.dependencies.cend(),
                [](const auto &dep) { return dep.required() && !dep.versionId.isEmpty(); });
            if (reviewInstalled || (kind == ResourceCatalog::Kind::Mod && pinned)) {
                const auto required = ModDependencies::missingRequiredDependencies(version, {}, target);
                const bool hasUnidentified = std::any_of(
                    version.dependencies.cbegin(), version.dependencies.cend(),
                    [](const auto &dependency) { return dependency.required() && dependency.projectId.isEmpty(); });
                if (!required.isEmpty() || hasUnidentified) {
                    startDependencyCheck(kind, displayTitle, version, *destination, target, required, false,
                                         /*dependenciesOnly=*/false, /*reviewInstalled=*/true, projectIconId);
                    return;
                }
            }
            bool installedKnown = false;
            const QSet<QString> installed = owner.installedModKeys(instanceId, &installedKnown);
            const QList<ModDependencies::Lookup> missing =
                ModDependencies::missingRequiredDependencies(version, installed, target);
            if (!missing.isEmpty()) {
                startDependencyCheck(kind, displayTitle, version, *destination, target, missing, installedKnown,
                                     /*dependenciesOnly=*/false, /*reviewInstalled=*/false, projectIconId);
                return;
            }
        }
        // 设置里关着 / 不知道装进哪个实例 / 光影已经能用 / 没有缺的：交给下面那一句，
        // 它的判断和话术一个字都不变（关掉 = 只下他点的那一版）。
    }
    installNow(kind, displayTitle, version, {}, *destination, projectIconId,
               kind == ResourceCatalog::Kind::Mod && !instanceId.isEmpty());
}

void ResourceInstallController::completeInstanceDependencies(
    const QString &instanceId, const QList<ModDependencies::Lookup> &missing,
    ResourceCatalog::Source source) {
    if (instanceId.isEmpty() || missing.isEmpty()) return;
    const QString instanceDir = AppPaths::versionDir(instanceId);
    const InstallTarget destination{QDir(instanceDir).filePath(QStringLiteral("mods")), instanceId,
                                    instanceDir};
    if (!targetStillAvailable(destination)) return;
    const ModDependencies::Target target = m_owner.dependencyTargetFor(instanceId, source);
    // 混选时各平台各有一批请求。复用排队逻辑，以免后发的一批覆盖前一批的回信。
    m_pendingUpdateChecks.append({destination, target, missing, true, true});
    drainPendingUpdateChecks();
}

void ResourceInstallController::onDependencyDownloadFinished() {
    if (!m_pendingUpdateChecks.isEmpty() && !m_installing && !m_check.active) {
        QTimer::singleShot(0, this, [this] { drainPendingUpdateChecks(); });
    }
}

void ResourceInstallController::drainPendingUpdateChecks() {
    if (m_installing || m_check.active || m_pendingUpdateChecks.isEmpty()) {
        return;
    }
    const PendingUpdateDepCheck next = m_pendingUpdateChecks.takeFirst();
    if (!targetStillAvailable(next.destination)) {
        drainPendingUpdateChecks();
        return;
    }
    startDependencyCheck(ResourceCatalog::Kind::Mod, QString(), ResourceCatalog::VersionEntry{},
                         next.destination, next.target, next.missing, next.installedKnown,
                         /*dependenciesOnly=*/true, next.reviewInstalled);
}

void ResourceInstallController::startDependencyCheck(ResourceCatalog::Kind kind,
                                                     const QString &displayTitle,
                                                     const ResourceCatalog::VersionEntry &version,
                                                     const InstallTarget &destination,
                                                     const ModDependencies::Target &target,
                                                     const QList<ModDependencies::Lookup> &missing,
                                                     bool installedKnown,
                                                     bool dependenciesOnly, bool reviewInstalled,
                                                     const QString &projectIconId) {
    MainWindow &owner = m_owner;
    m_check = DependencyCheck{};
    m_check.active = true;
    m_check.dependenciesOnly = dependenciesOnly;
    m_check.reviewInstalled = reviewInstalled;
    m_check.kind = kind;
    m_check.title = displayTitle;
    m_check.projectIconId = projectIconId;
    m_check.version = version;
    m_check.destination = destination;
    m_check.target = target;
    m_check.missing = missing;
    // "这个实例的 mods 到底认过没有"（见 installedModKeys 的 known 出参）—— 它只决定
    // 弹框那句话怎么写（"这几个还没装" vs "无法确认你装了没有"），所以跟着这一趟存着。
    m_check.installedKnown = installedKnown;

    QStringList ids;
    ids.reserve(missing.size());
    for (const ModDependencies::Lookup &lookup : missing) {
        if (!ids.contains(lookup.dependency.projectId)) {
            ids.append(lookup.dependency.projectId);
        }
    }
    if (ids.isEmpty()) {
        finishDependencyCheck();
        return;
    }
    // 消费方名字（`dependency`）**必须跟详情页那一趟（`detail`）分开**：两处问的完全可能
    // 是同一批号，而 `fetchProjects()` 是按钥匙去重的（同一把钥匙再来一发把前一发掐掉）。
    // 撞上的症状是"先发的那一趟永远等不到回信"，屏幕上一点异常都没有。
    m_check.titleRequestKey = ModDependencies::projectsKeyFor(
        QStringLiteral("dependency"), ids, m_check.target.source);
    owner.appendLog(ModDependencies::dependencyLookupLogText(missing.size()));
    owner.m_resourceStore->fetchProjects(m_check.titleRequestKey, ids, m_check.target.source);
}

void ResourceInstallController::filterDependencies(ModDependencies::Target &target,
                                                     QList<ModDependencies::Lookup> &missing,
                                                     const QList<ResourceCatalog::Hit> &hits) {
    QHash<QString, QStringList> declared;
    for (const auto &hit : hits) {
        if (hit.source != target.source || hit.projectId.isEmpty()) continue;
        const auto &loaders = hit.explicitLoaders;
        if (loaders.isEmpty()) continue;
        declared.insert(hit.projectId, loaders);
        m_owner.m_resourceStore->rememberDependencyLoaders(hit.source, hit.projectId, {}, loaders);
    }
    for (const auto &lookup : std::as_const(missing)) {
        const auto &id = lookup.dependency.projectId;
        if (!declared.contains(id)) declared.insert(id, m_owner.m_resourceStore->dependencyLoaders(target.source, id));
    }
    target.projectLoaders = [declared](const QString &id) { return declared.value(id); };
    missing.removeIf([&target](const auto &lookup) { return ModDependencies::excludesLookup(lookup, target); });
}

void ResourceInstallController::onProjectsFinished(const QString &requestKey,
                                                   const QList<ResourceCatalog::Hit> &hits,
                                                   const QString &problem) {
    // 无界面安装那一趟也接这个信号（见 `startHeadlessDependencyCheck()`），按自己的钥匙认人。
    if (onHeadlessProjectsFinished(requestKey, hits, problem)) {
        return;
    }
    MainWindow &owner = m_owner;
    if (!m_check.active || requestKey != m_check.titleRequestKey) {
        return; // 不是这一趟等的（用户中途又点了别的下载）
    }
    // 名字取不到**不算错**：那一条退成项目号显示（见 ModDependencies::buildPlan 那段），
    // 而"没有名字"挡不住"要不要一起下"这个决定。所以这里只记一句日志。
    if (!problem.isEmpty()) {
        owner.appendLog(MainWindow::tr("未获取到前置模组的名称：%1").arg(problem));
    }
    // 名字进**会话级**那个缓存（详情页那一行读的是同一份）。取不到名字的那几条**不写**：
    // 写一个空串进去等于把"还没问过"说成"问过了、它没名字"。
    owner.rememberProjectTitles(hits, m_check.target.source);
    filterDependencies(m_check.target, m_check.missing, hits);

    // 逐条去问"它有哪些版本"。**同一批发出去**（一把钥匙一个项目，互相不撞）——
    // 串起来问的话，N 个前置就是 N 个往返，而它们本来就互不相干。
    //
    // NOTE: 同一把钥匙**只问一发、只等一发**（R7）。`missing` 已经按项目去重过
    // （见 `ModDependencies::missingRequiredDependencies()`），这里再按钥匙收一道：
    // `ResourceStore` 那边同一把钥匙的第二发会把第一发掐掉、**而且不回调**，发两发就
    // 少一发回信，这一趟永远收不了尾。
    m_check.answers.clear();
    m_check.pendingKeys.clear();
    for (const ModDependencies::Lookup &lookup : m_check.missing) {
        if (lookup.conflictingPins || m_check.pendingKeys.contains(lookup.requestKey)) {
            continue;
        }
        m_check.pendingKeys.insert(lookup.requestKey);
        owner.m_resourceStore->fetchVersions(lookup.requestKey, lookup.dependency.projectId,
                                             m_check.target.source, m_check.target.gameVersion,
                                             m_check.target.loader,
                                             /*allPages=*/!lookup.dependency.versionId.isEmpty());
    }
    if (m_check.pendingKeys.isEmpty()) {
        finishDependencyCheck(); // 筛掉其他加载器专用前置，或所有声明都存在锁版冲突。
    }
}

void ResourceInstallController::onVersionsFinished(
    const QString &requestKey, const QList<ResourceCatalog::VersionEntry> &versions,
    const QString &problem, int httpStatus) {
    // 无界面安装那一趟也接这个信号：它按自己的消费方名字认人，不走 m_check。
    if (onHeadlessVersionsFinished(requestKey, versions, problem, httpStatus)) {
        return;
    }
    if (!m_check.active) {
        return;
    }
    // 认这一发：钥匙还在"待回"集合里才是这一趟等的。同一条钥匙的重复 / 迟到回信在这里
    // 被挡掉（R7：同一项目在清单里出现两次时，少减一次，这一趟就永远收不了尾）；
    // 详情页那一发（或者别的页面）的回复钥匙不在集合里，同样挡掉。
    if (!m_check.pendingKeys.remove(requestKey)) {
        return;
    }
    // 失败时**不往 answers 里放空表**：`buildPlan` 那边"钥匙缺席"和"回来了但是空的"
    // 是两句不同的话（"没问到"和"它就是没有版本"）—— 放空表等于把前者说成后者。
    if (problem.isEmpty()) {
        m_check.answers.insert(requestKey,
                               ModDependencies::compatibleVersions(versions, m_check.target));
    } else {
        m_owner.appendLog(MainWindow::tr("未获取到前置版本列表：%1").arg(problem));
    }
    if (m_check.pendingKeys.isEmpty()) {
        finishDependencyCheck();
    }
}

void ResourceInstallController::finishDependencyCheck() {
    MainWindow &owner = m_owner;
    DependencyCheck check = std::move(m_check);
    m_check.active = false;
    if (!targetStillAvailable(check.destination)) {
        if (check.dependenciesOnly) {
            drainPendingUpdateChecks();
        }
        return;
    }

    if (check.missing.isEmpty() && std::none_of(check.version.dependencies.cbegin(), check.version.dependencies.cend(),
            [](const auto &dep) { return dep.required() && dep.projectId.isEmpty(); })) {
        if (check.dependenciesOnly) {
            InlineMessage::information(owner.m_ui->overlay(), MainWindow::tr("补全前置"),
                                       MainWindow::tr("当前加载器没有需要补装的前置。"));
            drainPendingUpdateChecks();
        } else {
            installNow(check.kind, check.title, check.version, {}, check.destination, check.projectIconId,
                       check.kind == ResourceCatalog::Kind::Mod);
        }
        return;
    }

    // 名字从会话缓存里查（详情页那一行读的是同一份）。缺的那几条**退成项目号**——
    // 列出来总比"有 2 个前置没找到"强（见 ModDependencies::buildPlan 那段），
    // 而"为什么没名字"已经写进日志了（见 onProjectsFinished）。
    QHash<QString, QString> titles;
    for (const ModDependencies::Lookup &lookup : check.missing) {
        const QString name = owner.m_projectTitles.value(
            owner.projectTitleKey(check.target.source, lookup.dependency.projectId));
        if (!name.isEmpty()) {
            titles.insert(lookup.dependency.projectId, name);
        }
    }

    const ModDependencies::Plan plan =
        ModDependencies::buildPlan(check.missing, check.answers, titles);

    QStringList names;
    names.reserve(check.missing.size());
    for (const ModDependencies::Lookup &lookup : check.missing) {
        const QString name = titles.value(lookup.dependency.projectId);
        names.append(name.isEmpty() ? lookup.dependency.projectId : name);
    }

    if (check.reviewInstalled) {
        reviewInstanceDependencies(std::move(check), std::move(plan), std::move(names));
        return;
    }

    const QString note = ModDependencies::unresolvedNoteText(plan.unresolved);
    presentDependencyPlan(std::move(check), std::move(plan), std::move(names), std::move(note));
}

void ResourceInstallController::reviewInstanceDependencies(DependencyCheck check,
                                                            ModDependencies::Plan plan,
                                                            QStringList names) {
    if (check.missing.isEmpty()) {
        presentInstanceDependencies(check, plan, names, {});
        return;
    }
    QHash<QString, DependencyIdentity> byHash;
    for (const auto &lookup : check.missing) {
        const auto answer = check.answers.constFind(lookup.requestKey);
        if (answer == check.answers.cend()) continue;
        const QString projectKey = dependencyProjectKey(check.target.source, lookup.dependency.projectId);
        for (const auto &version : *answer) {
            for (const auto &file : version.files) {
                if (file.sha1.isEmpty()) continue;
                const auto hash = file.sha1.toLower();
                auto existing = byHash.find(hash);
                if (existing == byHash.end()) {
                    byHash.insert(hash, {projectKey, version.id});
                } else if (existing->projectKey != projectKey || existing->versionId != version.id) {
                    *existing = {};
                }
            }
        }
    }
    const auto &settings = *m_owner.m_settings;
    auto future = QtConcurrent::run(readDependencyInventory, check.destination.instanceDirectory,
                                   std::move(byHash), check.target.source,
                                   settings.modrinthApiBaseOverride(), settings.curseForgeApiKey(),
                                   settings.curseForgeApiBaseOverride());
    m_check = DependencyCheck{};
    m_check.active = true;
    auto *watcher = new QFutureWatcher<Presets::InstalledModInventory>(this);
    connect(watcher, &QFutureWatcher<Presets::InstalledModInventory>::finished, this,
            [this, watcher, check = std::move(check), plan = std::move(plan), names = std::move(names)] {
        m_check.active = false;
        watcher->deleteLater();
        presentInstanceDependencies(check, plan, names, watcher->result());
        drainPendingUpdateChecks();
    });
    watcher->setFuture(future);
}

bool ResourceInstallController::reviewDownloadSelection(
    const DependencyCheck &check, const QList<ModDependencies::Resolved> &extras,
    const Presets::InstalledModInventory *inventory) {
    if (!targetStillAvailable(check.destination)) return false;
    const auto &target = check.target;
    QList<ModDependencies::PlannedMod> rows;
    QSet<QString> selected;
    if (!check.dependenciesOnly) {
        rows.append({target.source, check.version.projectId, check.version});
        selected.insert(check.version.projectId);
    }
    for (const auto &extra : extras) {
        rows.append({target.source, extra.dependency.projectId, extra.version});
        selected.insert(extra.dependency.projectId);
    }
    if (inventory) {
        const QString prefix = dependencyProjectKey(target.source, {});
        for (const auto &file : inventory->files) {
            if (!file.projectKey.startsWith(prefix)) continue;
            const auto id = file.projectKey.mid(prefix.size());
            if (selected.contains(id)) continue; // 用户主动另下版本时已在选择框提示保留原件。
            ResourceCatalog::VersionEntry installed;
            installed.id = file.versionId;
            rows.append({target.source, id, installed, false});
        }
    }
    const auto plan = ModDependencies::reviewChanges(rows, target);
    if (plan.conflicts.isEmpty()) return true;
    InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                           plan.conflicts.join(QLatin1Char('\n')));
    return false;
}

void ResourceInstallController::presentInstanceDependencies(
    const DependencyCheck &check, const ModDependencies::Plan &plan, const QStringList &names,
    const Presets::InstalledModInventory &inventory) {
    const QScopedValueRollback installing(m_installing, true);
    if (!targetStillAvailable(check.destination)) return;
    const bool unknown = !inventory.problem.isEmpty() ||
        std::any_of(inventory.files.cbegin(), inventory.files.cend(),
                    [](const auto &file) { return file.projectKey.isEmpty(); });
    if (!inventory.problem.isEmpty()) {
        m_owner.appendLog(MainWindow::tr("未能确认已安装模组：%1").arg(inventory.problem));
    }

    InlineMessageBox prompt(MessageKind::Question, MainWindow::tr("补全前置"),
                            MainWindow::tr("这里只列出平台标为必需的前置。可选前置不会自动下载。"),
                            {MainWindow::tr("取消"), MainWindow::tr("按所选下载")}, 1, 0);
    auto *scroll = new QScrollArea(&prompt);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *form = new QWidget(scroll);
    auto *rows = new QFormLayout(form);
    rows->setContentsMargins(0, 0, 0, 0);
    QList<QComboBox *> selectors;
    QList<QComboBox *> duplicateSelectors;
    QStringList unresolved;
    const QDir mods(check.destination.directory);
    for (qsizetype i = 0; i < check.missing.size(); ++i) {
        const auto &lookup = check.missing.at(i);
        const QString &project = lookup.dependency.projectId;
        const QString projectKey = dependencyProjectKey(check.target.source, project);
        const QString &requiredVersion = lookup.dependency.versionId;
        const auto choices = plan.choices.constFind(project);
        const auto versions = check.answers.constFind(lookup.requestKey);
        QStringList installedLabels;
        QSet<QString> installedVersionIds;
        bool satisfied = false;
        for (const auto &file : inventory.files) {
            if (file.projectKey != projectKey) continue;
            const QString &id = file.versionId;
            const ResourceCatalog::VersionEntry *compatible = nullptr;
            if (!id.isEmpty() && versions != check.answers.cend()) {
                const auto match = std::find_if(versions->cbegin(), versions->cend(),
                                                [&id](const auto &entry) { return entry.id == id; });
                if (match != versions->cend()) compatible = &*match;
            }
            const QString label = compatible && !compatible->versionNumber.isEmpty()
                                      ? compatible->versionNumber : QFileInfo(file.path).fileName();
            if (!installedLabels.contains(label)) installedLabels.append(label);
            if (!id.isEmpty()) installedVersionIds.insert(id);
            satisfied |= compatible != nullptr && (requiredVersion.isEmpty() || requiredVersion == id);
        }

        auto *selector = new QComboBox(form);
        selector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selector->setMinimumContentsLength(16);
        if (satisfied) {
            selector->addItem(MainWindow::tr("保留已安装版本（%1）").arg(installedLabels.join(QStringLiteral(" / "))), -1);
        } else if (!installedLabels.isEmpty()) {
            selector->addItem(MainWindow::tr("保留现有版本（兼容性未确认）"), -1);
            selector->setItemData(0, installedLabels.join(QStringLiteral(" / ")), Qt::ToolTipRole);
        } else if (unknown) {
            selector->addItem(MainWindow::tr("未能确认已安装版本，暂不下载"), -1);
        } else {
            selector->addItem(MainWindow::tr("暂不下载"), -1);
        }

        if (choices != plan.choices.cend()) {
            for (qsizetype choiceIndex = 0; choiceIndex < choices->size(); ++choiceIndex) {
                const auto &option = choices->at(choiceIndex);
                if (installedVersionIds.contains(option.version.id) && satisfied) continue;
                const QString &filename = option.file.filename;
                if (!InstanceFiles::validateFileName(filename).isEmpty()) continue;
                if (occupiedDownloadPath(mods.filePath(filename)) ||
                    occupiedDownloadPath(mods.filePath(filename + QStringLiteral(".disabled")))) {
                    unresolved.append(MainWindow::tr("%1：%2 已存在，已跳过同名下载。").arg(names.at(i), filename));
                    continue;
                }
                const QString label = option.version.versionNumber.isEmpty()
                    ? (option.version.name.isEmpty() ? filename : option.version.name)
                    : option.version.versionNumber;
                selector->addItem(MainWindow::tr("下载 %1").arg(label), choiceIndex);
                selector->setItemData(selector->count() - 1, filename, Qt::ToolTipRole);
            }
        } else if (!satisfied) {
            const auto detail = ModDependencies::buildPlan({lookup}, check.answers, {{project, names.at(i)}});
            unresolved.append(detail.unresolved);
        }
        if (!satisfied && (!unknown || !installedLabels.isEmpty()) && selector->count() > 1) {
            selector->setCurrentIndex(1);
        }
        selector->setEnabled(selector->count() > 1);
        if (!installedLabels.isEmpty()) duplicateSelectors.append(selector);
        rows->addRow(names.at(i), selector);
        selectors.append(selector);
    }
    QSet<QString> unidentifiedVersions;
    for (const auto &dependency : check.version.dependencies) {
        if (!dependency.required() || !dependency.projectId.isEmpty() ||
            unidentifiedVersions.contains(dependency.versionId)) continue;
        unidentifiedVersions.insert(dependency.versionId);
        auto *selector = new QComboBox(form);
        selector->addItem(MainWindow::tr("未能确认已安装版本，暂不下载"));
        selector->setEnabled(false);
        const QString title = QCoreApplication::translate("ModDependencies", "未提供项目号");
        rows->addRow(dependency.versionId.isEmpty()
                         ? title : QStringLiteral("%1 · %2").arg(title, dependency.versionId), selector);
    }
    scroll->setWidget(form);
    scroll->setFixedHeight(qMin(form->sizeHint().height() + 4, 200));
    prompt.setContent(scroll);
    const QString unresolvedNote = ModDependencies::unresolvedNoteText(unresolved);
    const auto updateNote = [&] {
        const bool addingDuplicate = std::any_of(
            duplicateSelectors.cbegin(), duplicateSelectors.cend(),
            [](const auto *selector) { return selector->currentData().toLongLong() >= 0; });
        if (check.dependenciesOnly) {
            const bool selected = std::any_of(selectors.cbegin(), selectors.cend(),
                [](const auto *selector) { return selector->currentData().toLongLong() >= 0; });
            prompt.buttonAt(1)->setEnabled(selected);
        }
        QStringList notes;
        if (!unresolvedNote.isEmpty()) notes.append(unresolvedNote);
        if (addingDuplicate) {
            notes.append(MainWindow::tr("原文件将保留。同一模组的多个版本同时启用可能导致游戏无法启动。"));
        }
        prompt.setNote(notes.join(QLatin1Char('\n')));
    };
    for (auto *selector : selectors) {
        connect(selector, &QComboBox::currentIndexChanged, &prompt, [updateNote] { updateNote(); });
    }
    updateNote();
    m_owner.m_ui->overlay()->execPrompt(&prompt);
    if (prompt.clickedIndex() != 1) return;

    QList<ModDependencies::Resolved> extras;
    for (qsizetype i = 0; i < selectors.size(); ++i) {
        const auto index = selectors.at(i)->currentData().toLongLong();
        if (index >= 0) {
            extras.append(plan.choices.value(check.missing.at(i).dependency.projectId).at(index));
        }
    }
    if (check.dependenciesOnly && extras.isEmpty()) return;
    if (!reviewDownloadSelection(check, extras, &inventory)) return;
    if (check.dependenciesOnly) {
        // 「补全前置」没有主文件。保留原有文件，只提交玩家在选择框中选中的前置。
        installDependenciesNow(extras, check.destination);
        return;
    }
    installNow(check.kind, check.title, check.version, extras, check.destination, check.projectIconId, true);
}

void ResourceInstallController::presentDependencyPlan(DependencyCheck check,
                                                      ModDependencies::Plan plan,
                                                      QStringList names, QString note) {
    MainWindow &owner = m_owner;
    const QScopedValueRollback installing(m_installing, true);
    if (!targetStillAvailable(check.destination)) {
        return;
    }

    const bool installedKnown = check.installedKnown;
    QList<ModDependencies::Resolved> extras;
    if (plan.downloads.isEmpty()) {
        const int choice = InlineMessage::ask(
            owner.m_ui->overlay(), MessageKind::Warning, ModDependencies::dependencyPromptTitle(), note,
            {MainWindow::tr("取消"), ModDependencies::dependencyOnlyThisButtonText()}, 0, -1, false,
            ModDependencies::dependencyPromptNoteText());
        if (choice != 1) {
            return;
        }
    } else {
        QString text = installedKnown
                           ? ModDependencies::dependencyPromptText(check.kind, names)
                           : ModDependencies::dependencyPromptUnknownText(check.kind, names);
        if (!note.isEmpty()) {
            text += QStringLiteral("\n\n") + note;
        }
        InlineMessageBox prompt(MessageKind::Question, ModDependencies::dependencyPromptTitle(), text,
                                {ModDependencies::dependencyOnlyThisButtonText(),
                                plan.unresolved.isEmpty() ? ModDependencies::dependencyCompleteButtonText()
                                                           : MainWindow::tr("下载可用前置")},
                                0, -1);
        prompt.setNote(ModDependencies::dependencyPromptNoteText());
        auto *scroll = new QScrollArea(&prompt);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *form = new QWidget(scroll);
        auto *rows = new QFormLayout(form);
        rows->setContentsMargins(0, 0, 0, 0);
        QList<QComboBox *> selectors;
        for (const auto &resolved : plan.downloads) {
            const auto &versions = plan.choices[resolved.dependency.projectId];
            auto *selector = new QComboBox(form);
            selector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            selector->setMinimumContentsLength(12);
            for (const auto &option : versions) {
                const auto &version = option.version;
                const QString label = version.versionNumber.isEmpty() ? version.name : version.versionNumber;
                selector->addItem(label.isEmpty() ? option.file.filename : label);
                selector->setItemData(selector->count() - 1, option.file.filename, Qt::ToolTipRole);
            }
            selector->setEnabled(versions.size() > 1);
            rows->addRow(resolved.title, selector);
            selectors.append(selector);
        }
        scroll->setWidget(form);
        scroll->setFixedHeight(qMin(form->sizeHint().height() + 4, 170));
        prompt.setContent(scroll);
        owner.m_ui->overlay()->execPrompt(&prompt);
        if (prompt.clickedIndex() < 0) {
            return;
        }
        if (prompt.clickedIndex() == 1) {
            for (qsizetype i = 0; i < selectors.size(); ++i) {
                const auto &resolved = plan.downloads.at(i);
                extras.append(plan.choices[resolved.dependency.projectId].at(selectors.at(i)->currentIndex()));
            }
        }
    }

    if (reviewDownloadSelection(check, extras))
        installNow(check.kind, check.title, check.version, extras, check.destination, check.projectIconId, true);
}

bool ResourceInstallController::installDependenciesNow(const QList<ModDependencies::Resolved> &extras,
                                                       const InstallTarget &target) {
    MainWindow &owner = m_owner;
    if (extras.isEmpty() || !targetStillAvailable(target)) {
        return false;
    }
    const QString &instanceId = target.instanceId;
    const QString dependencyDir = QDir(target.instanceDirectory).filePath(QStringLiteral("mods"));
    QList<VersionManager::ResourceFile> files;
    files.reserve(extras.size());
    for (const ModDependencies::Resolved &extra : extras) {
        if (extra.file.url.isEmpty() || extra.file.filename.isEmpty()) {
            continue;
        }
        const QString fileNameProblem = InstanceFiles::validateFileName(extra.file.filename);
        if (!fileNameProblem.isEmpty()) {
            InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                                   MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                                       .arg(extra.file.filename, fileNameProblem));
            return false;
        }
        VersionManager::ResourceFile extraFile;
        extraFile.url = extra.file.url;
        extraFile.filename = extra.file.filename;
        extraFile.sha1 = extra.file.sha1;
        extraFile.size = extra.file.size;
        extraFile.dir = dependencyDir;
        files.append(extraFile);
    }
    if (files.isEmpty()) {
        return false;
    }

    const QString label = MainWindow::tr("补全「%1」的 %2 个前置模组")
                              .arg(owner.instanceDisplayName(instanceId))
                              .arg(files.size());
    // 共享下载器忙时不再拒绝，而是排进任务队列（#355）。
    QueuedDownload request;
    request.destinationDir = dependencyDir;
    request.instanceId = instanceId;
    request.label = label;
    request.files = files;
    request.target = target;
    request.gameRoot = AppPaths::minecraftDir();
    request.dependencyCount = static_cast<int>(files.size());
    request.dependencyDir = dependencyDir;
    request.dependenciesOnly = true;
    request.preserveExisting = true;
    return enqueueDownload(Tasks::TaskKind::Download, label, instanceId, {}, std::move(request));
}

void ResourceInstallController::installNow(ResourceCatalog::Kind kind, const QString &displayTitle,
                                          const ResourceCatalog::VersionEntry &version,
                                          const QList<ModDependencies::Resolved> &extras,
                                          const InstallTarget &target, const QString &projectIconId,
                                          bool preserveExisting) {
    MainWindow &owner = m_owner;
    const bool isModpack = kind == ResourceCatalog::Kind::Modpack;
    const QString &instanceId = target.instanceId;
    const QString &destinationDir = target.directory;
    if (isModpack) {
        // 整合包一律自动先缓存到 modpackCacheDir() 再直接安装进当前游戏目录，不再弹“下载到哪个文件夹”。
        QDir().mkpath(destinationDir);
    }

    const ResourceCatalog::FileEntry *file = version.primaryFile();
    if (file == nullptr || file->url.isEmpty()) {
        // 「接口没给地址」有两种，**不是同一句话**：一种是这一版真的没有文件；
        // 另一种是作者在项目设置里关掉了第三方分发（CurseForge 那条路，`downloadUrl`
        // 给的就是 null，见 FileEntry::unavailableNote）。后者要是也说成"没有可下载的文件"，
        // 用户会当成启动器坏了，然后一遍遍重试 —— 那句话在那儿就写好了，用它。
        const QString note = file == nullptr ? QString() : file->unavailableNote;
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                               note.isEmpty() ? MainWindow::tr("此版本无可下载的文件。") : note);
        return;
    }

    // 文件名是**接口给的那一串**，下面要拿它拼两种路径：落点（见 downloadResourceFiles）
    // 和整合包那条 `modpackPath`。先过一遍同一套规矩（`InstanceFiles::validateFileName()`）
    // —— `downloadResourceFiles()` 里还有一道（最后一道，别的调用方也走那儿），这里这一道
    // 是为了**早**拦住：用户当场看到一句"这个文件名没法用"，而不是等一批文件下到一半。
    const QString fileNameProblem = InstanceFiles::validateFileName(file->filename);
    if (!fileNameProblem.isEmpty()) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                               MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                                   .arg(file->filename, fileNameProblem));
        return;
    }

    // 加载器对不对得上。**这一层没有按加载器筛过**（见 onResourceItemActivated 里那段
    // NOTE），所以在这儿补一道闸：给一个 Fabric 实例装一个 Forge 的模组，症状是"游戏进去就
    // 崩"，而那一刻没人会想到是刚才那个模组。
    //
    // NOTE: 这道闸**只管模组**（非模组时不拦）。理由：`VersionEntry::loaders`
    // 不是只有模组加载器 —— 资源包那一版列的是 `minecraft`、数据包列的是 `datapack`、
    // 光影列的是 `iris/optifine`，它们跟"这个实例装的是什么模组加载器"根本没有关系。
    // 不收的话，给一个 Forge 实例装资源包/数据包会**每次都弹一次**「加载器对不上」，
    // 而那句话（"这一版是给 minecraft 用的"）本身就说不通 —— 那种框弹多了，用户就
    // 再也不看这类提醒了，真正该拦的那一次也跟着一起被忽略。
    const bool loaderMatters = kind == ResourceCatalog::Kind::Mod && !instanceId.isEmpty();
    // 判据刻意做得**窄**（只拦"知道实例是什么加载器、且这一版只列了另一种"这一种）：
    // · 不是模组（资源包 / 数据包 / 光影 / 整合包）→ 放行；
    // · 认不出实例的加载器（纯原版，或者 json 里没写）→ 放行；
    // · 这一版列了不止一种加载器（Quilt 之类兼容好几种）→ 放行；
    // · 纯原版实例 + 一个带加载器的模组 → 也放行（认不出来的和纯原版在这里分不开，
    // 宁可漏拦也不要拦住一个本来装得上的）。
    // 拦下来的是**问一句**，不是禁止 —— 坚持"就要这么装"就照装。
    // 加载器名走 instanceLoaderName()，**不是** `parts.loaderName`：后者只有我们自己的
    // 安装器会写，PCL 那类合并实例读出来是空的 —— 于是这道闸
    // 对它们**恒不放行**，"加载器对不上"那句话一次都弹不出来（它最该拦的那一对恰好就
    // 在这些实例上）。理由同 instanceModsUsable() 那段。
    QString instanceLoaderVersion;
    const QString instanceLoader =
        loaderMatters ? MainWindowViewData::instanceLoaderName(
                            owner.m_versionManager->displayParts(instanceId),
                            owner.m_versionManager, &instanceLoaderVersion)
                      : QString();
    if (!instanceLoader.isEmpty() && version.loaders.size() == 1
        && version.loaders.first().compare(instanceLoader, Qt::CaseInsensitive) != 0) {
        const auto answer = InlineMessage::question(owner.m_ui->overlay(),
            MainWindow::tr("加载器不匹配"),
            MainWindow::tr("当前实例为 %1 %2，所选文件适用于 %3。\n\n安装不兼容的文件可能导致游戏无法启动。确认安装？")
                .arg(instanceLoader, instanceLoaderVersion, version.loaders.first()),
            MainWindow::tr("是"), MainWindow::tr("否"), false);
        if (!answer) {
            return;
        }
    }

    QList<VersionManager::ResourceFile> files;
    VersionManager::ResourceFile resourceFile;
    resourceFile.url = file->url;
    resourceFile.filename = file->filename;
    resourceFile.sha1 = file->sha1;
    resourceFile.size = file->size;
    QStringList otherModFileNames;
    if (kind == ResourceCatalog::Kind::Mod) {
        const qsizetype separator = projectIconId.indexOf(QLatin1Char('-'));
        ResourceCatalog::Source source;
        if (separator > 0 && ResourceCatalog::sourceFromKey(projectIconId.left(separator), &source)) {
            const auto known = owner.m_resourceHits.constFind(projectIconId);
            const auto match = ModNameIndex::local().match(source, projectIconId.mid(separator + 1),
                known == owner.m_resourceHits.cend() ? QString()
                    : ResourceCatalog::projectPageUrl(source, kind, known->slug),
                known == owner.m_resourceHits.cend() ? displayTitle : known->title);
            if (match.entry && !match.entry->chinese.isEmpty()) {
                const QString chosen = ModNameIndex::downloadFileName(
                    file->filename, source, projectIconId.mid(separator + 1));
                if (InstanceFiles::validateFileName(chosen).isEmpty()) resourceFile.filename = chosen;
                for (const auto &style : ModNameIndex::fileNameFormats()) {
                    const QString name = ModNameIndex::formatJarName(file->filename, match.entry->chinese, style);
                    if (name.compare(resourceFile.filename, Qt::CaseInsensitive) != 0 &&
                        InstanceFiles::validateFileName(name).isEmpty() && !otherModFileNames.contains(name)) {
                        otherModFileNames.append(name);
                    }
                }
            }
        }
    }
    files.append(resourceFile);

    // 前置**永远是模组**（光影那一类的必装前置是 iris 之类）—— 落点必须按模组算，
    // 不能跟着主文件那个目录走：光影的主文件进 `shaderpacks/`，前置跟着进去的话游戏
    // 根本不加载它，光影还是不可用，而界面上已经说"装好了"。
    //
    // 所以每一条前置自己带 `dir`（`ResourceFile::dir` 那条路本来就是给"一批里跨目录"
    // 准备的，更新中心那一批在用）。只有实例里才有 mods 这个落点；整合包那一类不查
    // 前置（见 install()），这里的空串走不到。
    if (!targetStillAvailable(target)) {
        return;
    }
    // 在已安装模组的详情里再次选择同一份文件时，只补所选前置。
    // 同名不能证明是同一版本，后台核对内容，始终不覆盖主文件。
    if (preserveExisting && !extras.isEmpty() && kind == ResourceCatalog::Kind::Mod &&
        !instanceId.isEmpty()) {
        const auto path = QDir(destinationDir).filePath(resourceFile.filename);
        if (occupiedDownloadPath(path)) {
            m_check = DependencyCheck{};
            m_check.active = true;
            auto *watcher = new QFutureWatcher<bool>(this);
            connect(watcher, &QFutureWatcher<bool>::finished, this,
                    [this, watcher, target, extras, name = resourceFile.filename] {
                watcher->deleteLater();
                if (watcher->result()) {
                    installDependenciesNow(extras, target);
                } else if (targetStillAvailable(target)) {
                    InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                        MainWindow::tr("目标位置已有文件「%1」，未重复下载。").arg(name));
                }
                m_check.active = false;
                drainPendingUpdateChecks();
            });
            watcher->setFuture(QtConcurrent::run([path, sha1 = resourceFile.sha1, size = resourceFile.size] {
                const QFileInfo info(path);
                ModpackExport::FileHashes hashes;
                return sha1.size() == 40 && info.isFile() && !info.isSymLink() && !info.isJunction()
                    && (size <= 0 || info.size() == size)
                    && !occupiedDownloadPath(path + QStringLiteral(".disabled"))
                    && ModpackExport::hashFile(path, false, &hashes, nullptr)
                    && hashes.sha1.compare(sha1, Qt::CaseInsensitive) == 0;
            }));
            return;
        }
    }
    const QString dependencyDir =
        extras.isEmpty() ? QString() : QDir(target.instanceDirectory).filePath(QStringLiteral("mods"));
    for (const ModDependencies::Resolved &extra : extras) {
        if (extra.file.url.isEmpty() || extra.file.filename.isEmpty()) {
            continue; // 走不到（resolveDependency 已经挡过一道），挡第二道不费什么
        }
        VersionManager::ResourceFile extraFile;
        extraFile.url = extra.file.url;
        extraFile.filename = extra.file.filename;
        extraFile.sha1 = extra.file.sha1;
        extraFile.size = extra.file.size;
        extraFile.dir = dependencyDir;
        files.append(extraFile);
    }

    QString label = QStringLiteral("%1 %2").arg(displayTitle, version.versionNumber);
    if (!extras.isEmpty()) {
        // 日志和"下好了"那句话上写清楚这一批里**还有前置**（不然用户看到下了好几个文件、
        // 而屏幕上只说了一个模组的名字，会以为下错了）。
        label += MainWindow::tr("（含 %1 个前置）").arg(extras.size());
    }
    // 下完接着走导入那条路的那一半（整合包）在上面就交出去了：`modpackPath` 与
    // `confirmedName` 只对整合包有意义，现在都在 `installModpackConfirmed()` 里算。
    // instanceId 传空的有两路：整合包下到缓存里（盘上没有任何实例在被写），以及用户
    // 自己挑了实例之外的目录那一路 —— 两路都不该锁住谁（见上面算落点那一段）。
    //
    // 共享下载器忙时不再弹「暂时无法操作」，而是排进任务队列（#355）。交互（加载器、
    // 实例名、续装提示）全在这里、入队之前问完；排到它时只静默复核，不弹框。
    if (isModpack) {
        auto *imports = owner.m_importController;
        if (imports->importFlowActive()) {
            InlineMessage::information(owner.m_ui->overlay(), MainWindow::tr("当前正忙"),
                MainWindow::tr("另一个整合包仍在导入，请待其结束后再试。"));
            return;
        }
        const QPointer<ResourceInstallController> guard(this);
        if (imports->queueImportPrompt(Tasks::invalidTaskId(),
                [guard, kind, displayTitle, version, extras, target, projectIconId] {
                    if (guard) guard->installNow(kind, displayTitle, version, extras, target, projectIconId);
                })) return;
        // 同一个整合包 label 只能有一单（`m_pendingModpackImports` 按 label 记）。
        const QString labelClash = owner.m_downloadQueue->reservationProblem(QString(), label);
        if (!labelClash.isEmpty()) {
            InlineMessage::information(owner.m_ui->overlay(), MainWindow::tr("无法加入任务队列"), labelClash);
            return;
        }
        // 牌子举到**入队完成**：问名字那一段要挡住换文件夹，`installModpackConfirmed()`
        // 里的入队也在它返回之前 —— 和抽取之前的作用域跨度一样。
        owner.beginFolderSwitchHold();
        const auto releaseFolder = qScopeGuard([&owner] { owner.endFolderSwitchHold(); });
        QString confirmedName = ModpackImport::suggestOneClickInstanceName(displayTitle).name;
        {
            // 「导入流程中」这块牌子只举到问完名字为止**就要放下**：入队那一刻它还举着的话，
            // `sharedDownloaderIdle()` 会把本次导入自己算成"别人占着下载器"，于是一路报排队
            // （同 `ImportController` 里 `asked` 那一段的理由）。
            const QScopedValueRollback naming(imports->m_importFlow, true);
            while (true) {
                // 通过 checkImportTargetName 统一校验合法性后再判是否续装，避免非法路径名误查盘。
                const bool resumePrompt =
                    InstanceFiles::checkImportTargetName(confirmedName, nullptr, QString())
                    == InstanceFiles::ImportNameVerdict::OkResume;
                const QString promptText =
                    resumePrompt
                        ? MainWindow::tr("「%1」上次未安装完成，将继续安装，已下载的文件不再重复下载。")
                              .arg(confirmedName)
                        : MainWindow::tr("整合包「%1」将安装到当前游戏目录，请确认实例名称。")
                              .arg(displayTitle);
                bool ok = false;
                const QString input = InlineMessage::getText(
                    owner.m_ui->overlay(), MainWindow::tr("安装整合包"), promptText, confirmedName, &ok);
                if (!ok) {
                    return;
                }
                confirmedName = input.trimmed();
                QString problem;
                // 下载前尚未拿到压缩包清单指纹，传空指纹放行未完成导入以便后续续装或分流。
                if (InstanceFiles::checkImportTargetName(confirmedName, &problem, QString())
                    != InstanceFiles::ImportNameVerdict::Taken) {
                    // 排队中、运行中的任务将新建的实例名也算占用。
                    problem = owner.m_downloadQueue->reservationProblem(confirmedName);
                    if (problem.isEmpty()) break;
                }
                InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("更换名称"), problem);
            }
        }
        // 名字问完了：剩下的（再查一遍导入流程 / label / 名字，再组一单、入队）全在
        // `installModpackConfirmed()` 里 —— 和 HUD 那条无界面入口同一处。
        //
        // 失败时弹哪一句：抽取之前，问完名字之后**只可能**栽在「入队被拒」那一处（那句
        // information「无法加入任务队列」）。今天多出来的那一种失败是「另一个整合包仍在导入」，
        // 它在抽取之前根本走不到（那一段牌子还举着），所以照它的原话弹「当前正忙」——
        // 两种都不会冒出一句谁也看不懂的话。
        QString problem;
        if (installModpackConfirmed(displayTitle, version, confirmedName, projectIconId, &problem,
                                    owner.m_resourceHits.value(projectIconId))
            == Tasks::invalidTaskId()) {
            const bool importBusy =
                problem == MainWindow::tr("另一个整合包仍在导入，请待其结束后再试。");
            InlineMessage::information(owner.m_ui->overlay(),
                                       importBusy ? MainWindow::tr("当前正忙")
                                                  : MainWindow::tr("无法加入任务队列"),
                                       problem);
        }
        return;
    }

    QueuedDownload request;
    request.destinationDir = destinationDir;
    request.instanceId = instanceId;
    request.label = label;
    request.files = files;
    request.target = target;
    request.gameRoot = AppPaths::minecraftDir();
    request.projectIconId = projectIconId;
    request.displayTitle = displayTitle;
    request.dependencyCount = static_cast<int>(extras.size());
    request.dependencyDir = dependencyDir;
    request.otherModFileNames = std::move(otherModFileNames);
    // 整合包那一支在上面就交出去了（`installModpackConfirmed()`，问完名字之后）；
    // 走到这里的一定不是整合包。
    request.preserveExisting = preserveExisting;
    enqueueDownload(Tasks::TaskKind::Download, label, instanceId, {}, std::move(request));
}

Tasks::TaskId ResourceInstallController::installModpackConfirmed(
    const QString &displayTitle, const ResourceCatalog::VersionEntry &version,
    const QString &confirmedName, const QString &iconId, QString *problem, const ResourceCatalog::Hit &project) {
    // 全程不问、不弹框：完整界面里那些问话（等提示关掉、问实例名、重名就再问一遍）全在
    // installNow() 里，问完才来这里；HUD 那条无界面入口则由模型问完再来。
    MainWindow &owner = m_owner;
    const auto fail = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return Tasks::invalidTaskId();
    };
    if (problem != nullptr) problem->clear();

    // 整合包一律自动先缓存到 modpackCacheDir() 再直接安装进当前游戏目录（同 installNow()）。
    const QString destinationDir = AppPaths::modpackCacheDir();
    QDir().mkpath(destinationDir);

    const ResourceCatalog::FileEntry *file = version.primaryFile();
    if (file == nullptr || file->url.isEmpty()) {
        // 「接口没给地址」有两种，**不是同一句话**（同 installNow() 那一段）。
        const QString note = file == nullptr ? QString() : file->unavailableNote;
        return fail(note.isEmpty() ? MainWindow::tr("此版本无可下载的文件。") : note);
    }
    const QString fileNameProblem = InstanceFiles::validateFileName(file->filename);
    if (!fileNameProblem.isEmpty()) {
        return fail(MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                        .arg(file->filename, fileNameProblem));
    }

    // ---- 导入那一路的闸 ----
    auto *imports = owner.m_importController;
    if (imports == nullptr) {
        return fail(MainWindow::tr("另一个整合包仍在导入，请待其结束后再试。"));
    }
    // 这里只拦「真的有一趟导入在走」。看得见的提示不拦：这条路入队前什么都不问，
    // 不需要等提示关掉；下载完进导入阶段后，`ImportController` 自己用
    // `queueImportPrompt()` 排队等提示。
    if (imports->importFlowActive()) {
        return fail(MainWindow::tr("另一个整合包仍在导入，请待其结束后再试。"));
    }

    QString label = QStringLiteral("%1 %2").arg(displayTitle, version.versionNumber);
    // 同一个整合包 label 只能有一单（`m_pendingModpackImports` 按 label 记）。
    const QString labelClash = owner.m_downloadQueue->reservationProblem(QString(), label);
    if (!labelClash.isEmpty()) {
        return fail(labelClash);
    }

    // 名字：Taken 才拒（OkResume 是"接着上次没导完的那一份装"，允许）。顺序和 installNow()
    // 问名字那一圈完全一样（先 `checkImportTargetName` 再 `reservationProblem`）。
    QString nameProblem;
    if (InstanceFiles::checkImportTargetName(confirmedName, &nameProblem, QString())
        == InstanceFiles::ImportNameVerdict::Taken) {
        return fail(nameProblem);
    }
    // 排队中、运行中的任务将新建的实例名也算占用。
    const QString nameClash = owner.m_downloadQueue->reservationProblem(confirmedName);
    if (!nameClash.isEmpty()) {
        return fail(nameClash);
    }

    QList<VersionManager::ResourceFile> files;
    VersionManager::ResourceFile resourceFile;
    resourceFile.url = file->url;
    resourceFile.filename = file->filename;
    resourceFile.sha1 = file->sha1;
    resourceFile.size = file->size;
    files.append(resourceFile);

    QueuedDownload request;
    request.destinationDir = destinationDir;
    request.label = label;
    request.files = files;
    // instanceId 传空：整合包下到缓存里，盘上没有任何实例在被写，不该锁住谁。
    request.target = InstallTarget{destinationDir, {}, {}};
    request.gameRoot = AppPaths::minecraftDir();
    // 路径按**接口给的文件名**算 —— 落盘用的就是它（见 downloadResourceFiles）。
    request.modpackPath = destinationDir + QLatin1Char('/') + file->filename;
    request.confirmedName = confirmedName;
    request.projectIconId = iconId;
    request.displayTitle = displayTitle;
    // 确认时绑定当前选择；下载排队后切换详情页或平台不改变这次安装的来源。
    if (!project.projectId.isEmpty() && (version.projectId.isEmpty() || version.projectId == project.projectId)) {
        request.packOrigin = {true, displayTitle, version.versionNumber, ResourceCatalog::sourceKey(project.source),
                              project.projectId, version.id, project.slug};
    }

    // NOTE: 这里**不**举「导入流程中」那块牌子：`sharedDownloaderIdle()` 会把它算成
    // "别人占着下载器"，于是空闲时也一路报「已加入队列」。抽取之前入队那一刻那块牌子
    // 也已经放下了（`installNow()` 里那一层作用域到问完名字为止），这里保持一致。
    Tasks::TaskId taskId = Tasks::invalidTaskId();
    QString why;
    // 一定把 `&why` 递进去（哪怕调用方没要原因）：传空问题的那个重载会弹窗，而这条路
    // 不许弹。原因要不要带回去，由 `problem` 决定。
    if (!enqueueDownload(Tasks::TaskKind::Import,
                         MainWindow::tr("安装整合包 %1").arg(confirmedName), confirmedName,
                         MainWindowViewData::modpackOneClickSteps(), std::move(request), &taskId,
                         &why)) {
        if (problem != nullptr) *problem = why;
        return Tasks::invalidTaskId();
    }
    return taskId;
}

void ResourceInstallController::installServerPack(const QString &displayTitle,
                                                  const ResourceCatalog::VersionEntry &version,
                                                  const ResourceCatalog::FileEntry &file) {
    MainWindow &owner = m_owner;
    // 「接口没给地址」有两种，**不是同一句话**（同 installNow() 那一段）：平台明确标记不可用
    // 时 `unavailableNote` 里那句话才是对的。
    if (file.url.isEmpty()) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                               file.unavailableNote.isEmpty()
                                   ? MainWindow::tr("此版本无可下载的文件。")
                                   : file.unavailableNote);
        return;
    }
    const QString fileNameProblem = InstanceFiles::validateFileName(file.filename);
    if (!fileNameProblem.isEmpty()) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("下载失败"),
                               MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                                   .arg(file.filename, fileNameProblem));
        return;
    }
    // 名字：默认就是整合包名（洗成能当目录名的）。**重名不在这儿拦** —— 解压那一刻
    // `ServerRegistry::uniqueServerId()` 自己加后缀（和「新建服务端」那一页同一条规矩）。
    const QString suggested = ServerRegistry::sanitizeId(displayTitle);
    if (suggested.isEmpty()) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("此名称不能用作目录名"),
                               MainWindow::tr("请更换名称后重试（名称不能仅含标点或空白）。"));
        return;
    }
    bool ok = false;
    const QString input = InlineMessage::getText(
        owner.m_ui->overlay(), MainWindow::tr("安装服务端包"),
        MainWindow::tr("服务端包「%1」将下载并解压为当前游戏目录下的一台服务端，请确认名称。")
            .arg(displayTitle),
        suggested, &ok);
    if (!ok) {
        return;
    }
    const QString confirmedName = input.trimmed();
    if (ServerRegistry::sanitizeId(confirmedName).isEmpty()) {
        InlineMessage::warning(owner.m_ui->overlay(), MainWindow::tr("此名称不能用作目录名"),
                               MainWindow::tr("请更换名称后重试（名称不能仅含标点或空白）。"));
        return;
    }
    QString problem;
    if (installServerPackConfirmed(displayTitle, version, file, confirmedName, &problem)
        == Tasks::invalidTaskId()) {
        InlineMessage::information(owner.m_ui->overlay(), MainWindow::tr("无法加入任务队列"), problem);
    }
}

Tasks::TaskId ResourceInstallController::installServerPackConfirmed(
    const QString &displayTitle, const ResourceCatalog::VersionEntry &version,
    const ResourceCatalog::FileEntry &file, const QString &confirmedServerName, QString *problem) {
    // 全程不问、不弹框：问名字那一段全在 `installServerPack()` 里。
    MainWindow &owner = m_owner;
    const auto fail = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return Tasks::invalidTaskId();
    };
    if (problem != nullptr) problem->clear();

    // 服务端包一律先下到缓存目录，下完再解压成服务端（同整合包那一单的形状）。
    const QString destinationDir = AppPaths::serverPackCacheDir();
    QDir().mkpath(destinationDir);

    if (file.url.isEmpty()) {
        return fail(file.unavailableNote.isEmpty() ? MainWindow::tr("此版本无可下载的文件。")
                                                   : file.unavailableNote);
    }
    const QString fileNameProblem = InstanceFiles::validateFileName(file.filename);
    if (!fileNameProblem.isEmpty()) {
        return fail(MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                        .arg(file.filename, fileNameProblem));
    }
    if (ServerRegistry::sanitizeId(confirmedServerName).isEmpty()) {
        return fail(MainWindow::tr("此名称不能用作目录名，请更换名称后重试。"));
    }

    const QString label = MainWindow::tr("%1 %2 服务端包").arg(displayTitle, version.versionNumber);
    // 同一个 label 只能有一单（`m_pendingServerPackInstalls` 按 label 记）。
    const QString labelClash = owner.m_downloadQueue->reservationProblem(QString(), label);
    if (!labelClash.isEmpty()) {
        return fail(labelClash);
    }

    QList<VersionManager::ResourceFile> files;
    VersionManager::ResourceFile resourceFile;
    resourceFile.url = file.url;
    resourceFile.filename = file.filename;
    resourceFile.sha1 = file.sha1;
    resourceFile.size = file.size;
    files.append(resourceFile);

    QueuedDownload request;
    request.destinationDir = destinationDir;
    request.label = label;
    request.files = files;
    // instanceId 传空：服务端包下到缓存里，盘上没有任何实例在被写，不该锁住谁。
    request.target = InstallTarget{destinationDir, {}, {}};
    request.gameRoot = AppPaths::minecraftDir();
    // 路径按**接口给的文件名**算 —— 落盘用的就是它（见 downloadResourceFiles）。
    request.serverPackPath = destinationDir + QLatin1Char('/') + file.filename;
    request.serverPackName = confirmedServerName;
    request.serverPackTitle = displayTitle;

    Tasks::TaskId taskId = Tasks::invalidTaskId();
    QString why;
    // 一定把 `&why` 递进去（传空问题的那个重载会弹窗，而这条路已经弹过了）。
    if (!enqueueDownload(Tasks::TaskKind::Install,
                         MainWindow::tr("安装服务端包 %1").arg(confirmedServerName), confirmedServerName,
                         MainWindowViewData::serverPackSteps(), std::move(request), &taskId, &why)) {
        return fail(why);
    }
    return taskId;
}

bool ResourceInstallController::installDependenciesForTest(const QString &instanceId,
                                                          const QList<ModDependencies::Resolved> &extras) {
    const QString directory = AppPaths::versionDir(instanceId);
    return installDependenciesNow(extras, InstallTarget{directory, instanceId, directory});
}

bool ResourceInstallController::enqueueFilesForTest(const QString &directory, const QString &label,
                                                    const QList<VersionManager::ResourceFile> &files,
                                                    const QString &modpackName) {
    QueuedDownload request;
    request.destinationDir = directory;
    request.label = label;
    request.files = files;
    request.target = InstallTarget{directory, {}, {}};
    request.gameRoot = AppPaths::minecraftDir();
    if (!modpackName.isEmpty() && !files.isEmpty()) {
        request.modpackPath = directory + QLatin1Char('/') + files.first().filename;
        request.confirmedName = modpackName;
        return enqueueDownload(Tasks::TaskKind::Import, MainWindow::tr("安装整合包 %1").arg(modpackName),
                               modpackName, MainWindowViewData::modpackOneClickSteps(), std::move(request));
    }
    return enqueueDownload(Tasks::TaskKind::Download, label, QString(), {}, std::move(request));
}

bool ResourceInstallController::enqueueDownload(Tasks::TaskKind kind, const QString &title,
                                                const QString &target,
                                                const QList<Tasks::TaskStep> &steps,
                                                QueuedDownload request, Tasks::TaskId *taskId,
                                                QString *problem) {
    MainWindow &owner = m_owner;
    if (problem != nullptr) problem->clear();
    if (taskId != nullptr) *taskId = Tasks::invalidTaskId();
    DownloadQueueController::Job job;
    job.kind = kind;
    job.title = title;
    job.target = target;
    job.steps = steps;
    if (!request.modpackPath.isEmpty()) {
        job.reservedName = request.confirmedName;
        job.reservedLabel = request.label;
    } else if (!request.serverPackPath.isEmpty()) {
        // 服务端包那一单只占 label：名字不占（解压那一刻 `uniqueServerId()` 自己加后缀，
        // 而占名字的那句话写的是「同名实例」，对服务端不成立）。
        job.reservedLabel = request.label;
    }
    // 提示要用的几样在 request 被移走之前取出来。
    const bool isModpack = !request.modpackPath.isEmpty();
    const bool isServerPack = !request.serverPackPath.isEmpty();
    const bool dependenciesOnly = request.dependenciesOnly;
    const QString subject = isModpack          ? request.confirmedName
                            : isServerPack     ? request.serverPackName
                            : dependenciesOnly ? owner.instanceDisplayName(request.instanceId)
                                               : request.label;
    const QPointer<ResourceInstallController> guard(this);
    job.start = [guard, request = std::move(request)](Tasks::TaskId task) {
        if (guard) guard->startQueuedDownload(task, request);
    };
    QString why;
    bool waiting = false;
    const Tasks::TaskId queuedId = owner.m_downloadQueue->enqueue(std::move(job), &why, &waiting);
    if (queuedId == Tasks::invalidTaskId()) {
        // 传了 problem 的调用方（无界面入口）只要原因，不弹窗；其余调用方照旧弹一句。
        if (problem != nullptr) {
            *problem = why;
        } else {
            InlineMessage::information(owner.m_ui->overlay(), MainWindow::tr("无法加入任务队列"), why);
        }
        return false;
    }
    if (taskId != nullptr) *taskId = queuedId;
    QString notice;
    if (isModpack) {
        notice = waiting ? MainWindow::tr("「%1」已加入队列，轮到后开始安装。")
                         : MainWindow::tr("已开始安装「%1」，可在任务中心查看进度。");
        // 整合包装成一个新实例，详情页的事办完了：收掉它回列表。模组等常要连着下几个，不收。
        if (owner.m_resourcePage->state().open) owner.m_ui->overlay()->dismiss();
    } else if (isServerPack) {
        notice = waiting ? MainWindow::tr("「%1」的服务端包已加入队列，轮到后开始下载。")
                         : MainWindow::tr("已开始下载「%1」的服务端包，可在任务中心查看进度。");
        // 和整合包同一个理由：这一单装完就是一台服务端，详情页上没事了。
        if (owner.m_resourcePage->state().open) owner.m_ui->overlay()->dismiss();
    } else if (dependenciesOnly) {
        notice = waiting ? MainWindow::tr("「%1」的前置模组已加入队列，轮到后开始下载。")
                         : MainWindow::tr("已开始下载「%1」的前置模组，可在任务中心查看进度。");
    } else {
        // 资源的 label 自己可能带书名号，不再套引号（同 `reservationProblem()`）。
        notice = waiting ? MainWindow::tr("%1 已加入队列，轮到后开始下载。")
                         : MainWindow::tr("已开始下载 %1，可在任务中心查看进度。");
    }
    owner.showStartNotice(notice.arg(subject));
    return true;
}

void ResourceInstallController::startQueuedDownload(Tasks::TaskId task, const QueuedDownload &request) {
    MainWindow &owner = m_owner;
    const QString &label = request.label;
    const QString &instanceId = request.instanceId;
    const QString &destinationDir = request.destinationDir;
    // 开始时只做静默复核：排队期间实例被移除、游戏目录被换、同名实例目录出现了，就把
    // 任务记为失败并写明原因 —— 派发器发起的流程里不能有提示框（#160）。
    // 自己上次没装完的那份（带 `wtfml.importing` 标记）判为续装，不算重名。
    QString problem;
    const InstallTarget &target = request.target;
    if (!target.instanceId.isEmpty()
        && !(QDir(AppPaths::versionDir(target.instanceId)) == QDir(target.instanceDirectory)
             && QDir(target.instanceDirectory).exists())) {
        problem = MainWindow::tr("目标实例已移除或游戏目录已切换，未开始下载。");
    } else if (QDir(AppPaths::minecraftDir()) != QDir(request.gameRoot)) {
        problem = MainWindow::tr("游戏目录已切换，未开始下载。");
    } else if (!request.modpackPath.isEmpty() && !owner.m_downloadQueue->isResumedRun(task)) {
        // 让位后重跑的这一趟：目标目录里那份半成品就是它自己的，不算重名。
        QString nameProblem;
        if (InstanceFiles::checkImportTargetName(request.confirmedName, &nameProblem, QString())
            == InstanceFiles::ImportNameVerdict::Taken) {
            problem = nameProblem;
        }
    }
    if (problem.isEmpty() && request.preserveExisting) {
        QSet<QString> reserved;
        for (const auto &file : request.files) {
            const auto path = QDir(file.dir.isEmpty() ? destinationDir : file.dir).filePath(file.filename);
            const auto key = path.toCaseFolded();
            if (reserved.contains(key) || occupiedDownloadPath(path + QStringLiteral(".disabled")) ||
                (!owner.m_downloadQueue->isResumedRun(task) && occupiedDownloadPath(path))) {
                problem = MainWindow::tr("目标位置已有文件「%1」，未重复下载。").arg(file.filename);
                break;
            }
            reserved.insert(key);
        }
    }
    if (problem.isEmpty() && !request.otherModFileNames.isEmpty()) {
        const QDir dir(destinationDir);
        const QString selectedDisabled = request.files.first().filename + QStringLiteral(".disabled");
        QString existing = occupiedDownloadPath(dir.filePath(selectedDisabled)) ? selectedDisabled : QString();
        for (const auto &name : request.otherModFileNames) {
            if (!existing.isEmpty()) break;
            const QString disabled = name + QStringLiteral(".disabled");
            existing = occupiedDownloadPath(dir.filePath(name)) ? name
                : (occupiedDownloadPath(dir.filePath(disabled)) ? disabled : QString());
        }
        if (!existing.isEmpty())
            problem = MainWindow::tr("目标位置已有文件「%1」，未重复下载。").arg(existing);
    }
    if (!problem.isEmpty()) {
        owner.appendLog(MainWindow::tr("未开始下载 %1：%2").arg(label, problem));
        owner.finishTask(task, false, problem);
        return;
    }

    owner.appendLog(
        MainWindow::tr("正在下载 %1（%2）。").arg(label, QDir::toNativeSeparators(destinationDir)));
    if (request.dependencyCount > 0 && !request.dependencyDir.isEmpty()) {
        owner.appendLog(MainWindow::tr("%1 个前置将作为模组安装到 %2。")
                            .arg(request.dependencyCount)
                            .arg(QDir::toNativeSeparators(request.dependencyDir)));
    }
    owner.m_downloadTaskLedger->setResourceLabel(label);
    owner.m_downloadTaskLedger->setTask(task);
    // 这一单的登记**必须摆在 `downloadResourceFiles()` 之前**：这批文件**盘上都已经有**时
    // （上次下完了但导入失败 / 被取消，`.mrpack` 还躺在缓存里），`downloadResourceFiles()`
    // 会在它**返回之前**就同步发完 `resourceDownloadFinished(label, true, …)` ——
    // 那时这一句还没执行，没有人接得到这一单，导入永远不开始；界面却照样弹
    // 「已经装进实例里了」。而失败那一支**不** take 记录，只有成功那一支才取
    // （见 `onResourceDownloadFinished()` 里那段 ★），所以提前登记不会漏。
    const QString &modpackPath = request.modpackPath;
    if (!modpackPath.isEmpty()) {
        const auto hit = owner.m_resourceHits.constFind(request.projectIconId);
        if (hit != owner.m_resourceHits.cend()) owner.m_resourceStore->requestIcon(hit.value());
        owner.m_pendingModpackImports.insert(
            label, {modpackPath, request.confirmedName, task, request.gameRoot, request.projectIconId,
                    request.displayTitle, request.packOrigin});
    }
    if (!request.serverPackPath.isEmpty()) {
        owner.m_pendingServerPackInstalls.insert(
            label, {request.serverPackPath, request.serverPackName, task, request.gameRoot,
                    request.serverPackTitle});
    }
    auto files = request.files;
    const bool started = owner.m_versionManager->downloadResourceFiles(
        destinationDir, instanceId, label, files, request.preserveExisting);
    if (started) {
        // 已命中缓存的批次可能在返回前同步收尾。
        if (owner.m_downloadTaskLedger->task() == task) {
            owner.m_downloadTaskLedger->setOwner(task);
            owner.m_activityCenter->tasks()->setProgress(task, 0, 0);
        }
        return;
    }
    if (!modpackPath.isEmpty()) {
        // 没开起来：刚登记的那一单作废，留着就是一条永远等不到下载的记录。
        owner.m_pendingModpackImports.remove(label);
    }
    if (!request.serverPackPath.isEmpty()) {
        owner.m_pendingServerPackInstalls.remove(label);
    }
    if (owner.m_downloadTaskLedger->task() == task) {
        owner.m_downloadTaskLedger->clearTask();
        owner.m_downloadTaskLedger->setResourceLabel(QString());
    }
    // 这一项占着队列：没开起来就必须收尾，否则后面的任务永远等它。
    if (Tasks::isActiveState(owner.m_activityCenter->tasks()->snapshot(task).state)) {
        owner.finishTask(task, false, MainWindow::tr("无法开始下载。"));
    }
}
