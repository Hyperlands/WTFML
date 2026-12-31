/**
 * @file LauncherCacheJanitor.hpp
 * @brief 盘点并回收 `<游戏目录>/versions/.wtfml/cache` 里只增不减的那几类目录（#471、#519）。
 *
 * 【谁在涨】
 * - `cache/agent-workspaces/<工作区 id>/`：`repair.begin` 与绑事务的测试启动各留一份整实例副本，
 *   事务收尾只改登记状态、不删物理目录（`AgentRepairRunner::finish()`）。
 * - `cache/instance-upgrades/<事务号>/original|replaced/`：原地升级提交后留下的回滚数据。
 * - `core-staging` / `loader-work` / `operation-staging` 下过期的 UUID 暂存。
 * - `cache/operation-reports/` 里越攒越多的旧报告。
 * - `cache/backups/instances/` 底下的实例快照 zip（#519）：原地升级前打的那份完整快照实测单个
 *   8.5 GiB，事务目录不在了就再没人回收；还原前的安全快照同理。
 * - `cache/backups/files/<备份 id>/`（#519）：智能体写文件、修复、装资源之前的备份。
 *   `cache/backups/worlds/` 不在这一层：世界备份是用户存档数据，不归清理缓存管。
 *
 * 【判据一律从严】
 * 只删登记过、路径正好等于预期、事务已经结束的那几份；活动事务、未收尾的事务、拿不到锁的
 * 目录和任何未知目录都不碰。删除走 `removeTreeWithoutFollowingLinks()`：链接只摘本身，不追进去。
 *
 * 【两类备份的标记】
 * 「程序自己做出来的」和「用户点出来的」靠盘上已有的两样东西分：
 * - zip：文件名里的安全记号（`before-restore-` 与两个历史前缀）+ 清单里的 `safety`；
 * - Files 备份：清单里的 `trigger`（`fs.write` / `before-restore` / `repair.commit` /
 *   `resources.install` 是程序顺手做的，`backup.create` 是用户让智能体备的）。
 * 只有程序自己做的那几份才进启动那趟自动回收。
 *
 * 这一层不碰界面：扫描、删除、启动时保守回收三个入口都是纯逻辑，调用方在后台线程里用。
 */

#pragma once

#include <QDateTime>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

namespace LauncherCacheJanitor {

/// 过期暂存的默认阈值（30 分钟），与 `FolderManager` 的 `kStaleWorkDirMs` 同一条线。
inline constexpr qint64 kDefaultStaleStagingMs = 30LL * 60 * 1000;

/// 工作区副本在事务结束后默认保留几天（启动自动回收用）。
inline constexpr int kDefaultWorkspaceRetentionDays = 7;

/// `operation-reports` 默认保留最近几份。
inline constexpr int kDefaultReportKeepCount = 50;

/// 程序自己做的备份落盘超过几天算旧（启动自动回收用，#519）。
inline constexpr int kDefaultProgramBackupRetentionDays = 7;

/// 每个实例最新几份 Files 备份不自动删（沿用 `BackupFiles::pruneFilesBackups()` 的 `exemptNewest`）。
inline constexpr int kDefaultFilesExemptNewest = 5;

enum class Category {
    AgentWorkspace,     ///< 智能体修复事务 / 测试启动留下的整实例副本
    UpgradeRollback,    ///< 原地升级的回滚数据（`original/` 与 `replaced/`）
    StaleStaging,       ///< 过期的 UUID 暂存（核心暂存、加载器隔离工作区、文件操作暂存）
    OldReport,          ///< 超出保留条数的操作报告
    InstanceSnapshot,   ///< `cache/backups/instances/*.zip`（#519）
    AgentFilesBackup,   ///< `cache/backups/files/<备份 id>/`（#519）
};

struct Item {
    Category category = Category::AgentWorkspace;
    QString id;            ///< 目录名（工作区 id / 事务号 / UUID / 报告文件名 / 快照文件名 / 备份 id）
    QString path;          ///< 绝对路径
    qint64 bytes = 0;      ///< 这一份占多少字节（`Options::measure` 为假时是 0）
    QDateTime lastTouched; ///< 落盘时间（判保留期用）：快照取文件的修改时间，Files 备份取清单里的 `createdAt`
    /// 这一份属于哪个实例（实例快照 / Files 备份；其余类别空）。
    QString instanceId;
    /// 程序自己做出来的（还原前、升级前、智能体写 / 修 / 装之前），不是用户点出来的。
    /// zip 按文件名里的安全记号认，Files 备份按清单里的 `trigger` 认。
    bool programCreated = false;
    /// 判据成立、可以删。为假时 `reason` 说明为什么不动它。
    bool reclaimable = false;
    /// 启动时的保守档会删它（只有"确定没人要"的那几类）。
    bool autoClean = false;
    QString reason;        ///< 不动它的原因（两类备份那几条是给用户看的，其余是内部文字）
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
    /// 备份 / 还原任务正在跑（`BackupController::busy()`）：两类备份一条都不动。
    bool backupBusy = false;
    /// 正在运行、安装、复制、改名或删除的实例：它的快照与 Files 备份不动。
    QSet<QString> busyInstanceIds;
    /// 活动智能体会话 id：它的 Files 备份不动。
    QString protectedSessionId;
    /// 启动那趟要不要带上「程序自己做的旧备份」（设置「启动器数据 → 自动清理旧备份」）。
    bool autoCleanProgramBackups = true;
    /// 程序自己做的备份落盘超过几天算旧。
    int programBackupRetentionDays = kDefaultProgramBackupRetentionDays;
    /// 每个实例最新几份 Files 备份不自动删。
    int filesExemptNewest = kDefaultFilesExemptNewest;
    /// 这一趟是启动时的自动回收（`autoClean()` 会置上）：重扫后不再是自动档的一律不删。
    /// 手动那一趟不置它 —— 用户点名的那几份里本来就有自动档会删的。
    bool autoPass = false;
};

struct CleanResult {
    QStringList removed;  ///< 删掉的路径
    QStringList failed;   ///< 判据成立但删不掉的路径
    qint64 freedBytes = 0; ///< 按调用方给的那份清单算出来的释放量
};

/// 手动「清理缓存…」按类别分堆的结果（#519）。**一堆问一次**，顺序照成员声明的次序：
/// 先问 `safe`，再问 `snapshots`、`filesBackups`，最后问 `rollback`。
struct PromptPlan {
    QList<Item> safe;         ///< 工作区副本、过期暂存、旧报告
    QList<Item> snapshots;    ///< 实例快照
    QList<Item> filesBackups; ///< 智能体 Files 备份
    QList<Item> rollback;     ///< 升级回滚数据
    /// 两类备份里认不出、被占用、被事务引用的那些：一条都不动，列给用户看原因。
    QList<Item> skipped;

    /// 四堆按问的先后排好（空的也在）：工作区 / 暂存 / 报告 → 实例快照 → 智能体文件备份
    /// → 升级回滚数据。**一堆问一次**，`MainWindow::onClearGameDirCache()` 照这个次序走。
    QList<QList<Item>> order() const;
};

/// 扫出当前游戏目录里可回收与不可回收的条目（不可回收的带原因）。
QList<Item> scan(const QString &gameDir, const Options &options = Options());

/// 只删 @p requested 里点名的、且重新扫一遍后判据仍然成立的那几份。
/// 重新扫描是为了不让调用方把任意路径塞进来：清单里没有的路径一个字节都不动。
/// `Options::autoPass` 为真时（启动那趟），重扫后不再是自动档的一份都不删。
CleanResult clean(const QString &gameDir, const QList<Item> &requested,
                  const Options &options = Options());

/// 启动时的保守回收：只删 `autoClean` 为真的条目（已结束事务的工作区副本、过期暂存、
/// 超过保留期的程序自建备份）。
CleanResult autoClean(const QString &gameDir, const Options &options = Options());

/// 把一次扫描结果按手动那一趟的问法分堆。
PromptPlan planForPrompt(const QList<Item> &items);

/// 类别在界面上的名字。
QString categoryLabel(Category category);

}  // namespace LauncherCacheJanitor
