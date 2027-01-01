#include "ResourceSearchController.hpp"
#include "download/ModNameIndex.hpp"
#include "TextMarks.hpp"
#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "ResourceDetailPage.hpp"
#include "InlineMessage.hpp"
#include "LoadingState.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"
#include "VersionTreeDelegate.hpp"
#include <QDateTime>
#include "controllers/ResourcePageController.hpp"
#include "controllers/InstanceIconController.hpp"
#include "controllers/MainWindowViewData.hpp"
#include "download/ResourceStore.hpp"
#include "manage/VersionManager.hpp"
#include <QComboBox>
#include <QCoreApplication>
#include <QLineEdit>
#include <QPushButton>
#include <QSet>
#include <QTreeWidget>
#include <utility>

namespace {
constexpr int kVersionsRequestKeyRole = Qt::UserRole + 41;
constexpr int kSearchSourceRankRole = Qt::UserRole + 42;
constexpr int kSearchRankRole = Qt::UserRole + 43;
constexpr int kSearchErrorRole = Qt::UserRole + 44;
constexpr int kPackRevisionRole = Qt::UserRole + 45;

/// 新版本号（26.1 / 26.2 …）在下载树里归成 `26.x` 一行；1.21 这类旧写法保持原样。
QString downloadVersionRowKey(const QString &version)
{
    const QString series = ResourceCatalog::gameVersionSeriesOf(version);
    if (series.isEmpty()) return version;
    bool ok = false;
    const int major = series.section(QLatin1Char('.'), 0, 0).toInt(&ok);
    return ok && major >= 26 ? QStringLiteral("%1.x").arg(major) : version;
}

bool isDownloadVersionSeriesKey(const QString &key)
{
    return key.endsWith(QStringLiteral(".x"));
}

QString downloadVersionSeries(const QString &key)
{
    return isDownloadVersionSeriesKey(key) ? key.left(key.size() - 2) : QString();
}

}  // namespace

ResourceSearchController::ResourceSearchController(MainWindow *owner) : QObject(owner), m_owner(*owner) {}

ResourceSearchController::DetailFilters ResourceSearchController::detailFilters(
    ResourceCatalog::Kind kind, const QString &instanceId, bool fromSearch) const {
    if (instanceId.isEmpty()) return {};
    if (fromSearch) {
        const auto batch = m_searchBatches.constFind(ResourceCatalog::kindKey(kind));
        if (batch != m_searchBatches.cend() && batch->instanceId == instanceId) {
            const auto input = ResourceCatalog::parseSearchInput(batch->query, batch->gameVersion);
            return {input.gameVersion, MainWindowViewData::loaderGroupKey(batch->loaderName)};
        }
    }
    QString loader;
    m_owner.m_versionManager->instanceModLoader(instanceId, &loader);
    return {m_owner.m_versionManager->instanceDisplayGameVersion(instanceId),
            MainWindowViewData::loaderGroupKey(loader)};
}

void ResourceSearchController::clearResults(ResourceCatalog::Kind kind, QTreeWidget *tree) {
    if (kind == ResourceCatalog::Kind::Modpack) {
        const int column = MainWindowUI::versionTreeKeyColumn();
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto *hit = tree->topLevelItem(i);
            for (int j = 0; j < hit->childCount(); ++j) {
                const QString key = hit->child(j)->data(column, kVersionsRequestKeyRole).toString();
                if (key.isEmpty()) continue;
                m_owner.m_resourceStore->cancelVersions(key);
                m_owner.m_resourceVersions.remove(key);
            }
        }
    }
    tree->clear();
}

void ResourceSearchController::startResourceSearch(ResourceCatalog::Kind kind) {
    const QString key = ResourceCatalog::kindKey(kind);
    QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(key);
    if (tree == nullptr) {
        return;
    }
    const QLineEdit *edit = m_owner.m_ui->getDownloadSearchEdit(key);
    const QString query = edit == nullptr ? QString() : edit->text().trimmed();
    if (kind == ResourceCatalog::Kind::Mod && query.isEmpty() &&
        ModNameIndex::displayMode() != QLatin1String("original"))
        ModNameIndex::preloadLocal(this);
    if (QWidget *pager = m_owner.m_ui->getDownloadResourcePager(key)) pager->hide();

    // 上一批结果连同展开状态一起清掉，盖上整块加载态（150ms 还没回来才露面）。不盖的话，
    // 用户按回车之后界面**完全没有反应**（请求一秒上下才回来），而"点了没反应"是用户唯一
    // 会当成启动器坏了的情况。
    clearResults(kind, tree);
    LoadingState::begin(tree, query.isEmpty()
                                  ? MainWindow::tr("正在获取最热门的%1…").arg(ResourceCatalog::kindLabel(kind))
                                  : MainWindow::tr("正在搜索「%1」…").arg(query));
    const auto sources = m_owner.downloadFilterSources(kind);
    const bool combined = sources.size() > 1;
    SearchBatch batch;
    batch.query = query;
    batch.instanceId = m_owner.m_downloadReturn.instanceId;
    batch.combined = combined;
    const QString gameVersion = m_owner.downloadFilterGameVersion(kind);
    const QString loader = m_owner.downloadFilterLoader(kind);
    const QString category = m_owner.downloadFilterCategory(kind);
    batch.gameVersion = gameVersion;
    batch.category = category;

    m_owner.appendLog(query.isEmpty() ? MainWindow::tr("正在获取最热门的%1…").arg(ResourceCatalog::kindLabel(kind))
                              : MainWindow::tr("正在搜索%1「%2」…")
                                    .arg(ResourceCatalog::kindLabel(kind), query));
    // 日志里把这一发**带了哪些条件**说全（那两格的值写的是框里显示的字，不是键 ——
    // CurseForge 的类型键是 `6814` 这种号，写进日志没人看得懂）。搜出来"怎么是这么几条"，
    // 十有八九就是某个筛子在起作用；不写下来的话只能对着结果猜。
    QStringList conditions;
    QStringList sourceLabels;
    for (const auto source : sources) sourceLabels.append(ResourceCatalog::sourceLabel(source));
    conditions.append(MainWindow::tr("来源 %1").arg(sourceLabels.join(QStringLiteral(" / "))));
    if (!gameVersion.isEmpty()) {
        conditions.append(MainWindow::tr("版本 %1").arg(gameVersion));
    }
    const auto shownText = [](QComboBox *combo) {
        return combo == nullptr ? QString() : combo->currentText();
    };
    if (!loader.isEmpty()) {
        conditions.append(
            MainWindow::tr("模组加载器 %1").arg(shownText(m_owner.m_ui->getDownloadFilterLoaderCombo(key))));
    }
    if (!category.isEmpty()) {
        conditions.append(MainWindow::tr("类型 %1").arg(shownText(m_owner.m_ui->getDownloadFilterTypeCombo(key))));
    }
    m_owner.appendLog(MainWindow::tr("搜索条件：%1").arg(conditions.join(QStringLiteral(" / "))));

    const QString loaderName = loader.isEmpty() ? QString()
        : shownText(m_owner.m_ui->getDownloadFilterLoaderCombo(key));
    batch.loaderName = loaderName;
    for (const auto source : sources) {
        batch.loaders.insert(source, combined ? ResourceCatalog::loaderRequestValue(loaderName, source)
                                              : loader);
    }
    batch.page = 1;
    batch.pageCursors[1] = {};
    const auto active = m_searchBatches.insert(key, std::move(batch));
    for (const auto source : ResourceCatalog::allSources()) {
        if (!sources.contains(source)) m_owner.m_resourceStore->cancelSearch(kind, source);
    }
    startPage(kind, active.value(), 1, false);
}

void ResourceSearchController::clearResourceSearch(ResourceCatalog::Kind kind) {
    const QString key = ResourceCatalog::kindKey(kind);
    m_searchBatches.remove(key);
    for (const auto source : ResourceCatalog::allSources()) {
        m_owner.m_resourceStore->cancelSearch(kind, source);
    }
    if (QWidget *pager = m_owner.m_ui->getDownloadResourcePager(key)) pager->hide();
    if (auto *tree = m_owner.m_ui->getDownloadResourceTree(key)) {
        LoadingState::finish(tree);
        clearResults(kind, tree);
    }
}

void ResourceSearchController::requestPage(ResourceCatalog::Kind kind, ResourceCatalog::Source source,
                                           const SearchBatch &batch,
                                           const QList<ResourceCatalog::SearchCursor> &pages) {
    m_owner.m_resourceStore->search(ResourceCatalog::searchRequestKey(kind, source), kind, source,
                                   batch.query, batch.gameVersion, batch.loaders.value(source),
                                   batch.category, /*matchPartialNames=*/true, pages);
}

bool ResourceSearchController::s_prefetchNextPage = true;

void ResourceSearchController::setPrefetchNextPageForTest(bool enabled)
{
    s_prefetchNextPage = enabled;
}

int ResourceSearchController::currentPage(ResourceCatalog::Kind kind) const
{
    const auto batch = m_searchBatches.constFind(ResourceCatalog::kindKey(kind));
    return batch == m_searchBatches.constEnd() ? 0 : batch->page;
}

bool ResourceSearchController::knownNextPage(const SearchBatch &batch, int page) const
{
    if (batch.pageResults.contains(page + 1)) return true;
    if (batch.requested.contains(page + 1)) return true;
    const auto cursors = batch.pageCursors.value(page + 1);
    for (auto cursor = cursors.cbegin(); cursor != cursors.cend(); ++cursor) {
        if (!cursor.value().isEmpty()) return true;
    }
    return false;
}

bool ResourceSearchController::hasNextPage(ResourceCatalog::Kind kind) const
{
    const auto batch = m_searchBatches.constFind(ResourceCatalog::kindKey(kind));
    return batch != m_searchBatches.constEnd() && knownNextPage(*batch, batch->page);
}

void ResourceSearchController::loadNextPage(ResourceCatalog::Kind kind)
{
    const auto batch = m_searchBatches.constFind(ResourceCatalog::kindKey(kind));
    if (batch != m_searchBatches.constEnd() && batch->retryPage > 0) {
        goToPage(kind, batch->retryPage);
        return;
    }
    goToPage(kind, currentPage(kind) + 1);
}

void ResourceSearchController::loadPreviousPage(ResourceCatalog::Kind kind)
{
    goToPage(kind, currentPage(kind) - 1);
}

int ResourceSearchController::startSource(ResourceCatalog::Kind kind, SearchBatch &batch, int page,
                                          ResourceCatalog::Source source, bool silent)
{
    Q_UNUSED(silent);
    if (batch.inFlight.contains(source)) return 0;
    if (batch.pageResults.value(page).contains(source)) return 0;
    const auto cursors = batch.pageCursors.value(page).value(source);
    if (page > 1 && cursors.isEmpty()) return 0;
    batch.inFlight.insert(source, page);
    batch.waiting[page].insert(source);
    batch.requested[page].insert(source);
    requestPage(kind, source, batch, cursors);
    return 1;
}

int ResourceSearchController::startPage(ResourceCatalog::Kind kind, SearchBatch &batch, int page,
                                        bool silent)
{
    int started = 0;
    for (const auto source : m_owner.downloadFilterSources(kind)) {
        started += startSource(kind, batch, page, source, silent);
    }
    return started;
}

void ResourceSearchController::goToPage(ResourceCatalog::Kind kind, int target)
{
    const QString key = ResourceCatalog::kindKey(kind);
    auto batch = m_searchBatches.find(key);
    QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(key);
    if (batch == m_searchBatches.end() || tree == nullptr || target < 1 || target == batch->page) {
        return;
    }
    if (target > batch->page && batch->retryPage != target && !knownNextPage(*batch, batch->page)) {
        return;
    }
    const auto sources = m_owner.downloadFilterSources(kind);
    for (const auto source : sources) {
        if (batch->inFlight.value(source) != batch->page) continue;
        const bool targetReady =
            target == 1 || !batch->pageCursors.value(target).value(source).isEmpty();
        if (!targetReady) continue;
        m_owner.m_resourceStore->cancelSearch(kind, source);
        batch->inFlight.remove(source);
        batch->waiting[batch->page].remove(source);
    }
    batch->lastPage = batch->page;
    batch->page = target;
    batch->retryPage = 0;
    batch->retryProblem.clear();
    batch->settledPage = -1;
    batch->pageCleared = false;
    batch->pageDisplayed.clear();
    if (batch->pageResults.contains(target)) {
        renderPage(kind, batch.value(), tree);
    } else {
        LoadingState::begin(tree, tr("正在加载第 %1 页…").arg(target));
    }
    startPage(kind, batch.value(), target, false);
    updatePager(kind, batch.value());
}

void ResourceSearchController::reloadPage(ResourceCatalog::Kind kind)
{
    const QString key = ResourceCatalog::kindKey(kind);
    auto batch = m_searchBatches.find(key);
    QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(key);
    if (batch == m_searchBatches.end() || tree == nullptr) return;
    const int page = batch->page;
    for (const auto source : m_owner.downloadFilterSources(kind)) {
        if (batch->inFlight.value(source) != page) continue;
        m_owner.m_resourceStore->cancelSearch(kind, source);
        batch->inFlight.remove(source);
        batch->waiting[page].remove(source);
    }
    batch->pageResults.remove(page);
    batch->pageProblems.remove(page);
    batch->requested[page].clear();
    batch->waiting[page].clear();
    batch->pageCleared = false;
    batch->pageDisplayed.clear();
    batch->settledPage = -1;
    LoadingState::begin(tree, tr("正在加载第 %1 页…").arg(page));
    startPage(kind, batch.value(), page, false);
    updatePager(kind, batch.value());
}

void ResourceSearchController::prefetchNext(ResourceCatalog::Kind kind, SearchBatch &batch)
{
    if (!s_prefetchNextPage) return;
    const int next = batch.page + 1;
    if (!knownNextPage(batch, batch.page)) return;
    if (batch.prefetched.contains(next) || batch.pageResults.contains(next) ||
        batch.requested.contains(next)) {
        return;
    }
    if (startPage(kind, batch, next, true) > 0) {
        batch.prefetched.insert(next);
    }
}

/// 把 `batch.page` 那一页已经回来的结果画上去。每翻一次页都整棵重画：分页的语义就是
/// "这一页只有这些"，和原来的"往下续"不是一回事。
void ResourceSearchController::renderPage(ResourceCatalog::Kind kind, SearchBatch &batch,
                                          QTreeWidget *tree)
{
    clearResults(kind, tree);
    LoadingState::finish(tree);
    batch.pageDisplayed.clear();
    batch.pageCleared = true;
    const auto results = batch.pageResults.value(batch.page);
    for (const auto source : ResourceCatalog::allSources()) {
        const auto found = results.constFind(source);
        if (found == results.constEnd()) continue;
        auto result = found.value();
        result.hits.removeIf([&batch](const auto &hit) {
            const QString id = hit.iconCacheId();
            if (batch.pageDisplayed.contains(id)) return true;
            batch.pageDisplayed.insert(id);
            return false;
        });
        if (result.ok && !result.hits.isEmpty()) {
            fillResourceHitRows(tree, kind, result, batch.combined, 0);
        }
    }
    finishPageDisplay(kind, batch, tree);
}

void ResourceSearchController::finalizeCurrentPage(ResourceCatalog::Kind kind, SearchBatch &batch,
                                                   QTreeWidget *tree)
{
    if (batch.settledPage == batch.page) return;
    // 收尾之前先看有没有"游标刚到手、还没发"的来源（慢站迟到的下一页游标）：有就先补发，
    // 等它回来再收尾，别让当前页少一整站的结果。
    int started = 0;
    for (const auto source : m_owner.downloadFilterSources(kind)) {
        if (batch.pageResults.value(batch.page).contains(source)) continue;
        if (batch.inFlight.contains(source)) continue;
        const auto cursors = batch.pageCursors.value(batch.page).value(source);
        if (batch.page != 1 && cursors.isEmpty()) continue;
        started += startSource(kind, batch, batch.page, source, true);
    }
    if (started > 0) {
        updatePager(kind, batch);
        return;
    }
    batch.settledPage = batch.page;
    const bool hasHits = !batch.pageDisplayed.isEmpty();
    const QString problem = batch.pageProblems.value(batch.page).join(QLatin1Char('\n'));
    if (!problem.isEmpty() && !hasHits && batch.page > 1 && batch.lastPage >= 1) {
        const int failed = batch.page;
        batch.retryPage = failed;
        batch.retryProblem = problem;
        batch.page = batch.lastPage;
        batch.pageResults.remove(failed);
        batch.pageProblems.remove(failed);
        batch.requested[failed].clear();
        // 不重画：原页的行本来就没被清掉，重画会把用户选中的行和展开状态一起换掉。
        batch.settledPage = batch.page;
        LoadingState::finish(tree);
        updatePager(kind, batch);
        return;
    }
    finishPageDisplay(kind, batch, tree);
    prefetchNext(kind, batch);
}

void ResourceSearchController::finishPageDisplay(ResourceCatalog::Kind kind, SearchBatch &batch,
                                                 QTreeWidget *tree)
{
    const bool hasHits = !batch.pageDisplayed.isEmpty();
    const QString problem = batch.pageProblems.value(batch.page).join(QLatin1Char('\n'));
    if (!problem.isEmpty() && hasHits) {
        auto *row = m_owner.addResourcePlaceholderRow(tree, problem);
        row->setData(0, kSearchErrorRole, true);
        LoadingState::failRow(row, problem, [this, kind] { reloadPage(kind); });
    } else if (!problem.isEmpty() && !hasHits) {
        LoadingState::fail(tree, problem, [this, kind] { reloadPage(kind); });
    } else if (!hasHits && kind == ResourceCatalog::Kind::Modpack && batch.page > 1) {
        // 整页都是之前出现过的项目。用户可以继续翻页，不能把旧行留在新页或误报首次查询无结果。
        clearResults(kind, tree);
        LoadingState::finish(tree);
        batch.pageCleared = true;
        m_owner.addResourcePlaceholderRow(tree, tr("本页没有新的整合包。"));
    } else if (!hasHits) {
        const QString &query = batch.query;
        m_owner.addResourcePlaceholderRow(tree, query.isEmpty()
                                                      ? MainWindow::tr("此类别暂无内容。")
                                                      : MainWindow::tr("未搜索到「%1」。").arg(query));
    }
    updatePager(kind, batch);
}

void ResourceSearchController::updatePager(ResourceCatalog::Kind kind, const SearchBatch &batch)
{
    const QString key = ResourceCatalog::kindKey(kind);
    QWidget *pager = m_owner.m_ui->getDownloadResourcePager(key);
    if (pager == nullptr) return;
    bool hasHits = false;
    const auto results = batch.pageResults.value(batch.page);
    for (auto hit = results.cbegin(); hit != results.cend() && !hasHits; ++hit) {
        hasHits = hit->ok && !hit->hits.isEmpty();
    }
    const bool hasPageResponse = !results.isEmpty();
    pager->setVisible(hasHits || hasPageResponse || batch.page > 1);
    if (auto *label = m_owner.m_ui->getDownloadResourcePageLabel(key)) {
        label->setText(tr("第 %1 页").arg(batch.page));
    }
    if (auto *prev = m_owner.m_ui->getDownloadResourcePrevPage(key)) {
        prev->setEnabled(batch.page > 1);
    }
    if (auto *next = m_owner.m_ui->getDownloadResourceNextPage(key)) {
        const QString problem = batch.retryPage > 0
                                    ? batch.retryProblem
                                    : batch.pageProblems.value(batch.page).join(QLatin1Char('\n'));
        const bool waiting = !batch.waiting.value(batch.page).isEmpty();
        const bool canNext = batch.retryPage > 0 || knownNextPage(batch, batch.page);
        next->setEnabled(canNext);
        const QString tip = !problem.isEmpty()
                                ? problem
                                : (waiting ? tr("正在获取其他来源…") : QString());
        next->setToolTip(tip);
        next->setAccessibleDescription(problem);
        next->setText(batch.retryPage > 0 ? tr("重试下一页") : tr("下一页"));
    }
}

void ResourceSearchController::fillResourceHitRows(QTreeWidget *tree, ResourceCatalog::Kind kind,
                                      const ResourceCatalog::SearchResult &result, bool combined,
                                      int pageStart) {
    if (tree == nullptr) {
        return;
    }
    const int column = MainWindowUI::versionTreeKeyColumn();
    int rank = 0;
    int position = pageStart;
    const QString naming = kind == ResourceCatalog::Kind::Mod ? ModNameIndex::displayMode() : QString();
    const auto *names = !result.hits.isEmpty() && (naming == QLatin1String("default") ||
        naming == QLatin1String("chinese") || naming == QLatin1String("both")) ? &ModNameIndex::local() : nullptr;
    for (const ResourceCatalog::Hit &hit : result.hits) {
        auto *item = new QTreeWidgetItem;
        const bool expandedPack = kind == ResourceCatalog::Kind::Modpack && result.searchTerms.size() > 1;
        if ((combined || expandedPack) && !result.searchTerms.isEmpty() && !result.searchTerms.first().isEmpty()) {
            const auto order = ResourceCatalog::searchRankForTerms(hit, result.searchTerms, kind);
            // 只插入新行，先显示的行保持相对位置和展开状态。
            while (position < tree->topLevelItemCount()) {
                const QVariant existing = tree->topLevelItem(position)->data(column, kSearchRankRole);
                if (!existing.isValid() || order < existing.value<ResourceCatalog::SearchRank>()) break;
                ++position;
            }
            item->setData(column, kSearchRankRole, QVariant::fromValue(order));
            tree->insertTopLevelItem(position++, item);
        } else if (combined) {
            // 无关键词时按平台名次交错，保留站内顺序。
            while (position < tree->topLevelItemCount() &&
                   tree->topLevelItem(position)->data(column, kSearchSourceRankRole).toInt() <= rank) {
                ++position;
            }
            item->setData(column, kSearchSourceRankRole, rank++);
            tree->insertTopLevelItem(position++, item);
        } else {
            tree->addTopLevelItem(item);
        }
        // 身份 = project_id：图标回来时按它在树里找回这一行、点开游戏版本时按它拼版本请求。
        item->setData(column, Qt::UserRole, hit.projectId);
        // 这一条是哪一类。点最底下那一层要按它算"下到哪儿去"（见 resourceKindRole()）——
        // 存的是**分类键**（不是枚举的整数值），回来时走 kindFromCategoryKey 认，
        // 认不出来就是"这一行不是我们建的"。
        item->setData(column, MainWindowUI::resourceKindRole(), ResourceCatalog::kindKey(kind));
        // 这一条是从哪个来源搜出来的（点第二层要问对那一侧，见 resourceSourceRole()）。
        item->setData(column, MainWindowUI::resourceSourceRole(),
                      ResourceCatalog::sourceKey(hit.source));
        // 图标那一格的**身份**（带来源前缀，见 resourceIconIdRole()）：图标回来时按它认行。
        item->setData(column, MainWindowUI::resourceIconIdRole(), hit.iconCacheId());
        QString title = hit.title;
        QString suffix;
        if (names) {
            const auto match = names->match(hit.source, hit.projectId,
                ResourceCatalog::projectPageUrl(hit.source, kind, hit.slug), hit.title);
            if (match.entry && !match.entry->chinese.isEmpty()) {
                title = match.entry->chinese;
                if (naming != QLatin1String("chinese")) {
                    suffix = hit.title.simplified();
                    if (suffix.isEmpty() || suffix.compare(title, Qt::CaseInsensitive) == 0)
                        suffix = match.entry->original;
                    if (suffix.compare(title, Qt::CaseInsensitive) == 0) suffix.clear();
                }
            }
        }
        item->setText(column, title);

        // 第二行小字：「作者 · 下载量」。下载量那串字只有一处出处（formatDownloads），
        // 界面上别处显示下载量也要读它。作者缺了就少一段。
        QStringList bits;
        if (combined) bits.append(ResourceCatalog::sourceLabel(hit.source));
        if (!hit.author.isEmpty()) {
            bits.append(hit.author);
        }
        bits.append(ResourceCatalog::formatDownloads(hit.downloads));
        item->setData(column, MainWindowUI::rowSubTextRole(), bits.join(QStringLiteral(" / ")));

        // 简介一行放不下（代理只画一行、超了截断），鼠标停上去看全文。
        // 空简介不挂 tooltip —— 挂一个空的等于鼠标一停就冒一个空框。
        if (!suffix.isEmpty()) {
            const QString names = QStringLiteral("%1 · %2").arg(title, suffix);
            item->setData(column, VersionTreeDelegate::titleSuffixRole(), suffix);
            item->setData(column, Qt::AccessibleTextRole, names);
            const QString description = hit.description.isEmpty() ? QString()
                : QLatin1Char('\n') + hit.description;
            item->setToolTip(column, names + description);
        } else if (!hit.description.isEmpty()) {
            item->setToolTip(column, hit.description);
        }

        // 第二层：游戏版本。**不用再问接口** —— 搜索响应里本来就带着"这个资源支持哪些
        // 游戏版本"（Hit::gameVersions）。顺序由 gameVersionChoices() 统一成"新的在前"。
        // 第二层**一律折**（`false`）：那枚「显示快照版」勾选框在详情页顶上，这一棵树
        // 没有它 —— 要的是"快照版归到对应的大版本里"，这一层就是那句话的落点。
        const QStringList choices = ResourceCatalog::gameVersionChoices(hit.gameVersions, false);
        if (choices.isEmpty()) {
            // 一个游戏版本都没列（数据包那类）。摆一行灰的说清楚 —— 不然这一行看着能展开、
            // 点开却是空的。
            m_owner.addResourcePlaceholderChild(item,
                                                MainWindow::tr("此资源未列出支持的游戏版本。"));
        }
        QStringList rows;
        for (const QString &gameVersion : choices) {
            const QString row = downloadVersionRowKey(gameVersion);
            if (!rows.contains(row)) rows.append(row);
        }
        for (const QString &row : rows) {
            auto *gameItem = new QTreeWidgetItem(item);
            // 身份 = 行 key（26.x 或 1.21）。第三层点开才建。
            gameItem->setData(column, Qt::UserRole, row);
            gameItem->setText(column, row);
        }

        // 整条 hit 存一份（键就是上面那个图标身份，也是"这一行是哪个资源"的钥匙）。
        // 条目上那四个角色装不下简介 / slug / 更新时间，而点开详情页三样都要
        // （见 m_owner.m_resourceHits 那段 NOTE）。
        m_owner.m_resourceHits.insert(hit.iconCacheId(), hit);
        // 图标位从一开始就留着（#188）：没到之前代理画中性占位块，到了原位换上，文字不动。
        item->setData(column, MainWindowUI::rowIconPendingRole(), true);
        // 图标**最后**要：ResourceStore 命中内存缓存时是同步发 iconReady 的，那一行得先在
        // 那儿（见 requestIcon 的 NOTE）—— 所以这一句必须排在最后。
        // 收的是整条 hit 不是 id：要挑地址（能用 webp 就走那条小 7 倍的，见 requestIcon）。
        m_owner.m_resourceStore->requestIcon(hit);
    }
}

void ResourceSearchController::onResourceSearchFinished(const QString &requestKey,
                                         const ResourceCatalog::SearchResult &response, bool preview) {
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    ResourceCatalog::Source fromSource = ResourceCatalog::Source::Modrinth;
    if (!m_owner.kindForSearchRequestKey(requestKey, &kind, &fromSource)) {
        return;
    }
    const QString key = ResourceCatalog::kindKey(kind);
    auto batch = m_searchBatches.find(key);
    if (batch == m_searchBatches.end() || !batch->inFlight.contains(fromSource) ||
        !m_owner.downloadFilterSources(kind).contains(fromSource)) {
        return;
    }
    QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(key);
    if (tree == nullptr) {
        m_searchBatches.erase(batch);
        return;
    }
    const auto appendHits = [&](const ResourceCatalog::SearchResult &result) {
        if (!result.ok || result.hits.isEmpty()) return;
        if (!batch->pageCleared) {
            clearResults(kind, tree);
            LoadingState::finish(tree);
            batch->pageCleared = true;
            batch->pageDisplayed.clear();
        }
        auto additions = result;
        additions.hits.removeIf([&batch](const auto &hit) {
            const QString id = hit.iconCacheId();
            if (batch->pageDisplayed.contains(id)) return true;
            batch->pageDisplayed.insert(id);
            return false;
        });
        if (!additions.hits.isEmpty()) fillResourceHitRows(tree, kind, additions, batch->combined, 0);
    };
    if (preview) {
        // 不改游标、不提前结束等待，也不替用户切回第一页。
        if (batch->page == 1 && batch->inFlight.value(fromSource) == 1) appendHits(response);
        return;
    }
    const int page = batch->inFlight.take(fromSource);
    batch->waiting[page].remove(fromSource);
    auto result = response;
    if (kind == ResourceCatalog::Kind::Modpack && page > 1 && result.searchTerms.size() > 1) {
        // 同一项目可能在全名的第 1 页、缩写的第 2 页。先按平台去掉前页已展示的项目，
        // 再缓存和显示本页。游标仍按平台原始响应递进，回翻时也无需重新查网。
        QSet<QString> earlier;
        for (int previous = 1; previous < page; ++previous) {
            const auto hits = batch->pageResults.value(previous).value(fromSource).hits;
            for (const auto &hit : hits) earlier.insert(hit.projectId);
        }
        result.hits.removeIf([&earlier](const auto &hit) { return earlier.contains(hit.projectId); });
        result.totalHits = static_cast<int>(result.hits.size());
    }
    batch->pageResults[page][fromSource] = result;
    if (result.ok && !result.nextPages.isEmpty()) {
        batch->pageCursors[page + 1][fromSource] = result.nextPages;
    } else {
        batch->pageCursors[page + 1].remove(fromSource);
    }
    if (!result.ok || !result.problem.isEmpty()) {
        const QString problem = batch->combined
            ? QStringLiteral("%1: %2").arg(ResourceCatalog::sourceLabel(fromSource), result.problem)
            : result.problem;
        batch->pageProblems[page].append(problem);
        m_owner.appendLog(TextMarks::failed(tr("搜索%1失败：%2").arg(ResourceCatalog::kindLabel(kind), problem)));
    }

    if (page != batch->page) {
        if (page == batch->page - 1 && batch->waiting[batch->page].isEmpty()) {
            for (const auto source : m_owner.downloadFilterSources(kind)) {
                if (batch->pageResults.value(batch->page).contains(source)) continue;
                if (batch->inFlight.contains(source)) continue;
                startSource(kind, batch.value(), batch->page, source, true);
            }
        }
        if (page == batch->page + 1 && batch->waiting[page].isEmpty()) {
            batch->prefetched.insert(page);
        }
        updatePager(kind, batch.value());
        return;
    }

    appendHits(result);
    if (!batch->waiting[batch->page].isEmpty()) {
        updatePager(kind, batch.value());
        return;
    }
    if (batch->settledPage == batch->page) {
        updatePager(kind, batch.value());
        return;
    }
    finalizeCurrentPage(kind, batch.value(), tree);
}

void ResourceSearchController::onResourceIconReady(const QString &iconId, const QPixmap &icon) {
    // 图标位从建行起就留着（rowIconPendingRole，图没到时代理画占位块，#188），这里只把图换上。
    // 没有图标（作者没传过 / 这次没取到 / 被限流）换成这一族的默认图标（拼图，和文件管理那几页
    // 同一个字形，见 VersionIcons::puzzleMark），不留一块空着的占位块。
    // NOTE: **不是错误**、不弹窗：项目没上传过图标是完全正常的一件事。
    QPixmap mark = icon;
    if (mark.isNull()) {
        mark = VersionIcons::puzzleMark(MainWindowUI::resourceTreeIconSize(), Theme::tokens().secondary);
    }
    const int column = MainWindowUI::versionTreeKeyColumn();
    // 按**图标身份**（`Hit::iconCacheId()`，见 resourceIconIdRole）找回**现在**树上那一行 ——
    // 不按裸 project_id：两个来源的 id 空间会撞，撞上就是把另一个来源同号那个资源的图标
    // 画到这一行上（而且不报错）。也不存条目指针：重搜会把整棵树清掉，存下来的指针就是
    // 悬空的 —— 按身份找，找得到才画，找不到就什么都不做。
    for (ResourceCatalog::Kind kind : ResourceCatalog::allKinds()) {
        QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(ResourceCatalog::kindKey(kind));
        if (tree == nullptr) {
            continue;
        }
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            QTreeWidgetItem *item = tree->topLevelItem(i);
            if (item->data(column, MainWindowUI::resourceIconIdRole()).toString() != iconId) {
                continue;
            }
            item->setData(column, MainWindowUI::rowIconRole(), mark);
            item->setData(column, MainWindowUI::rowIconPendingRole(), false);
            item->setData(column, MainWindowUI::rowIconArrivedRole(), QDateTime::currentMSecsSinceEpoch());
        }
    }
    // 详情页正开着、回来的又正好是它那一张 → 换上头卡那一格。
    //
    // NOTE: 判据是**图标身份**而不是"页开着"就换：图标是一条一条回来的，页上那一格只该
    // 认自己这一条（换个说法：这是同一套"按身份认行"的规矩，只不过这儿认的是那一页）。
    // 头卡那一格比列表大（64 vs 32），缩放由那一页自己做（见 setIcon）。
    const auto &pageState = m_owner.m_resourcePage->state();
    if (pageState.open && iconId == pageState.iconKey
        && m_owner.m_resourcePage->page() != nullptr) {
        // 没取到就换默认图标（拼图），不让占位块一直留着（#188）。
        m_owner.m_resourcePage->page()->setIcon(
            icon.isNull() ? VersionIcons::puzzleMark(MainWindowUI::resourceTreeIconSize() * 2, Theme::tokens().secondary) : icon);
    }

    // ---------- 「文件管理」那几页----------
    //
    // 同一个身份也可能是**实例里某个文件**换来的那一个（见 requestInstanceFileIcons）——
    // 这一格和上面那棵树是两回事（那边是"搜出来的资源"，这边是"盘上躺着的文件"），
    // 所以两条路都要走一遍，谁都不抢谁。
    //
    // 这一句**必须排在 m_owner.m_resourceStore->requestIcon() 之后**（也就是"图标回来时"）：
    // 盘上已经有缓存的话 requestIcon() 是**同步**发 iconReady 的（见它那条 NOTE），
    // 所以这里是"记了账、立刻就用上"，而记账那一步在 requestIcon 之前就写完了。
    m_owner.m_instanceIconController->rememberResourceIcon(iconId, icon);
}

void ResourceSearchController::onResourceItemActivated(QTreeWidgetItem *item) {
    if (item == nullptr) {
        return;
    }
    // 灰的那些（「正在搜索…」「没有搜到…」「正在获取…」「这个游戏版本上没有…」）不是能点的
    // 东西：点它什么都不该发生。放在最前面 —— "点不动"这件事对三层是同一个道理。
    if (item->isDisabled()) {
        return;
    }
    const int depth = m_owner.resourceRowDepth(item);
    if (depth == 0 || depth == 1) {
        // 第一层（一个资源）和第二层（一个游戏版本）都是**只展开 / 收起**：
        // "点开"是"看看有什么"，看一眼不等于选了它。
        const bool expand = !item->isExpanded();
        item->setExpanded(expand);
        if (depth == 1 && expand) requestResourceVersions(item);
        return;
    }
    if (depth == 2) {
        // 第三层（一个版本号）：**这一下就是"下它"**。
        downloadResourceVersion(item);
    }
}

bool ResourceSearchController::requestResourceVersions(QTreeWidgetItem *item) {
    const QTreeWidgetItem *resourceItem = item->parent();
    const QString projectId = resourceItem == nullptr
                                  ? QString()
                                  : resourceItem->data(MainWindowUI::versionTreeKeyColumn(),
                                                       Qt::UserRole).toString();
    // 这一条是从哪个来源搜出来的（见 resourceSourceRole()）：**必须问对那一侧** ——
    // 两个来源的 id 空间会撞，问错了不报错，只会显示另一个资源的版本列表。
    // 认不出来（那一行不是我们建的）就当 Modrinth，和"没选来源"的默认一致。
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    if (resourceItem != nullptr) {
        ResourceCatalog::sourceFromKey(
            resourceItem->data(MainWindowUI::versionTreeKeyColumn(),
                               MainWindowUI::resourceSourceRole()).toString(),
            &source);
    }
    const QString gameVersion =
        item->data(MainWindowUI::versionTreeKeyColumn(), Qt::UserRole).toString();
    if (projectId.isEmpty() || gameVersion.isEmpty()) {
        return false;
    }
    QString loader;
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    if (ResourceCatalog::kindFromCategoryKey(resourceItem->data(MainWindowUI::versionTreeKeyColumn(),
            MainWindowUI::resourceKindRole()).toString(), &kind) && kind == ResourceCatalog::Kind::Mod) {
        loader = detailFilters(kind, m_owner.m_downloadReturn.instanceId, /*fromSearch=*/true).loader;
    }
    // 26.x 是本地归并出来的行：问接口时不要带单个版本号，回来在 fillResourceVersionRows()
    // 里按 series 过滤；否则接口只认 26.1 这种精确值，这一行会是空的。
    const QString requestVersion = isDownloadVersionSeriesKey(gameVersion) ? QString() : gameVersion;
    const QString key = ResourceCatalog::versionsRequestKey(projectId, gameVersion, loader, source);
    const int column = MainWindowUI::versionTreeKeyColumn();
    if (item->childCount() > 0 && item->data(column, kVersionsRequestKeyRole).toString() == key) {
        if (kind != ResourceCatalog::Kind::Modpack) return false;
        const QString revision = m_owner.m_resourceStore->modpackVersionsRevision(projectId, source);
        if (!revision.isEmpty() && item->data(column, kPackRevisionRole).toString() == revision) return false;
    }
    item->setData(column, kPackRevisionRole, {});
    qDeleteAll(item->takeChildren());
    LoadingState::beginRow(item, MainWindow::tr("正在获取…"));
    item->setData(MainWindowUI::versionTreeKeyColumn(), kVersionsRequestKeyRole, key);
    if (kind == ResourceCatalog::Kind::Modpack) {
        m_owner.m_resourceStore->fetchModpackVersions(key, projectId, source);
    } else {
        m_owner.m_resourceStore->fetchVersions(key, projectId, source, requestVersion, loader, /*allPages=*/true);
    }
    return true;
}

void ResourceSearchController::appendVersionProgress(QTreeWidgetItem *parent, const QString &problem,
                                                    std::function<void()> retry) {
    if (problem.isEmpty()) {
        LoadingState::beginRow(parent, tr("正在加载其余版本…"));
        return;
    }
    auto *row = new QTreeWidgetItem;
    parent->insertChild(0, row);
    row->setToolTip(0, problem);
    LoadingState::failRow(row, tr("部分版本未加载，已获取的版本仍可下载。"), std::move(retry));
}

void ResourceSearchController::fillResourceVersionRows(QTreeWidgetItem *gameItem,
                                        const QList<ResourceCatalog::VersionEntry> &versions,
                                        const QString &problem, bool preview) {
    if (gameItem == nullptr) {
        return;
    }
    // 首次移除占位行，刷新时移除上一份清单的版本行。
    while (gameItem->childCount() > 0) {
        delete gameItem->takeChild(0);
    }
    const int column = MainWindowUI::versionTreeKeyColumn();

    const QString rowKey = gameItem->data(column, Qt::UserRole).toString();
    const QString series = downloadVersionSeries(rowKey);
    const bool pack = gameItem->parent() && gameItem->parent()->data(column, MainWindowUI::resourceKindRole())
                         .toString() == ResourceCatalog::kindKey(ResourceCatalog::Kind::Modpack);
    QList<ResourceCatalog::VersionEntry> shown;
    shown.reserve(versions.size());
    for (const ResourceCatalog::VersionEntry &version : versions) {
        if (!pack && series.isEmpty()) {
            shown.append(version);
            continue;
        }
        for (const QString &gameVersion : version.gameVersions) {
            if (pack ? downloadVersionRowKey(ResourceCatalog::majorGameVersionOf(gameVersion)) == rowKey
                     : ResourceCatalog::gameVersionSeriesOf(gameVersion).section(QLatin1Char('.'), 0, 0) == series) {
                shown.append(version);
                break;
            }
        }
    }
    const QString key = gameItem->data(column, kVersionsRequestKeyRole).toString();
    if (pack && (preview || !problem.isEmpty())) gameItem->setData(column, kPackRevisionRole, {});
    if (!key.isEmpty()) m_owner.m_resourceVersions.insert(key, shown);
    const auto retry = [this, gameItem] {
        qDeleteAll(gameItem->takeChildren());
        requestResourceVersions(gameItem);
    };
    if (shown.isEmpty() && !preview) {
        if (problem.isEmpty()) {
            m_owner.addResourcePlaceholderChild(gameItem, MainWindow::tr("此游戏版本暂无可下载的版本。"));
        } else {
            LoadingState::failRow(LoadingState::beginRow(gameItem), problem, retry);
        }
        return;
    }

    // 三层行前面那个图标：跟着它所属的那个资源（同一列里三个草方块会让人以为是三个
    // Minecraft 版本）。资源那条的图标是异步回来的，这里读到的可能还是空的 —— 那就
    // 按默认规矩留给代理（空的等于没给）。
    const QVariant resourceIcon =
        gameItem->parent() == nullptr
            ? QVariant()
            : gameItem->parent()->data(column, MainWindowUI::rowIconRole());

    for (const ResourceCatalog::VersionEntry &version : shown) {
        auto *item = new QTreeWidgetItem(gameItem);
        // 身份 = 版本 **id**（不是版本号）：点它那一下要拿它回 m_owner.m_resourceVersions 里换
        // "这一版的文件是哪几个"，而文件清单是按 id 找的。
        item->setData(column, Qt::UserRole, version.id);
        // 正文写**文件名**：接下来要落到 mods/ 里的就是这个名字（作者给这一版起的名字
        // 常常已经在文件名里写全了，两个都写一行放不下）。
        const ResourceCatalog::FileEntry *file = version.primaryFile();
        item->setText(column, file == nullptr ? version.versionNumber : file->filename);
        // 第二行小字：release/beta/alpha · 加载器 · 发布日期（各缺各的就不补）。
        QStringList bits;
        if (!version.versionType.isEmpty()) {
            bits.append(version.versionType);
        }
        if (!version.loaders.isEmpty()) {
            bits.append(version.loaders.join(QLatin1Char('/')));
        }
        if (!version.datePublished.isEmpty()) {
            // ISO 8601（`T…`）只取日期那一段。
            bits.append(version.datePublished.left(10));
        }
        item->setData(column, MainWindowUI::rowSubTextRole(), bits.join(QStringLiteral(" / ")));
        if (resourceIcon.isValid()) {
            item->setData(column, MainWindowUI::rowIconRole(), resourceIcon);
        }
    }
    if (preview || !problem.isEmpty()) appendVersionProgress(gameItem, problem, retry);
}

void ResourceSearchController::onResourceVersionsFinished(const QString &requestKey,
                                           const QList<ResourceCatalog::VersionEntry> &versions,
                                           const QString &problem, bool preview) {
    const int column = MainWindowUI::versionTreeKeyColumn();
    // 任一入口取得新清单，同步已经查过的版本行及其下载信息。复用同一份清单时保留选择。
    const auto syncPackRows = [&](QTreeWidgetItem *hit) {
        const auto projectId = hit->data(column, Qt::UserRole).toString();
        ResourceCatalog::Source source;
        if (!ResourceCatalog::sourceFromKey(hit->data(column, MainWindowUI::resourceSourceRole()).toString(),
                                            &source)) return;
        const QString revision = m_owner.m_resourceStore->modpackVersionsRevision(projectId, source);
        for (int i = 0; i < hit->childCount(); ++i) {
            auto *row = hit->child(i);
            if (row->data(column, kVersionsRequestKeyRole).toString().isEmpty()) continue;
            if (!revision.isEmpty() && row->data(column, kPackRevisionRole).toString() == revision) continue;
            fillResourceVersionRows(row, versions, {});
            row->setData(column, kPackRevisionRole, revision);
        }
    };
    // 先看是不是**详情页**那一发（钥匙里游戏版本、加载器都是空的，和树上那些一定带一个
    // 游戏版本的钥匙不会撞，见 openResourceDetailPage）。
    auto &resourcePage = m_owner.m_resourcePage->state();
    if (resourcePage.open && requestKey == resourcePage.requestKey) {
        m_owner.m_resourcePage->setVersions(versions, problem, preview);
        if (resourcePage.kind == ResourceCatalog::Kind::Modpack && !preview && problem.isEmpty()) {
            auto *tree = m_owner.m_ui->getDownloadResourceTree(ResourceCatalog::kindKey(resourcePage.kind));
            for (int i = 0; tree && i < tree->topLevelItemCount(); ++i) {
                auto *hit = tree->topLevelItem(i);
                if (hit->data(column, MainWindowUI::resourceIconIdRole()).toString() == resourcePage.iconKey)
                    syncPackRows(hit);
            }
        }
        return;
    }
    // 请求键随版本行保存，切换实例后迟到的结果不会落到不同加载器的列表上。
    for (ResourceCatalog::Kind kind : ResourceCatalog::allKinds()) {
        QTreeWidget *tree = m_owner.m_ui->getDownloadResourceTree(ResourceCatalog::kindKey(kind));
        if (tree == nullptr) {
            continue;
        }
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            QTreeWidgetItem *resourceItem = tree->topLevelItem(i);
            if (resourceItem->data(column, Qt::UserRole).toString().isEmpty()) {
                continue;
            }
            for (int j = 0; j < resourceItem->childCount(); ++j) {
                QTreeWidgetItem *gameItem = resourceItem->child(j);
                const QString gameVersion = gameItem->data(column, Qt::UserRole).toString();
                const QString sentKey = gameItem->data(column, kVersionsRequestKeyRole).toString();
                if (gameVersion.isEmpty() || sentKey != requestKey) {
                    continue;
                }
                if (kind == ResourceCatalog::Kind::Modpack) {
                    if (!preview && problem.isEmpty()) {
                        syncPackRows(resourceItem);
                        return;
                    }
                    // 新请求发出时会清掉标识。另一个入口已补齐清单后，忽略迟到的预览或错误。
                    if (!gameItem->data(column, kPackRevisionRole).toString().isEmpty()) return;
                }
                fillResourceVersionRows(gameItem, versions, problem, preview);
                return;
            }
        }
    }
    // 树里找不到对应的行 = 用户重搜过了，这一发的结果已经不是现在这棵树上的东西了。
    // 丢掉是对的 —— 把旧结果填进新列表比丢掉糟得多。
}

void ResourceSearchController::downloadResourceVersion(QTreeWidgetItem *item) {
    if (item == nullptr) {
        return;
    }
    const int column = MainWindowUI::versionTreeKeyColumn();
    QTreeWidgetItem *gameItem = item->parent();
    QTreeWidgetItem *resourceItem = gameItem == nullptr ? nullptr : gameItem->parent();
    if (gameItem == nullptr || resourceItem == nullptr) {
        return;
    }
    ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
    if (!ResourceCatalog::kindFromCategoryKey(
            resourceItem->data(column, MainWindowUI::resourceKindRole()).toString(), &kind)) {
        return;  // 这一行不是我们建的（正常走不到）
    }
    // 整合包在展开时刷新。点击已显示的首批文件时不要清空行或重新发起分页。
    if (kind != ResourceCatalog::Kind::Modpack && requestResourceVersions(gameItem)) return;
    const QString versionId = item->data(column, Qt::UserRole).toString();
    // 这一版的文件清单：随"点开游戏版本"那一发回来的。没有它就下不了（正常走不到 ——
    // 有第三层这些行就说明那一发回来过）。说清楚，别静静地什么都不做。
    //
    ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
    ResourceCatalog::sourceFromKey(
        resourceItem->data(column, MainWindowUI::resourceSourceRole()).toString(), &source);
    const QString requestKey = gameItem->data(column, kVersionsRequestKeyRole).toString();
    const auto cached = m_owner.m_resourceVersions.constFind(requestKey);
    if (cached == m_owner.m_resourceVersions.constEnd()) {
        InlineMessage::warning(m_owner.m_ui->overlay(), MainWindow::tr("下载失败"),
            MainWindow::tr("尚未获取此版本的下载信息。请折叠后重新展开上方的游戏版本，然后重试。"));
        return;
    }
    const ResourceCatalog::VersionEntry *chosen = nullptr;
    for (const ResourceCatalog::VersionEntry &entry : *cached) {
        if (entry.id == versionId) {
            chosen = &entry;
            break;
        }
    }
    if (chosen == nullptr) {
        // 行在、清单里没有它 = 这一行是上一次搜索留下的（重搜过）。用户没做错什么，不弹窗。
        return;
    }
    // 剩下的（选哪个实例、落到哪个目录、文件清单、加载器那道闸）详情页那条路也要走一遍，
    // 全在 installResourceVersion 里 —— **这一条路不自己再算一份**。
    const QString projectIconId = resourceItem->data(column, MainWindowUI::resourceIconIdRole()).toString();
    m_owner.installResourceVersion(kind, resourceItem->text(column), *chosen, source, projectIconId);
}

