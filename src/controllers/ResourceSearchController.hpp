#pragma once
#include <QCoreApplication>
#include <QHash>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <functional>
#include "download/ResourceCatalog.hpp"

class MainWindow;
class QTreeWidget;
class QTreeWidgetItem;

// Owns this workflow and its transient state; shared session caches stay with MainWindow.
class ResourceSearchController final : public QObject {
    Q_DECLARE_TR_FUNCTIONS(ResourceSearchController)
public:
    explicit ResourceSearchController(MainWindow *owner);
    void startResourceSearch(ResourceCatalog::Kind kind);
    struct DetailFilters {
        QString gameVersion;
        QString loader;
    };
    /// 直接查看实例文件用实例条件。从下载树进入时只采纳同一来路已提交的搜索。
    DetailFilters detailFilters(ResourceCatalog::Kind kind, const QString &instanceId, bool fromSearch) const;
    void clearResourceSearch(ResourceCatalog::Kind kind);
    void loadNextPage(ResourceCatalog::Kind kind);
    void loadPreviousPage(ResourceCatalog::Kind kind);
    /// 当前显示的是第几页（1 起）；没搜过回 0。
    int currentPage(ResourceCatalog::Kind kind) const;
    /// 这一页之后还有没有下一页。
    bool hasNextPage(ResourceCatalog::Kind kind) const;
    /// 预取下一页（默认开）。验证工程关掉它好把"翻页"和"预取"分开量。
    static void setPrefetchNextPageForTest(bool enabled);
    void fillResourceHitRows(QTreeWidget *tree, ResourceCatalog::Kind kind,
                                      const ResourceCatalog::SearchResult &result,
                                      bool combined = false, int pageStart = 0);
    void onResourceSearchFinished(const QString &requestKey,
                                  const ResourceCatalog::SearchResult &result, bool preview = false);
    void onResourceIconReady(const QString &iconId, const QPixmap &icon);
    void onResourceItemActivated(QTreeWidgetItem *item);
    /// 展开游戏版本时按当前下载来路刷新列表，返回是否已发起请求。
    bool requestResourceVersions(QTreeWidgetItem *gameItem);
    void fillResourceVersionRows(QTreeWidgetItem *gameItem,
                                        const QList<ResourceCatalog::VersionEntry> &versions,
                                        const QString &problem, bool preview = false);
    void onResourceVersionsFinished(const QString &requestKey,
                                           const QList<ResourceCatalog::VersionEntry> &versions,
                                           const QString &problem, bool preview = false);
    static void appendVersionProgress(QTreeWidgetItem *parent, const QString &problem,
                                      std::function<void()> retry);
    void downloadResourceVersion(QTreeWidgetItem *item);
private:
    MainWindow &m_owner;
    void clearResults(ResourceCatalog::Kind kind, QTreeWidget *tree);
    struct SearchBatch {
        QString query;
        QString gameVersion;
        QString instanceId;
        QString loaderName;
        QString category;
        QHash<ResourceCatalog::Source, QString> loaders;
        /// 取第 N 页要带上的游标；`pageCursors[1]` 是空表（第一页不需要游标）。
        QHash<int, QHash<ResourceCatalog::Source, QList<ResourceCatalog::SearchCursor>>> pageCursors;
        /// 第 N 页每个来源的结果（翻回上一页时直接重画，不再发请求）。
        QHash<int, QHash<ResourceCatalog::Source, ResourceCatalog::SearchResult>> pageResults;
        /// 第 N 页各自的失败说明（按页存：迟到的失败不该写到别的页上）。
        QHash<int, QStringList> pageProblems;
        /// 每个来源正在取哪一页。同一来源同一时间只有一发（`ResourceStore` 用一把钥匙），
        /// 所以翻页时"游标已经有的来源"可以先改道，"还没有的"留在原页等它回信再补。
        QHash<ResourceCatalog::Source, int> inFlight;
        /// 第 N 页还在等哪些来源。
        QHash<int, QSet<ResourceCatalog::Source>> waiting;
        /// 第 N 页已经发过请求的来源（预取/重试用，避免重复发）。
        QHash<int, QSet<ResourceCatalog::Source>> requested;
        QSet<int> prefetched;
        int page = 1;           // 正在显示的那一页
        int lastPage = 0;       // 从哪一页翻过来的（整页失败时退回去）
        int retryPage = 0;      // 失败的那一页；>0 时「重试下一页」重试它
        QString retryProblem;   // 那一页失败的原因（翻页条的悬停提示用）
        int settledPage = -1;   // 已经收过尾的那一页（迟到的来源只追加，不再收尾）
        bool pageCleared = false;
        QSet<QString> pageDisplayed;
        bool combined = false;
    };
    void requestPage(ResourceCatalog::Kind kind, ResourceCatalog::Source source,
                     const SearchBatch &batch, const QList<ResourceCatalog::SearchCursor> &pages = {});
    void goToPage(ResourceCatalog::Kind kind, int target);
    void reloadPage(ResourceCatalog::Kind kind);
    int startSource(ResourceCatalog::Kind kind, SearchBatch &batch, int page,
                    ResourceCatalog::Source source, bool silent);
    int startPage(ResourceCatalog::Kind kind, SearchBatch &batch, int page, bool silent);
    void prefetchNext(ResourceCatalog::Kind kind, SearchBatch &batch);
    bool knownNextPage(const SearchBatch &batch, int page) const;
    void renderPage(ResourceCatalog::Kind kind, SearchBatch &batch, QTreeWidget *tree);
    void finalizeCurrentPage(ResourceCatalog::Kind kind, SearchBatch &batch, QTreeWidget *tree);
    void finishPageDisplay(ResourceCatalog::Kind kind, SearchBatch &batch, QTreeWidget *tree);
    void updatePager(ResourceCatalog::Kind kind, const SearchBatch &batch);
    QHash<QString, SearchBatch> m_searchBatches;
    static bool s_prefetchNextPage;
};
