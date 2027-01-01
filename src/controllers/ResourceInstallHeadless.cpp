/**
 * @file ResourceInstallHeadless.cpp
 * @brief `ResourceInstallController` 的无界面安装入口（#209 D1、#283 D2-2）。
 *
 * 界面那一趟要问落点、缺的前置要不要一起下、加载器对不上还装不装。这一条没有一处询问：
 * 落点就是调用方点名的实例，前置一律按目标实例解析。顺序是搜索（只在没给项目号时）→
 * 问主版本 → 按实例的游戏版本与加载器挑一版 → 问缺的必装前置 →（预览到此为止）→
 * 一起塞进共享下载器队列。每一发都带自己的消费方名字：`ResourceStore` 按钥匙去重，
 * 和界面那一趟撞上会让先发的那一发永远等不到回信。
 *
 * 【两段执行（D2-2）】
 *
 * `previewHeadless()` 只解析：交回一个 `HeadlessInstallPlan`（版本、前置、预计跳过的同名文件、
 * 总大小），盘上一个字节不动、队列里不排任何一单。玩家批准之后 `installHeadlessPlanned()`
 * 按同一份 plan 排队下载，**不再联网挑版本或前置** —— 卡片上写的和真要下的就是同一份。
 * `installHeadless()`（D1 那个入口）内部就是这两段串起来，对外行为不变。
 *
 * 三道闸：preview 时查实例占用、查活动修复事务、查同项目已装（只对模组）；**开始下载时**
 * 再查一次实例占用与活动修复事务（d-plan §8 那一处：批准到落盘之间玩家完全可能开了修复，
 * 那一下必须一个文件都不写）。
 *
 * 下载清单在**真正轮到这一单开始下载时**才定稿：那时才把“盘上已经有的同名文件”剔出去，
 * 也才记下“这一趟新增了哪些文件”。排队期间别人放进去的同名文件不算我们新增的，取消或失败时
 * 也不会被删。下载完按盘上的实际字节重算大小和 SHA-1；失败或校验不过时删掉本次新增的文件，
 * 不留部分安装。记录在 `<当前游戏目录>/versions/.wtfml/cache/resource-install-records/<id>.json`，id 跟着结果交回去。
 *
 * 限制：检查点续装能在重启后把这单下完，但内存里的任务已经不在，那些文件不会进记录，
 * 因而不能用安装记录撤销。
 */

#include "controllers/ResourceInstallController.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <memory>

#include "MainWindow.hpp"
#include "agent/AgentBackupIndex.hpp"
#include "agent/AgentRepairTransaction.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "download/ResourceStore.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/InstanceIconLookup.hpp"
#include "operations/ModDeclarations.hpp"
#include "settings/LauncherSettings.hpp"
#include "util/ZipUtil.hpp"
#include "tasks/TaskManager.hpp"
#include "util/AppPaths.hpp"

namespace {

QString foldedPath(const QString &path) {
    return QDir::cleanPath(path).toCaseFolded();
}

bool pathOccupied(const QString &path) {
    const QFileInfo info(path);
    return info.exists() || info.isSymLink() || info.isJunction();
}

/// 落盘之后重算一遍：记录里的大小 / SHA-1 是**盘上这一份**的，不是接口报的那一串。
/// 读失败、读到的字节数和文件大小不一致都算失败 —— 半个文件算出来的 SHA-1 不能进记录。
bool hashInstalledFile(const QString &path, qint64 *size, QString *sha1) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const qint64 expectedSize = file.size();
    if (expectedSize < 0) return false;
    QCryptographicHash hash(QCryptographicHash::Sha1);
    qint64 total = 0;
    while (true) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) break;
        hash.addData(chunk);
        total += chunk.size();
    }
    if (file.error() != QFileDevice::NoError || total != expectedSize) return false;
    if (size != nullptr) *size = total;
    if (sha1 != nullptr) *sha1 = QString::fromLatin1(hash.result().toHex());
    return true;
}

QString newInstallId() {
    return QStringLiteral("install-") +
           QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss")) +
           QLatin1Char('-') + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
}

/// `installRecordPath()` 只接 `newInstallId()` 生成的那一种格式；D2 撤销时 id 来自模型参数，
/// 不能让 `../../x` 这种串拼进 cache 目录。
bool isInstallId(const QString &installId) {
    static const QRegularExpression pattern(
        QStringLiteral("\\Ainstall-\\d{8}-\\d{6}-[0-9a-f]{8}\\z"));
    return pattern.match(installId).hasMatch();
}

/// 盘上这个文件是不是这一版要下的那一份（续跑时用来判断哪些已经下完）。
bool downloadedFileMatches(const QString &path, const VersionManager::ResourceFile &file) {
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) return false;
    if (file.size > 0 && info.size() != file.size) return false;
    if (file.sha1.isEmpty()) return true;
    qint64 size = 0;
    QString sha1;
    if (!hashInstalledFile(path, &size, &sha1)) return false;
    return size == info.size() && sha1.compare(file.sha1, Qt::CaseInsensitive) == 0;
}

ResourceInstallController::HeadlessInstallResult headlessFailure(
    const QString &code, const QString &message, const QString &projectId = {},
    const QString &title = {}) {
    ResourceInstallController::HeadlessInstallResult result;
    result.errorCode = code;
    result.error = message;
    result.projectId = projectId;
    result.title = title;
    return result;
}

/// 这个实例现在有活动修复事务吗（#283 D2-2 的第三道闸）。
///
/// 事务一开，玩家在事务工作区里改文件、提交时把工作区搬回原实例；这中间往原实例里塞新
/// jar，提交时那份基线就不对了（d-plan §8）。问的是 `AgentRepairTransactionStore` 里
/// 那几份记录，`list()` 读不动时回 false —— 看不出来就当没有，这条闸只挡**确定**在修的。
bool headlessTransactionActive(const QString &instanceId) {
    if (instanceId.isEmpty()) return false;
    const AgentRepairTransactionStore store;
    return store.activeForInstance(instanceId, nullptr, nullptr);
}

/// 这个实例 `mods/` 里值得拿去反查的那些文件（`.jar` / `.jar.disabled`）。
QStringList headlessModCandidates(const QString &modsDir) {
    QStringList candidates;
    if (modsDir.isEmpty()) return candidates;
    const QFileInfoList entries =
        QDir(modsDir).entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (InstanceIconLookup::isLookupCandidate(entry.absoluteFilePath())) {
            candidates.append(entry.absoluteFilePath());
        }
    }
    return candidates;
}

/// `mods/` 里各 JAR 声明的 mod id / provides（本地声明兜底：网络反查失败时还能认出自己
/// 改过的或离线放进来的模组；只读顶层声明，不展开嵌套）。
QSet<QString> localProvidedModIds(const QString &modsDir) {
    QSet<QString> ids;
    const QStringList candidates = headlessModCandidates(modsDir);
    if (candidates.isEmpty()) return ids;
    QStringList jars;
    for (const QString &path : candidates) {
        const QString name = QFileInfo(path).fileName();
        if (name.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) ||
            name.endsWith(QStringLiteral(".jar.disabled"), Qt::CaseInsensitive)) {
            jars.append(path);
        }
    }
    if (jars.isEmpty()) return ids;
    QString problem;
    const QHash<QString, ZipUtil::ArchiveMetadata> metadata =
        ZipUtil::readMetadataBatch(jars, ModDeclarations::metadataEntries(), &problem);
    for (const QString &path : jars) {
        const ZipUtil::ArchiveMetadata record = metadata.value(path);
        if (!record.problem.isEmpty() || record.entries.isEmpty()) continue;
        ModDeclarations::Mod mod;
        ModDeclarations::parse(QFileInfo(path).fileName(), record.entries, record.entryProblems,
                               &mod);
        for (const QString &id : mod.providedIds) {
            const QString lowered = id.trimmed().toLower();
            if (!lowered.isEmpty()) ids.insert(lowered);
        }
        if (!mod.modId.isEmpty()) ids.insert(mod.modId.trimmed().toLower());
    }
    return ids;
}

/// 已装模组清单里这一个项目叫什么文件名（`<来源>-<项目号>` → 盘上那个 jar）。
///
/// 清单是 D1 解析前置时读的那一张：`MainWindow::installedModKeys()` → `InstanceIconController`
/// 的「这一条文件是哪个资源」表（键 `路径\n大小\n时间`，值 `Hit::iconCacheId()` =
/// `<来源>-<项目号>`）。那张表在预览这一步**通常是空的** —— 它只在本会话进过这个实例的文件页
/// 之后才有货，而智能体安装前不会去开那一页；于是这里读它的**盘上那一份**
/// （`InstanceIconLookup` 的 `<当前游戏目录>/versions/.wtfml/cache/instance-icons/<实例>.json`，同一张表、同一把钥匙，
/// 那边每次反查完就写回去）。`cacheOnly` 让那一趟只读这个 json：不算哈希、不发请求、不写盘。
///
/// 这里只回答"缓存里有没有"；缓存里没有时由 `startHeadlessInstalledLookup()` 起一趟
/// 后台反查再判（见那边的注释）。
QString installedModFileName(const QString &instanceId, const QString &installedKey,
                             const QString &modsDir) {
    if (instanceId.isEmpty() || installedKey.isEmpty() || modsDir.isEmpty()) return QString();
    const QStringList candidates = headlessModCandidates(modsDir);
    if (candidates.isEmpty()) return QString();
    InstanceIconLookup::Options options;
    options.cacheDir = AppPaths::instanceIconCacheDir();
    options.cacheKey = instanceId;
    options.cacheOnly = true;
    const InstanceIconLookup::Result result = InstanceIconLookup::lookup(candidates, options);
    // 这一问是**「这个项目装没装」**（键 `<来源>-<项目号>`），不是「这个文件是哪个资源」：
    // 两家都认出来的文件两条身份都算数。收成一条（只留 Modrinth）的话，从 CurseForge 装
    // 一个和 Modrinth 上另一个项目同文件的项目时这里就答「没装」—— 于是装上第二个 jar，
    // 游戏启动时报重复模组（#283 D2-2 挡的正是这个）。
    for (const InstanceIconLookup::Found &found : result.found) {
        if (found.hit.iconCacheId() == installedKey) return QFileInfo(found.path).fileName();
    }
    return QString();
}

/// `already_installed` 那一句（文案见 d-plan §2.5）：%1 资源名、%2 盘上那个文件的名字。
QString alreadyInstalledMessage(const QString &title, const QString &fileName) {
    return MainWindow::tr("「%1」已安装（%2），未重复安装。").arg(title, fileName);
}

}  // namespace

ResourceInstallController::~ResourceInstallController() {
    // 反查线程还在跑时不能让它回来碰一个已经析构的 `this`（线程那头捕获着 this，只为了
    // `invokeMethod` 回主线程）。等它们跑完再走 —— 同
    // `InstanceUpdateCheckController::~InstanceUpdateCheckController()` 那一句 `wait()`。
    // 排着的那些回主线程的调用跟着这个对象一起作废，不会再进来。
    const QList<QThread *> threads = m_installedLookups;
    for (QThread *thread : threads) {
        if (thread != nullptr) thread->wait();
    }
}

bool ResourceInstallController::writeHeadlessRecord(
    const HeadlessJob &job, const QList<HeadlessInstalledFile> &files, bool ok,
    const QString &error, QString *problem) {
    if (problem != nullptr) problem->clear();
    QDir().mkpath(AppPaths::resourceInstallRecordsDir());
    QJsonArray rows;
    for (const auto &file : files) {
        rows.append(QJsonObject{{QStringLiteral("path"), file.path},
                                {QStringLiteral("size"), static_cast<double>(file.size)},
                                {QStringLiteral("sha1"), file.sha1}});
    }
    QJsonObject record{
        {QStringLiteral("schema"), 1},
        {QStringLiteral("id"), job.installId},
        {QStringLiteral("createdAt"),
         QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {QStringLiteral("instanceId"), job.request.instanceId},
        {QStringLiteral("kind"), ResourceCatalog::kindKey(job.request.kind)},
        {QStringLiteral("source"), ResourceCatalog::sourceKey(job.request.source)},
        {QStringLiteral("projectId"), job.projectId},
        {QStringLiteral("versionId"), job.version.id},
        {QStringLiteral("versionNumber"), job.version.versionNumber},
        {QStringLiteral("title"), job.title},
        {QStringLiteral("ok"), ok},
        {QStringLiteral("files"), rows},
    };
    if (!error.isEmpty()) record.insert(QStringLiteral("error"), error);

    QSaveFile file(ResourceInstallController::installRecordPath(job.installId));
    if (!file.open(QIODevice::WriteOnly)) {
        if (problem != nullptr) *problem = file.errorString();
        return false;
    }
    file.write(QJsonDocument(record).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        if (problem != nullptr) *problem = file.errorString();
        return false;
    }
    return true;
}

ResourceInstallController::HeadlessJob *ResourceInstallController::headlessJob(quint64 id) {
    const auto it = m_headlessJobs.find(id);
    return it == m_headlessJobs.end() ? nullptr : &it.value();
}

QString ResourceInstallController::installRecordPath(const QString &installId) {
    if (!isInstallId(installId)) return QString();
    return QDir(AppPaths::resourceInstallRecordsDir())
        .filePath(installId + QStringLiteral(".json"));
}

bool ResourceInstallController::continueHeadlessInstall(const QJsonObject &intent,
                                                        QString *problem) {
    const auto fail = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return false;
    };
    if (intent.value(QStringLiteral("kind")).toString() != QLatin1String("resource-install"))
        return fail(MainWindow::tr("这不是无界面资源安装的续传记录。"));
    const QString installId = intent.value(QStringLiteral("installId")).toString();
    if (!isInstallId(installId)) return fail(MainWindow::tr("续传记录的安装 id 无效。"));
    const QString instanceId = intent.value(QStringLiteral("instance")).toString();
    if (!InstanceFiles::validatePathSegment(instanceId).isEmpty() ||
        !QDir(AppPaths::versionDir(instanceId)).exists())
        return fail(MainWindow::tr("续传记录指向的实例不存在。"));
    if (QDir::cleanPath(intent.value(QStringLiteral("root")).toString()) !=
        QDir::cleanPath(AppPaths::minecraftDir()))
        return fail(MainWindow::tr("游戏目录已切换，无法补写这次安装记录。"));
    ResourceCatalog::Kind kind;
    ResourceCatalog::Source source;
    if (!ResourceCatalog::kindFromCategoryKey(intent.value(QStringLiteral("resourceKind")).toString(),
                                               &kind) ||
        !ResourceCatalog::sourceFromKey(intent.value(QStringLiteral("source")).toString(), &source))
        return fail(MainWindow::tr("续传记录的资源类型无效。"));

    const QString instanceDir = AppPaths::versionDir(instanceId);
    QList<HeadlessInstalledFile> installed;
    const QJsonArray rows = intent.value(QStringLiteral("files")).toArray();
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        const QString relative = QDir::fromNativeSeparators(row.value(QStringLiteral("path")).toString());
        if (relative.isEmpty() || QDir::isAbsolutePath(relative)) return fail(MainWindow::tr("续传记录包含非法文件路径。"));
        const QString cleaned = QDir::cleanPath(relative);
        if (cleaned == QStringLiteral(".") || cleaned == QStringLiteral("..") ||
            cleaned.startsWith(QStringLiteral("../")) || cleaned.contains(QStringLiteral("/../")))
            return fail(MainWindow::tr("续传记录包含越界文件路径。"));
        const QStringList parts = cleaned.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        for (const QString &part : parts) {
            if (!InstanceFiles::validatePathSegment(part).isEmpty())
                return fail(MainWindow::tr("续传记录包含非法文件路径。"));
        }
        const QString path = QDir(instanceDir).filePath(cleaned);
        HeadlessInstalledFile file;
        file.path = path;
        if (!QFileInfo(path).isFile() || !hashInstalledFile(path, &file.size, &file.sha1))
            return fail(MainWindow::tr("续传完成的文件不存在或无法读取：%1").arg(cleaned));
        const QString expectedSha1 = row.value(QStringLiteral("sha1")).toString();
        const qint64 expectedSize = qint64(row.value(QStringLiteral("size")).toDouble(-1));
        if ((!expectedSha1.isEmpty() && file.sha1.compare(expectedSha1, Qt::CaseInsensitive) != 0) ||
            (expectedSize > 0 && file.size != expectedSize))
            return fail(MainWindow::tr("续传完成的文件与下载记录不一致：%1").arg(cleaned));
        installed.append(file);
    }
    if (installed.isEmpty()) return fail(MainWindow::tr("续传记录里没有需要登记的文件。"));

    HeadlessJob job;
    job.installId = installId;
    job.gameRoot = intent.value(QStringLiteral("root")).toString();
    job.projectId = intent.value(QStringLiteral("projectId")).toString();
    job.title = intent.value(QStringLiteral("title")).toString();
    job.request.instanceId = instanceId;
    job.request.kind = kind;
    job.request.source = source;
    job.request.projectId = job.projectId;
    job.request.title = job.title;
    job.version.id = intent.value(QStringLiteral("versionId")).toString();
    job.version.versionNumber = intent.value(QStringLiteral("versionNumber")).toString();
    QString recordProblem;
    if (!writeHeadlessRecord(job, installed, true, {}, &recordProblem))
        return fail(recordProblem.isEmpty() ? MainWindow::tr("无法补写安装记录。") : recordProblem);

    const QString sessionId = intent.value(QStringLiteral("ownerSessionId")).toString();
    if (!sessionId.isEmpty()) {
        QStringList added;
        QHash<QString, QString> addedHashes;
        for (const HeadlessInstalledFile &file : installed) {
            const QString relative = QDir::fromNativeSeparators(QDir(instanceDir).relativeFilePath(file.path));
            added.append(relative);
            addedHashes.insert(relative, file.sha1);
        }
        QString backupProblem;
        if (!AgentBackups::writeResourceInstall(
                instanceId, sessionId, intent.value(QStringLiteral("ownerSessionTitle")).toString(),
                job.title, added, addedHashes, nullptr, &backupProblem))
            return fail(MainWindow::tr("已补写安装记录，但撤销备份失败：%1")
                            .arg(backupProblem.isEmpty() ? MainWindow::tr("未知错误") : backupProblem));
    }
    return true;
}

bool ResourceInstallController::installHeadless(HeadlessInstallRequest request,
                                                HeadlessCompletion done, QString *problem) {
    if (!done) {
        if (problem != nullptr) {
            problem->clear();
            *problem = MainWindow::tr("缺少安装结果回调。");
        }
        return false;
    }
    // 两段串起来跑（#283 D2-2）：前半段与 `previewHeadless()` 是**同一条** `beginHeadless()`
    // —— 两段各解析一遍的话，卡片上列的和真要下的迟早不是同一份。拿到 plan 之后不交给
    // 调用方，直接照它排队下载，对外行为与 D1 一致。
    auto finished = std::make_shared<HeadlessCompletion>(std::move(done));
    return previewHeadless(
        std::move(request),
        [this, finished](const HeadlessInstallResult &preview) {
            if (!preview.plan.has_value()) {
                (*finished)(preview);
                return;
            }
            QString why;
            if (!installHeadlessPlanned(*preview.plan, *finished, &why)) {
                (*finished)(headlessFailure(QStringLiteral("queue_rejected"), why));
            }
        },
        problem);
}

bool ResourceInstallController::previewHeadless(HeadlessInstallRequest request,
                                                HeadlessCompletion done, QString *problem) {
    return beginHeadless(std::move(request), true, std::move(done), problem);
}

bool ResourceInstallController::beginHeadless(HeadlessInstallRequest request, bool previewOnly,
                                              HeadlessCompletion done, QString *problem) {
    if (problem != nullptr) problem->clear();
    const auto reject = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return false;
    };
    if (!done) {
        return reject(MainWindow::tr("缺少安装结果回调。"));
    }
    request.instanceId = request.instanceId.trimmed();
    request.projectId = request.projectId.trimmed();
    request.query = request.query.trimmed();
    request.versionId = request.versionId.trimmed();
    request.title = request.title.trimmed();
    if (request.instanceId.isEmpty()) {
        return reject(MainWindow::tr("未指定目标实例。"));
    }
    if (request.kind == ResourceCatalog::Kind::Modpack ||
        ResourceCatalog::folderForKind(request.kind).isEmpty()) {
        return reject(MainWindow::tr("整合包请通过整合包安装。"));
    }
    if (request.projectId.isEmpty() && request.query.isEmpty()) {
        return reject(MainWindow::tr("请提供项目号或搜索词。"));
    }
    // 调用方是智能体工具，实例 id 是**外部输入**：`AppPaths::versionDir()` 直接拼字符串，
    // `..\..\某目录` 只要存在就能通过，文件会写到游戏目录外。先按路径段判据挡一道。
    const QString instanceProblem = InstanceFiles::validatePathSegment(request.instanceId);
    if (!instanceProblem.isEmpty() ||
        !QDir(AppPaths::versionDir(request.instanceId)).exists()) {
        return reject(MainWindow::tr("当前游戏目录中没有实例「%1」。").arg(request.instanceId));
    }
    if (m_owner.m_resourceStore == nullptr || m_owner.m_versionManager == nullptr ||
        m_owner.m_downloadQueue == nullptr) {
        return reject(MainWindow::tr("资源安装组件未就绪。"));
    }
    // 两道闸（#283 D2-2，d-plan §2.5）：实例正被别的操作占着、或者有活动修复事务。
    // 两件都是"现在别装"，交回带 `errorCode` 的结果而不是"启动失败" —— 调用方要按代码说话。
    // 真正开始下载时还要再查一次（`startHeadlessQueuedDownload()`，§8 那一处）。
    if (m_owner.installingVersionIds().contains(request.instanceId)) {
        done(headlessFailure(QStringLiteral("instance_busy"),
                             MainWindow::tr("实例正在安装或被其他操作占用，请稍后再试。")));
        return true;
    }
    if (headlessTransactionActive(request.instanceId)) {
        done(headlessFailure(
            QStringLiteral("transaction_active"),
            MainWindow::tr("此实例正在修复，安装请在修复结束后进行；修复中补装模组请用 "
                           "mods.installFix。")));
        return true;
    }
    HeadlessJob job;
    job.id = m_nextHeadlessId++;
    job.request = request;
    job.done = std::move(done);
    job.previewOnly = previewOnly;
    job.consumer = QStringLiteral("headless-") + QString::number(job.id);
    job.projectId = request.projectId;
    job.title = request.title;
    job.gameRoot = AppPaths::minecraftDir();
    job.dependencyTarget = m_owner.dependencyTargetFor(request.instanceId, request.source);
    job.dependencyTarget.requestConsumer = job.consumer;
    job.gameVersion = job.dependencyTarget.gameVersion;
    // 资源包 / 光影 / 数据包那一版的 `loaders` 写的是 `minecraft` / `iris` / `datapack`，
    // 和实例的模组加载器不是一套；拿实例加载器去筛只会一条都不剩。
    job.loader = ModDependencies::kindUsesLoader(request.kind) ? job.dependencyTarget.loader
                                                               : QString();
    const quint64 id = job.id;
    if (job.projectId.isEmpty()) {
        job.stage = HeadlessJob::Stage::Search;
        job.searchKey = ResourceCatalog::searchRequestKey(request.kind, request.source) +
                        QLatin1Char('|') + job.consumer;
        const QString query = job.request.query;
        const QString gameVersion = job.gameVersion;
        const QString loader = job.loader;
        const ResourceCatalog::Kind kind = job.request.kind;
        const ResourceCatalog::Source source = job.request.source;
        const QString searchKey = job.searchKey;
        m_headlessJobs.insert(id, std::move(job));
        m_owner.m_resourceStore->search(searchKey, kind, source, query, gameVersion, loader);
        return true;
    }
    m_headlessJobs.insert(id, std::move(job));
    requestHeadlessVersions(id);
    return true;
}

bool ResourceInstallController::installHeadlessPlanned(const HeadlessInstallPlan &plan,
                                                       HeadlessCompletion done, QString *problem) {
    if (problem != nullptr) problem->clear();
    const auto reject = [problem](const QString &why) {
        if (problem != nullptr) *problem = why;
        return false;
    };
    if (!done) {
        return reject(MainWindow::tr("缺少安装结果回调。"));
    }
    if (plan.request.instanceId.isEmpty()) {
        return reject(MainWindow::tr("未指定目标实例。"));
    }
    if (plan.version.id.isEmpty()) {
        return reject(MainWindow::tr("安装计划里没有版本。"));
    }
    if (!QDir(AppPaths::versionDir(plan.request.instanceId)).exists()) {
        return reject(
            MainWindow::tr("当前游戏目录中没有实例「%1」。").arg(plan.request.instanceId));
    }
    if (m_owner.m_versionManager == nullptr || m_owner.m_downloadQueue == nullptr) {
        return reject(MainWindow::tr("资源安装组件未就绪。"));
    }
    // 不再搜、不再挑版本、不再问前置：这一单只是把 plan 里那一份排进下载队列。
    HeadlessJob job;
    job.id = m_nextHeadlessId++;
    job.request = plan.request;
    job.done = std::move(done);
    job.previewOnly = false;
    job.consumer = QStringLiteral("headless-") + QString::number(job.id);
    job.projectId = plan.request.projectId;
    job.title = plan.request.title;
    job.gameRoot = AppPaths::minecraftDir();
    job.dependencyTarget = m_owner.dependencyTargetFor(plan.request.instanceId, plan.request.source);
    job.dependencyTarget.requestConsumer = job.consumer;
    job.gameVersion = job.dependencyTarget.gameVersion;
    job.loader = ModDependencies::kindUsesLoader(plan.request.kind) ? job.dependencyTarget.loader
                                                                    : QString();
    job.version = plan.version;
    const quint64 id = job.id;
    m_headlessJobs.insert(id, std::move(job));
    startHeadlessDownload(id, plan.dependencies);
    return true;
}

void ResourceInstallController::onHeadlessSearchFinished(
    const QString &requestKey, const ResourceCatalog::SearchResult &result) {
    for (auto it = m_headlessJobs.begin(); it != m_headlessJobs.end(); ++it) {
        if (it->stage != HeadlessJob::Stage::Search || it->searchKey != requestKey) continue;
        const quint64 id = it->id;
        if (!result.ok || !result.problem.isEmpty()) {
            concludeHeadless(
                id, headlessFailure(QStringLiteral("network_error"),
                                    result.problem.isEmpty()
                                        ? MainWindow::tr("资源搜索失败。")
                                        : result.problem));
            return;
        }
        if (result.hits.isEmpty()) {
            concludeHeadless(id,
                             headlessFailure(QStringLiteral("search_no_result"),
                                             MainWindow::tr("未找到「%1」。")
                                                 .arg(it->request.query)));
            return;
        }
        const ResourceCatalog::Hit hit = result.hits.first();
        if (it->title.isEmpty()) it->title = hit.title;
        it->projectId = hit.projectId;
        requestHeadlessVersions(id);
        return;
    }
}

void ResourceInstallController::requestHeadlessVersions(quint64 id) {
    auto *job = headlessJob(id);
    if (job == nullptr) return;
    job->stage = HeadlessJob::Stage::Versions;
    job->mainKey = ModDependencies::versionsKeyFor(
        job->consumer, job->projectId, job->gameVersion, job->loader, job->request.source);
    m_owner.m_resourceStore->fetchVersions(job->mainKey, job->projectId, job->request.source,
                                           job->gameVersion, job->loader);
}

void ResourceInstallController::startHeadlessDependencyCheck(quint64 id) {
    auto *job = headlessJob(id);
    if (job == nullptr) return;
    const bool checksDependencies =
        job->request.installDependencies &&
        (job->request.kind == ResourceCatalog::Kind::Mod ||
         job->request.kind == ResourceCatalog::Kind::Shader);
    // 光影的豁免和界面那一趟同一条：OptiFine / 已经装了 iris 的实例再去装一份用不上的前置。
    if (!checksDependencies ||
        (job->request.kind == ResourceCatalog::Kind::Shader &&
         m_owner.instanceShaderUsable(job->request.instanceId))) {
        startHeadlessDownload(id, {});
        return;
    }
    // 只有 version_id、没有 project_id 的必装前置：界面会列成「未能确认已安装版本，暂不下载」，
    // 无界面不能静默绕过。整次失败，把这几条写进 unresolved。
    QStringList unidentified;
    QSet<QString> unidentifiedVersions;
    for (const ResourceCatalog::Dependency &dependency : job->version.dependencies) {
        if (!dependency.required() || !dependency.projectId.isEmpty()) continue;
        if (unidentifiedVersions.contains(dependency.versionId)) continue;
        unidentifiedVersions.insert(dependency.versionId);
        unidentified.append(
            MainWindow::tr("%1：未能确认已安装版本，暂不下载。")
                .arg(dependency.versionId.isEmpty() ? MainWindow::tr("未提供项目号")
                                                    : dependency.versionId));
    }
    if (!unidentified.isEmpty()) {
        HeadlessInstallResult failure =
            headlessFailure(QStringLiteral("dependency_unresolved"),
                            unidentified.join(QLatin1Char('\n')));
        failure.unresolved = unidentified;
        concludeHeadless(id, failure);
        return;
    }
    bool installedKnown = false;
    QSet<QString> installed =
        m_owner.installedModKeys(job->request.instanceId, &installedKnown);
    // 无界面安装不该依赖玩家先打开过实例文件页：没认过就先按需反查一次 mods/。
    if (!installedKnown && !job->dependencyRecognitionAttempted) {
        job->dependencyRecognitionAttempted = true;
        if (m_owner.m_instanceIconController != nullptr) {
            QPointer<ResourceInstallController> guard(this);
            const QString instanceId = job->request.instanceId;
            m_owner.m_instanceIconController->recognizeInstanceHeadless(
                instanceId, [guard, id](bool, const QString &) {
                    if (!guard) return;
                    if (guard->headlessJob(id) == nullptr) return;
                    guard->startHeadlessDependencyCheck(id);
                });
            return;
        }
    }
    const QList<ResourceCatalog::Dependency> requiredDependencies =
        ModDependencies::requiredDependenciesOf(job->version, job->dependencyTarget.loader);
    if (!installedKnown) {
        // 反查失败/超时：先按本地 JAR 声明（mod id / provides）对能确认的前置；仍然认不出的
        // 项才报 dependency_unverified，并给出只装本体或去文件页核对的降级路径。
        if (requiredDependencies.isEmpty()) {
            startHeadlessDownload(id, {});
            return;
        }
        const QString modsDir =
            m_owner.instanceFileDirs(job->request.instanceId).value(QStringLiteral("mod"));
        const QSet<QString> localIds = localProvidedModIds(modsDir);
        QStringList unresolved;
        for (const ResourceCatalog::Dependency &dependency : requiredDependencies) {
            const QString key = job->dependencyTarget.installedKey(dependency.projectId);
            if (installed.contains(key)) continue;
            if (localIds.contains(dependency.projectId.trimmed().toLower())) {
                installed.insert(key);
                continue;
            }
            if (!unresolved.contains(dependency.projectId)) {
                unresolved.append(dependency.projectId);
            }
        }
        if (!unresolved.isEmpty()) {
            HeadlessInstallResult failure = headlessFailure(
                QStringLiteral("dependency_unverified"),
                MainWindow::tr("无法确认实例中已安装的模组是否包含前置：%1。")
                    .arg(unresolved.join(MainWindow::tr("、"))));
            failure.unverified = unresolved;
            failure.suggestion = MainWindow::tr("可用 installDependencies=false 只装本体，或先在实例文件页核对已安装模组。");
            concludeHeadless(id, failure);
            return;
        }
    }
    job->missing =
        ModDependencies::missingRequiredDependencies(job->version, installed, job->dependencyTarget);
    if (job->missing.isEmpty()) {
        startHeadlessDownload(id, {});
        return;
    }
    job->stage = HeadlessJob::Stage::Dependencies;
    job->answers.clear();
    job->pendingDependencyKeys.clear();
    QList<ModDependencies::Lookup> lookups;
    for (const ModDependencies::Lookup &lookup : job->missing) {
        if (job->pendingDependencyKeys.contains(lookup.requestKey)) continue;
        job->pendingDependencyKeys.insert(lookup.requestKey);
        lookups.append(lookup);
    }
    const auto source = job->request.source;
    const auto gameVersion = job->dependencyTarget.gameVersion;
    const auto loader = job->dependencyTarget.loader;
    for (const ModDependencies::Lookup &lookup : lookups) {
        m_owner.m_resourceStore->fetchVersions(lookup.requestKey, lookup.dependency.projectId, source,
                                               gameVersion, loader);
    }
    // 名字：界面那一趟（`startDependencyCheck()`）是先问名字再问版本，卡上的「前置」行
    // 才有名字。无界面也问一次 —— 不问的话玩家批准前只看得到项目号。
    // 会话缓存里已经有名字的那几个不再问（名字不会变）。
    QStringList unnamed;
    for (const ModDependencies::Lookup &lookup : job->missing) {
        const QString projectId = lookup.dependency.projectId;
        if (!lookup.universalOnly && m_owner.m_projectTitles.contains(m_owner.projectTitleKey(source, projectId))) continue;
        if (!unnamed.contains(projectId)) unnamed.append(projectId);
    }
    if (unnamed.isEmpty()) return;
    // 消费方名字和界面的 `dependency`、详情页的 `detail` 分开（`fetchProjects()` 按钥匙去重，
    // 撞上先发的那一发就永远等不到回信，见 `startDependencyCheck()` 那段注释），再带上单号：
    // 两单同时在跑、缺的又是同一批前置时，各等各的回信。
    job->titleRequestKey = ModDependencies::projectsKeyFor(
        QStringLiteral("agent-dependency-") + QString::number(job->id), unnamed, source);
    m_owner.m_resourceStore->fetchProjects(job->titleRequestKey, unnamed, source);
}

void ResourceInstallController::startHeadlessInstalledLookup(quint64 id, const QString &modsDir) {
    Q_UNUSED(modsDir);
    auto *job = headlessJob(id);
    if (job == nullptr) return;
    // 反查期间把阶段移出 `Versions`：同一把钥匙再来一发版本列表（重复回信）时不能把这一单
    // 当成"还没挑版本"再走一遍，否则会再起一条线程。
    job->stage = HeadlessJob::Stage::Dependencies;
    // 这一趟同时就是依赖检查前对 mods/ 的那一次反查：回来没有已装文件时直接进依赖检查，
    // 失败也按本地声明兜底，不再起第二趟。
    job->dependencyRecognitionAttempted = true;
    if (m_owner.m_instanceIconController == nullptr) {
        finishHeadlessInstalledLookup(id, QString());
        return;
    }
    QPointer<ResourceInstallController> guard(this);
    const QString instanceId = job->request.instanceId;
    const QString installedKey = job->dependencyTarget.installedKey(job->projectId);
    m_owner.m_instanceIconController->recognizeInstanceHeadless(
        instanceId, [guard, id, instanceId, installedKey](bool, const QString &) {
            if (!guard) return;
            auto *current = guard->headlessJob(id);
            if (current == nullptr) return;
            const QString modsDir =
                guard->m_owner.instanceFileDirs(instanceId).value(QStringLiteral("mod"));
            const QString installedFile =
                installedModFileName(instanceId, installedKey, modsDir);
            guard->finishHeadlessInstalledLookup(id, installedFile);
        });
}

void ResourceInstallController::finishHeadlessInstalledLookup(quint64 id,
                                                              const QString &installedFile) {
    auto *job = headlessJob(id);
    if (job == nullptr) return;
    if (installedFile.isEmpty()) {
        // 两种都往下走：① 反查跑完了、这个项目不在里面（真的没装）；② 反查根本没跑完
        // （断网 / 接口报错）。
        // shortcut: 只在反查失败时不拦 —— 认不出来就不猜，照旧往下走（宁可不拦也不误拦）。
        // 这一档的代价是可能装上第二个版本，已知、可接受。
        startHeadlessDependencyCheck(id);
        return;
    }
    HeadlessInstallResult failure = headlessFailure(
        QStringLiteral("already_installed"), alreadyInstalledMessage(job->title, installedFile),
        job->projectId, job->title);
    failure.installedFile = installedFile;
    concludeHeadless(id, failure);
}

bool ResourceInstallController::onHeadlessVersionsFinished(
    const QString &requestKey, const QList<ResourceCatalog::VersionEntry> &versions,
    const QString &problem, int httpStatus) {
    for (auto it = m_headlessJobs.begin(); it != m_headlessJobs.end(); ++it) {
        auto &job = it.value();
        if (job.stage == HeadlessJob::Stage::Versions && job.mainKey == requestKey) {
            const quint64 id = job.id;
            if (!problem.isEmpty()) {
                const bool missingProject = httpStatus == 404;
                concludeHeadless(id, headlessFailure(
                    missingProject ? QStringLiteral("invalid_arguments") : QStringLiteral("network_error"),
                    missingProject ? MainWindow::tr("找不到该项目，请核对资源平台和项目 ID。") : problem));
                return true;
            }
            ModDependencies::Target mainTarget = job.dependencyTarget;
            if (!ModDependencies::kindUsesLoader(job.request.kind)) mainTarget.loader.clear();
            const auto compatible = ModDependencies::compatibleVersions(versions, mainTarget);
            ResourceCatalog::VersionEntry picked;
            QString why;
            if (!ModDependencies::pickVersion(compatible, job.request.versionId, &picked, &why)) {
                concludeHeadless(id, headlessFailure(QStringLiteral("no_compatible_version"), why));
                return true;
            }
            job.version = picked;
            if (job.title.isEmpty()) {
                job.title = picked.name.isEmpty() ? job.projectId : picked.name;
            }
            // 同项目已装（#283 D2-2，只对模组）：同一个项目两个 jar 会让游戏启动时报重复模组，
            // 所以这一版不再装一遍。判据和 D1 解析前置读的是**同一张表**（`installedModKeys()`
            // 认的那张「这一条文件是哪个资源」），键是 `<来源>-<项目号>`。
            // ① 先问盘上那份身份缓存（一个哈希都不算）；② 缓存里没有这个项目就现场反查一次
            // （后台线程，见 `startHeadlessInstalledLookup()`）—— 玩家从没打开过这个实例的
            // 模组页时缓存是空的，而那正是这道闸最该挡住的时候。
            // 这一道排在问前置之前：已经不装了，没有必要再为它去问一趟网络。
            if (job.request.kind == ResourceCatalog::Kind::Mod) {
                const QString modsDir = m_owner.instanceFileDirs(job.request.instanceId)
                                            .value(QStringLiteral("mod"));
                const QString installedFile = installedModFileName(
                    job.request.instanceId, job.dependencyTarget.installedKey(job.projectId),
                    modsDir);
                if (!installedFile.isEmpty()) {
                    HeadlessInstallResult failure =
                        headlessFailure(QStringLiteral("already_installed"),
                                        alreadyInstalledMessage(job.title, installedFile),
                                        job.projectId, job.title);
                    failure.installedFile = installedFile;
                    concludeHeadless(id, failure);
                    return true;
                }
                startHeadlessInstalledLookup(id, modsDir);
                return true;
            }
            startHeadlessDependencyCheck(id);
            return true;
        }
        if (job.stage == HeadlessJob::Stage::Dependencies &&
            job.pendingDependencyKeys.contains(requestKey)) {
            const quint64 id = job.id;
            job.pendingDependencyKeys.remove(requestKey);
            // 失败时不往 answers 里放空表：`buildPlan` 把"没问到"和"它没有版本"分开说。
            if (problem.isEmpty()) {
                job.answers.insert(
                    requestKey,
                    ModDependencies::compatibleVersions(versions, job.dependencyTarget));
            }
            if (!job.pendingDependencyKeys.isEmpty()) return true;
            maybeStartHeadlessDependencyPlan(id);
            return true;
        }
    }
    return false;
}

bool ResourceInstallController::onHeadlessProjectsFinished(
    const QString &requestKey, const QList<ResourceCatalog::Hit> &hits, const QString &problem) {
    for (auto it = m_headlessJobs.begin(); it != m_headlessJobs.end(); ++it) {
        auto &job = it.value();
        if (job.titleRequestKey.isEmpty() || job.titleRequestKey != requestKey) continue;
        const quint64 id = job.id;
        job.titleRequestKey.clear();
        // 名字取不到**不算失败**：卡上那一条退成项目号显示（见 `ModDependencies::buildPlan()`
        // 那段），而"要不要一起装"不靠名字决定。所以这里只记一句日志，不挡安装。
        if (!problem.isEmpty()) {
            m_owner.appendLog(MainWindow::tr("未获取到前置模组的名称：%1").arg(problem));
        }
        // 名字进**会话级**那个缓存（详情页和界面那一趟读的是同一份）。
        m_owner.rememberProjectTitles(hits, job.request.source);
        filterDependencies(job.dependencyTarget, job.missing, hits);
        maybeStartHeadlessDependencyPlan(id);
        return true;
    }
    return false;
}

void ResourceInstallController::maybeStartHeadlessDependencyPlan(quint64 id) {
    auto *job = headlessJob(id);
    if (job == nullptr) return;
    // 版本和名字**都**回来了才往下走 —— 两边的回信谁先到都有可能，各自的接信处都调这里。
    if (!job->pendingDependencyKeys.isEmpty() || !job->titleRequestKey.isEmpty()) return;
    // 名字从会话缓存里查（和界面那一趟读的是同一份）。缺的那几条**退成项目号**：列出来
    // 总比"有 2 个前置没找到"强（见 `ModDependencies::buildPlan()` 那段）。
    QHash<QString, QString> titles;
    for (const ModDependencies::Lookup &lookup : job->missing) {
        const QString name = m_owner.m_projectTitles.value(
            m_owner.projectTitleKey(job->request.source, lookup.dependency.projectId));
        if (!name.isEmpty()) titles.insert(lookup.dependency.projectId, name);
    }
    const ModDependencies::Plan plan =
        ModDependencies::buildPlan(job->missing, job->answers, titles);
    if (!plan.unresolved.isEmpty() || plan.downloads.size() != job->missing.size()) {
        HeadlessInstallResult failure = headlessFailure(QStringLiteral("dependency_unresolved"),
                                                        plan.unresolved.join(QLatin1Char('\n')));
        failure.unresolved = plan.unresolved;
        if (failure.error.isEmpty()) {
            failure.error = MainWindow::tr("部分必装前置未能解析出可下载的版本。");
        }
        concludeHeadless(id, failure);
        return;
    }
    startHeadlessDownload(id, plan.downloads);
}

bool ResourceInstallController::buildHeadlessFiles(
    const HeadlessJob &job, const QList<ModDependencies::Resolved> &extras,
    QList<VersionManager::ResourceFile> *files, QString *problem) const {
    files->clear();
    const ResourceCatalog::FileEntry *mainFile = job.version.primaryFile();
    if (mainFile == nullptr || mainFile->url.isEmpty()) {
        *problem = mainFile == nullptr
                       ? MainWindow::tr("此版本无可下载的文件。")
                       : (mainFile->unavailableNote.isEmpty()
                              ? MainWindow::tr("此版本无可下载的文件。")
                              : mainFile->unavailableNote);
        return false;
    }
    const QString instanceDir = AppPaths::versionDir(job.request.instanceId);
    const QString dependencyDir =
        extras.isEmpty() ? QString() : QDir(instanceDir).filePath(QStringLiteral("mods"));

    QSet<QString> seenPaths;
    const auto append = [&](const QString &dir, const QString &url, const QString &filename,
                            const QString &sha1, qint64 size) {
        const QString fileNameProblem = InstanceFiles::validateFileName(filename);
        if (!fileNameProblem.isEmpty()) {
            *problem = MainWindow::tr("版本文件名无效，已取消下载（%1）：%2")
                           .arg(filename, fileNameProblem);
            return false;
        }
        const QString path = QDir(dir).filePath(filename);
        const QString key = foldedPath(path);
        if (seenPaths.contains(key)) return true;
        seenPaths.insert(key);
        VersionManager::ResourceFile file;
        file.url = url;
        file.filename = filename;
        file.sha1 = sha1;
        file.size = size;
        if (!dir.isEmpty() && dir != job.targetDir) file.dir = dir;
        files->append(file);
        return true;
    };

    if (!append(job.targetDir, mainFile->url, mainFile->filename, mainFile->sha1,
                mainFile->size)) {
        return false;
    }
    for (const ModDependencies::Resolved &extra : extras) {
        if (extra.file.url.isEmpty() || extra.file.filename.isEmpty()) continue;
        if (!append(dependencyDir.isEmpty() ? job.targetDir : dependencyDir, extra.file.url,
                    extra.file.filename, extra.file.sha1, extra.file.size)) {
            return false;
        }
    }
    if (files->isEmpty()) {
        *problem = MainWindow::tr("此版本无可下载的文件。");
        return false;
    }
    return true;
}

ResourceInstallController::HeadlessInstallResult ResourceInstallController::headlessPlanResult(
    const HeadlessJob &job, const QList<ModDependencies::Resolved> &extras) const {
    HeadlessInstallPlan plan;
    plan.request = job.request;
    plan.request.projectId = job.projectId;
    if (plan.request.title.isEmpty()) plan.request.title = job.title;
    plan.version = job.version;
    plan.dependencies = extras;
    const ResourceCatalog::FileEntry *mainFile = job.version.primaryFile();
    if (mainFile != nullptr) {
        plan.mainFile.filename = mainFile->filename;
        plan.mainFile.path = QDir(job.targetDir).filePath(mainFile->filename);
        plan.mainFile.size = mainFile->size;
    }
    const QString modsDir =
        QDir(AppPaths::versionDir(job.request.instanceId)).filePath(QStringLiteral("mods"));
    for (const ModDependencies::Resolved &extra : extras) {
        HeadlessPlanFile row;
        row.title = extra.title;
        row.versionNumber = extra.version.versionNumber;
        row.filename = extra.file.filename;
        row.path = QDir(modsDir).filePath(extra.file.filename);
        row.size = extra.file.size;
        plan.dependencyFiles.append(row);
    }
    // 预计跳过的同名文件：只看盘上现在有没有，一个字节都不写（真正的跳过在开始下载时定稿）。
    for (const VersionManager::ResourceFile &file : job.files) {
        const QString dir = file.dir.isEmpty() ? job.targetDir : file.dir;
        const QString path = QDir(dir).filePath(file.filename);
        if (pathOccupied(path)) {
            plan.skippedFiles.append(path);
            continue;
        }
        if (file.size > 0) plan.totalSize += file.size;
    }

    HeadlessInstallResult result;
    result.projectId = job.projectId;
    result.versionId = job.version.id;
    result.versionNumber = job.version.versionNumber;
    result.title = job.title;
    result.skippedFiles = plan.skippedFiles;
    // 资源包 / 光影 / 数据包：同名文件都在、这一趟一个新增的都没有 ⇒ 就是装过了（d-plan §2.5）。
    // 模组不走这一条：它按项目号判（上面 `onHeadlessVersionsFinished()` 那一段），
    // 和文件叫什么名字无关。
    if (job.request.kind != ResourceCatalog::Kind::Mod && !job.files.isEmpty() &&
        plan.skippedFiles.size() == job.files.size()) {
        const QString fileName = QFileInfo(plan.skippedFiles.first()).fileName();
        result.errorCode = QStringLiteral("already_installed");
        result.error = alreadyInstalledMessage(job.title, fileName);
        result.installedFile = fileName;
        return result;
    }
    result.ok = true;
    result.plan = plan;
    return result;
}

void ResourceInstallController::startHeadlessDownload(
    quint64 id, const QList<ModDependencies::Resolved> &extras) {
    auto *job = headlessJob(id);
    if (job == nullptr) return;

    const QString instanceDir = AppPaths::versionDir(job->request.instanceId);
    job->targetDir = QDir(instanceDir).filePath(ResourceCatalog::folderForKind(job->request.kind));

    QList<VersionManager::ResourceFile> files;
    QString problem;
    if (!buildHeadlessFiles(*job, extras, &files, &problem)) {
        concludeHeadless(id, headlessFailure(QStringLiteral("invalid_file"), problem));
        return;
    }

    QString label = QStringLiteral("%1 %2").arg(job->title.isEmpty() ? job->projectId : job->title,
                                                job->version.versionNumber);
    if (!extras.isEmpty()) {
        label += MainWindow::tr("（含 %1 个前置）").arg(extras.size());
    }
    job->files = files;
    job->label = label;
    // 预览到这儿就结束：交回 plan，不排队、不写盘（#283 D2-2 的第一段）。
    if (job->previewOnly) {
        concludeHeadless(id, headlessPlanResult(*job, extras));
        return;
    }
    // 状态在 `startHeadlessQueuedDownload()` 真正轮到这一单时才切到 Downloading，
    // 入队期间被同 label 的其它终态信号撞上时不能误认领。
    job->stage = HeadlessJob::Stage::Queued;

    DownloadQueueController::Job queued;
    queued.kind = Tasks::TaskKind::Download;
    queued.title = label;
    queued.target = job->request.instanceId;
    queued.reservedLabel = label;
    const QPointer<ResourceInstallController> guard(this);
    queued.start = [guard, id](Tasks::TaskId task) {
        if (guard) guard->startHeadlessQueuedDownload(id, task);
    };
    queued.dropped = [guard, id] {
        if (!guard) return;
        auto *pending = guard->headlessJob(id);
        if (pending == nullptr) return;
        HeadlessInstallResult result;
        result.cancelled = true;
        result.errorCode = QStringLiteral("cancelled");
        result.error = MainWindow::tr("安装已取消。");
        guard->concludeHeadless(id, result);
    };
    QString queueProblem;
    const Tasks::TaskId task =
        m_owner.m_downloadQueue->enqueue(std::move(queued), &queueProblem, nullptr);
    if (task == Tasks::invalidTaskId()) {
        concludeHeadless(id, headlessFailure(
                                QStringLiteral("queue_rejected"),
                                queueProblem.isEmpty() ? MainWindow::tr("无法加入任务队列。")
                                                       : queueProblem));
        return;
    }
    auto *started = headlessJob(id);
    if (started != nullptr) started->task = task;
}

void ResourceInstallController::startHeadlessQueuedDownload(quint64 id, Tasks::TaskId task) {
    auto *job = headlessJob(id);
    if (job == nullptr) {
        m_owner.finishTask(task, false, MainWindow::tr("安装已取消。"));
        return;
    }
    job->task = task;
    QString problem;
    QString code = QStringLiteral("instance_unavailable");
    if (!QDir(AppPaths::versionDir(job->request.instanceId)).exists()) {
        problem = MainWindow::tr("目标实例已移除，未开始下载。");
    } else if (QDir(AppPaths::minecraftDir()) != QDir(job->gameRoot)) {
        problem = MainWindow::tr("游戏目录已切换，未开始下载。");
    } else if (m_owner.installingVersionIds().contains(job->request.instanceId)) {
        // 排队到真开下载之间，实例可能被别的操作占了（安装 / 复制 / 还原）。这一段
        // 一个文件都还没写，拒绝就是干净的。
        code = QStringLiteral("instance_busy");
        problem = MainWindow::tr("实例正在安装或被其他操作占用，请稍后再试。");
    } else if (headlessTransactionActive(job->request.instanceId)) {
        // d-plan §8：批准之后、落盘之前玩家开了修复事务 —— 这是那一处的唯一防线。新文件
        // 落进原实例而不在事务基线里，提交时要么被当成"事务外改动"报冲突、要么被覆盖。
        // 这一段必须排在 `mkpath()` 之前：拒绝之后盘上不能留下任何新东西。
        code = QStringLiteral("transaction_active");
        problem = MainWindow::tr("此实例已开始修复，安装未进行。");
    }
    if (!problem.isEmpty()) {
        m_owner.finishTask(task, false, problem);
        concludeHeadless(id, headlessFailure(code, problem));
        return;
    }
    QDir().mkpath(job->targetDir);
    if (!job->prepared) {
        job->prepared = true;
        job->installId = newInstallId();
        job->newFilePaths.clear();
        job->skippedFiles.clear();
        job->occupiedAtYield.clear();
        QList<VersionManager::ResourceFile> download;
        for (const VersionManager::ResourceFile &file : job->files) {
            const QString dir = file.dir.isEmpty() ? job->targetDir : file.dir;
            const QString path = QDir(dir).filePath(file.filename);
            if (pathOccupied(path)) {
                job->skippedFiles.append(path);
                continue;
            }
            job->newFilePaths.append(path);
            download.append(file);
        }
        job->files = download;
        job->continuationFiles = QJsonArray{};
        const QString instanceDir = AppPaths::versionDir(job->request.instanceId);
        for (const VersionManager::ResourceFile &file : download) {
            const QString dir = file.dir.isEmpty() ? job->targetDir : file.dir;
            const QString path = QDir(dir).filePath(file.filename);
            job->continuationFiles.append(QJsonObject{
                {QStringLiteral("path"), QDir::fromNativeSeparators(QDir(instanceDir).relativeFilePath(path))},
                {QStringLiteral("sha1"), file.sha1},
                {QStringLiteral("size"), static_cast<double>(file.size)}});
        }
    } else {
        // 续跑：按让位时记录的盘面快照 `occupiedAtYield` 区分归属。
        // 让位时还不在、续跑时已被占用的路径，是让位期间别的单子装的或用户放进去的，
        // 从 `newFilePaths` 移到 `skippedFiles`，不下、不删、不进本单记录；
        // 让位时就已落盘的才算本单文件，校验通过就跳过，被改过或半截的删掉重下。
        QList<VersionManager::ResourceFile> remaining;
        for (const VersionManager::ResourceFile &file : job->files) {
            const QString dir = file.dir.isEmpty() ? job->targetDir : file.dir;
            const QString path = QDir(dir).filePath(file.filename);
            if (!pathOccupied(path)) {
                remaining.append(file);
                continue;
            }
            const QString key = foldedPath(path);
            if (!job->occupiedAtYield.contains(key)) {
                job->newFilePaths.removeIf(
                    [&key](const QString &candidate) { return foldedPath(candidate) == key; });
                job->skippedFiles.append(path);
                continue;
            }
            if (downloadedFileMatches(path, file)) continue;
            QFile::remove(path);
            remaining.append(file);
        }
        job->files = remaining;
    }

    const auto concludeNoDownload = [this, id] {
        auto *pending = headlessJob(id);
        if (pending == nullptr) return;
        const Tasks::TaskId pendingTask = pending->task;
        QList<HeadlessInstalledFile> installed;
        bool hashProblem = false;
        for (const QString &path : pending->newFilePaths) {
            const QFileInfo info(path);
            HeadlessInstalledFile row;
            row.path = path;
            if (!info.exists() || !info.isFile() ||
                !hashInstalledFile(path, &row.size, &row.sha1)) {
                hashProblem = true;
                continue;
            }
            installed.append(row);
        }
        HeadlessInstallResult result;
        result.projectId = pending->projectId;
        result.versionId = pending->version.id;
        result.versionNumber = pending->version.versionNumber;
        result.title = pending->title;
        result.skippedFiles = pending->skippedFiles;
        if (hashProblem) {
            for (const QString &path : pending->newFilePaths) {
                if (pathOccupied(path)) QFile::remove(path);
            }
            result.errorCode = QStringLiteral("hash_failed");
            result.error = MainWindow::tr("无法校验已下载的文件，已撤销本次安装。");
            m_owner.finishTask(pendingTask, false, result.error);
            concludeHeadless(id, result);
            return;
        }
        result.ok = true;
        result.files = installed;
        QString recordProblem;
        if (writeHeadlessRecord(*pending, installed, true, {}, &recordProblem)) {
            result.installId = pending->installId;
        } else {
            result.recordProblem = recordProblem;
        }
        m_owner.finishTask(pendingTask, true, QString());
        concludeHeadless(id, result);
        onDependencyDownloadFinished();
    };
    if (job->files.isEmpty()) {
        concludeNoDownload();
        return;
    }

    job->stage = HeadlessJob::Stage::Downloading;
    const QString label = job->label;
    const QString instanceId = job->request.instanceId;
    const QString targetDir = job->targetDir;
    const QList<VersionManager::ResourceFile> files = job->files;
    const QString instanceDir = AppPaths::versionDir(instanceId);
    QJsonArray skippedRelative;
    for (const QString &path : job->skippedFiles)
        skippedRelative.append(QDir::fromNativeSeparators(QDir(instanceDir).relativeFilePath(path)));
    const QJsonObject continuation{
        {QStringLiteral("kind"), QStringLiteral("resource-install")},
        {QStringLiteral("root"), job->gameRoot},
        {QStringLiteral("instance"), instanceId},
        {QStringLiteral("installId"), job->installId},
        {QStringLiteral("projectId"), job->projectId},
        {QStringLiteral("resourceKind"), ResourceCatalog::kindKey(job->request.kind)},
        {QStringLiteral("source"), ResourceCatalog::sourceKey(job->request.source)},
        {QStringLiteral("versionId"), job->version.id},
        {QStringLiteral("versionNumber"), job->version.versionNumber},
        {QStringLiteral("title"), job->title},
        {QStringLiteral("ownerSessionId"), job->request.ownerSessionId},
        {QStringLiteral("ownerSessionTitle"), job->request.ownerSessionTitle},
        {QStringLiteral("files"), job->continuationFiles},
        {QStringLiteral("skippedFiles"), skippedRelative}};
    m_owner.m_downloadTaskLedger->setResourceLabel(label);
    m_owner.m_downloadTaskLedger->setTask(task);
    // B1：已有的同名文件已被剔出清单，所以这里只可能是新文件；`preserveExisting = true`
    // 让 `VersionManager` 不覆盖盘上那份，续跑时也不会因为"文件又在了"而拒收。
    const bool opened =
        m_owner.m_versionManager->downloadResourceFiles(targetDir, instanceId, label, files, true,
                                                        continuation);
    if (opened) {
        if (m_owner.m_downloadTaskLedger->task() == task) {
            m_owner.m_downloadTaskLedger->setOwner(task);
            m_owner.m_activityCenter->tasks()->setProgress(task, 0, 0);
        }
        return;
    }
    // 早退那几条路会**同步**发一次终态（`handleHeadlessDownloadFinished()` 已经收走这一单）。
    if (headlessJob(id) == nullptr) return;
    m_owner.m_downloadTaskLedger->clearTask();
    m_owner.m_downloadTaskLedger->setResourceLabel(QString());
    m_owner.finishTask(task, false, MainWindow::tr("无法开始下载。"));
    concludeHeadless(id, headlessFailure(QStringLiteral("download_failed"),
                                         MainWindow::tr("无法开始下载。")));
}

bool ResourceInstallController::handleHeadlessDownloadFinished(const QString &label, bool success,
                                                               const QString &message) {
    if (label.isEmpty()) return false;
    // 暂停让位：`park()` 先清了账本、再发这一发 success=false。这一单要留在 Downloading，
    // 等继续时 `startHeadlessQueuedDownload()` 接着跑，不能当成下载失败收尾。
    const bool yielding = !success && m_owner.m_downloadTaskLedger->yieldInFlight();
    HeadlessJob *found = nullptr;
    for (auto it = m_headlessJobs.begin(); it != m_headlessJobs.end(); ++it) {
        if (it->stage != HeadlessJob::Stage::Downloading || it->label != label) continue;
        if (it->task == Tasks::invalidTaskId()) continue;
        // 认领时核对任务号：同一个 label 被别的下载（界面那一趟）撞上时不能抢。
        if (!yielding && m_owner.m_downloadTaskLedger->task() != it->task) continue;
        found = &it.value();
        break;
    }
    if (found == nullptr) return false;
    if (yielding) {
        found->occupiedAtYield.clear();
        for (const QString &path : found->newFilePaths) {
            if (pathOccupied(path)) found->occupiedAtYield.insert(foldedPath(path));
        }
        return true;
    }

    const quint64 id = found->id;
    const Tasks::TaskId task = found->task;
    const QString installId = found->installId;
    const QStringList skippedFiles = found->skippedFiles;
    const QStringList newFilePaths = found->newFilePaths;
    // 取消和真失败走同一条终态信号；要在清账本之前读那一小段标志。
    const bool userCancelled = !success && m_owner.m_downloadTaskLedger->userCancelInFlight();

    if (m_owner.m_downloadTaskLedger->task() == task) {
        m_owner.m_downloadTaskLedger->clearTask();
        m_owner.m_downloadTaskLedger->setResourceLabel(QString());
    }

    // 失败（含用户取消）时把本次新建的文件删掉，不留部分安装。`newFilePaths` 里的路径
    // 在第一次定稿时都还不存在，删它们不会碰到用户原有文件。
    const auto removeNewFiles = [&newFilePaths] {
        for (const QString &path : newFilePaths) {
            if (pathOccupied(path)) QFile::remove(path);
        }
    };
    const auto makeFailure = [&](const QString &code, const QString &why) {
        HeadlessInstallResult result;
        result.cancelled = userCancelled;
        result.installId.clear();
        result.skippedFiles = skippedFiles;
        result.errorCode = code;
        result.error = why;
        if (userCancelled) {
            m_owner.m_activityCenter->tasks()->cancel(task);
            m_owner.m_downloadTaskLedger->clearOwnerIf(task);
        } else {
            m_owner.finishTask(task, false, why);
        }
        concludeHeadless(id, result);
        return true;
    };

    if (!success) {
        removeNewFiles();
        return makeFailure(userCancelled ? QStringLiteral("cancelled")
                                         : QStringLiteral("download_failed"),
                           userCancelled
                               ? MainWindow::tr("安装已取消。")
                               : (message.isEmpty() ? MainWindow::tr("文件下载失败。") : message));
    }

    QList<HeadlessInstalledFile> installed;
    bool hashProblem = false;
    for (const QString &path : newFilePaths) {
        const QFileInfo info(path);
        HeadlessInstalledFile row;
        row.path = path;
        if (!info.exists() || !info.isFile() || !hashInstalledFile(path, &row.size, &row.sha1)) {
            hashProblem = true;
            continue;
        }
        installed.append(row);
    }
    if (hashProblem) {
        removeNewFiles();
        return makeFailure(QStringLiteral("hash_failed"),
                           MainWindow::tr("无法校验已下载的文件，已撤销本次安装。"));
    }

    HeadlessInstallResult result;
    result.ok = true;
    result.projectId = found->projectId;
    result.versionId = found->version.id;
    result.versionNumber = found->version.versionNumber;
    result.title = found->title;
    result.files = installed;
    result.skippedFiles = skippedFiles;
    QString recordProblem;
    if (writeHeadlessRecord(*found, installed, true, {}, &recordProblem)) {
        result.installId = installId;
    } else {
        result.recordProblem = recordProblem;
    }
    m_owner.finishTask(task, true, QString());
    concludeHeadless(id, result);
    // 这一单可能是最后一个完成的下载：排着的「更新后补前置」检查要立刻续上。
    onDependencyDownloadFinished();
    return true;
}
void ResourceInstallController::concludeHeadless(quint64 id, HeadlessInstallResult result) {
    const auto it = m_headlessJobs.find(id);
    if (it == m_headlessJobs.end()) return;
    HeadlessCompletion done = std::move(it->done);
    m_headlessJobs.erase(it);
    if (done) done(result);
}
