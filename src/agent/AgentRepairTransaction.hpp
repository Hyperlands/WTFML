/**
 * @file AgentRepairTransaction.hpp
 * @brief 修复事务的日志与差异：基线哈希、设置增量、验证记录、状态与恢复。
 *
 * 事务只记录事实，不做文件复制/进程启动。工作区由 `AgentWorkspaceStore` 登记，
 * 复制与提交在 `AgentRepairHost` 实现（controllers 层）；这一层负责：
 * - 基线（源实例选定范围内的文件 SHA-256）与当前工作区的差异；
 * - 事务 JSON（`%LOCALAPPDATA%/WTFML/agent/transactions/<id>.json`）；
 * - 事务内 `settings.set` 的增量（提交时才落盘）；
 * - 验证结果和状态机。
 */

#pragma once

#include "../settings/EffectiveJavaSettings.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

/// 修复事务的磁盘预算：按实测范围自动批，超过自动上限要用户点头，超过硬上限不批。
///
/// 以前这里是写死的一条 512 MB 红线，`repair.begin` 的 `diskBudgetMb` 又是空转的参数：
/// mods 目录稍大的实例一律开不了事务。现在按范围实测大小批预算，三条线各管一件事：
/// 下限（不传预算时的兜底）、自动上限（超过要用户确认）、硬上限（超过直接拒）。
namespace AgentRepairBudget {

/// 不传预算时的下限，也是旧版本写死的红线。
inline constexpr qint64 kDefaultBytes = 512LL * 1024 * 1024;
/// 自动批预算的上限：批到的预算不超过它就不需要用户点头。
inline constexpr qint64 kAutoCeilingBytes = 8LL * 1024 * 1024 * 1024;
/// 硬上限：范围再大也不批（与 `repair.begin` 的 `diskBudgetMb` 上限一致）。
inline constexpr qint64 kHardCeilingBytes = 32LL * 1024 * 1024 * 1024;

struct Decision {
    bool ok = false;
    QString problem;          ///< 拒批原因（ok 时为空）
    QString errorCode;        ///< `budget_exceeded`；ok 时为空
    qint64 requiredBytes = 0; ///< 按实测范围算出来的最小预算
    qint64 grantBytes = 0;    ///< 这次批到的预算
    QString grantedBy;        ///< auto / model / user
    bool needsUserConfirm = false; ///< 超过自动上限：要先有一张用户确认卡
};

/// @param scopeBytes 范围内文件总大小（基线要哈希的那些）。
/// @param requestedMb 模型显式给的 `diskBudgetMb`；<= 0 = 省略，按实测自动批。
Decision decide(qint64 scopeBytes, qint64 requestedMb);

}  // namespace AgentRepairBudget

struct AgentRepairFileChange {
    enum class Kind { Added, Modified, Deleted };
    Kind kind = Kind::Modified;
    QString relativePath;
    QString beforeSha256;
    QString afterSha256;
    qint64 beforeBytes = 0;
    qint64 afterBytes = 0;

    QJsonObject toJson() const;
};

struct AgentRepairTransactionRecord {
    QString id;
    QString instanceId;
    QString workspaceId;
    QString state;        ///< preparing / ready / verifying / ready_to_commit / committing / committed / rolling_back / rolled_back / failed
    QStringList scopes;
    QJsonObject baseline; ///< 相对路径 -> SHA-256
    QJsonObject settings; ///< key -> {old, new}
    QJsonObject verification;
    /// 提交时写成的那份启动器 Files 备份（`versions/.wtfml/cache/backups/files/<id>`）。回滚读它；
    /// 没有这个字段的旧事务照旧读 `transactions/<id>/backups`。
    QString backupPath;
    /// 发起这次修复的智能体会话（写进备份清单，玩家在备份页认得出是哪一次）。
    QString sessionId;
    QString sessionTitle;
    /// 本地修复病例库用的症状键与动作标签（P2）：验证时写入，提交/回滚时只改结果。
    QString symptomKey;
    QStringList actions;
    QString problem;
    /// 本次事务批到的磁盘预算、实测范围大小与预算来源（auto / model / user）。
    qint64 budgetBytes = 0;
    qint64 scopeBytes = 0;
    QString grantedBy;
    QDateTime createdAt;
    QDateTime updatedAt;

    QJsonObject toJson() const;
    static AgentRepairTransactionRecord fromJson(const QJsonObject &object);
    bool active() const;
    /// 这个事务是否占着实例（挡不挡下一次 `repair.begin`、备份还原与任务中心取消）。
    /// 准备工作区就失败、基线一个字节都没记下的 `failed` 不算：它锁不住任何东西，
    /// 旧版本留下的那些就是这种，不该让下一个事务先去回滚它。
    bool blocksInstance() const;
    /// 事务是否从未进入提交阶段（无原件备份且状态不是 committing/committed）：
    /// 未提交事务从未改过原实例的文件与设置，回滚只需关闭事务、不碰原实例。
    bool isUncommitted(bool hasLegacyBackup = false) const;
};

/// 把事务里暂存的设置增量（`settings.set` 记下的 `{old, new}`）盖到一份全局 Java 值上。
///
/// 事务内 `settings.set` 提交前不改全局设置，而 `repair.verify` 要拿**修完之后的设置**去启动：
/// 不盖的话验证仍用旧的内存 / JVM 参数 / Java 路径，把本来有效的修复判成没修好。
/// 盖在全局那一层（而不是合成之后的结果上），验证才等于提交后真启动的那一套。
///
/// 只认 `memory.auto` / `memory.xmx` / `memory.xms` / `java.path` / `java.autoSelect` /
/// `args.extraJvm`；其余键（`launch.*`）不参与启动参数，不碰。类型不对的项当没有。
///
/// @param settings `AgentRepairTransactionRecord::settings`。
/// @param io 全局那一层的值（`GlobalJavaSettings::effective()` 的副本），有暂存值就盖上去。
/// @param autoSelect 有暂存的 `java.autoSelect` 时写进去；没有就不动。
/// @return 盖过任何一项时为 true。
bool applyStagedJavaSettings(const QJsonObject &settings, EffectiveJavaSettings *io,
                             bool *autoSelect = nullptr);

class AgentRepairTransactionStore {
public:
    explicit AgentRepairTransactionStore(const QString &root = QString());

    static QString newId();
    static bool validId(const QString &id);
    static QStringList validScopes();
    static bool validScope(const QString &scope);

    QString root() const { return m_root; }
    QString recordPath(const QString &id) const;

    bool create(const AgentRepairTransactionRecord &record, QString *problem = nullptr);
    bool load(const QString &id, AgentRepairTransactionRecord *record,
              QString *problem = nullptr) const;
    bool list(QList<AgentRepairTransactionRecord> *records, QString *problem = nullptr) const;
    bool save(const AgentRepairTransactionRecord &record, QString *problem = nullptr);
    bool updateState(const QString &id, const QString &state, const QString &problem,
                     QString *outProblem = nullptr);
    bool recordSetting(const QString &id, const QString &key, const QJsonValue &oldValue,
                       const QJsonValue &newValue, QString *problem = nullptr);
    bool setVerification(const QString &id, const QJsonObject &verification,
                         QString *problem = nullptr);
    bool loadByWorkspace(const QString &workspaceId, AgentRepairTransactionRecord *record,
                         QString *problem = nullptr) const;
    bool activeForInstance(const QString &instanceId, AgentRepairTransactionRecord *record = nullptr,
                           QString *problem = nullptr) const;

    /// 启动时清理：已结束（committed / rolled_back / failed）且最后更新超过
    /// @p olderThanDays 天的事务，删掉它的 `backups/` 子目录。
    /// 事务记录和 `audit.json` 一律保留；活动事务和未到期的一根手指都不碰。
    /// @return 删掉的目录。
    QStringList pruneOldBackupDirs(int olderThanDays = 30) const;

    /// 源实例选定范围的基线；`instanceRoot` 是源 `versions/<id>`。
    /// @param maxBytes 本次事务的预算（范围总大小上限）；超限时回空对象并写 @p problem。
    /// @param scopeBytes 实际量到的范围总大小（超限那一次也写进去）。
    static QJsonObject captureBaseline(const QString &instanceRoot, const QStringList &scopes,
                                       QString *problem = nullptr,
                                       qint64 maxBytes = AgentRepairBudget::kDefaultBytes,
                                       qint64 *scopeBytes = nullptr);
    /// 只 stat 不哈希：量一下范围内文件总大小，给预算判定用。
    static bool measureScope(const QString &instanceRoot, const QStringList &scopes,
                             qint64 *scopeBytes, QString *problem = nullptr);
    /// 工作区当前文件与基线比较。
    static QList<AgentRepairFileChange> diff(const QString &workspaceRoot,
                                             const QJsonObject &baseline,
                                             const QStringList &scopes,
                                             QString *problem = nullptr);

private:
    bool writeRecord(const AgentRepairTransactionRecord &record, QString *problem) const;

    QString m_root;
};
