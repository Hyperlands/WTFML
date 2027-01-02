/**
 * @file AgentLauncherTools.hpp
 * @brief Stage 2 启动器工具（只读诊断 + 受控设置/模组/备份），全部经 `AgentLauncherHost`。
 *
 * 分派与实现见 docs/features/AGENT.md §9.4：只读工具自动执行；完整实例清单、完整模组
 * 文件名、设置写、模组启停、备份创建与恢复逐次审批。诊断结果先过
 * `AgentDiagnosticProjection` 再进模型上下文。Stage 5.3 的崩溃快照与日志检索（
 * `diagnostics.crashSnapshot` / `logs.search` / `logs.readRange` / `crash.readFull`）
 * 也在这里：规则在 `AgentKnowledgeRules`、解析在 `AgentCrashSnapshot`、行索引在
 * `AgentLogIndex`，本层只管参数、审批、证据与输出。
 *
 * 与文件工具一样：实例来自会话锁定，工具参数里没有实例 id；拒绝审批时一个字节不改。
 */

#pragma once

#include "AgentEgressPolicy.hpp"
#include "AgentLauncherHost.hpp"
#include "AgentTool.hpp"

#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>
#include <memory>
#include <utility>

class AgentLauncherTools : public AgentToolEngine {
public:
    using ContextProvider = std::function<AgentToolContext(QString *problem)>;

    AgentLauncherTools(AgentLauncherHost *host, ContextProvider provider);
    ~AgentLauncherTools() override;

    static QList<AgentToolSpec> specs();
    /// `resources.search` / `resources.install` 的规格（同一条登记路径，见 specs()）。
    static QList<AgentToolSpec> resourceSpecs();
    /// `settings.set` 允许写的键（唯一出处：schema 与执行共用这一份）。
    static QStringList settingsKeys();
    static bool isLauncherTool(const QString &internalName);

    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 在飞的异步调用按 call.id 记账（`m_async`），只读调用之间可以并发（#499 第 2 项）。
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override;

    void setStrictEgress(bool strict) { m_strictEgress = strict; }
    void setHost(AgentLauncherHost *host) { m_host = host; }

private:
    struct Pending {
        enum class Kind {
            Generic,        ///< 只读结果：算好了，等用户确认外发
            SettingsWrite,
            ModToggle,
            /// 在事务工作区里删一个模组文件（`mods.remove`）。
            ModRemove,
            BackupCreate,
            BackupRestore,
            /// 装一个独立的加载器版本目录（不碰实例 json）。
            LoaderInstall,
            /// 把实例切到某个加载器目录（先快照再原子改 json）。
            LoaderAttach,
            /// 恢复最近一次加载器改动的 pre-image（只恢复 json）。
            LoaderRollback,
            /// 往锁定实例里装一份资源（#283 D2-3）：plan 在宿主，这里只存 token。
            ResourceInstall,
            /// 选择本机已发现的一个 Java 主版本（写入设置，不返回路径）。
            JavaSelect,
            /// 升级预检（`upgrade.preflight`）：只读，批准后才发平台查询。
            UpgradePreflight,
        };
        Kind kind = Kind::Generic;
        Agent::ToolCall call;
        AgentToolContext context;
        QJsonObject egress;
        QJsonObject data;
        QString displayName;
        QString summary;
        QString preview;
        QString backupHint;
        // SettingsWrite
        QString key;
        QJsonValue value;
        QJsonValue oldValue;
        // ModToggle / ModRemove
        QString fileName;
        bool enable = true;
        QString workspaceId;
        /// 加载器三兄弟共用。
        QString loaderId;
        QString loaderKind;
        QString loaderVersion;
        QString minecraftVersion;
        int javaMajor = 0;
        QString recordId;
        QString transactionId;
        // ResourceInstall：宿主里的 plan 凭证；卡片行与按钮文字随这一发走。
        QString resourceToken;
        QJsonArray rows;
        QString approveText;
        QString denyText;
        // BackupCreate / BackupRestore
        AgentHostBackupPlan plan;
        QString reason;
        AgentHostBackupRef backup;
        // UpgradePreflight：支持已有本地目标（targetId）或原地升级目标（gameVersion + loader）。
        QString targetId;
        QString targetGameVersion;
        QString targetLoader;
        QString targetLoaderVersion;
    };

    AgentToolResult handleInstanceList(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleInstanceContext(const Agent::ToolCall &call,
                                          const AgentToolContext &context);
    AgentToolResult handleStartupDiagnosis(const Agent::ToolCall &call,
                                           const AgentToolContext &context);
    AgentToolResult handleCrashDiagnosis(const Agent::ToolCall &call,
                                         const AgentToolContext &context);
    AgentToolResult handleLogsTail(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleLogsSearch(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleLogsReadRange(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleCrashList(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleCrashSnapshot(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleCrashReadFull(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleIntegrity(const Agent::ToolCall &call, const AgentToolContext &context);
    /// `instance.classpath`：这一份版本会放进 classpath 的条目，以及每一条在不在盘上。
    AgentToolResult handleClasspath(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleModsList(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleModsSetEnabled(const Agent::ToolCall &call,
                                         const AgentToolContext &context);
    /// 在事务工作区里删一个模组文件；只走工作区，不碰原实例。
    AgentToolResult handleModsRemove(const Agent::ToolCall &call,
                                     const AgentToolContext &context);
    AgentToolResult handleSettingsGet(const Agent::ToolCall &call,
                                      const AgentToolContext &context);
    AgentToolResult handleSettingsSet(const Agent::ToolCall &call,
                                      const AgentToolContext &context);
    AgentToolResult handleJavaList(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleJavaSelect(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleMemorySuggest(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleBackupList(const Agent::ToolCall &call, const AgentToolContext &context);
    AgentToolResult handleBackupCreate(const Agent::ToolCall &call,
                                       const AgentToolContext &context);
    AgentToolResult handleBackupRestore(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleUpgradeInspect(const Agent::ToolCall &call,
                                         const AgentToolContext &context);
    /// `upgrade.preflight`：出卡（或自动放行）后让宿主跑只读预检，结果经 sink 回来。
    AgentToolResult handleUpgradePreflight(const Agent::ToolCall &call,
                                           const AgentToolContext &context);
    AgentToolResult startUpgradePreflight(const Pending &pending);
    AgentToolResult handleLoaderListVersions(const Agent::ToolCall &call,
                                             const AgentToolContext &context);
    AgentToolResult handleLoaderInspect(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleLoaderInstall(const Agent::ToolCall &call,
                                        const AgentToolContext &context);
    AgentToolResult handleLoaderAttach(const Agent::ToolCall &call,
                                       const AgentToolContext &context);
    AgentToolResult handleLoaderVerify(const Agent::ToolCall &call,
                                       const AgentToolContext &context);
    AgentToolResult handleLoaderRollback(const Agent::ToolCall &call,
                                         const AgentToolContext &context);
    /// `loader.attach` 真正落盘的那一段（调用前必须已有审批与快照）。
    bool attachLoaderToInstance(const Pending &pending, AgentToolResult *result, QString *problem);
    AgentToolResult handleOpenPage(const Agent::ToolCall &call, const AgentToolContext &context);
    /// `server.overview`：服务端会话里那台服务端的只读概况（启动器记的那一份 +
    /// `server.properties` 的性能键 + 日志里的 tick 超时）。只在服务端会话里可用。
    AgentToolResult handleServerOverview(const Agent::ToolCall &call,
                                         const AgentToolContext &context);
    AgentToolResult handleResourcesSearch(const Agent::ToolCall &call,
                                          const AgentToolContext &context);
    AgentToolResult handleResourcesInstall(const Agent::ToolCall &call,
                                           const AgentToolContext &context);
    /// 批准之后按 token 取回宿主里的 plan 并开始下载；结果经 sink 回来。
    AgentToolResult startResourceInstall(const Pending &pending);
    /// 发起一次宿主异步调用（#498）：宿主当场就有答案（假宿主、缓存命中、已经装过）就照旧
    /// 同步交回最终结果；否则记进在飞表并回 Pending，结果经 sink 回来。
    /// @param begin 返回 false = 宿主没接上（`problem` 已填），按 @p startErrorCode 交回错误。
    AgentToolResult runHostAsync(
        const Agent::ToolCall &call, const QString &pendingSummary, const QString &startErrorCode,
        const std::function<bool(const AgentToolSink &sink, QString *problem)> &begin);
    /// `backup.create` / `backup.restore` / `loader.install` 放行后的异步执行。
    AgentToolResult startBackupCreate(const Pending &pending);
    AgentToolResult startBackupRestore(const Pending &pending);
    AgentToolResult startLoaderInstall(const Pending &pending);

    /// 异步结果交回：从在飞表里摘掉这一发，再走 sink（没有 sink 时丢弃）。
    void deliver(const Agent::ToolCall &call, const AgentToolResult &result);

    /// 只读类的统一出口：D11 auto → 直接返回；confirm → 审批卡；block → 拒绝。
    AgentToolResult deliverRead(const AgentToolContext &context, const Agent::ToolCall &call,
                                AgentEgressPolicy::Kind kind, const QString &relative,
                                const QString &content, const QString &displayName,
                                const QString &summary, const QString &preview,
                                const QJsonObject &data);
    AgentToolResult autoResult(const QJsonObject &data, const QString &summary,
                               const QJsonObject &egress, bool notice);
    AgentToolResult approvalRequired(const Pending &pending, const QString &displayName,
                                     const QString &summary, const QString &preview,
                                     const QString &diff, const QString &backupHint,
                                     const QJsonObject &egress);
    QJsonObject egressJson(const AgentEgressPolicy::Result &result,
                           const AgentEgressPolicy::Kind kind) const;
    bool autoNotice(const AgentEgressPolicy::Result &result) const;
    /// 失败结果的统一出口。@p errorCode 填 `AgentToolError` 里的标准键（`not_found` 这类），
    /// 空串表示这次失败归不进任何一类（分类器会按 `ErrorKind` 兜底）。
    AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                                const QString &errorCode = QString()) const;

    AgentLauncherHost *m_host = nullptr;
    ContextProvider m_provider;
    QHash<QString, Pending> m_pending;
    /// 在飞的异步调用（`resources.*` / `backup.*` / `loader.*`）：结果从 sink 回来；取消后迟到的结果丢掉。
    QHash<QString, Agent::ToolCall> m_async;
    AgentToolSink m_sink;
    /// 存活令牌（#498）：宿主回调是异步的，引擎在 `AgentController::shutdown()` 里被删掉之后
    /// 晚到的回调靠它直接返回，不去碰已销毁的成员。
    std::shared_ptr<std::atomic_bool> m_alive = std::make_shared<std::atomic_bool>(true);
    /// `resources.search` 的会话级放行（键 = 会话 + 实例，同平台查询那一套）。
    QSet<QString> m_platformApproved;
    bool m_strictEgress = false;
};
