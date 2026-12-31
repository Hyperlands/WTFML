/**
 * @file AgentRepairHost.hpp
 * @brief 修复事务的异步宿主：建工作区/基线、提交差异或回滚。
 *
 * `repair.begin` 与 `repair.finish` 可能复制/写大量文件，走这条异步接口；`repair.diff`
 * 与 `repair.status` 只读事务日志，不需要宿主。实现放在 controllers 层。
 */

#pragma once

#include <QString>
#include <QStringList>

#include <functional>

struct AgentRepairBeginResult {
    bool ok = false;
    QString transactionId;
    QString workspaceId;
    qint64 baselineBytes = 0;
    QString problem;
    /// 失败分类：`budget_exceeded` / `insufficient_space`；空 = 其余按完整性失败处理。
    QString errorCode;
    /// 实测范围大小、批到的预算与来源（auto / model / user）。
    qint64 scopeBytes = 0;
    qint64 budgetBytes = 0;
    QString grantedBy;
};

/// `repair.begin` 的预算请求：模型给的 `diskBudgetMb` 与「超自动上限的卡已经用户确认过」。
struct AgentRepairBudgetRequest {
    qint64 requestedMb = 0;    ///< 模型显式给的 `diskBudgetMb`；0 = 省略，按实测自动批
    bool userConfirmed = false; ///< 超过自动上限的预算已经过一张用户确认卡
    QString sessionId;         ///< 归属智能体会话；创建事务与工作区时即刻写入
    QString sessionTitle;      ///< 归属智能体会话标题；提交备份清单用
};

struct AgentRepairFinishResult {
    bool ok = false;
    bool committed = false;
    QString transactionId;
    QStringList changedFiles;
    QStringList backupIds;
    QString problem;
};

class AgentRepairHost {
public:
    using BeginCompletion = std::function<void(const AgentRepairBeginResult &)>;
    using FinishCompletion = std::function<void(const AgentRepairFinishResult &)>;

    virtual ~AgentRepairHost() = default;

    virtual bool beginTransaction(const QString &instanceId, const QStringList &scopes,
                                  const AgentRepairBudgetRequest &budget,
                                  const BeginCompletion &done, QString *problem) = 0;
    /// 量一下范围内文件总大小（只 stat，不哈希），给审批卡与预算判定用。
    /// 宿主没接就回 false：调用方按「不预检」走，预算由 begin 自己判。
    virtual bool measureTransaction(const QString &instanceId, const QStringList &scopes,
                                    qint64 *scopeBytes, QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(scopes);
        Q_UNUSED(scopeBytes);
        if (problem != nullptr) *problem = QStringLiteral("宿主不支持预算预检。");  // i18n-ignore
        return false;
    }
    /// @param commit true = 提交到原实例；false = 回滚/丢弃工作区。
    virtual bool finishTransaction(const QString &transactionId, bool commit,
                                   const FinishCompletion &done, QString *problem) = 0;
    /// 取消在飞的那一次 `beginTransaction()`（#498）：宿主把取消位置位，收尾时不把事务记成
    /// ready，而是记 cancelled 并清掉工作区。提交（`finishTransaction(commit=true)`）期间不响应。
    virtual void cancelBegin() {}
};
