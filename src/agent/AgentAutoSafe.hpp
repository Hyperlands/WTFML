/**
 * @file AgentAutoSafe.hpp
 * @brief Auto-safe 事务授权（docs/features/AGENT.md §2 D12、S5.7）：用户打开开关后，隔离副本
 *        里的修改与测试启动不再逐步确认，提交仍要最后确认一次。
 *
 * 边界（D5 的例外，只在这个窗口里成立）：
 * - 只作用于当前锁定实例和它的事务工作区：放行的只有同一事务工作区里的 `fs.write`、
 *   `mods.setEnabled`、`mods.remove`、`mods.installFix`、带 `workspaceId` 的 `settings.set`（逐次清单里的键除外）、
 *   工作区内的 `instance.testLaunch` 与 `mods.bisect`，再加上不碰原实例的 `repair.begin` 与
 *   `backup.create`。其余写操作照旧逐次确认，`repair.finish commit` 也在其中（卡上是最终差异）；
 * - **开着就一直有效**：没有时长上限，也没有启动次数上限（2026-11-27 产品确认，D12 改口）。
 *   失效只有这几条：用户手动关、换模式、换会话、换实例、关窗、实时复核失败；事务结束不关，
 *   下一个 `repair.begin` 到来时换绑新事务；
 * - 逐次清单（`java.path`、`args.extraJvm`、`saves/` 写、`backup.restore`、`instance.repairCore`、
 *   `loader.*` 的写）由审批矩阵在第 5b 段拦下，Auto-safe 覆盖不到；
 * - 默认关闭、不随会话记忆；每次事务结束写审计（事务、实际操作、验证、回滚与结果）。
 *
 * 这一层是纯记帐 + 判定：不执行工具、不读盘（审计落盘除外），时间由调用方传入。
 */

#pragma once

#include "AgentTool.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentAutoSafe {

enum class Decision { Allow, RequireApproval, Deny };

struct Limits {
    /// 现在**不再限制**时长与启动次数（2026-11-27 产品确认）；两个字段留着只为审计旧事务。
    int maxMinutes = 0;   ///< 0 = 不限
    int maxLaunches = 0;  ///< 0 = 不限
};

class Authorizer {
public:
    void enable(const QString &instanceId, const QString &sessionId, const QDateTime &now,
                const Limits &limits = Limits{});
    /// 没有会话时先打开、之后在 `onSend` 里补建出会话：只在 sessionId 还空着时认领新会话。
    /// @returns 认领了没有（已有会话时不动，返回 false）。
    bool adoptSession(const QString &sessionId);
    /// 首次实例工具调用锁上实例时认领（只在 instanceId 还空着时绑，不清空本次记账）。
    bool adoptInstance(const QString &instanceId);
    /// @param reason 写进审计（用户关闭 / 换模式 / 换会话 / 过期 / 复核失败）。
    void disable(const QDateTime &now, const QString &reason = QString());
    bool enabled() const { return m_enabled; }
    /// 永远 false：不再有时效。保留这个函数是因为审计与界面还按「有没有到期」取一句话。
    bool expired(const QDateTime &now) const;
    bool matchesInstance(const QString &instanceId) const;
    QDateTime deadline() const { return m_expiresAt; }
    /// @returns 复核结果：开着、会话与实例都对得上。false = 当场失效（调用方要把它关掉）。
    /// 每次工具调用前调一次 —— 这比「只在打开那一刻判一次」结实，会话/实例被换掉时不会
    /// 拿着旧授权继续跑。没有会话时开的那份授权 sessionId 为空，第一次带会话的调用就失效；
    /// 要延续它只能走 `adoptSession()`。
    bool revalidate(const QString &sessionId, const QString &instanceId);
    QString sessionId() const { return m_sessionId; }
    QString instanceId() const { return m_instanceId; }
    QString transactionId() const { return m_transactionId; }
    QString workspaceId() const { return m_workspaceId; }
    /// 本次事务共启动了几次（只给审计与界面看，不参与判定）。
    int launchesUsed() const { return m_launches; }
    int maxLaunches() const { return m_limits.maxLaunches; }
    int remainingLaunches() const { return qMax(0, m_limits.maxLaunches - m_launches); }

    /// `repair.begin` 完成后调用：绑定事务与工作区。换绑到另一笔事务（含收尾后回空）时，
    /// 上一笔的记帐清空，审计从新的一笔重新记。
    void bindTransaction(const QString &transactionId, const QString &workspaceId);
    void noteVerification(const QJsonObject &verification);

    /// 判定一次工具调用。@p launchCount 回这次要消耗的启动次数（0 = 不消耗）。
    Decision authorize(const Agent::ToolCall &call, const QDateTime &now, QString *reason,
                       int *launchCount = nullptr) const;

    /// 记一条实际操作（给审计）；@p launches 是这次调用实际消耗的启动次数。
    void record(const Agent::ToolCall &call, const AgentToolResult &result, int launches,
                const QDateTime &now);

    /// 事务结束：写审计到 `agent/transactions/<id>/audit.json` 并返回审计 JSON。
    /// Auto-safe 本身不因此关闭（§2.1：开关是「这次对话」的）。
    QJsonObject finish(const QString &finalState, const QString &rollbackResult,
                       const QDateTime &now);

    QJsonObject scopeJson() const;
    QJsonObject audit() const;

    static QString decisionName(Decision decision);

private:
    void note(const QString &text);

    bool m_enabled = false;
    QString m_instanceId;
    QString m_sessionId;
    QString m_transactionId;
    QString m_workspaceId;
    QDateTime m_startedAt;
    QDateTime m_expiresAt;
    Limits m_limits;
    int m_launches = 0;
    QJsonArray m_operations;
    QJsonObject m_verification;
    QStringList m_notes;
    QJsonObject m_finishedAudit;
};

}  // namespace AgentAutoSafe
