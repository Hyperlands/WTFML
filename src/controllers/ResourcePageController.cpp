#include "controllers/ResourceInstallController.hpp"
#include "util/RegionPolicy.hpp"
#include "controllers/ResourcePageController.hpp"
#include "controllers/ResourceSearchController.hpp"
#include "TextMarks.hpp"

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QFileInfo>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <algorithm>
#include "MainWindow.hpp"
#include "MainWindowViewData.hpp"
#include "OverlayHost.hpp"
#include "ResourceDetailPage.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/DownloadTaskLedgerController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "download/ResourceStore.hpp"
#include "download/ModDependencies.hpp"
#include "download/ResourceCatalog.hpp"
#include "download/ModNameIndex.hpp"
#include "InlineMessage.hpp"
#include "util/AppPaths.hpp"

using namespace MainWindowViewData;

namespace {
QString seriesForTarget(const QString &version) {
    if (version.isEmpty()) return {};
    const QString series = ResourceCatalog::gameVersionSeriesOf(version);
    return series.isEmpty() ? ResourceCatalog::otherSeriesKey() : series;
}
}  // namespace

ResourcePageController::ResourcePageController(MainWindow *owner) : QObject(owner), m_owner(*owner) {}

void ResourcePageController::setup() {
    if (m_page != nullptr) {
        return;
    }
    m_page = new ResourceDetailPage(&m_owner);
    connect(m_page, &ResourceDetailPage::modSettingsRequested, this, [this] {
        if (m_state.open && m_page->modSettingsSlotShown()
            && !m_state.instanceId.isEmpty()) {
            m_page->accept();
        }
    });
    connect(m_page, &ResourceDetailPage::chipChanged, this,
            &ResourcePageController::onChipChanged);
    connect(m_page, &ResourceDetailPage::showSnapshotsChanged, this,
            &ResourcePageController::onShowSnapshotsChanged);
    connect(m_page, &ResourceDetailPage::rowActivated, this,
            &ResourcePageController::downloadVersion);
    connect(m_page, &ResourceDetailPage::serverPackActivated, this,
            &ResourcePageController::downloadServerPack);
    // 服务端包那一发（按文件号问单文件接口）也由这一层认 —— 和版本列表、前置名字那几发
    // 同一条规矩：按钥匙认人，不是这一页等的那一发就丢。
    if (m_owner.m_resourceStore != nullptr) {
        connect(m_owner.m_resourceStore, &ResourceStore::curseForgeServerPackFinished, this,
                &ResourcePageController::onServerPackFinished);
    }
    connect(m_page, &ResourceDetailPage::versionSourceRequested, this,
            &ResourcePageController::selectVersionSource);
    // 开浏览器 / 复制名字**由这一层动手**（那一页只发信号）：开浏览器要走
    // QDesktopServices（验证工程把 url handler 换掉就能拦，见那一页的文件头），
    // 复制要能进日志。
    connect(m_page, &ResourceDetailPage::openExternalRequested, this,
            [this](const QString &url) {
                if (url.isEmpty() || RegionPolicy::blocksMcmod(QUrl(url))) {
                    return;
                }
                m_owner.appendLog(tr("正在打开 %1。").arg(url));
                // 和"打开实例文件夹"那条走的是同一个东西（都是"把这件事交给系统"）。
                // 开不了要说一句：那颗按钮看着像是我们自己开的页面，静静地什么都不发生，
                // 用户只会一遍遍点它。
                if (!QDesktopServices::openUrl(QUrl(url))) {
                    InlineMessage::warning(m_owner.m_ui->overlay(), tr("无法打开默认浏览器"),
                                           tr("无法打开网址：\n%1").arg(url));
                }
            });
    connect(m_page, &ResourceDetailPage::copyNameRequested, this,
            [this](const QString &text) {
                if (text.isEmpty()) {
                    return;
                }
                // 复制完**不弹话**：这一下是用户自己按的，而剪贴板里那串东西他自己
                // 粘一下就看得见。进日志留个痕就够（排查"我复制的怎么不对"时有用）。
                if (QClipboard *clipboard = QApplication::clipboard()) {
                    clipboard->setText(text);
                    m_owner.appendLog(tr("已复制名称：%1").arg(text));
                }
            });
}

void ResourcePageController::selectInitialFilters(DetailSource from) {
    const auto filters = m_owner.m_resourceSearch->detailFilters(
        m_state.kind, m_state.instanceId, from == DetailSource::Download);
    m_state.preselectedGameVersion = filters.gameVersion;
    m_state.preferredLoader = filters.loader;
    m_state.chip = seriesForTarget(filters.gameVersion);
    m_state.showSnapshots = ResourceCatalog::isSnapshotGameVersion(filters.gameVersion);
    m_page->setShowSnapshots(m_state.showSnapshots);
    applyChips();
}

void ResourcePageController::applyChips() {
    // 第一颗是「全部」（key 空串 = 不筛）。其余每一颗的 key **和文字是同一串** ——
    // 这一排上没有"显示名"这回事（游戏版本号本身就是用户在界面上要找的那个东西）。
    // 顶排摆的是**大版本组**（1.21、1.20……，最后一个「其他」），点一个 = 按这个大版本筛，
    // 具体到哪个细版本由下面那些文件分组的标题说。组的算法见 gameVersionSeriesOf。
    QList<ResourceDetail::Chip> chips;
    ResourceDetail::Chip all;
    all.text = tr("全部");
    chips.append(all);
    QStringList gameVersions;
    for (const auto &entry : m_state.versions) {
        gameVersions.append(entry.gameVersions);
    }
    gameVersions.removeDuplicates();
    for (const QString &series :
         ResourceCatalog::gameVersionSeriesChoices(ResourceCatalog::gameVersionsOldestFirst(gameVersions),
                                                    m_state.showSnapshots)) {
        ResourceDetail::Chip chip;
        chip.key = series;
        chip.text = series == ResourceCatalog::otherSeriesKey() ? tr("其他") : series;
        chips.append(chip);
    }
    if ((m_state.keepVersionFilter || m_state.preview || !m_state.partialProblem.isEmpty()) && !m_state.chip.isEmpty() &&
        std::none_of(chips.cbegin(), chips.cend(), [this](const auto &chip) {
            return chip.key == m_state.chip;
        })) {
        const QString label = m_state.chip == ResourceCatalog::otherSeriesKey() ? tr("其他") : m_state.chip;
        chips.insert(1, {m_state.chip, label});
    }
    m_page->setChips(chips, m_state.chip);
    if (m_state.loaded) {
        m_state.chip = m_page->currentChip();
    }
}

void ResourcePageController::refreshVersions() {
    m_state.loaded = false;
    m_state.preview = false;
    m_state.partialProblem.clear();
    m_page->setLoading(tr("正在读取版本列表…"));
    if (m_state.kind == ResourceCatalog::Kind::Modpack) {
        m_owner.m_resourceStore->fetchModpackVersions(m_state.requestKey, m_state.projectId, m_state.source);
        return;
    }
    // 详情页的「全部」、系列和快照都从同一份清单生成。接口提前按实例筛选会丢掉
    // 其他版本和加载器的发布，切换筛选也找不回来。CurseForge 仍需逐页取全。
    m_owner.m_resourceStore->fetchVersions(m_state.requestKey, m_state.projectId, m_state.source,
                                          {}, {}, /*allPages=*/true);
}

void ResourcePageController::selectVersionSource(const QString &key) {
    if (!m_state.open || key == ResourceCatalog::sourceKey(m_state.source)) return;
    const auto found = std::find_if(m_versionSources.cbegin(), m_versionSources.cend(),
        [&key](const auto &hit) { return ResourceCatalog::sourceKey(hit.source) == key; });
    if (found == m_versionSources.cend()) return;
    if (!m_state.loaded || m_state.preview) m_owner.m_resourceStore->cancelVersions(m_state.requestKey);
    m_state.source = found->source;
    m_state.projectId = found->projectId;
    m_state.iconKey = found->iconCacheId();
    m_state.requestKey = ResourceCatalog::versionsRequestKey(found->projectId, {}, {}, found->source);
    m_state.keepVersionFilter = true;
    m_state.versions.clear();
    m_state.dependencyAskedIds.clear();
    m_state.dependencyRequestKey.clear();
    m_state.dependencies.clear();
    m_state.serverPackRequestKey.clear();
    m_state.serverPackVersionId.clear();
    m_page->setDependencies({});
    m_page->setOpenLink(ResourceCatalog::sourceLabel(found->source), m_sourcePages.value(key));
    refreshVersions();
}

void ResourcePageController::setVersions(const QList<ResourceCatalog::VersionEntry> &versions,
                                         const QString &problem, bool preview) {
    const bool preserveView = m_state.preview;
    m_state.preview = preview;
    if (!problem.isEmpty() && versions.isEmpty()) {
        m_state.loaded = false;
        m_page->setFailed(problem, [this] {
            if (m_state.open) {
                refreshVersions();
            }
        });
        return;
    }
    m_state.partialProblem = problem;
    m_state.versions = versions;
    m_state.loaded = true;
    applyChips();
    fillGroups(m_state.kind == ResourceCatalog::Kind::Mod && !m_state.preselectedGameVersion.isEmpty(),
               preserveView);
}

bool ResourcePageController::open(const QString &iconKey, const QString &kindKey,
                                  DetailSource from, const QString &instanceId,
                                  std::function<void(int)> onClosed) {
    OverlayHost *overlay = m_owner.m_ui->overlay();
    if (overlay == nullptr || overlay->isOpen()) {
        // 已经有覆盖层开着（另一页、或者一条提示）。这一层不做页面栈，这一次就不开了 ——
        // 和 `m_owner.openPage()` 返回 nullptr 是同一件事（见 OverlayHost.hpp 那段）。
        return false;
    }
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    if (!ResourceCatalog::kindFromCategoryKey(kindKey, &kind)) {
        return false;  // 这一行不是我们建的（正常走不到）
    }
    const auto hit = m_owner.m_resourceHits.constFind(iconKey);
    if (iconKey.isEmpty() || hit == m_owner.m_resourceHits.constEnd()) {
        // 条目上那把钥匙在表里找不到 = 这一行是上一批搜索留下的（重搜过）。用户没做错
        // 什么，不弹窗（和点第三层时那句"清单里没它"同一个规矩）。
        return false;
    }
    setup();
    ResourceDetailPage *page = m_page;
    if (page == nullptr) {
        return false;
    }

    // 页面复用，条件、请求和前置记录只在本次打开期间有效。
    m_state = State{};
    m_state.open = true;
    m_state.kind = kind;
    m_state.source = hit->source;
    m_state.projectId = hit->projectId;
    m_state.iconKey = iconKey;
    m_state.title = hit->title;
    m_state.instanceId = instanceId;
    m_state.requestKey = ResourceCatalog::versionsRequestKey(
        hit->projectId, QString(), QString(), hit->source);

    m_versionSources = {*hit};
    ResourceDetail::Header header;
    header.title = hit->title;
    header.description = hit->description;
    header.metaLine = ResourceCatalog::hitMetaLine(*hit);
    // 「转到 Modrinth / CurseForge」那两颗：网址是**那家自己网页的形状**（见
    // projectPageUrl，类名拼错了回 404 而不报错）。拼不出来（slug 空）那一页就不画那颗
    // 按钮 —— 摆一颗点了没反应的键比不摆糟。
    header.openLabel = ResourceCatalog::sourceLabel(hit->source);
    header.openUrl = ResourceCatalog::projectPageUrl(hit->source, kind, hit->slug);
    if (!RegionPolicy::restricted()) header.mcmodUrl = ResourceCatalog::mcmodSearchUrl(hit->title);
    m_sourcePages = {{ResourceCatalog::sourceKey(hit->source), header.openUrl}};
    // 另一家的链接：只在只有一个来源、它又拼不出网址时顶上。
    QString otherLabel, otherUrl;
    if (kind == ResourceCatalog::Kind::Mod) {
        const auto match = ModNameIndex::local().match(hit->source, hit->projectId, header.openUrl, hit->title);
        if (match.entry != nullptr) {
            header.title = ModNameIndex::displayName(hit->title, match.entry);
            if (!RegionPolicy::restricted()) {
                header.mcmodUrl = match.entry->wikiUrl();
                header.mcmodDirect = true;
            }
        }
        if (match.projectIdentity) {
            const auto alternate = hit->source == ResourceCatalog::Source::Modrinth
                ? ResourceCatalog::Source::CurseForge : ResourceCatalog::Source::Modrinth;
            const auto &project = match.entry->project(alternate);
            otherLabel = ResourceCatalog::sourceLabel(alternate);
            otherUrl = project.urls.value(0);
            if (!project.id.isEmpty()) {
                ResourceCatalog::Hit other;
                other.source = alternate;
                other.projectId = project.id;
                other.title = hit->title;
                m_versionSources.append(other);
                // 索引记了多个网址时按项目编号开，和版本列表是同一个项目；两家网站都认编号。
                m_sourcePages.insert(ResourceCatalog::sourceKey(alternate),
                    project.urls.size() <= 1 ? otherUrl
                    : alternate == ResourceCatalog::Source::CurseForge
                        ? QStringLiteral("https://www.curseforge.com/projects/") + project.id
                        : ResourceCatalog::projectPageUrl(alternate, kind, project.id));
            }
        }
        if (m_versionSources.size() == 1 && m_owner.m_instanceIconController) {
            const auto paired = m_owner.m_instanceIconController->pairedModProject(iconKey);
            if (!paired.projectId.isEmpty()) {
                m_versionSources.append(paired);
                m_sourcePages.insert(ResourceCatalog::sourceKey(paired.source),
                                     ResourceCatalog::projectPageUrl(paired.source, kind, paired.slug));
            }
        }
    }
    if (header.openUrl.isEmpty() && m_versionSources.size() == 1) {
        header.openLabel = otherLabel;
        header.openUrl = otherUrl;
    }
    header.nameToCopy = hit->title;
    page->setHeader(header);
    QList<ResourceDetail::Chip> sources;
    for (const auto &source : std::as_const(m_versionSources))
        sources.append({ResourceCatalog::sourceKey(source.source), ResourceCatalog::sourceLabel(source.source)});
    page->setVersionSources(sources, ResourceCatalog::sourceKey(hit->source));

    selectInitialFilters(from);
    page->setModSettingsSlot(from == DetailSource::InstanceFiles && kind == ResourceCatalog::Kind::Mod);
    // 图标是异步来的：先清掉上一次那一张（不然会留着上一个资源的图标，比空着糟），
    // 那一格的位置照旧留着，图回来时整张卡不会往左跳一下。
    page->setIcon(QPixmap());
    page->setDependencies(QString());

    // 图标：列表那几行早就为这一条要过了（见 fillResourceHitRows 最后那句），内存/盘上
    // 命中就是**同步**回来的 —— 于是这一句常常在下面 showPage 之前就把图摆好了。
    m_owner.m_resourceStore->requestIcon(*hit);
    // 版本列表（整份，不筛）。答复落在 onResourceVersionsFinished 里，判据是
    // `m_state.requestKey` —— 和树那条路按行重算钥匙的做法不同：那一页没有
    // 条目可查（它自己那份清单是空的），所以这儿直接比钥匙。
    refreshVersions();

    // **最后**才开页：摆上去就返回，收页之后才走下面那条钩子。
    // 命中图标或整合包清单缓存时，页面内容已经就绪。
    if (!overlay->showPage(page, page->titleText())) {
        // 摆不上去（布局还没搭好那种）：这一趟就当没开。状态原样落回去，和没进来一样。
        m_state.open = false;
        m_owner.m_resourceStore->cancelVersions(m_state.requestKey);
        return false;
    }
    // 收页钩子：所有收页路（返回箭头 / Esc / 页上那颗「模组设置」/ `dismiss()` /
    // `evict()` / `closeOverlay()`）全汇到 `pageClosed()` 那一处。接在**页面对象**上
    // 当上下文 —— 这一页是懒建留着的，下一次开页会重新接一条；连接跟着页面对象活，
    // 而不是跟着某一次开页活。
    //
    // NOTE: 状态在这里落下去（`m_state.open = false`），**页面本身留着**（它是懒建的
    // 那一份），下次点开还是它，setHeader/setChips 会把上一次那些字全换掉。
    connect(
        overlay, &OverlayHost::pageClosed, page,
        [this, page, onClosed](QWidget *closed) {
            if (closed != page) {
                return;
            }
            m_state.open = false;
            if ((!m_state.loaded || m_state.preview) && m_owner.m_resourceStore) {
                m_owner.m_resourceStore->cancelVersions(m_state.requestKey);
            }
            m_state.dependencyAskedIds.clear();
            if (onClosed) {
                onClosed(page->result());
            }
        },
        Qt::SingleShotConnection);
    return true;
}

void ResourcePageController::onChipChanged(const QString &gameVersion) {
    if (!m_state.open || !m_state.loaded) {
        return;
    }
    m_state.chip = gameVersion;
    m_state.keepVersionFilter = false;
    fillGroups();
}

void ResourcePageController::onShowSnapshotsChanged(bool showSnapshots) {
    if (!m_state.open || m_page == nullptr) {
        return;
    }
    if (m_state.showSnapshots == showSnapshots) {
        // 值没变（比如开页那一下把勾选框摆回去）。**不往下走**：下面那一段会把 chip 那一排
        // 整个重建，而重建会清掉用户正按着的那一颗的按压状态（虽然换算之后还是它）——
        // 白白闪一下不值当。
        return;
    }
    m_state.showSnapshots = showSnapshots;
    if (m_state.loaded) {
        applyChips();
        fillGroups();
    }
}

void ResourcePageController::fillGroups(bool positionInitialVersion, bool preserveView) {
    if (!m_state.open || m_page == nullptr || !m_state.loaded) {
        return;
    }
    const QString &target = m_state.preselectedGameVersion;
    const bool isMod = m_state.kind == ResourceCatalog::Kind::Mod;
    // 「全部」和主动切换到其他系列只用于浏览，不展开另一系列的跨版本文件。
    const bool matchTarget = !target.isEmpty() && m_state.chip == seriesForTarget(target);
    const QString targetTitle = m_state.showSnapshots ? target : ResourceCatalog::majorGameVersionOf(target);
    const auto grouped = ResourceCatalog::groupVersions(m_state.versions, m_state.showSnapshots,
                                                        m_state.preferredLoader, m_state.chip, target);
    QList<ResourceDetail::Group> groups;
    groups.reserve(grouped.size());
    int initialGroup = -1;
    const ResourceCatalog::VersionEntry *preview = nullptr;
    // 首批只展示客户端文件。服务端包仍等完整清单到齐、跨页关联结束后才显示。
    const bool partial = m_state.preview || !m_state.partialProblem.isEmpty();
    const bool offersServerPacks = !partial && m_state.kind == ResourceCatalog::Kind::Modpack &&
                                   m_state.source == ResourceCatalog::Source::CurseForge;
    for (const auto &group : grouped) {
        ResourceDetail::Group out;
        out.title = group.title();
        // 同一细版本的首选加载器已排在前面。模组只展开匹配的那一组，找不到时允许通用组。
        const bool loaderMatches = !isMod || (initialGroup < 0 &&
            (m_state.preferredLoader.isEmpty() || group.loader.isEmpty() || group.loader == m_state.preferredLoader));
        const bool candidate = matchTarget && group.gameVersion == targetTitle && loaderMatches;
        for (const auto &entry : group.versions) {
            // 组头可能折叠了预发布版本，只有精确声明过目标版本才算匹配。
            if (candidate && !out.expanded && entry.gameVersions.contains(target)) {
                out.expanded = true;
                if (!preview) {
                    initialGroup = int(groups.size());
                    preview = &entry;
                }
            }
            ResourceDetail::Row row;
            row.key = entry.id;
            // 正文写**版本号**（不是文件名）：这一页一屏几十条版本，认人的是版本号；
            // 文件名在小字那一截里（versionRowSubText 的第二截）。树那条路正相反
            // （那一层是"挑一个文件下来"，写的就是落盘那个名字）—— 两处不一样是有意的。
            row.title = entry.versionNumber;
            row.subText = ResourceCatalog::versionRowSubText(entry);
            row.channel = ResourceCatalog::releaseChannelRank(entry.versionType);
            const ResourceCatalog::FileEntry *file = entry.primaryFile();
            if (file != nullptr && !file->filename.isEmpty()) {
                // 鼠标停上去看**要下哪个文件**（正文放不下、也不该放）。
                row.tooltip = file->filename;
            }
            out.rows.append(row);
            if (offersServerPacks && entry.serverPack.has()) {
                // 紧跟在客户端那一行下面：服务端包是**这一版**的，不是另一版。
                ResourceDetail::Row packRow;
                packRow.key = entry.id;
                packRow.serverPack = true;
                // 正文写**这一版的版本号**（和上面客户端那一行同一个字符串）：一屏几十条
                // 版本，只写"服务端包"认不出是哪一版的。版本号读不出来时退回原来那两个字
                // （`displayName` 缺失是接口的锅，不该摆一个空的「」上去）。
                packRow.title = entry.versionNumber.isEmpty()
                                    ? tr("服务端包")
                                    : tr("%1 的服务端包").arg(entry.versionNumber);
                const auto &pack = entry.serverPack.file;
                packRow.subText = pack.unavailableNote.isEmpty() ? pack.filename : pack.unavailableNote;
                if (packRow.subText.isEmpty()) {
                    packRow.subText = tr("点击后获取这一版的服务端包并解压为服务端");
                }
                packRow.tooltip = pack.filename;
                out.rows.append(packRow);
            }
        }
        groups.append(std::move(out));
    }
    // 没有匹配项时，不把其他加载器或其他细版本的前置显示成目标实例所需的前置。
    if (!preview && !matchTarget && !grouped.isEmpty()) preview = &grouped.first().versions.first();
    m_state.dependencies.clear();
    m_state.dependencyParentLoaders = preview ? preview->loaders : QStringList();
    if (preview) m_state.dependencies = ModDependencies::displayedRequiredDependencies(*preview);
    updateDependencies();

    if (groups.isEmpty() && partial) {
        // 后页可能包含所选版本，此时不能显示「暂无可下载的版本」。
        m_page->setPlaceholder({});
    } else if (groups.isEmpty()) {
        if (!m_state.chip.isEmpty()) {
            m_page->setPlaceholder(tr("此游戏版本暂无可下载的版本。"));
        } else if (!m_state.showSnapshots && !m_state.versions.isEmpty()) {
            m_page->setPlaceholder(tr("此资源仅支持快照版，勾选「显示快照版」查看。"));
        } else {
            m_page->setGroups({});
        }
    } else {
        m_page->setGroups(groups, positionInitialVersion ? initialGroup : -1, preserveView);
    }
    if (partial) {
        ResourceSearchController::appendVersionProgress(m_page->versionList()->invisibleRootItem(),
            m_state.partialProblem, [this] {
                if (m_state.open) refreshVersions();
            });
    }
}

void ResourcePageController::updateDependencies() {
    if (!m_state.open || m_page == nullptr) {
        return;
    }
    ResourceCatalog::VersionEntry parent;
    parent.loaders = m_state.dependencyParentLoaders;
    parent.dependencies = m_state.dependencies;
    const auto loaders = [this](const QString &id) {
        return m_owner.m_resourceStore->dependencyLoaders(m_state.source, id);
    };
    const auto dependencies = ModDependencies::dependenciesForLoader(
        parent, m_state.preferredLoader, m_state.source, loaders);
    if (dependencies.isEmpty()) {
        m_page->setDependencies(QString());   // 没有前置 = 这一行不画
        m_state.dependencyRequestKey.clear();
        return;
    }

    // 名字：先查会话缓存，缺的那几个凑成一批去问（**只问缺的**——已经知道的不该再问一遍，
    // 而这一行每换一次 chip 就要重算一次）。
    QStringList names;
    names.reserve(dependencies.size());
    QStringList unknownIds;
    for (const ResourceCatalog::Dependency &dependency : dependencies) {
        const QString name =
            m_owner.m_projectTitles.value(m_owner.projectTitleKey(m_state.source, dependency.projectId));
        const bool needsScope = !m_state.preferredLoader.isEmpty() && parent.loaders.size() >= 2 &&
                                dependency.versionId.isEmpty() && loaders(dependency.projectId).isEmpty();
        if (name.isEmpty() || needsScope) {
            // 这一页已经问过、而且没问着的（项目被删 / 限流 / 网络没通）**不再问**：
            // 再问一次的结果多半还是空的，而"回来一次就再发一发"正是 R3 那个死循环。
            // 这一页开着的时候只问一次，收页再清（见 `dependencyAskedIds`）。
            if (!unknownIds.contains(dependency.projectId) &&
                !m_state.dependencyAskedIds.contains(dependency.projectId)) {
                unknownIds.append(dependency.projectId);
            }
        }
        names.append(name);   // 空名字也占一格（下面按"有没有空串"判整个名单全不全）
    }

    if (unknownIds.isEmpty()) {
        m_page->setDependencies(ModDependencies::detailPrerequisiteText(names));
        m_state.dependencyRequestKey.clear();
        return;
    }

    // 名字还没到：**先摆"有几条"那句**，别空着 —— 空着的症状是"这一版到底要不要前置"
    // 看不出来，而那正是用户要这一行的理由。名字回来之后再换成那一串。
    m_page->setDependencies(
        ModDependencies::detailPrerequisiteCountText(dependencies.size()));
    m_state.dependencyRequestKey = ModDependencies::projectsKeyFor(
        QStringLiteral("detail"), unknownIds, m_state.source);
    // 记下来"这几个号这一页已经问过了"：回来的是空表/报错，名字仍然不在缓存里，下一趟
    // 走到这里时它们**不会再被凑进 unknownIds**（见 `dependencyAskedIds`）。成功拿到名字
    // 的那几个本来就会命中缓存，记不记都一样。
    for (const QString &id : unknownIds) {
        m_state.dependencyAskedIds.insert(id);
    }
    m_owner.m_resourceStore->fetchProjects(m_state.dependencyRequestKey, unknownIds,
                                   m_state.source);
}

void ResourcePageController::onProjectsFinished(const QString &requestKey,
                                            const QList<ResourceCatalog::Hit> &hits,
                                            const QString &problem) {
    // 不是这一页等的那一发就丢。**别在这里顺手替"前置那一趟"收名字**：两边的来源可能
    // 不一样（详情页那个资源是 Modrinth 的、要装进去的那个实例里那个模组是 CurseForge
    // 的），而来源是那把键的一半 —— 拿错来源写进缓存的名字会挂在**错误的那把键**上，
    // 于是另一个人永远查不到它（症状和"名字没取到"一模一样）。各自收各自的。
    if (!m_state.open || requestKey.isEmpty()
        || requestKey != m_state.dependencyRequestKey) {
        return;
    }
    m_owner.rememberProjectTitles(hits, m_state.source);
    for (const auto &hit : hits) {
        if (hit.source == m_state.source && m_state.dependencyAskedIds.contains(hit.projectId))
            m_owner.m_resourceStore->rememberDependencyLoaders(hit.source, hit.projectId, {}, hit.explicitLoaders);
    }
    // 没取到**不是错误**（那一页上还有"有几条"那句），所以不弹窗、只记一句日志 ——
    // 和前置那一趟同一条规矩（见 `ResourceInstallController::onProjectsFinished`）。
    if (!problem.isEmpty()) {
        m_owner.appendLog(tr("未获取到前置模组的名称：%1").arg(problem));
    }
    // 名字已经进缓存了：再走一次那一段就会走到"全都有了"那条路上去。**问不着也一样**：
    // 那几个号已经记进 `dependencyAskedIds`，不会再被凑成新的一发（见 `updateDependencies`
    // 那段 —— 这里曾经写的是"缺的那几个现在是空的、不会再发"，可"空"恰恰是它每回来一次
    // 就再发一次的原因，R3 就是这条注释与事实相反的地方）。
    updateDependencies();
}


void ResourcePageController::downloadVersion(const QString &versionId) {
    if (!m_state.open || versionId.isEmpty()) {
        return;
    }
    for (const ResourceCatalog::VersionEntry &entry : m_state.versions) {
        if (entry.id == versionId) {
            // 和树上点第三层那一下**是同一件事**（选哪个实例、落到哪个目录、加载器那道闸、
            // 整合包下完接导入，全在那边那一个函数里）。
            m_owner.installResourceVersion(m_state.kind, m_state.title, entry,
                                   m_state.source, m_state.iconKey);
            return;
        }
    }
    // 行在、这份清单里没有它：正常走不到（那些行就是从这份清单摆出来的）。
}

void ResourcePageController::downloadServerPack(const QString &versionId) {
    if (!m_state.open || versionId.isEmpty() || m_owner.m_resourceStore == nullptr) {
        return;
    }
    // 只有 CurseForge 的整合包有服务端包（见 fillGroups 里那句）；别的来源 / 别的类
    // 压根不该出现那一行，走到这里也什么都不做。
    if (m_state.kind != ResourceCatalog::Kind::Modpack ||
        m_state.source != ResourceCatalog::Source::CurseForge) {
        return;
    }
    const ResourceCatalog::VersionEntry *chosen = nullptr;
    for (const ResourceCatalog::VersionEntry &entry : m_state.versions) {
        if (entry.id == versionId) {
            chosen = &entry;
            break;
        }
    }
    if (chosen == nullptr || !chosen->serverPack.has()) {
        return;
    }
    const QString requestKey = ResourceCatalog::serverPackRequestKey(
        m_state.projectId, chosen->serverPack.fileId, chosen->id);
    if (m_state.serverPackRequestKey == requestKey) {
        return;  // 同一发还在飞：用户连点两下不该发两发
    }
    m_state.serverPackVersionId = versionId;
    m_state.serverPackRequestKey = requestKey;
    const auto &file = chosen->serverPack.file;
    if (!file.url.isEmpty() || !file.unavailableNote.isEmpty()) {
        // 清单已经给出结果，避免二次查询的镜像 404 覆盖平台的不可用说明。
        onServerPackFinished(requestKey, m_state.projectId, chosen->serverPack.fileId, file, {});
        return;
    }
    m_owner.m_resourceStore->fetchCurseForgeServerPack(requestKey, m_state.projectId,
                                                       chosen->serverPack.fileId, chosen->id);
}

void ResourcePageController::onServerPackFinished(const QString &requestKey,
                                                  const QString &projectId, const QString &fileId,
                                                  const ResourceCatalog::FileEntry &file,
                                                  const QString &problem) {
    if (!m_state.open || requestKey.isEmpty() || requestKey != m_state.serverPackRequestKey) {
        return;  // 不是这一页等的那一发（页已经收了、或者用户又点了另一版）
    }
    m_state.serverPackRequestKey.clear();
    const QString versionId = m_state.serverPackVersionId;
    m_state.serverPackVersionId.clear();
    const ResourceCatalog::VersionEntry *chosen = nullptr;
    for (const ResourceCatalog::VersionEntry &entry : m_state.versions) {
        if (entry.id == versionId) {
            chosen = &entry;
            break;
        }
    }
    // 清单换过了 / 换来源了：手上这一发对应的版本已经不在这一页上，丢掉。
    if (chosen == nullptr || chosen->serverPack.fileId != fileId || projectId != m_state.projectId) {
        return;
    }
    if (!problem.isEmpty() || file.url.isEmpty()) {
        QString reason = problem.isEmpty() ? file.unavailableNote : problem;
        if (reason.isEmpty()) reason = MainWindow::tr("此版本无可下载的文件。");
        const QString version =
            chosen->versionNumber.isEmpty() ? m_state.title : chosen->versionNumber;
        m_owner.appendLog(tr("未获取到「%1」的服务端包：%2").arg(version, reason));
        InlineMessage::warning(m_owner.m_ui->overlay(), tr("无法下载「%1」的服务端包").arg(version),
                               reason);
        return;
    }
    m_owner.installModpackServerPack(m_state.title, *chosen, file);
}

void ResourcePageController::onDownloadFinished(const QString &label, bool success,
                                            const QString &errorMessage) {
    // 无界面安装（#209 D1）的收尾归 `ResourceInstallController`：它要按盘上的实际字节写
    // 安装记录，而且这条路**不许弹「下载完成」**（调用方是智能体工具，没有人在看）。
    if (m_owner.m_resourceInstall != nullptr &&
        m_owner.m_resourceInstall->handleHeadlessDownloadFinished(label, success, errorMessage)) {
        return;
    }
    // 这一批是不是「更新中心」那一批？是的话收尾归那一边 —— 那边
    // 要说的是"**每个资源**的结果"（任务账本里那几步 + 一行一条的日志），而不是一句
    // "下好了 / 没下下来"。所以这里**整个交出去**（不弹那个通用框：那边失败时会弹一份
    // 带着逐条结果的框，两个框叠着等于让用户白点一次）。
    if (!m_owner.m_updateBatch.label.isEmpty() && m_owner.m_updateBatch.label == label) {
        m_owner.finishUpdateBatch(success, errorMessage);
        return;
    }

    // 这一发是不是**用户自己按的取消**（见 `DownloadTaskLedgerController::userCancelInFlight()`）：
    // 取消和真失败走的是同一条终态信号，可账本里它们该落成两档。
    const bool userCancelled = !success && m_owner.m_downloadTaskLedger->userCancelInFlight();
    // 让位（#355）：不记日志、不弹框，待导入登记也留着；继续时重跑那一趟会重新登记并照常收尾。
    if (!success && m_owner.m_downloadTaskLedger->yieldInFlight()) return;

    // 整合包那一页下回来的 .mrpack：下完要接着走导入那条路。这一单**只活一次**，所以
    // 取走一次就用掉了 —— 不清的话，用户手动导入过一个包之后，下一个下完的模组也会顺手
    // 再触发一次导入。
    //
    // NOTE: 按 `label` **只取自己那一单**（不是整根成员一刀切）。不分单的话，任何一次
    // 下载完成都会把这笔记录读走：整合包还在下、用户又点了个模组，模组先下完就把
    // 记录吃了 —— 拿半截 .mrpack 去导入，而且整合包真下完时再没人接它。
    // 用 take() 而不是 value()+remove()：这一单**只活一次**，取走本身就是"用掉了"。
    //
    // **只在成功这一支取**：挂在函数开头的话，失败那一发也会把记录吃掉 —— 于是
    // "整合包下到一半失败 → 点重试 → 下回来了"的结局是：文件在缓存里躺着，导入却永远
    // 不会开始（界面上那句「已经装进实例里了」也永远等不到）。失败时留着这一单，重试
    // 成功那一发照样认领得到；用户再也不重试的话，它只是内存里一条记录（若用户主动
    // 取消，则由下面的 userCancelled 分支清掉）。
    const Tasks::TaskId ledgerTask = m_owner.m_downloadTaskLedger->task();
    const bool ownsPendingImport = !label.isEmpty() && ledgerTask != Tasks::invalidTaskId() &&
        label == m_owner.m_downloadTaskLedger->resourceLabel() &&
        m_owner.m_pendingModpackImports.value(label).taskId == ledgerTask;
    if (success && ownsPendingImport) {
        const MainWindow::PendingModpackImport pending = m_owner.m_pendingModpackImports.take(label);
        const Tasks::TaskId activeTask = ledgerTask;
        m_owner.m_downloadTaskLedger->clear();
        if (pending.gameRoot != AppPaths::minecraftDir()) {
            m_owner.finishTask(activeTask, false, MainWindow::tr("请切换回原游戏目录后重试本次安装。"));
            return;
        }
        if (activeTask != Tasks::invalidTaskId() && m_owner.m_activityCenter->tasks()->has(activeTask)) {
            Tasks::TaskManager *tasks = m_owner.m_activityCenter->tasks();
            if (tasks->snapshot(activeTask).steps.isEmpty()) {
                tasks->setSteps(activeTask, MainWindowViewData::modpackOneClickSteps());
            }
            tasks->setStepState(activeTask, 0, Tasks::TaskStepState::Done);
            tasks->setStepState(activeTask, 1, Tasks::TaskStepState::Running,
                                tr("整合包文件已下载，正在解析清单…"));
            tasks->setProgress(activeTask, 0, 0);
            tasks->setDetail(activeTask, tr("正在解析整合包清单…"));
        }
        m_owner.appendLog(TextMarks::done(tr("%1 下载完成：%2").arg(label, errorMessage)));
        // 不弹"下载完成"：整合包下回来只是第一步，紧接着就会进入一键导入（不在此提前
        // finishTask），中间夹一个"下好了"等于让他白点一次。
        //
        // NOTE: **排到下一轮**再走导入，不能在这里直接调。这个函数是在
        // DownloadManager 的 allDownloadsFinished 信号栈里被调到的，而导入那条路
        // 马上就会 beginBatch() 开新的一批 —— 在别人的信号栈里开批次会崩
        // （取证见 build/tools/crashdump/，VersionManager 里那几处
        // deferXxxStep 是同一个理由）。
        m_owner.beginFolderSwitchHold();
        QTimer::singleShot(0, this, [this, pending, activeTask] {
            m_owner.importModpackOneClick(pending.path, pending.instanceName, activeTask, pending.coverCacheId,
                                          pending.packTitle, pending.packOrigin);
            m_owner.endFolderSwitchHold();
        });
        return;
    }

    // 服务端包那一单：下完接着解压成一台服务端（`installServerPackArchive()`）。和上面
    // 整合包那一单同一条规矩 —— 按 label + 任务号认自己的那一单、成功才 take、收尾排到
    // 下一轮（这里是 DownloadManager 的信号栈，直接开解压会崩）。
    const bool ownsPendingServerPack = !label.isEmpty() && ledgerTask != Tasks::invalidTaskId() &&
        label == m_owner.m_downloadTaskLedger->resourceLabel() &&
        m_owner.m_pendingServerPackInstalls.value(label).taskId == ledgerTask;
    if (success && ownsPendingServerPack) {
        const MainWindow::PendingServerPackInstall pending =
            m_owner.m_pendingServerPackInstalls.take(label);
        const Tasks::TaskId activeTask = ledgerTask;
        m_owner.m_downloadTaskLedger->clear();
        if (pending.gameRoot != AppPaths::minecraftDir()) {
            m_owner.finishTask(activeTask, false, MainWindow::tr("请切换回原游戏目录后重试本次安装。"));
            return;
        }
        if (activeTask != Tasks::invalidTaskId() && m_owner.m_activityCenter->tasks()->has(activeTask)) {
            Tasks::TaskManager *tasks = m_owner.m_activityCenter->tasks();
            if (tasks->snapshot(activeTask).steps.isEmpty()) {
                tasks->setSteps(activeTask, MainWindowViewData::serverPackSteps());
            }
            tasks->setStepState(activeTask, 0, Tasks::TaskStepState::Done);
            tasks->setStepState(activeTask, 1, Tasks::TaskStepState::Running,
                                tr("服务端包已下载，正在解压…"));
            tasks->setProgress(activeTask, 0, 0);
            tasks->setDetail(activeTask, tr("正在解压服务端包…"));
        }
        m_owner.appendLog(TextMarks::done(tr("%1 下载完成：%2").arg(label, errorMessage)));
        // 不弹"下载完成"：下回来只是第一步，紧接着就是解压（同整合包那一单的理由）。
        m_owner.beginFolderSwitchHold();
        QTimer::singleShot(0, this, [this, pending, activeTask] {
            m_owner.installServerPackArchive(pending.path, pending.serverName, pending.packTitle,
                                             pending.gameRoot, activeTask);
            m_owner.endFolderSwitchHold();
        });
        return;
    }

    if (!m_owner.m_downloadTaskLedger->resourceLabel().isEmpty()
        && label == m_owner.m_downloadTaskLedger->resourceLabel()
        && m_owner.m_downloadTaskLedger->task() != Tasks::invalidTaskId()) {
        const Tasks::TaskId task = m_owner.m_downloadTaskLedger->task();
        m_owner.m_downloadTaskLedger->clearTask();
        m_owner.m_downloadTaskLedger->setResourceLabel(QString());
        if (!userCancelled && !success && (ownsPendingImport || ownsPendingServerPack)) {
            m_owner.m_activityCenter->tasks()->setStepState(
                task, 0, Tasks::TaskStepState::Failed, errorMessage);
        }
        if (userCancelled) {
            if (ownsPendingImport) {
                m_owner.m_pendingModpackImports.remove(label);
            }
            if (ownsPendingServerPack) {
                m_owner.m_pendingServerPackInstalls.remove(label);
            }
            m_owner.m_activityCenter->tasks()->cancel(task);
            // 重试资格跟着松开（别的任务收尾时不许把它挪走 —— 见 owner() 那段）。
            m_owner.m_downloadTaskLedger->clearOwnerIf(task);
        } else {
            m_owner.finishTask(task, success, success ? QString() : errorMessage);
        }
    }

    if (!success) {
        if (m_owner.m_resourceInstall != nullptr) {
            m_owner.m_resourceInstall->onDependencyDownloadFinished();
        }
        if (userCancelled) {
            // 取消不是失败：日志照写，不弹「下载失败」、也不算一次没看过的失败。
            m_owner.appendLog(TextMarks::failed(tr("%1 已由用户取消下载。").arg(label)));
            return;
        }
        m_owner.appendLog(TextMarks::failed(tr("%1 下载失败：%2").arg(label, errorMessage)));
        InlineMessage::warning(m_owner.m_ui->overlay(), tr("下载失败"),
                             tr("%1 有文件下载失败。\n\n%2").arg(label, errorMessage));
        return;
    }

    m_owner.appendLog(TextMarks::done(tr("%1 下载完成：%2").arg(label, errorMessage)));
    InlineMessage::information(m_owner.m_ui->overlay(), tr("下载完成"),
                             tr("%1 已安装到此实例。\n\n%2").arg(label, errorMessage));
    if (m_owner.m_resourceInstall != nullptr) {
        m_owner.m_resourceInstall->onDependencyDownloadFinished();
    }
}
