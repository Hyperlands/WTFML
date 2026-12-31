/**
 * @file AgentFileToolEngine.cpp
 * @brief 文件工具的执行/审批（见 .hpp）。
 */

#include "AgentFileToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentInstanceLock.hpp"
#include "AgentRepairTransaction.hpp"
#include "AgentWorkspaceStore.hpp"
#include "AgentRedaction.hpp"

#include "../util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

namespace {
AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message) {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

/// 带标准错误码的失败：`AgentToolError` 按码判重试与封口，不再一律落回 `unknown`。
AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                            const QString &errorCode) {
    AgentToolResult result = errorResult(kind, message);
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

/**
 * 路径类失败的统一说法（#303）：说清是相对哪个根解析的。
 *
 * 四个 `fs.*` 工具的根都是**锁定实例目录**，不是游戏目录：模型把 `versions` 当游戏目录
 * 的相对路径来用的时候，报错里只说「路径不存在」看不出这一点。
 *
 * @p errorCode 是 `not_found` 且路径落在 `versions` 下面时，把实例目录本身再说一遍：
 * 根就是 `versions/<实例名>/`，不能再从 `versions/` 往上访问（阶段 C）。
 */
QString pathProblem(const QString &problem, const QString &relative, const QString &instance,
                    const QString &errorCode = QString()) {
    const QString shown = relative.isEmpty()
                              ? QCoreApplication::translate("AgentFileToolEngine", "实例根目录")
                              : relative;
    QString text = QCoreApplication::translate(
                       "AgentFileToolEngine",
                       "%1（解析到的相对路径：%2，相对的是锁定实例%3的目录，不是游戏目录）")
                       .arg(problem, shown,
                            instance.isEmpty() ? QString()
                                               : QStringLiteral("「%1」").arg(instance));
    // `versions` 不在实例根下，而在游戏目录下：模型报错之后才有机会知道这一点，所以直接说清。
    if (relative.startsWith(QStringLiteral("versions"))) {
        text += QCoreApplication::translate(
            "AgentFileToolEngine",
            "。实例根用 \".\"；列整个游戏目录的 versions/ 不在这些工具的范围内。");
        if (errorCode == QLatin1String("not_found")) {
            text += instance.isEmpty()
                        ? QCoreApplication::translate(
                              "AgentFileToolEngine",
                              "fs.* 的根目录就是当前锁定实例目录（versions/<实例名>/），"
                              "不需要也不能再从 versions/ 往上访问。")
                        : QCoreApplication::translate(
                              "AgentFileToolEngine",
                              "fs.* 的根目录就是当前锁定实例目录（versions/%1/），"
                              "不需要也不能再从 versions/ 往上访问；"
                              "如需读取其他实例，请先在智能体页顶部的「实例」处更换锁定的实例。")
                              .arg(instance);
        }
    }
    return text;
}

AgentApprovalPolicy::Context policyContext(const AgentToolContext &context,
                                           const AgentEgressPolicy::Result &egress,
                                           bool strictEgress) {
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = strictEgress;
    policy.permissionMode = context.permissionMode;
    policy.hasEgressDecision = true;
    policy.egressDecision = egress.decision;
    policy.egressReason = egress.reason;
    return policy;
}

/// 自动审批 / 完全访问档：实例内已脱敏的只读内容不再逐次确认（严格模式仍逐次）。
bool autoApproveReads(const AgentToolContext &context) {
    return context.permissionMode != AgentPermissionMode::Ask;
}

/// `workspaceId` 指到的那份实例目录（`<workspace>/versions/<versionId>`）：`fs.read` 与
/// `fs.write` 带 `workspaceId` 时用同一套解析。失败时把带码的错误写进 @p error。
bool resolveWorkspaceRoot(const AgentToolContext &context, const QString &workspaceId,
                          bool requireActiveTransaction, QString *rootPath,
                          AgentToolResult *error) {
    AgentWorkspaceStore workspaces;
    AgentWorkspaceRecord workspace;
    QString problem;
    if (!workspaces.load(workspaceId, &workspace, &problem)) {
        *error = errorResult(Agent::ErrorKind::ToolError,
                             problem.isEmpty()
                                 ? QCoreApplication::translate("AgentFileToolEngine", "找不到该工作区。")
                                 : problem,
                             QStringLiteral("not_found"));
        return false;
    }
    if (workspace.sourceInstanceId != context.instanceId) {
        *error = errorResult(Agent::ErrorKind::ToolError,
                             QCoreApplication::translate("AgentFileToolEngine", "工作区与当前实例不匹配。"),
                             QStringLiteral("transaction_conflict"));
        return false;
    }
    if (requireActiveTransaction) {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, nullptr) || !record.active()) {
            *error = errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentFileToolEngine",
                                            "该工作区不属于当前活动事务，无法读取。"),
                QStringLiteral("transaction_conflict"));
            return false;
        }
    }
    *rootPath = workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId;
    return true;
}

// ---------- 归档（zip/jar）只读检查的上限 ----------
//
// 模型看得见的数字写进工具说明与 schema；这里这一份是执行时的硬判据。
constexpr int kArchiveListLimitMax = 500;                      ///< `fs.listArchive` 一页最多多少条
constexpr int kArchiveMaxEntries = 20000;                      ///< 归档炸弹：条目数上限
constexpr qint64 kArchiveEntryMaxBytes = 32LL * 1024 * 1024;   ///< 归档炸弹：单条目解压后上限
constexpr int kArchiveEntryReadMaxBytes = 256 * 1024;           ///< `fs.readArchiveEntry` 一页上限
constexpr qint64 kArchiveMaxRatio = 200;                       ///< 归档炸弹：压缩比上限
constexpr int kArchiveInlineBytes = 16 * 1024;                 ///< 超过就落模型可读 artifact

/// 条目名只收归档里那种形状：不是绝对路径、没有盘符、没有 `..` 段。
/// 条目名来自第三方压缩包，按不可信数据处理（它还要拼进 PowerShell 脚本）。
bool safeArchiveEntryName(const QString &entry) {
    if (entry.isEmpty() || entry.size() > 1024) return false;
    if (QDir::isAbsolutePath(entry) || entry.startsWith(QLatin1Char('/')) ||
        entry.startsWith(QLatin1Char('\\')) || entry.contains(QLatin1Char(':')) ||
        entry.contains(QLatin1Char('\n')) || entry.contains(QLatin1Char('\r'))) {
        return false;
    }
    for (const QString &segment : entry.split(QLatin1Char('/'))) {
        if (segment == QLatin1String("..")) return false;
    }
    return true;
}

/// 归档两个工具共用的路径解析：与 `fs.read` 同一套规则（实例内相对路径、拒绝 `..` 与绝对路径、
/// 可带 `workspaceId`），外加凭据文件拒读。失败时把带码的错误写进 @p error。
bool resolveArchiveFile(const AgentToolContext &context, const Agent::ToolCall &call,
                        AgentWinPath::Info *info, QString *relative, AgentToolResult *error) {
    const QString requested = call.arguments.value(QStringLiteral("path")).toString();
    const QString stripped = AgentFileTools::relativeToInstanceRoot(context.rootPath, requested);
    if (AgentEgressPolicy::kindForPath(stripped) == AgentEgressPolicy::Kind::CredentialFile) {
        *error = errorResult(Agent::ErrorKind::EgressBlocked,
                             QCoreApplication::translate("AgentFileToolEngine", "禁止读取凭据文件。"),
                             QStringLiteral("permission_denied"));
        return false;
    }
    QString readRoot = context.rootPath;
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    if (!workspaceId.isEmpty() &&
        !resolveWorkspaceRoot(context, workspaceId, true, &readRoot, error)) {
        return false;
    }
    QString problem;
    QString errorCode;
    QString resolved;
    if (!AgentFileTools::resolveInstancePath(readRoot, requested, false, info, &resolved, &problem,
                                             &errorCode)) {
        *error = errorResult(Agent::ErrorKind::ToolError,
                             pathProblem(problem, resolved, context.instanceName, errorCode),
                             errorCode);
        return false;
    }
    if (info->isDirectory) {
        *error = errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine", "目标是目录，不是压缩包。"),
            QStringLiteral("invalid_arguments"));
        return false;
    }
    if (relative != nullptr) *relative = resolved;
    return true;
}
}  // namespace

AgentFileToolEngine::AgentFileToolEngine(AgentFileTools *files, AgentArtifactStore *artifacts,
                                         ContextProvider provider)
    : m_files(files), m_artifacts(artifacts), m_provider(std::move(provider)) {}

QJsonArray AgentFileToolEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &spec : AgentToolRegistry::fileBuiltins()) {
        result.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                                  {QStringLiteral("function"),
                                   QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(spec.name)},
                                               {QStringLiteral("description"), spec.description},
                                               {QStringLiteral("parameters"), spec.schema}}}});
    }
    return result;
}

AgentToolResult AgentFileToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internalName = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(internalName);
    if (spec.name.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    QString problem;
    if (!AgentToolRegistry::validateArguments(spec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem,
                           QStringLiteral("invalid_arguments"));
    }
    Agent::ToolCall routed = call;
    routed.name = internalName;
    QString contextProblem;
    const AgentToolContext context = m_provider(&contextProblem);
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem,
                           QStringLiteral("missing_required_context"));
    }
    if (!context.serverId.isEmpty() && internalName.startsWith(QLatin1String("fs."))) {
        return errorResult(Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine", "服务端会话请使用日志和崩溃报告工具。"),
            QStringLiteral("unsupported_operation"));
    }
    if (internalName == QStringLiteral("fs.list")) return handleList(routed, context);
    if (internalName == QStringLiteral("fs.listNames")) return handleListNames(routed, context);
    if (internalName == QStringLiteral("fs.read")) return handleRead(routed, context);
    if (internalName == QStringLiteral("fs.listArchive")) return handleListArchive(routed, context);
    if (internalName == QStringLiteral("fs.readArchiveEntry")) {
        return handleReadArchiveEntry(routed, context);
    }
    if (internalName == QStringLiteral("fs.write")) return handleWrite(routed, context);
    if (internalName == QStringLiteral("artifact.read")) return handleArtifactRead(routed, context);
    if (internalName == QStringLiteral("artifact.search")) return handleArtifactSearch(routed, context);
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentFileToolEngine", "工具未实现。"),
                       QStringLiteral("unsupported_operation"));
}

QJsonObject AgentFileToolEngine::egressJson(const AgentEgressPolicy::Result &result,
                                            const AgentEgressPolicy::Kind kind) const {
    return QJsonObject{{QStringLiteral("kind"), AgentEgressPolicy::kindKey(kind)},
                       {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(result.decision)},
                       {QStringLiteral("reason"), result.reason},
                       {QStringLiteral("redactionHits"), result.redactionHits}};
}

bool AgentFileToolEngine::autoNotice(const AgentEgressPolicy::Result &result) const {
    return result.decision == AgentEgressPolicy::Decision::Auto && result.needsNotice;
}

AgentToolResult AgentFileToolEngine::handleList(const Agent::ToolCall &call,
                                                const AgentToolContext &context) {
    const QString relative = AgentFileTools::relativeToInstanceRoot(
        context.rootPath, call.arguments.value(QStringLiteral("path")).toString());
    QString problem;
    QString errorCode;
    const AgentDirMetadata metadata =
        m_files->list(context.rootPath, relative, &problem, &errorCode);
    if (!problem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           pathProblem(problem, relative, context.instanceName, errorCode),
                           errorCode);
    }
    AgentEgressPolicy::Request egressRequest;
    egressRequest.kind = AgentEgressPolicy::Kind::DirectoryMetadata;
    egressRequest.relativePath = relative;
    egressRequest.strictMode = context.strictEgress || m_strictEgress;
    egressRequest.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(egressRequest);
    const bool strictEgress = context.strictEgress || m_strictEgress;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = Pending::Kind::DirectoryMetadata;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, egressRequest.kind);
    pending.directory = metadata;
    pending.summary = metadata.summary;
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult asked = approvalRequired(
            pending, metadata.summary, QString(), QString(),
            QCoreApplication::translate("AgentFileToolEngine", "只返回目录元数据，不含文件名。"),
            pending.egress);
        annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = metadata.summary;
    result.data = QJsonObject{{QStringLiteral("entries"), metadata.entryCount},
                              {QStringLiteral("files"), metadata.fileCount},
                              {QStringLiteral("directories"), metadata.directoryCount},
                              {QStringLiteral("bytes"), metadata.totalSize},
                              {QStringLiteral("truncated"), metadata.truncated},
                              {QStringLiteral("egress"), pending.egress},
                              {QStringLiteral("autoReadNotice"), autoNotice(egress)}};
    return result;
}

AgentToolResult AgentFileToolEngine::handleListNames(const Agent::ToolCall &call,
                                                     const AgentToolContext &context) {
    const QString relative = AgentFileTools::relativeToInstanceRoot(
        context.rootPath, call.arguments.value(QStringLiteral("path")).toString());
    const int limit = call.arguments.value(QStringLiteral("limit")).toInt(2000);
    bool truncated = false;
    QString problem;
    QString errorCode;
    const QList<AgentFileNameEntry> names =
        m_files->listNames(context.rootPath, relative, limit, &truncated, &problem, &errorCode);
    if (!problem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           pathProblem(problem, relative, context.instanceName, errorCode),
                           errorCode);
    }
    QString text;
    for (const AgentFileNameEntry &entry : names) {
        text += entry.name + (entry.directory ? QStringLiteral("/") : QString()) + QLatin1Char('\n');
    }
    const AgentRedaction::Result redacted = AgentRedaction::redact(text);
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::FileNameList;
    request.relativePath = relative;
    request.content = text;
    request.strictMode = context.strictEgress || m_strictEgress;
    request.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }

    Pending pending;
    pending.kind = Pending::Kind::FileNames;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, request.kind);
    pending.content = redacted.text;
    pending.names = names;
    pending.namesTruncated = truncated;
    pending.summary = (truncated ? QCoreApplication::translate("AgentFileToolEngine", "完整文件名清单：%1 项（已截断）")
                                 : QCoreApplication::translate("AgentFileToolEngine", "完整文件名清单：%1 项"))
                          .arg(names.size());
    // 自动审批 / 完全访问档（非严格模式）直接返回：这一条原先无条件弹卡，
    // 导致排查模组时连切两次「完全访问」也得逐个点允许。
    if (verdict.action == AgentApprovalPolicy::Action::Allow) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = QJsonObject{{QStringLiteral("names"), pending.content},
                                  {QStringLiteral("truncated"), pending.namesTruncated},
                                  {QStringLiteral("egress"), pending.egress},
                                  {QStringLiteral("autoReadNotice"), autoNotice(egress)}};
        return result;
    }
    AgentToolResult asked = approvalRequired(
        pending, pending.summary, AgentRedaction::preview(redacted.text, 4000), QString(),
        QCoreApplication::translate("AgentFileToolEngine", "不提供「本会话允许此目录」，每次均需重新确认。"),
        pending.egress);
    annotateApprovalReason(verdict, &asked);
    return asked;
}

AgentToolResult AgentFileToolEngine::handleRead(const Agent::ToolCall &call,
                                                const AgentToolContext &context) {
    const QString relative = AgentFileTools::relativeToInstanceRoot(
        context.rootPath, call.arguments.value(QStringLiteral("path")).toString());
    const AgentEgressPolicy::Kind kind = AgentEgressPolicy::kindForPath(relative);
    if (kind == AgentEgressPolicy::Kind::CredentialFile) {
        return errorResult(Agent::ErrorKind::EgressBlocked,
                           QCoreApplication::translate("AgentFileToolEngine", "禁止读取凭据文件。"),
                           QStringLiteral("permission_denied"));
    }
    const int maxBytes = call.arguments.value(QStringLiteral("maxBytes")).toInt(0);
    const QJsonValue offsetValue = call.arguments.value(QStringLiteral("offset"));
    const QJsonValue tailValue = call.arguments.value(QStringLiteral("tailBytes"));
    const bool hasOffset = !offsetValue.isUndefined() && !offsetValue.isNull();
    const bool hasTail = !tailValue.isUndefined() && !tailValue.isNull();
    if (hasOffset && hasTail) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "offset 与 tailBytes 不能同时使用。"),
                           QStringLiteral("invalid_arguments"));
    }
    const qint64 offset = hasOffset ? offsetValue.toVariant().toLongLong() : 0;
    const int tailBytes = hasTail ? tailValue.toInt() : 0;
    if (offset < 0 || (hasTail && (tailBytes < 1 || tailBytes > 1048576))) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "offset/tailBytes 超出允许范围。"),
                           QStringLiteral("invalid_arguments"));
    }
    // 带 `workspaceId` 时读事务工作区里的副本：它有自己的 NTFS FileId，
    // `fs.write` 要的 `fileIdentityToken` 只能从这份副本上拿。
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    QString readRoot = context.rootPath;
    if (!workspaceId.isEmpty()) {
        AgentToolResult workspaceError;
        if (!resolveWorkspaceRoot(context, workspaceId, true, &readRoot, &workspaceError)) {
            return workspaceError;
        }
    }
    const AgentFileReadResult read =
        m_files->read(readRoot, relative, maxBytes, offset, tailBytes);
    if (!read.ok) {
        return errorResult(read.error.kind,
                           pathProblem(read.error.message, relative, context.instanceName,
                                       read.errorCode),
                           read.errorCode);
    }

    AgentEgressPolicy::Request request;
    request.kind = kind;
    request.relativePath = relative;
    request.content = read.redactedText;
    request.strictMode = context.strictEgress || m_strictEgress;
    request.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = Pending::Kind::Read;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, kind);
    pending.read = read;
    pending.content = egress.redactedContent;
    pending.summary = (read.truncated ? QCoreApplication::translate("AgentFileToolEngine", "读取文本：%1（%2 字节，已截断）")
                                      : QCoreApplication::translate("AgentFileToolEngine", "读取文本：%1（%2 字节）"))
                          .arg(relative)
                          .arg(read.size);
    if (!workspaceId.isEmpty()) {
        pending.summary += QCoreApplication::translate("AgentFileToolEngine", "（事务工作区副本）");
    }
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult asked = approvalRequired(
            pending, pending.summary, AgentRedaction::preview(egress.redactedContent, 4000), QString(),
            QCoreApplication::translate("AgentFileToolEngine", "确认后仅发送脱敏片段，不提供本会话的目录放行。"),
            pending.egress);
        annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = pending.summary;
    QString content = egress.redactedContent;
    QString modelArtifact;
    if (content.toUtf8().size() > 16 * 1024) {
        QString artifactProblem;
        if (m_artifacts != nullptr &&
            m_artifacts->putModelReadable(context.sessionId, content, &modelArtifact,
                                          &artifactProblem)) {
            content = content.left(16 * 1024) + QChar(10) +
                      QStringLiteral("…(content from this read is stored in a model-readable artifact, also redacted)");
        }
    }
    result.data = QJsonObject{{QStringLiteral("path"), relative},
                              {QStringLiteral("content"), content},
                              {QStringLiteral("modelArtifact"), modelArtifact},
                              {QStringLiteral("sha256"), read.sha256},
                              {QStringLiteral("fileIdentityToken"), read.identityToken},
                              {QStringLiteral("size"), read.size},
                              {QStringLiteral("offset"), read.offset},
                              {QStringLiteral("bytesRead"), read.bytesRead},
                              {QStringLiteral("nextOffset"), read.nextOffset < 0
                                                                 ? QJsonValue(QJsonValue::Null)
                                                                 : QJsonValue(read.nextOffset)},
                              {QStringLiteral("truncated"), read.truncated},
                              {QStringLiteral("egress"), pending.egress},
                              {QStringLiteral("autoReadNotice"), autoNotice(egress)}};
    // 读的是工作区副本时把 id 带回去：下一步 `fs.write` 要用同一个 `workspaceId`。
    if (!workspaceId.isEmpty()) {
        result.data.insert(QStringLiteral("workspaceId"), workspaceId);
    }
    return result;
}

AgentToolResult AgentFileToolEngine::handleWrite(const Agent::ToolCall &call,
                                                 const AgentToolContext &context) {
    const QString relative = AgentFileTools::relativeToInstanceRoot(
        context.rootPath, call.arguments.value(QStringLiteral("path")).toString());
    const QString content = call.arguments.value(QStringLiteral("content")).toString();
    const QString expected = call.arguments.value(QStringLiteral("expectedSha256")).toString();
    const QString token = call.arguments.value(QStringLiteral("fileIdentityToken")).toString();
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();

    AgentToolContext writeContext = context;
    if (!workspaceId.isEmpty()) {
        // 与 `fs.read` 共用同一套工作区解析：路径、实例归属、错误码都一致。
        AgentToolResult workspaceError;
        if (!resolveWorkspaceRoot(context, workspaceId, false, &writeContext.rootPath,
                                  &workspaceError)) {
            return workspaceError;
        }
    } else {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        QString problem;
        if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentFileToolEngine", "修复事务进行中，不能直接写入原实例。请带 workspaceId 写入工作区。"),
                               QStringLiteral("invalid_arguments"));
        }
    }
    const AgentWritePlan plan = m_files->prepareWrite(writeContext.rootPath, relative, content,
                                                      expected, token);
    if (!plan.ok) {
        // 工作区副本有自己的 NTFS FileId：拿原实例的 token 来写必然对不上，直接说清怎么拿副本的 token。
        if (!workspaceId.isEmpty() &&
            plan.errorCode == QStringLiteral("integrity_failure")) {
            return errorResult(
                plan.error.kind,
                plan.error.message +
                    QCoreApplication::translate(
                        "AgentFileToolEngine",
                        "该文件是事务工作区中的副本：请先用 fs.read 和同一 workspaceId 重新读取该文件，再用返回的 fileIdentityToken 写入。"),
                plan.errorCode);
        }
        return errorResult(plan.error.kind,
                           pathProblem(plan.error.message, relative, context.instanceName,
                                       plan.errorCode),
                           plan.errorCode);
    }
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::ConfigFile;
    request.relativePath = relative;
    request.content = AgentRedaction::redact(plan.newContent).text;
    request.strictMode = true;
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    AgentApprovalPolicy::Context policy = policyContext(context, egress, true);
    policy.checkPreconditions = false;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policy);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = Pending::Kind::Write;
    pending.call = call;
    pending.context = writeContext;
    pending.egress = egressJson(egress, request.kind);
    // 上面按读取口径评估只为审批判断；写入本身不发出本机（写入结果只回哈希、字节数、备份号，
    // 审批请求只给界面），所以 kind 记 local，审批卡不显示外发行。
    pending.egress.insert(QStringLiteral("kind"), QStringLiteral("local"));
    pending.writePlan = plan;
    pending.content = request.content;
    pending.summary = QCoreApplication::translate("AgentFileToolEngine", "写入 %1（%2 → %3 字节）")
                          .arg(relative)
                          .arg(plan.oldSize)
                          .arg(plan.newContent.toUtf8().size());
    return approvalRequired(pending, pending.summary,
                            AgentRedaction::preview(plan.newContent, 4000),
                            AgentRedaction::redact(plan.diff).text,
                            workspaceId.isEmpty()
                                ? QCoreApplication::translate("AgentFileToolEngine", "写入前会先备份，可在实例设置「备份与操作」页的「从快照恢复…」中还原。")
                                : QCoreApplication::translate("AgentFileToolEngine", "写入修复工作区，不另行备份。"),
                            pending.egress);
}

AgentToolResult AgentFileToolEngine::handleListArchive(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    AgentWinPath::Info info;
    QString relative;
    AgentToolResult resolvedError;
    if (!resolveArchiveFile(context, call, &info, &relative, &resolvedError)) return resolvedError;

    const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(kArchiveListLimitMax),
                             kArchiveListLimitMax);
    const int offset = qMax(0, call.arguments.value(QStringLiteral("offset")).toInt(0));

    QList<ZipUtil::EntryInfo> entries;
    QString zipProblem;
    const ZipUtil::EntryStatus status = ZipUtil::listEntryInfos(
        info.finalPath, &entries, &zipProblem,
        QCoreApplication::translate("AgentFileToolEngine", "读取压缩包条目列表"), kArchiveMaxEntries);
    if (status == ZipUtil::EntryStatus::NotAnArchive) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine", "这不是一个能打开的 zip 归档。"),
            QStringLiteral("unsupported_operation"));
    }
    if (status != ZipUtil::EntryStatus::Ok) {
        return errorResult(Agent::ErrorKind::ToolError,
                           zipProblem.isEmpty()
                               ? QCoreApplication::translate("AgentFileToolEngine", "无法列出压缩包条目。")
                               : zipProblem,
                           QStringLiteral("unknown"));
    }

    const int total = int(entries.size());
    const int end = qMin(total, offset + limit);
    QJsonArray array;
    QStringList names;
    for (int i = offset; i < end; ++i) {
        const ZipUtil::EntryInfo &entry = entries.at(i);
        const QString name = AgentRedaction::redact(entry.name).text;
        array.append(QJsonObject{{QStringLiteral("name"), name},
                                 {QStringLiteral("size"), entry.size},
                                 {QStringLiteral("directory"), entry.directory}});
        names.append(name);
    }
    const bool truncated = end < total;
    const QJsonObject data{
        {QStringLiteral("path"), relative},
        {QStringLiteral("entries"), array},
        {QStringLiteral("totalEntries"), total},
        {QStringLiteral("offset"), offset},
        {QStringLiteral("nextOffset"),
         truncated ? QJsonValue(end) : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("truncated"), truncated}};
    const QString content = names.join(QLatin1Char('\n'));
    const QString summary =
        QCoreApplication::translate("AgentFileToolEngine", "压缩包条目：%1（共 %2 项）")
            .arg(relative)
            .arg(total);
    return deliverArchive(call, context, Pending::Kind::ArchiveList,
                          AgentEgressPolicy::Kind::FileNameList, relative, content, summary,
                          AgentRedaction::preview(content, 4000), data);
}

AgentToolResult AgentFileToolEngine::handleReadArchiveEntry(const Agent::ToolCall &call,
                                                            const AgentToolContext &context) {
    AgentWinPath::Info info;
    QString relative;
    AgentToolResult resolvedError;
    if (!resolveArchiveFile(context, call, &info, &relative, &resolvedError)) return resolvedError;

    const QString entryName = call.arguments.value(QStringLiteral("entry")).toString().trimmed();
    if (!safeArchiveEntryName(entryName)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate(
                "AgentFileToolEngine",
                "entry 只能是归档里的相对条目名（不接受绝对路径、盘符与 ..）；用 fs.listArchive 取条目名。"),
            QStringLiteral("invalid_arguments"));
    }
    const int maxBytes =
        qBound(1, call.arguments.value(QStringLiteral("maxBytes")).toInt(kArchiveEntryReadMaxBytes),
               kArchiveEntryReadMaxBytes);
    const qint64 offset =
        qMax<qint64>(0, call.arguments.value(QStringLiteral("offset")).toVariant().toLongLong());

    const QString what = QCoreApplication::translate("AgentFileToolEngine", "读取压缩包条目");
    QList<ZipUtil::EntryInfo> entries;
    QString zipProblem;
    const ZipUtil::EntryStatus listStatus =
        ZipUtil::listEntryInfos(info.finalPath, &entries, &zipProblem, what, kArchiveMaxEntries);
    if (listStatus == ZipUtil::EntryStatus::NotAnArchive) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine", "这不是一个能打开的 zip 归档。"),
            QStringLiteral("unsupported_operation"));
    }
    if (listStatus != ZipUtil::EntryStatus::Ok) {
        return errorResult(Agent::ErrorKind::ToolError,
                           zipProblem.isEmpty()
                               ? QCoreApplication::translate("AgentFileToolEngine", "无法列出压缩包条目。")
                               : zipProblem,
                           QStringLiteral("unknown"));
    }
    // 与 `ZipUtil::readEntry` 同一套找法：先按原样，再不区分大小写。
    const ZipUtil::EntryInfo *found = nullptr;
    for (const ZipUtil::EntryInfo &item : entries) {
        if (item.name == entryName) {
            found = &item;
            break;
        }
    }
    if (found == nullptr) {
        for (const ZipUtil::EntryInfo &item : entries) {
            if (item.name.compare(entryName, Qt::CaseInsensitive) == 0) {
                found = &item;
                break;
            }
        }
    }
    if (found == nullptr) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine",
                                        "归档中没有该条目；请用 fs.listArchive 查看可用的条目。"),
            QStringLiteral("not_found"));
    }
    // 归档炸弹：单条目大小与压缩比两头都卡。
    if (found->size > kArchiveEntryMaxBytes) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine",
                                        "条目解压后超过 32 MB 上限，不读取。"),
            QStringLiteral("unsupported_operation"));
    }
    if (found->size > 0 &&
        (found->compressedSize <= 0 || found->size / found->compressedSize > kArchiveMaxRatio)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine",
                                        "条目压缩比超过 200，疑似归档炸弹，不读取。"),
            QStringLiteral("unsupported_operation"));
    }
    const AgentEgressPolicy::Kind kind = AgentEgressPolicy::kindForPath(found->name);
    if (kind == AgentEgressPolicy::Kind::CredentialFile) {
        return errorResult(Agent::ErrorKind::EgressBlocked,
                           QCoreApplication::translate("AgentFileToolEngine", "禁止读取凭据文件。"),
                           QStringLiteral("permission_denied"));
    }

    QByteArray bytes;
    const ZipUtil::EntryStatus readStatus =
        ZipUtil::readEntry(info.finalPath, found->name, &bytes, &zipProblem, what, kArchiveEntryMaxBytes);
    if (readStatus == ZipUtil::EntryStatus::NotFound) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine",
                                        "归档中没有该条目；请用 fs.listArchive 查看可用的条目。"),
            QStringLiteral("not_found"));
    }
    if (readStatus == ZipUtil::EntryStatus::NotAnArchive) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentFileToolEngine", "这不是一个能打开的 zip 归档。"),
            QStringLiteral("unsupported_operation"));
    }
    if (readStatus != ZipUtil::EntryStatus::Ok) {
        return errorResult(Agent::ErrorKind::ToolError,
                           zipProblem.isEmpty()
                               ? QCoreApplication::translate("AgentFileToolEngine", "无法读取该条目。")
                               : zipProblem,
                           QStringLiteral("unknown"));
    }

    const qint64 start = qMin<qint64>(offset, bytes.size());
    const QByteArray slice = bytes.mid(start, maxBytes);
    const bool truncated = start + slice.size() < bytes.size();
    if (AgentWinPath::looksBinary(slice)) {
        return errorResult(
            Agent::ErrorKind::EgressBlocked,
            QCoreApplication::translate("AgentFileToolEngine",
                                        "条目是二进制内容，只能列出条目名与大小，不发送内容。"),
            QStringLiteral("unsupported_operation"));
    }
    QString content = AgentRedaction::redact(QString::fromUtf8(slice)).text;
    QString modelArtifact;
    if (content.toUtf8().size() > kArchiveInlineBytes && m_artifacts != nullptr) {
        QString artifactProblem;
        if (m_artifacts->putModelReadable(context.sessionId, content, &modelArtifact,
                                          &artifactProblem)) {
            content = content.left(kArchiveInlineBytes) + QChar(10) +
                      QStringLiteral("…(content from this read is stored in a model-readable artifact, also redacted)");
        }
    }

    const QJsonObject data{
        {QStringLiteral("path"), relative},
        {QStringLiteral("entry"), found->name},
        {QStringLiteral("content"), content},
        {QStringLiteral("modelArtifact"), modelArtifact},
        {QStringLiteral("size"), found->size},
        {QStringLiteral("offset"), start},
        {QStringLiteral("bytesRead"), qint64(slice.size())},
        {QStringLiteral("nextOffset"),
         truncated ? QJsonValue(start + slice.size()) : QJsonValue(QJsonValue::Null)},
        {QStringLiteral("truncated"), truncated}};
    const QString summary =
        (truncated ? QCoreApplication::translate("AgentFileToolEngine", "读取归档条目：%1 › %2（%3 字节，已截断）")
                   : QCoreApplication::translate("AgentFileToolEngine", "读取归档条目：%1 › %2（%3 字节）"))
            .arg(relative, found->name)
            .arg(slice.size());
    return deliverArchive(call, context, Pending::Kind::ArchiveEntry, kind, relative, content,
                          summary, AgentRedaction::preview(content, 4000), data);
}

AgentToolResult AgentFileToolEngine::deliverArchive(const Agent::ToolCall &call,
                                                    const AgentToolContext &context,
                                                    Pending::Kind kind,
                                                    AgentEgressPolicy::Kind egressKind,
                                                    const QString &relative, const QString &content,
                                                    const QString &summary, const QString &preview,
                                                    const QJsonObject &data) {
    AgentEgressPolicy::Request request;
    request.kind = egressKind;
    request.relativePath = relative;
    request.content = content;
    request.strictMode = context.strictEgress || m_strictEgress;
    request.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = kind;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, egressKind);
    pending.summary = summary;
    pending.content = content;
    QJsonObject payload = data;
    payload.insert(QStringLiteral("egress"), pending.egress);
    payload.insert(QStringLiteral("autoReadNotice"), autoNotice(egress));
    const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
    if (!workspaceId.isEmpty()) payload.insert(QStringLiteral("workspaceId"), workspaceId);
    pending.archiveData = payload;
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult asked = approvalRequired(
            pending, summary, preview, QString(),
            QCoreApplication::translate("AgentFileToolEngine", "确认后仅发送脱敏片段，不提供本会话的目录放行。"),
            pending.egress);
        annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = payload;
    return result;
}

AgentToolResult AgentFileToolEngine::handleArtifactRead(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    const QString artifactId = call.arguments.value(QStringLiteral("artifactId")).toString();
    const int offset = call.arguments.value(QStringLiteral("offset")).toInt(0);
    const int length = call.arguments.value(QStringLiteral("length")).toInt(65536);
    if (offset < 0 || length <= 0) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "artifact 读取范围无效。"),
                           QStringLiteral("invalid_arguments"));
    }
    QString content;
    QString problem;
    int nextOffset = -1;
    if (m_artifacts == nullptr ||
        !m_artifacts->readModel(context.sessionId, artifactId, offset, length, &content,
                                &problem, &nextOffset)) {
        // 不区分"这个 id 不存在"和"它不是模型可读的存档"：泄漏存在性等于给出探测入口。
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentFileToolEngine", "artifact 不存在或不可读。") : problem,
                           QStringLiteral("not_found"));
    }
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::ArtifactRead;
    request.content = content;
    request.strictMode = context.strictEgress || m_strictEgress;
    request.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    Pending pending;
    pending.kind = Pending::Kind::ArtifactRead;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, request.kind);
    pending.content = egress.redactedContent;
    pending.summary = QCoreApplication::translate("AgentFileToolEngine", "读取 artifact（已重新脱敏）。");
    pending.artifactId = artifactId;
    pending.artifactOffset = offset;
    pending.artifactNextOffset = nextOffset;
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult asked = approvalRequired(
            pending, pending.summary, AgentRedaction::preview(egress.redactedContent, 4000), QString(),
            QCoreApplication::translate("AgentFileToolEngine", "确认后仅发送脱敏片段，不提供本会话的目录放行。"),
            pending.egress);
        annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = pending.summary;
    result.data = QJsonObject{{QStringLiteral("artifactId"), artifactId},
                              {QStringLiteral("content"), egress.redactedContent},
                              {QStringLiteral("offset"), offset},
                              {QStringLiteral("nextOffset"), nextOffset < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(nextOffset)},
                              {QStringLiteral("egress"), pending.egress},
                              {QStringLiteral("autoReadNotice"), autoNotice(egress)}};
    return result;
}

AgentToolResult AgentFileToolEngine::handleArtifactSearch(const Agent::ToolCall &call,
                                                          const AgentToolContext &context) {
    const QString artifactId = call.arguments.value(QStringLiteral("artifactId")).toString();
    const QString query = call.arguments.value(QStringLiteral("query")).toString();
    const int offset = call.arguments.value(QStringLiteral("offset")).toInt(0);
    if (offset < 0) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "artifact 检索偏移无效。"),
                           QStringLiteral("invalid_arguments"));
    }
    const int maxMatches = call.arguments.value(QStringLiteral("maxMatches")).toInt(20);
    const int contextLines = call.arguments.value(QStringLiteral("contextLines")).toInt(2);
    const bool caseSensitive = call.arguments.value(QStringLiteral("caseSensitive")).toBool(false);
    // 单次结果的字符预算：默认 8 KB，放不下的命中段给 nextOffset 续搜或续读。
    const int maxChars = qBound(
        1000, call.arguments.value(QStringLiteral("maxChars")).toInt(
                  AgentArtifactStore::defaultSearchMaxChars()),
        32000);
    QJsonArray matches;
    int totalLines = 0;
    int totalChars = 0;
    bool truncated = false;
    int nextOffset = -1;
    QString problem;
    if (m_artifacts == nullptr ||
        !m_artifacts->searchModel(context.sessionId, artifactId, query, maxMatches, contextLines,
                                  caseSensitive, &matches, &totalLines, &totalChars, &problem,
                                  maxChars, &truncated, &nextOffset, offset)) {
        const QString code =
            (query.trimmed().isEmpty() || offset < 0) ? QStringLiteral("invalid_arguments")
                                                      : QStringLiteral("not_found");
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty()
                               ? QCoreApplication::translate("AgentFileToolEngine", "artifact 不存在或不可读。")
                               : problem,
                           code);
    }
    const QJsonObject payload{{QStringLiteral("artifactId"), artifactId},
                              {QStringLiteral("query"), query},
                              {QStringLiteral("offset"), offset},
                              {QStringLiteral("matchCount"), matches.size()},
                              {QStringLiteral("totalLines"), totalLines},
                              {QStringLiteral("totalChars"), totalChars},
                              {QStringLiteral("maxChars"), maxChars},
                              {QStringLiteral("truncated"), truncated},
                              {QStringLiteral("nextOffset"),
                               nextOffset < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(nextOffset)},
                              {QStringLiteral("matches"), matches}};
    const QString serialized = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::ArtifactRead;
    request.content = serialized;
    request.strictMode = context.strictEgress || m_strictEgress;
    request.autoApproveReads = autoApproveReads(context);
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, egress, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason, QStringLiteral("permission_denied"));
    }
    QJsonObject searchData = payload;
    searchData.insert(QStringLiteral("egress"), egressJson(egress, request.kind));
    searchData.insert(QStringLiteral("autoReadNotice"), autoNotice(egress));
    Pending pending;
    pending.kind = Pending::Kind::ArtifactSearch;
    pending.call = call;
    pending.context = context;
    pending.egress = egressJson(egress, request.kind);
    pending.summary = QCoreApplication::translate("AgentFileToolEngine", "检索 artifact：命中 %1 条（已脱敏）。")
                          .arg(matches.size());
    pending.artifactId = artifactId;
    pending.searchData = searchData;
    if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
        AgentToolResult asked = approvalRequired(
            pending, pending.summary, AgentRedaction::preview(egress.redactedContent, 4000), QString(),
            QCoreApplication::translate("AgentFileToolEngine", "确认后仅发送脱敏片段，不提供本会话的目录放行。"),
            pending.egress);
        annotateApprovalReason(verdict, &asked);
        return asked;
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = pending.summary;
    result.data = searchData;
    return result;
}

AgentToolResult AgentFileToolEngine::approvalRequired(const Pending &pending,
                                                      const QString &summary,
                                                      const QString &preview,
                                                      const QString &diff,
                                                      const QString &backupHint,
                                                      const QJsonObject &egress) {
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const AgentToolSpec spec = AgentToolRegistry::find(pending.call.name);
    const QString path = pending.call.arguments.value(QStringLiteral("path")).toString();
    const QString target = path.isEmpty() ? pending.artifactId : path;
    QJsonObject request = AgentApprovalPolicy::request(
        pending.call.name, spec.displayName, target, summary, preview, diff, backupHint, egress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentFileToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentFileToolEngine", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QCoreApplication::translate("AgentFileToolEngine", "用户已拒绝本次操作，未写入任何内容。");
        result.error.kind = Agent::ErrorKind::ApprovalDenied;
        result.error.message = result.summary;
        result.data = QJsonObject{{QStringLiteral("denied"), true},
                                  {QStringLiteral("errorCode"), QStringLiteral("permission_denied")}};
        return result;
    }
    switch (pending.kind) {
    case Pending::Kind::DirectoryMetadata: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.directory.summary;
        result.data = QJsonObject{{QStringLiteral("entries"), pending.directory.entryCount},
                                  {QStringLiteral("files"), pending.directory.fileCount},
                                  {QStringLiteral("directories"), pending.directory.directoryCount},
                                  {QStringLiteral("bytes"), pending.directory.totalSize},
                                  {QStringLiteral("truncated"), pending.directory.truncated},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::FileNames: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = QJsonObject{{QStringLiteral("names"), pending.content},
                                  {QStringLiteral("truncated"), pending.namesTruncated},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::Read: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        QString content = pending.content;
        QString modelArtifact;
        if (content.toUtf8().size() > 16 * 1024) {
            QString artifactProblem;
            if (m_artifacts != nullptr &&
                m_artifacts->putModelReadable(pending.context.sessionId, content, &modelArtifact,
                                              &artifactProblem)) {
                content = content.left(16 * 1024) + QChar(10) +
                          QStringLiteral("…(content from this read is stored in a model-readable artifact, also redacted)");
            }
        }
        result.data = QJsonObject{{QStringLiteral("content"), content},
                                  {QStringLiteral("modelArtifact"), modelArtifact},
                                  {QStringLiteral("sha256"), pending.read.sha256},
                                  {QStringLiteral("fileIdentityToken"), pending.read.identityToken},
                                  {QStringLiteral("size"), pending.read.size},
                                  {QStringLiteral("offset"), pending.read.offset},
                                  {QStringLiteral("bytesRead"), pending.read.bytesRead},
                                  {QStringLiteral("nextOffset"), pending.read.nextOffset < 0
                                                                     ? QJsonValue(QJsonValue::Null)
                                                                     : QJsonValue(pending.read.nextOffset)},
                                  {QStringLiteral("truncated"), pending.read.truncated},
                                  {QStringLiteral("egress"), pending.egress}};
        // 审批放行的读也要带 `workspaceId`：下一步 `fs.write` 靠它写回同一份副本。
        const QString workspaceId =
            pending.call.arguments.value(QStringLiteral("workspaceId")).toString();
        if (!workspaceId.isEmpty()) {
            result.data.insert(QStringLiteral("workspaceId"), workspaceId);
        }
        return result;
    }
    case Pending::Kind::Write: {
        // 写进事务工作区不备份：那是一份副本，备份记原实例 id 会让「恢复」写回原实例。
        const bool workspace =
            !pending.call.arguments.value(QStringLiteral("workspaceId")).toString().isEmpty();
        m_committing = true;
        const AgentWriteResult write = m_files->commitWrite(
            pending.context.rootPath, pending.writePlan, pending.context.sessionId,
            pending.context.instanceId, pending.context.sessionTitle, !workspace);
        m_committing = false;
        if (!write.ok) return errorResult(write.error.kind, write.error.message, write.errorCode);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary =
            write.unchanged
                ? QCoreApplication::translate("AgentFileToolEngine", "文件内容未变化，未写入。")
            : workspace
                ? QCoreApplication::translate("AgentFileToolEngine", "已写入工作区：%1 → %2 字节，已校验。")
                      .arg(write.bytesBefore)
                      .arg(write.bytesAfter)
            : write.backupId.isEmpty()
                ? QCoreApplication::translate("AgentFileToolEngine", "写入成功：%1 → %2 字节，已校验。")
                      .arg(write.bytesBefore)
                      .arg(write.bytesAfter)
                : QCoreApplication::translate("AgentFileToolEngine", "写入成功：%1 → %2 字节，已备份并校验。")
                      .arg(write.bytesBefore)
                      .arg(write.bytesAfter);
        result.data = QJsonObject{{QStringLiteral("sha256"), write.sha256},
                                  {QStringLiteral("fileIdentityToken"), write.identityToken},
                                  {QStringLiteral("bytesBefore"), write.bytesBefore},
                                  {QStringLiteral("bytesAfter"), write.bytesAfter},
                                  {QStringLiteral("backupId"), write.backupId},
                                  {QStringLiteral("backupDir"), write.backupDir},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::ArtifactRead: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = QJsonObject{{QStringLiteral("artifactId"), pending.artifactId},
                                  {QStringLiteral("content"), pending.content},
                                  {QStringLiteral("offset"), pending.artifactOffset},
                                  {QStringLiteral("nextOffset"), pending.artifactNextOffset < 0
                                                                     ? QJsonValue(QJsonValue::Null)
                                                                     : QJsonValue(pending.artifactNextOffset)},
                                  {QStringLiteral("egress"), pending.egress}};
        return result;
    }
    case Pending::Kind::ArtifactSearch: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = pending.searchData;
        return result;
    }
    case Pending::Kind::ArchiveList:
    case Pending::Kind::ArchiveEntry: {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.summary;
        result.data = pending.archiveData;
        return result;
    }
    }
    return errorResult(Agent::ErrorKind::Internal,
                       QCoreApplication::translate("AgentFileToolEngine", "未知审批类型。"),
                       QStringLiteral("unsupported_operation"));
}

void AgentFileToolEngine::cancelPending() { m_pending.clear(); }

bool AgentFileToolEngine::handles(const QString &internalName) const {
    for (const AgentToolSpec &item : AgentToolRegistry::fileBuiltins()) {
        if (item.name == internalName) return true;
    }
    return false;
}
