/**
 * @file AgentLauncherToolsResources.cpp
 * @brief `resources.search` / `resources.install`（#283 D2-3，见 .hpp）。
 *
 * 两个工具都不收实例 id：宿主按会话锁认实例。安装的第一段（解析）在宿主里跑，plan 含下载
 * 地址、只留在宿主；这里拿到 token 出卡，批准后按 token 让宿主接着下载。
 */

#include "AgentLauncherTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentRepairTransaction.hpp"

#include "download/ResourceCatalog.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QSet>
#include <algorithm>
#include <QStringList>

#include <memory>

using namespace AgentLauncherToolsInternals;

namespace {

QJsonObject kindField() {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("string")},
        {QStringLiteral("enum"), QJsonArray::fromStringList({QStringLiteral("mod"),
                                                             QStringLiteral("resourcepack"),
                                                             QStringLiteral("shader")})}};
}

QJsonObject sourceField() {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("string")},
        {QStringLiteral("enum"), QJsonArray::fromStringList({QStringLiteral("modrinth"),
                                                             QStringLiteral("curseforge")})}};
}

QJsonObject searchSourceField() {
    return QJsonObject{
        {QStringLiteral("type"), QStringLiteral("string")},
        {QStringLiteral("enum"), QJsonArray::fromStringList({QStringLiteral("modrinth"),
                                                             QStringLiteral("curseforge"),
                                                             QStringLiteral("all")})}};
}

QString normalizedTitle(const QString &title) {
    QString out;
    out.reserve(title.size());
    for (const QChar ch : title) {
        if (ch.isLetterOrNumber()) out.append(ch.toLower());
    }
    return out;
}

QString sourceDisplayName(const QString &key) {
    return key == QLatin1String("curseforge") ? QStringLiteral("CurseForge")
                                              : QStringLiteral("Modrinth");
}

AgentToolSpec resourceSpec(const QString &name, const QString &displayName,
                           const QString &description, AgentRisk risk,
                           const QJsonObject &schema,
                           const QMap<QString, QString> &argAliases = {}) {
    AgentToolSpec out{name, displayName, description, risk, schema};
    out.argAliases = argAliases;
    return out;
}

/// §3.1 那三个类型名（`ResourceCatalog::kindLabel()` 的光影叫「光影包」，卡片上要「光影」）。
QString resourceKindLabel(ResourceCatalog::Kind kind) {
    switch (kind) {
    case ResourceCatalog::Kind::Mod:
        return QCoreApplication::translate("AgentLauncherTools", "模组");
    case ResourceCatalog::Kind::ResourcePack:
        return QCoreApplication::translate("AgentLauncherTools", "资源包");
    case ResourceCatalog::Kind::Shader:
        return QCoreApplication::translate("AgentLauncherTools", "光影");
    default:
        return QString();
    }
}

bool kindFromKey(const QString &key, ResourceCatalog::Kind *kind) {
    if (kind == nullptr) return false;
    if (key == QStringLiteral("mod")) {
        *kind = ResourceCatalog::Kind::Mod;
        return true;
    }
    if (key == QStringLiteral("resourcepack")) {
        *kind = ResourceCatalog::Kind::ResourcePack;
        return true;
    }
    if (key == QStringLiteral("shader")) {
        *kind = ResourceCatalog::Kind::Shader;
        return true;
    }
    return false;
}

QString dependenciesText(const QList<AgentHostResourceDependency> &dependencies) {
    QStringList parts;
    const int shown = qMin(int(dependencies.size()), 5);
    for (int i = 0; i < shown; ++i) {
        const AgentHostResourceDependency &row = dependencies.at(i);
        QString text = row.title.trimmed();
        if (!row.versionNumber.trimmed().isEmpty()) {
            text += QLatin1Char(' ') + row.versionNumber.trimmed();
        }
        parts.append(text.trimmed());
    }
    QString result = parts.join(QCoreApplication::translate("AgentLauncherTools", "、"));
    if (dependencies.size() > shown) {
        result += QCoreApplication::translate("AgentLauncherTools", "…等 %1 个")
                      .arg(dependencies.size());
    }
    return result;
}

QJsonObject installEgress() {
    return QJsonObject{
        {QStringLiteral("kind"), QStringLiteral("local")},
        {QStringLiteral("decision"), QStringLiteral("auto")},
        {QStringLiteral("reason"),
         QCoreApplication::translate("AgentLauncherTools", "安装只写本机目录")},
        {QStringLiteral("redactionHits"), 0}};
}

/**
 * 这次安装能不能直写原实例：不能时回拒绝理由（空 = 可以）。
 *
 * `resources.install` 没有 `workspaceId`，装下去就是改原实例。修复事务开着时它绕开事务与
 * `repair.diff`、不能整体回滚，模型装完才发现装错了只能另开一轮事务去禁用旧的（#299）。
 * 崩溃处置里装缺失前置本来就该走事务：活动事务那条判断已经挡住了事务内的直装，
 * 不再按技能 id 另判一道（#317 E3 去模式）。
 */
QString directInstallRefusal(const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) return {};  // 宿主那边按会话锁判，这里不重复报
    AgentRepairTransactionStore transactions;
    AgentRepairTransactionRecord active;
    QString problem;
    if (transactions.activeForInstance(context.instanceId, &active, &problem)) {
        return QCoreApplication::translate(
                   "AgentLauncherTools",
                   "修复事务 %1 进行中，不能直接往原实例装资源。"
                   "请在事务里用 mods.installFix 并带 workspaceId。")
            .arg(active.id);
    }
    return {};
}

/// 宿主那边"实例正在修复"用的是它自己的码（`transaction_active`）；给模型的必须是标准码
/// `transaction_conflict`，否则 `AgentToolError` 归到 `unknown`，一句可自纠的错变成封口。
QString standardErrorCode(const QString &code) {
    if (code == QStringLiteral("transaction_active")) return QStringLiteral("transaction_conflict");
    return code;
}

/// 宿主直接回 false 时的失败结果（同一个错误码口径）。
AgentToolResult hostFailure(const QString &problem, const QString &errorCode) {
    AgentToolResult out;
    out.status = AgentToolResult::Status::Error;
    out.summary = problem;
    out.error.kind = Agent::ErrorKind::ToolError;
    out.error.message = problem;
    out.data = QJsonObject{{QStringLiteral("errorCode"), standardErrorCode(errorCode)}};
    return out;
}

AgentToolResult installResult(const AgentHostResourceInstallResult &result) {
    QJsonArray files;
    for (const QString &path : result.files) files.append(path);
    QJsonArray skipped;
    for (const QString &path : result.skippedFiles) skipped.append(path);
    QJsonArray dependencies;
    for (const AgentHostResourceDependency &row : result.dependencies) {
        dependencies.append(QJsonObject{{QStringLiteral("name"), row.title},
                                        {QStringLiteral("version"), row.versionNumber}});
    }

    QString summary;
    AgentToolResult out;
    if (!result.ok) {
        if (result.cancelled) {
            summary = QCoreApplication::translate("AgentLauncherTools", "安装已取消。");
        } else {
            const QString why = result.error.isEmpty()
                                    ? QCoreApplication::translate("AgentLauncherTools",
                                                                  "文件下载失败。")
                                    : result.error;
            summary = why + QCoreApplication::translate("AgentLauncherTools",
                                                        "未留下任何文件。");
        }
        out = AgentToolResult{};
        out.status = AgentToolResult::Status::Error;
        out.summary = summary;
        out.error.kind = Agent::ErrorKind::ToolError;
        out.error.message = summary;
        out.data = QJsonObject{{QStringLiteral("errorCode"), standardErrorCode(result.errorCode)},
                               {QStringLiteral("files"), files},
                               {QStringLiteral("dependencies"), dependencies},
                               {QStringLiteral("skippedFiles"), skipped}};
        return out;
    }

    if (!result.backupError.isEmpty()) {
        summary = QCoreApplication::translate(
                      "AgentLauncherTools",
                      "已安装「%1」%2，但未能记录撤销信息（%3）。如需移除，请手动删除：%4")
                      .arg(result.title, result.versionNumber, result.backupError,
                           result.files.join(QCoreApplication::translate("AgentLauncherTools",
                                                                         "、")));
    } else if (result.dependencies.isEmpty()) {
        summary = QCoreApplication::translate(
                      "AgentLauncherTools",
                      "已安装「%1」%2，共 %3 个文件。可在实例设置「备份与操作」页的"
                      "「从快照恢复…」中撤销，也可以让智能体撤销这次安装。")
                      .arg(result.title, result.versionNumber)
                      .arg(result.files.size());
    } else {
        summary = QCoreApplication::translate(
                      "AgentLauncherTools",
                      "已安装「%1」%2 及 %3 个前置，共 %4 个文件。可在实例设置「备份与操作」页的"
                      "「从快照恢复…」中撤销，也可以让智能体撤销这次安装。")
                      .arg(result.title, result.versionNumber)
                      .arg(result.dependencies.size())
                      .arg(result.files.size());
    }
    if (!result.skippedFiles.isEmpty()) {
        summary += QCoreApplication::translate("AgentLauncherTools",
                                               "%1 个同名文件已存在，未重复下载。")
                       .arg(result.skippedFiles.size());
    }
    if (result.needsRestart) {
        summary += QCoreApplication::translate("AgentLauncherTools", "重新启动游戏后生效。");
    }
    out.status = AgentToolResult::Status::Ok;
    out.summary = summary;
    out.data = QJsonObject{{QStringLiteral("backupId"), result.backupId},
                           {QStringLiteral("files"), files},
                           {QStringLiteral("dependencies"), dependencies},
                           {QStringLiteral("skippedFiles"), skipped},
                           {QStringLiteral("title"), result.title},
                           {QStringLiteral("versionNumber"), result.versionNumber},
                           {QStringLiteral("egress"), installEgress()}};
    return out;
}

}  // namespace

QList<AgentToolSpec> AgentLauncherTools::resourceSpecs() {
    QList<AgentToolSpec> list;
    list.append(resourceSpec(
        QStringLiteral("resources.search"),
        QCoreApplication::translate("AgentLauncherTools", "搜索资源"),
        QStringLiteral("按锁定实例的游戏版本与加载器，在 Modrinth/CurseForge 搜模组、资源包或光影"  // i18n-ignore
                       "（不含整合包）；不传 source 时两源都搜并合并，返回项目号、标题、简介、"  // i18n-ignore
                       "下载量与是否已装，不含下载地址。"),  // i18n-ignore
        AgentRisk::NetworkRead,
        QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                    {QStringLiteral("required"),
                     QJsonArray::fromStringList({QStringLiteral("kind"), QStringLiteral("query")})},
                    {QStringLiteral("properties"),
                     QJsonObject{{QStringLiteral("kind"), kindField()},
                                 {QStringLiteral("query"),
                                  QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                              {QStringLiteral("maxLength"), 80}}},
                                 {QStringLiteral("source"), searchSourceField()},
                                 {QStringLiteral("limit"),
                                  QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                              {QStringLiteral("minimum"), 1},
                                              {QStringLiteral("maximum"), 10}}}}},
                    {QStringLiteral("additionalProperties"), false}},
        {{QStringLiteral("maxResults"), QStringLiteral("limit")},
         {QStringLiteral("pageSize"), QStringLiteral("limit")}}));
    list.append(resourceSpec(
        QStringLiteral("resources.install"),
        QCoreApplication::translate("AgentLauncherTools", "安装资源"),
        QStringLiteral("按 projectId 往锁定实例装模组、资源包或光影：自动挑兼容版本并装必需前置；"  // i18n-ignore
                       "只新增文件，不替换已装版本。修复事务进行中会被拒（事务里换版本用 "  // i18n-ignore
                       "mods.installFix）。结果带 backupId，可用 backup.restore 撤销。"),  // i18n-ignore
        AgentRisk::Write,
        QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                    {QStringLiteral("required"),
                     QJsonArray::fromStringList({QStringLiteral("kind"),
                                                 QStringLiteral("projectId")})},
                    {QStringLiteral("properties"),
                     QJsonObject{{QStringLiteral("kind"), kindField()},
                                 {QStringLiteral("projectId"),
                                  QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                              {QStringLiteral("maxLength"), 64}}},
                                 {QStringLiteral("source"), sourceField()},
                                 {QStringLiteral("versionId"),
                                  QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                              {QStringLiteral("maxLength"), 64}}},
                                 {QStringLiteral("installDependencies"),
                                  QJsonObject{{QStringLiteral("type"),
                                               QStringLiteral("boolean")}}}}},
                    {QStringLiteral("additionalProperties"), false}}));
    return list;
}

AgentToolResult AgentLauncherTools::handleResourcesSearch(const Agent::ToolCall &call,
                                                          const AgentToolContext &context) {
    if (context.sessionId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未准备好。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString query = call.arguments.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "搜索词不能为空。"),
                           QStringLiteral("invalid_arguments"));
    }
    const QString requestedSource =
        call.arguments.value(QStringLiteral("source")).toString().trimmed().toLower();
    QStringList sources;
    if (requestedSource.isEmpty() || requestedSource == QStringLiteral("all")) {
        sources = {QStringLiteral("modrinth"), QStringLiteral("curseforge")};
    } else if (requestedSource == QStringLiteral("modrinth") ||
               requestedSource == QStringLiteral("curseforge")) {
        sources = {requestedSource};
    } else {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "source 只收 modrinth、curseforge 或 all。"),
                           QStringLiteral("invalid_arguments"));
    }
    AgentHostResourceSearchRequest baseRequest;
    baseRequest.kind = call.arguments.value(QStringLiteral("kind")).toString();
    baseRequest.query = query;
    baseRequest.limit = qBound(1, call.arguments.value(QStringLiteral("limit")).toInt(5), 10);

    struct SearchRound {
        QList<AgentHostResourceHit> hits;
        QStringList failedSources;
        QStringList problems;
        int started = 0;
        int pending = 0;
        bool delivered = false;
    };
    auto round = std::make_shared<SearchRound>();
    const int sourceCount = int(sources.size());

    const auto finish = [this, call, context, baseRequest, round, sourceCount, sources,
                         alive = m_alive] {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        if (round->delivered) return;
        round->delivered = true;
        if (round->failedSources.size() >= sourceCount) {
            QString problem = round->problems.isEmpty()
                                  ? QCoreApplication::translate("AgentLauncherTools",
                                                                "搜索未能开始。")
                                  : round->problems.constFirst();
            AgentToolResult failure =
                errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("network_error"));
            failure.data.insert(QStringLiteral("failedSources"),
                                QJsonArray::fromStringList(round->failedSources));
            deliver(call, failure);
            return;
        }
        QList<AgentHostResourceHit> sorted = round->hits;
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const AgentHostResourceHit &left, const AgentHostResourceHit &right) {
                             return left.downloads > right.downloads;
                         });
        QList<AgentHostResourceHit> kept;
        QList<QStringList> alsoOn;
        QHash<QString, int> seenTitle;
        QSet<QString> seenSourceProject;
        for (const AgentHostResourceHit &hit : std::as_const(sorted)) {
            const QString sourceProject = hit.source + QLatin1Char('|') + hit.projectId;
            if (seenSourceProject.contains(sourceProject)) continue;
            seenSourceProject.insert(sourceProject);
            const QString title = normalizedTitle(hit.title);
            const QString key = title.isEmpty()
                                    ? hit.source + QLatin1Char('|') + hit.projectId
                                    : title;
            const auto found = seenTitle.constFind(key);
            if (found != seenTitle.constEnd()) {
                if (!alsoOn[found.value()].contains(hit.source)) {
                    alsoOn[found.value()].append(hit.source);
                }
                continue;
            }
            seenTitle.insert(key, int(kept.size()));
            kept.append(hit);
            alsoOn.append(QStringList());
        }
        QJsonArray rows;
        for (int i = 0; i < kept.size() && i < baseRequest.limit; ++i) {
            const AgentHostResourceHit &hit = kept.at(i);
            QJsonObject row{{QStringLiteral("source"), hit.source},
                            {QStringLiteral("projectId"), hit.projectId},
                            {QStringLiteral("title"), hit.title},
                            {QStringLiteral("summary"), hit.summary},
                            {QStringLiteral("downloads"), double(hit.downloads)}};
            if (hit.installedKnown) row.insert(QStringLiteral("installed"), hit.installed);
            if (!hit.clientSide.isEmpty()) row.insert(QStringLiteral("clientSide"), hit.clientSide);
            if (!hit.serverSide.isEmpty()) row.insert(QStringLiteral("serverSide"), hit.serverSide);
            if (!alsoOn.at(i).isEmpty()) {
                row.insert(QStringLiteral("alsoOn"), QJsonArray::fromStringList(alsoOn.at(i)));
            }
            rows.append(row);
        }
        QList<AgentDiagnosticProjection::Evidence> evidence;
        addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("resources.search"),
                    QStringLiteral("%1 result(s)").arg(rows.size()));
        QJsonObject data{{QStringLiteral("count"), int(rows.size())},
                         {QStringLiteral("results"), rows},
                         {QStringLiteral("searchedSources"),
                          QJsonArray::fromStringList(sources)},
                         {QStringLiteral("evidence"), evidenceJson(evidence)}};
        QString summary;
        if (!round->failedSources.isEmpty()) {
            QStringList failedLabels;
            for (const QString &source : round->failedSources) {
                failedLabels.append(sourceDisplayName(source));
            }
            data.insert(QStringLiteral("partial"), true);
            data.insert(QStringLiteral("failedSources"),
                        QJsonArray::fromStringList(round->failedSources));
            summary = QCoreApplication::translate(
                          "AgentLauncherTools", "共 %1 个结果（%2 未返回）。")
                          .arg(rows.size())
                          .arg(failedLabels.join(
                              QCoreApplication::translate("AgentLauncherTools", "、")));
        } else {
            summary = QCoreApplication::translate("AgentLauncherTools", "共 %1 个结果。")
                          .arg(rows.size());
        }
        const AgentToolResult out = deliverRead(
            context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
            QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
            QCoreApplication::translate("AgentLauncherTools", "搜索资源"), summary, QString(),
            data);
        deliver(call, out);
    };

    m_async.insert(call.id, call);
    for (const QString &source : sources) {
        ++round->started;
        ++round->pending;
        AgentHostResourceSearchRequest request = baseRequest;
        request.source = source;
        const auto done = [round, finish, source, sourceCount](const AgentHostResourceSearchResult &result) {
            if (!result.ok) {
                round->failedSources.append(source);
                if (!result.error.isEmpty()) round->problems.append(result.error);
            } else {
                round->hits.append(result.hits);
                if (round->hits.size() > 200) round->hits = round->hits.mid(0, 200);
            }
            --round->pending;
            if (round->pending == 0 && round->started == sourceCount) finish();
        };
        QString problem;
        QString errorCode;
        if (!m_host->searchResources(context.sessionId, request, done, &problem, &errorCode)) {
            --round->pending;
            round->failedSources.append(source);
            if (!problem.isEmpty()) {
                round->problems.append(problem);
            } else if (!errorCode.isEmpty()) {
                round->problems.append(errorCode);
            }
        }
        if (!round->delivered && round->pending == 0 && round->started == sourceCount) finish();
    }
    if (!round->delivered && round->pending == 0 && round->started == sourceCount) finish();
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentLauncherTools", "正在搜索资源…");
    return result;
}

AgentToolResult AgentLauncherTools::handleResourcesInstall(const Agent::ToolCall &call,
                                                           const AgentToolContext &context) {
    if (context.sessionId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未准备好。"),
                           QStringLiteral("missing_required_context"));
    }
    // 出卡前就拦：预览只算文件与大小，装下去才是写原实例。
    const QString refusal = directInstallRefusal(context);
    if (!refusal.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError, refusal,
                           QStringLiteral("transaction_conflict"));
    }
    AgentHostResourceInstallRequest request;
    request.kind = call.arguments.value(QStringLiteral("kind")).toString();
    request.projectId = call.arguments.value(QStringLiteral("projectId")).toString().trimmed();
    request.source = call.arguments.value(QStringLiteral("source")).toString();
    if (request.source.isEmpty()) request.source = QStringLiteral("modrinth");
    request.versionId = call.arguments.value(QStringLiteral("versionId")).toString().trimmed();
    request.installDependencies =
        call.arguments.value(QStringLiteral("installDependencies")).toBool(true);
    if (request.projectId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "缺少项目号。"),
                           QStringLiteral("invalid_arguments"));
    }

    m_async.insert(call.id, call);
    const auto done = [this, call, context, alive = m_alive](
                          const AgentHostResourcePreviewResult &preview) {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        if (!m_async.contains(call.id)) {
            if (preview.ok) m_host->discardResourcePreview(preview.token);
            return;
        }
        if (!preview.ok) {
            AgentToolResult out = errorResult(Agent::ErrorKind::ToolError, preview.error,
                                              preview.errorCode);
            out.data = QJsonObject{{
                QStringLiteral("errorCode"), standardErrorCode(preview.errorCode)}};
            if (!preview.installedFile.isEmpty()) {
                out.data.insert(QStringLiteral("installedFile"), preview.installedFile);
            }
            if (!preview.suggestion.isEmpty()) {
                out.data.insert(QStringLiteral("reason"),
                                preview.error.isEmpty() ? preview.errorCode : preview.error);
                out.data.insert(QStringLiteral("suggestion"), preview.suggestion);
                if (!out.summary.isEmpty() && !out.summary.contains(preview.suggestion)) {
                    out.summary += QLatin1Char(' ') + preview.suggestion;
                }
            }
            if (!preview.unverified.isEmpty()) {
                out.data.insert(QStringLiteral("unverified"),
                                QJsonArray::fromStringList(preview.unverified));
            }
            deliver(call, out);
            return;
        }
        ResourceCatalog::Kind kind = ResourceCatalog::Kind::Mod;
        kindFromKey(preview.kind, &kind);
        ResourceCatalog::Source source = ResourceCatalog::Source::Modrinth;
        ResourceCatalog::sourceFromKey(preview.source, &source);

        QJsonArray rows;
        const auto addRow = [&rows](const QString &key, const QString &label,
                                    const QString &value) {
            if (value.trimmed().isEmpty()) return;
            rows.append(QJsonObject{{QStringLiteral("key"), key},
                                    {QStringLiteral("label"), label},
                                    {QStringLiteral("value"), value}});
        };
        const QString dependencyText = dependenciesText(preview.dependencies);
        addRow(QStringLiteral("kind"),
               QCoreApplication::translate("AgentLauncherTools", "类型"),
               resourceKindLabel(kind));
        addRow(QStringLiteral("version"),
               QCoreApplication::translate("AgentLauncherTools", "版本"), preview.versionNumber);
        addRow(QStringLiteral("dependencies"),
               QCoreApplication::translate("AgentLauncherTools", "前置"), dependencyText);
        addRow(QStringLiteral("size"),
               QCoreApplication::translate("AgentLauncherTools", "下载大小"),
               QLocale().formattedDataSize(preview.totalSize));
        addRow(QStringLiteral("source"),
               QCoreApplication::translate("AgentLauncherTools", "来源"),
               ResourceCatalog::sourceLabel(source));
        if (preview.skippedFileCount > 0) {
            addRow(QStringLiteral("existing"),
                   QCoreApplication::translate("AgentLauncherTools", "已存在"),
                   QCoreApplication::translate("AgentLauncherTools",
                                               "%1 个同名文件，不重复下载")
                       .arg(preview.skippedFileCount));
        }
        QString previewText;
        for (const QJsonValue &value : rows) {
            const QJsonObject row = value.toObject();
            previewText += row.value(QStringLiteral("label")).toString() + QChar(0xFF5C) +
                           row.value(QStringLiteral("value")).toString() + QLatin1Char('\n');
        }
        previewText = previewText.trimmed();

        Pending pending;
        pending.kind = Pending::Kind::ResourceInstall;
        pending.call = call;
        pending.context = context;
        pending.resourceToken = preview.token;
        pending.rows = rows;
        pending.approveText = QCoreApplication::translate("AgentLauncherTools", "安装");
        pending.denyText = QCoreApplication::translate("AgentLauncherTools", "取消");
        pending.egress = installEgress();
        pending.displayName = QCoreApplication::translate("AgentLauncherTools", "安装资源");
        pending.summary = QCoreApplication::translate("AgentLauncherTools",
                                                       "将「%1」%2 安装到「%3」。")
                              .arg(preview.title, preview.versionNumber, context.instanceName);
        pending.preview = previewText;
        const AgentToolResult out = approvalRequired(
            pending, pending.displayName, pending.summary, previewText, QString(),
            QCoreApplication::translate("AgentLauncherTools",
                                        "只新增文件，不覆盖已有文件；安装后可撤销。"), pending.egress);
        deliver(call, out);
    };
    QString problem;
    QString errorCode;
    if (!m_host->previewResourceInstall(context.sessionId, request, done, &problem, &errorCode)) {
        m_async.remove(call.id);
        return hostFailure(problem, errorCode);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentLauncherTools", "正在核对安装内容…");
    return result;
}

AgentToolResult AgentLauncherTools::startResourceInstall(const Pending &pending) {
    // 出卡到批准之间事务可能已经开起来了：批准后才是真的写，这里再拦一次。
    const QString refusal = directInstallRefusal(pending.context);
    if (!refusal.isEmpty()) {
        if (m_host != nullptr) m_host->discardResourcePreview(pending.resourceToken);
        return errorResult(Agent::ErrorKind::ToolError, refusal,
                           QStringLiteral("transaction_conflict"));
    }
    m_async.insert(pending.call.id, pending.call);
    const auto done = [this, call = pending.call, alive = m_alive](
                          const AgentHostResourceInstallResult &result) {
        if (!alive->load()) return;  // 引擎已随关窗销毁
        if (!m_async.contains(call.id)) return;
        deliver(call, installResult(result));
    };
    QString problem;
    QString errorCode;
    if (!m_host->installResource(pending.context.sessionId, pending.resourceToken, done, &problem,
                                 &errorCode)) {
        m_async.remove(pending.call.id);
        return hostFailure(problem, errorCode);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = QCoreApplication::translate("AgentLauncherTools", "正在安装…");
    return result;
}
