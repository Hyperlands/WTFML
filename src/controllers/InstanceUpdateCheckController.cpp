#include "ActivityCenterController.hpp"
#include "InstanceUpdateCheckController.hpp"
#include <QCoreApplication>
#include "ModUpdateController.hpp"
#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "InlineMessage.hpp"
#include "InstanceFilesPage.hpp"
#include "InstanceSettingsDialog.hpp"
#include "ServerSettingsPageController.hpp"
#include "ServerSettingsPage.hpp"
#include "manage/VersionDisplay.hpp"
#include "server/ServerContent.hpp"
#include "download/ServerInstall.hpp"
#include "server/ServerRegistry.hpp"
#include "settings/LauncherSettings.hpp"
#include "download/ResourceStore.hpp"
#include "util/AppPaths.hpp"
#include "util/ImageDecode.hpp"
#include "util/ZipUtil.hpp"
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QThread>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>

InstanceUpdateCheckController::InstanceUpdateCheckController(MainWindow *owner) : QObject(owner), m_owner(*owner) {}

InstanceUpdateCheckController::~InstanceUpdateCheckController() { waitForLookup(); }

void InstanceUpdateCheckController::waitForLookup() {
    if (m_updateCheck.thread != nullptr) m_updateCheck.thread->wait();
}

void InstanceUpdateCheckController::invalidateClientCheck(const QString &instanceId) {
    if (m_updateCheck.instanceId == instanceId && m_updateCheck.gameDirectory == AppPaths::minecraftDir())
        m_updateCheck.obsolete = true;
}

void InstanceUpdateCheckController::checkInstanceUpdates(const QString &instanceId, InstanceSettingsDialog *dialog,
                                     const QStringList &selectedPaths) {
    if (instanceId.isEmpty()) {
        return;
    }
    if (m_updateCheck.thread != nullptr) {
        if (m_updateCheck.instanceId == instanceId && dialog != nullptr &&
            !m_updateCheck.obsolete && m_updateCheck.gameDirectory == AppPaths::minecraftDir())
            m_updateCheck.dialog = dialog;
        else if (dialog != nullptr)
            m_pendingChecks.insert(instanceId, dialog);
        return;
    }

    // ① 候选文件只有 `mods/`。资源包、数据包、光影包**不查**：这几类的文件玩家多半
    // 自己也说不清来源，问出来大多是「读取版本列表失败」「当前文件版本不在兼容版本列表
    // 中」，没有用处，还把详情挤满（#175 定下的方向）。存档 / 原理图本来就没有"更新"这回事。
    // `selectedPaths` 那一拨（模组页里"检查选中的几条"）在这一份候选里按文件筛。
    QStringList paths;
    const QSet<QString> selectedScope(selectedPaths.begin(), selectedPaths.end());
    const QString modDir = m_owner.instanceFileDirs(instanceId).value(QStringLiteral("mod"));
    const QFileInfoList entries = modDir.isEmpty()
        ? QFileInfoList()
        : QDir(modDir).entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Name);
    for (const QFileInfo &info : entries) {
        if (!selectedScope.isEmpty() && !selectedScope.contains(info.absoluteFilePath())) continue;
        // 禁用中的文件（`X.jar.disabled`）这一趟跳过 —— 不是因为认不出（后缀不改
        // 文件内容，sha1 照样能判），而是：那一行在屏幕上是被**划掉**的（名字一道
        // 删除线、开关关着，见 InstanceFilesPage::makeRow），游戏根本不加载它 ⇒ 替它
        // 问一趟"有没有新版本"是替一个**用不到的东西**问：真答了也只是让那一行多出
        // 一个 ↑，而用户按不下去（更新那一发是要**装进这个实例**的，装一个被禁用的
        // 文件没有意义）。
        // 顺带这一趟也小一截（少读几个 jar、少发几发反查）。
        //
        // NOTE: 判据就是盘上那个名字的后缀 —— 和文件页"这一条是不是禁用着"**逐字同一
        // 个**（`disabledSuffix()`，大小写不敏感，和 InstanceFilesPage 里那处一样）。
        // NOTE: **不是**用 `identityPath()` 去重 —— 被跳过的那一条压根不进这份名单。
        if (info.fileName().endsWith(InstanceFilesPage::disabledSuffix(),
                                     Qt::CaseInsensitive)) {
            continue;
        }
        paths.append(info.absoluteFilePath());
    }
    if (paths.isEmpty()) {
        return;
    }

    // 目标（游戏版本 / 加载器）在**发任何请求之前**就得说得清（#349）。空目标不再是
    // "不筛"：没有筛时接口回的是项目全局最新版，可能是另一个游戏版本或另一个加载器的
    // jar。说不清就整趟判 Unknown，连反查那一发也不发 —— 反查回来也没有能用的结论。
    const ModDependencies::Target target =
        m_owner.dependencyTargetFor(instanceId, ResourceCatalog::Source::Modrinth);
    const QString targetProblem =
        ModDependencies::updateTargetProblem(target, ResourceCatalog::Source::Modrinth);

    beginUpdateCheck(instanceId, dialog, paths, target, targetProblem, selectedScope);
}

void InstanceUpdateCheckController::refreshServerMods() {
    if (!m_owner.m_serverSettings->isShowing(m_serverMods.id)) return;
    auto *files = m_owner.m_serverSettings->settingsPage()->contentFilesPage();
    if (files && files->directory() == m_serverMods.folder) files->refresh();
}

void InstanceUpdateCheckController::decorateServerMods(
    const QString &serverId, const QString &folder, QList<InstanceFilesPage::ListedFile> &files) {
    ServerMods next;
    next.id = serverId;
    next.folder = folder;
    QStringList missing;
    for (auto &file : files) {
        const QString path = file.info.absoluteFilePath();
        const auto stamp = qMakePair(file.info.size(), file.info.lastModified().toMSecsSinceEpoch());
        next.stamps.insert(path, stamp);
        if (serverId == m_serverMods.id && m_serverMods.stamps.value(path) == stamp) {
            file.note = m_serverMods.notes.value(path);
            file.icon = m_serverMods.icons.value(path);
            if (!file.note.isEmpty()) next.notes.insert(path, file.note);
            if (m_serverMods.icons.contains(path)) next.icons.insert(path, file.icon);
        }
        if (!next.icons.contains(path)) missing.append(path);
    }
    if (serverId == m_serverMods.id && folder == m_serverMods.folder &&
        next.stamps == m_serverMods.stamps) return;

    const auto generation = next.generation = m_serverMods.generation + 1;
    m_serverMods = std::move(next);
    m_pendingServer.clear();
    const QString key = QStringLiteral("server:") + serverId;
    m_owner.m_instanceOutdatedPaths.remove(key);
    m_owner.m_instanceUpdateResults.remove(key);
    m_owner.m_instanceUpdateTargets.remove(key);
    // 先让列目录和建行结束。图标只读包内文件，不等网络或客户端的更新队列。
    QTimer::singleShot(0, this, [this, generation, serverId] {
        if (generation != m_serverMods.generation) return;
        m_owner.pushServerModUpdates(serverId);
        m_owner.checkServerModUpdates(serverId);
    });
    if (missing.isEmpty()) return;
    using Images = QHash<QString, QImage>;
    auto *watcher = new QFutureWatcher<Images>(this);
    connect(watcher, &QFutureWatcher<Images>::finished, this, [this, watcher, generation, missing] {
        watcher->deleteLater();
        if (generation != m_serverMods.generation) return;
        const auto images = watcher->result();
        for (const auto &path : missing)
            m_serverMods.icons.insert(path, QPixmap::fromImage(images.value(path)));
        if (!images.isEmpty()) refreshServerMods();
    });
    watcher->setFuture(QtConcurrent::run([missing] {
        Images images;
        for (qsizetype offset = 0; offset < missing.size(); offset += 16) {
            const auto bytes = ZipUtil::readIconsBatch(missing.mid(offset, 16));
            for (auto it = bytes.cbegin(); it != bytes.cend(); ++it) {
                const auto image = ImageDecode::decode(it.value());
                if (!image.isNull()) images.insert(it.key(),
                    image.scaled(128, 128, Qt::KeepAspectRatio, Qt::SmoothTransformation));
            }
        }
        return images;
    }));
}

void InstanceUpdateCheckController::checkServerUpdates(const QString &serverId) {
    if (serverId != m_serverMods.id || m_serverMods.stamps.isEmpty()) return;
    if (m_updateCheck.thread != nullptr) {
        m_pendingServer = serverId;
        return;
    }
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    if (entry.dirPath.isEmpty() || ServerContent::modsDir(entry.dirPath) != m_serverMods.folder) return;
    ModDependencies::Target target;
    target.instanceId = QStringLiteral("server:") + serverId;
    target.server = true;
    target.gameVersion = entry.gameVersion;
    target.loader = ServerInstall::flavorToken(entry.flavor);
    target.source = ResourceCatalog::Source::Modrinth;
    // 来源与版本检查共用一次反查。未知加载器仍能识别来源，回调中再判断是否可查版本。
    beginUpdateCheck(target.instanceId, nullptr, m_serverMods.stamps.keys(), target, {}, {});
}

void InstanceUpdateCheckController::beginUpdateCheck(const QString &instanceId,
                                                    InstanceSettingsDialog *dialog,
                                                    const QStringList &paths,
                                                    const ModDependencies::Target &target,
                                                    const QString &targetProblem,
                                                    const QSet<QString> &selectedScope) {
    m_updateCheck = UpdateCheckRun{};
    m_updateCheck.selectedScope = selectedScope;
    m_updateCheck.instanceId = instanceId;
    m_updateCheck.gameDirectory = AppPaths::minecraftDir();
    m_updateCheck.target = target;
    // 结果回来时要递给**同一页**（见 UpdateCheckRun::dialog 那段）。弱引用：收页了就不递。
    m_updateCheck.dialog = dialog;
    if (!targetProblem.isEmpty()) {
        // 一条文件一行"说不清"，理由写明缺的是游戏版本还是加载器。`finishUpdateCheck()`
        // 照常写报告 / 任务中心，只是这一趟没有任何网络请求。
        for (const QString &path : paths) {
            ModDependencies::UpdateVerdict verdict;
            verdict.item.path = path;
            verdict.reason = targetProblem;
            m_updateCheck.verdicts.append(verdict);
        }
        finishUpdateCheck(instanceId);
        return;
    }
    const bool serverScope = instanceId.startsWith(QStringLiteral("server:"));
    if (serverScope) m_updateCheck.serverGeneration = m_serverMods.generation;
    const QString label = serverScope
        ? ServerRegistry::describe(instanceId.mid(int(QStringLiteral("server:").size()))).name
        : m_owner.instanceDisplayName(instanceId);
    m_owner.appendLog(MainWindow::tr("正在检查「%1」的模组更新（%2 个文件）…")
                  .arg(label)
                  .arg(paths.size()));

    InstanceIconLookup::Options options;
    // 三个口子和 ResourceStore / VersionManager / 文件管理页那三处**同一份设置**。
    options.curseForgeApiKey = m_owner.m_settings->curseForgeApiKey();
    options.modrinthApiBaseOverride = m_owner.m_settings->modrinthApiBaseOverride();
    options.curseForgeApiBaseOverride = m_owner.m_settings->curseForgeApiBaseOverride();
    options.cacheDir = AppPaths::instanceIconCacheDir();
    options.cacheKey = instanceId;
    options.requireVersionMetadata = true;

    // NOTE: 线程对象由 `finishUpdateCheck()` 自己收（见那一段 ★）—— 走到这里时
    // 上一趟要么已经跑完、要么被上面那道 `m_updateCheck.thread != nullptr` 挡回去了。
    m_updateCheck.thread = QThread::create([this, paths, options, instanceId]() {
        const InstanceIconLookup::Result result = InstanceIconLookup::lookup(paths, options);
        QMetaObject::invokeMethod(
            this,
            [this, result, instanceId]() { onUpdateCheckLookupFinished(result, instanceId); },
            Qt::QueuedConnection);
    });
    m_updateCheck.thread->setParent(this);
    m_updateCheck.thread->start();
}

void InstanceUpdateCheckController::onUpdateCheckLookupFinished(const InstanceIconLookup::Result &lookup,
                                            const QString &instanceId) {
    // 回来看的这一趟是不是**现在**要的那一趟（用户完全可能又点了一次检查、或者换了实例）。
    if (m_updateCheck.instanceId != instanceId) {
        return;
    }
    auto result = lookup;
    if (m_updateCheck.serverGeneration) {
        if (m_updateCheck.serverGeneration != m_serverMods.generation) {
            finishUpdateCheck(instanceId);
            return;
        }
        QHash<QString, QString> notes;
        for (const auto &found : InstanceIconLookup::dedupeByPriority(result.found)) {
            const auto &hit = found.hit;
            if (hit.projectId.isEmpty()) continue;
            const auto title = hit.title.isEmpty() ? hit.projectId : hit.title;
            notes.insert(found.path, ResourceCatalog::sourceLabel(hit.source) + QStringLiteral(" · ") + title);
        }
        if (notes != m_serverMods.notes) {
            m_serverMods.notes = std::move(notes);
            refreshServerMods();
        }
        // 禁用文件也要显示来源，但不发版本查询。
        result.found.removeIf([](const auto &found) { return ServerContent::isDisabledName(found.path); });
    }
    // 反查那一趟自己的毛病（读不动几个文件 / 整趟没跑完）——报告末尾照实说一句。
    // **不算失败**：认出来的那些照样判（那是真的）。
    if (!result.problem.isEmpty()) {
        m_updateCheck.lookupNote = result.problem;
        m_updateCheck.lookupFailed = true;
    } else if (result.unreadable > 0) {
        m_updateCheck.lookupNote =
            MainWindow::tr("无法读取 %1 个文件，相关模组未完成检查。")
                .arg(result.unreadable);
    }
    m_updateCheck.unreadable = result.unreadable;

    // 这一趟开始时就定下来的目标（`UpdateCheckRun::target`）。回扣一次实例 meta 会让
    // 钥匙 / 请求体 / 判定三处读到不同的值 —— 而它们必须是同一句话。
    const ModDependencies::Target &target = m_updateCheck.target;
    const auto itemForFound = [](const InstanceIconLookup::Found &found) {
        ModDependencies::InstalledItem item;
        item.path = found.path;
        item.iconKey = found.hit.iconCacheId();
        item.title = found.hit.title;
        item.sha1 = found.sha1;
        item.currentVersion = found.currentVersion;
        item.projectId = found.hit.projectId;
        item.source = found.hit.source;
        // 候选只有 `mods/` 里的 jar，加载器这一格恒为真（见 `checkInstanceUpdates()` ①）。
        item.loaderApplies = true;
        return item;
    };
    const QString targetProblem =
        ModDependencies::updateTargetProblem(target, ResourceCatalog::Source::Modrinth);
    if (!targetProblem.isEmpty()) {
        // 反查跑着的时候实例 meta 也可能被改：目标现在已经说不清 ⇒ 跟开头那一趟一样，
        // 一条结论都不发请求，全部判 Unknown（理由同上）。
        for (const InstanceIconLookup::Found &found : result.found) {
            if (found.hit.projectId.isEmpty()) {
                continue;
            }
            ModDependencies::UpdateVerdict verdict;
            verdict.item = itemForFound(found);
            verdict.reason = targetProblem;
            m_updateCheck.verdicts.append(verdict);
        }
        finishUpdateCheck(instanceId);
        return;
    }

    // **一个文件只查一家**（缘由见 `UpdateCheckRun::fallbackItems` 那段）。
    // 先量一遍"哪几个文件 Modrinth 认出来了" —— 同一个文件在两家都认出来时，
    // 下面那两条记录（路径逐字同一个）只有**第一条**该往下走。
    // 必须**单独走一趟**：`result.found` 的顺序不定（两份回复都是哈希表），
    // 边遍历边攒的话，"CurseForge 那条"完全可能排在"Modrinth 那条"前面。
    //
    // NOTE: 这两条**都可能是从盘上那份缓存里读出来的**（`InstanceIconLookup` 一个文件
    // 记主身份 + `fallbacks`，见那边 `CacheEntry`）。只留下一条的那个 bug 就是 #354：那一版
    // 缓存里后写进去的 CurseForge 把 Modrinth 挤掉了，于是这一段里 `modrinthPaths` 永远
    // 不含那个文件，下面批量那一发对它根本不发 —— 而 CurseForge 上「最新」就是盘上这一版。
    QSet<QString> modrinthPaths;
    for (const InstanceIconLookup::Found &found : result.found) {
        if (found.hit.projectId.isEmpty()) {
            continue;
        }
        if (found.hit.source == ResourceCatalog::Source::Modrinth) {
            modrinthPaths.insert(found.path);
        }
    }

    for (const InstanceIconLookup::Found &found : result.found) {
        if (found.hit.projectId.isEmpty()) {
            continue;
        }
        const ModDependencies::InstalledItem item = itemForFound(found);
        // NOTE: 只有 Modrinth 有这个接口 —— CurseForge 那些照旧一项目一发（它们通常
        // 只占一小撮，几发不成气候；而"两家的号不是一套"这件事在下面那把钥匙上
        // 已经带着来源了）。
        // 这一条该带的加载器（`item.loaderApplies` 那一位的用法，
        // 见 `ModDependencies::kindUsesLoader()` 那段）。**每一处拼钥匙 / 发请求都得
        // 走它** —— 直接递 `target.loader` 的话，资源包那几类又带上「fabric」了。
        const QString itemLoader = item.loaderApplies ? target.loader : QString();
        if (found.hit.source == ResourceCatalog::Source::Modrinth && !found.sha1.isEmpty()) {
            // 批量那一发**按钥匙分组**（加载器不同的两拨不能合成一发 —— 见
            // `UpdateCheckRun::batchItems` 那段）。
            const QString batchKey =
                ModDependencies::latestVersionsKeyFor(QStringLiteral("update"), target.gameVersion,
                                                      itemLoader);
            m_updateCheck.batchItems[batchKey][found.sha1.toLower()].append(item);
            m_updateCheck.batchLoader.insert(batchKey, itemLoader);
            continue;
        }
        // 钥匙跟着**这一条自己的来源**走（两家的 id 空间不是一套，问错边问出来的是
        // 另一个项目）。来源在 hit 上，不在 target 上。
        const QString key = ModDependencies::versionsKeyFor(
            QStringLiteral("update"), found.hit.projectId, target.gameVersion, itemLoader,
            found.hit.source);
        // 同一个文件 Modrinth 那边也认出来了 ⇒ **押着**（它已经在 `batchItems` 里了，
        // 而两家的答案在这里同义）。等批量那一发回来看它有没有这个 sha1 的答案：有就
        // 到此为止（这一条已经被判过），没有才退回问 CurseForge。
        if (found.hit.source != ResourceCatalog::Source::Modrinth &&
            modrinthPaths.contains(found.path)) {
            m_updateCheck.fallbackItems[key].append(item);
            continue;
        }
        m_updateCheck.itemsByKey[key].append(item);
    }

    m_updateCheck.waitingKeys.clear();
    for (auto it = m_updateCheck.itemsByKey.constBegin();
         it != m_updateCheck.itemsByKey.constEnd(); ++it) {
        m_updateCheck.waitingKeys.insert(it.key());
    }
    // 批量那几发（Modrinth 那一拨）：**一把钥匙一发**（模组那拨带加载器、资源包那拨不带
    // —— 见 `UpdateCheckRun::batchItems` 那段）。空表就整个不发（"一个都不用问"也是走完了）。
    for (auto it = m_updateCheck.batchItems.constBegin();
         it != m_updateCheck.batchItems.constEnd(); ++it) {
        m_updateCheck.pendingBatchKeys.insert(it.key());
        m_owner.m_resourceStore->fetchLatestVersions(it.key(), it.value().keys(), target.gameVersion,
                                             m_updateCheck.batchLoader.value(it.key()));
    }
    if (m_updateCheck.waitingKeys.isEmpty() && m_updateCheck.pendingBatchKeys.isEmpty()) {
        // 一个都没认出来（新实例、或者全是自己改过的 jar）——**照样出一份报告**：
        // "一个都认不出来"正是用户需要知道的事，闷着不说是最坏的。
        finishUpdateCheck(instanceId);
        return;
    }

    dispatchVersionChecks();
}

void InstanceUpdateCheckController::dispatchVersionChecks() {
    // 给其它元数据请求留出 Control 名额。项目轮到出发时再开始请求计时。
    constexpr qsizetype maxActive = 2;
    const QSet<QString> pending = m_updateCheck.waitingKeys;
    for (const QString &key : pending) {
        if (m_updateCheck.activeVersionKeys.size() >= maxActive) break;
        if (!m_updateCheck.waitingKeys.contains(key) || m_updateCheck.activeVersionKeys.contains(key)) continue;
        requestUpdateCheckVersions(key);
    }
}

void InstanceUpdateCheckController::requestUpdateCheckVersions(const QString &requestKey) {
    const QList<ModDependencies::InstalledItem> items = m_updateCheck.itemsByKey.value(requestKey);
    if (items.isEmpty() || m_updateCheck.activeVersionKeys.contains(requestKey)) {
        return; // 这一把底下没人 = 不是这一趟的钥匙，不发
    }
    m_updateCheck.activeVersionKeys.insert(requestKey);
    // 目标（游戏版本 / 加载器）用这一趟开始时定下来的那一份（见 `UpdateCheckRun::target`）：
    // 钥匙、请求体、判定三处必须说的是同一句话。
    const ModDependencies::Target &target = m_updateCheck.target;
    // 项目号从钥匙里读不出来（钥匙是拼出来的一串），所以从这一组里那一条自己的 `iconKey`
    // （`<来源>-<项目号>`）上取。
    const ModDependencies::InstalledItem &any = items.first();
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    const int dash = any.iconKey.indexOf(QLatin1Char('-'));
    if (dash > 0) {
        ResourceCatalog::sourceFromKey(any.iconKey.left(dash), &source);
    }
    const QString projectId = dash > 0 ? any.iconKey.mid(dash + 1) : any.iconKey;
    const QString itemLoader = any.loaderApplies ? target.loader : QString();
    m_owner.m_resourceStore->fetchVersions(requestKey, projectId, source, target.gameVersion, itemLoader);
}

void InstanceUpdateCheckController::onUpdateCheckLatestFinished(
    const QString &requestKey, const QHash<QString, ResourceCatalog::VersionEntry> &latest,
    const QString &problem) {
    // 不是这一趟等的那一发就丢掉（这一把钥匙只有更新检测在用，但"是不是我这一趟"这件事
    // 还是得问一句 —— 用户完全可能刚又点了一次检查）。
    if (!m_updateCheck.pendingBatchKeys.contains(requestKey)) {
        return;
    }
    m_updateCheck.pendingBatchKeys.remove(requestKey);
    for (auto it = latest.constBegin(); it != latest.constEnd(); ++it) {
        m_updateCheck.batchAnswered.insert(it.key());
    }

    QSet<QString> heldPaths;
    for (auto it = m_updateCheck.fallbackItems.constBegin();
         it != m_updateCheck.fallbackItems.constEnd(); ++it) {
        for (const ModDependencies::InstalledItem &item : it.value()) {
            heldPaths.insert(item.path);
        }
    }

    // 只判**这一发**问回来的那一拨（`batchItems` 现在按钥匙分层，别的钥匙底下那些不归它）。
    const ModDependencies::Target &target = m_updateCheck.target;
    const QHash<QString, QList<ModDependencies::InstalledItem>> answeredItems =
        m_updateCheck.batchItems.value(requestKey);
    for (auto it = answeredItems.constBegin(); it != answeredItems.constEnd(); ++it) {
        const ResourceCatalog::VersionEntry found = latest.value(it.key());
        for (const ModDependencies::InstalledItem &item : it.value()) {
            if (found.id.isEmpty() && heldPaths.contains(item.path)) {
                continue; // 交给退回的那一发（上面那段）
            }
            const ModDependencies::UpdateVerdict verdict =
                ModDependencies::judgeUpdateAgainstLatest(item, found, target, problem);
            m_updateCheck.verdicts.append(verdict);
            // "这条可更新"的那一瞬间把它该换成的那一版留一份（和单发那条路同一个规矩，
            // 见 UpdateCheckRun::latestByPath）。
            if (verdict.state == ModDependencies::UpdateState::Outdated && !found.id.isEmpty()) {
                m_updateCheck.latestByPath.insert(item.path, found);
            }
        }
    }

    if (!m_updateCheck.pendingBatchKeys.isEmpty()) {
        return;
    }

    // NOTE: 判据是**这一趟攒下来的那一份**（`batchAnswered`，跨所有批量钥匙），
    // 不是这一发的回复 —— 批量现在分几发，只看这一发的话另一把钥匙答过的那些
    // 会被当成"没答"再问一遍（见上面那段）。
    //
    // 分流必须**逐条**做，不能"这一把钥匙底下只要有一条答过就整组跳过"。
    // 一把钥匙 = 一个项目，而同一个项目完全可能对应盘上**两个文件**（比如它发过一个
    // 本体包和一个附加包，用户两个都装了；或者同一个 jar 放过两份不同版本）。那种
    // 情况下 Modrinth 完全可能只答得出其中一个 sha1：整组跳过的写法会把另一个文件
    // **一条结论都不给** —— 它既不在 `itemsByKey`（不会被问、不会被判），也不在
    // `verdicts` 里 ⇒ 报告里凭空少一行、`checked` 数也比盘上的文件少。屏幕上完全
    // 看不出来（其余几条都正常），正是这一套最怕的那种"安静地少一条"。
    for (auto it = m_updateCheck.fallbackItems.constBegin();
         it != m_updateCheck.fallbackItems.constEnd(); ++it) {
        QList<ModDependencies::InstalledItem> unanswered;
        for (const ModDependencies::InstalledItem &item : it.value()) {
            if (!item.sha1.isEmpty() && m_updateCheck.batchAnswered.contains(item.sha1)) {
                continue; // Modrinth 答过这一条，上面那个循环已经把它判过了
            }
            unanswered.append(item);
        }
        if (unanswered.isEmpty()) {
            continue;
        }
        // 挪进 `itemsByKey` —— **这一挪同时把它算进收尾判据**（那把钥匙发出去之后
        // `onUpdateCheckVersionsFinished()` 判的就是这儿这一组）。只挪**没答过的那几条**：
        // 答过的已经在上面判过了，再挪一遍就是同一个文件两条结论。
        m_updateCheck.itemsByKey[it.key()].append(unanswered);
        // 同一个项目的**另一条**（比如它底下还有一个只有 CurseForge 认出来的文件）如果
        // 已经发出去过了，就不再发第二发 —— 答案本来就是同一份（版本列表是按项目问的），
        // 而 `onUpdateCheckVersionsFinished()` 是按**答案回来时**那一组来判的，照样判得到。
        m_updateCheck.waitingKeys.insert(it.key());
    }
    m_updateCheck.fallbackItems.clear();
    dispatchVersionChecks();

    if (m_updateCheck.waitingKeys.isEmpty()) {
        finishUpdateCheck(m_updateCheck.instanceId);
    }
}

void InstanceUpdateCheckController::onUpdateCheckVersionsFinished(const QString &requestKey,
                                              const QList<ResourceCatalog::VersionEntry> &versions,
                                              const QString &problem) {
    if (!m_updateCheck.activeVersionKeys.remove(requestKey)) {
        return; // 不是这一趟等的（详情页那一发 / 前置那一趟 / 已经判过的那把）
    }
    m_updateCheck.waitingKeys.remove(requestKey);

    const ModDependencies::Target &target = m_updateCheck.target;
    const QList<ResourceCatalog::VersionEntry> &answer =
        problem.isEmpty() ? versions : QList<ResourceCatalog::VersionEntry>();
    for (const ModDependencies::InstalledItem &item : m_updateCheck.itemsByKey.value(requestKey)) {
        const ModDependencies::UpdateVerdict verdict =
            ModDependencies::judgeUpdate(item, answer, target, problem);
        m_updateCheck.verdicts.append(verdict);
        if (verdict.state == ModDependencies::UpdateState::Outdated) {
            // **不是** `answer.first()`：`judgeUpdate()` 会先按发布日期排序、再筛掉
            // 不支持目标实例的版本，它认定的"最新"可能不在接口顺序的第一格上。
            // 按 id 取回它挑的那一条，点更新才会装到正确的版本。
            for (const ResourceCatalog::VersionEntry &entry : answer) {
                if (entry.id == verdict.latestVersionId) {
                    m_updateCheck.latestByPath.insert(item.path, entry);
                    break;
                }
            }
        }
    }
    dispatchVersionChecks();
    // 这一节手上这两样是两条**互相独立**的线：`waitingKeys` 是"一项目一发"那一拨
    // （CurseForge 那些），`pendingBatchKeys` 是 Modrinth 那一拨的批量那几发。只看
    // `waitingKeys` 的话，一个**两家都有**的实例上（一部分走批量、一部分走单发）
    // 只要单发里**任意一发**先回来、而它正好是最后一把没还的钥匙，
    // 这一趟就当场收尾了 —— 批量那一发回来时它自己那一句闸（见上面）直接 return：
    // **批量那一拨一条都不会进报告**，退回问 CurseForge 的那一拨（`fallbackItems`）
    // 也一辈子不会发出去。屏幕上是一份"检查了 80 个资源"的正常报告，日志也干干净净
    // —— 用户看到的就是「无法正常获取更新」。
    // 收尾判据必须和 `checkInstanceUpdates()` / `onUpdateCheckLatestFinished()` 那两句
    // （"空表 + 没有批量"）**逐字同一条**。
    if (m_updateCheck.waitingKeys.isEmpty() && m_updateCheck.pendingBatchKeys.isEmpty()) {
        finishUpdateCheck(m_updateCheck.instanceId);
    }
}

void InstanceUpdateCheckController::finishUpdateCheck(QString instanceId) {
    if (m_updateCheck.instanceId != instanceId || !m_updateCheck.waitingKeys.isEmpty() ||
        !m_updateCheck.pendingBatchKeys.isEmpty()) return;
    const UpdateCheckRun run = m_updateCheck;
    const bool serverScope = instanceId.startsWith(QStringLiteral("server:"));
    const QString serverId = serverScope ? instanceId.mid(int(QStringLiteral("server:").size())) : QString();
    const QString instanceLabel = serverScope
        ? ServerRegistry::describe(serverId).name
        : m_owner.instanceDisplayName(instanceId);
    if (run.thread != nullptr) {
        if (!run.thread->isFinished()) {
            run.thread->wait();
        }
        run.thread->deleteLater();
    }
    m_updateCheck = UpdateCheckRun{};
    if (!m_pendingChecks.isEmpty()) {
        const auto pending = m_pendingChecks;
        m_pendingChecks.clear();
        QTimer::singleShot(0, this, [this, pending] {
            for (auto it = pending.cbegin(); it != pending.cend(); ++it)
                if (it.value()) checkInstanceUpdates(it.key(), it.value(), {});
        });
    }

    if (!m_pendingServer.isEmpty()) {
        const auto pending = m_pendingServer;
        m_pendingServer.clear();
        QTimer::singleShot(0, this, [this, pending] { checkServerUpdates(pending); });
    }
    if (serverScope && run.serverGeneration != m_serverMods.generation) return;
    // 回滚、更新或切换游戏目录之后，旧文件的检查结果不能写回当前实例。
    if (!serverScope && (run.obsolete || run.gameDirectory != AppPaths::minecraftDir())) return;

    QList<ModDependencies::UpdateVerdict> outdated;
    QList<ModDependencies::UpdateVerdict> unknown;
    QList<ModDependencies::UpdateVerdict> current;
    for (const ModDependencies::UpdateVerdict &verdict : run.verdicts) {
        switch (verdict.state) {
        case ModDependencies::UpdateState::Outdated:
            outdated.append(verdict);
            break;
        case ModDependencies::UpdateState::UpToDate:
            current.append(verdict);
            break;
        case ModDependencies::UpdateState::Unknown:
            unknown.append(verdict);
            break;
        }
    }

    // 这一趟查出来的"哪几条有新版本"**必须留下来**：文件管理那一页状态栏里那一格
    // 「可更新」要的就是它 —— 不留的话，那趟检测只在弹框里活了几秒钟，
    // "筛出可更新的那几条"一次都做不到。
    // 只查了**选中的几个文件**时范围之外的结论照旧留着（这一趟没问过它们，旧答案比
    // 没有强）；不带 `selectedScope` 的那一趟整份换掉。
    MainWindow::UpdateCheckResult raw;
    raw.verdicts = ModDependencies::mergeScopedUpdates(
        m_owner.m_instanceUpdateResults.value(instanceId).verdicts, run.verdicts,
        run.selectedScope);
    raw.lookupNote = run.lookupNote;
    m_owner.m_instanceUpdateResults.insert(instanceId, raw);
    // 目标版本那一格同理：整份查换掉，按文件筛只动筛到的那几条。
    auto targets = run.selectedScope.isEmpty()
        ? QHash<QString, ResourceCatalog::VersionEntry>()
        : m_owner.m_instanceUpdateTargets.value(instanceId);
    for (const auto &path : run.selectedScope) targets.remove(path);
    for (auto it = run.latestByPath.cbegin(); it != run.latestByPath.cend(); ++it)
        targets.insert(it.key(), it.value());
    m_owner.m_instanceUpdateTargets.insert(instanceId, targets);
    if (!serverScope) {
        QHash<QString, QString> sha1ByKey;
        const QString instanceDirForPolicy = AppPaths::versionDir(instanceId);
        for (const ModDependencies::UpdateVerdict &verdict : run.verdicts) {
            const QString key = UpdatePolicy::storeKey(
                instanceDirForPolicy, InstanceFilesPage::identityPath(verdict.item.path));
            if (!key.isEmpty()) {
                sha1ByKey.insert(key, verdict.item.sha1);
            }
        }
        if (m_owner.m_modUpdates->dropChangedPins(instanceId, std::move(sha1ByKey))) {
            m_owner.saveUpdatePolicy();
        }
    }
    // 名单由**唯一那一处**按现在这本账算（见 rebuildInstanceOutdatedPaths）。
    if (serverScope) {
        QStringList outdatedPaths;
        for (const ModDependencies::UpdateVerdict &verdict : outdated) {
            outdatedPaths.append(verdict.item.path);
        }
        outdatedPaths.sort();
        m_owner.m_instanceOutdatedPaths.insert(instanceId, outdatedPaths);
        m_owner.pushServerModUpdates(serverId);
    } else {
        m_owner.rebuildInstanceOutdatedPaths(instanceId);
        // **先记账再递**：递出去的那一份是上面这一行写的（不是从这里临时拼的），于是"这一页
        // 现在筛得出来的"和"下一次开这一页筛得出来的"永远是同一份。
        m_owner.pushInstanceFileUpdates(run.dialog, instanceId);
    }
    const auto byName = [](const ModDependencies::UpdateVerdict &a,
                           const ModDependencies::UpdateVerdict &b) {
        return a.item.title < b.item.title;
    };
    std::sort(outdated.begin(), outdated.end(), byName);
    std::sort(unknown.begin(), unknown.end(), byName);
    std::sort(current.begin(), current.end(), byName);

    const auto displayName = [](const ModDependencies::UpdateVerdict &verdict) {
        if (!verdict.item.title.isEmpty()) {
            return verdict.item.title;
        }
        // 名字取不到就用文件名 —— 那是**盘上那一条**的名字，用户能照它找到文件。
        return QFileInfo(verdict.item.path).fileName();
    };

    QStringList lines;
    for (const ModDependencies::UpdateVerdict &verdict : outdated) {
        lines.append(QStringLiteral("• %1 —— %2 %3")
                         .arg(displayName(verdict), ModDependencies::updateOutdatedText(),
                              verdict.latestVersionNumber));
    }
    for (const ModDependencies::UpdateVerdict &verdict : unknown) {
        lines.append(QCoreApplication::translate("InstanceUpdateCheckController", "• %1 —— %2：%3")
                         .arg(displayName(verdict), ModDependencies::updateUnknownText(),
                              verdict.reason));
    }
    for (const ModDependencies::UpdateVerdict &verdict : current) {
        lines.append(QStringLiteral("• %1 —— %2")
                         .arg(displayName(verdict), ModDependencies::updateUpToDateText()));
    }

    const int checked = run.verdicts.size();
    // 未能检查的 = 判不出结论的那几条 + 反查那一趟读不动的文件（后者连结论都没有）。
    const int unchecked = unknown.size() + run.unreadable;
    QString summary = ModDependencies::updateSummaryText(checked, outdated.size());
    if (unchecked > 0) {
        summary += QCoreApplication::translate("InstanceUpdateCheckController", "%1 个模组未能检查。")
                       .arg(unchecked);
    }

    m_owner.appendLog(MainWindow::tr("更新检测（%1）：%2").arg(instanceLabel, summary));
    for (const QString &line : lines) {
        m_owner.appendLog(QStringLiteral("  ") + line);
    }
    if (run.lookupNote.isEmpty() && unchecked == 0) {
        m_lastIncompleteReports.remove(instanceId);
        return;
    }
    QStringList problems;
    if (!run.lookupNote.isEmpty()) problems.append(run.lookupNote);
    for (const auto &verdict : unknown)
        problems.append(QStringLiteral("%1：%2").arg(displayName(verdict), verdict.reason));
    problems.removeDuplicates();
    problems.sort();
    const QString details = problems.join(QLatin1Char('\n'));
    if (m_lastIncompleteReports.value(instanceId) == details) return;
    m_lastIncompleteReports.insert(instanceId, details);
    const auto task = m_owner.m_activityCenter->begin(
        Tasks::TaskKind::UpdateCheck,
        MainWindow::tr("模组更新检查 / %1").arg(instanceLabel),
        instanceId);
    // **有查成的就记完成**：个别资源没查成（认不出来、那一发没回来、这一版不在列表里）是
    // 这趟结果里的一条事实，写在详情里就够；记成失败会让「查了 80 个、1 个没查成」和
    // 「一个都没查成」在任务中心里长得一模一样。
    // 记失败只有一种情形：有东西没查成，而**一条都没查成**（或者反查整趟没跑完、一条结论
    // 都没有）—— 那才是检查本身没进行下去。
    const int succeeded = outdated.size() + current.size();
    const bool wholeFailure = (unchecked > 0 && succeeded == 0) || (run.lookupFailed && checked == 0);
    if (wholeFailure) {
        m_owner.m_activityCenter->finish(task, false,
            MainWindow::tr("更新检查结果可能不完整") + QLatin1Char('\n') + summary + QLatin1Char('\n') + details, false);
    } else {
        // 详情走**带结果详情的那一个**成功收尾：不带详情的 `succeed(id)` 会把它清掉。
        m_owner.m_activityCenter->tasks()->succeed(task, summary + QLatin1Char('\n') + details);
    }
}
