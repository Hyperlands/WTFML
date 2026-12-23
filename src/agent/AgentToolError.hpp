/**
 * @file AgentToolError.hpp
 * @brief 工具失败的统一分类：一个错误码带齐"能不能重试、要不要补证据、要不要授权、是不是到此为止"。
 *
 * 【为什么单独一层】
 *
 * 以前工具失败只回一句中文（`Agent::ErrorKind::ToolError` 一个抽屉），模型分不清"参数写错了，
 * 改一下再来"和"这条路本会话根本没有，换一条"——两种都只能靠提示词里的自觉。这里把分类、
 * 重试语义和终止判据写成一份表，控制器按表判，模型拿到的是同一份结构化字段。
 *
 * 【不变式】
 *
 * - `terminal` 为真的错误不再执行第二次（同一工具 + 同一参数），只能换参数或换一条路。
 * - 不可重试但非终止的错误（例如参数错）允许改完再来；`maxRetries` 只对 `retryable` 生效。
 * - 表单是唯一出处：`infoFor()` 与 `classify()` 不许各自维护一套映射。
 */

#pragma once

#include "AgentTool.hpp"

#include <QJsonObject>
#include <QString>

namespace AgentToolError {

enum class Code {
    None,
    InvalidArguments,
    MissingRequiredContext,
    UnsupportedOperation,
    /// 约束求解没算出可行方案：换掉候选（少几个目标、换个版本）可以再解一次。
    NoSolution,
    NetworkError,
    NotFound,
    PermissionDenied,
    /// 写盘被 ACL 拒绝，本程序可以问用户要一次管理员授权（不是永久拒绝）。
    /// 拿到授权后同一个调用可以重试，所以它和 `PermissionDenied` 不同。
    ElevationRequired,
    IntegrityFailure,
    /// 验证跑过了但没达到目标：改了东西再验可以，同一份现状重放没意义。
    VerificationFailed,
    Timeout,
    TransactionConflict,
    /// 事务预算不够：范围比批到的预算大。按提示调大 `diskBudgetMb`（或等用户确认那张卡）
    /// 可以再来，同一份参数重放没有意义。
    BudgetExceeded,
    /// 磁盘空间不够：腾出空间才能再来，与预算、授权都无关。
    InsufficientSpace,
    /// 兜底：有错误但归不进上面任何一类（仍然按"不可重试"处理）。
    Unknown,
};

/// 计划步原地重试的次数上限：同一步（同工具同参数）最多重发 2 次，第 3 次失败才把计划判死。
inline constexpr int kMaxStepRetries = 2;

struct Info {
    Code code = Code::None;
    QString key;            ///< 落盘/给模型看的稳定串（`invalid_arguments` 这类）
    bool retryable = false;
    /// 同一调用（同工具 + 同参数）在**状态没变**时的最多尝试次数；`retryable` 为假时不看它。
    int maxRetries = 0;
    bool needsEvidence = false;   ///< 要补证据才能重试（先查再改）
    bool needsApproval = false;   ///< 需要用户授权才能继续
    bool terminal = false;        ///< 到此为止：不再执行同一调用，让模型换路或上报
};

/// 这张表是唯一出处。
Info infoFor(Code code);
Code codeFromKey(const QString &key);
/// 把 Info 摊成可以直接塞进 `AgentToolResult::data` 的字段。
QJsonObject toJson(const Info &info);

/// 从一次失败结果里判码：优先看工具自己给的 `errorCode`，其次看 `Agent::ErrorKind`。
Code classify(const AgentToolResult &result);
/// 便利函数：判码 + 取表。
Info describe(const AgentToolResult &result);
/// 这次失败是否属于"同一调用不必再试第二次"。
bool isTerminal(const AgentToolResult &result);

/**
 * 这次失败是不是「原地重发同一步就能好」：事务冲突、工作区登记失效、网络错误、超时。
 *
 * 命中时计划不转失败、不重交计划也不重新审批（`AgentWorkflow::recordResult()`），执行控制器
 * 也不封口（`AgentExecutionController::onResult()`），模型可以把同一步原样再发一次。
 * 次数上限见 `kMaxStepRetries`。
 */
bool isRetryableStepFailure(const AgentToolResult &result);

/// 把失败结果补上分类字段（就地改 `data`）。幂等。
void annotate(AgentToolResult *result);

}  // namespace AgentToolError
