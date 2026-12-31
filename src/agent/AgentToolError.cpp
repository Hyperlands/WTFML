/**
 * @file AgentToolError.cpp
 * @brief 工具错误分类表（见 .hpp）。
 */

#include "AgentToolError.hpp"

#include <QJsonValue>
#include <QStringList>

namespace {

struct Row {
    AgentToolError::Code code;
    const char *key;
    bool retryable;
    int maxRetries;
    bool needsEvidence;
    bool needsApproval;
    bool terminal;
};

/// 一张表定所有语义。加一个码就在这里加一行，别在别处写第二份 if。
constexpr Row kRows[] = {
    {AgentToolError::Code::None, "none", false, 0, false, false, false},
    // 参数错：改完可以再来，但同一份参数重放没有意义。
    {AgentToolError::Code::InvalidArguments, "invalid_arguments", false, 0, false, false, false},
    // 缺上下文（没锁实例、版本认不出）：先补信息。
    {AgentToolError::Code::MissingRequiredContext, "missing_required_context", false, 0, true, false, false},
    // 本会话/本工具不支持：换一条路，重试同一个没有意义。
    {AgentToolError::Code::UnsupportedOperation, "unsupported_operation", false, 0, false, false, true},
    // 求解没算出方案：同一份候选重放没意义，换掉候选（或减少目标）可以再解。
    {AgentToolError::Code::NoSolution, "no_solution", true, 1, false, false, false},
    {AgentToolError::Code::NetworkError, "network_error", true, 2, false, false, false},
    {AgentToolError::Code::NotFound, "not_found", false, 0, false, false, false},
    // 权限/授权：得用户点头或放开配置，重复调用不会自己好。
    {AgentToolError::Code::PermissionDenied, "permission_denied", false, 0, false, true, false},
    // 写盘需要管理员：不是永久拒绝，等用户在那张卡上点完就能重试（由控制器弹 UAC，
    // 所以这里**不能**让循环自己原地重试：那只会把同一面墙再撞一次）。
    {AgentToolError::Code::ElevationRequired, "elevation_required", false, 0, false, true, false},
    // 完整性失败：盘上那份不可信，先修文件再说。
    {AgentToolError::Code::IntegrityFailure, "integrity_failure", false, 0, true, false, false},
    // 验证没达标是正常业务结果：改了再验可以，同一份现状重放没意义，但不算到此为止。
    {AgentToolError::Code::VerificationFailed, "verification_failed", false, 0, false, false, false},
    {AgentToolError::Code::Timeout, "timeout", true, 1, false, false, false},
    // 事务冲突：要先收尾当前事务，不能硬顶。
    {AgentToolError::Code::TransactionConflict, "transaction_conflict", false, 0, false, false, true},
    // 预算不够：按提示调大 `diskBudgetMb` 或等用户确认后可以再来，同一份参数重放没有意义。
    {AgentToolError::Code::BudgetExceeded, "budget_exceeded", false, 0, false, false, false},
    // 磁盘空间不够：腾出空间才能再来，与预算和授权都无关。
    {AgentToolError::Code::InsufficientSpace, "insufficient_space", false, 0, false, false, false},
    {AgentToolError::Code::Unknown, "unknown", false, 0, false, false, true},
};

const Row *rowFor(AgentToolError::Code code) {
    for (const Row &row : kRows) {
        if (row.code == code) return &row;
    }
    return &kRows[sizeof(kRows) / sizeof(kRows[0]) - 1];
}

}  // namespace

namespace AgentToolError {

Info infoFor(Code code) {
    const Row *row = rowFor(code);
    Info info;
    info.code = row->code;
    info.key = QString::fromLatin1(row->key);
    info.retryable = row->retryable;
    info.maxRetries = row->maxRetries;
    info.needsEvidence = row->needsEvidence;
    info.needsApproval = row->needsApproval;
    info.terminal = row->terminal;
    return info;
}

Code codeFromKey(const QString &key) {
    for (const Row &row : kRows) {
        if (key == QLatin1String(row.key)) return row.code;
    }
    return Code::None;
}

QJsonObject toJson(const Info &info) {
    return QJsonObject{{QStringLiteral("errorCode"), info.key},
                       {QStringLiteral("retryable"), info.retryable},
                       {QStringLiteral("maxRetries"), info.maxRetries},
                       {QStringLiteral("needsEvidence"), info.needsEvidence},
                       {QStringLiteral("needsApproval"), info.needsApproval},
                       {QStringLiteral("terminal"), info.terminal}};
}

Code classify(const AgentToolResult &result) {
    // 工具自己声明的码优先：它比 ErrorKind 更清楚"是哪一类"。
    const QString declared = result.data.value(QStringLiteral("errorCode")).toString();
    if (!declared.isEmpty()) {
        const Code code = codeFromKey(declared);
        if (code != Code::None) return code;
    }
    switch (result.error.kind) {
    case Agent::ErrorKind::NoConfiguration: return Code::MissingRequiredContext;
    case Agent::ErrorKind::Unauthorized: return Code::PermissionDenied;
    case Agent::ErrorKind::RateLimited: return Code::NetworkError;
    case Agent::ErrorKind::Quota: return Code::PermissionDenied;
    case Agent::ErrorKind::Network: return Code::NetworkError;
    case Agent::ErrorKind::Protocol: return Code::Unknown;
    case Agent::ErrorKind::ContextOverflow: return Code::MissingRequiredContext;
    case Agent::ErrorKind::EgressApprovalRequired: return Code::PermissionDenied;
    case Agent::ErrorKind::EgressBlocked: return Code::PermissionDenied;
    case Agent::ErrorKind::ApprovalDenied: return Code::PermissionDenied;
    case Agent::ErrorKind::Cancelled: return Code::None;
    case Agent::ErrorKind::Internal: return Code::Unknown;
    case Agent::ErrorKind::ToolError: break;
    case Agent::ErrorKind::None: return Code::None;
    }
    // ToolError 是个大抽屉：没有工具自己给的码时，退回"兜底不可重试"，
    // 而不是猜成可重试（猜成可重试会让模型无限重放同一个坏调用）。
    return Code::Unknown;
}

Info describe(const AgentToolResult &result) { return infoFor(classify(result)); }

bool isTerminal(const AgentToolResult &result) {
    if (result.status == AgentToolResult::Status::Ok ||
        result.status == AgentToolResult::Status::Pending ||
        result.status == AgentToolResult::Status::ApprovalRequired) {
        return false;
    }
    if (result.status == AgentToolResult::Status::Blocked) return true;
    return describe(result).terminal;
}

bool isRetryableStepFailure(const AgentToolResult &result) {
    if (result.status == AgentToolResult::Status::Ok ||
        result.status == AgentToolResult::Status::Pending ||
        result.status == AgentToolResult::Status::ApprovalRequired) {
        return false;
    }
    // 工作区登记读不出来（登记与 id 不匹配、登记被删）：先看事务状态、恢复或认领，再重发这一步。
    if (result.data.value(QStringLiteral("workspaceRegistrationInvalid")).toBool()) return true;
    const Code code = classify(result);
    return code == Code::TransactionConflict || code == Code::NetworkError || code == Code::Timeout;
}

void annotate(AgentToolResult *result) {
    if (result == nullptr) return;
    if (result->status == AgentToolResult::Status::Ok ||
        result->status == AgentToolResult::Status::Pending ||
        result->status == AgentToolResult::Status::ApprovalRequired) {
        return;
    }
    if (result->data.contains(QStringLiteral("errorCode"))) return;
    const Info info = describe(*result);
    const QJsonObject fields = toJson(info);
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        result->data.insert(it.key(), it.value());
    }
}

}  // namespace AgentToolError
