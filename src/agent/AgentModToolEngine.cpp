/**
 * @file AgentModToolEngine.cpp
 * @brief S5.4 模组工具的规格、审批、`invoke()` 分发与交付（见 .hpp）。
 *
 * 另外四份实现按职责分文件：扫描与兼容分析在 `AgentModToolEngineScan.cpp`，
 * 安装与核心修复在 `AgentModToolEngineInstall.cpp`，二分在 `AgentModToolEngineBisect.cpp`，
 * 版本列表与兼容集求解在 `AgentModToolEngineVersion.cpp`；几份共用的小工具在
 * `AgentModToolEngineInternals.hpp`。
 */

#include "AgentModToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentModToolEngineInternals.hpp"
#include "AgentRepairTransaction.hpp"

#include "../operations/ModDeclarations.hpp"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QUuid>

using namespace AgentModToolEngineInternals;

namespace {

QJsonObject stringField(const QString &type, int maxLength) {
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

QJsonObject boolField() {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

QString platformApprovalKey(const AgentToolContext &context) {
    return context.sessionId + QLatin1Char('\n') + context.instanceId;
}

AgentToolSpec spec(const QString &name, const QString &displayName, const QString &description,
                   AgentRisk risk, const QJsonObject &schema) {
    return AgentToolSpec{name, displayName, description, risk, schema};
}

}  // namespace

QList<AgentToolSpec> AgentModToolEngine::specs() {
    QList<AgentToolSpec> list;
    list.append(spec(
        QStringLiteral("mods.analyzeCompatibility"), QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"),
        QStringLiteral("读每个模组 JAR 的本地声明（加载器/游戏版本/Java/前置），对照实例判断"  // i18n-ignore
                       "加载器不匹配、版本不兼容、缺前置、重复、文件损坏；offline=false 时"  // i18n-ignore
                       "经确认后把 SHA-1 发给 Modrinth 补平台结论。"  // i18n-ignore
                       "issues 只返回前 20 条，其余用 mods.listIssues 按 nextOffset 取。"  // i18n-ignore
                       "文件清单用 artifact.read 读取 filesArtifactId。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("offline"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.verifyFiles"), QCoreApplication::translate("AgentModToolEngine", "校验模组文件"),
        QStringLiteral("逐个检查 mods/ 下的 JAR：zip 结构、大小、SHA-1；platform=true 时经确认"  // i18n-ignore
                       "后按哈希在 Modrinth 找回候选版本。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("platform"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.dependencyGraph"),
        QCoreApplication::translate("AgentModToolEngine", "模组依赖图"),
        QStringLiteral("按需取依赖图：节点是哪个文件提供哪些 id（自己的 id + provides + 嵌套 JAR），"  // i18n-ignore
                       "边带语义（depends / breaks / provides / nested）、声明原文的版本区间与本地判定"  // i18n-ignore
                       "（yes / no / unknown）。可传 modIds + depth 只取子图。"  // i18n-ignore
                       "graphRef 绑清单指纹：模组变了旧图就作废。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({}, {{QStringLiteral("modIds"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                       {QStringLiteral("maxItems"), 20}}},
                          {QStringLiteral("depth"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                       {QStringLiteral("minimum"), 1},
                                       {QStringLiteral("maximum"), 6}}},
                          {QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)}})));
    list.append(spec(
        QStringLiteral("mods.listIssues"),
        QCoreApplication::translate("AgentModToolEngine", "模组兼容性问题"),
        QStringLiteral("按 graphRef 分页取 mods.analyzeCompatibility 的问题列表"  // i18n-ignore
                       "（已按严重度排序并去重）。offset 默认 0，翻页取上一页的 nextOffset；"  // i18n-ignore
                       "nextOffset 为 null 表示没有下一页。graphRef 绑清单指纹："  // i18n-ignore
                       "模组变了需重新分析。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("graphRef")},
                     {{QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), kIssuePageLimitMax}}}})));
    list.append(spec(
        QStringLiteral("mods.listVersions"),
        QCoreApplication::translate("AgentModToolEngine", "查询模组版本"),
        QStringLiteral("列出这个项目在当前 Minecraft 版本与加载器下的可用版本（新到旧，最多 100 条）："  // i18n-ignore
                       "versionId / 版本号 / 支持的游戏版本与加载器 / 文件（主文件、sha1、大小）/"  // i18n-ignore
                       "依赖（required / optional / incompatible / embedded）。**不返回下载地址**，"  // i18n-ignore
                       "地址由 mods.installFix 本地解析。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("projectId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 100}}},
                      {QStringLiteral("versionType"),
                       enumField({QStringLiteral("release"), QStringLiteral("beta"),
                                  QStringLiteral("alpha")})},
                      {QStringLiteral("cursor"), stringField(QStringLiteral("string"), 40)}})));
    list.append(spec(
        QStringLiteral("mods.resolveProject"),
        QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
        QStringLiteral("把本地模组文件解析成平台项目号：按 mod id 或文件名找到 mods/ 下的 jar，"  // i18n-ignore
                       "算 SHA-1，再让 Modrinth 按哈希认领（**不按名字猜**）。"  // i18n-ignore
                       "返回 modId / fileName / sha1 / projectId / versionId；认不出就明确说没认出。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({},
                     {{QStringLiteral("modId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("fileName"), stringField(QStringLiteral("string"), 260)}})));
    list.append(spec(
        QStringLiteral("mods.resolveCompatibleSet"),
        QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
        QStringLiteral("给定要装的模组（projectId + modId），拉每个项目的候选版本，再在本地"  // i18n-ignore
                       "做确定性的约束求解：depends / breaks / 嵌套 provides / 游戏版本 / 加载器。"  // i18n-ignore
                       "目标是少禁用、少改动；无解时回具体没满足的约束（errorCode=no_solution），不猜版本号。"  // i18n-ignore
                       "换不出 mod id 的项目号记进 unknownMapping，按不认识处理，不当缺前置。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("targets")},
                     {{QStringLiteral("targets"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("minItems"), 1},
                                   {QStringLiteral("maxItems"), 4},
                                   {QStringLiteral("items"),
                                    QJsonObject{
                                        {QStringLiteral("type"), QStringLiteral("object")},
                                        {QStringLiteral("required"),
                                         QJsonArray{QStringLiteral("projectId")}},
                                        {QStringLiteral("properties"),
                                         QJsonObject{
                                             {QStringLiteral("projectId"),
                                              stringField(QStringLiteral("string"), 64)},
                                             {QStringLiteral("modId"),
                                              stringField(QStringLiteral("string"), 80)}}},
                                        {QStringLiteral("additionalProperties"), false}}}}},
                      {QStringLiteral("keep"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 50},
                                   {QStringLiteral("items"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("maxLength"), 80}}}}},
                      {QStringLiteral("allowDisable"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.installFix"), QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
        QStringLiteral("只接受 projectId/versionId/expectedSha1：本地解析下载地址，下载到暂存目录，"  // i18n-ignore
                       "校验大小和 SHA-1 后写进事务工作区（可补齐必需前置）；没有活动事务时拒绝。"  // i18n-ignore
                       "replace 列出装完要删掉的旧文件名，换版本时与安装合成一步。"),  // i18n-ignore
        AgentRisk::Write,
        objectSchema({QStringLiteral("projectId"), QStringLiteral("workspaceId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("versionId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("expectedSha1"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("replace"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 20},
                                   {QStringLiteral("items"),
                                    stringField(QStringLiteral("string"), 260)}}},
                      {QStringLiteral("installDependencies"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.bisect"),
        QCoreApplication::translate("AgentModToolEngine", "依赖感知二分"),
        QStringLiteral("Repeatedly toggle mods and launch the game inside a transaction workspace using delta debugging "
                       "to find which mods crash together; mandatory dependencies stay enabled and the workspace baseline is restored afterwards."),
        AgentRisk::Command,
        objectSchema({QStringLiteral("workspaceId")},
                     {{QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("prioritizedCandidates"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 50}}},
                      {QStringLiteral("maxLaunches"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), AgentModBisect::Bisect::maxLaunchesLimit()}}},
                      {QStringLiteral("repeatPerCandidate"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), AgentModBisect::Bisect::maxRepeatLimit()}}},
                      {QStringLiteral("timeoutSeconds"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), 600}}},
                      {QStringLiteral("respectDependencies"), boolField()}})));
    list.append(spec(
        QStringLiteral("instance.repairCore"), QCoreApplication::translate("AgentModToolEngine", "修复游戏核心文件"),
        QStringLiteral("按实例声明的官方大小与 SHA-1 重下客户端 jar、库和资源索引；"  // i18n-ignore
                       "每次审批，事务活动期间拒绝。"),  // i18n-ignore
        AgentRisk::Destructive, objectSchema({}, {})));
    return list;
}
AgentModToolEngine::AgentModToolEngine(AgentLauncherHost *launcherHost, AgentModHost *modHost,
                                       ContextProvider provider, QObject *dispatcher,
                                       AgentLaunchHost *launchHost)
    : m_launcherHost(launcherHost),
      m_modHost(modHost),
      m_launchHost(launchHost),
      m_provider(std::move(provider)),
      m_dispatcher(dispatcher) {}

QJsonArray AgentModToolEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentModToolEngine::handles(const QString &internalName) const {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return true;
    }
    return false;
}
int AgentModToolEngine::platformHashLimit() { return kMaxPlatformHashes; }

AgentToolResult AgentModToolEngine::errorResult(Agent::ErrorKind kind,
                                                const QString &message) const {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

QJsonObject AgentModToolEngine::externalSendEgress(const QString &reason, int fileCount) const {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("platform-query")},
                       {QStringLiteral("decision"), QStringLiteral("confirm")},
                       {QStringLiteral("reason"), reason},
                       {QStringLiteral("fileCount"), fileCount},
                       {QStringLiteral("redactionHits"), 0}};
}

void AgentModToolEngine::post(const std::function<void()> &work) {
    if (m_dispatcher.isNull()) {
        work();
        return;
    }
    QMetaObject::invokeMethod(m_dispatcher.data(), work, Qt::QueuedConnection);
}

bool AgentModToolEngine::runAlive(const Run &run) const {
    return m_active && run.generation == m_generation;
}

void AgentModToolEngine::cleanupStaging(const QString &stagingDir) {
    if (!stagingDir.isEmpty()) QDir(stagingDir).removeRecursively();
}

QString AgentModToolEngine::workspaceModsDir(const AgentWorkspaceRecord &workspace) const {
    return workspace.rootPath + QStringLiteral("/versions/") + workspace.versionId +
           QStringLiteral("/mods");
}

void AgentModToolEngine::deliver(const Agent::ToolCall &call, const AgentToolResult &result) {
    if (m_sink) m_sink(call, result);
}

void AgentModToolEngine::finishWithData(Run run, const QJsonObject &data,
                                        const QString &summary) {
    if (!runAlive(run)) return;
    m_active = false;
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = data;
    deliver(run.pending.call, result);
}

void AgentModToolEngine::finishWithError(Run run, Agent::ErrorKind kind,
                                         const QString &message) {
    cleanupStaging(run.stagingDir);
    if (!runAlive(run)) return;
    m_active = false;
    deliver(run.pending.call, errorResult(kind, message));
}

AgentToolResult AgentModToolEngine::approvalRequired(const Pending &pending,
                                                     const QString &displayName,
                                                     const QString &summary,
                                                     const QString &preview,
                                                     const QString &backupHint,
                                                     const QJsonObject &egress) {
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    AgentToolSpec toolSpec = AgentToolRegistry::find(pending.call.name);
    QJsonObject request = AgentApprovalPolicy::request(
        pending.call.name, displayName.isEmpty() ? toolSpec.displayName : displayName,
        pending.context.instanceName, summary, preview, QString(), backupHint, egress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    m_pending.insert(approvalId, pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentModToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (!handles(internal)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "未知工具。"));
    }
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    if (m_launcherHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "启动器工具宿主未接入。"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem);
    }
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "会话还没有锁定实例。"));
    }

    if (m_cacheSession != context.sessionId) {
        m_cacheSession = context.sessionId;
        m_versions.clear();
        m_graphCacheKey.clear();
        m_issuesRef.clear();
    }
    Pending pending;
    pending.call = call;
    pending.context = context;
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;

    if (internal == QStringLiteral("mods.dependencyGraph")) {
        return handleDependencyGraph(call, context);
    }

    if (internal == QStringLiteral("mods.listIssues")) {
        return handleListIssues(call, context);
    }

    if (internal == QStringLiteral("mods.listVersions")) {
        // 只读的版本列表：给模型挑 versionId 用，**不返回下载地址**（地址只在
        // mods.installFix 里本地解析）。这一步走网络，属"按内容判定"的元数据读取。
        const QString projectId =
            call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
        if (projectId.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "需要 projectId（先用 mods.verifyFiles "
                                                           "或平台记录拿到）。"));
        }
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            AgentToolResult notWired =
                errorResult(Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"));
            notWired.data.insert(QStringLiteral("errorCode"),
                                 QStringLiteral("missing_required_context"));
            return notWired;
        }
        const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(20), 100);
        const QJsonObject egress =
            QJsonObject{{QStringLiteral("decision"), QStringLiteral("confirm")},
                        {QStringLiteral("kind"), QStringLiteral("platform-query")},
                        {QStringLiteral("reason"),
                         QCoreApplication::translate(
                             "AgentModToolEngine",
                             "向 Modrinth 查这个项目的版本列表（只发项目号与版本筛选条件，不发文件名与哈希）")},
                        {QStringLiteral("redactionHits"), 0}};
        pending.job = Job::VersionList;
        pending.projectId = projectId;
        pending.limit = limit;
        pending.versionType =
            call.arguments.value(QStringLiteral("versionType")).toString().trimmed();
        pending.cursor = call.arguments.value(QStringLiteral("cursor")).toString().trimmed();
        pending.egress = egress;
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "列出项目 %1 的可用版本（最多 %2 条）")
                .arg(projectId)
                .arg(limit);
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        AgentDiagnosticProjection::InstanceFacts facts;
        QString factsProblem;
        if (m_launcherHost->instanceFacts(context.instanceId, &facts, &factsProblem) &&
            !facts.minecraftVersion.isEmpty() && !facts.versionConflicted()) {
            pending.versionCacheKey = QString::fromUtf8(QJsonDocument(QJsonArray{
                context.instanceId, projectId, facts.minecraftVersion, facts.loaderName}).toJson(
                    QJsonDocument::Compact));
            if (const auto *versions = m_versions.object(pending.versionCacheKey)) {
                return versionPage(pending, *versions);
            }
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startVersionList(pending);
        }
        return approvalRequired(pending, QCoreApplication::translate("AgentModToolEngine", "查询模组版本"),
                                summary, summary, QString(), egress);
    }

    if (internal == QStringLiteral("mods.resolveProject")) {
        // 按本地文件认项目号：先把 mods/ 扫一遍拿到 mod id 与 SHA-1，再让平台按哈希认领。
        // **绝不按模组名字猜** —— 同名不同项目是这一类误配最常见的来源。
        const QString wantModId =
            call.arguments.value(QStringLiteral("modId")).toString().trimmed();
        const QString wantFileName =
            call.arguments.value(QStringLiteral("fileName")).toString().trimmed();
        if (wantModId.isEmpty() && wantFileName.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "给 modId 或 fileName 之一。"));
        }
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        // 本地先认：按 mod id 或文件名找到那一个 jar 并算 SHA-1。
        // **放在弹审批之前**：找不到的文件不该先让用户确认一次再报错。
        const LocalScan scan =
            scanMods(pending.modsDir, pending.mods, pending.target, 5000, false);
        const AgentModCompat::InstalledFile *match = nullptr;
        bool disabledOnly = false;
        for (const AgentModCompat::InstalledFile &file : scan.files) {
            if (!wantFileName.isEmpty()) {
                if (file.fileName.compare(wantFileName, Qt::CaseInsensitive) == 0) {
                    match = &file;
                    break;
                }
                continue;
            }
            if (file.declaration.modId.compare(wantModId, Qt::CaseInsensitive) != 0) continue;
            // 按 mod id 认时跳过已禁用的文件：它不加载，拿它的哈希去认项目号会让模型
            // 以为那个版本“装着”。点名 fileName 时不跳 —— 模型指名要这个文件。
            if (!file.enabled) {
                disabledOnly = true;
                continue;
            }
            match = &file;
            break;
        }
        if (match == nullptr) {
            AgentToolResult missing;
            missing.status = AgentToolResult::Status::Error;
            missing.summary = QCoreApplication::translate(
                                  "AgentModToolEngine",
                                  "mods/ 里找不到%1；先用 mods.list 拿到真实文件名，再按文件名解析。")
                                  .arg(wantFileName.isEmpty()
                                           ? QCoreApplication::translate(
                                                 "AgentModToolEngine", "该 mod id 对应的文件")
                                           : wantFileName);
            missing.error.kind = Agent::ErrorKind::ToolError;
            missing.error.message = missing.summary;
            missing.data = QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("not_found")},
                                       {QStringLiteral("modId"), wantModId},
                                       {QStringLiteral("fileName"), wantFileName}};
            if (disabledOnly) {
                missing.summary = QCoreApplication::translate(
                                      "AgentModToolEngine",
                                      "mods/ 里只有已禁用的 %1；禁用文件不参与哈希认领，"
                                      "先启用或按文件名解析。")
                                      .arg(wantModId);
                missing.error.message = missing.summary;
                missing.data.insert(QStringLiteral("disabledOnly"), true);
            }
            return missing;
        }
        if (match->sha1.trimmed().isEmpty()) {
            AgentToolResult noHash;
            noHash.status = AgentToolResult::Status::Error;
            noHash.summary = QCoreApplication::translate(
                "AgentModToolEngine", "算不出这个文件的 SHA-1，无法按哈希认领项目号。");
            noHash.error.kind = Agent::ErrorKind::ToolError;
            noHash.error.message = noHash.summary;
            noHash.data = QJsonObject{{QStringLiteral("errorCode"),
                                       QStringLiteral("integrity_failure")},
                                      {QStringLiteral("fileName"), match->fileName}};
            return noHash;
        }
        pending.job = Job::ResolveProject;
        pending.wantModId = match->declaration.modId.isEmpty() ? wantModId
                                                              : match->declaration.modId;
        pending.wantFileName = match->fileName;
        pending.resolvedSha1 = match->sha1.trimmed().toLower();
        pending.resolvedEnabled = match->enabled;
        if (m_modHost == nullptr) return startResolveProject(pending);
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 发送 1 个模组文件的 SHA-1，用于识别所属项目。");
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startResolveProject(pending);
        }
        return approvalRequired(pending,
                                QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
                                QCoreApplication::translate("AgentModToolEngine",
                                                            "识别模组所属项目（%1）")
                                    .arg(wantFileName.isEmpty() ? wantModId : wantFileName),
                                QString(), QString(), externalSendEgress(reason, 1));
    }

    if (internal == QStringLiteral("mods.resolveCompatibleSet")) {
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            AgentToolResult notWired =
                errorResult(Agent::ErrorKind::ToolError,
                            QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"));
            notWired.data.insert(QStringLiteral("errorCode"),
                                 QStringLiteral("missing_required_context"));
            return notWired;
        }
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        if (facts.minecraftVersion.isEmpty() || facts.versionConflicted()) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate(
                    "AgentModToolEngine",
                    "实例的 Minecraft 版本不可用（缺失或来源冲突），不能求解兼容版本集。"));
        }
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("targets")).toArray()) {
            const QJsonObject object = value.toObject();
            const QString projectId = object.value(QStringLiteral("projectId")).toString().trimmed();
            if (projectId.isEmpty()) continue;
            pending.targets.append(
                {projectId, object.value(QStringLiteral("modId")).toString().trimmed()});
        }
        if (pending.targets.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "targets 里至少要有一个 projectId。"));
        }
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("keep")).toArray()) {
            const QString id = value.toString().trimmed();
            if (!id.isEmpty()) pending.keep.append(id);
        }
        pending.allowDisable = call.arguments.value(QStringLiteral("allowDisable")).toBool(true);
        pending.job = Job::ResolveSet;
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 查询 %1 个项目的可用版本，不发送文件名。")
                                   .arg(pending.targets.size());
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startResolveSet(pending);
        }
        return approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
            QCoreApplication::translate("AgentModToolEngine", "拉取 %1 个项目的候选版本并在本地求解")
                .arg(pending.targets.size()),
            QCoreApplication::translate(
                "AgentModToolEngine",
                "仅在本机计算兼容的版本组合，不安装、不修改文件。安装前会再次请你确认。"),
            QString(), externalSendEgress(reason, 1));
    }

    if (internal == QStringLiteral("mods.analyzeCompatibility") ||
        internal == QStringLiteral("mods.verifyFiles")) {
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QList<AgentHostModEntry> entries;
        if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem);
        }
        QString modsDir;
        QString modsProblem;
        m_launcherHost->modsDirectory(context.instanceId, &modsDir, &modsProblem);
        // 分析开始时的顶层清单指纹：`mods.listIssues` 翻页前现算一遍比对，模组变了就报过期。
        pending.listingHash = listingFingerprint(entries);
        for (const AgentHostModEntry &entry : entries) {
            if (pending.mods.size() >= kMaxModFiles) {
                pending.modsTruncated = true;
                break;
            }
            AgentHostModFile file;
            file.fileName = entry.fileName;
            file.enabled = entry.enabled;
            file.bytes = entry.bytes;
            file.path = entry.path;
            if (file.path.isEmpty() && !modsDir.isEmpty()) {
                file.path = modsDir + QLatin1Char('/') + entry.fileName;
            }
            pending.mods.append(file);
        }
        pending.modsDir = modsDir;
        pending.target.gameVersion = facts.minecraftVersion;
        pending.target.loader = ModDeclarations::loaderKey(
            ModDeclarations::loaderFromKey(facts.loaderName));
        pending.target.loaderVersion = facts.loaderVersion;
        pending.target.javaMajor = facts.usedJavaMajor;
        pending.job = internal == QStringLiteral("mods.analyzeCompatibility") ? Job::Analyze
                                                                            : Job::Verify;
        const bool wantsPlatform = internal == QStringLiteral("mods.analyzeCompatibility")
                                       ? !call.arguments.value(QStringLiteral("offline")).toBool(false)
                                       : call.arguments.value(QStringLiteral("platform")).toBool(false);
        pending.platform = wantsPlatform && m_modHost != nullptr;
        policyContext.modHostAvailable = m_modHost != nullptr;
        policyContext.modPlatformSessionApproved =
            m_platformApproved.contains(platformApprovalKey(context));
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
            const QString reason =
                QCoreApplication::translate("AgentModToolEngine", "把 %1 个模组文件的 SHA-1 发给 Modrinth，不发文件名").arg(pending.mods.size());
            const QString summary =
                QCoreApplication::translate("AgentModToolEngine", "分析模组兼容性：%1 个文件（%2 %3）")
                    .arg(pending.mods.size())
                    .arg(facts.minecraftVersion.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "版本未知") : facts.minecraftVersion,
                         facts.loaderName.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "原版") : facts.loaderName);
            const QString preview =
                QCoreApplication::translate("AgentModToolEngine", "本地先读每个 JAR 的声明（不联网）；平台查询只发 SHA-1，不发文件名，"
                      "结果按哈希缓存。加 offline=true / platform=false 可只做本地分析。"
                      "确认后，本会话内的平台查询不再询问。");  // i18n-ignore
            return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"),
                           summary, preview,
                                    QCoreApplication::translate("AgentModToolEngine", "平台查询只发 SHA-1；本地分析不写盘。"),
                                    externalSendEgress(reason, pending.mods.size()));
        }
        return startAnalyzeOrVerify(pending);
    }

    if (internal == QStringLiteral("mods.bisect")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "没有这个工作区。") : problem);  // i18n-ignore
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"));  // i18n-ignore
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝执行。"));  // i18n-ignore
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "二分只从事务工作区：先 repair.begin，再带 workspaceId 调这里。"));  // i18n-ignore
        }
        if (m_launchHost == nullptr) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "测试启动宿主未接入。"));  // i18n-ignore
        }
        pending.job = Job::Bisect;
        pending.workspace = workspace;
        pending.transactionId = record.id;
        pending.respectDependencies = call.arguments.value(QStringLiteral("respectDependencies")).toBool(true);
        pending.maxLaunches = call.arguments.value(QStringLiteral("maxLaunches")).toInt(8);
        pending.maxLaunches = qBound(1, pending.maxLaunches, AgentModBisect::Bisect::maxLaunchesLimit());
        pending.repeatPerCandidate =
            call.arguments.value(QStringLiteral("repeatPerCandidate")).toInt(2);
        pending.repeatPerCandidate =
            qBound(1, pending.repeatPerCandidate, AgentModBisect::Bisect::maxRepeatLimit());
        pending.timeoutSeconds = call.arguments.value(QStringLiteral("timeoutSeconds")).toInt(120);
        pending.timeoutSeconds = qBound(10, pending.timeoutSeconds, 600);
        for (const QJsonValue &value :
             call.arguments.value(QStringLiteral("prioritizedCandidates")).toArray()) {
            if (!value.isString()) continue;
            const QString token = value.toString().trimmed();
            if (token.isEmpty() || token.size() > 200) continue;
            if (pending.prioritizedCandidates.size() >= 50) break;
            pending.prioritizedCandidates.append(token);
        }
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine",
                                        "在事务工作区 %1 里二分：最多 %2 次启动、每次最多 %3 秒。")  // i18n-ignore
                .arg(workspaceId)
                .arg(pending.maxLaunches)
                .arg(pending.timeoutSeconds);
        const QString preview =
            QCoreApplication::translate("AgentModToolEngine",
                                        "反复启用/停用工作区 mods/ 并启动游戏，每轮把 config/ 与 options.txt "  // i18n-ignore
                                        "重置到二分开始时的快照；不写原实例、不下载、不改世界。结束后把 "  // i18n-ignore
                                        "mods/、config/、options.txt 恢复成二分前的样子。");  // i18n-ignore
        policyContext.checkPreconditions = false;
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        return approvalRequired(pending,
                                QCoreApplication::translate("AgentModToolEngine", "依赖感知二分"),
                                summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只启动隔离工作区里的游戏；进程用 Job Object 清理。"),  // i18n-ignore
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "只在本机工作区启动")},  // i18n-ignore
                                            {QStringLiteral("redactionHits"), 0}});
    }

    if (internal == QStringLiteral("mods.installFix")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "没有这个工作区。") : problem);
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"));
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝写入。"));
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "模组修复只写事务工作区：先 repair.begin，再带 workspaceId 调这里。"));
        }
        pending.job = Job::Install;
        pending.workspace = workspace;
        pending.transactionId = record.id;
        pending.projectId = call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
        pending.versionId = call.arguments.value(QStringLiteral("versionId")).toString().trimmed();
        pending.expectedSha1 =
            call.arguments.value(QStringLiteral("expectedSha1")).toString().trimmed().toLower();
        pending.installDependencies =
            call.arguments.value(QStringLiteral("installDependencies")).toBool(true);
        // `replace` 现在就校：名字要安全、后缀要对、不能与本次要装的文件名撞上。
        // 放在弹审批之前 —— 写错的清单不该先让用户确认一次再报错。
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("replace")).toArray()) {
            const QString name = value.toString().trimmed();
            if (name.isEmpty()) continue;
            if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')) ||
                name.contains(QLatin1Char(':')) ||
                (!name.endsWith(QStringLiteral(".jar")) &&
                 !name.endsWith(QStringLiteral(".jar.disabled")))) {
                AgentToolResult bad = errorResult(
                    Agent::ErrorKind::ToolError,
                    QCoreApplication::translate("AgentModToolEngine",
                                                "replace 只能列 mods/ 下的 .jar / .jar.disabled 文件名（%1）。")
                        .arg(name));
                bad.data.insert(QStringLiteral("errorCode"), QStringLiteral("invalid_arguments"));
                return bad;
            }
            pending.replaceFiles.append(name);
        }
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "修复模组：%1%2 → 事务工作区 %3")
                .arg(pending.projectId,
                     pending.versionId.isEmpty() ? QString()
                                                 : QStringLiteral(" @ ") + pending.versionId,
                     workspaceId);
        // 两个分支各是一句完整的话：不在句子里插可选子句，译文也不靠结尾的空格拼接。
        const QString preview =
            pending.installDependencies
                ? QCoreApplication::translate(
                      "AgentModToolEngine",
                      "先把文件下载到暂存目录并校验大小与 SHA-1，全部通过后才复制进工作区 mods/。"
                      "会补齐版本声明的必需前置，任何一步失败都不改工作区，也不碰原实例。")
                : QCoreApplication::translate(
                      "AgentModToolEngine",
                      "先把文件下载到暂存目录并校验大小与 SHA-1，全部通过后才复制进工作区 mods/。"
                      "任何一步失败都不改工作区，也不碰原实例。");
        policyContext.checkPreconditions = false;
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
                           summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只写事务工作区；提交/回滚由 repair.finish 决定。"),
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "下载与写盘都在本机")},
                                            {QStringLiteral("redactionHits"), 0}});
    }

    // instance.repairCore
    return requestRepairCore(call, context);
}

AgentToolResult AgentModToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentModToolEngine", "审批请求已失效。"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied,
            QCoreApplication::translate("AgentModToolEngine", "用户拒绝了这次操作；没有发平台请求，也没有读写任何文件。"));
        result.data = QJsonObject{{QStringLiteral("denied"), true}};
        return result;
    }
    if (pending.job == Job::ReadDeliver) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = pending.readSummary;
        result.data = pending.readData;
        result.data.insert(QStringLiteral("egress"), pending.egress);
        result.data.insert(QStringLiteral("autoReadNotice"), false);
        return result;
    }
    if (pending.job == Job::Analyze || pending.job == Job::Verify) {
        if (pending.platform && !pending.context.strictEgress) {
            m_platformApproved.insert(platformApprovalKey(pending.context));
        }
        return startAnalyzeOrVerify(pending);
    }
    if (pending.job == Job::Bisect) {
        startBisect(pending);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QCoreApplication::translate("AgentModToolEngine", "正在准备二分…");  // i18n-ignore
        return result;
    }
    if (pending.job == Job::VersionList) {
        return startVersionList(pending);
    }
    if (pending.job == Job::ResolveProject) return startResolveProject(pending);
    if (pending.job == Job::ResolveSet) return startResolveSet(pending);
    if (pending.job == Job::Install) {
        startInstall(pending);
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QCoreApplication::translate("AgentModToolEngine", "正在解析下载地址…");
        return result;
    }
    startRepairCore(pending);
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentModToolEngine", "正在修复核心文件…");
    return result;
}

void AgentModToolEngine::cancelPending() {
    m_pending.clear();
    const bool wasActive = m_active;
    const Agent::ToolCall call = m_run.pending.call;
    const bool wasBisect = m_bisect != nullptr;
    m_active = false;
    ++m_generation;
    if (wasBisect) {
        if (m_launchHost != nullptr) m_launchHost->cancelTestLaunch();
        restoreBisectBaseline();
        if (!m_bisectState.stagingDir.isEmpty()) {
            QDir(m_bisectState.stagingDir).removeRecursively();
        }
        m_bisect.reset();
        m_bisectState = BisectState{};
    }
    if (wasActive && m_sink && !call.name.isEmpty()) {
        cleanupStaging(m_run.stagingDir);
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled, QCoreApplication::translate("AgentModToolEngine", "这次模组任务已取消。")));
    }
}
