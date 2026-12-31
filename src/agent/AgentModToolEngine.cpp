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
#include "AgentToolError.hpp"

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

/// `mods.listVersions` 不传 `limit` 时的条数：一页 10 条够挑版本，整页 100 条会白吃上下文。
constexpr int kVersionListDefaultLimit = 10;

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

QJsonObject sourceField() {
    return enumField({QStringLiteral("modrinth"), QStringLiteral("curseforge")});
}

/// 目标加载器（`mods.listVersions` / `mods.resolveCompatibleSet` 的可选 `loader`）：
/// 只收启动器认得的那四个键，缺省才用实例当前值。
QJsonObject loaderField() {
    return enumField({QStringLiteral("fabric"), QStringLiteral("forge"),
                      QStringLiteral("neoforge"), QStringLiteral("quilt")});
}

QString normalizedSource(const QJsonValue &value) {
    const QString source = value.toString().trimmed().toLower();
    return source.isEmpty() ? QStringLiteral("modrinth") : source;
}

bool validSource(const QString &source) {
    return source == QStringLiteral("modrinth") || source == QStringLiteral("curseforge");
}

QString platformApprovalKey(const AgentToolContext &context) {
    return context.sessionId + QLatin1Char('\n') + context.instanceId;
}

AgentToolSpec spec(const QString &name, const QString &displayName, const QString &description,
                   AgentRisk risk, const QJsonObject &schema,
                   const QMap<QString, QString> &argAliases = {}) {
    AgentToolSpec out{name, displayName, description, risk, schema};
    out.argAliases = argAliases;
    return out;
}

/// 工作区登记读不出来（或路径不在登记目录下）时并上出路：先看事务状态，再按需恢复或认领。
AgentToolResult withWorkspaceRecoveryHint(AgentToolResult result) {
    const QJsonObject hint = AgentWorkspaceStore::registrationRecoveryHint();
    for (auto it = hint.begin(); it != hint.end(); ++it) result.data.insert(it.key(), it.value());
    return result;
}

}  // namespace

QList<AgentToolSpec> AgentModToolEngine::specs() {
    QList<AgentToolSpec> list;
    list.append(spec(
        QStringLiteral("mods.analyzeCompatibility"), QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"),
        QStringLiteral("读各模组 JAR 的本地声明，对照实例查加载器不匹配、版本不兼容、缺前置、"  // i18n-ignore
                       "重复、损坏；offline=false 时把 SHA-1 发给 Modrinth 补平台结论。"  // i18n-ignore
                       "issues 只回前 20 条，其余用 mods.listIssues；文件清单用 artifact.read "  // i18n-ignore
                       "读 filesArtifactId（含 environment）。传 workspaceId 可静态复检事务工作区。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("offline"), boolField()},
                          {QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)}})));
    list.append(spec(
        QStringLiteral("mods.verifyFiles"), QCoreApplication::translate("AgentModToolEngine", "校验模组文件"),
        QStringLiteral("逐个检查 mods/ 下的 JAR：zip 结构、大小、SHA-1；platform=true 时经确认"  // i18n-ignore
                       "后按哈希在 Modrinth 找回候选版本。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({}, {{QStringLiteral("platform"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.dependencyGraph"),
        QCoreApplication::translate("AgentModToolEngine", "模组依赖图"),
        QStringLiteral("取依赖图：节点是文件提供的 id（含 provides 与嵌套 JAR），"  // i18n-ignore
                       "边是 depends/breaks/provides/nested，带版本区间与本地判定 yes/no/unknown。"  // i18n-ignore
                       "模组间 depends 的 satisfied 同时判存在、启用与版本区间，source 写声明条目与点名的前置；"  // i18n-ignore
                       "mods.toml 的裸版本号按 Maven「推荐版本」处理，不限制版本。"  // i18n-ignore
                       "传 modIds + depth 只取子图；模组变了 graphRef 作废。"  // i18n-ignore
                       "detail=summary 默认回计数与未满足约束，detail=full 回完整边表。"  // i18n-ignore
                       "传 workspaceId 可分析事务工作区的依赖图。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({}, {{QStringLiteral("modIds"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                       {QStringLiteral("maxItems"), 20}}},
                          {QStringLiteral("depth"),
                           QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                       {QStringLiteral("minimum"), 1},
                                       {QStringLiteral("maximum"), 6}}},
                          {QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)},
                          {QStringLiteral("workspaceId"), stringField(QStringLiteral("string"), 80)},
                          {QStringLiteral("detail"),
                           enumField({QStringLiteral("summary"), QStringLiteral("full")})}})));
    list.append(spec(
        QStringLiteral("mods.listIssues"),
        QCoreApplication::translate("AgentModToolEngine", "模组兼容性问题"),
        QStringLiteral("按 graphRef 分页取 mods.analyzeCompatibility 的问题（按严重度排序、"  // i18n-ignore
                       "已去重）。翻页传上一页的 nextOffset，null 表示没有下一页；"  // i18n-ignore
                       "模组变了要重新分析。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("graphRef")},
                     {{QStringLiteral("graphRef"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), kIssuePageLimitMax}}}}),
        {{QStringLiteral("maxResults"), QStringLiteral("limit")},
         {QStringLiteral("pageSize"), QStringLiteral("limit")}}));
    list.append(spec(
        QStringLiteral("mods.listVersions"),
        QCoreApplication::translate("AgentModToolEngine", "查询模组版本"),
        QStringLiteral("列出项目在指定游戏版本与加载器下的可用版本（新到旧，默认 10 条、最多 100 条）："  // i18n-ignore
                       "每条只回 versionId、版本号、支持版本（前 3 个）、加载器、发布日期与主文件 sha1。"  // i18n-ignore
                       "传 includeDependencies=true 时额外带 fileName 与 requiredDependencies。"  // i18n-ignore
                       "gameVersion / loader 省略时用实例当前值；升级或预检时传目标版本。"  // i18n-ignore
                       "翻页传 offset（或上一页的 nextCursor）；source 选 modrinth 或 curseforge；"  // i18n-ignore
                       "不含下载地址（由 mods.installFix 本地解析）。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("projectId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("source"), sourceField()},
                      {QStringLiteral("gameVersion"), stringField(QStringLiteral("string"), 32)},
                      {QStringLiteral("loader"), loaderField()},
                      {QStringLiteral("includeDependencies"), boolField()},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 100}}},
                      {QStringLiteral("versionType"),
                       enumField({QStringLiteral("release"), QStringLiteral("beta"),
                                  QStringLiteral("alpha")})},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("cursor"), stringField(QStringLiteral("string"), 40)}}),
        {{QStringLiteral("maxResults"), QStringLiteral("limit")},
         {QStringLiteral("pageSize"), QStringLiteral("limit")}}));
    list.append(spec(
        QStringLiteral("mods.resolveProject"),
        QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
        QStringLiteral("按 modId 或 fileName 找到 mods/ 下的 jar，按 SHA-1 在 Modrinth 认领平台项目，"  // i18n-ignore
                       "未命中时自动按 CurseForge 指纹反查，不按名字猜。返回 modId、fileName、sha1、"  // i18n-ignore
                       "projectId、versionId、source；都认不出回 not_found 并提示可用 resources.search。"  // i18n-ignore
                       "只剩禁用文件时回 disabledOnly 与 disabledFiles，传 includeDisabled=true 可认领禁用文件。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({},
                     {{QStringLiteral("modId"), stringField(QStringLiteral("string"), 80)},
                      {QStringLiteral("fileName"), stringField(QStringLiteral("string"), 260)},
                      {QStringLiteral("includeDisabled"), boolField()},
                      {QStringLiteral("source"), sourceField()}})));
    list.append(spec(
        QStringLiteral("mods.projectInfo"),
        QCoreApplication::translate("AgentModToolEngine", "查询项目信息"),
        QStringLiteral("按项目号查平台项目：标题、slug、端归属（clientSide/serverSide）、支持的加载器与游戏版本。"  // i18n-ignore
                       "报告里只出现项目号（如 1vrSzlao）时用它认出那是哪个模组；"  // i18n-ignore
                       "projectIds 一次最多 20 个，source 选 modrinth 或 curseforge。"  // i18n-ignore
                       "传 includeBody=true 可附带脱敏截断后的项目正文（≤1500 字）。"  // i18n-ignore
                       "只发项目号，不读实例盘、不下载。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("projectIds")},
                     {{QStringLiteral("projectIds"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("minItems"), 1},
                                   {QStringLiteral("maxItems"), 20},
                                   {QStringLiteral("items"),
                                    stringField(QStringLiteral("string"), 64)}}},
                      {QStringLiteral("includeBody"), boolField()},
                      {QStringLiteral("source"), sourceField()}})));
    list.append(spec(
        QStringLiteral("mods.resolveCompatibleSet"),
        QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
        QStringLiteral("给定要装的模组（projectId，可带 modId），拉候选版本后在本地按 "  // i18n-ignore
                       "depends/breaks/provides/游戏版本/加载器求解，尽量少禁用、少改动。"  // i18n-ignore
                       "gameVersion / loader 省略时用实例当前值；升级或预检时传目标版本。"  // i18n-ignore
                       "无解回 errorCode=no_solution 并列出未满足的约束；对不上 mod id 的项目"  // i18n-ignore
                       "记进 unknownMapping，不算缺前置。source 可选 modrinth/curseforge，默认 modrinth。"  // i18n-ignore
                       "已装模组之间原本就不满足、且候选补不上的旧声明会把整次求解顶成无解；"  // i18n-ignore
                       "确认与本次目标无关时传 ignoreInstalledViolations=true 放过它们，"  // i18n-ignore
                       "被放过的约束原样列在 ignoredConstraints 里（方案没有修好它们）。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("targets")},
                     {{QStringLiteral("source"), sourceField()},
                      {QStringLiteral("gameVersion"), stringField(QStringLiteral("string"), 32)},
                      {QStringLiteral("loader"), loaderField()},
                      {QStringLiteral("targets"),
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
                                              stringField(QStringLiteral("string"), 80)},
                                             {QStringLiteral("source"), sourceField()}}},
                                        {QStringLiteral("additionalProperties"), false}}}}},
                      {QStringLiteral("keep"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                                   {QStringLiteral("maxItems"), 50},
                                   {QStringLiteral("items"),
                                    QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                                {QStringLiteral("maxLength"), 80}}}}},
                      {QStringLiteral("allowDisable"), boolField()},
                      {QStringLiteral("ignoreInstalledViolations"), boolField()}})));
    list.append(spec(
        QStringLiteral("mods.installFix"), QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
        QStringLiteral("按 projectId（可加 versionId、expectedSha1）下载平台文件，校验大小与 SHA-1 "  // i18n-ignore
                       "后写进事务工作区，可补齐必需前置；不收下载地址，必须有活动事务。"  // i18n-ignore
                       "source 选 modrinth 或 curseforge；同 mod id 旧文件自动替换，同哈希跳过。"  // i18n-ignore
                       "replace 填装完要删的旧文件名，换版本一步完成。"  // i18n-ignore
                       "自动补的前置不覆盖本事务已改过的同 mod id 文件（计划里选定的版本），"  // i18n-ignore
                       "记进 skippedDependencies；版本不够时由验证暴露再显式装。"),  // i18n-ignore
        AgentRisk::Write,
        objectSchema({QStringLiteral("projectId"), QStringLiteral("workspaceId")},
                     {{QStringLiteral("projectId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("versionId"), stringField(QStringLiteral("string"), 64)},
                      {QStringLiteral("expectedSha1"), stringField(QStringLiteral("string"), 40)},
                      {QStringLiteral("source"), sourceField()},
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
        QStringLiteral("按实例声明的官方大小与 SHA-1 重下客户端 jar、库和资源索引，回报 changedFiles 与加载器 "  // i18n-ignore
                       "profile 检查；每次审批，事务活动期间拒绝。"),  // i18n-ignore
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

AgentModToolEngine::~AgentModToolEngine() { m_alive->store(false); }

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
                                                const QString &message,
                                                const QString &errorCode) const {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) {
        result.data.insert(QStringLiteral("errorCode"), errorCode);
        const AgentToolError::Info info =
            AgentToolError::infoFor(AgentToolError::codeFromKey(errorCode));
        result.error.retryable = info.retryable;
        result.data.insert(QStringLiteral("retryable"), info.retryable);
    }
    return result;
}

QJsonObject AgentModToolEngine::externalSendEgress(const QString &reason, int fileCount) const {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("platform-query")},
                       {QStringLiteral("decision"), QStringLiteral("confirm")},
                       {QStringLiteral("reason"), reason},
                       {QStringLiteral("fileCount"), fileCount},
                       {QStringLiteral("redactionHits"), 0}};
}

void AgentModToolEngine::postGuarded(const QPointer<QObject> &dispatcher,
                                     const std::shared_ptr<std::atomic_bool> &alive,
                                     const std::function<void()> &work) {
    // #498：排到主线程的那一段可能在引擎销毁之后才轮到；后台线程不碰 `this`，
    // 只靠值捕获的 dispatcher 与存活令牌投递，跑之前再核一次令牌。
    if (!alive || !alive->load()) return;
    const std::function<void()> guarded = [alive, work] {
        if (!alive->load()) return;
        work();
    };
    if (dispatcher.isNull()) {
        guarded();
        return;
    }
    QMetaObject::invokeMethod(dispatcher.data(), guarded, Qt::QueuedConnection);
}

void AgentModToolEngine::post(const std::function<void()> &work) {
    postGuarded(m_dispatcher, m_alive, work);
}

AgentToolResult AgentModToolEngine::pendingResult(const QString &summary) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = summary.isEmpty()
                         ? QCoreApplication::translate("AgentModToolEngine", "正在处理…")
                         : summary;
    return result;
}

bool AgentModToolEngine::allowsConcurrentRead(const Agent::ToolCall &call) const {
    // 只读联网查询按 call.id 记账，可以同批并发；安装、二分、核心修复共用 `m_active` 那个单槽，
    // 不在这里面。写任务在跑时只读查询照旧被那道闸拒（#499 第 2 项）。
    static const QStringList concurrentTools{
        QStringLiteral("mods.listVersions"),          QStringLiteral("mods.projectInfo"),
        QStringLiteral("mods.resolveProject"),        QStringLiteral("mods.resolveCompatibleSet"),
        QStringLiteral("mods.analyzeCompatibility"),  QStringLiteral("mods.verifyFiles")};
    return concurrentTools.contains(AgentToolRegistry::internalName(call.name));
}

bool AgentModToolEngine::runAlive(const Run &run) const {
    if (run.concurrent) {
        const auto it = m_readRuns.constFind(run.pending.call.id);
        return it != m_readRuns.constEnd() && it.value() == run.generation;
    }
    return m_active && run.generation == m_generation;
}

AgentModToolEngine::Run AgentModToolEngine::beginReadRun(const Pending &pending) {
    Run run;
    run.pending = pending;
    run.concurrent = true;
    run.generation = ++m_readGeneration;
    m_readRuns.insert(pending.call.id, run.generation);
    return run;
}

void AgentModToolEngine::endRun(const Run &run) {
    if (!run.concurrent) {
        m_active = false;
        return;
    }
    const auto it = m_readRuns.constFind(run.pending.call.id);
    if (it != m_readRuns.constEnd() && it.value() == run.generation) m_readRuns.remove(it.key());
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
    endRun(run);
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = summary;
    result.data = data;
    deliver(run.pending.call, result);
}

void AgentModToolEngine::finishWithError(Run run, Agent::ErrorKind kind,
                                         const QString &message, const QString &errorCode,
                                         const QJsonObject &extra) {
    cleanupStaging(run.stagingDir);
    if (!runAlive(run)) return;
    endRun(run);
    AgentToolResult result = errorResult(kind, message, errorCode);
    // 附加字段（比如“哪条路径要管理员”）不能丢：控制器靠它替用户去要权限。
    for (auto it = extra.begin(); it != extra.end(); ++it) result.data.insert(it.key(), it.value());
    deliver(run.pending.call, result);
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
        pending.context.instanceName, summary, preview, QString(), backupHint, egress,
        pending.context.strictEgress);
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
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("invalid_arguments"));
    }
    if (m_launcherHost == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "启动器工具宿主未接入。"),
                           QStringLiteral("missing_required_context"));
    }
    QString contextProblem;
    const AgentToolContext context =
        m_provider != nullptr ? m_provider(&contextProblem) : AgentToolContext{};
    if (!contextProblem.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, contextProblem,
                           QStringLiteral("missing_required_context"));
    }
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }

    if (m_cacheSession != context.sessionId) {
        m_cacheSession = context.sessionId;
        m_versions.clear();
        m_graphCacheKey.clear();
        m_issuesRef.clear();
        m_issuesWorkspaceId.clear();
    }
    Pending pending;
    pending.call = call;
    pending.context = context;
    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = context.sessionId;
    policyContext.instanceId = context.instanceId;
    policyContext.strictEgress = context.strictEgress;
    policyContext.permissionMode = context.permissionMode;
    // 平台查询档（非严格外发）可会话放行：用户点过「本会话允许」之后，同一会话同一实例不再逐次确认。
    policyContext.modPlatformSessionApproved =
        m_platformSessionApproved.contains(platformApprovalKey(context));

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
                                                           "需要 projectId（可通过 mods.verifyFiles "
                                                           "或平台记录获取）。"),
                               QStringLiteral("invalid_arguments"));
        }
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                               QStringLiteral("missing_required_context"));
        }
        const int limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(kVersionListDefaultLimit), 100);
        const QString source = normalizedSource(call.arguments.value(QStringLiteral("source")));
        if (!validSource(source)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "source 只收 modrinth 或 curseforge。"),
                               QStringLiteral("invalid_arguments"));
        }
        const QString platformName = source == QStringLiteral("curseforge")
                                         ? QStringLiteral("CurseForge")
                                         : QStringLiteral("Modrinth");
        const QJsonObject egress =
            QJsonObject{{QStringLiteral("decision"), QStringLiteral("confirm")},
                        {QStringLiteral("kind"), QStringLiteral("platform-query")},
                        {QStringLiteral("reason"),
                         QCoreApplication::translate(
                             "AgentModToolEngine",
                             "向 %1 查询该项目的版本列表（仅发送项目号与版本筛选条件，不发送文件名与哈希）")
                             .arg(platformName)},
                        {QStringLiteral("redactionHits"), 0}};
        pending.job = Job::VersionList;
        pending.projectId = projectId;
        pending.source = source;
        pending.limit = limit;
        pending.versionType =
            call.arguments.value(QStringLiteral("versionType")).toString().trimmed();
        pending.includeDependencies =
            call.arguments.value(QStringLiteral("includeDependencies")).toBool(false);
        pending.cursor = call.arguments.value(QStringLiteral("cursor")).toString().trimmed();
        // `offset` 与 `cursor` 说的是同一件事（游标就是偏移量）；显式给的 offset 优先。
        const QJsonValue offsetValue = call.arguments.value(QStringLiteral("offset"));
        if (offsetValue.isDouble()) {
            pending.cursor = QString::number(qMax(0, offsetValue.toInt()));
        }
        pending.egress = egress;
        // 目标游戏版本 / 加载器：给了就按给的值问平台并在本地再筛一遍；缺省才用实例当前值。
        const QString wantGame =
            call.arguments.value(QStringLiteral("gameVersion")).toString().trimmed();
        const QString wantLoader =
            call.arguments.value(QStringLiteral("loader")).toString().trimmed().toLower();
        pending.target.gameVersion = wantGame;
        pending.target.loader = wantLoader;
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "列出项目 %1 的可用版本（最多 %2 条）")
                .arg(projectId)
                .arg(limit);
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        AgentDiagnosticProjection::InstanceFacts facts;
        QString factsProblem;
        const bool factsUsable =
            m_launcherHost->instanceFacts(context.instanceId, &facts, &factsProblem) &&
            !facts.minecraftVersion.isEmpty() && !facts.versionConflicted();
        const QString cacheGame = wantGame.isEmpty()
                                      ? (factsUsable ? facts.minecraftVersion : QString())
                                      : wantGame;
        const QString cacheLoader = wantLoader.isEmpty()
                                        ? (factsUsable ? facts.loaderName : QString())
                                        : wantLoader;
        if (!cacheGame.isEmpty()) {
            pending.versionCacheKey = QString::fromUtf8(QJsonDocument(QJsonArray{
                context.instanceId, projectId, source, cacheGame, cacheLoader})
                                                           .toJson(QJsonDocument::Compact));
            if (const auto *versions = m_versions.object(pending.versionCacheKey)) {
                return versionPage(pending, *versions);
            }
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startVersionList(pending);
        }
        AgentToolResult asked = approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "查询模组版本"), summary, summary,
            QString(), egress);
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }

    if (internal == QStringLiteral("mods.projectInfo")) {
        // 按项目号问平台：这个项目叫什么、slug 是什么、支持哪些加载器与游戏版本。
        // 只发项目号，不发文件名与哈希；不读实例盘。
        QStringList projectIds;
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("projectIds")).toArray()) {
            const QString id = value.toString().trimmed();
            if (!id.isEmpty() && !projectIds.contains(id)) projectIds.append(id);
        }
        if (projectIds.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "projectIds 里至少要有一个项目号。"),
                               QStringLiteral("invalid_arguments"));
        }
        if (m_modHost == nullptr) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                               QStringLiteral("missing_required_context"));
        }
        const QString source = normalizedSource(call.arguments.value(QStringLiteral("source")));
        if (!validSource(source)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "source 只收 modrinth 或 curseforge。"),
                               QStringLiteral("invalid_arguments"));
        }
        const QString platformName = source == QStringLiteral("curseforge")
                                         ? QStringLiteral("CurseForge")
                                         : QStringLiteral("Modrinth");
        pending.job = Job::ProjectInfo;
        pending.source = source;
        pending.projectIds = projectIds;
        pending.includeBody = call.arguments.value(QStringLiteral("includeBody")).toBool(false);
        pending.egress = externalSendEgress(
            QCoreApplication::translate("AgentModToolEngine",
                                        "向 %1 查询 %2 个项目号的名称与支持范围（仅发送项目号，不发送文件名与哈希）")
                .arg(platformName)
                .arg(projectIds.size()),
            projectIds.size());
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "查询 %1 个项目号的项目信息")
                .arg(projectIds.size());
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startProjectInfo(pending);
        }
        AgentToolResult asked = approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "查询项目信息"), summary,
            summary, QString(), pending.egress);
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }

    if (internal == QStringLiteral("mods.resolveProject")) {
        // 按本地文件认项目号：先把 mods/ 扫一遍拿到 mod id 与 SHA-1，再让平台按哈希认领。
        // **绝不按模组名字猜** —— 同名不同项目是这一类误配最常见的来源。
        const QString wantModId =
            call.arguments.value(QStringLiteral("modId")).toString().trimmed();
        const QString wantFileName =
            call.arguments.value(QStringLiteral("fileName")).toString().trimmed();
        const bool includeDisabled =
            call.arguments.value(QStringLiteral("includeDisabled")).toBool(false);
        if (wantModId.isEmpty() && wantFileName.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "给 modId 或 fileName 之一。"),
                               QStringLiteral("invalid_arguments"));
        }
        const QString resolveSource =
            normalizedSource(call.arguments.value(QStringLiteral("source")));
        if (!validSource(resolveSource)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "source 只收 modrinth 或 curseforge。"),
                               QStringLiteral("invalid_arguments"));
        }
        if (resolveSource == QStringLiteral("curseforge") &&
            (m_modHost == nullptr || !m_modHost->supportsCurseForgeFingerprintLookup())) {
            AgentToolResult hint = errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate(
                    "AgentModToolEngine",
                    "resolveProject 仅支持按 SHA-1 在 Modrinth 匹配项目；CurseForge 项目请先用 "
                    "resources.search 找到 projectId，再传给 mods.installFix(source=curseforge)。"),
                QStringLiteral("not_found"));
            hint.data.insert(QStringLiteral("source"), resolveSource);
            hint.data.insert(QStringLiteral("platformHint"), QStringLiteral("use_resources_search"));
            return hint;
        }
        pending.source = resolveSource;
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("missing_required_context"));
        }
        // 本地先认：按 mod id 或文件名找到那一个 jar 并算 SHA-1。
        // **放在弹审批之前**：找不到的文件不该先让用户确认一次再报错。
        // 先扫顶层声明；按 modId 查不到时再强制展开嵌套 JAR（即使 mods/ 里没有缺前置，
        // `gca` 这类嵌在 `gca_wrapper` 里的 id 也要找得到）。
        LocalScan scan =
            scanMods(pending.modsDir, pending.mods, pending.target, 5000, false, context.sessionId);
        // 认领顺序：顶层 modId → 嵌套 JAR 的 id（embedded）→ 声明的 provides。
        // 以前只比顶层 modId，于是嵌套在别的模组里的 id（如 `gca`）永远找不到。
        struct Match {
            const AgentModCompat::InstalledFile *file = nullptr;
            QString via;
        };
        QList<Match> matches;
        QList<Match> disabledMatches;
        QStringList disabledFileNames;
        bool disabledOnly = false;
        const auto hasId = [](const QStringList &ids, const QString &wanted) {
            for (const QString &id : ids) {
                if (id.compare(wanted, Qt::CaseInsensitive) == 0) return true;
            }
            return false;
        };
        const auto collectMatches = [&]() {
            matches.clear();
            disabledMatches.clear();
            disabledFileNames.clear();
            disabledOnly = false;
            for (const AgentModCompat::InstalledFile &file : scan.files) {
                if (!wantFileName.isEmpty()) {
                    if (file.fileName.compare(wantFileName, Qt::CaseInsensitive) == 0) {
                        matches.append({&file, QStringLiteral("fileName")});
                        break;
                    }
                    continue;
                }
                QString via;
                if (file.declaration.modId.compare(wantModId, Qt::CaseInsensitive) == 0) {
                    via = QStringLiteral("declared");
                } else if (hasId(file.declaration.embeddedIds, wantModId)) {
                    via = QStringLiteral("embedded");
                } else if (hasId(file.declaration.providedIds, wantModId)) {
                    via = QStringLiteral("provided");
                }
                if (via.isEmpty()) continue;
                // 按 mod id 认时默认跳过已禁用文件：启用优先，未传 includeDisabled 时列出禁用文件名。
                if (!file.enabled) {
                    disabledOnly = true;
                    disabledMatches.append({&file, via});
                    if (!disabledFileNames.contains(file.fileName)) {
                        disabledFileNames.append(file.fileName);
                    }
                    continue;
                }
                matches.append({&file, via});
            }
            if (matches.isEmpty() && includeDisabled && !disabledMatches.isEmpty()) {
                matches = disabledMatches;
                disabledOnly = false;
            }
        };
        collectMatches();
        if (matches.isEmpty() && wantFileName.isEmpty() && !wantModId.isEmpty()) {
            expandNestedIfNeeded(&scan, pending.target, /*forceExpand=*/true, context.sessionId);
            collectMatches();
        }
        if (matches.isEmpty()) {
            AgentToolResult missing;
            missing.status = AgentToolResult::Status::Error;
            missing.summary = QCoreApplication::translate(
                                  "AgentModToolEngine",
                                  "mods/ 中找不到%1；请先用 mods.list 获取实际文件名，再按文件名解析。")
                                  .arg(wantFileName.isEmpty()
                                           ? QCoreApplication::translate(
                                                 "AgentModToolEngine", "该 mod id 对应的文件")
                                           : wantFileName);
            missing.error.kind = Agent::ErrorKind::ToolError;
            missing.error.message = missing.summary;
            missing.data = QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("not_found")},
                                       {QStringLiteral("source"), resolveSource},
                                       {QStringLiteral("modId"), wantModId},
                                       {QStringLiteral("fileName"), wantFileName}};
            if (disabledOnly) {
                missing.summary = QCoreApplication::translate(
                                      "AgentModToolEngine",
                                      "mods/ 中只有已禁用的 %1（%2）；默认不参与哈希匹配，"
                                      "可传 includeDisabled=true、启用该文件或按文件名解析。")
                                      .arg(wantModId, disabledFileNames.join(QStringLiteral(", ")));
                missing.error.message = missing.summary;
                missing.data.insert(QStringLiteral("disabledOnly"), true);
                missing.data.insert(QStringLiteral("disabledFiles"),
                                    QJsonArray::fromStringList(disabledFileNames));
            }
            return missing;
        }
        const AgentModCompat::InstalledFile *match = matches.constFirst().file;
        if (match->sha1.trimmed().isEmpty()) {
            AgentToolResult noHash;
            noHash.status = AgentToolResult::Status::Error;
            noHash.summary = QCoreApplication::translate(
                "AgentModToolEngine", "无法计算该文件的 SHA-1，不能按哈希匹配项目号。");
            noHash.error.kind = Agent::ErrorKind::ToolError;
            noHash.error.message = noHash.summary;
            noHash.data = QJsonObject{{QStringLiteral("errorCode"),
                                       QStringLiteral("integrity_failure")},
                                      {QStringLiteral("source"), resolveSource},
                                      {QStringLiteral("fileName"), match->fileName}};
            return noHash;
        }
        pending.job = Job::ResolveProject;
        pending.wantModId = match->declaration.modId.isEmpty() ? wantModId
                                                              : match->declaration.modId;
        pending.wantFileName = match->fileName;
        pending.resolvedSha1 = match->sha1.trimmed().toLower();
        pending.resolvedFilePath = match->path;
        pending.resolvedEnabled = match->enabled;
        pending.matchedVia = matches.constFirst().via;
        // 同一个 mod id 有多份启用文件（重复副本）时全部报出来：以前只拿第一份去认哈希，
        // 模型看不到盘上还躺着第二个同名模组，接着就会按“只有一个”的前提去修。
        for (int index = 1; index < matches.size(); ++index) {
            const AgentModCompat::InstalledFile *other = matches.at(index).file;
            pending.duplicateFiles.append(
                QJsonObject{{QStringLiteral("fileName"), other->fileName},
                            {QStringLiteral("declaredVersion"), other->declaration.version},
                            {QStringLiteral("sha1"), other->sha1},
                            {QStringLiteral("matchedVia"), matches.at(index).via}});
        }
        if (m_modHost == nullptr) return startResolveProject(pending);
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 发送 1 个模组文件的 SHA-1，用于识别所属项目。");
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startResolveProject(pending);
        }
        AgentToolResult asked = approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "解析模组项目号"),
            QCoreApplication::translate("AgentModToolEngine", "识别模组所属项目（%1）")
                .arg(wantFileName.isEmpty() ? wantModId : wantFileName),
            QString(), QString(), externalSendEgress(reason, 1));
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }

    if (internal == QStringLiteral("mods.resolveCompatibleSet")) {
        if (m_modHost == nullptr) {
            // 平台没接上不是网络错：补上上下文（接进平台）才可能成功。
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "模组平台未接入。"),
                               QStringLiteral("missing_required_context"));
        }
        // 目标游戏版本 / 加载器：给了就按给的值求解（升级、预检）；缺省才用实例当前值。
        const QString wantGame =
            call.arguments.value(QStringLiteral("gameVersion")).toString().trimmed();
        const QString wantLoader =
            call.arguments.value(QStringLiteral("loader")).toString().trimmed().toLower();
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("missing_required_context"));
        }
        if (wantGame.isEmpty() &&
            (facts.minecraftVersion.isEmpty() || facts.versionConflicted())) {
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate(
                    "AgentModToolEngine",
                    "实例的 Minecraft 版本不可用（缺失或来源冲突），不能求解兼容版本集；"
                    "如需按其他版本求解，请传入 gameVersion。"),
                QStringLiteral("missing_required_context"));
        }
        if (!fillInstanceMods(context.instanceId, &pending, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("missing_required_context"));
        }
        if (!wantGame.isEmpty()) pending.target.gameVersion = wantGame;
        if (!wantLoader.isEmpty()) pending.target.loader = wantLoader;
        const QString defaultSource =
            normalizedSource(call.arguments.value(QStringLiteral("source")));
        if (!validSource(defaultSource)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "source 只收 modrinth 或 curseforge。"),
                               QStringLiteral("invalid_arguments"));
        }
        pending.source = defaultSource;
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("targets")).toArray()) {
            const QJsonObject object = value.toObject();
            const QString projectId = object.value(QStringLiteral("projectId")).toString().trimmed();
            if (projectId.isEmpty()) continue;
            const QString targetSource = object.contains(QStringLiteral("source"))
                                             ? normalizedSource(object.value(QStringLiteral("source")))
                                             : defaultSource;
            if (!validSource(targetSource)) {
                return errorResult(Agent::ErrorKind::ToolError,
                                   QCoreApplication::translate("AgentModToolEngine",
                                                               "source 只收 modrinth 或 curseforge。"),
                                   QStringLiteral("invalid_arguments"));
            }
            pending.targets.append(
                {projectId, object.value(QStringLiteral("modId")).toString().trimmed(),
                 targetSource});
        }
        if (pending.targets.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "targets 里至少要有一个 projectId。"),
                               QStringLiteral("invalid_arguments"));
        }
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("keep")).toArray()) {
            const QString id = value.toString().trimmed();
            if (!id.isEmpty()) pending.keep.append(id);
        }
        pending.allowDisable = call.arguments.value(QStringLiteral("allowDisable")).toBool(true);
        pending.ignoreInstalledViolations =
            call.arguments.value(QStringLiteral("ignoreInstalledViolations")).toBool(false);
        pending.job = Job::ResolveSet;
        const QString reason = QCoreApplication::translate(
            "AgentModToolEngine", "向 Modrinth 或 CurseForge 查询 %1 个项目的可用版本，不发送文件名。")
                                   .arg(pending.targets.size());
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        if (verdict.action == AgentApprovalPolicy::Action::Allow) {
            return startResolveSet(pending);
        }
        AgentToolResult asked = approvalRequired(
            pending, QCoreApplication::translate("AgentModToolEngine", "求解兼容版本集"),
            QCoreApplication::translate("AgentModToolEngine", "拉取 %1 个项目的候选版本并在本地求解")
                .arg(pending.targets.size()),
            QCoreApplication::translate(
                "AgentModToolEngine",
                "仅在本机计算兼容的版本组合，不安装、不修改文件。安装前会再次请你确认。"),
            QString(), externalSendEgress(reason, 1));
        AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
        return asked;
    }

    if (internal == QStringLiteral("mods.analyzeCompatibility") ||
        internal == QStringLiteral("mods.verifyFiles")) {
        AgentDiagnosticProjection::InstanceFacts facts;
        if (!m_launcherHost->instanceFacts(context.instanceId, &facts, &problem)) {
            return errorResult(Agent::ErrorKind::ToolError, problem,
                               QStringLiteral("missing_required_context"));
        }
        QList<AgentHostModEntry> entries;
        QString modsDir;
        const QString workspaceId =
            internal == QStringLiteral("mods.analyzeCompatibility")
                ? call.arguments.value(QStringLiteral("workspaceId")).toString().trimmed()
                : QString();
        if (!workspaceId.isEmpty()) {
            AgentToolResult wsError;
            if (!loadWorkspaceModEntries(workspaceId, context, &entries, &modsDir, &wsError)) {
                return wsError;
            }
            pending.workspaceId = workspaceId;
        } else {
            if (!m_launcherHost->mods(context.instanceId, &entries, &problem)) {
                return errorResult(Agent::ErrorKind::ToolError, problem,
                                   QStringLiteral("missing_required_context"));
            }
            QString modsProblem;
            m_launcherHost->modsDirectory(context.instanceId, &modsDir, &modsProblem);
        }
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
        // 兼容性分析与校验沿用旧行为：批准过一次就在本会话本实例里不再逐次确认（不含其他平台查询）。
        policyContext.modPlatformSessionApproved =
            policyContext.modPlatformSessionApproved ||
            m_platformApproved.contains(platformApprovalKey(context));
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        if (verdict.action == AgentApprovalPolicy::Action::AskUser) {
            const QString reason =
                QCoreApplication::translate("AgentModToolEngine", "向 Modrinth 发送 %1 个模组文件的 SHA-1，不发送文件名").arg(pending.mods.size());
            const QString summary =
                QCoreApplication::translate("AgentModToolEngine", "分析模组兼容性：%1 个文件（%2 %3）")
                    .arg(pending.mods.size())
                    .arg(facts.minecraftVersion.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "版本未知") : facts.minecraftVersion,
                         facts.loaderName.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "原版") : facts.loaderName);
            const QString preview =
                QCoreApplication::translate("AgentModToolEngine", "先在本地读取每个 JAR 的声明（不联网）；平台查询仅发送 SHA-1，不发送文件名，"
                      "结果按哈希缓存。使用 offline=true / platform=false 可仅做本地分析。"
                      "确认后，本会话内的平台查询不再询问。");
            AgentToolResult asked = approvalRequired(
                pending, QCoreApplication::translate("AgentModToolEngine", "模组兼容性分析"), summary,
                preview, QCoreApplication::translate("AgentModToolEngine", "平台查询仅发送 SHA-1；本地分析不写入文件。"),
                externalSendEgress(reason, pending.mods.size()));
            AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
            return asked;
        }
        return startAnalyzeOrVerify(pending);
    }

    if (internal == QStringLiteral("mods.bisect")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return withWorkspaceRecoveryHint(errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "找不到该工作区。") : problem,
                               QStringLiteral("not_found")));
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"),
                               QStringLiteral("transaction_conflict"));
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return withWorkspaceRecoveryHint(errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝执行。"),
                               QStringLiteral("permission_denied")));
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            // 与 `mods.setEnabled` 同一句：把查到的那个事务 id 与状态说给模型听，不然它只会
            // 拿同一个已回滚的 workspaceId 再撞一次（#295）。
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentModToolEngine",
                                            "该工作区不属于活动事务（事务 %1，状态 %2），无法继续修改。"
                                            "请先调用 repair.begin，再使用新的 workspaceId 调用。")
                    .arg(record.id.isEmpty()
                             ? QCoreApplication::translate("AgentModToolEngine", "未登记")
                             : record.id,
                         record.state.isEmpty()
                             ? QCoreApplication::translate("AgentModToolEngine", "未知")
                             : record.state),
                QStringLiteral("transaction_conflict"));
        }
        if (m_launchHost == nullptr) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "测试启动宿主未接入。"),
                               QStringLiteral("missing_required_context"));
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
                                        "在事务工作区里二分：最多 %1 次启动、每次最多 %2 秒。")
                .arg(pending.maxLaunches)
                .arg(pending.timeoutSeconds);
        const QString preview =
            QCoreApplication::translate("AgentModToolEngine",
                                        "反复启用/停用工作区 mods/ 并启动游戏，每轮把 config/ 与 options.txt "
                                        "重置到二分开始时的快照；不写原实例、不下载、不改世界。结束后将 "
                                        "mods/、config/、options.txt 恢复到二分前的状态。");
        policyContext.checkPreconditions = false;
        const AgentApprovalPolicy::Verdict verdict =
            AgentApprovalPolicy::decide(call, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        return approvalRequired(pending,
                                QCoreApplication::translate("AgentModToolEngine", "依赖感知二分"),
                                summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只启动隔离工作区里的游戏；进程用 Job Object 清理。"),
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "只在本机工作区启动")},
                                            {QStringLiteral("redactionHits"), 0}});
    }

    if (internal == QStringLiteral("mods.installFix")) {
        const QString workspaceId = call.arguments.value(QStringLiteral("workspaceId")).toString();
        AgentWorkspaceStore workspaces;
        AgentWorkspaceRecord workspace;
        if (!workspaces.load(workspaceId, &workspace, &problem)) {
            return withWorkspaceRecoveryHint(errorResult(Agent::ErrorKind::ToolError,
                               problem.isEmpty() ? QCoreApplication::translate("AgentModToolEngine", "找不到该工作区。") : problem,
                               QStringLiteral("not_found")));
        }
        if (workspace.sourceInstanceId != context.instanceId) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区不属于当前锁定的实例。"),
                               QStringLiteral("transaction_conflict"));
        }
        const QString root = QDir(workspaces.workspacesRoot()).absolutePath();
        if (!QDir::cleanPath(workspace.rootPath).startsWith(root + QLatin1Char('/'))) {
            return withWorkspaceRecoveryHint(errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine", "工作区路径不在登记目录下，拒绝写入。"),
                               QStringLiteral("permission_denied")));
        }
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord record;
        if (!transactions.loadByWorkspace(workspaceId, &record, &problem) || !record.active()) {
            // 与 `mods.setEnabled` 同一句：把查到的那个事务 id 与状态说给模型听，不然它只会
            // 拿同一个已回滚的 workspaceId 再撞一次（#295）。
            return errorResult(
                Agent::ErrorKind::ToolError,
                QCoreApplication::translate("AgentModToolEngine",
                                            "该工作区不属于活动事务（事务 %1，状态 %2），无法继续修改。"
                                            "请先调用 repair.begin，再使用新的 workspaceId 调用。")
                    .arg(record.id.isEmpty()
                             ? QCoreApplication::translate("AgentModToolEngine", "未登记")
                             : record.id,
                         record.state.isEmpty()
                             ? QCoreApplication::translate("AgentModToolEngine", "未知")
                             : record.state),
                QStringLiteral("transaction_conflict"));
        }
        pending.job = Job::Install;
        pending.workspace = workspace;
        pending.transactionId = record.id;
        pending.projectId = call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
        pending.versionId = call.arguments.value(QStringLiteral("versionId")).toString().trimmed();
        pending.expectedSha1 =
            call.arguments.value(QStringLiteral("expectedSha1")).toString().trimmed().toLower();
        pending.source = normalizedSource(call.arguments.value(QStringLiteral("source")));
        if (!validSource(pending.source)) {
            return errorResult(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentModToolEngine",
                                                           "source 只收 modrinth 或 curseforge。"),
                               QStringLiteral("invalid_arguments"));
        }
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
                return errorResult(
                    Agent::ErrorKind::ToolError,
                    QCoreApplication::translate("AgentModToolEngine",
                                                "replace 只能列 mods/ 下的 .jar / .jar.disabled 文件名（%1）。")
                        .arg(name),
                    QStringLiteral("invalid_arguments"));
            }
            pending.replaceFiles.append(name);
        }
        const QString summary =
            QCoreApplication::translate("AgentModToolEngine", "修复模组：%1%2 → 事务工作区")
                .arg(pending.projectId,
                     pending.versionId.isEmpty() ? QString()
                                                 : QStringLiteral(" @ ") + pending.versionId);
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
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason,
                               verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                                   ? QStringLiteral("permission_denied")
                                   : QStringLiteral("unsupported_operation"));
        }
        return approvalRequired(pending,
                           QCoreApplication::translate("AgentModToolEngine", "修复模组文件"),
                           summary, preview,
                                QCoreApplication::translate("AgentModToolEngine", "只写事务工作区；提交/回滚由 repair.finish 决定。"),
                                QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                                            {QStringLiteral("decision"), QStringLiteral("auto")},
                                            {QStringLiteral("reason"), QCoreApplication::translate("AgentModToolEngine", "下载与写入均在本机进行")},
                                            {QStringLiteral("redactionHits"), 0}});
    }

    // instance.repairCore
    return requestRepairCore(call, context);
}

AgentToolResult AgentModToolEngine::resolveSessionApproval(const QString &approvalId) {
    const auto it = m_pending.constFind(approvalId);
    if (it != m_pending.constEnd() && !it->context.strictEgress && isPlatformJob(*it)) {
        m_platformSessionApproved.insert(platformApprovalKey(it->context));
    }
    return resolveApproval(approvalId, true);
}

bool AgentModToolEngine::isPlatformJob(const Pending &pending) {
    switch (pending.job) {
    case Job::VersionList:
    case Job::ProjectInfo:
    case Job::ResolveProject:
    case Job::ResolveSet:
        return true;
    case Job::Analyze:
    case Job::Verify:
        return pending.platform;
    default:
        return false;
    }
}

AgentToolResult AgentModToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        // 卡要么已经决定过、要么随取消/换会话作废了：与复合引擎同一张码，重放没有意义。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentModToolEngine", "审批请求已失效。"),
                           QStringLiteral("transaction_conflict"));
    }
    const Pending pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied,
            QCoreApplication::translate("AgentModToolEngine", "用户拒绝了本次操作；未发送平台请求，也未读写任何文件。"));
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
        return startBisect(pending);
    }
    if (pending.job == Job::VersionList) {
        return startVersionList(pending);
    }
    if (pending.job == Job::ProjectInfo) {
        return startProjectInfo(pending);
    }
    if (pending.job == Job::ResolveProject) return startResolveProject(pending);
    if (pending.job == Job::ResolveSet) return startResolveSet(pending);
    if (pending.job == Job::Install) {
        return startInstall(pending);
    }
    return startRepairCore(pending);
}

void AgentModToolEngine::cancelPending() {
    m_pending.clear();
    // 并发的只读任务没有暂存目录要收：销账之后迟到的回调按 `runAlive` 丢弃。
    m_readRuns.clear();
    const bool wasActive = m_active;
    const Agent::ToolCall call = m_run.pending.call;
    const bool wasBisect = m_bisect != nullptr;
    m_active = false;
    ++m_generation;
    // #498：平台查询与地址解析在宿主里还占着「上一次查询尚未结束」那一格；取消时一并放掉，
    // 否则底层请求（最长 180 秒）跑完之前，之后每一发查询都当场失败。
    if (m_modHost != nullptr) m_modHost->cancelModPlatformQueries();
    if (wasBisect) {
        if (m_launchHost != nullptr) m_launchHost->cancelTestLaunch();
        restoreBisectBaseline();
        if (!m_bisectState.stagingDir.isEmpty()) {
            QDir(m_bisectState.stagingDir).removeRecursively();
        }
        m_bisect.reset();
        m_bisectState = BisectState{};
    }
    if (wasActive && !m_run.stagingDir.isEmpty()) {
        if (m_modHost != nullptr) m_modHost->cancelModDownload(m_run.stagingDir);
        cleanupStaging(m_run.stagingDir);
    }
    if (wasActive && m_sink && !call.name.isEmpty()) {
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled, QCoreApplication::translate("AgentModToolEngine", "本次模组任务已取消。")));
    }
}
