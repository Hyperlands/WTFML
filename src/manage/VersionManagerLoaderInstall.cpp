/**
 * @file VersionManagerLoaderInstall.cpp
 * @brief `VersionManager` 的加载器那一摊：四种加载器各自的安装路、版本表询问、安装器进程，
 *        以及一次安装的收尾（`finishLoaderInstall()` / `failLoaderInstall()`）。
 *
 * 【为什么是这一摊】
 *
 * 这四家（Fabric / Forge / NeoForge / OptiFine）看着像四条路，其实共用同一台状态机
 * （`LoaderInstall`）：每一步的接续点都在别人的信号槽里，一处的相位改错，表现是"安装卡在
 * 半路"或者"重复装一遍"。把它们摆在一个文件里，改一条路的时候另外三条就摆在旁边，
 * 不用在几千行里翻。
 *
 * 【这份文件里的东西】
 *
 * * 加载器的**枚举与"装得了吗"**（`loaderKindCount()` 那一组）；
 * * 安装页那个可展开的**版本表询问**（只问不装）；
 * * Fabric：拉版本表 / 拉 profile / 落 json / 下它自己的库；
 * * Forge / NeoForge：拉安装器版本表、下安装器、探 `--help`、跑它；
 * * 老 Forge：照它自己那份安装说明装（纯逻辑在 `LegacyForgeInstall` 那一层）；
 * * OptiFine：换 APPDATA 对着临时目录装、装完把产物搬回来；
 * * 收尾：写 `wtfml.meta` 的加载器两栏、发终态信号。
 *
 * 【和另外三个 .cpp 的关系】
 *
 * 只通过 `LoaderInstall` 那份状态和 `DownloadManager` 的信号互相接。凡是"这一批下完了
 * 接着干什么"这类判断留在核心那个文件里（见 `onAllDownloadsFinished()`）。
 */

#include "net/ControlGet.hpp"
#include "util/RegionPolicy.hpp"
#include <QCoreApplication>
#include "launcher/ProcessPathLimit.hpp"
#include "VersionManager.hpp"
#include "VersionManagerInternals.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include "../download/InstallerFailure.hpp"
#include "../download/LegacyForgeInstall.hpp"
#include "../download/LoaderMeta.hpp"
#include "../download/NeoForgeInstall.hpp"
#include "../download/LocalFileReuse.hpp"
#include "../download/ResourceCatalog.hpp"
#include "../launcher/LibraryRules.hpp"
#include "../launcher/VersionInheritance.hpp"
#include "../net/HttpClient.hpp"
#include "../settings/GlobalJavaSettings.hpp"
#include "../util/AppPaths.hpp"
#include "../util/StorageAvailability.hpp"
#include "../util/WriteDirectoryGuard.hpp"
#include "../util/ZipUtil.hpp"
#include "FolderManager.hpp"
#include "InstanceFiles.hpp"

using namespace VersionManagerInternals;

namespace {

/// 回复里那句原因；没有回复（排队到点 / 被掐 / 管理器先没）就用作业给的那句。
QString replyReason(QNetworkReply *reply, const QString &jobError) {
    return reply != nullptr ? reply->errorString() : jobError;
}

bool failedMirrorRedirect(QNetworkReply *reply, const QUrl &entry) {
    return reply && reply->error() == QNetworkReply::HostNotFoundError &&
           !reply->url().host().isEmpty() && reply->url().host() != entry.host();
}

}  // namespace

// ---------------------------------------------------------------------------
// 带模组加载器的版本（今天只有 Fabric 接通了）
// ---------------------------------------------------------------------------

bool VersionManager::loaderInstallSupported(LoaderKind kind) {
    // 四个都接通了，所以四个都返回 true（这个函数只说"能不能装"，不说"怎么装"）。
    //
    // 刻意写成**逐个 case 列出来**、末尾 `return false`，而不是一句 `return true`：将来往
    // LoaderKind 里加第五个加载器时，编译器的 -Wswitch 会提醒这里少了一手，而没写完的那个
    // 会落到 false —— 界面那句「还没做」和 installLoaderVersion() 里那道守卫正好接住它，
    // 不会出现"勾了一个没接线的加载器，装出来一个纯原版"。
    switch (kind) {
    case LoaderKind::Fabric:
    case LoaderKind::Forge:
    case LoaderKind::NeoForge:
    case LoaderKind::OptiFine:
    case LoaderKind::Quilt:
        return true;
    }
    return false;
}

QString VersionManager::loaderDisplayName(LoaderKind kind) {
    switch (kind) {
    case LoaderKind::Fabric:
        return QStringLiteral("Fabric");
    case LoaderKind::Forge:
        return QStringLiteral("Forge");
    case LoaderKind::NeoForge:
        return QStringLiteral("NeoForge");
    case LoaderKind::OptiFine:
        return QStringLiteral("OptiFine");
    case LoaderKind::Quilt:
        return QStringLiteral("Quilt");
    }
    return QString();
}

int VersionManager::loaderKindCount() { return 5; }

bool VersionManager::loaderKindFromIndex(int index, LoaderKind *out) {
    // 顺序**就是** MainWindowUI::modLoaderOptionNames() 的顺序（那张表里下标 0..4 是五个
    // 加载器）。界面上摆控件的顺序和这里翻译的顺序对不上时不会报错，只会"勾了 Fabric
    // 装出 Forge" —— 所以这张表只有这一处翻译，而且 verify 里按五个名字逐项对过
    // （名字取的是界面那两张表，不是这里抄的第二份字面量）。
    static const LoaderKind kOrder[] = {LoaderKind::Fabric, LoaderKind::Forge,
                                        LoaderKind::NeoForge, LoaderKind::OptiFine,
                                        LoaderKind::Quilt};
    constexpr int kCount = static_cast<int>(sizeof(kOrder) / sizeof(kOrder[0]));
    static_assert(kCount == 5, "加载器多了一个/少了一个，界面那两张表也要跟着改");  // i18n-ignore
    if (index < 0 || index >= kCount) {
        return false;
    }
    if (out != nullptr) {
        *out = kOrder[index];
    }
    return true;
}

int VersionManager::loaderIndexForKind(LoaderKind kind) {
    // 反着查同一张表（loaderKindFromIndex 是正着查）—— 反过来各写一张的话，"那张表
    // 改了、这张没改"会表现成"勾了 Fabric，拉回来的列表填进 Forge 那一条"，不报错。
    for (int index = 0; index < loaderKindCount(); ++index) {
        LoaderKind candidate = LoaderKind::Fabric;
        if (loaderKindFromIndex(index, &candidate) && candidate == kind) {
            return index;
        }
    }
    return -1;  // 枚举里将来多一个、那张表还没跟上时走这里
}

bool VersionManager::isLoaderInstalling() const { return m_loaderInstall.active(); }

// ---------------------------------------------------------------------------
// "这个加载器有哪些版本可选"：一次只读的询问（安装页那个可展开的列表用）
// ---------------------------------------------------------------------------
//
// 和上面那条安装路的关系：**这条只是问，什么都不装**。用户在安装页上把四个加载器挨个点开
// 看看，一次安装都还没发生 —— 所以它刻意不复用 m_loaderInstall 那套状态机（用的话点开一个
// 加载器就会把相位弄成"正在装"，isLoaderInstalling() 当场变 true，底栏和按钮全跟着错）。

void VersionManager::requestLoaderVersions(const QString &gameVersion, LoaderKind kind) {
    const QString wanted = gameVersion.trimmed();

    auto &slot = m_loaderVersionRequests[int(kind)];
    ++slot.generation;
    for (const auto &job : std::as_const(slot.jobs)) delete job.data();
    slot.jobs.clear();
    slot.error.clear();
    slot.emptyResult = false;
    slot.gameVersion = wanted;

    if (wanted.isEmpty()) {
        emit loaderVersionsFetched(wanted, kind, false, LoaderMeta::LoaderVersionList(),
                                   tr("请选择要安装的版本。"));
        return;
    }
    if (!loaderInstallSupported(kind)) {
        emit loaderVersionsFetched(wanted, kind, false, LoaderMeta::LoaderVersionList(),
                                   tr("暂不支持安装 %1。").arg(loaderDisplayName(kind)));
        return;
    }

    // NeoForge、OptiFine 与（选了镜像源时的）Forge 同时查询两个入口。OptiFine 按设置的优先顺序
    // 排队，回复按各自格式解析。
    QString url;
    // "这一发走没走镜像"**只在这里读一次**，然后一路带到解析那一步去（同一次读的结果）：
    // 解析那边若再读一遍 downloadManager->useMirror()，两次之间用户点一下开关就会出现
    // "正文是镜像那份、却按官方那套规矩解析"。见 LoaderVersionRequest 里那段 NOTE。
    bool fromMirror = false;
    switch (kind) {
    case LoaderKind::Fabric:
        url = LoaderMeta::fabricLoaderListUrl(wanted);
        break;
    case LoaderKind::Quilt:
        url = LoaderMeta::quiltLoaderListUrl(wanted);
        break;
    case LoaderKind::Forge:
        url = LoaderMeta::forgeMavenMetadataUrl();
        break;
    case LoaderKind::NeoForge:
        url = LoaderMeta::neoforgeMavenMetadataUrl();
        break;
    case LoaderKind::OptiFine:
        fromMirror = downloadManager->mirrorPreferred();
        url = fromMirror ? LoaderMeta::optifineMirrorListUrl(wanted)
                         : LoaderMeta::optifineDownloadsPageUrl();
        break;
    }
    QString alternateUrl;
    if (!RegionPolicy::restricted()) {
        alternateUrl = kind == LoaderKind::OptiFine
            ? (fromMirror ? LoaderMeta::optifineDownloadsPageUrl()
                          : LoaderMeta::optifineMirrorListUrl(wanted))
            : loaderVersionsMirrorFallback(kind, url);
    }
    slot.pending = alternateUrl.isEmpty() ? 1 : 2;
    fetchLoaderVersions(kind, url, fromMirror);
    if (!alternateUrl.isEmpty()) fetchLoaderVersions(kind, alternateUrl, !fromMirror);
}

bool VersionManager::loaderVersionListWantsMirror(LoaderKind kind, bool mirrorPreferred) {
    if (RegionPolicy::restricted()) return false;
    // NeoForge 无条件：官方 host 在国内直连不上，镜像那份与官方同一份。
    if (kind == LoaderKind::NeoForge) return true;
    // Forge：官方 maven 直连时好时坏（实测某一个 IPv6 边缘会卡死在 128 KiB / 192 KiB 处），
    // 镜像那份 maven-metadata.xml 现在与官方**逐字节相同**（2026-12-18 实测：两边都是
    // 214,390 B、5123 条、sha1 c5595f70…）。早先"镜像那份停在 1.18-38.0.17、64,569 B"的前提
    // 已经不成立，所以这一支只在用户选了镜像源时打开 —— 官方源那一档不额外去问别人的服务。
    // （promotions_slim.json 仍是旧的：镜像 46 条、没有 1.20.1，那条路照旧退回官方。）
    return kind == LoaderKind::Forge && mirrorPreferred;
}

QString VersionManager::loaderVersionsMirrorFallback(LoaderKind kind,
                                                     const QString &officialUrl) const {
    if (officialUrl.trimmed().isEmpty() ||
        !loaderVersionListWantsMirror(kind, downloadManager->mirrorPreferred())) {
        return QString();
    }
    const QString mirrored = DownloadManager::mirrorUrl(officialUrl);
    return mirrored == officialUrl ? QString() : mirrored;
}

QNetworkAccessManager *VersionManager::loaderNetworkManager() {
    if (loaderNetwork == nullptr) {
        loaderNetwork = new QNetworkAccessManager(this);
    }
    return loaderNetwork;
}

void VersionManager::fetchLoaderVersions(LoaderKind kind, const QString &url, bool fromMirror,
                                         bool canRetryRedirect) {
    QNetworkRequest request{QUrl(url)};
    auto &slot = m_loaderVersionRequests[int(kind)];
    const auto generation = slot.generation;
    const auto index = slot.jobs.size();
    slot.jobs.append(RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this, kind, generation, index, url, fromMirror, canRetryRedirect](
            QNetworkReply *reply, const QString &error) {
            auto &current = m_loaderVersionRequests[int(kind)];
            if (current.generation != generation) return;
            current.jobs[index] = nullptr;
            if (kind == LoaderKind::NeoForge && fromMirror && canRetryRedirect &&
                failedMirrorRedirect(reply, QUrl(url))) {
                fetchLoaderVersions(kind, url, true, false);
                return;
            }
            --current.pending;
            const QString gameVersion = current.gameVersion;
            const QByteArray body = reply && reply->isOpen() ? reply->readAll() : QByteArray();
            const int status = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
            LoaderVersionParse parsed;
            if ((kind == LoaderKind::Fabric || kind == LoaderKind::Quilt) &&
                LoaderMeta::isUnsupportedGameVersionMetaReply(kind == LoaderKind::Quilt, status, body)) {
                current.emptyResult = true;
            } else if (reply && reply->error() == QNetworkReply::NoError) {
                parsed = parseLoaderVersions(kind, gameVersion, body, fromMirror);
                current.emptyResult |= parsed.error.isEmpty() && parsed.versions.isEmpty();
            } else {
                parsed.error = tr("无法获取 %1 %2 的版本列表（%3）。请检查网络后重试。")
                    .arg(loaderDisplayName(kind), gameVersion, replyReason(reply, error));
            }
            if (!parsed.error.isEmpty() && (!fromMirror || current.error.isEmpty())) current.error = parsed.error;
            if (parsed.versions.isEmpty() && current.pending > 0) return;

            // 空镜像列表不能抢在官方的完整列表前结束这一轮。
            for (const auto &job : std::as_const(current.jobs)) delete job.data();
            current.jobs.clear();
            if (!parsed.versions.isEmpty() || current.emptyResult) {
                emit loaderVersionsFetched(gameVersion, kind, true, parsed.versions, {});
                return;
            }
            const QString problem = current.error;
            emit loaderVersionsFetched(gameVersion, kind, false, {}, problem);
        }));
}

VersionManager::LoaderVersionParse VersionManager::parseLoaderVersions(
    LoaderKind kind, const QString &gameVersion, const QByteArray &body, bool fromMirror) const {
    LoaderVersionParse result;
    LoaderMeta::LoaderVersionList entries;
    switch (kind) {
    case LoaderKind::Fabric: {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
        if (!doc.isArray()) {
            result.error = tr("Fabric 的版本列表无法解析（%1）。").arg(parseError.errorString());
            return result;
        }
        entries = LoaderMeta::listFabricLoaderVersions(doc.array());
        break;
    }
    case LoaderKind::Quilt: {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
        if (!doc.isArray()) {
            result.error = tr("Quilt 的版本列表无法解析（%1）。").arg(parseError.errorString());
            return result;
        }
        entries = LoaderMeta::listQuiltLoaderVersions(doc.array());
        break;
    }
    case LoaderKind::Forge:
        entries = LoaderMeta::listForgeVersions(body, gameVersion);
        break;
    case LoaderKind::NeoForge:
        if (!LoaderMeta::isMavenVersionMetadata(body)) {
            result.error = tr("NeoForge 的版本列表无法解析。");
            return result;
        }
        entries = LoaderMeta::listNeoForgeVersions(body, gameVersion);
        break;
    case LoaderKind::OptiFine:
        // 判据是**这一发问出去时**记下的那个（参数），不是现在这个开关值 —— 见 hpp 里那段
        // NOTE：两次读之间用户点一下开关，正文和解析规矩就会错配。
        if (fromMirror) {
            QJsonParseError parseError;
            const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
            if (!doc.isArray()) {
                result.error =
                    tr("OptiFine 的版本列表无法解析（%1）。").arg(parseError.errorString());
                return result;
            }
            entries = LoaderMeta::listOptifineVersionsFromMirror(doc.array(), gameVersion);
        } else {
            const QString html = QString::fromUtf8(body);
            if (!LoaderMeta::isOptifineDownloadsPage(html)) {
                result.error = tr("OptiFine 的下载页无法解析。");
                return result;
            }
            entries = LoaderMeta::listOptifineVersionsFromDownloadsPage(html, gameVersion);
        }
        break;
    }

    // 直接送那份带 `stable` 标记的列表：界面要用它标「测试版」、也要用它决定
    // 「下载稳定版（release）」那一行能不能点（见 InstallPageController::fillLoaderVersionItems）。
    result.versions = entries;
    // NOTE: "这个游戏版本一个能装的都没有"**不算读失败**（`error` 留空、按 success 发出去，
    // 版本列表是空的）。四种加载器里都是**真结论**：比如 Forge 还没支持某个刚发的
    // 快照、OptiFine 只发了预览版 —— 不是网络问题、也不是清单读不懂，重试一百次
    // 还是这个答案。两种答案在数据上分得开：**空列表 = 就是没有**（界面写「无可用版本」、
    // 底下连那两档都不留）、**success=false = 没问到**（界面写「列表获取失败」、
    // 底下留着那两档，因为"让安装器自己挑"那条路不依赖这份列表）。
    return result;
}

void VersionManager::installLoaderVersion(const QString &gameVersion, LoaderKind kind,
                                         const QString &javaPath,
                                         const QString &pinnedLoaderVersion) {
    startLoaderInstall(gameVersion, kind, javaPath, pinnedLoaderVersion, QString(), QString(), true);
}

void VersionManager::startLoaderInstall(const QString &gameVersion, LoaderKind kind,
                                        const QString &javaPath,
                                        const QString &pinnedLoaderVersion,
                                        const QString &targetId, const QString &targetDir,
                                        bool writeMetaOnFinish) {
    if (m_loaderInstall.active()) {
        qWarning() << "A loader install is already running, refusing to start another.";
        emit loaderInstallMessage(tr("已有加载器正在安装，请待其结束后再试。"));
        return;
    }
    if (!loaderInstallSupported(kind)) {
        // 界面那边也会拦下来并弹一句"还没做"，这里再兜一道：数据层不该被绕过去，
        // 否则症状是"点了某个还没接通的加载器，结果装出来一个纯原版"。
        emit loaderInstallMessage(
            tr("暂不支持安装 %1。").arg(loaderDisplayName(kind)));
        return;
    }
    if (downloadManager->isBusy()) {
        emit loaderInstallMessage(tr("已有下载任务正在进行，请待其结束后再试。"));
        return;
    }
    QString lockProblem;
    if (!DirectorySessionLock::acquire(AppPaths::minecraftDir(), &lockProblem)) {
        emit loaderInstallMessage(lockProblem);
        return;
    }

    cleanupLoaderWorkDir();
    m_loaderInstall.reset();
    m_installerSourceOverrideSet = false;
    m_installerSourceSwitched = false;
    if (installerProcess) {
        installerProcess->setProperty("wtfmlCertificateRetried", false);
        // 卡死重起只给一次（见 kInstallerStallTimeoutMs）；这两个计数每次新安装都从零开始。
        installerProcess->setProperty("wtfmlStallRestarts", 0);
        installerProcess->setProperty("wtfmlStallRestartPending", false);
    }
    m_loaderInstall.kind = kind;
    m_loaderInstall.gameVersion = gameVersion;
    m_loaderInstall.loaderName = loaderDisplayName(kind);
    m_loaderInstall.javaPath = javaPath;
    m_loaderInstall.targetId = targetId;
    m_loaderInstall.targetDir = targetDir;
    m_loaderInstall.writeMetaOnFinish = writeMetaOnFinish;
    // 界面那一格可能是三种东西（见 LoaderMeta::loaderRequestFromChoice）：一个具体版本号、
    // `@latest` / `@stable` 两个频道键、或者空串（没挑过）。在这里**一次**解码成
    // （要钉的版本号 / 按哪一档挑），后面几条路都只读那两个字段，不再回头看那个字符串 ——
    // 解码散在多处的话，"选了最新版却装了稳定版"那种错就是对不出来。
    const LoaderMeta::LoaderRequest choice =
        LoaderMeta::loaderRequestFromChoice(pinnedLoaderVersion.trimmed());
    m_loaderInstall.pinnedVersion = choice.pinnedVersion;
    m_loaderInstall.channel = choice.channel;

    // 第一步就分开了：Fabric 拉的是"加载器版本列表"，Forge/NeoForge 拉的是"安装器该用
    // 哪个版本"，OptiFine 连"版本表"都和前三个不是一回事（镜像一条 JSON、官方一张 203 KB
    // 的网页），接口完全不是一回事（见 LoaderMeta.hpp 顶部那段）。
    if (kind == LoaderKind::Fabric || kind == LoaderKind::Quilt) {
        // 版本被钉死了就别去问版本表了 —— 直接拉那个版本的 profile。
        // NOTE: 这一步对整合包是**必须**的：它的依赖表里写着 `fabric-loader: 0.16.14`，
        // 包里那些模组正是按这个版本配的，换成"最新的正式版"是另一回事（多半也能跑，
        // 但那是猜）。镜像那份旧表挑不出来的情况也因此完全绕开了。
        if (!m_loaderInstall.pinnedVersion.isEmpty()) {
            m_loaderInstall.loaderVersion = m_loaderInstall.pinnedVersion;
            m_loaderInstall.loaderId =
                kind == LoaderKind::Quilt
                    ? LoaderMeta::quiltLoaderId(gameVersion, m_loaderInstall.pinnedVersion)
                    : LoaderMeta::fabricLoaderId(gameVersion, m_loaderInstall.pinnedVersion);
            m_loaderInstall.phase = LoaderInstall::Phase::FetchingProfile;
            emit loaderInstallMessage(tr("正在安装指定版本 %1 %2…")
                                          .arg(m_loaderInstall.loaderName,
                                               m_loaderInstall.loaderVersion));
            fetchFabricProfile();
            return;
        }

        m_loaderInstall.phase = LoaderInstall::Phase::FetchingList;
        emit loaderInstallMessage(tr("正在获取 %1 %2 加载器版本列表…")
                                      .arg(m_loaderInstall.loaderName, gameVersion));
        fetchFabricLoaderList();
        return;
    }

    m_loaderInstall.phase = LoaderInstall::Phase::FetchingInstallerList;
    emit loaderInstallMessage(
        tr("正在查找适用于 %1 %2 的版本…").arg(m_loaderInstall.loaderName, gameVersion));
    if (kind == LoaderKind::OptiFine) {
        // 钉死了就不用去问版本表 —— 和下面 Forge/NeoForge 那条一个道理，只是它得排在
        // "OptiFine 分支"**里面**（那一段的钉死判断在分支之后，够不着这里）。
        //
        // NOTE: 这个分支必须先判钉死。无条件去拉版本表的话，"钉死一个 OptiFine
        // 版本"会被无声忽略 —— 用户在安装页上选了 H7，装出来的是版本表里那条最新的 H9。
        // 症状还特别难认：装是装成了、版本目录也在，只是不是他选的那个。
        if (!m_loaderInstall.pinnedVersion.isEmpty()) {
            emit loaderInstallMessage(tr("正在安装预先指定的 %1 %2…")
                                          .arg(m_loaderInstall.loaderName,
                                               m_loaderInstall.pinnedVersion));
            adoptOptifineEdition(m_loaderInstall.pinnedVersion);
            return;
        }
        fetchOptifineVersionList();
        return;
    }
    // 同上：钉死了就不用去问版本表（那张表在镜像上还是旧的，见 LoaderInstall::listOfficialUrl）。
    // NOTE: 相位先摆好再调 adoptInstallerVersion —— 里面那句 deferLoaderStep 的守卫要的
    // 就是 FetchingInstallerList。
    if (!m_loaderInstall.pinnedVersion.isEmpty()) {
        emit loaderInstallMessage(tr("正在安装预先指定的 %1 %2…")
                                      .arg(m_loaderInstall.loaderName,
                                           m_loaderInstall.pinnedVersion));
        adoptInstallerVersion(m_loaderInstall.pinnedVersion);
        return;
    }
    fetchInstallerList();
}

void VersionManager::fetchFabricLoaderList() {
    const QUrl url(m_loaderInstall.kind == LoaderKind::Quilt
                       ? LoaderMeta::quiltLoaderListUrl(m_loaderInstall.gameVersion)
                       : LoaderMeta::fabricLoaderListUrl(m_loaderInstall.gameVersion));
    QNetworkRequest request(url);
    // 30 秒是"排队 + 传输"的合计：卡死的连接会让界面永远停在 "下载中"（按钮是禁用的），
    // 而这个请求没有别的兜底。
    RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this](QNetworkReply *reply, const QString &jobError) {
            onFabricLoaderListReply(reply, jobError);
        });
}

void VersionManager::onFabricLoaderListReply(QNetworkReply *reply, const QString &jobError) {
    if (reply != nullptr) {
        reply->deleteLater();
    }
    // 状态已经换过（上一次失败收了尾、或者用户又点了一次）：这份回复没人要了。
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingList) {
        return;
    }

    // 读之前先看设备开没开：超时/掐断回来的那条已经不 open，readAll() 会甩
    // `QIODevice::read ... device not open`。
    // **仍然不拿 error() 当门**（理由见下面那条 ★★ 400 带正文的坑）。
    const int httpStatus =
        reply != nullptr ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
    const QByteArray body = reply != nullptr && reply->isOpen() ? reply->readAll() : QByteArray();
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    // （1.12.2 实测）：**先看回复里有没有能读的东西，再看传输层报没报错** ——
    // 不能拿 `reply->error()` 当第一道门。
    //
    // Fabric 的接口遇到它**从没支持过**的游戏版本（1.12.2）回的是 `HTTP 400`、
    // **正文带着一个 `[]`**；Quilt 回的是 `HTTP 404`、`{"code":"not_found",...}`。
    // 若照 `error != NoError` 判断，用户拿到的是「检查网络后重试」——
    // 一个**永远不可能成功**的版本被报成网络抖动，连点多少次都是同一句话。
    // 正文读得出来就说明这一趟传输是通的，该走的是「这个版本还没支持」。
    if (!doc.isArray()) {
        if (m_loaderInstall.kind == LoaderKind::Quilt &&
            LoaderMeta::isUnsupportedGameVersionMetaReply(true, httpStatus, body)) {
            failLoaderInstall(tr("%1 暂无支持 %2 的加载器（获取到的列表为空）。")
                                  .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
            return;
        }
        failLoaderInstall(tr("无法获取 %1 的加载器列表（%2）。请检查网络后重试。")
                              .arg(m_loaderInstall.gameVersion, replyReason(reply, jobError)));
        return;
    }

    const LoaderMeta::LoaderPick pick =
        m_loaderInstall.kind == LoaderKind::Quilt
            ? LoaderMeta::pickQuiltLoader(doc.array(), m_loaderInstall.channel)
            : LoaderMeta::pickFabricLoader(doc.array(), m_loaderInstall.channel);
    if (!pick.ok()) {
        // 快照、或者比 Fabric 还支持的最老那一档（1.14）更早的版本（1.12.2 就是）：接口
        // 回一个 `[]`（**而且带 400**，所以上一道门不能拿 `reply->error()` 判，见上面那条
        // NOTE）。这不是网络问题，也不能退回"装原版"——用户要的是带加载器的版本，装出来
        // 一个纯原版是骗人。
        // 列表非空但没有稳定版（Quilt 的 beta 列表就是这种）不能说成“还没支持”：
        // 用户会以为这个游戏版本一个都装不了。分开说清“只有测试版”。
        if (m_loaderInstall.kind == LoaderKind::Quilt && !doc.array().isEmpty()) {
            failLoaderInstall(tr("%1 暂无适用于 %2 的稳定版加载器。可选择「最新版」或指定版本进行安装。")
                                  .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
            return;
        }
        failLoaderInstall(tr("%1 暂无适用于 %2 的加载器。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
        return;
    }

    m_loaderInstall.loaderVersion = pick.version;
    m_loaderInstall.loaderId =
        m_loaderInstall.kind == LoaderKind::Quilt
            ? LoaderMeta::quiltLoaderId(m_loaderInstall.gameVersion, pick.version)
            : LoaderMeta::fabricLoaderId(m_loaderInstall.gameVersion, pick.version);
    emit loaderInstallMessage(tr("已选择 %1 %2（%3）。")
                                  .arg(m_loaderInstall.loaderName, pick.version,
                                       pickChannelDetail(m_loaderInstall.channel, pick.stable)));
    m_loaderInstall.phase = LoaderInstall::Phase::FetchingProfile;
    fetchFabricProfile();
}

void VersionManager::fetchFabricProfile() {
    const QUrl url(m_loaderInstall.kind == LoaderKind::Quilt
                       ? LoaderMeta::quiltProfileUrl(m_loaderInstall.gameVersion,
                                                     m_loaderInstall.loaderVersion)
                       : LoaderMeta::fabricProfileUrl(m_loaderInstall.gameVersion,
                                                      m_loaderInstall.loaderVersion));
    QNetworkRequest request(url);
    RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this](QNetworkReply *reply, const QString &jobError) {
            onFabricProfileReply(reply, jobError);
        });
}

void VersionManager::onFabricProfileReply(QNetworkReply *reply, const QString &jobError) {
    if (reply != nullptr) {
        reply->deleteLater();
    }
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingProfile) {
        return;
    }

    const QByteArray body = reply != nullptr && reply->isOpen() ? reply->readAll() : QByteArray();
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (reply == nullptr || reply->error() != QNetworkReply::NoError || !doc.isObject()) {
        failLoaderInstall(tr("无法获取 %1 %2 的 profile（%3）。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion,
                                   replyReason(reply, jobError)));
        return;
    }

    // 这份 json 会**原样**落盘成 versions/<id>/<id>.json —— 它的 id 就是目录名、它的
    // inheritsFrom 决定启动时去哪找主类和客户端 jar。两条规则（自带注释）都在
    // LoaderMeta::checkFabricProfile() 里，那边是纯函数，验证工程拿真 profile 跑过。
    const QJsonObject profile = doc.object();
    const LoaderMeta::ProfileCheck check =
        LoaderMeta::checkFabricProfile(profile, m_loaderInstall.gameVersion);
    if (!check.ok()) {
        switch (check.problem) {
        case LoaderMeta::ProfileProblem::BadId:
            failLoaderInstall(tr("%1 %2 的 profile 中的版本 id 不可用（%3），未安装。")
                                  .arg(m_loaderInstall.loaderName,
                                       m_loaderInstall.loaderVersion, check.id));
            return;
        case LoaderMeta::ProfileProblem::WrongParent:
            failLoaderInstall(tr("%1 %2 的 profile 基于「%3」而非「%4」，未安装。")
                                  .arg(m_loaderInstall.loaderName,
                                       m_loaderInstall.loaderVersion, check.parent,
                                       m_loaderInstall.gameVersion));
            return;
        case LoaderMeta::ProfileProblem::None:
            break;  // ok() 已经是 true，到不了这里
        }
        failLoaderInstall(tr("%1 %2 的 profile 未通过检查，未安装。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
        return;
    }
    const QString id = check.id;

    // profile 仅保留在内存，后续与原版 json 扁平合并后直接写入目标实例目录，不再落盘 versions/<loaderId>/。
    m_loaderInstall.loaderJson = profile;
    m_loaderInstall.loaderId = id;
    deferLoaderStep(LoaderInstall::Phase::FetchingProfile,
                    [this] { startParentOrLoaderFiles(); });
}

void VersionManager::startParentOrLoaderFiles() {
    const QString parent = m_loaderInstall.gameVersion;
    emit loaderInstallMessage(
        tr("正在准备原版 %1 的客户端 JAR、运行库和资源…").arg(parent));
    m_loaderInstall.phase = LoaderInstall::Phase::WaitingParentJson;
    fetchVersionDetails(parent);
}

void VersionManager::startFlatCoreBatch(const QJsonObject &vanillaJson,
                                        const QJsonObject &loaderJson, const QString &targetId,
                                        const QString &targetDir, const QString &clientJarPath) {
    if (downloadManager->isBusy()) {
        failLoaderInstall(tr("已有下载任务正在进行，请待其结束后再试。"));
        return;
    }
    const QString checkDir = targetDir.isEmpty() ? AppPaths::minecraftDir() : targetDir;
    const QString storageProblem = StorageAvailability::unavailableReason(checkDir);
    if (!storageProblem.isEmpty()) {
        failLoaderInstall(tr("目标磁盘当前不可用，本次未下载任何文件：\n%1").arg(storageProblem));
        return;
    }
    if (!QDir().mkpath(QFileInfo(clientJarPath).absolutePath())) {
        failLoaderInstall(tr("无法创建目标目录 %1。").arg(QFileInfo(clientJarPath).absolutePath()));
        return;
    }

    const QJsonObject effectiveJson =
        loaderJson.isEmpty()
            ? vanillaJson
            : VersionInheritance::flatten(loaderJson, vanillaJson, targetId,
                                          m_loaderInstall.gameVersion);

    // 本机已有同 SHA-1 的客户端 JAR 时先复制一份到目标位置（不用硬链接），下载器校验后直接跳过。
    reuseLocalClientJarByCopy(vanillaJson, clientJarPath, downloadManager->reuseSourceFolders());

    m_currentVersionDownloading = targetId.isEmpty() ? m_loaderInstall.reportId() : targetId;
    beginOwnBatch();
    registerVersionFiles(effectiveJson, m_loaderInstall.gameVersion, clientJarPath);
    registerNamedInstanceFiles(targetDir);
    endOwnBatch();
}

void VersionManager::startLegacyLoaderLibraryBatch(const QJsonObject &loaderJson) {
    if (downloadManager->isBusy()) {
        failLoaderInstall(tr("已有下载任务正在进行，请待其结束后再试。"));
        return;
    }
    const QString storageProblem = StorageAvailability::unavailableReason(AppPaths::libraryDir());
    if (!storageProblem.isEmpty()) {
        failLoaderInstall(tr("目标磁盘当前不可用，本次未下载任何文件：\n%1").arg(storageProblem));
        return;
    }
    m_loaderInstall.phase = LoaderInstall::Phase::WaitingLoaderFiles;
    emit loaderInstallMessage(tr("正在下载 %1 %2 的运行库…")
                                  .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
    m_currentVersionDownloading = m_loaderInstall.reportId();
    beginOwnBatch();
    const QList<Library> libraries = downloadManager->extractLibraries(loaderJson);
    downloadManager->downloadLibraries(libraries, AppPaths::libraryDir());
    endOwnBatch();
}

bool VersionManager::writeFlattenedLoaderJson(const QJsonObject &loaderJson, QString *errorOut) {
    const QString targetId = m_loaderInstall.effectiveTargetId();
    const QString targetDir = m_loaderInstall.effectiveTargetDir();
    if (targetId.isEmpty() || targetDir.isEmpty()) {
        if (errorOut != nullptr) {
            *errorOut = tr("未确定目标实例目录，无法保存版本清单。");
        }
        return false;
    }
    const QJsonObject flatJson = VersionInheritance::flatten(
        loaderJson, m_loaderInstall.vanillaJson, targetId, m_loaderInstall.gameVersion);
    if (!writeVersionJson(targetId, targetDir, flatJson, errorOut)) {
        return false;
    }
    if (QDir::cleanPath(targetDir).compare(QDir::cleanPath(AppPaths::versionDir(targetId)),
                                           Qt::CaseInsensitive) == 0) {
        versionJsons[targetId] = flatJson;
        mergedVersionJsons.remove(targetId);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Forge / NeoForge：跑它们自己的安装器
// ---------------------------------------------------------------------------

void VersionManager::fetchInstallerList() {
    if (m_loaderInstall.kind == LoaderKind::NeoForge) {
        m_loaderInstall.listOfficialUrl = LoaderMeta::neoforgeMavenMetadataUrl();
        const QString mirror = loaderVersionsMirrorFallback(m_loaderInstall.kind, m_loaderInstall.listOfficialUrl);
        m_loaderInstall.listPending = mirror.isEmpty() ? 1 : 2;
        requestInstallerList(m_loaderInstall.listOfficialUrl);
        if (!mirror.isEmpty()) requestInstallerList(mirror);
        return;
    }
    m_loaderInstall.listOfficialUrl = LoaderMeta::forgePromotionsUrl();
    const QString url = downloadManager->endpoint(m_loaderInstall.listOfficialUrl);
    m_loaderInstall.listRequestWasMirror = (url != m_loaderInstall.listOfficialUrl);
    requestInstallerList(url);
}

void VersionManager::requestInstallerList(const QString &url, bool canRetryRedirect) {
    // NOTE: 这里必须写成"先落到一个具名变量"，不能写成 QNetworkRequest request(QUrl(url)) ——
    // 那个形状在 C++ 里会被当成函数声明（most vexing parse），报的错还很难认
    // （"request 不是类类型"）。
    const QUrl target(url);
    QNetworkRequest request(target);
    const bool fromMirror = url != m_loaderInstall.listOfficialUrl;
    const auto index = m_loaderInstall.listJobs.size();
    m_loaderInstall.listJobs.append(RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this, index, url, fromMirror, canRetryRedirect](QNetworkReply *reply, const QString &jobError) {
            m_loaderInstall.listJobs[index] = nullptr;
            if (m_loaderInstall.kind == LoaderKind::NeoForge && fromMirror && canRetryRedirect &&
                failedMirrorRedirect(reply, QUrl(url))) {
                requestInstallerList(url, false);
                return;
            }
            onInstallerListReply(reply, jobError, fromMirror);
        }));
}

bool VersionManager::retryInstallerListFromOfficial() {
    // 只在"这一发是镜像发的、而且还没退过"的时候成立。退过一次还是挑不出来，那就是
    // 官方那份里真的没有 —— 不能再往回退，否则镜像、官方来回转。
    if (!m_loaderInstall.listRequestWasMirror) {
        return false;
    }
    m_loaderInstall.listRequestWasMirror = false;
    emit loaderInstallMessage(
        tr("镜像源版本列表未找到适用于 %2 的 %1，已切换至官方源。")
            .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
    requestInstallerList(m_loaderInstall.listOfficialUrl);
    return true;
}

void VersionManager::onInstallerListReply(QNetworkReply *reply, const QString &jobError, bool fromMirror) {
    if (reply != nullptr) {
        reply->deleteLater();
    }
    // 状态已经换过（上一次失败收了尾、或者用户又点了一次）：这份回复没人要了。
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingInstallerList) {
        return;
    }

    const QByteArray body = reply != nullptr && reply->isOpen() ? reply->readAll() : QByteArray();
    const bool neoForge = m_loaderInstall.kind == LoaderKind::NeoForge;
    if (neoForge) --m_loaderInstall.listPending;
    LoaderMeta::LoaderPick pick;
    const bool hasReply = reply && reply->error() == QNetworkReply::NoError;
    if (!hasReply) {
        if (!neoForge && retryInstallerListFromOfficial()) return;
        const QString reason = replyReason(reply, jobError);
        if (!fromMirror || m_loaderInstall.listError.isEmpty()) {
            m_loaderInstall.listError = reason;
        }
        if (neoForge && m_loaderInstall.listPending > 0) return;
    } else if (!neoForge) {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
        if (!doc.isObject()) {
            failLoaderInstall(tr("Forge 的版本表无法解析（%1）。").arg(parseError.errorString()));
            return;
        }
        pick = LoaderMeta::pickForgeVersion(doc.object(), m_loaderInstall.gameVersion,
                                            m_loaderInstall.channel);
    } else {
        m_loaderInstall.listHadOfficialReply |= !fromMirror;
        pick = LoaderMeta::pickNeoForgeVersion(body, m_loaderInstall.gameVersion,
                                               m_loaderInstall.channel);
    }

    if (!pick.ok()) {
        // 挑不出来有两种可能：镜像那份是旧的（**多数情况**，见 listOfficialUrl 的注释），
        // 或者上游真的还没支持这个游戏版本。先问一次官方那份，两个都没有才是后者。
        if ((neoForge && m_loaderInstall.listPending > 0) ||
            (!neoForge && retryInstallerListFromOfficial())) {
            return;
        }
        if ((!neoForge || !m_loaderInstall.listHadOfficialReply) && !m_loaderInstall.listError.isEmpty()) {
            failLoaderInstall(tr("无法获取 %1 %2 的版本表（%3）。请检查网络后重试。")
                                  .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion,
                                       m_loaderInstall.listError));
            return;
        }
        // 和 Fabric 那条一样：这不是网络问题，也**不能**退回"装原版"——用户要的是带
        // 加载器的版本，装出来一个纯原版是骗人。
        failLoaderInstall(tr("%1 暂无支持 %2 的版本。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
        return;
    }

    m_loaderInstall.cancelListRequests();
    emit loaderInstallMessage(tr("已选择 %1 %2（%3）。")
                                  .arg(m_loaderInstall.loaderName, pick.version,
                                       pickChannelDetail(m_loaderInstall.channel, pick.stable)));
    // 剩下的（loaderId / 安装器地址 / 文件名 / 排下一轮）和"整合包钉死版本"那条路共用一份：
    // 两块地方各写一遍的话，迟早只有一边记得改（比如 installerFileName 那段注释里的坑）。
    adoptInstallerVersion(pick.version);
}

void VersionManager::startInstallerDownload() {
    const QUrl official(m_loaderInstall.installerUrl);
    if (!LoaderMeta::isSafeJarFileName(m_loaderInstall.installerFileName) ||
        LoaderMeta::officialInstallerFileName(official) != m_loaderInstall.installerFileName) {
        failLoaderInstall(tr("未获取到 %1 安装器的文件名，安装中止。")
                              .arg(m_loaderInstall.loaderName));
        return;
    }
    m_loaderInstall.installerPath =
        AppPaths::installerCacheDir() + QLatin1Char('/') + m_loaderInstall.installerFileName;

    m_loaderInstall.phase = LoaderInstall::Phase::FetchingInstallerToken;
    emit loaderInstallMessage(tr("正在下载 %1 %2 安装器…")
                                  .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingInstallerToken) return;

    if (m_loaderInstall.kind == LoaderKind::OptiFine) {
        downloadInstallerJar({});
        return;
    }

    m_loaderInstall.neoOffline = m_loaderInstall.kind == LoaderKind::NeoForge &&
                                 downloadManager->useMirror() && !RegionPolicy::restricted();
    const QString cdn = m_loaderInstall.neoOffline ? NeoForgeInstall::cdnUrl(official) : QString();
    const QString url = cdn.isEmpty() ? m_loaderInstall.installerUrl : cdn;
    requestInstallerChecksum(QUrl(url + QStringLiteral(".sha1")), !cdn.isEmpty());
}

void VersionManager::requestInstallerChecksum(const QUrl &checksumUrl, bool fromCdn) {
    QNetworkRequest request(checksumUrl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    const auto index = m_loaderInstall.listJobs.size();
    m_loaderInstall.listJobs.append(RequestBudget::ControlGet::start(
        this, loaderNetworkManager(), request, 8000,
        [this, index, checksumUrl, fromCdn](QNetworkReply *reply, const QString &) {
            m_loaderInstall.listJobs[index] = nullptr;
            if (reply) reply->deleteLater();
            if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingInstallerToken) return;
            QString sha1;
            if (reply && reply->error() == QNetworkReply::NoError && reply->url() == checksumUrl &&
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 &&
                !reply->property(RequestBudget::kBodyTooLargeProperty).toBool() &&
                !reply->property(RequestBudget::kDeadlineExpiredProperty).toBool() &&
                reply->bytesAvailable() <= 1024) {
                sha1 = LoaderMeta::installerSha1(reply->readAll(), m_loaderInstall.installerFileName);
            }
            if (sha1.isEmpty() && fromCdn) {
                emit loaderInstallMessage(tr("NeoForge 镜像校验信息不可用，正在向官方源查询…"));
                if (m_loaderInstall.phase == LoaderInstall::Phase::FetchingInstallerToken)
                    requestInstallerChecksum(QUrl(m_loaderInstall.installerUrl + QStringLiteral(".sha1")), false);
                return;
            }
            if (sha1.isEmpty()) {
                qWarning() << "Installer SHA-1 unavailable; official download only:"
                           << checksumUrl.host() << "http="
                           << (reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0)
                           << "error=" << (reply ? int(reply->error()) : -1)
                           << "timeout=" << (reply && reply->property(RequestBudget::kDeadlineExpiredProperty).toBool());
            }
            downloadInstallerJar(sha1);
        }, 1024, 2));
}

void VersionManager::downloadInstallerJar(const QString &expectedSha1) {
    beginOwnBatch();
    // phase 放在 beginBatch() **之后**设：那个函数在"上一批还没收尾就又开一批"那条异常
    // 支路里会替上一批收尾、并发一次 allDownloadsFinished（见它的实现），那一次不该被
    // 当成「安装器下好了」。正常路径上调用方前面已经用 isBusy() 挡过，走不到那条支路；
    // 顺序仍然按这个摆（先清场、再进相位）。
    m_loaderInstall.phase = LoaderInstall::Phase::WaitingInstallerJar;
    // 无可信摘要时只从官方重新下载。取得摘要后，镜像响应和旧缓存都须逐字节校验。
    const QString officialUrl = m_loaderInstall.installerUrl;
    m_loaderInstall.installerSha1 = expectedSha1;
    if (expectedSha1.isEmpty()) {
        downloadManager->downloadFile(officialUrl, m_loaderInstall.installerPath,
                                      {}, -1, VerifyMode::AlwaysDownload);
    } else {
        // NeoForge 用官方坐标登记作业，下载器在实际入队时按镜像状态选源，重试时重新选择。
        const QString installerUrl = m_loaderInstall.kind == LoaderKind::NeoForge
                                         ? officialUrl : downloadManager->endpoint(officialUrl);
        downloadManager->downloadFile(installerUrl, m_loaderInstall.installerPath,
                                      expectedSha1, -1, VerifyMode::SizeAndSha1, officialUrl);
    }
    endOwnBatch();
}

bool VersionManager::retryInstallerDownloadAlternate() {
    if (m_loaderInstall.kind != LoaderKind::Forge || m_loaderInstall.retriedAltCoordinate) {
        return false;
    }
    const QString alt = LoaderMeta::forgeInstallerUrlAlternate(m_loaderInstall.gameVersion,
                                                              m_loaderInstall.loaderVersion);
    if (alt.isEmpty() || alt == m_loaderInstall.installerUrl) {
        return false;
    }
    m_loaderInstall.retriedAltCoordinate = true;
    // 文件名是从地址最后一段切的、两种坐标的文件名不一样（`...11.15.1.2318-installer.jar`
    // vs `...11.15.1.2318-1.8.9-installer.jar`），所以这三样都得跟着换 —— 只换地址会让
    // 下载落到上一轮那个名字上，装完核对时对不上。
    m_loaderInstall.installerUrl = alt;
    m_loaderInstall.installerFileName = alt.section(QLatin1Char('/'), -1);
    m_loaderInstall.installerPath = AppPaths::installerCacheDir() + QLatin1Char('/') +
                                    m_loaderInstall.installerFileName;
    emit loaderInstallMessage(
        tr("未在常规位置找到 %1 %2 安装器，正在尝试旧版下载地址…")
            .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
    startInstallerDownload();
    return true;
}

bool VersionManager::ensureLauncherProfiles(const QString &minecraftDir, bool *createdOut,
                                            QString *errorOut) {
    if (createdOut != nullptr) {
        *createdOut = false;
    }
    const QString path =
        minecraftDir + QLatin1Char('/') + LoaderMeta::launcherProfilesFileName();
    if (QFile::exists(path)) {
        // 已经有就**一个字都不动**：这个文件是原版启动器和 PCL 都在写的东西，里面可能
        // 是用户真正的启动器档案。安装器会往里面**加**一条 profile，加完照样是有用的；
        // 我们覆盖它就是把人家的东西弄丢。
        return true;
    }

    QDir().mkpath(minecraftDir);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorOut != nullptr) {
            *errorOut = tr("无法在游戏目录中创建 %2 安装器所需的 %1：%3")
                            .arg(LoaderMeta::launcherProfilesFileName(),
                                 m_loaderInstall.loaderName, file.errorString());
        }
        return false;
    }
    file.write(LoaderMeta::minimalLauncherProfiles());
    if (!file.commit()) {
        if (errorOut != nullptr) {
            *errorOut = tr("%2 的安装器需要游戏目录中的 %1，但无法创建此文件（%3）。")
                            .arg(LoaderMeta::launcherProfilesFileName(),
                                 m_loaderInstall.loaderName, file.errorString());
        }
        return false;
    }
    if (createdOut != nullptr) {
        *createdOut = true;
    }
    return true;
}

VersionManager::InstallerOptions VersionManager::parseInstallerHelp(const QString &helpText) {
    InstallerOptions options;
    options.probed = true;
    // 只做"整段里有没有这个串"的判断：两个安装器的选项名互不包含（实测 1.8.9 那份帮助
    // 545 B、`--installClient` 和 `--mirror` 一个都没有；NeoForge 26.2 那份 2572 B、两个都有），
    // 不需要更细的解析 —— 真要按行解析 joptsimple 的排版反而更容易被下一个版本改坏。
    options.supportsInstallClient = helpText.contains(QStringLiteral("--installClient"));
    options.supportsMirror = helpText.contains(QStringLiteral("--mirror"));
    static const QRegularExpression offline(QStringLiteral(R"((?:^|\s)--offline(?:\s|$))"));
    options.supportsOffline = offline.match(helpText).hasMatch();
    return options;
}

QStringList VersionManager::forgeInstallerArguments(const QString &installerPath,
                                                    const QString &targetDir,
                                                    const QString &mavenRoot,
                                                    bool supportsMirror) {
    // `--installClient` 后面那个目录**必须**给：不给的话安装器会落到 user.home/.minecraft
    // （这台机器上是 C:\Users\User\.minecraft），装到一个用户根本不知道的地方去。
    QStringList args{QStringLiteral("-jar"), installerPath, QStringLiteral("--installClient"),
                     targetDir};
    // 把安装器**自己**那条下载路钉到一个明确的根上。不给它这个参数时它不去官方 maven，
    // 而是按内置的第三方镜像列表挑（本机挑中 creeperhost）：实测慢一倍（48 个库 61 秒 vs
    // 30 秒），而且那条连接一坏它就把整次安装判死 —— 的 Forge 1.20.1 就是这样
    // 死在 `org.ow2.asm:asm:9.6` 上的。所以**两种源模式都要给**：
    // * 镜像模式 → BMCLAPI 的 /maven/；
    // * 官方模式 → 加载器自己的官方 maven 根（见 LoaderMeta::forgeMavenRoot() 那一节）。
    // 它只对库生效 —— 原版那几个库（libraries.minecraft.net）它照旧走自己那条路。
    // 探到它不认 `--mirror`（老安装器）就**不能给**：joptsimple 把不认识的选项当致命错误，
    // 当场退出码 1。宁可这一条路慢一点，也不能让整个安装死在"多给了一个参数"上。
    if (!mavenRoot.isEmpty() && supportsMirror) {
        args << QStringLiteral("--mirror") << mavenRoot;
    }
    return args;
}

QStringList VersionManager::installerArgumentsWithClasspath(
    const QString &installerPath, const QString &classpathAddon,
    const QStringList &baseArguments) {
    if (classpathAddon.isEmpty() || baseArguments.size() < 4 ||
        baseArguments.at(0) != QLatin1String("-jar") ||
        baseArguments.at(2) != QLatin1String("--installClient")) {
        return baseArguments;
    }
    QStringList arguments{
        QStringLiteral("-cp"),
        installerPath + QDir::listSeparator() + classpathAddon,
        QStringLiteral("net.minecraftforge.installer.SimpleInstaller")};
    // 前两项是 `-jar <installer>`；从第 3 项起才是 `--installClient <目录>` 和
    // `--mirror <根>`。切 `mid(4)` 会把 `--installClient <目录>` 整段丢掉，安装器
    // 就退回图形界面并去 `%APPDATA%/.minecraft` 找 launcher profile。
    arguments.append(baseArguments.mid(2));
    return arguments;
}

bool VersionManager::switchInstallerSource() {
    // 老安装器没有 --mirror，换根没有意义；已经切过一次也不再绕圈。
    if (m_loaderInstall.neoOffline || RegionPolicy::restricted() || m_installerSourceSwitched ||
        !m_installerOptions.supportsMirror ||
        m_loaderInstall.kind == LoaderKind::OptiFine) {
        return false;
    }
    m_installerSourceSwitched = true;
    m_installerSourceOverrideSet = true;
    m_installerUseMirrorSource = !m_installerCurrentSourceIsMirror;
    if (installerProcess != nullptr) {
        installerProcess->setProperty("wtfmlStallRestartPending", false);
    }
    emit loaderInstallMessage(
        m_installerUseMirrorSource
            ? tr("安装器的下载源没有响应，改用镜像源重试…")
            : tr("安装器的镜像源没有响应，改用官方源重试…"));
    return true;
}

void VersionManager::runInstaller() {
    // Linux 移植：OptiFine 的隔离依赖 Windows 对 APPDATA 的处理。Linux 保留拒绝路径，直到建立等效的隔离目录。
    const bool optifine = m_loaderInstall.kind == LoaderKind::OptiFine;

// NOTE: OptiFine 靠换 APPDATA 指向隔离工作区，这一招**只在 Windows 上成立**。安装器按
// os.name 分支算游戏目录：Windows 走 `%APPDATA%/.minecraft`，Linux 走 `user.home/.minecraft`
// —— 后者改环境变量改不动，它会跑到用户真实的 ~/.minecraft 里动手。那种平台上宁可不装。
// Linux 移植：此处明确区分 Windows 和其他平台，移植时核对非 Windows 的行为及回退。
#ifndef Q_OS_WIN
    if (optifine) {
        failLoaderInstall(tr("OptiFine 的安装器需要 Windows 的 APPDATA 目录，当前平台暂不支持此安装方式。"));
        return;
    }
#endif

    const QString program = m_loaderInstall.javaPath.isEmpty() ? QStringLiteral("java")
                                                               : m_loaderInstall.javaPath;
    // 只有"看着像路径"的时候才判它在不在盘上。裸名字（`java`）走的是 PATH 查找，而
    // QFileInfo("java").exists() 一定返回 false —— 拿它当判据会把"设置里没指定、但 PATH
    // 上有 java"这种情况误杀，而那正是这条路的默认情形（javaPath 传空就是这么来的）。
    const bool looksLikePath = program.contains(QLatin1Char('/')) ||
                               program.contains(QLatin1Char('\\'));
    if (looksLikePath && !QFileInfo::exists(program)) {
        failLoaderInstall(tr("未找到 Java 可执行文件（%1），无法启动 %2 的安装器。\n请在「设置」中指定 Java，"
                             "或确保系统 PATH 中包含 java。")
                              .arg(program, m_loaderInstall.loaderName));
        return;
    }

    if (installerProcess == nullptr) {
        installerProcess = new QProcess(this);
        connect(installerProcess, &QProcess::readyReadStandardOutput, this,
                [this] { onInstallerOutput(); });
        connect(installerProcess, &QProcess::readyReadStandardError, this,
                [this] { onInstallerOutput(); });
        connect(installerProcess, &QProcess::errorOccurred, this,
                [this](QProcess::ProcessError code) { onInstallerError(static_cast<int>(code)); });
        connect(installerProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, [this](int exitCode, QProcess::ExitStatus status) {
                    onInstallerFinished(exitCode, status != QProcess::NormalExit);
                });
        installerTimer = new QTimer(this);
        installerTimer->setInterval(kInstallerTickMs);
        installerTimer->setTimerType(Qt::PreciseTimer);
        connect(installerTimer, &QTimer::timeout, this, &VersionManager::onInstallerTick);
    }

    // 这一次用的 Java 存成成员：探完 `--help` 之后还要用同一份起真正的安装。
    // 隔离工作区在确认要跑外部安装器时（startInstallerProcess）统一建立，老 Forge 走自装不会建工作区。
    m_installerProgram = program;
    m_installerTargetDir.clear();
    m_installerOptions = InstallerOptions();

    // 先探一次安装器的命令行开关（只有 Forge/NeoForge 探：OptiFine 那个入口是类名，
    // 压根没有 `--help` 这回事）。
    if (!optifine) {
        probeInstallerOptions();
        return;
    }
    startInstallerProcess();
}

void VersionManager::probeInstallerOptions() {
    m_probeOutput.clear();
    m_installerClock.start();
    // phase 要在 start() **之前**设：进程起不来时 errorOccurred 会回来，那条路要靠
    // phase 认出"这次是探针"（见 onInstallerError）。
    m_loaderInstall.phase = LoaderInstall::Phase::ProbingInstallerOptions;
    emit loaderInstallMessage(tr("正在检查 %1 安装器支持的命令行选项…")
                                  .arg(m_loaderInstall.loaderName));

    if (m_loaderInstall.phase != LoaderInstall::Phase::ProbingInstallerOptions) return;
    if (m_loaderInstall.neoOffline) {
        // 没有远端摘要时，只允许官方重新下载的字节作为后续两次核对的基准。
        const QString sha1 = fileSha1Hex(m_loaderInstall.installerPath);
        if (sha1.isEmpty() || (!m_loaderInstall.installerSha1.isEmpty() &&
                               sha1 != m_loaderInstall.installerSha1)) {
            failLoaderInstall(tr("NeoForge 安装器文件已更改，请重试。"));
            return;
        }
        m_loaderInstall.installerSha1 = sha1;
    }
    installerProcess->setProgram(m_installerProgram);
    installerProcess->setArguments({QStringLiteral("-jar"), m_loaderInstall.installerPath,
                                    QStringLiteral("--help")});
    // 环境用**系统的**：探针不该带 OptiFine 那个换过 APPDATA 的环境（那条路本来也不探）。
    installerProcess->setProcessEnvironment(QProcessEnvironment::systemEnvironment());
    // 工作目录挑安装器 jar 自己所在的那个目录（versions/.wtfml/cache/installers/）：老安装器起来会往 cwd
    // 里写一个 `<jar 名>.log`，扔在缓存目录里比扔进用户的游戏目录干净。
    installerProcess->setWorkingDirectory(
        QFileInfo(m_loaderInstall.installerPath).absolutePath());
    installerProcess->setProperty("wtfmlLastOutputMs", 0);
    installerProcess->start();
    installerTimer->start();
}

void VersionManager::onProbeFinished(int exitCode, bool crashed) {
    if (installerTimer != nullptr) {
        installerTimer->stop();
    }
    onInstallerOutput();  // 收尾前把剩下的输出读干净（这一相位下它读进 m_probeOutput）

    const QString help = QString::fromLocal8Bit(m_probeOutput);
    if (crashed || exitCode != 0 || help.trimmed().isEmpty()) {
        // 探不出来（起不来 / 超时被杀 / 一声不吭）：按"宁可信其有"往下走，让真正那一次
        // 安装去撞南墙、报它自己的错 —— 探针是为了少一次莫名其妙的报错，不能反过来变成
        // 新的把能装的版本拦下来的关。
        m_installerOptions = InstallerOptions();
        qWarning() << "Installer option probe inconclusive: exit" << exitCode << "crashed" << crashed
                   << installerOutputTail(m_probeOutput);
    } else {
        m_installerOptions = parseInstallerHelp(help);
        qDebug() << "Installer options:" << m_installerOptions.probed
                 << m_installerOptions.supportsInstallClient << m_installerOptions.supportsMirror;
    }

    if (m_loaderInstall.neoOffline &&
        (!m_installerOptions.supportsInstallClient || !m_installerOptions.supportsOffline)) {
        failLoaderInstall(tr("此 NeoForge 安装器不支持离线安装。请更换加载器版本或在下载设置中选择官方源。"));
        return;
    }
    if (!m_installerOptions.supportsInstallClient) {
        // 老安装器把"装客户端"做成了图形界面（不给参数就弹窗等人点），命令行里没有这条路。
        // 别在这儿判死刑 —— 那个年代的安装器把自己该做的事全写在自己 jar 里那份
        // install_profile.json 里了，照着它装**既不用开它的界面、也不用起 JVM**。
        // 也不能报"本启动器替你点不了"让用户去找别的启动器：一台只有本启动器的新电脑上，
        // 默认挑的那个「稳定版」（1.12.2 就是 2847）永远装不上。见 LegacyForgeInstall.hpp 文件头。
        startLegacySelfInstall();
        return;
    }

    if (!m_loaderInstall.neoOffline && m_installerOptions.probed && !m_installerOptions.supportsMirror &&
        downloadManager->mirrorPreferred()) {
        emit loaderInstallMessage(tr("安装器不支持 --mirror，将从官方源下载其依赖。启动器负责的下载仍使用当前镜像。"));
    }
    if (!prefetchNeoForgeInstallerLibraries()) startInstallerProcess();
}

bool VersionManager::prefetchNeoForgeInstallerLibraries() {
    if (m_loaderInstall.kind != LoaderKind::NeoForge) return false;
    if (m_loaderInstall.neoOffline && fileSha1Hex(m_loaderInstall.installerPath) != m_loaderInstall.installerSha1) {
        failLoaderInstall(tr("NeoForge 安装器文件已更改，请重试。"));
        return true;
    }
    const auto readProfile = [this](const QString &name) {
        QByteArray contents;
        if (ZipUtil::readEntry(m_loaderInstall.installerPath, name, &contents, nullptr,
                               QString(), 16LL * 1024 * 1024) != ZipUtil::EntryStatus::Ok)
            return QJsonObject();
        return QJsonDocument::fromJson(contents).object();
    };
    // 扁平安装没有 versions/<原版>；只用本次取到的原版清单。
    const auto plan = NeoForgeInstall::inputs(readProfile(QStringLiteral("install_profile.json")),
                                               readProfile(QStringLiteral("version.json")),
                                               m_loaderInstall.vanillaJson, m_loaderInstall.gameVersion,
                                               m_loaderInstall.loaderId);
    if (!plan.valid) {
        if (!m_loaderInstall.neoOffline) return false;
        failLoaderInstall(tr("无法核对 NeoForge 客户端安装清单或映射信息。请检查游戏与加载器版本。"));
        return true;
    }

    m_loaderInstall.patchedClient = plan.patched;
    m_loaderInstall.mappingSha1 = plan.mappings.sha1;
    // 两种预取模式都会向共享库写文件。补丁虽由安装器生成，也在入队前检查它的最终落点。
    const QString root = resolvedLibraryRoot(AppPaths::libraryDir());
    if (!safeLibraryDestination(root, plan.patched)) {
        failLoaderInstall(tr("NeoForge 依赖路径超出了运行库目录，已停止安装。"));
        return true;
    }
    for (const auto &file : plan.libraries) {
        if (!safeLibraryDestination(root, file.path)) {
            failLoaderInstall(tr("NeoForge 依赖路径超出了运行库目录，已停止安装。"));
            return true;
        }
    }
    const auto count = plan.libraries.size() + (plan.mappings.valid() ? 1 : 0);
    beginOwnBatch();
    m_loaderInstall.phase = LoaderInstall::Phase::PrefetchingInstallerLibraries;
    m_installerClock.start();
    installerTimer->start();
    emit loaderInstallMessage(tr("正在下载并校验 NeoForge 依赖（%1 个文件）…").arg(count));
    if (m_loaderInstall.phase != LoaderInstall::Phase::PrefetchingInstallerLibraries) return true;

    if (plan.mappings.valid()) {
        const auto &file = plan.mappings;
        const QString cache = AppPaths::installerCacheDir() + QStringLiteral("/mappings/") + file.sha1;
        const QString url = m_loaderInstall.neoOffline
                                ? DownloadManager::mirrorBase() + QUrl(file.url).path() : file.url;
        downloadManager->downloadFile(url, cache, file.sha1, file.size, VerifyMode::SizeAndSha1,
                                      url == file.url ? QString() : file.url);
    }
    for (const auto &file : plan.libraries) {
        if (m_loaderInstall.phase != LoaderInstall::Phase::PrefetchingInstallerLibraries) return true;
        // NeoForge Maven 路由由下载器按原坐标重建。Mojang / Forge 的库走已有镜像规则。
        const bool neo = file.url.startsWith(LoaderMeta::neoForgeMavenRoot());
        const QString url = neo ? file.url : downloadManager->endpoint(file.url);
        downloadManager->downloadFile(url, QDir(root).filePath(file.path), file.sha1.toLower(), file.size,
                                      VerifyMode::SizeAndSha1, url == file.url ? QString() : file.url);
    }
    endOwnBatch();
    return true;
}

// ---------------------------------------------------------------------------
// 老 Forge（那个年代的安装器没有命令行安装这条路）：照它自己那份安装说明装
// ---------------------------------------------------------------------------
//
// 为什么走这条路、以及它自己那三条实测结论（universal jar 不能带 url、没有 url 的库往
// Mojang 猜、原版已经带上的要丢掉）全在 LegacyForgeInstall.hpp 的文件头里。
//
// 这里只做"接线"那一半：从安装器 jar 里读出安装说明和那颗 universal jar、落盘摆好，剩下
// 的两段复用既有的路 —— 先补原版（WaitingParentJson → WaitingParentFiles），再下加载器
// 自己那几个库（startLoaderFiles()）。

void VersionManager::startLegacySelfInstall() {
    m_loaderInstall.legacySelfInstall = true;
    emit loaderInstallMessage(
        tr("%1 %2 安装器仅提供图形客户端安装入口。启动器将根据 JAR 中的 install_profile.json 安装客户端文件。")
            .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));

    if (!m_loaderInstall.vanillaJson.isEmpty()) {
        m_loaderInstall.phase = LoaderInstall::Phase::WritingLegacyProfile;
        deferLoaderStep(LoaderInstall::Phase::WritingLegacyProfile,
                        [this] { writeLegacyProfile(m_loaderInstall.vanillaJson); });
        return;
    }
    // 原版 json 有两个用处：安装说明里那些"没有 url、但原版自己已经带着"的库要靠它认出来
    //（认出来就不用重下），以及"这份版本基于哪个原版"要和它核对一遍。
    // 兜底：若内存中没有原版 json，再拉一次。
    m_loaderInstall.phase = LoaderInstall::Phase::WaitingParentJson;
    fetchVersionDetails(m_loaderInstall.gameVersion);
}

void VersionManager::writeLegacyProfile(const QJsonObject &parentJson) {
    // 认不出来时的那句话：**别**把"读不懂它的说明"说成"这个版本装不了"—— 前者的药是
    // 换一份安装器 / 修 jar，后者是去找别的启动器。两颗参数各用一次（同一个编号写两遍
    // 会被 arg 全部替换， 那个 %1 的坑就在旁边）。
    const auto failWithProblem = [this](const QString &reason) {
        const QString namedVersion =
            m_loaderInstall.loaderName + QLatin1Char(' ') + m_loaderInstall.gameVersion;
        failLoaderInstall(
            tr("无法根据 %1 %2 的 install_profile.json 安装客户端：%3\n请检查 %4 的格式和完整性。\n可在原版启动器或 PCL 中安装 %5，再由本启动器识别。")
                .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion, reason,
                     m_loaderInstall.installerFileName, namedVersion));
    };

    // 两个条目都从 versions/.wtfml/cache/installers/ 下那份安装器 jar 里读（只读，不动别的任何东西）。
    QByteArray profileBytes;
    QString error;
    const QString readWhat = tr("读取 %1 的安装说明").arg(m_loaderInstall.installerFileName);
    const ZipUtil::EntryStatus profileStatus = ZipUtil::readEntry(
        m_loaderInstall.installerPath, QStringLiteral("install_profile.json"), &profileBytes,
        &error, readWhat);
    if (profileStatus != ZipUtil::EntryStatus::Ok) {
        // NotFound 那一档 errorOut 是空的（没有细节可给）—— 自己说一句。
        failWithProblem(profileStatus == ZipUtil::EntryStatus::NotFound
                            ? tr("jar 中无 install_profile.json")
                            : error);
        return;
    }

    const LegacyForgeInstall::Plan plan = LegacyForgeInstall::planFromInstallProfile(
        profileBytes, parentJson, m_loaderInstall.loaderId);
    if (!plan.ok) {
        using LegacyForgeInstall::Problem;
        QString reason;
        switch (plan.problem) {
        case Problem::NotJson:
            reason = tr("该文件不是有效的 JSON（已损坏）");
            break;
        case Problem::ModernProfile:
            reason = tr("安装器中缺少 install 或 versionInfo 字段。此格式应通过安装器的命令行安装。");
            break;
        case Problem::MissingInstall:
            reason = tr("install 字段缺少 %1").arg(plan.detail);
            break;
        case Problem::UnknownPath:
            reason = tr("install.path「%1」无法生成安全的 maven 路径").arg(plan.detail);
            break;
        case Problem::NoParent:
            reason = tr("继承字段 inheritsFrom 和 install.minecraft 均为空，无法确定原版游戏版本");
            break;
        case Problem::NoLibraries:
            reason = tr("其库表为空");
            break;
        case Problem::None:
            break;
        }
        failWithProblem(reason);
        return;
    }

    // 说明书说要基于的原版，必须就是我们正要装的那个 —— 不是的话，照着它写出来的 json 会
    // 指向一个我们**没下过**的原版（启动时那一句 NoClassDefFoundError 就是这么来的）。
    // 实测两份 profile 里都是同一个值，这一条是防"哪天上游改了"。
    if (plan.inheritsFrom != m_loaderInstall.gameVersion) {
        failWithProblem(tr("安装包声明的原版版本为「%1」，所选版本为「%2」")
                            .arg(plan.inheritsFrom, m_loaderInstall.gameVersion));
        return;
    }

    // 它 jar 里那颗 universal jar（真实安装器会把它摆进 libraries/，我们照摆）。
    // 上限 64 MiB（R11）：老版本 Forge 的 universal jar 有十几 MB，而默认重载的上限
    // （16 MiB）对它是紧的；64 MiB 既装得下真货，也挡得住"同名条目是个几 GB 的炸弹"。
    QByteArray universal;
    const ZipUtil::EntryStatus universalStatus = ZipUtil::readEntry(
        m_loaderInstall.installerPath, plan.universalEntry, &universal, &error,
        tr("读取 %1 中的 %2").arg(m_loaderInstall.installerFileName, plan.universalEntry),
        64LL * 1024 * 1024);
    if (universalStatus != ZipUtil::EntryStatus::Ok) {
        failWithProblem(universalStatus == ZipUtil::EntryStatus::NotFound
                            ? tr("jar 中无 %1").arg(plan.universalEntry)
                            : error);
        return;
    }

    // 摆到 libraries/<它自己的 maven 坐标算出来的位置>。这份 json 里那颗库是**只有 name、
    // 没有 url** 的写法（见 LegacyForgeInstall.hpp），所以它不会被下载 —— 就是在等这一份。
    const QString universalTarget =
        AppPaths::libraryDir() + QLatin1Char('/') + plan.universalLibraryPath;
    if (!QDir().mkpath(QFileInfo(universalTarget).absolutePath())) {
        failWithProblem(tr("创建目录失败：%1").arg(QFileInfo(universalTarget).absolutePath()));
        return;
    }
    {
        // QSaveFile：和版本 json 那边同一个理由 —— 半截的 jar 留在 libraries/ 里，症状是
        // 启动时一个莫名其妙的类找不到，而"装"的那一步一路绿灯。
        QSaveFile file(universalTarget);
        if (!file.open(QIODevice::WriteOnly)) {
            failWithProblem(tr("无法写入 %1（%2）").arg(universalTarget, file.errorString()));
            return;
        }
        file.write(universal);
        if (!file.commit()) {
            failWithProblem(tr("写入 %1 失败（%2）").arg(universalTarget, file.errorString()));
            return;
        }
    }

    // 仅在内存中保存老 Forge profile，不向 versions/<loaderId>/ 落盘；
    // 原版客户端与资源已在 WaitingParentBefore 阶段就绪，此处只补齐加载器自身运行库，
    // 下完后与 vanillaJson 扁平合并写入目标目录。
    m_loaderInstall.loaderJson = plan.versionJson;

    emit loaderInstallMessage(
        tr("已解析 %1 %2 的版本清单（%3 项运行库，其中 %4 项由原版提供）。正在补齐加载器运行库…")
            .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion)
            .arg(plan.versionJson.value(QStringLiteral("libraries")).toArray().size())
            .arg(plan.droppedFromParent));

    // 切换批次时从下一轮事件循环开始，避开当前元数据回调。
    m_loaderInstall.phase = LoaderInstall::Phase::WaitingLoaderFiles;
    deferLoaderStep(LoaderInstall::Phase::WaitingLoaderFiles, [this] {
        startLegacyLoaderLibraryBatch(m_loaderInstall.loaderJson);
    });
}

void VersionManager::startInstallerProcess() {
    // Linux 移植：OptiFine 的隔离依赖 Windows 对 APPDATA 的处理。Linux 保留拒绝路径，直到建立等效的隔离目录。
    const bool optifine = m_loaderInstall.kind == LoaderKind::OptiFine;

    QString workError;
    if (!prepareLoaderWorkDir(&workError)) {
        failLoaderInstall(workError);
        return;
    }
    m_installerTargetDir = loaderWorkMinecraftDir();

    // 仅把这一份已核对的资源加到 classpath，不能把可写的共享缓存作为类目录。
    QString mappingRoot;
    if (!m_loaderInstall.mappingSha1.isEmpty()) {
        const QString cache = AppPaths::installerCacheDir() + QStringLiteral("/mappings/") +
                              m_loaderInstall.mappingSha1;
        mappingRoot = loaderWorkRoot() + QStringLiteral("/resources");
        const QString path = QDir(mappingRoot).filePath(NeoForgeInstall::mappingPath(m_loaderInstall.gameVersion));
        if (mappingRoot.contains(QDir::listSeparator()) ||
            !QDir().mkpath(QFileInfo(path).absolutePath()) ||
            (!QFileInfo::exists(path) && !QFile::copy(cache, path)) ||
            fileSha1Hex(path) != m_loaderInstall.mappingSha1) {
            failLoaderInstall(tr("无法在隔离工作区准备已校验的客户端映射。"));
            return;
        }
    }

    m_installerOutput.clear();
    m_installerTicks = 0;
    m_installerClock.start();

    // phase 要在 start() **之前**设：进程起不来时 errorOccurred 会回来，那条路要靠
    // phase 认出"这次是安装器的事"。
    m_loaderInstall.phase = LoaderInstall::Phase::RunningInstaller;
    if (m_loaderInstall.neoOffline) {
        emit loaderInstallMessage(tr("正在离线安装 NeoForge %1 并生成客户端补丁…")
                                      .arg(m_loaderInstall.loaderVersion));
    } else if (optifine) {
        emit loaderInstallMessage(
            tr("正在运行 %1 %2 的安装器…（安装器本身为图形程序，此处使用其无界面入口；此步骤耗时最长："
               "需将原版客户端 jar 复制到新版本目录，并放置两个库）")
                .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
    } else {
        emit loaderInstallMessage(
            tr("正在运行 %1 %2 的安装器…（此步骤耗时最长：需下载十余个库，并对原版客户端 jar 打两遍补丁）")
                .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion));
    }

    if (m_loaderInstall.phase != LoaderInstall::Phase::RunningInstaller) return;
    // 预取可能耗时数分钟。运行前重新核对，避免执行期间被替换的共享缓存文件。
    if (m_loaderInstall.neoOffline && (m_loaderInstall.installerSha1.isEmpty() ||
        fileSha1Hex(m_loaderInstall.installerPath) != m_loaderInstall.installerSha1)) {
        failLoaderInstall(tr("NeoForge 安装器文件已更改，请重试。"));
        return;
    }

    // program 和 arguments 都是**常驻**的（和下面那个环境一样）：`start()` 不带参数走的
    // 就是上一次设的那个 program。所以这条路每次都得把它设一遍 —— 漏了它的症状是
    // "安装器起不来（那个 Java 进程没能启动）"，因为 QProcess 拿着一个空 program 去 start。
    // （探 `--help` 那一次也是同一个 QProcess：它的 program/arguments 就是在这儿被覆盖掉的。）
    installerProcess->setProgram(m_installerProgram);

    // 环境**每次都显式设一遍**，不是"只在 OptiFine 时设"：QProcess 的环境是常驻的
    // （set 一次之后每次 start 都用它），OptiFine 那条路换过 APPDATA 之后不还原的话，下一次
    // 装 Forge/NeoForge 会把 APPDATA 指到一个**已经删掉的**临时目录上。
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    if (optifine) {
        // 只有 Windows 能走到这里（上面那道守卫）。
        //
        // * 入口是 `optifine.Installer`：jar 的 Main-Class 是 `optifine.InstallerFrame`
        // （Swing 窗口，headless 下当场 HeadlessException），真正的无界面入口是前者，
        // 而且**一个参数都不用给**（版本号它自己从自己那份 jar 里读）。
        // * -Djava.awt.headless=true 是**必须**的：它出错时会弹一个框等人点，不设这个的话
        // 进程永不退出，只能等我们那个半小时的超时把它杀掉。
        // * APPDATA 指到隔离工作区根目录：它只认这一个地方，命令行里给目录它看都不看。
        env.insert(QStringLiteral("APPDATA"), loaderWorkRoot());
        installerProcess->setArguments({QStringLiteral("-Djava.awt.headless=true"),
                                        QStringLiteral("-cp"), m_loaderInstall.installerPath,
                                        QStringLiteral("optifine.Installer")});
    } else {
        // 和原版启动器一样的调用方式。命令行本体在 forgeInstallerArguments() 里（是个纯
        // 函数，`--mirror` 那一条就是靠它被钉住的，见 verify 的 V6c）。
        // 传的是 mirrorPreferred() 而不是 useMirror()：镜像正被降级时**不能**再把安装器
        // 拨到它那边去 —— 降级的判据是"这条链子慢到 10 秒给不出 64 KB"，和走的是哪条
        // 路由无关（maven 那一支实测快，但真慢起来也不该硬塞）。
        // 但**官方模式不是"不给 --mirror"**：不给它就会去 creeperhost（见函数里那条 ★）。
        m_installerCurrentSourceIsMirror = m_installerSourceOverrideSet
                                               ? m_installerUseMirrorSource
                                               : downloadManager->mirrorPreferred();
        const QString mavenRoot =
            m_installerCurrentSourceIsMirror
                ? DownloadManager::mirrorMavenRootUrl()
                : (m_loaderInstall.kind == LoaderKind::NeoForge ? LoaderMeta::neoForgeMavenRoot()
                                                                : LoaderMeta::forgeMavenRoot());
        QStringList arguments = forgeInstallerArguments(
            m_loaderInstall.installerPath, m_installerTargetDir, mavenRoot,
            !m_loaderInstall.neoOffline && m_installerOptions.supportsMirror);
        if (m_loaderInstall.neoOffline) arguments << QStringLiteral("--offline");
        if (!mappingRoot.isEmpty())
            arguments = installerArgumentsWithClasspath(m_loaderInstall.installerPath, mappingRoot, arguments);
        installerProcess->setArguments(arguments);
    }
    installerProcess->setProcessEnvironment(env);
    installerProcess->setWorkingDirectory(m_installerTargetDir);
    installerProcess->setProperty("wtfmlLastOutputMs", 0);
    installerProcess->start();
    installerTimer->start();
}

void VersionManager::onInstallerOutput() {
    if (installerProcess == nullptr) {
        return;
    }
    // 两个通道都读、都往一个缓冲区里放：安装器的诊断信息 stdout 和 stderr 都有，
    // 而我们要的只是"最后那几行说了什么"。混在一起的代价是万一两者交替写、行会交错，
    // 那种情况下报出来的诊断仍然够用。
    //
    // 探 `--help` 那一次是**同一个** QProcess，输出分流到另一个缓冲区（见 m_probeOutput）。
    QByteArray *sink = m_loaderInstall.phase == LoaderInstall::Phase::ProbingInstallerOptions
                           ? &m_probeOutput
                           : &m_installerOutput;
    const QByteArray standardOutput = installerProcess->readAllStandardOutput();
    const QByteArray standardError = installerProcess->readAllStandardError();
    if (!standardOutput.isEmpty() || !standardError.isEmpty()) {
        // 卡死看门狗（onInstallerTick）就问这一个时刻：有字节出来 = 它还活着。
        installerProcess->setProperty("wtfmlLastOutputMs", m_installerClock.elapsed());
    }
    *sink += standardOutput;
    *sink += standardError;
    if (sink->size() > kInstallerOutputKeepBytes) {
        *sink = sink->right(kInstallerOutputKeepBytes);
    }
}

QString VersionManager::installerLastOutputLine() const {
    const QStringList lines = installerOutputLines(m_installerOutput);
    for (int i = lines.size() - 1; i >= 0; --i) {
        const QString line = lines.at(i).trimmed();
        if (!line.isEmpty()) {
            return line;
        }
    }
    return QString();
}

void VersionManager::onInstallerTick() {
    const qint64 elapsed = m_installerClock.elapsed();
    if (m_loaderInstall.phase == LoaderInstall::Phase::PrefetchingInstallerLibraries) {
        const int timeout = m_loaderInstall.neoOffline ? kNeoForgeOfflinePrefetchMs : kNeoForgeAttemptTimeoutMs;
        if (elapsed >= timeout) {
            installerTimer->stop();
            cancelOwnBatch();
            failLoaderInstall(tr("NeoForge 依赖下载达到 %1 秒上限，已停止。已下载的依赖会保留。")
                                  .arg(timeout / 1000));
        }
        return;
    }
    if (m_loaderInstall.phase == LoaderInstall::Phase::ProbingInstallerOptions) {
        if (elapsed >= kInstallerProbeTimeoutMs) {
            // 探针挂住了（它本该打一段帮助就退出）：杀掉它，**不报错** —— finished 那一路会
            // 把结论落成"宁可信其有"然后接着跑真正的安装（见 onProbeFinished）。
            qWarning() << "Installer option probe timed out, going with permissive defaults";
            installerProcess->kill();
        }
        return;
    }
    if (m_loaderInstall.phase != LoaderInstall::Phase::RunningInstaller) {
        return;
    }
    if (m_loaderInstall.kind == LoaderKind::NeoForge && !m_loaderInstall.neoOffline &&
        elapsed >= kNeoForgeAttemptTimeoutMs) {
        if (switchInstallerSource()) {
            installerProcess->setProperty("wtfmlStallRestarts", 1);
            installerProcess->setProperty("wtfmlStallRestartPending", true);
            installerTimer->stop();
            installerProcess->kill();
            return;
        }
        abortInstaller(tr("NeoForge 安装器达到 %1 秒上限，已停止。已下载的依赖会保留。\n最后输出：%2")
                           .arg(kNeoForgeAttemptTimeoutMs / 1000)
                           .arg(installerLastOutputLine()));
        return;
    }

    // 先看"还活不活"，再看"跑了多久"：前者是真正的卡死（死连接），后者只是慢。
    const qint64 lastOutput = installerProcess->property("wtfmlLastOutputMs").toLongLong();
    const qint64 silentMs = elapsed - lastOutput;
    if (!m_loaderInstall.neoOffline && silentMs >= kInstallerStallTimeoutMs) {
        const QString last = installerLastOutputLine();
        const int restarts = installerProcess->property("wtfmlStallRestarts").toInt();
        // 卡住的第一反应不是原样重起，而是换一条下载源；老安装器没有 --mirror 时
        // 仍保留原来的“同源重起一次”，两条源都不动才结束。
        if (restarts < 1 && (switchInstallerSource() || !m_installerOptions.supportsMirror)) {
            installerProcess->setProperty("wtfmlStallRestarts", restarts + 1);
            installerProcess->setProperty("wtfmlStallRestartPending", true);
            qWarning() << "Installer produced no output for" << silentMs / 1000
                       << "seconds; switching source and restarting once. Last line:" << last;
            installerTimer->stop();
            installerProcess->kill();
        } else {
            abortInstaller(tr("%1 安装器连续 %2 秒未输出，切换下载源后仍未完成，已停止安装。\n最后输出：%3\n请检查网络后重试。若仍失败，可提供安装日志。")
                               .arg(m_loaderInstall.loaderName)
                               .arg(silentMs / 1000)
                               .arg(last));
        }
        return;
    }

    if (elapsed >= kInstallerTimeoutMs) {
        if (m_loaderInstall.neoOffline) {
            abortInstaller(tr("NeoForge 离线安装超过 %1 分钟，已停止。最后输出：%2")
                               .arg(elapsed / 60000).arg(installerLastOutputLine()));
            return;
        }
        if (switchInstallerSource()) {
            // 和卡死重启走同一条收尾：kill 之后由 finished 统一排下一趟。
            installerProcess->setProperty("wtfmlStallRestarts", 1);
            installerProcess->setProperty("wtfmlStallRestartPending", true);
            installerTimer->stop();
            installerProcess->kill();
            return;
        }
        abortInstaller(tr("%1 的安装器运行超过 %2 分钟，已停止。\n安装器的最后一条输出：%3\n网络连接超时。请稍后重试，或在反复失败时导出日志。")
                           .arg(m_loaderInstall.loaderName)
                           .arg(elapsed / 60000)
                           .arg(installerLastOutputLine()));
        return;
    }

    if (++m_installerTicks % kInstallerHeartbeatSeconds != 0) {
        return;
    }
    // 心跳，不是进度：说清"还活着"和"它现在在干什么"，但绝不逐行转安装器的输出。
    const QString last = installerLastOutputLine();
    emit loaderInstallMessage(last.isEmpty()
                                  ? tr("%1 安装器已运行 %2 秒…")
                                        .arg(m_loaderInstall.loaderName)
                                        .arg(elapsed / 1000)
                                  : tr("%1 的安装器仍在运行（%2 秒）：%3")
                                        .arg(m_loaderInstall.loaderName)
                                        .arg(elapsed / 1000)
                                        .arg(last));
}

void VersionManager::onInstallerError(int processError) {
    const bool probing = m_loaderInstall.phase == LoaderInstall::Phase::ProbingInstallerOptions;
    if (!probing && m_loaderInstall.phase != LoaderInstall::Phase::RunningInstaller) return;
    // FailedToStart 是唯一**不会**跟着一个 finished 信号的错误（进程压根没起来），
    // 所以要在这里收尾。别的（Crashed / Timedout）都会走到 finished。
    if (static_cast<QProcess::ProcessError>(processError) != QProcess::FailedToStart) {
        return;
    }
    // 镜像模式的探针若未启动，不能跳过清单检查和预取直接启动 Java。
    if (probing && !m_loaderInstall.neoOffline) {
        if (installerTimer != nullptr) installerTimer->stop();
        m_installerOptions = InstallerOptions();
        startInstallerProcess();
        return;
    }
    abortInstaller(tr("无法启动 %1 安装器的 Java 进程。\n请在「设置」中选择可用的 Java 后重试。")
                       .arg(m_loaderInstall.loaderName) +
                   ProcessPathLimit::tooLongHint({m_installerProgram, m_installerTargetDir}));
}

void VersionManager::abortInstaller(const QString &reason) {
    if (installerTimer != nullptr) {
        installerTimer->stop();
    }
    // 先把 phase 挪开**再**杀：kill() 会让那个进程的 finished 回来，而它一进
    // onInstallerFinished 就会看到 phase 还是 RunningInstaller —— 于是又收一次尾
    // （两个完成信号，UI 那边第二个会把刚恢复的界面再按一次）。挪开之后那条被守卫挡掉。
    m_loaderInstall.phase = LoaderInstall::Phase::Idle;
    if (installerProcess != nullptr && installerProcess->state() != QProcess::NotRunning) {
        installerProcess->kill();
        installerProcess->waitForFinished(5000);
    }
    failLoaderInstall(reason);
}

void VersionManager::onInstallerFinished(int exitCode, bool crashed) {
    if (m_loaderInstall.phase == LoaderInstall::Phase::ProbingInstallerOptions) {
        onProbeFinished(exitCode, crashed);
        return;
    }
    // 超时那一路已经收过尾了（见 abortInstaller）：这里只认还走在 RunningInstaller 上的。
    if (m_loaderInstall.phase != LoaderInstall::Phase::RunningInstaller) {
        return;
    }
    // 卡死看门狗杀掉的那一发**不算失败**：重起安装器，已经下好的库它自己会认。
    if (installerProcess->property("wtfmlStallRestartPending").toBool()) {
        installerProcess->setProperty("wtfmlStallRestartPending", false);
        if (installerTimer != nullptr) {
            installerTimer->stop();
        }
        onInstallerOutput();  // 被杀之前最后那点输出也读干净
        deferLoaderStep(LoaderInstall::Phase::RunningInstaller, [this] { startInstallerProcess(); });
        return;
    }
    if (installerTimer != nullptr) {
        installerTimer->stop();
    }
    onInstallerOutput();  // 收尾前把剩下的输出读干净，失败报告才有东西可报

    const QString name = m_loaderInstall.loaderName;
    const QString version = m_loaderInstall.loaderVersion;

    // 一些旧 Forge 安装器遇到过期 Java 证书仍返回 0；只有没有成功产物时才恢复。
    // 仅更换本次安装器 JVM，不修改全局/实例游戏 Java，不关闭 TLS 校验，最多恢复一次。
    const QString workMcDir = loaderWorkMinecraftDir();
    const QString id = m_loaderInstall.loaderId;
    const QString producedJsonPath =
        id.isEmpty() ? QString()
                     : workMcDir + QStringLiteral("/versions/") + id + QLatin1Char('/') + id +
                           QStringLiteral(".json");
    const bool badCertificate = InstallerFailure::certificateFailure(m_installerOutput);
    const bool missingProfile = producedJsonPath.isEmpty() || !QFileInfo::exists(producedJsonPath);
    if (!m_loaderInstall.neoOffline && !crashed && badCertificate && (exitCode != 0 || missingProfile)) {
        QString replacement, reason;
        if (!installerProcess->property("wtfmlCertificateRetried").toBool() &&
            GlobalJavaSettings::installerJavaFor(17, m_installerProgram, &replacement, &reason) &&
            !replacement.isEmpty() && replacement.compare(m_installerProgram, Qt::CaseInsensitive) != 0) {
            installerProcess->setProperty("wtfmlCertificateRetried", true);
            m_loaderInstall.javaPath = replacement;
            emit loaderInstallMessage(tr("安装器使用的 Java 无法验证 HTTPS 证书，正在改用本机较新的 Java 重试：%1。游戏仍使用原来配置的 Java，证书校验保持开启。")
                                          .arg(replacement));
            deferLoaderStep(LoaderInstall::Phase::RunningInstaller, [this] { runInstaller(); });
            return;
        }
        failLoaderInstall(tr("%1 %2 安装失败：安装器使用的 Java 无法验证 HTTPS 证书。请更新该 Java 的证书库，或为安装器选择证书正常的较新 Java；不要关闭 HTTPS 证书校验。\n当前安装器 Java：%3\n%4")
                              .arg(name, version, m_installerProgram, installerOutputTail(m_installerOutput)));
        return;
    }

    if (crashed) {
        failLoaderInstall(tr("%1 %2 的安装器被强制结束（非自行退出）。\n其最后输出：\n%3")
                              .arg(name, version, installerOutputTail(m_installerOutput)));
        return;
    }
    if (exitCode != 0) {
        // 安装器自己退出 1 也可能是它那条下载源已经坏了；和卡死一样，给另一条源一次机会。
        if (switchInstallerSource()) {
            deferLoaderStep(LoaderInstall::Phase::RunningInstaller, [this] { startInstallerProcess(); });
            return;
        }
        failLoaderInstall(tr("%1 %2 安装失败，安装器退出码为 %3。\n安装器的最后一条输出：\n%4")
                              .arg(name, version)
                              .arg(exitCode)
                              .arg(installerOutputTail(m_installerOutput)));
        return;
    }

    // OptiFine 的版本目录由安装器命名，统一在 adoptOptifineProducts() 中识别、校验、同步库并扁平落盘。
    if (m_loaderInstall.kind == LoaderKind::OptiFine) {
        adoptOptifineProducts();
        return;
    }

    // 退出码 0 仍须在隔离工作区内核对产物 JSON，再同步 libraries 并扁平落盘到目标目录。
    const QJsonObject produced = readVersionJsonAt(producedJsonPath);
    if (produced.isEmpty()) {
        failLoaderInstall(tr("%1 %2 的安装器已运行结束（退出码 0），但工作区 %3 中未出现 %4，无法定位安装产物。"
                             "\n其最后输出：\n%5")
                              .arg(name, version, workMcDir + QStringLiteral("/versions/") + id,
                                   id + QStringLiteral(".json"),
                                   installerOutputTail(m_installerOutput)));
        return;
    }
    const LoaderMeta::ProfileCheck check =
        LoaderMeta::checkInstallerResult(produced, m_loaderInstall.gameVersion, id);
    if (!check.ok()) {
        if (check.problem == LoaderMeta::ProfileProblem::BadId) {
            failLoaderInstall(tr("%1 %2 生成的版本 ID 为「%3」，预期为「%4」，未登记为已安装。")
                                  .arg(name, version, check.id, id));
            return;
        }
        failLoaderInstall(tr("%1 %2 生成的版本基于「%3」，与所选的「%4」不一致，未登记为已安装。")
                              .arg(name, version, check.parent, m_loaderInstall.gameVersion));
        return;
    }

    const QString workLibs = workMcDir + QStringLiteral("/libraries");
    if (m_loaderInstall.neoOffline) {
        const QString relative = QStringLiteral("libraries/") + m_loaderInstall.patchedClient;
        const QFileInfo patched(QDir(workMcDir).filePath(relative));
        if (!safeLibraryDestination(workMcDir, relative) ||
            !patched.isFile() || patched.size() <= 0) {
            failLoaderInstall(tr("NeoForge 未生成客户端补丁文件，安装已停止。"));
            return;
        }
    }
    if (QDir(workLibs).exists() && !syncLibrariesInto(workLibs, AppPaths::libraryDir())) {
        failLoaderInstall(tr("无法将 %1 %2 生成的运行库同步至共享目录（%3），安装已取消。")
                              .arg(name, version, AppPaths::libraryDir()));
        return;
    }

    QString writeError;
    if (!writeFlattenedLoaderJson(produced, &writeError)) {
        failLoaderInstall(tr("无法保存 %1 %2 的版本清单：%3").arg(name, version, writeError));
        return;
    }

    finishLoaderInstall(true, tr("%1 %2 安装完成（%3）。")
                                  .arg(name, version, m_loaderInstall.effectiveTargetId()));
}

// ---------------------------------------------------------------------------
// OptiFine：跑它自己的安装器（无界面入口 + 换 APPDATA + 对着临时目录装）
// ---------------------------------------------------------------------------
//
// * 它的安装器**不认命令行给的目录**（参数整个丢掉，只从 APPDATA 算）→ 换子进程的
// APPDATA、让它对着一个临时目录装，装完把产物搬回真游戏目录。真游戏目录从头到尾没被
// 它碰过 —— 这比"用目录联接把假目录指过去"稳得多：那一条路要在用户的真目录上做删除，
// 错一步就是把人家的 .minecraft 删了。
// * 它**要拿原版的客户端 jar 当输入** → 所以是"先补原版、再跑安装器"（Forge/NeoForge
// 正好相反：先跑安装器、最后才补原版）。
// * 它的版本目录名**我们算不出来**（安装器按自己那份 jar 里的版本号拼的）→ 装完去盘上认。

void VersionManager::fetchOptifineVersionList() {
    requestOptifineVersionList(downloadManager->mirrorPreferred(), !RegionPolicy::restricted());
}

void VersionManager::requestOptifineVersionList(bool fromMirror, bool canRetry) {
    const QUrl url(fromMirror ? LoaderMeta::optifineMirrorListUrl(m_loaderInstall.gameVersion)
                              : LoaderMeta::optifineDownloadsPageUrl());
    QNetworkRequest request(url);
    const auto index = m_loaderInstall.listJobs.size();
    m_loaderInstall.listJobs.append(RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this, index, fromMirror, canRetry](QNetworkReply *reply, const QString &jobError) {
            m_loaderInstall.listJobs[index] = nullptr;
            onOptifineVersionListReply(reply, fromMirror, canRetry, jobError);
        }));
}

void VersionManager::onOptifineVersionListReply(QNetworkReply *reply, bool fromMirror, bool canRetry,
                                                const QString &jobError) {
    if (reply != nullptr) {
        reply->deleteLater();
    }
    // 状态已经换过（上一次失败收了尾、或者用户又点了一次）：这份回复没人要了。
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingInstallerList) {
        return;
    }

    const QByteArray body = reply != nullptr && reply->isOpen() ? reply->readAll() : QByteArray();
    if (reply == nullptr || reply->error() != QNetworkReply::NoError) {
        if (canRetry) {
            requestOptifineVersionList(!fromMirror, false);
            return;
        }
        failLoaderInstall(tr("无法获取 %1 %2 的版本表（%3）。请检查网络后重试。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion,
                                   replyReason(reply, jobError)));
        return;
    }

    LoaderMeta::OptiFinePick pick;
    if (fromMirror) {
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
        if (!doc.isArray()) {
            if (canRetry) {
                requestOptifineVersionList(false, false);
                return;
            }
            failLoaderInstall(tr("OptiFine 的版本表无法解析（%1）。").arg(parseError.errorString()));
            return;
        }
        pick = LoaderMeta::pickOptifineFromMirror(doc.array(), m_loaderInstall.gameVersion,
                                                  m_loaderInstall.channel);
    } else {
        pick = LoaderMeta::pickOptifineFromDownloadsPage(QString::fromUtf8(body),
                                                         m_loaderInstall.gameVersion,
                                                         m_loaderInstall.channel);
    }

    if (!pick.ok()) {
        if (canRetry) {
            requestOptifineVersionList(!fromMirror, false);
            return;
        }
        // 和另外三条一样：这不是网络问题，也**不能**退回"装原版"。NOTE: 到了这一步就只剩
        // "**稳定档**上一条正式版都没有"这一种可能（预览版在「最新版」那一档也会列、也装，
        // 所以官方页那一节里只有预览版的情况在那一档是能装下去的）—— 那句提示得把
        // 退路指出来，不能说"预览版不装"。
        // NOTE: 这句话里**不引界面那两行的原文** —— 数据层不认识 ui/MainWindowUI.hpp
        // （那一层依赖是单向的），引一次就等于为了五个字把两层拧在一起。
        failLoaderInstall(
            tr("%1 暂无支持 %2 的稳定版。可在列表中选择包含预览版的最新版本。")
                .arg(m_loaderInstall.loaderName, m_loaderInstall.gameVersion));
        return;
    }

    // "这个版本叫什么"只有 LoaderMeta::optifineEditionFromFile() 那一处切法，官方/镜像两条路
    // 都得是同一个值（那是要写进 wtfml.meta 的东西）。
    const QString edition =
        LoaderMeta::optifineEditionFromFile(m_loaderInstall.gameVersion, pick.fileName);

    // 挑中预览版时 `stable` 那一栏是 false（见 LoaderMeta::isOptifinePreviewFile），
    // 于是这句说明会写成"稳定那一档……退回了最新的那个"—— 那正是官方页上那一节只有预览版
    // 的情况，是真话。两个源共用这一句，只有"哪一条"那半句分源（两份数据的挑法不一样）。
    emit loaderInstallMessage(
        tr("已选择 %1 %2（%3）。")
            .arg(m_loaderInstall.loaderName, edition,
                 m_loaderInstall.channel == LoaderMeta::LoaderChannel::Newest
                     ? (LoaderMeta::isOptifinePreviewFile(pick.fileName)
                            ? tr("所选最新版本为预览版")
                            : tr("最新版本（含预览版）"))
                     : pickChannelDetail(m_loaderInstall.channel,
                                         !LoaderMeta::isOptifinePreviewFile(pick.fileName))));

    adoptOptifineEdition(edition);
}

// OptiFine 未提供独立摘要。版本表仍按下载源选择，安装器只从官网获取。
void VersionManager::adoptOptifineEdition(const QString &edition) {
    m_loaderInstall.loaderVersion = edition;
    m_loaderInstall.installerFileName =
        LoaderMeta::optifineInstallerFileName(m_loaderInstall.gameVersion, edition);
    if (!LoaderMeta::isSafeJarFileName(m_loaderInstall.installerFileName)) {
        failLoaderInstall(tr("未找到 %1 版本 %2 的下载地址。请选择其他版本。")
                              .arg(m_loaderInstall.loaderName, edition));
        return;
    }
    m_loaderInstall.phase = LoaderInstall::Phase::FetchingInstallerToken;
    emit loaderInstallMessage(tr("正在获取 %1 %2 下载地址…")
                                  .arg(m_loaderInstall.loaderName, edition));
    fetchOptifineDownloadToken();
}

void VersionManager::fetchOptifineDownloadToken() {
    const QUrl url(LoaderMeta::optifineAdPageUrl(m_loaderInstall.installerFileName));
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    const auto index = m_loaderInstall.listJobs.size();
    m_loaderInstall.listJobs.append(RequestBudget::ControlGet::start(this, loaderNetworkManager(), request, 30000,
        [this, index](QNetworkReply *reply, const QString &jobError) {
            m_loaderInstall.listJobs[index] = nullptr;
            onOptifineDownloadTokenReply(reply, jobError);
        }));
}

void VersionManager::onOptifineDownloadTokenReply(QNetworkReply *reply, const QString &jobError) {
    if (reply != nullptr) {
        reply->deleteLater();
    }
    if (m_loaderInstall.phase != LoaderInstall::Phase::FetchingInstallerToken) {
        return;
    }

    const QByteArray body = reply != nullptr && reply->isOpen() ? reply->readAll() : QByteArray();
    if (reply == nullptr || reply->error() != QNetworkReply::NoError) {
        failLoaderInstall(tr("无法获取 %1 %2 的下载地址（%3）。请检查网络后重试。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.loaderVersion,
                                   replyReason(reply, jobError)));
        return;
    }

    const QString url = LoaderMeta::optifineJarUrlFromAdPage(QString::fromUtf8(body),
                                                             m_loaderInstall.installerFileName);
    if (url.isEmpty()) {
        // 抠不出来就**不猜**：宁可报"拿不到下载地址"，也不给用户下一个不知道是什么的文件。
        failLoaderInstall(tr("未能在 %1 官网找到 %2 的下载地址，请稍后重试。")
                              .arg(m_loaderInstall.loaderName, m_loaderInstall.installerFileName));
        return;
    }

    m_loaderInstall.installerUrl = url;
    deferLoaderStep(LoaderInstall::Phase::FetchingInstallerToken,
                    [this] { prepareInstallerParent(); });
}

void VersionManager::prepareInstallerParent() {
    // 外部安装器会直接读取原版客户端。先走启动器的校验下载，修复上次中断留下的半截 JAR。
    m_loaderInstall.preparingInstallerParent = true;
    startParentOrLoaderFiles();
}

QString VersionManager::loaderWorkRoot() const { return m_loaderWorkDir; }

QString VersionManager::loaderWorkMinecraftDir() const {
    return m_loaderWorkDir.isEmpty() ? QString() : m_loaderWorkDir + QStringLiteral("/.minecraft");
}

QString VersionManager::loaderStagingClientJarPath() const {
    const QString targetId = m_loaderInstall.effectiveTargetId();
    const QString targetDir = m_loaderInstall.effectiveTargetDir();
    if (!targetId.isEmpty() && !targetDir.isEmpty()) {
        return targetDir + QLatin1Char('/') + targetId + QStringLiteral(".jar");
    }
    return m_loaderWorkDir.isEmpty() ? QString() : m_loaderWorkDir + QStringLiteral("/client.jar");
}

void VersionManager::cleanupLoaderWorkDir() {
    // NOTE: 删不掉（比如子进程还占着文件）只记一条警告、不当安装失败。
    const QString dir = m_loaderWorkDir;
    m_loaderWorkDir.clear();
    m_loaderInstall.workDir.clear();
    if (!dir.isEmpty()) {
        if (!removeWorkDirSafely(AppPaths::loaderWorkRootDir(), dir)) {
            qWarning() << "Could not remove loader work dir" << dir;
        }
    }
    if (m_loaderWorkLock) {
        m_loaderWorkLock->unlock();
        m_loaderWorkLock.reset();
    }
}

bool VersionManager::prepareLoaderWorkDir(QString *errorOut) {
    const QString baseRoot = AppPaths::loaderWorkRootDir();
    cleanupStaleWorkDirs(baseRoot);

    const QFileInfo baseInfo(baseRoot);
    if (baseInfo.isSymLink() || baseInfo.isJunction()) {
        if (errorOut != nullptr) {
            *errorOut = tr("工作区根目录 %1 是链接，拒绝创建安装器工作区。")
                            .arg(QDir::toNativeSeparators(baseRoot));
        }
        return false;
    }
    if (!QDir().mkpath(baseRoot)) {
        if (errorOut != nullptr) {
            *errorOut = tr("无法创建安装器工作区根目录 %1。")
                            .arg(QDir::toNativeSeparators(baseRoot));
        }
        return false;
    }

    if (m_loaderWorkDir.isEmpty() || !QFileInfo(m_loaderWorkDir).isDir()) {
        const QString uuid = newInstanceId();
        auto lock = std::make_unique<QLockFile>(baseRoot + QLatin1Char('/') + uuid +
                                                QStringLiteral(".lock"));
        lock->setStaleLockTime(0);
        if (!lock->tryLock()) {
            if (errorOut != nullptr) {
                *errorOut = tr("无法锁定安装器工作区 %1。").arg(uuid);
            }
            return false;
        }
        const QString dir = baseRoot + QLatin1Char('/') + uuid;
        if (!QDir().mkpath(dir)) {
            lock->unlock();
            if (errorOut != nullptr) {
                *errorOut = tr("无法创建安装器工作区 %1。").arg(QDir::toNativeSeparators(dir));
            }
            return false;
        }
        m_loaderWorkDir = dir;
        m_loaderWorkLock = std::move(lock);
        m_loaderInstall.workDir = dir;
    }

    const QString workMc = loaderWorkMinecraftDir();
    if (!ensureLauncherProfiles(workMc, nullptr, errorOut)) {
        return false;
    }

    const QString parent = m_loaderInstall.gameVersion;
    const QString destVersionDir = workMc + QStringLiteral("/versions/") + parent;
    if (!QDir().mkpath(destVersionDir) || !QDir().mkpath(workMc + QStringLiteral("/libraries"))) {
        if (errorOut != nullptr) {
            *errorOut = tr("无法创建隔离工作区目录 versions/%1。").arg(parent);
        }
        return false;
    }

    if (m_loaderInstall.vanillaJson.isEmpty()) {
        if (errorOut != nullptr) {
            *errorOut = tr("缺少原版 %1 的版本清单，无法准备安装器工作区。").arg(parent);
        }
        return false;
    }
    if (!writeVersionJson(parent, destVersionDir, m_loaderInstall.vanillaJson, errorOut)) {
        return false;
    }

    // 安装器要的两样**输入**是原版的版本 json 和客户端 jar。OptiFine 把那份 jar 原样抄进新
    // 版本目录当"这个版本的客户端 jar"，安装器按 `versions/<原版>/<原版>.jar` 这个约定去找。
    const QString srcJar = loaderStagingClientJarPath();
    const QString destJar = destVersionDir + QLatin1Char('/') + parent + QStringLiteral(".jar");
    if (srcJar.isEmpty() || !QFileInfo(srcJar).isFile()) {
        if (errorOut != nullptr) {
            *errorOut = tr("原版 %1 的客户端 JAR 未就绪，无法启动安装器。").arg(parent);
        }
        return false;
    }
    if (!QFileInfo::exists(destJar)) {
        QString matErr;
        if (LocalFileReuse::materialize(srcJar, destJar, QString(), false, nullptr,
                                        /*allowHardLink=*/true, &matErr) ==
            LocalFileReuse::Method::None) {
            if (errorOut != nullptr) {
                *errorOut = tr("准备隔离工作区客户端 JAR 失败：%1").arg(matErr);
            }
            return false;
        }
    }

    // 仅对 install_profile.json / version.json / 原版 json 中带 SHA-1 的不可变运行库做同卷硬链接
    // （跨卷自动退回复制，绝不使用 junction），让安装器复用已有共享库且不污染共享目录。
    if (m_loaderInstall.kind != LoaderKind::OptiFine && !m_loaderInstall.installerPath.isEmpty()) {
        QList<QJsonArray> libArrays;
        libArrays.append(m_loaderInstall.vanillaJson.value(QStringLiteral("libraries")).toArray());
        for (const QString &entry :
             {QStringLiteral("install_profile.json"), QStringLiteral("version.json")}) {
            QByteArray bytes;
            if (ZipUtil::readEntry(m_loaderInstall.installerPath, entry, &bytes, nullptr,
                                   QString(), 16LL * 1024 * 1024) == ZipUtil::EntryStatus::Ok) {
                const QJsonDocument doc = QJsonDocument::fromJson(bytes);
                if (doc.isObject()) {
                    libArrays.append(doc.object().value(QStringLiteral("libraries")).toArray());
                }
            }
        }
        const QString sharedLibRoot = AppPaths::libraryDir();
        const QString workLibRoot = workMc + QStringLiteral("/libraries");
        for (const QJsonArray &libs : libArrays) {
            for (const QJsonValue &val : libs) {
                const LibraryRules::Artifact artifact = LibraryRules::artifactFor(val.toObject());
                if (!artifact.hasPath() || artifact.sha1.isEmpty()) {
                    continue;
                }
                const QString workPath = workLibRoot + QLatin1Char('/') + artifact.path;
                if (QFileInfo::exists(workPath)) {
                    continue;
                }
                const QString sharedPath = sharedLibRoot + QLatin1Char('/') + artifact.path;
                const QFileInfo sharedInfo(sharedPath);
                if (!sharedInfo.exists() || !sharedInfo.isFile() || sharedInfo.isSymLink() ||
                    sharedInfo.isJunction()) {
                    continue;
                }
                if (artifact.size > 0 && sharedInfo.size() != artifact.size) {
                    continue;
                }
                if (fileSha1Hex(sharedPath).compare(artifact.sha1, Qt::CaseInsensitive) != 0) {
                    continue;
                }
                LocalFileReuse::materialize(sharedPath, workPath, QString(), false, nullptr,
                                            /*allowHardLink=*/true);
            }
        }
    }

    return true;
}

void VersionManager::adoptOptifineProducts() {
    const QString name = m_loaderInstall.loaderName;
    const QString version = m_loaderInstall.loaderVersion;
    const QString prefix = m_loaderInstall.gameVersion + QStringLiteral("-OptiFine_");

    // 1. 认它装到哪去了。隔离工作区里我们只放了一份原版，所以 versions/ 底下多出来的
    // 那一个目录就是安装器生成的。
    const QString workMcDir = loaderWorkMinecraftDir();
    const QString versionsRoot = workMcDir + QStringLiteral("/versions");
    QString id;
    const QFileInfoList entries =
        QDir(versionsRoot).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &entry : entries) {
        if (entry.fileName() == m_loaderInstall.gameVersion) {
            continue;  // 我们自己放进去的原版
        }
        if (!id.isEmpty()) {
            failLoaderInstall(tr("%1 安装器在工作区生成多个版本（%2、%3），无法确定安装目标。\n最后输出：\n%4")
                                  .arg(name, id, entry.fileName(),
                                       installerOutputTail(m_installerOutput)));
            return;
        }
        id = entry.fileName();
    }
    if (id.isEmpty()) {
        failLoaderInstall(tr("%1 %2 的安装器已结束（退出码 0），但工作区中未新增版本目录，无法定位安装产物。\n安装器输出：\n%3")
                              .arg(name, version, installerOutputTail(m_installerOutput)));
        return;
    }

    // 2. 核对目录名格式。
    if (!LoaderMeta::isSafeVersionId(id) || !id.startsWith(prefix)) {
        failLoaderInstall(tr("%1 %2 的安装器生成了「%3」，不符合「%4…」的命名格式，未将其识别为已安装版本。")
                              .arg(name, version, id, prefix));
        return;
    }

    // 3. 核对工作区里的版本 json。
    // 从工作区直接读盘，不经过内存缓存（缓存里的东西和这次安装无关）。
    const QJsonObject produced = readVersionJsonAt(workMcDir +
                                                   QStringLiteral("/versions/") + id +
                                                   QLatin1Char('/') + id +
                                                   QStringLiteral(".json"));
    if (produced.isEmpty()) {
        failLoaderInstall(tr("%1 %2 的安装器生成了目录 %3，但其中无 %4.json，未安装。")
                              .arg(name, version, id, id));
        return;
    }
    const LoaderMeta::ProfileCheck check =
        LoaderMeta::checkInstallerResult(produced, m_loaderInstall.gameVersion, id);
    if (!check.ok()) {
        if (check.problem == LoaderMeta::ProfileProblem::BadId) {
            failLoaderInstall(tr("%1 %2 生成的版本 ID 为「%3」，与目录名「%4」不一致，安装已取消。")
                                  .arg(name, version, check.id, id));
            return;
        }
        failLoaderInstall(tr("%1 %2 生成的版本基于「%3」，与所选的「%4」不一致，未安装。")
                              .arg(name, version, check.parent, m_loaderInstall.gameVersion));
        return;
    }

    // 4. 先校验并同步运行库回共享 libraries/（不同覆盖、相同跳过、永不删除）。
    // **先核对、后搬**：上面任何一条不过，共享目录和实例目录里一个字节都不会多出来。
    // 而且**先搬库、后写版本 json**：那份 json 里的两个库既没有 `url` 也没有 `downloads`，
    // 只能从本机 `libraries/` 里满足。版本 json 一落盘这个版本就"存在"了，库先搬的话，
    // 中途失败留下的只是一份谁都看不见的库。
    const QString tmpOptifineLibs = workMcDir + QStringLiteral("/libraries/optifine");
    if (!QDir(tmpOptifineLibs).exists()) {
        failLoaderInstall(tr("%1 %2 生成的版本缺少运行库（工作区中无 %3），无法启动，未安装。")
                              .arg(name, version, tmpOptifineLibs));
        return;
    }
    if (!syncLibrariesInto(workMcDir + QStringLiteral("/libraries"), AppPaths::libraryDir())) {
        failLoaderInstall(tr("无法将 %1 %2 的库（libraries/optifine/）同步至游戏目录（%3），安装已取消。")
                              .arg(name, version, AppPaths::libraryDir()));
        return;
    }

    // 5. 确定真实版本号并写入目标目录（扁平 json + 客户端 jar）。
    m_loaderInstall.loaderId = id;
    m_loaderInstall.loaderVersion = id.mid(prefix.size());

    if (m_loaderInstall.targetId.isEmpty()) {
        const QString stagedJar = m_loaderWorkDir + QStringLiteral("/client.jar");
        const QString destJar = m_loaderInstall.effectiveTargetDir() + QLatin1Char('/') +
                                m_loaderInstall.effectiveTargetId() + QStringLiteral(".jar");
        if (!QDir().mkpath(m_loaderInstall.effectiveTargetDir()) ||
            !copyFileReplacing(stagedJar, destJar)) {
            failLoaderInstall(tr("无法将客户端 JAR 写入 %1。").arg(destJar));
            return;
        }
    }

    QString writeError;
    if (!writeFlattenedLoaderJson(produced, &writeError)) {
        failLoaderInstall(tr("无法保存 %1 %2 的版本清单：%3").arg(name, version, writeError));
        return;
    }

    finishLoaderInstall(true, tr("%1 %2 安装完成（%3）。")
                                  .arg(name, m_loaderInstall.loaderVersion,
                                       m_loaderInstall.effectiveTargetId()));
}

void VersionManager::finishLoaderInstall(bool success, const QString &message) {
    // 回收隔离工作区（成功与失败均清）。
    cleanupLoaderWorkDir();

    // 先把要用的字段取出来：reset() 会把它们清掉。
    const QString loaderName = m_loaderInstall.loaderName;
    const QString loaderVersion = m_loaderInstall.loaderVersion;
    const QString targetId = m_loaderInstall.effectiveTargetId();
    const QString targetDir = m_loaderInstall.effectiveTargetDir();
    const QString reportId = m_loaderInstall.reportId();
    const bool writeMeta = m_loaderInstall.writeMetaOnFinish;
    const LoaderKind kind = m_loaderInstall.kind;
    const bool legacySelfInstall = m_loaderInstall.legacySelfInstall;

    if (success) {
        if (writeMeta) {
            writeLoaderMeta();
        }
        if (!targetId.isEmpty() &&
            QDir::cleanPath(targetDir).compare(QDir::cleanPath(AppPaths::versionDir(targetId)),
                                               Qt::CaseInsensitive) == 0) {
            // 装出去的这份 json 是**新的**：在这之前读到的任何缓存（合并结果那张表尤其）
            // 都是旧的，留着会让"刚装好的版本"用回装之前的样子启动。
            versionJsons.remove(targetId);
            mergedVersionJsons.remove(targetId);
        }
    }

    // 这一次安装是**整合包导入的第一步**：这里不发终态信号 —— 发了界面会先弹一句"已就绪"、
    // 按钮中途解禁，而导入那边还有上百个模组要下。成功就接着走导入的下一步，失败就把整件事
    // 按失败收掉（那句原因正是加载器这边给的）。
    if (m_modpackInstall.active() &&
        m_modpackInstall.phase == ModpackInstall::Phase::InstallingLoader) {
        m_loaderInstall.reset();
        if (!success) {
            failModpackImport(tr("%1 安装失败，整合包未导入。%2").arg(loaderName, message));
            return;
        }
        m_modpackInstall.loaderId = reportId;
        emit modpackImportMessage(tr("%1 %2 已安装，正在写入实例文件…")
                                      .arg(loaderName, loaderVersion));
        // 排到下一轮：这里可能还在上一批下载的信号栈里。
        deferNextStep([this] { startModpackFiles(); });
        return;
    }

    // 这一次加载器安装属于"装一个**带名字的实例**"：终态信号报**用户起的那个名字**
    //（他等的是那个），由 finishNamedInstance() / failNamedInstance() 发唯一那一个。
    if (m_namedInstance.active() && m_namedInstance.phase == NamedInstance::Phase::WaitingLoader) {
        m_loaderInstall.reset();
        if (!success) {
            failNamedInstance(tr("实例安装失败：%1 %2 未能安装。%3")
                                  .arg(loaderName, loaderVersion, message));
            return;
        }
        m_namedInstance.parentId = reportId;
        // 暂存核心沿用就绪提示。普通实例正文由 finishNamedInstance() 生成，
        // Fabric、Quilt 和旧版 Forge 的下载批次统计作为补充。
        const bool batchDetail = kind == LoaderKind::Fabric || kind == LoaderKind::Quilt ||
                                 legacySelfInstall;
        const QString summary =
            m_namedInstance.stagedCore
                ? tr("%1 %2 已就绪。%3").arg(loaderName, loaderVersion, message)
                : (batchDetail ? message : QString());
        finishNamedInstance(loaderName, loaderVersion, summary);
        return;
    }

    m_loaderInstall.reset();
    emit versionDownloadFinished(
        reportId, success,
        success ? tr("%1 %2 已就绪。%3").arg(loaderName, loaderVersion, message)
                : tr("%1 %2 安装失败。%3").arg(loaderName, loaderVersion, message));
}

void VersionManager::writeLoaderMeta() {
    const QString targetId = m_loaderInstall.effectiveTargetId();
    if (targetId.isEmpty()) {
        return;
    }
    QJsonObject fields;
    fields[QStringLiteral("realVersion")] = m_loaderInstall.gameVersion;
    fields[QStringLiteral("loaderName")] = m_loaderInstall.loaderName;
    fields[QStringLiteral("loaderVersion")] = m_loaderInstall.loaderVersion;
    if (instanceId(targetId).isEmpty()) {
        fields[kInstanceIdField] = newInstanceId();
    }

    // NOTE: 版本本身已经装好了、能启动 —— 写不进 meta 只是"显示名少一段"，
    // 所以这不是失败。但也不能不说（用户会发现名字不对）。
    QString error;
    if (!updateVersionMeta(targetId, fields, &error)) {
        qWarning() << "Failed to write wtfml.meta for" << targetId << ":" << error;
        emit loaderInstallMessage(tr("安装已完成，但无法保存 wtfml.meta（%1）。显示的版本名称将缺少「%2 %3」。")
                                      .arg(error, m_loaderInstall.loaderName,
                                           m_loaderInstall.loaderVersion));
    }
}

void VersionManager::failLoaderInstall(const QString &reason) {
    if (installerTimer != nullptr) installerTimer->stop();
    // 不管是哪一步失败的，隔离工作区都该回收。
    cleanupLoaderWorkDir();

    const QString reportId = m_loaderInstall.reportId();
    qWarning() << "Loader install failed for" << reportId << ":" << reason;

    // 这一次加载器安装是**整合包导入的第一步**（不是用户单独要装加载器）：整件事到这里
    // 就是失败了，收尾只能走 failModpackImport() —— 它会把加载器那半截一起收掉，而且发的
    // 是**实例名**（用户等的是那个名字）。
    //
    // NOTE: 这一支**必须**和 finishLoaderInstall 那边一样收掉导入状态，后果不是"少一句话"
    // 而是**永久卡死**：m_modpackInstall 会一直停在 InstallingLoader 相位上，而它正是
    // "谁不能开局"的判据 —— importModpack() / downloadResourceFiles() /
    // installNamedVanilla() / installNamedLoader() 四道闸全看它。用户此后导入不了
    // 整合包、装不了实例、下不了模组，只能重启；同时这一路发出去的终态信号带的是
    // **加载器目录名**，而 MainWindow 那边只认实例名，那个实例于是永远点不动。
    // 加载器安装失败的理由很多（安装器退出码非 0、产物核对不过、版本表拉不到、
    // 找不到 Java、安装器下不下来…），任何一条都会踩到这里。
    if (m_modpackInstall.active() &&
        m_modpackInstall.phase == ModpackInstall::Phase::InstallingLoader) {
        // loaderName 必须在 failModpackImport() 之前取（它会 reset 掉加载器那份状态）。
        const QString loaderName = m_loaderInstall.loaderName;
        failModpackImport(tr("未能安装 %1，整合包导入失败。%2").arg(loaderName, reason));
        return;
    }

    // 这一次加载器安装是"装一个带名字的实例"的第一步：终态信号报**用户起的那个名字**
    // （他等的是那个），而且必须把那个状态一起收掉 —— 不收的话 isNamedInstanceInstalling()
    // 永远是 true，界面就一直卡在忙态上、之后每次安装都被"已有任务正在进行"顶回来。
    //
    // NOTE: loaderName 必须在 reset() **之前**取出来（reset 会把它清掉，症状是那句话里
    // 加载器的名字变成空的 —— 同 finishLoaderInstall 开头那段）。
    if (m_namedInstance.active() && m_namedInstance.phase == NamedInstance::Phase::WaitingLoader) {
        const QString instanceId = m_namedInstance.instanceId;
        const QString instanceLoaderName = m_loaderInstall.loaderName;
        m_namedInstance.reset();
        m_loaderInstall.reset();
        emit versionDownloadFinished(
            instanceId, false,
            tr("实例「%1」安装失败：%2 未能安装。%3").arg(instanceId, instanceLoaderName, reason));
        return;
    }

    m_loaderInstall.reset();
    emit versionDownloadFinished(reportId, false, reason);
}
