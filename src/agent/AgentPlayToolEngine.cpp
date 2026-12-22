/**
 * @file AgentPlayToolEngine.cpp
 * @brief 「启动游戏」7 个工具的参数、审批与异步交付（见 .hpp）。
 */

#include "AgentPlayToolEngine.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentEgressPolicy.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUuid>

#include <algorithm>
#include <memory>
#include <utility>

namespace {

constexpr int kMaxInstances = 200;
/// `play.instances` 不传 `limit` 时的条数；默认那档（summary）还会再按最近/收藏收窄。
constexpr int kDefaultInstanceLimit = 20;
/// 默认那档只列最近启动的前几个。
constexpr int kSummaryRecentLimit = 5;
constexpr int kMaxSearchHits = 10;
constexpr int kMaxModpackVersions = 20;
constexpr int kMaxLoaderVersions = 40;

/// 不带 `source` 时两个源都搜（方案 §1 #5）。
QStringList defaultSearchSources() {
    return {QStringLiteral("modrinth"), QStringLiteral("curseforge")};
}

/// 标题合并用的写法：转小写、只留字母与数字（`All the Mods 10 - ATM10` 与
/// `all-the-mods-10--atm10` 算同一个）。
QString normalizedTitle(const QString &title) {
    QString out;
    out.reserve(title.size());
    for (const QChar ch : title) {
        if (ch.isLetterOrNumber()) out.append(ch.toLower());
    }
    return out;
}

QJsonObject stringField(int maxLength) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject limitField(int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("maximum"), maximum},
                       {QStringLiteral("minimum"), 1}};
}

QJsonObject enumField(const QStringList &values) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("enum"), QJsonArray::fromStringList(values)}};
}

QJsonObject objectSchema(const QJsonObject &properties, const QStringList &required = {}) {
    QJsonObject schema{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
    if (!required.isEmpty()) {
        schema.insert(QStringLiteral("required"), QJsonArray::fromStringList(required));
    }
    return schema;
}

QStringList loaderTypes() {
    return {QStringLiteral("fabric"), QStringLiteral("forge"), QStringLiteral("neoforge"),
            QStringLiteral("quilt")};
}

QStringList sourceKeys() { return {QStringLiteral("modrinth"), QStringLiteral("curseforge")}; }

QJsonArray jsonArray(const QStringList &values) {
    QJsonArray array;
    for (const QString &value : values) array.append(value);
    return array;
}

QJsonObject loaderJson(const QString &type, const QString &version) {
    return QJsonObject{{QStringLiteral("type"), type}, {QStringLiteral("version"), version}};
}

/// `play.instances` 的一行：只发 id、名称、版本、加载器：路径不出这一层（方案 §5.3、P9）。
QJsonObject instanceRowJson(const AgentPlayInstanceRow &row) {
    return QJsonObject{
        {QStringLiteral("id"), row.instanceId},
        {QStringLiteral("name"), row.name},
        {QStringLiteral("minecraftVersion"), row.minecraftVersion},
        {QStringLiteral("loader"), loaderJson(row.loaderType, row.loaderVersion)},
        {QStringLiteral("favorite"), row.favorite},
        {QStringLiteral("recentRank"), row.recentRank},
    };
}

/// `query` 的子串匹配：名称、目录名、游戏版本与加载器（不分大小写）。
bool instanceMatches(const AgentPlayInstanceRow &row, const QString &query) {
    return row.name.contains(query, Qt::CaseInsensitive) ||
           row.instanceId.contains(query, Qt::CaseInsensitive) ||
           row.minecraftVersion.contains(query, Qt::CaseInsensitive) ||
           row.loaderType.contains(query, Qt::CaseInsensitive) ||
           row.loaderVersion.contains(query, Qt::CaseInsensitive);
}

QJsonObject egressJson(AgentEgressPolicy::Kind kind, const AgentEgressPolicy::Result &egress) {
    return QJsonObject{{QStringLiteral("kind"), AgentEgressPolicy::kindKey(kind)},
                       {QStringLiteral("decision"), AgentEgressPolicy::decisionKey(egress.decision)},
                       {QStringLiteral("reason"), egress.reason},
                       {QStringLiteral("redactionHits"), egress.redactionHits}};
}

AgentToolSpec makeSpec(const QString &name, const QString &displayName, const QString &description,
                        AgentRisk risk, const QJsonObject &schema) {
    AgentToolSpec spec;
    spec.name = name;
    spec.displayName = displayName;
    spec.description = description;
    spec.risk = risk;
    spec.schema = schema;
    return spec;
}

}  // namespace

AgentPlayToolEngine::AgentPlayToolEngine(AgentPlayHost *host) : m_host(host) {}

QList<AgentToolSpec> AgentPlayToolEngine::specs() {
    // 参数一律 additionalProperties=false；枚举与上限写进 schema，引擎里再夹一次（方案 §5.3）。
    const QJsonObject instances = objectSchema(
        {{QStringLiteral("query"), stringField(64)},
         {QStringLiteral("limit"), limitField(kMaxInstances)},
         {QStringLiteral("detail"), enumField({QStringLiteral("summary"), QStringLiteral("full")})}});
    const QJsonObject launch =
        objectSchema({{QStringLiteral("instanceId"), stringField(64)}},
                     {QStringLiteral("instanceId")});
    const QJsonObject gameVersions =
        objectSchema({{QStringLiteral("query"), stringField(64)},
                      {QStringLiteral("type"),
                       enumField({QStringLiteral("release"), QStringLiteral("snapshot"),
                                  QStringLiteral("all")})},
                      {QStringLiteral("limit"), limitField(50)}});
    const QJsonObject loaderVersions =
        objectSchema({{QStringLiteral("minecraftVersion"), stringField(32)},
                      {QStringLiteral("loader"), enumField(loaderTypes())}},
                     {QStringLiteral("minecraftVersion"), QStringLiteral("loader")});
    const QJsonObject search =
        objectSchema({{QStringLiteral("query"), stringField(80)},
                      {QStringLiteral("minecraftVersion"), stringField(32)},
                      {QStringLiteral("loader"), enumField(loaderTypes())},
                      {QStringLiteral("source"), enumField(sourceKeys())},
                      {QStringLiteral("limit"), limitField(kMaxSearchHits)}},
                     {QStringLiteral("query")});
    const QJsonObject modpackVersions =
        objectSchema({{QStringLiteral("source"), enumField(sourceKeys())},
                      {QStringLiteral("projectId"), stringField(64)},
                      {QStringLiteral("minecraftVersion"), stringField(32)}},
                     {QStringLiteral("source"), QStringLiteral("projectId")});
    const QJsonObject loaderRef =
        objectSchema({{QStringLiteral("type"), enumField(loaderTypes())},
                      {QStringLiteral("version"), stringField(32)}},
                     {QStringLiteral("type"), QStringLiteral("version")});
    const QJsonObject modpackRef =
        objectSchema({{QStringLiteral("source"), enumField(sourceKeys())},
                      {QStringLiteral("projectId"), stringField(64)},
                      {QStringLiteral("versionId"), stringField(64)}},
                     {QStringLiteral("source"), QStringLiteral("projectId"),
                      QStringLiteral("versionId")});
    const QJsonObject install =
        objectSchema({{QStringLiteral("kind"),
                       enumField({QStringLiteral("vanilla"), QStringLiteral("loader"),
                                  QStringLiteral("modpack")})},
                      {QStringLiteral("instanceName"), stringField(64)},
                      {QStringLiteral("minecraftVersion"), stringField(32)},
                      {QStringLiteral("loader"), loaderRef},
                      {QStringLiteral("modpack"), modpackRef}},
                     {QStringLiteral("kind"), QStringLiteral("instanceName")});

    return {
        makeSpec(QStringLiteral("play.instances"),
                 QCoreApplication::translate("AgentPlayToolEngine", "查看实例"),
                 QStringLiteral("列出当前游戏目录里的实例：id、名称、游戏版本、加载器、收藏与最近启动排名。"  // i18n-ignore
                                "默认 detail=summary 只回锁定实例、最近 5 个与收藏；"  // i18n-ignore
                                "按名称或版本找传 query，要完整清单传 detail=full（limit 默认 20）。"),  // i18n-ignore
                 AgentRisk::ReadOnly, instances),
        makeSpec(QStringLiteral("play.launch"),
                 QCoreApplication::translate("AgentPlayToolEngine", "启动实例"),
                 QStringLiteral("正式启动一个已有实例；instanceId 取自 play.instances，不审批。"),  // i18n-ignore
                 AgentRisk::Write, launch),
        makeSpec(QStringLiteral("play.gameVersions"),
                 QCoreApplication::translate("AgentPlayToolEngine", "查看游戏版本"),
                 QStringLiteral("查在线清单里的 Minecraft 版本，可按正式版或快照筛选。"),  // i18n-ignore
                 AgentRisk::ReadOnly, gameVersions),
        makeSpec(QStringLiteral("play.loaderVersions"),
                 QCoreApplication::translate("AgentPlayToolEngine", "查看加载器版本"),
                 QStringLiteral("查某个 Minecraft 版本可装的加载器版本，新到旧，带稳定档标记。"),  // i18n-ignore
                 AgentRisk::ReadOnly, loaderVersions),
        makeSpec(QStringLiteral("play.searchModpacks"),
                 QCoreApplication::translate("AgentPlayToolEngine", "搜索整合包"),
                 QStringLiteral("在启动器自己的平台上搜整合包，返回标题、简介、下载量与支持的版本、加载器，不含地址。"),  // i18n-ignore
                 AgentRisk::NetworkRead, search),
        makeSpec(QStringLiteral("play.modpackVersions"),
                 QCoreApplication::translate("AgentPlayToolEngine", "查看整合包版本"),
                 QStringLiteral("列出一个整合包可装的版本，不含下载地址。"),  // i18n-ignore
                 AgentRisk::NetworkRead, modpackVersions),
        makeSpec(QStringLiteral("play.install"),
                 QCoreApplication::translate("AgentPlayToolEngine", "安装并启动"),
                 QStringLiteral("新建实例（原版、加载器或整合包），装完自动启动。"),  // i18n-ignore
                 AgentRisk::Write, install),
    };
}

AgentToolSpec AgentPlayToolEngine::specFor(const QString &internalName) {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return item;
    }
    return {};
}

QJsonArray AgentPlayToolEngine::schemas() const {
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

bool AgentPlayToolEngine::handles(const QString &internalName) const {
    return !specFor(internalName).name.isEmpty();
}

AgentToolResult AgentPlayToolEngine::errorResult(Agent::ErrorKind kind,
                                                const QString &message) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

AgentToolResult AgentPlayToolEngine::invoke(const Agent::ToolCall &call) {
    // play.* 还没进 `AgentToolRegistry`（B6 才注册），线上名在这里自己折回来。
    QString internal = call.name;
    if (!handles(internal)) {
        for (const AgentToolSpec &item : specs()) {
            if (AgentToolRegistry::wireName(item.name) == call.name) {
                internal = item.name;
                break;
            }
        }
    }
    if (!handles(internal)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "未知工具。"));
    }
    QString problem;
    if (!AgentToolRegistry::validateArguments(specFor(internal).schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "启动游戏宿主未接入。"));
    }
    Agent::ToolCall routed = call;
    routed.name = internal;
    if (internal != QStringLiteral("play.instances") && internal != QStringLiteral("play.install")) {
        AgentApprovalPolicy::Context policyContext;
        policyContext.permissionMode = m_permissionMode;
        policyContext.strictEgress = m_strictEgress;
        policyContext.modPlatformSessionApproved = m_platformApproved.contains(platformSessionKey());
        const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(routed, policyContext);
        if (verdict.action == AgentApprovalPolicy::Action::Block) {
            return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
        }
        if (verdict.action == AgentApprovalPolicy::Action::AskUser &&
            (internal == QStringLiteral("play.searchModpacks") ||
             internal == QStringLiteral("play.modpackVersions"))) {
            AgentToolResult asked = platformQueryApproval(routed);
            AgentApprovalPolicy::annotateApprovalReason(verdict, &asked);
            return asked;
        }
    }
    if (internal == QStringLiteral("play.instances")) return handleInstances(routed);
    if (internal == QStringLiteral("play.launch")) return handleLaunch(routed);
    if (internal == QStringLiteral("play.gameVersions")) return handleGameVersions(routed);
    if (internal == QStringLiteral("play.loaderVersions")) return handleLoaderVersions(routed);
    if (internal == QStringLiteral("play.searchModpacks")) return handleSearchModpacks(routed);
    if (internal == QStringLiteral("play.modpackVersions")) return handleModpackVersions(routed);
    return handleInstall(routed);
}

void AgentPlayToolEngine::deliver(const Agent::ToolCall &call, AgentToolResult result) {
    m_async.remove(call.id);
    if (m_sink) m_sink(call, result);
}

AgentToolResult AgentPlayToolEngine::handleInstances(const Agent::ToolCall &call) {
    QList<AgentPlayInstanceRow> items;
    QString problem;
    if (!m_host->instances(&items, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    const QString query = call.arguments.value(QStringLiteral("query")).toString().trimmed();
    const bool full =
        call.arguments.value(QStringLiteral("detail")).toString() == QStringLiteral("full");
    int limit = call.arguments.value(QStringLiteral("limit")).toInt(kDefaultInstanceLimit);
    limit = qBound(1, limit, kMaxInstances);
    const QString lockedId = m_lockedInstanceId ? m_lockedInstanceId() : QString();

    QList<AgentPlayInstanceRow> matched;
    if (query.isEmpty()) {
        matched = items;
    } else {
        for (const AgentPlayInstanceRow &row : items) {
            if (instanceMatches(row, query)) matched.append(row);
        }
    }

    // 默认那档只回锁定实例、最近 5 个与收藏（总数照给）；带 query 或 detail=full 时按条数列。
    const bool summary = query.isEmpty() && !full;
    QList<AgentPlayInstanceRow> selected;
    bool truncated = false;
    if (!summary) {
        selected = matched.mid(0, limit);
        truncated = matched.size() > selected.size();
    } else {
        QList<AgentPlayInstanceRow> recent;
        for (const AgentPlayInstanceRow &row : items) {
            if (row.recentRank > 0) recent.append(row);
        }
        std::stable_sort(recent.begin(), recent.end(),
                         [](const AgentPlayInstanceRow &left, const AgentPlayInstanceRow &right) {
                             return left.recentRank < right.recentRank;
                         });
        QStringList seen;
        const auto take = [&](const AgentPlayInstanceRow &row) {
            if (seen.contains(row.instanceId)) return;
            if (selected.size() >= limit) {
                truncated = true;
                return;
            }
            seen.append(row.instanceId);
            selected.append(row);
        };
        if (!lockedId.isEmpty()) {
            for (const AgentPlayInstanceRow &row : items) {
                if (row.instanceId == lockedId) take(row);
            }
        }
        for (int i = 0; i < recent.size() && i < kSummaryRecentLimit; ++i) take(recent.at(i));
        for (const AgentPlayInstanceRow &row : items) {
            if (row.favorite) take(row);
        }
        truncated = truncated || selected.size() < items.size();
    }

    QJsonArray array;
    for (const AgentPlayInstanceRow &row : selected) array.append(instanceRowJson(row));
    AgentEgressPolicy::Request request;
    request.kind = AgentEgressPolicy::Kind::InstanceListFull;
    request.toolName = call.name;
    request.content = QString::fromUtf8(QJsonDocument(array).toJson(QJsonDocument::Compact));
    const AgentEgressPolicy::Result egress = AgentEgressPolicy::evaluate(request);
    AgentApprovalPolicy::Context policyContext;
    policyContext.permissionMode = m_permissionMode;
    policyContext.strictEgress = m_strictEgress;
    policyContext.hasEgressDecision = true;
    policyContext.egressDecision = egress.decision;
    policyContext.egressReason = egress.reason;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(verdict.blockKind == AgentApprovalPolicy::BlockKind::Egress
                               ? Agent::ErrorKind::EgressBlocked
                               : Agent::ErrorKind::ToolError,
                           verdict.reason);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary =
        summary ? QCoreApplication::translate(
                      "AgentPlayToolEngine",
                      "共 %1 个实例，列出 %2 个（锁定实例、最近 %3 个与收藏）；"
                      "要完整清单传 detail=full，按名称或版本找传 query。")
                      .arg(items.size())
                      .arg(selected.size())
                      .arg(kSummaryRecentLimit)
                : QCoreApplication::translate("AgentPlayToolEngine", "共 %1 个实例，列出 %2 个%3。")
                      .arg(matched.size())
                      .arg(selected.size())
                      .arg(truncated ? QCoreApplication::translate("AgentPlayToolEngine", "（已截断）")
                                     : QString());
    result.data = QJsonObject{{QStringLiteral("detail"),
                               summary ? QStringLiteral("summary") : QStringLiteral("full")},
                              {QStringLiteral("total"), int(items.size())},
                              {QStringLiteral("matched"), int(matched.size())},
                              {QStringLiteral("count"), int(selected.size())},
                              {QStringLiteral("instances"), array},
                              {QStringLiteral("lockedInstanceId"), lockedId},
                              {QStringLiteral("truncated"), truncated},
                              {QStringLiteral("egress"), egressJson(request.kind, egress)},
                              {QStringLiteral("autoReadNotice"), egress.needsNotice}};
    return result;
}

AgentToolResult AgentPlayToolEngine::handleLaunch(const Agent::ToolCall &call) {
    const QString instanceId = call.arguments.value(QStringLiteral("instanceId")).toString();
    if (instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "缺 instanceId。"));
    }
    m_async.insert(call.id, call);
    QString problem;
    const bool started = m_host->launch(
        instanceId,
        [this, call, instanceId](bool ok, const QString &failReason) {
            AgentToolResult out;
            if (ok) {
                out.status = AgentToolResult::Status::Ok;
                out.summary = QCoreApplication::translate("AgentPlayToolEngine", "已启动「%1」。").arg(instanceId);
                out.data = QJsonObject{{QStringLiteral("started"), true},
                                       {QStringLiteral("instanceId"), instanceId}};
            } else {
                out.status = AgentToolResult::Status::Error;
                out.summary = failReason.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "启动失败。") : failReason;
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = out.summary;
                out.data = QJsonObject{{QStringLiteral("started"), false},
                                       {QStringLiteral("instanceId"), instanceId},
                                       {QStringLiteral("failReason"), out.summary}};
            }
            deliver(call, out);
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "启动没有开始。") : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在启动「%1」…").arg(instanceId);
    return result;
}

AgentToolResult AgentPlayToolEngine::handleGameVersions(const Agent::ToolCall &call) {
    const QString query = call.arguments.value(QStringLiteral("query")).toString().trimmed();
    QString type = call.arguments.value(QStringLiteral("type")).toString();
    if (type.isEmpty()) type = QStringLiteral("release");
    int limit = call.arguments.value(QStringLiteral("limit")).toInt(20);
    if (limit <= 0) limit = 20;
    limit = qBound(1, limit, 50);

    m_async.insert(call.id, call);
    QString problem;
    const bool started = m_host->gameVersions(
        query, type,
        [this, call, limit](const QList<AgentPlayGameVersion> &versions) {
            const bool truncated = versions.size() > limit;
            QJsonArray array;
            for (int i = 0; i < versions.size() && i < limit; ++i) {
                array.append(QJsonObject{{QStringLiteral("id"), versions.at(i).id},
                                         {QStringLiteral("type"), versions.at(i).type}});
            }
            AgentToolResult out;
            out.status = AgentToolResult::Status::Ok;
            out.summary = QCoreApplication::translate("AgentPlayToolEngine", "可用版本 %1 个%2。")
                              .arg(versions.size())
                              .arg(truncated ? QCoreApplication::translate("AgentPlayToolEngine", "，列出前 %1 个").arg(limit) : QString());
            // `total` 是截断前的条数：工具卡详情按它写「共 N 个」，别看截断后的数组。
            out.data = QJsonObject{{QStringLiteral("versions"), array},
                                   {QStringLiteral("total"), int(versions.size())},
                                   {QStringLiteral("truncated"), truncated}};
            deliver(call, out);
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "版本清单没有取到。") : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在读版本清单…");
    return result;
}

AgentToolResult AgentPlayToolEngine::handleLoaderVersions(const Agent::ToolCall &call) {
    const QString minecraftVersion =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    const QString loader = call.arguments.value(QStringLiteral("loader")).toString();
    if (minecraftVersion.isEmpty() || loader.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentPlayToolEngine", "缺 minecraftVersion 或 loader。"));
    }
    m_async.insert(call.id, call);
    QString problem;
    const bool started = m_host->loaderVersions(
        minecraftVersion, loader,
        [this, call](const QStringList &versions, const QList<bool> &stable, const QString &error) {
            if (!error.isEmpty()) {
                // 没查到 ≠ 一个都没有：按工具失败回模型，别回一张空表让它读成「没有版本」。
                deliver(call, errorResult(Agent::ErrorKind::ToolError, error));
                return;
            }
            const int count = qMin(versions.size(), kMaxLoaderVersions);
            QJsonArray versionsJson;
            QJsonArray stableJson;
            for (int i = 0; i < count; ++i) {
                versionsJson.append(versions.at(i));
                stableJson.append(i < stable.size() ? stable.at(i) : false);
            }
            AgentToolResult out;
            out.status = AgentToolResult::Status::Ok;
            out.summary = QCoreApplication::translate("AgentPlayToolEngine", "%1 个加载器版本%2。")
                              .arg(versions.size())
                              .arg(versions.size() > count ? QCoreApplication::translate("AgentPlayToolEngine", "，列出前 %1 个").arg(count) : QString());
            // `total` 是截断前的条数（见 play.gameVersions）。
            out.data = QJsonObject{{QStringLiteral("versions"), versionsJson},
                                   {QStringLiteral("stable"), stableJson},
                                   {QStringLiteral("total"), int(versions.size())},
                                   {QStringLiteral("truncated"), versions.size() > count}};
            deliver(call, out);
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "加载器版本没有取到。") : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在读加载器版本…");
    return result;
}

AgentToolResult AgentPlayToolEngine::handleSearchModpacks(const Agent::ToolCall &call) {
    const QString query = call.arguments.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "缺 query。"));
    }
    const QString minecraftVersion =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    const QString loader = call.arguments.value(QStringLiteral("loader")).toString();
    const QString wantedSource = call.arguments.value(QStringLiteral("source")).toString();
    int limit = call.arguments.value(QStringLiteral("limit")).toInt(5);
    if (limit <= 0) limit = 5;
    limit = qBound(1, limit, kMaxSearchHits);

    // 同一组参数在这一次运行里只发一次请求（方案 §1 #5 第 2 条）：拿到上次那份直接回，
    // 摘要写清楚"没变"，免得模型以为又搜了一趟。
    const QString cacheKey = wantedSource + QLatin1Char('|') + query + QLatin1Char('|') +
                             minecraftVersion + QLatin1Char('|') + loader;
    const auto cached = m_searchCache.constFind(cacheKey);
    if (cached != m_searchCache.constEnd()) {
        AgentToolResult repeated = cached.value();
        repeated.summary = QCoreApplication::translate("AgentPlayToolEngine", "与上次相同的搜索，结果未变。");
        return repeated;
    }

    // 没指定来源就两个源都搜，回来再合并；指定了就照旧只搜那一家。
    const QStringList sources =
        wantedSource.isEmpty() ? defaultSearchSources() : QStringList{wantedSource};
    const int sourceCount = int(sources.size());

    struct SearchRound {
        QList<AgentPlayHit> hits;
        QStringList failed;
        QString problem;
        int started = 0;
        int pending = 0;
        bool delivered = false;
    };
    auto round = std::make_shared<SearchRound>();

    // 都回来之后合并交付：下载量降序，标题规范化之后相同的只留一条，另一家记进 `alsoOn`。
    const auto finish = [this, call, limit, round, sourceCount, cacheKey] {
        if (round->delivered) return;
        round->delivered = true;
        if (round->failed.size() >= sourceCount) {
            // 两个源都没取到才报错；只有一个失败时下面照常交回另一个的结果。
            deliver(call, errorResult(Agent::ErrorKind::ToolError,
                                      round->problem.isEmpty()
                                          ? QCoreApplication::translate("AgentPlayToolEngine", "搜索没有开始。")
                                          : round->problem));
            return;
        }
        std::stable_sort(round->hits.begin(), round->hits.end(),
                         [](const AgentPlayHit &left, const AgentPlayHit &right) {
                             return left.downloads > right.downloads;
                         });
        QList<AgentPlayHit> kept;
        QList<QStringList> alsoOn;
        QHash<QString, int> seen;
        for (const AgentPlayHit &hit : std::as_const(round->hits)) {
            const QString title = normalizedTitle(hit.title);
            // 没标题的（接口没给）按项目 id 各算一条，别把两家不相干的东西并在一起。
            const QString key = title.isEmpty()
                                    ? hit.source + QLatin1Char('|') + hit.projectId
                                    : title;
            const auto found = seen.constFind(key);
            if (found != seen.constEnd()) {
                if (!alsoOn[found.value()].contains(hit.source)) {
                    alsoOn[found.value()].append(hit.source);
                }
                continue;
            }
            seen.insert(key, int(kept.size()));
            kept.append(hit);
            alsoOn.append(QStringList());
        }
        QJsonArray array;
        for (int i = 0; i < kept.size(); ++i) {
            const AgentPlayHit &hit = kept.at(i);
            // 装这个整合包时实例图标用这条 hit 的图标（方案 §1 #13），地址不出这一层。
            // 被 `limit` 截掉的也记：模型看过前几条之后照样可能装更后面那条。
            if (!hit.iconId.isEmpty()) {
                m_hitIcons.insert(hit.source + QLatin1Char('|') + hit.projectId, hit.iconId);
            }
            if (i >= limit) continue;
            QJsonObject row{
                {QStringLiteral("source"), hit.source},
                {QStringLiteral("projectId"), hit.projectId},
                {QStringLiteral("title"), hit.title},
                {QStringLiteral("summary"), hit.summary},
                {QStringLiteral("downloads"), double(hit.downloads)},
                {QStringLiteral("gameVersions"), jsonArray(hit.gameVersions)},
                {QStringLiteral("loaders"), jsonArray(hit.loaders)},
            };
            // 两家的搜索结果撞上时，被并掉的那一家照实写出来，模型才知道两边都有。
            if (!alsoOn.at(i).isEmpty()) {
                row.insert(QStringLiteral("alsoOn"), jsonArray(alsoOn.at(i)));
            }
            array.append(row);
        }
        AgentToolResult out;
        out.status = AgentToolResult::Status::Ok;
        out.summary =
            array.isEmpty()
                ? QCoreApplication::translate("AgentPlayToolEngine", "没有搜到整合包。")
                : round->failed.isEmpty()
                      ? QCoreApplication::translate("AgentPlayToolEngine", "搜到 %1 个整合包。").arg(array.size())
                      : QCoreApplication::translate("AgentPlayToolEngine",
                                                    "搜到 %1 个整合包（有一个来源没有取到）。")
                            .arg(array.size());
        out.data = QJsonObject{{QStringLiteral("hits"), array}};
        if (!round->failed.isEmpty()) {
            out.data.insert(QStringLiteral("partial"), jsonArray(round->failed));
        }
        m_searchCache.insert(cacheKey, out);
        deliver(call, out);
    };

    m_async.insert(call.id, call);
    QString problem;
    for (const QString &source : sources) {
        ++round->started;
        ++round->pending;
        const bool began = m_host->searchModpacks(
            query, minecraftVersion, loader, source, limit,
            [round, finish, sourceCount](const QList<AgentPlayHit> &hits) {
                round->hits.append(hits);
                --round->pending;
                // 宿主可以在 `invoke()` 的栈里就回调，所以"都回来了"要看两件事：这一轮
                // 该起几家都起过了（`started`），并且没有还在飞的。
                if (round->pending == 0 && round->started == sourceCount) finish();
            },
            &problem);
        if (began) continue;
        --round->pending;
        round->failed.append(source);
        if (round->problem.isEmpty()) round->problem = problem;
        if (round->pending == 0 && round->started == sourceCount) finish();
    }
    if (!round->delivered && round->pending == 0 && round->started == sourceCount) finish();
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在搜索整合包…");
    return result;
}

AgentToolResult AgentPlayToolEngine::handleModpackVersions(const Agent::ToolCall &call) {
    const QString source = call.arguments.value(QStringLiteral("source")).toString();
    const QString projectId = call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
    if (source.isEmpty() || projectId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "缺 source 或 projectId。"));
    }
    const QString minecraftVersion =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    m_async.insert(call.id, call);
    QString problem;
    const bool started = m_host->modpackVersions(
        source, projectId, minecraftVersion,
        [this, call](const QList<AgentPlayVersionEntry> &versions) {
            const int count = qMin(versions.size(), kMaxModpackVersions);
            QJsonArray array;
            for (int i = 0; i < count; ++i) {
                const AgentPlayVersionEntry &entry = versions.at(i);
                array.append(QJsonObject{
                    {QStringLiteral("versionId"), entry.versionId},
                    {QStringLiteral("name"), entry.name},
                    {QStringLiteral("versionNumber"), entry.versionNumber},
                    {QStringLiteral("gameVersions"), jsonArray(entry.gameVersions)},
                    {QStringLiteral("loaders"), jsonArray(entry.loaders)},
                    {QStringLiteral("fileSize"), double(entry.fileSize)},
                    {QStringLiteral("published"), entry.published},
                });
            }
            AgentToolResult out;
            out.status = AgentToolResult::Status::Ok;
            out.summary = QCoreApplication::translate("AgentPlayToolEngine", "%1 个版本%2。")
                              .arg(versions.size())
                              .arg(versions.size() > count ? QCoreApplication::translate("AgentPlayToolEngine", "，列出前 %1 个").arg(count) : QString());
            // `total` 是截断前的条数（见 play.gameVersions）。
            out.data = QJsonObject{{QStringLiteral("versions"), array},
                                   {QStringLiteral("total"), int(versions.size())},
                                   {QStringLiteral("truncated"), versions.size() > count}};
            deliver(call, out);
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "版本列表没有取到。") : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在读整合包版本…");
    return result;
}

AgentToolResult AgentPlayToolEngine::handleInstall(const Agent::ToolCall &call) {
    // 先校验：不合格直接报错、不弹审批卡（方案 P11）。校验本身可能是异步的（装 Fabric 时
    // 要先查一次 Fabric API 的版本列表），所以结果一律经 sink 交回。
    m_async.insert(call.id, call);
    QString problem;
    const bool started = m_host->validateInstall(
        call.arguments,
        [this, call](bool ok, const QJsonObject &rows) {
            if (!ok) {
                const QString message = rows.value(QStringLiteral("error")).toString();
                AgentToolResult result = errorResult(
                    Agent::ErrorKind::ToolError,
                    message.isEmpty()
                        ? QCoreApplication::translate("AgentPlayToolEngine", "安装参数不合法。")
                        : message);
                result.data = rows;
                deliver(call, result);
                return;
            }
            deliver(call, approvalResult(call, rows));
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "安装校验没有开始。")
                                             : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在核对安装参数…");
    return result;
}

AgentToolResult AgentPlayToolEngine::platformQueryApproval(const Agent::ToolCall &call) {
    const bool isSearch = call.name == QStringLiteral("play.searchModpacks");
    PendingInstall pending;
    pending.kind =
        isSearch ? PendingInstall::Kind::SearchModpacks : PendingInstall::Kind::ModpackVersions;
    pending.call = call;
    pending.arguments = call.arguments;
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pending.insert(approvalId, pending);
    const QString displayName =
        isSearch ? QCoreApplication::translate("AgentPlayToolEngine", "搜索整合包")
                 : QCoreApplication::translate("AgentPlayToolEngine", "查看整合包版本");
    const QString summary =
        isSearch
            ? QCoreApplication::translate("AgentPlayToolEngine", "向平台搜索整合包：%1")
                  .arg(call.arguments.value(QStringLiteral("query")).toString().trimmed())
            : QCoreApplication::translate("AgentPlayToolEngine", "向平台查询整合包版本：%1")
                  .arg(call.arguments.value(QStringLiteral("projectId")).toString().trimmed());
    QJsonObject request = AgentApprovalPolicy::request(
        call.name, displayName, QString(), summary, QString(), QString(),
        QCoreApplication::translate("AgentPlayToolEngine", "只做平台只读查询，不修改本地文件。"),
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("platform-query")},
                    {QStringLiteral("decision"), QStringLiteral("confirm")},
                    {QStringLiteral("reason"),
                     QCoreApplication::translate("AgentPlayToolEngine", "向整合包平台发起查询")},
                    {QStringLiteral("redactionHits"), 0}},
        m_strictEgress);
    request.insert(QStringLiteral("approvalId"), approvalId);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

AgentToolResult AgentPlayToolEngine::approvalResult(const Agent::ToolCall &call,
                                                    const QJsonObject &rows) {
    AgentApprovalPolicy::Context policyContext;
    policyContext.permissionMode = m_permissionMode;
    policyContext.strictEgress = m_strictEgress;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
    }
    PendingInstall pending;
    pending.call = call;
    pending.arguments = call.arguments;
    pending.instanceName = rows.value(QStringLiteral("instanceName")).toString();
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pending.insert(approvalId, pending);

    // 审批卡的数据整块交出去，键照方案 §1 #7 那张表：卡片只在有 `play` 对象时才进
    // play 技能（带标签的行），`preview` 与 `rows` 不再发。没有的行不写。
    QJsonObject play;
    const auto copyText = [&rows, &play](const QString &key) {
        const QString value = rows.value(key).toString();
        if (!value.isEmpty()) play.insert(key, value);
    };
    copyText(QStringLiteral("instanceName"));
    copyText(QStringLiteral("minecraftVersion"));
    copyText(QStringLiteral("modpack"));
    copyText(QStringLiteral("modpackVersion"));
    copyText(QStringLiteral("source"));
    copyText(QStringLiteral("java"));
    copyText(QStringLiteral("account"));
    // 加载器：宿主给 `{type, version}`（`type` 是显示名）。老样子只给一串字时按 `type` 用。
    const QJsonValue loader = rows.value(QStringLiteral("loader"));
    if (loader.isObject()) {
        play.insert(QStringLiteral("loader"), loader.toObject());
    } else if (loader.isString() && !loader.toString().trimmed().isEmpty()) {
        play.insert(QStringLiteral("loader"),
                    QJsonObject{{QStringLiteral("type"), loader.toString().trimmed()},
                                {QStringLiteral("version"), QString()}});
    }
    // 下载大小按字节数给，卡片自己格式化（方案 §1 #7：不再给「196.3 MB」这种串）。
    const QJsonValue size = rows.value(QStringLiteral("downloadSize"));
    if (size.isDouble() && size.toDouble() > 0) {
        play.insert(QStringLiteral("downloadSize"), size.toDouble());
    }

    const QString summary = QCoreApplication::translate("AgentPlayToolEngine", "安装「%1」并启动。").arg(pending.instanceName);
    QJsonObject request = AgentApprovalPolicy::request(
        call.name, QCoreApplication::translate("AgentPlayToolEngine", "安装并启动"), pending.instanceName, summary,
        QString(), QString(), QCoreApplication::translate("AgentPlayToolEngine", "安装由下载队列执行，完成后自动启动。"),
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                    {QStringLiteral("decision"), QStringLiteral("auto")},
                    {QStringLiteral("reason"), QCoreApplication::translate("AgentPlayToolEngine", "安装只写本机目录")},
                    {QStringLiteral("redactionHits"), 0}});
    request.insert(QStringLiteral("approvalId"), approvalId);
    // 两个可选字段：卡片有值就用它，没有就沿用「允许本次」「拒绝」（方案 §6.2）。
    request.insert(QStringLiteral("approveText"), QCoreApplication::translate("AgentPlayToolEngine", "安装并启动"));
    request.insert(QStringLiteral("denyText"), QCoreApplication::translate("AgentPlayToolEngine", "取消"));
    request.insert(QStringLiteral("play"), play);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    return result;
}

QString AgentPlayToolEngine::platformSessionKey() const {
    // 没接会话标识（测试里直接摆引擎）时不给会话放行：键为空 = 不记也不认。
    const QString sessionId = m_sessionKey ? m_sessionKey() : QString();
    if (sessionId.isEmpty()) return {};
    return sessionId;
}

AgentToolResult AgentPlayToolEngine::resolveSessionApproval(const QString &approvalId) {
    const auto it = m_pending.constFind(approvalId);
    const QString key = platformSessionKey();
    if (it != m_pending.constEnd() && !m_strictEgress && !key.isEmpty() &&
        (it->kind == PendingInstall::Kind::SearchModpacks ||
         it->kind == PendingInstall::Kind::ModpackVersions)) {
        m_platformApproved.insert(key);
    }
    return resolveApproval(approvalId, true);
}

AgentToolResult AgentPlayToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_pending.contains(approvalId)) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "审批请求已失效。"));
    }
    const PendingInstall pending = m_pending.take(approvalId);
    if (!approved) {
        AgentToolResult result = errorResult(
            Agent::ErrorKind::ApprovalDenied,
            pending.kind == PendingInstall::Kind::Install
                ? QCoreApplication::translate("AgentPlayToolEngine", "用户拒绝了本次安装。")
                : QCoreApplication::translate("AgentPlayToolEngine", "用户拒绝了本次查询。"));
        result.data = QJsonObject{{QStringLiteral("denied"), true}};
        return result;
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentPlayToolEngine", "启动游戏宿主未接入。"));
    }
    if (pending.kind == PendingInstall::Kind::SearchModpacks) {
        return handleSearchModpacks(pending.call);
    }
    if (pending.kind == PendingInstall::Kind::ModpackVersions) {
        return handleModpackVersions(pending.call);
    }
    const Agent::ToolCall call = pending.call;
    m_async.insert(call.id, call);
    // 装整合包时把搜到的那条 hit 的图标钥匙带上：实例图标直接用项目 logo（方案 §1 #13）。
    QString iconId;
    if (call.arguments.value(QStringLiteral("kind")).toString() == QLatin1String("modpack")) {
        const QJsonObject modpack = call.arguments.value(QStringLiteral("modpack")).toObject();
        iconId = m_hitIcons.value(modpack.value(QStringLiteral("source")).toString() +
                                 QLatin1Char('|') +
                                 modpack.value(QStringLiteral("projectId")).toString());
    }
    QString problem;
    const bool started = m_host->install(
        pending.arguments, iconId,
        [this, call](const QJsonObject &result) {
            AgentToolResult out;
            const QString failReason = result.value(QStringLiteral("error")).toString();
            if (!failReason.isEmpty() || !result.value(QStringLiteral("queued")).toBool()) {
                out.status = AgentToolResult::Status::Error;
                out.summary = failReason.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "安装没有排队。") : failReason;
                out.error.kind = Agent::ErrorKind::ToolError;
                out.error.message = out.summary;
            } else {
                out.status = AgentToolResult::Status::Ok;
                out.summary = QCoreApplication::translate("AgentPlayToolEngine", "已开始安装，完成后自动启动。");
            }
            out.data = result;
            // 装完就启动由启动器自己接上（`PlayAfterInstall`）：排队成功这一轮到此为止，
            // 别再叫模型调 `play.launch`（#317 E3）。
            if (out.status == AgentToolResult::Status::Ok) {
                out.data.insert(QStringLiteral("next"), QStringLiteral("end_turn"));
            }
            deliver(call, out);
        },
        &problem);
    if (!started) {
        m_async.remove(call.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           problem.isEmpty() ? QCoreApplication::translate("AgentPlayToolEngine", "安装没有开始。") : problem);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentPlayToolEngine", "正在排队安装…");
    return result;
}

void AgentPlayToolEngine::cancelPending() {
    m_pending.clear();
    const QList<Agent::ToolCall> calls = m_async.values();
    m_async.clear();
    if (!m_sink) return;
    for (const Agent::ToolCall &call : calls) {
        const AgentToolResult out =
            errorResult(Agent::ErrorKind::Cancelled, QCoreApplication::translate("AgentPlayToolEngine", "本次启动游戏操作已取消。"));
        m_sink(call, out);
    }
}
