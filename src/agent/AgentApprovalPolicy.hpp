/**
 * @file AgentApprovalPolicy.hpp
 * @brief 审批闸：统一决定工具调用是直接执行、逐次确认还是硬阻断。
 *
 * 放行只有三种来源：本地只读、已批准计划里的当前这一步（工具名与整份参数都对得上）、以及
 * Auto-safe 授权范围内的事务工作区写入。会话级放行只给联网工具（`web.search` / `web.fetch`
 * 的"本会话允许此来源"）。审批状态只存"请求"，不存"已批准"布尔；重启后必须重新确认。
 */

#pragma once

#include "AgentEgressPolicy.hpp"
#include "AgentSkill.hpp"
#include "AgentTool.hpp"
#include "AgentWorkflow.hpp"

#include <QJsonObject>
#include <QString>

namespace AgentApprovalPolicy {

enum class Decision { Auto, PerAction, Blocked };

/**
 * 审批档：按"会动到哪一层盘"分档，而不是按风险等级一刀切。
 *
 * 分档的理由：本地只读诊断失败一次没什么代价；外部平台查询只是发 hash 出去；工作区修改
 * 改的是副本；而真实 `versions/` 与共享 `libraries/` 的写入会改变下一个实例的启动条件。
 * 只有联网那一档可以会话放行（用户点了"本会话允许"，仍是一次明确授权）；外部 MCP 由第三方
 * 服务器声明工具，单列一档、永远逐次。
 */
enum class Tier {
    LocalRead,          ///< 本地只读诊断（含内置诊断命令）
    PlatformQuery,      ///< 外部平台查询（`mods.*` 这类启动器自己的请求）
    WebSource,          ///< 联网读（`web.search` / `web.fetch`），本会话可按 host 放行
    WorkspaceWrite,     ///< 事务工作区里的修改（改的是副本）
    ExternalMcp,        ///< 外部 MCP 工具：只存请求、永远逐次
    RealVersionWrite,   ///< 真实 `versions/` 写入（`loader.*`）
    SharedLibraryWrite, ///< 共享 `libraries/` 写入（`instance.repairCore`）
    ResourceInstall,    ///< 往锁定实例里装资源（`resources.install`）：每次一张卡，不可批量
};

struct TierInfo {
    Tier tier = Tier::LocalRead;
    QString key;             ///< `local_read` / `platform_query` / `web_source` /
                             ///< `workspace_write` / `external_mcp` / `real_version_write` /
                             ///< `shared_library_write` / `resource_install`
    bool autoApprove = false;///< 不需要审批卡
    bool sessionScoped = false; ///< 可以“本会话允许”（会话内不再逐次确认）
    bool batchForbidden = false;///< 不可批量放行：每次都是独立一张卡
};

/// 这个工具在这个调用上下文里属于哪一档。@p workspaceId 非空 = 落到事务工作区。
Tier tierOf(const QString &toolName, AgentRisk risk, const QString &workspaceId = QString());
/// 写操作只能落在事务工作区里的工具（缺 workspaceId 要拒绝的那几个）。
bool isWorkspaceBoundTool(const QString &toolName);
/// @p strictEgress 打开时（D11 严格外发）会话放行一律不给。
TierInfo infoFor(Tier tier, bool strictEgress = false);

/// 只有联网那一档允许“本会话放行”，且只对 `web.search` / `web.fetch` 为真。
bool allowsSessionApproval(const QString &toolName, const QString &workspaceId);
bool allowsSessionApproval(const QString &toolName);

Decision decide(const QString &toolName, AgentRisk risk, bool egressNeedsConfirmation);

/// 决定 2：**计划内也逐次确认**的清单。计划批准覆盖不了这些，Auto-safe 也覆盖不了。
///
/// 清单：`settings.set` 的 `java.path` / `args.extraJvm`、落在 `saves/` 的 `fs.write`、
/// `backup.restore`、`instance.repairCore`、`loader.install/attach/rollback`；外加外部 MCP、
/// `command.diagnose`（D9）与 `play.install`（D13）。
///
/// 平台查询、敏感读（D11）、联网与提交不走这张表：它们各自有专门的规则（平台查询与联网按
/// 会话放行、敏感读看外发决策），而计划覆盖只作用于写类工具，所以照样逐次确认。
///
/// D2 的资源安装与撤销工具登记在这张表里（单列一档、每次一张卡）。
bool alwaysConfirm(const Agent::ToolCall &call);

/// 统一决策的结果：所有引擎只解释这个结果，不再各自拼审批规则。
enum class Action { Allow, AskUser, Block };

/// 保持现行错误码与结果字段（Status::Blocked / blockedByWorkflow / autoSafeDenied）不变。
enum class BlockKind {
    None,
    Egress,        ///< D11 凭据 / 二进制 / 写路径白名单
    WorkflowGate,  ///< 技能白名单 / 只读模式 / 工作流失败
    AutoSafeDeny,  ///< Auto-safe 硬禁止（写路径带 `..`，越出工作区）
    Precondition,  ///< 诊断命令总开关关闭 / 活动事务期直写原实例等
};

struct Context {
    // 会话与实例
    QString sessionId;
    QString instanceId;
    bool strictEgress = false;

    // 技能与工作流/计划（复合层传入；直调子引擎时 checkWorkflowGate = false）
    AgentSkill skill;
    bool checkWorkflowGate = false;
    bool workflowActive = false;
    AgentWorkflowStage workflowStage = AgentWorkflowStage::Collect;
    /// 工作流停在失败状态时的原因（哪一步、失败摘要）：闸门拒绝时把它写进理由（#304）。
    QString workflowFailure;
    /// 计划已批准，而且这次调用就是计划里的当前这一步（工具名与整份参数都对得上）。
    /// 由复合层用 `AgentWorkflow::planCovers()` 填。
    bool planCovers = false;

    // 事务与 Auto-safe
    bool hasActiveTransaction = false;
    bool autoSafeEnabled = false;
    QString autoSafeWorkspaceId;

    // 已放行缓存与外部条件
    bool webHostSessionAllowed = false;
    bool modPlatformSessionApproved = false;
    bool modHostAvailable = false;
    bool diagnoseCommandsEnabled = false;
    bool hasEgressDecision = false;
    AgentEgressPolicy::Decision egressDecision = AgentEgressPolicy::Decision::Auto;
    QString egressReason;

    // 子引擎完成前置校验后提供的事实
    bool checkPreconditions = true;
    bool operationNoop = false;
    bool planReused = false;
};

struct Verdict {
    Action action = Action::AskUser;
    BlockKind blockKind = BlockKind::None;
    Tier tier = Tier::LocalRead;
    bool sessionAllowAvailable = false;
    bool batchForbidden = false;
    bool autoSafeApplied = false;
    /// 这一发放行是因为它在已批准的计划里（计划批准覆盖了这一步）。
    bool planApplied = false;
    int autoSafeLaunches = 0;
    /// 给模型看的拒绝原因：原样回给工具结果，模型靠它改调用，可以带参数名。
    QString reason;
    /// 工具卡上给玩家看的拒绝原因：书面、简短，不出现参数名、字段名、英文标识。
    /// `block()` 出口都会填；本来就是人话的原因与 `reason` 相同。
    QString playerReason;
};

/// 把一条拒绝原因（给模型的那句）换成卡上给玩家看的那句。认得的是 `decide()` 发出过的拒绝原因
/// 和 `rememberPlayerReason()` 登记过的；认不得返回空串。工具卡摘要的唯一出处。
QString playerReason(const QString &modelReason);

/// 登记一句策略之外的拒绝原因（引擎自己拒绝的）对应的玩家文案。
void rememberPlayerReason(const QString &modelReason, const QString &playerText);

/// 登记一句带系统错误原文的句子（「无法创建临时文件：%1」，%1 可能是英文）：卡片句只留冒号前的中文、
/// 句末补句号，完整原句仍给模型和「原始数据」。返回原句，可直接包在 `makeError(...)` 里。
QString rememberSystemTextReason(const QString &message);

/// 唯一审批入口：技能/计划闸、Auto-safe、D11 外发、会话放行与工具特例都在这里判。
Verdict decide(const Agent::ToolCall &call, const Context &context);

/// 组装持久化/展示用的审批请求（不含“已批准”字段）。
QJsonObject request(const QString &toolName, const QString &displayName, const QString &target,
                    const QString &summary, const QString &preview, const QString &diff,
                    const QString &backupHint, const QJsonObject &egress,
                    bool strictEgress = false);

/// 同上，但把调用上下文（工作区块）带进来，审批卡上就能写明档位与“不可批量”。
QJsonObject requestForTool(const QString &toolName, const QString &workspaceId,
                          const QString &displayName, const QString &target,
                          const QString &summary, const QString &preview, const QString &diff,
                          const QString &backupHint, const QJsonObject &egress,
                          bool strictEgress = false);

bool approvalRequestLooksPersisted(const QJsonObject &object);

}  // namespace AgentApprovalPolicy
