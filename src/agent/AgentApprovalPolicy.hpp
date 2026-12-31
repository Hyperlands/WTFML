/**
 * @file AgentApprovalPolicy.hpp
 * @brief 审批闸：统一决定工具调用是直接执行、逐次确认还是硬阻断。
 *
 * 放行只有三种来源：本地只读、已批准计划里的当前这一步（工具名与整份参数都对得上）、以及
 * Auto-safe 授权范围内的事务工作区写入。会话级放行给两档：联网工具（`web.search` / `web.fetch`
 * 的"本会话允许联网"）与平台查询（`mods.*` / `resources.search` 这类只发标识的请求，
 * 严格外发下一律不给）。审批状态只存"请求"，不存"已批准"布尔；重启后必须重新确认。
 */

#pragma once

#include "AgentEgressPolicy.hpp"
#include "AgentSettings.hpp"
#include "AgentSkill.hpp"
#include "AgentTool.hpp"
#include "AgentWorkflow.hpp"

#include <QDateTime>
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
    PlatformQuery,      ///< 外部平台查询（`mods.*` 这类启动器自己的请求）；非严格外发下可会话放行
    WebSource,          ///< 联网读（`web.search` / `web.fetch`），可按会话放行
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
    bool sessionScoped = false; ///< 可以“本会话允许”（会话内不再逐次确认）；严格外发下一律为假
    bool batchForbidden = false;///< 不可批量放行：每次都是独立一张卡
};

/// 这个工具在这个调用上下文里属于哪一档。@p workspaceId 非空 = 落到事务工作区。
Tier tierOf(const QString &toolName, AgentRisk risk, const QString &workspaceId = QString());
/// 写操作只能落在事务工作区里的工具（缺 workspaceId 要拒绝的那几个）。
bool isWorkspaceBoundTool(const QString &toolName);
/// @p strictEgress 打开时（D11 严格外发）会话放行一律不给。
TierInfo infoFor(Tier tier, bool strictEgress = false);

/// 只有联网那一档与平台查询档允许“本会话放行”（严格外发下一律不给）。
bool allowsSessionApproval(const QString &toolName, const QString &workspaceId);
bool allowsSessionApproval(const QString &toolName);

Decision decide(const QString &toolName, AgentRisk risk, bool egressNeedsConfirmation);

/// 底线清单（#317）：**任何权限档与计划批准都不覆盖**，每次都逐次确认。
///
/// 清单（6 项）：`saves/` 下的 `fs.write`、`instance.repairCore`、`settings.set` 的
/// `java.path` / `args.extraJvm`、外部 MCP（`mcp__*`）、`command.diagnose`、`backup.restore`。
/// `resources.install`、`play.install`、`loader.install/attach/rollback` 按权限档决定，不在此表。
bool alwaysConfirm(const Agent::ToolCall &call);

/// 统一决策的结果：所有引擎只解释这个结果，不再各自拼审批规则。
enum class Action { Allow, AskUser, Block };

/// 保持现行错误码与结果字段（Status::Blocked / blockedByWorkflow / autoSafeDenied）不变。
enum class BlockKind {
    None,
    Egress,        ///< D11 凭据 / 二进制 / 写路径白名单
    WorkflowGate,  ///< 技能白名单 / 只读会话 / 工作流失败
    AutoSafeDeny,  ///< Auto-safe 硬禁止（写路径带 `..`，越出工作区）
    Precondition,  ///< 诊断命令总开关关闭 / 活动事务期直写原实例等
};

struct Context {
    // 会话与实例
    QString sessionId;
    QString instanceId;
    bool strictEgress = false;
    /// 权限档（#317）：ask / auto / full；缺省 Ask（未传档位的独立调用走最保守档）。
    AgentPermissionMode permissionMode = AgentPermissionMode::Ask;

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
    /// 已有**获批**的修复计划（不论这一发是不是计划里的当前这一步）。与 `hasActiveTransaction`
    /// 一起决定「写类工具缺 workspaceId 要不要硬拦」：确有事务或计划在身时才拦。
    bool planApproved = false;
    /// 计划停在失败阶段时，这一发是不是「原地重发同一步」且还有重试次数
    /// （由复合层用 `AgentWorkflow::stepRetryAvailable()` 填）：命中时失败阶段那道闸放行。
    bool stepRetryAvailable = false;

    // 事务与 Auto-safe
    bool hasActiveTransaction = false;
    bool autoSafeEnabled = false;
    QString autoSafeWorkspaceId;

    // 已放行缓存与外部条件
    bool webSessionAllowed = false;  ///< 本会话已允许联网
    /// `web.fetch` 的网址里有没出现过的（不在玩家消息里，也不在成功的 `web.*` 结果里）。
    bool webUrlUnseen = false;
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
    /// 这一发放行是因为处于「完全访问」档（完成后需产出 `AutoExecutedRecord` 通知与还原句柄）。
    bool fullAccessApplied = false;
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

/// 策略回退到逐次确认（`Action::AskUser`）时把原因贴到审批请求上：审批卡与会话日志
/// （`approval requested … reason=`）都看得到「为什么还要人工确认」。
/// 只读与外发读的卡不经过复合层替点「允许」，子引擎自己贴这一行。
void annotateApprovalReason(const Verdict &verdict, AgentToolResult *result);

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

/// 完全访问档自动执行后的还原方式。
enum class UndoKind {
    None,             ///< 无需还原（计划批准、空差异提交等未改盘操作）
    BackupRestore,    ///< 按 `backupId` 恢复快照（`repair.finish commit`、`resources.install`）
    LoaderRollback,   ///< 按 `recordId` 恢复 `versions/<id>/<id>.json`（`loader.attach`、`loader.rollback`）
    DeleteInstance,   ///< 按 `instanceName` 删除新建实例，或按 `taskId` 取消排队（`play.install`）
    DiscardLoaderDir, ///< 清理本次新建的独立加载器目录 `targetVersionId`（`loader.install`）
};

/// 完全访问档每次自动执行产出的只读记录，供会话「已自动执行」卡与 HUD 通知使用。
struct AutoExecutedRecord {
    QString id;           ///< 工具调用 id（`call.id`）
    QString sessionId;
    QString instanceId;
    QString toolName;     ///< 内部工具名
    QString displayName;  ///< 工具显示名
    QString summary;      ///< 一句人话摘要
    UndoKind undoKind = UndoKind::None;
    /// 还原句柄（按 `undoKind` 存对应字段：`backupId` / `recordId` / `instanceName`+`taskId` / `targetVersionId`）。
    QJsonObject undoHandle;
    QDateTime executedAt;

    bool canUndo() const { return undoKind != UndoKind::None && !undoHandle.isEmpty(); }
    QJsonObject toJson() const;
    static AutoExecutedRecord fromJson(const QJsonObject &object);
    static QString undoKindKey(UndoKind kind);
    static UndoKind undoKindFromKey(const QString &key);
};

/// 根据工具调用与执行结果构造「已自动执行」记录并提取还原句柄。
AutoExecutedRecord buildAutoExecutedRecord(const Agent::ToolCall &call,
                                           const AgentToolResult &result,
                                           const QString &sessionId = QString(),
                                           const QString &instanceId = QString());

bool approvalRequestLooksPersisted(const QJsonObject &object);

}  // namespace AgentApprovalPolicy
