/**
 * @file AgentExecutionController.hpp
 * @brief 模型与工具之间的执行控制器：状态机、参数校验、调用预算、重复检测、事务与证据。
 *
 * 【它是什么】
 *
 * `AgentLoop`（模型往返）→ **这一层** → `AgentCompositeToolEngine`（分派/白名单/计划闸/
 * Auto-safe）→ 各工具引擎。
 *
 * 模型只负责"想下一步做什么"，"这一步能不能现在做、做过没有、还有没有额度、参数对不对"
 * 全部在这一层判。这样提示词里就不必靠模型自觉 —— 规则写成代码，违反时回一条能自纠的错误。
 *
 * 【它管什么】
 *
 * - **状态机**：`Collecting → Diagnosing → SolutionReady → (verify) → Completed`，
 *   另有 `Blocked`（缺能力/权限/信息，模型显式上报）与 `Failed`。
 * - **参数校验**：按注册表里的 JSON Schema 判，不合法就回一条指出具体字段的错误，不派发。
 * - **调用预算**：按工具计次（见 `Limits`）；状态变了才回额度，用完要 `workflow.requestBudget`
 *   并写明理由。这不是"全局上限"，是"别把同一件事重复做"。
 * - **重复检测**：工具名 + 规范化参数完全相同、且状态没变（`m_epoch` 没动）→ 直接回上次结果，
 *   不派发。写盘/测试启动/事务收尾成功都会让 epoch +1，等于"状态变了，可以再查"。
 * - **硬错误封口**：同一次调用（含参数）上次回的是不可重试的错，就不再执行第二次。
 * - **写操作必须落到事务工作区**：事务开着时，写类工具不带 `workspaceId`（或不是当前那个）直接拒。
 * - **计划闸**：计划只有批准后写工具才放行（判据在 `AgentWorkflow`/复合引擎），这一层额外
 *   管"计划参数自动纠错最多一次"。
 * - **证据**：每次调用的证据 id 与结果记进账，报告与状态行从这里取。
 *
 * 【它不做什么】
 *
 * 不执行具体工具、不读盘（除了自己那一份内存账）、不碰审批 UI。
 */

#pragma once

#include "AgentPlanArguments.hpp"
#include "AgentRepairState.hpp"
#include "AgentTool.hpp"
#include "AgentWorkflow.hpp"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>

class AgentExecutionController final : public AgentToolEngine {
public:
    /// 诊断状态（提示词里要求模型维持的那几个，一一对应）。
    enum class Phase {
        Collecting,   ///< 还没拿到崩溃快照
        Diagnosing,   ///< 有快照/日志，正在收敛
        SolutionReady,///< 修复计划已提交
        Blocked,      ///< 缺能力/权限/信息，已显式上报
        Verifying,    ///< 验证步跑过
        Completed,    ///< 报告已提交
        Failed,       ///< 计划/验证失败
    };

    struct Limits {
        /// 每个工具在**同一状态**下最多几次；没有条目 = 不限。
        QHash<QString, int> perTool;
        /// 计划参数自动纠错的次数（`workflow.submitPlan` 校验失败之后还允许再提交几次）。
        int planCorrections = 1;
        /// 内置默认值（没在 `perTool` 里覆盖时用）。
        static Limits defaults();
    };

    AgentExecutionController();

    /// 内层引擎（复合引擎）。不转移所有权。
    void setEngine(AgentToolEngine *engine) { m_inner = engine; }
    AgentToolEngine *engine() const { return m_inner; }
    /// 计划/事务状态；为空时不做计划相关的记录。
    void setWorkflow(AgentWorkflow *workflow) { m_workflow = workflow; }

    void setLimits(const Limits &limits) { m_limits = limits; }
    Limits limits() const { return m_limits; }

    /// 本会话的工具可用性（服务端会话、游戏内提问那一回合）。与复合引擎同一个提供者；
    /// 控制器自己那两个工具也按它过滤，没接提供者时按「什么都能用」。
    using AvailabilityProvider = std::function<AgentToolAvailability()>;
    void setAvailabilityProvider(AvailabilityProvider provider) {
        m_availability = std::move(provider);
    }

    /// 当前权限档（#B3）：控制器从 `AgentSettings::permissionMode()` 同步。缺省 Ask（最保守档），
    /// 只有「自动审批」/「完全访问」才自动放行只读工具的追加预算申请。
    void setPermissionMode(AgentPermissionMode mode) { m_permissionMode = mode; }
    AgentPermissionMode permissionMode() const { return m_permissionMode; }

    /// 新的一次故障处置开始（换会话/换处置/首次发送时调）：清计数、epoch+1、回到 Collecting。
    void beginIncident();
    void setSessionId(const QString &id) {
        if (m_sessionId == id) return;
        m_sessionId = id;
        m_resolvedProjects.clear();
        m_resolvedVersions.clear();
    }
    /// 当前会话的处置还没开始过就 `beginIncident()`；已经有进度就不动。
    void ensureIncident();

    Phase phase() const { return m_phase; }
    QString phaseName() const;
    /// 只供界面显示的阶段名；`phaseName()` 是给模型和记录用的内部名。
    QString phaseLabel() const;
    QJsonObject statusJson() const;
    /// @p workflowLine 非空（工作流进行中）时整行用它，受阻时补「缺少能力」；否则出本控制器自己的阶段与证据。
    QString statusLine(const QString &workflowLine = {}) const;

    /// 状态变了（写盘、启动、事务开合、用户改了实例）：清重复缓存、重置按状态计的预算。
    void noteStateChange(const QString &reason);

    /// 会话压缩过一次之后调（`AgentLoop::compacted`），切到没压缩过的会话时传 false。
    /// @p skillsInContext 是压缩后仍在模型上下文里的 skill id
    /// （`AgentContextCompactor::skillIdsInContext()`）：这些照旧只回短句；已加载却不在里面的
    /// 算被压缩丢掉，`skill.load` 回全文、不走同参去重（#317 E1 / 压缩保留 skill）。
    void setCompacted(bool compacted, const QStringList &skillsInContext = {});

    /// 给界面/报告用：这一轮已经拿到的证据 id，与每次操作的账。
    QStringList evidenceIds() const;
    /// 本会话认得的全部证据 id（控制器账本 ∪ 工作流 ∪ 持久化处置状态，去重保序）。
    /// 压缩状态块用它：重启后内存账本是空的，只看 `evidenceIds()` 会把已采证据报成 `none`（#502-6）。
    QStringList knownEvidenceIds() const;
    /// #317 E3：把 skill 正文并进这条用户消息的 `modelContext`，按 `loadedSkills` 去重并记账。
    /// 用户消息在控制器里拼，状态在这层，所以入口放这里；@return 本次真的附上的 id。
    QStringList attachSkillsToUserMessage(Agent::Message *message, const QStringList &ids);
    /// 本会话已被封口的调用（工具名 + 截断后的参数）：压缩状态块用，不给模型自己猜。
    QStringList sealedSignatures() const;
    QJsonArray operations() const { return m_operations; }
    /// 模型显式上报的阻塞（`workflow.reportBlocked`）；没报过就是空的。
    QJsonObject blockedReport() const { return m_blocked; }

    // ---------- 跨回合的处置状态（R7 / R12） ----------

    /// 接上持久化的处置状态。@p sessionId 是写入目标；@p fingerprint 返回实例现场的
    /// 内容指纹（空 = 不确定，按"要重采"处理）。
    ///
    /// 为什么在这一层：证据有没有过期是"这次调用能不能直接复用"的判断，和去重缓存同一处。
    /// 区别在于去重缓存只看进程内的 `epoch`，这一份看的是**磁盘上的现场**。
    void setRepairState(const QString &sessionId, AgentRepairState::State state,
                        std::function<QString()> fingerprint);
    /// 当前那份状态（给控制器落盘/展示用）。
    AgentRepairState::State repairState() const { return m_repairState; }
    /// 有改动（采到新证据/阶段变了/拿到事务与工作区）时调一次，交给外面落盘。
    /// 这一层不自己写盘：写盘时机（保存节流、崩溃恢复）属于控制器。
    std::function<void(const AgentRepairState::State &)> onRepairStateChanged;
    /// 会话内 `diagnostics.crash` / `diagnostics.crashSnapshot` 发现锁定实例真实崩溃时回调：
    /// @p isNew == false 表示本处置首次发现崩溃并已并入当前处置；true 表示不同且更晚的新崩溃，
    /// 交由外层在回合结束且无活动事务时自动开始新处置。
    std::function<void(const QString &crashKey, bool isNew)> onCrashDetected;
    /// 崩溃并入 / 自动新处置的通知定稿句（单一出处，控制器与回放共用）。
    static QString crashNoticeText(bool isNew);
    /// 记一次阶段（与 workflow 的阶段同步，但跨重启仍然在）。
    void setStage(const QString &stage);
    /// 记下事务 id（由 `repair.begin` 的结果带出来）。只收 `tx-…`：工作区不在这里存副本，
    /// 需要时向 `AgentRepairTransactionStore` 现查（`AgentRepairState::transactionWorkspace()`）。
    void noteTransaction(const QString &transactionId);
    /// 要求的验证里程碑与已经达到的那个。
    void setRequiredMilestone(const QString &milestone);
    bool milestoneReached() const;
    QJsonObject verificationJson() const;

    // ---------- AgentToolEngine ----------
    QJsonArray schemas() const override;
    AgentToolResult invoke(const Agent::ToolCall &call) override;
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override;
    AgentToolResult resolveSessionApproval(const QString &approvalId) override;
    void cancelPending() override;
    bool committing() const override;
    bool handles(const QString &internalName) const override;
    void setCompletionSink(AgentToolSink sink) override;
    /// 新的一批工具调用：清掉上一批的同参复用表（模型下一轮再问同一个，必须真执行）。
    void beginToolBatch() override;
    /// 重复检测在这一层做（要按状态失效），所以让 Loop 别再自己缓存一份。
    bool allowsResultReuse(const Agent::ToolCall &) const override { return false; }
    /// 并发只读看内层引擎怎么记账：内层按 call.id 记账才放行（#499 第 2 项）。
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override;

    static QString budgetToolName() { return QStringLiteral("workflow.requestBudget"); }
    static QString blockedToolName() { return QStringLiteral("workflow.reportBlocked"); }
    static QJsonObject budgetSchema();
    static QJsonObject blockedSchema();

private:
    /// 规范化签名：工具名 + 键排序后的参数。
    static QString signatureOf(const Agent::ToolCall &call);
    /// `invoke()` 的原逻辑；外层 `invoke()` 只多一步预算可见化（#B3）。
    AgentToolResult invokeRouted(const Agent::ToolCall &call);
    /// 预算可见化（#B3）：把 `{tool, used, limit, remaining}` 写进结果的 `data.budget`；
    /// `Limits` 里没有预算的工具不写。
    void attachBudget(const QString &internal, AgentToolResult *result) const;
    /// 只读工具在「自动审批」/「完全访问」档的追加申请自动放行（#B3）。
    bool autoGrantsBudget(const QString &tool) const;
    /// 这次调用会不会改变实例状态（成功了就要让 epoch 前进）。
    static bool changesState(const QString &internal, AgentRisk risk,
                             const AgentToolResult &result);
    /// 自己的两个工具；不是就返回空结果（`handled=false`）。
    AgentToolResult invokeOwnTool(const Agent::ToolCall &call, bool *handled);

    void recordOperation(const Agent::ToolCall &call, const AgentToolResult &result,
                         const QString &extra = QString());
    /// 一条**最终**结果的统一记账：去重缓存、状态变化、计划步骤结果、证据、事务、里程碑、阶段与流水。
    /// 同步返回、逐次审批放行、本会话放行、异步完成四个出口都走这里 —— 只在 `invoke()` 里记，
    /// 审批或异步拿到的结果就入不了账，下一步的 `$from` 也就取不到 `workspaceId`。
    void onResult(const Agent::ToolCall &call, AgentToolResult &result, int planIndex);
    /// 按步号记一份计划步骤结果（`$from` 从这里取值）；只记计划里这一格自己的工具。
    void recordStepResult(const Agent::ToolCall &call, const QJsonObject &data, int planIndex);
    /// 把这一步结果里的 id 类小标量写进持久化状态（重启后 `$from` 靠它续上）。
    void persistStepOutputs(int planIndex, const QJsonObject &data);
    /// 把这条结果里的证据 id 统一编成本次事故里的全局号（`E1`、`E2`、`E3`…）。
    void renumberEvidence(const QString &internal, AgentToolResult *result);
    /// 记一次硬错误封口：参数被 `$from` 改写过时记模型原始签名，否则记改写后的签名。
    void sealHardFailure(const Agent::ToolCall &routed, const AgentToolResult &result);
    /// 写类工具成功一次：记一条「哪个工具、写了哪些路径、落在哪个事务」（#299 / #300）。
    void recordWrite(const Agent::ToolCall &call, const AgentToolResult &result,
                     const QString &internal, const AgentToolSpec &spec);
    /// `mods.resolveProject` 认领成功：记下文件名与平台版本号（#300 第 4 项）。
    void recordResolvedProject(const AgentToolResult &result, const QString &internal);
    void advancePhase(const QString &internal, const AgentToolResult &result);
    /// @return 本处置首次发现崩溃时为 true：调用方据此把 crash-rescue / repair-plan 附到
    /// 这条工具结果上（#317 E3）。更晚的新崩溃不算。
    bool observeCrashDetection(const QString &internal, const Agent::ToolCall &routed,
                               AgentToolResult &result);
    /// 计划校验被拒（`invalid_arguments` / `missing_required_context`）：把 repair-plan 附到
    /// 这条工具结果上（#317 E3）。已经加载过就跳过。
    void attachPlanSkillToRejectedResult(AgentToolResult *result);
    void applyPendingNewIncident();
    int budgetFor(const QString &internal) const;
    int usedFor(const QString &internal) const;
    /// 记一次用量（按工具落在"按状态"或"按故障事件"那一份上）。
    void countUse(const QString &internal);
    /// 把 `m_workflow` 的计划同步进 `m_repairState.plan`；有变化才回调落盘（#209 B2-2）。
    void syncPlanRecord();

    AgentToolEngine *m_inner = nullptr;
    AgentWorkflow *m_workflow = nullptr;
    AvailabilityProvider m_availability;
    Limits m_limits;
    /// 权限档（#B3）：只影响 `workflow.requestBudget` 的自动放行。
    AgentPermissionMode m_permissionMode = AgentPermissionMode::Ask;
    /// 按故障事件计的预算（不随状态变化回额度）。
    QSet<QString> m_perIncident;

    Phase m_phase = Phase::Collecting;
    bool m_started = false;
    /// 状态代号：任何改变实例的动作成功一次就 +1；按状态计的预算与重复缓存都挂在这上面。
    int m_epoch = 0;
    /// 按**状态**计的用量：状态一变（写盘/启动/事务）就清零。
    QHash<QString, int> m_used;
    /// 按**故障事件**计的用量：整个处置里只有这些次数，状态变了也不回额度
    /// （崩溃快照就是这类：一次事故只看一份现场）。
    QHash<QString, int> m_usedIncident;
    /// 按故障事件计的那几样上次采集时的现场指纹：指纹变了就是新现场，额度跟着作废。
    QHash<QString, QString> m_incidentFingerprints;
    /// 本次事故里的证据序号（`E<n>`）：各子引擎都从 `E1` 起编，这一层统一往后编。
    int m_evidenceSeq = 0;
    /// 额度外追加的次数（`workflow.requestBudget` 批的），跨 epoch 保留。
    QHash<QString, int> m_bonus;

    /// 签名 → 上一次成功结果（只在同一 epoch 里有效）。
    QHash<QString, AgentToolResult> m_cache;
    /// 签名 → 这一批（同一 epoch）里该读类调用的结果，**含失败**。模型一轮里连发几个同参调用
    /// 时从这里抄回，不真执行：失败也得复用，否则同一个错误会真跑五遍（#294-1）。
    QHash<QString, AgentToolResult> m_batchCache;
    /// `m_batchCache` 对应哪个 epoch；对不上就整表丢掉（`m_epoch` 在 `noteStateChange()` 里加）。
    int m_batchEpoch = -1;
    QString m_sessionId;
    /// 这个会话压缩过（摘要覆盖了早先的 tool 结果）。
    bool m_compacted = false;
    /// 压缩后仍在上下文里的 skill id（见 `setCompacted`），压缩后再附上或回过全文的也补进来。
    QStringList m_skillsInContext;
    /// 加载过、但正文被压缩摘要掉又没捡回来：`skill.load` 要回全文。
    bool skillLostToCompaction(const QString &id) const {
        return m_compacted && !m_skillsInContext.contains(id);
    }
    void noteSkillsInContext(const QStringList &ids) {
        for (const QString &id : ids) {
            if (!id.isEmpty() && !m_skillsInContext.contains(id)) m_skillsInContext.append(id);
        }
    }
    QSet<QString> m_resolvedProjects;
    QHash<QString, QString> m_resolvedVersions;
    /// 上次回了不可重试错误的签名 → 那次的错误结果：不再执行第二次，回的时候把上一次的
    /// 错误码与摘要一起带上，模型才分得清「同一个错」与「被误伤」。
    QHash<QString, AgentToolResult> m_hardFailures;
    /// 封口当时的磁盘现场指纹：仅用于 `not_found` 在外部现场变化后自动解封。
    QHash<QString, QString> m_hardFailureFingerprints;
    /// 签名 → 原地重试类失败（事务冲突 / 工作区登记失效 / 网络 / 超时）已经发生过几次。
    /// 这几类不立即封口：用完 `AgentToolError::kMaxStepRetries` 次才封。
    QHash<QString, int> m_retryableFailures;
    /// 参数被 `$from` 改写过的那一发：改写后的签名 → 模型原始签名。
    /// 封口只认模型自己那一发；改写后的签名不能进封口表，否则同批的兄弟调用会被连坐。
    QHash<QString, QString> m_rewriteOrigin;
    int m_planRejects = 0;

    QStringList m_evidence;
    QJsonArray m_operations;
    QJsonObject m_blocked;
    QString m_lastStateChange;
    /// 上一步已知写操作之后的现场指纹；“只改了已知工具能解释的那部分”才允许按工具域复用。
    QString m_lastStateChangeFingerprint;
    /// 持久化的处置状态（跨回合、跨重启）。
    AgentRepairState::State m_repairState;
    /// 本进程里写过工作流的计划：工作流计划清空时才跟着清，从盘上读回的记录不动。
    bool m_planSynced = false;
    /// `workflow.startNewIncident` 成功后记下：等本次调用交回结果、下一次调用前再重置。
    bool m_pendingNewIncident = false;
    std::function<QString()> m_fingerprint;
    /// 记一次证据（同签名覆盖：最新那次才算数）。
    void recordEvidence(const Agent::ToolCall &call, const AgentToolResult &result,
                        const QString &internal);
    /// 已有有效证据时，直接回一条"仍有效"的短结果；没有就返回 false。
    /// @p fullData 交回那一步当时的完整 `data`：`$from` 引用复用的步骤时要用它，短结果里没有。
    bool reuseValidEvidence(const Agent::ToolCall &call, const QString &internal,
                            const QString &signature, AgentToolResult *out,
                            QJsonObject *fullData);

    /// 已执行完的计划步骤结果（从 0 起）。计划里的 `$from` 引用就靠它解析：
    /// `workspaceId` 这类值只有跑完前一步才有，不能要求模型在计划里填一个还没生成的值。
    QList<AgentPlanArguments::StepResult> m_stepResults;
    /// 审批或异步挂起时记下这一发是哪个调用、计划第几步：结果从别的出口回来才知道记到哪。
    QHash<QString, Agent::ToolCall> m_approvalCalls;  ///< 键 = approvalId
    QHash<QString, int> m_approvalPlanIndex;          ///< 键 = approvalId
    QHash<QString, int> m_pendingPlanIndex;           ///< 键 = 签名（异步挂起的那一发）
    /// 派发时接受了哪些参数别名（`data.argumentNotes`）；键 = 归一后的调用签名。
    /// 审批放行与异步完成的结果从别的出口回来，在 `onResult` 里按签名补回结果。
    QHash<QString, QJsonArray> m_argumentNotes;
};
