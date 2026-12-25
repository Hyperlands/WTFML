/**
 * @file LauncherCacheJanitor.hpp
 * @brief 盘点并回收 `<游戏目录>/versions/.wtfml/cache` 里只增不减的那几类目录（#471）。
 *
 * 【谁在涨】
 * - `cache/agent-workspaces/<工作区 id>/`：`repair.begin` 与绑事务的测试启动各留一份整实例副本，
 *   事务收尾只改登记状态、不删物理目录（`AgentRepairRunner::finish()`）。
 * - `cache/instance-upgrades/<事务号>/original|replaced/`：原地升级提交后留下的回滚材料。
 * - `core-staging` / `loader-work` / `operation-staging` 下过期的 UUID 暂存。
 * - `cache/operation-reports/` 里越攒越多的旧报告。
 *
 * 【判据一律从严】
 * 只删登记过、路径正好等于预期、事务已经结束的那几份；活动事务、未收尾的事务、拿不到锁的
 * 目录和任何未知目录都不碰。删除走 `removeTreeWithoutFollowingLinks()`：链接只摘本身，不追进去。
 *
 * 这一层不碰界面：扫描、删除、启动时保守回收三个入口都是纯逻辑，调用方在后台线程里用。
 */

#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>

namespace LauncherCacheJanitor {

/// 过期暂存的默认阈值（30 分钟），与 `FolderManager` 的 `kStaleWorkDirMs` 同一条线。
inline constexpr qint64 kDefaultStaleStagingMs = 30LL * 60 * 1000;

/// 工作区副本在事务结束后默认保留几天（启动自动回收用）。
inline constexpr int kDefaultWorkspaceRetentionDays = 7;

/// `operation-reports` 默认保留最近几份。
inline constexpr int kDefaultReportKeepCount = 50;

enum class Category {
    AgentWorkspace,   ///< 智能体修复事务 / 测试启动留下的整实例副本
    UpgradeRollback,  ///< 原地升级的回滚材料（`original/` 与 `replaced/`）
    StaleStaging,     ///< 过期的 UUID 暂存（核心暂存、加载器隔离工作区、文件操作暂存）
    OldReport,        ///< 超出保留条数的操作报告
};

struct Item {
    Category category = Category::AgentWorkspace;
    QString id;            ///< 目录名（工作区 id / 事务号 / UUID / 报告文件名）
    QString path;          ///< 绝对路径
    qint64 bytes = 0;      ///< 这一份占多少字节（`Options::measure` 为假时是 0）
    QDateTime lastTouched; ///< 最后一次被写的时间（判保留期用）
    /// 判据成立、可以删。为假时 `reason` 说明为什么不动它。
    bool reclaimable = false;
    /// 启动时的保守档会删它（只有"确定没人要"的那几类）。
    bool autoClean = false;
    QString reason;        ///< 不动它的原因（内部文字，不进界面）
};

struct Options {
    /// 统计字节数（要整棵树 stat 一遍；启动自动回收那一趟关掉）。
    bool measure = true;
    /// 工作区副本在事务结束后保留几天。
    int workspaceRetentionDays = kDefaultWorkspaceRetentionDays;
    /// `operation-reports` 保留最近几份。
    int reportKeepCount = kDefaultReportKeepCount;
    /// 暂存多久没人碰算过期。
    qint64 staleStagingMs = kDefaultStaleStagingMs;
    /// 工作区登记目录；空 = `AgentPaths::workspaceRecordsDir()`。
    QString workspaceRecordsRoot;
    /// 修复事务记录目录；空 = `AgentPaths::transactionsDir()`。
    QString transactionRoot;
};

struct CleanResult {
    QStringList removed;  ///< 删掉的路径
    QStringList failed;   ///< 判据成立但删不掉的路径
    qint64 freedBytes = 0; ///< 按调用方给的那份清单算出来的释放量
};

/// 扫出当前游戏目录里可回收与不可回收的条目（不可回收的带原因）。
QList<Item> scan(const QString &gameDir, const Options &options = Options());

/// 只删 @p requested 里点名的、且重新扫一遍后判据仍然成立的那几份。
/// 重新扫描是为了不让调用方把任意路径塞进来：清单里没有的路径一个字节都不动。
CleanResult clean(const QString &gameDir, const QList<Item> &requested,
                  const Options &options = Options());

/// 启动时的保守回收：只删 `autoClean` 为真的条目（已结束事务的工作区副本、过期暂存）。
CleanResult autoClean(const QString &gameDir, const Options &options = Options());

/// 类别在界面上的名字。
QString categoryLabel(Category category);

}  // namespace LauncherCacheJanitor
