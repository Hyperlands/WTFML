/**
 * @file AgentLauncherToolsLoader.cpp
 * @brief `AgentLauncherTools` 的加载器查询、安装、切换与回滚（见 .hpp）。
 *
 * 查询只认宿主给出的版本与状态；安装是独立的版本目录；切换只改实例 json 的
 * `inheritsFrom`，先存可校验快照；回滚只恢复那一份 json，共享目录一律保留。
 */

#include "AgentLauncherTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentLoaderInstall.hpp"
#include "AgentLoaderTransaction.hpp"

#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

AgentApprovalPolicy::Context policyContext(const AgentToolContext &context, bool strictEgress) {
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = strictEgress;
    policy.permissionMode = context.permissionMode;
    policy.checkPreconditions = false;
    return policy;
}

}  // namespace

AgentToolResult AgentLauncherTools::handleLoaderListVersions(const Agent::ToolCall &call,
                                                               const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString loader = call.arguments.value(QStringLiteral("loader")).toString();
    const QString minecraftVersion =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString();
    QStringList versions;
    QList<bool> stable;
    QString problem;
    if (!m_host->loaderVersions(context.instanceId, loader, minecraftVersion, &versions, &stable,
                                &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    QJsonArray array;
    for (int i = 0; i < versions.size(); ++i) {
        array.append(QJsonObject{{QStringLiteral("version"), versions.at(i)},
                                 {QStringLiteral("stable"), stable.value(i, false)}});
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.listVersions"),
                QStringLiteral("%1 loader version(s)").arg(versions.size()));
    const QString newest = versions.isEmpty() ? QString() : versions.constFirst();
    const QJsonObject data{{QStringLiteral("count"), int(versions.size())},
                           {QStringLiteral("newest"), newest},
                           {QStringLiteral("versions"), array},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "加载器版本列表"),
                       QCoreApplication::translate("AgentLauncherTools",
                                                   "共 %1 个可用加载器版本，最新为 %2")
                           .arg(versions.size())
                           .arg(newest),
                       newest, data);
}

AgentToolResult AgentLauncherTools::handleLoaderInspect(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    // 实例那一栏先摆出来：模型问"这个实例到底是什么版本、什么加载器"时，一个接口答完，
    // 不必再去拼 instance.context 与别的工具。版本来源与冲突一起给，缺的时候不静默。
    QJsonObject data;
    AgentDiagnosticProjection::InstanceFacts facts;
    QString problem;
    if (!m_host->instanceFacts(context.instanceId, &facts, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    data = facts.toJson();
    if (data.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "实例不存在，或无法读取其版本信息。"),
                           QStringLiteral("not_found"));
    }
    // 显式传版本时用它查；没传就用实例自己的（它能解析出来才有得查）。
    const QString explicitGame =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    const QString targetGame = explicitGame.isEmpty()
                                   ? data.value(QStringLiteral("minecraftVersion")).toString()
                                   : explicitGame;
    data.insert(QStringLiteral("queriedMinecraftVersion"), targetGame);
    data.insert(QStringLiteral("minecraftVersionExplicit"), !explicitGame.isEmpty());
    data.insert(QStringLiteral("canInstall"), false);
    data.insert(QStringLiteral("requiredCapability"), QStringLiteral("loader.install"));

    // 版本认不出来或来源互相矛盾：报明确原因，不拿猜的版本去查列表（那会得到
    // 「这个版本没有可用版本」的假结论，模型接着就会去猜版本号）。
    if (targetGame.isEmpty() || data.contains(QStringLiteral("versionConflicts"))) {
        data.insert(QStringLiteral("available"), false);
        data.insert(QStringLiteral("note"),
                    data.contains(QStringLiteral("versionConflicts"))
                        ? QStringLiteral("实例的 Minecraft 版本来源互相矛盾，停止比对加载器版本。")  // i18n-ignore
                        : QStringLiteral("认不出这个实例的 Minecraft 版本，无法比对加载器版本。")  // i18n-ignore
        );
        return deliverRead(
            context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
            QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
            QCoreApplication::translate("AgentLauncherTools", "加载器升级检查"),
            data.value(QStringLiteral("note")).toString(), targetGame, data);
    }

    QStringList versions;
    QList<bool> stable;
    if (!m_host->loaderVersions(context.instanceId, QString(), explicitGame, &versions, &stable,
                                &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString wanted = call.arguments.value(QStringLiteral("targetVersion")).toString().trimmed();
    const QString target = wanted.isEmpty() ? (versions.isEmpty() ? QString() : versions.constFirst())
                                            : wanted;
    const bool available = versions.contains(target);
    // 版本号比较只用来回答"是不是比现在新"，判据是索引位置（列表新到旧），不做字符串大小比较。
    data.insert(QStringLiteral("targetVersion"), target);
    data.insert(QStringLiteral("available"), available);
    data.insert(QStringLiteral("candidateCount"), int(versions.size()));
    data.insert(QStringLiteral("note"),
                QStringLiteral("本会话只读：能查、能比，装/回滚要走启动器自己的安装流程。"));  // i18n-ignore
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.inspect"),
                QStringLiteral("target %1 available=%2")
                    .arg(target)
                    .arg(available ? QStringLiteral("yes") : QStringLiteral("no")));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "加载器升级检查"),
                       available
                           ? QCoreApplication::translate("AgentLauncherTools",
                                                         "加载器 %1 在可用列表中，可以安装")
                                 .arg(target)
                           : QCoreApplication::translate("AgentLauncherTools",
                                                         "加载器 %1 不在可用列表中")
                                 .arg(target),
                       target, data);
}

AgentToolResult AgentLauncherTools::handleLoaderInstall(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString version =
        call.arguments.value(QStringLiteral("loaderVersion")).toString().trimmed();
    if (version.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "要装哪个加载器版本？先用 loader.listVersions 查。"),
                           QStringLiteral("invalid_arguments"));
    }
    QString loaderKind = call.arguments.value(QStringLiteral("loader")).toString().trimmed();
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (loaderKind.isEmpty()) loaderKind = status.value(QStringLiteral("loaderType")).toString();
    const QString minecraftVersion = status.value(QStringLiteral("minecraftVersion")).toString();
    if (minecraftVersion.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate(
                               "AgentLauncherTools",
                               "无法识别此实例的 Minecraft 版本，不能安装加载器。"),
                           QStringLiteral("missing_required_context"));
    }
    // 先确认这个版本真的在可用列表里：装一个不存在的版本只会得到一句安装器报错。
    QStringList versions;
    QList<bool> stable;
    if (!m_host->loaderVersions(context.instanceId, loaderKind, minecraftVersion, &versions,
                                &stable, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (!versions.contains(version)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "%1 不在 %2（Minecraft %3）的可用版本列表中。")
                               .arg(version, loaderKind, minecraftVersion),
                           QStringLiteral("invalid_arguments"));
    }

    Pending pending;
    pending.kind = Pending::Kind::LoaderInstall;
    pending.call = call;
    pending.context = context;
    pending.loaderKind = loaderKind;
    pending.loaderVersion = version;
    pending.minecraftVersion = minecraftVersion;
    pending.egress = writeEgress();
    const QString summary = QCoreApplication::translate(
                                "AgentLauncherTools",
                                "安装 %1 %2（Minecraft %3）：新的独立版本目录，不动现有实例")
                                .arg(loaderKind, version, minecraftVersion);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "安装加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "会写入 versions/ 与共享 libraries/；旧加载器目录保留。"
                                    "Auto-safe 不覆盖这一类操作。"),
        QString(),
        QCoreApplication::translate("AgentLauncherTools", "安装失败不会改动任何实例配置。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleLoaderAttach(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString loaderId = call.arguments.value(QStringLiteral("loaderId")).toString().trimmed();
    if (loaderId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "缺少 loaderId。"),
                           QStringLiteral("invalid_arguments"));
    }
    // 目标目录必须在：没有那份 json 的 id 切过去就是"实例点不动"。
    if (!QFileInfo::exists(AppPaths::versionJsonPath(loaderId))) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "加载器目录 %1 里没有版本 json，"
                                                       "先用 loader.install 装好。")
                               .arg(loaderId),
                           QStringLiteral("not_found"));
    }
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString current = status.value(QStringLiteral("loaderId")).toString();
    if (current == loaderId) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QCoreApplication::translate("AgentLauncherTools",
                                                     "实例已经挂在这个加载器上，无需切换。");
        result.data = QJsonObject{{QStringLiteral("loaderId"), loaderId},
                                  {QStringLiteral("changed"), false}};
        return result;
    }
    Pending pending;
    pending.kind = Pending::Kind::LoaderAttach;
    pending.call = call;
    pending.context = context;
    pending.loaderId = loaderId;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "把实例切到加载器 %1（现在挂在 %2 上）")
            .arg(loaderId,
                 current.isEmpty() ? QCoreApplication::translate("AgentLauncherTools", "原版")
                                   : current);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "切换实例加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "只改实例那一份版本 json 的 inheritsFrom；改之前先存可校验快照，"
                                    "旧加载器目录与 libraries 都保留。"),
        QString(),
        QCoreApplication::translate("AgentLauncherTools", "快照存好并校验通过之后才会动文件。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleLoaderVerify(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString expect =
        call.arguments.value(QStringLiteral("expectLoaderVersion")).toString().trimmed();
    QJsonObject data = status;
    if (!expect.isEmpty()) {
        const QString actual = status.value(QStringLiteral("loaderVersion")).toString();
        data.insert(QStringLiteral("expectLoaderVersion"), expect);
        data.insert(QStringLiteral("matches"),
                    !actual.isEmpty() && actual.compare(expect, Qt::CaseInsensitive) == 0);
        if (actual.isEmpty()) {
            data.insert(QStringLiteral("note"),
                        QCoreApplication::translate("AgentLauncherTools",
                                                    "读不到加载器版本（实例没有 wtfml.meta），"
                                                    "只能按目录名核对。"));
        }
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.verify"),
                QStringLiteral("loaderId=%1")
                    .arg(status.value(QStringLiteral("loaderId")).toString()));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString loaderId = status.value(QStringLiteral("loaderId")).toString();
    const bool reachable = status.value(QStringLiteral("loaderDirExists")).toBool();
    return deliverRead(
        context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
        QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
        QCoreApplication::translate("AgentLauncherTools", "加载器状态"),
        reachable ? QCoreApplication::translate("AgentLauncherTools", "加载器目录在：%1").arg(loaderId)
                  : QCoreApplication::translate("AgentLauncherTools",
                                                "实例没有可用的加载器目录（原版或目录丢失）"),
        loaderId, data);
}

AgentToolResult AgentLauncherTools::handleLoaderRollback(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString wanted = call.arguments.value(QStringLiteral("recordId")).toString().trimmed();
    const AgentLoaderTransaction::Record record =
        wanted.isEmpty() ? AgentLoaderTransaction::latestForInstance(context.instanceId)
                         : AgentLoaderTransaction::load(wanted);
    if (record.id.isEmpty() || record.instanceId != context.instanceId) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "这个实例没有可回滚的加载器改动。"),
                           QStringLiteral("not_found"));
    }
    Pending pending;
    pending.kind = Pending::Kind::LoaderRollback;
    pending.call = call;
    pending.context = context;
    pending.recordId = record.id;
    pending.loaderId = record.newLoaderId;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "把实例 json 恢复成切换之前（%1 → %2）")
            .arg(record.newLoaderId,
                 record.oldLoaderId.isEmpty()
                     ? QCoreApplication::translate("AgentLauncherTools", "原版")
                     : record.oldLoaderId);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "回滚加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "只恢复那一份版本 json；新装的加载器目录、libraries、"
                                    "存档与模组都不动。"),
        QString(), QString(), pending.egress);
}

bool AgentLauncherTools::attachLoaderToInstance(const Pending &pending,
                                                AgentToolResult *result, QString *problem) {
    const QString relative =
        QStringLiteral("versions/%1/%1.json").arg(pending.context.instanceId);
    const QString path = AppPaths::minecraftDir() + QLatin1Char('/') + relative;
    QFile file(path);
    const bool existed = file.open(QIODevice::ReadOnly);
    const QByteArray original = existed ? file.readAll() : QByteArray();
    if (existed) file.close();
    QString oldLoaderId;
    if (existed) {
        oldLoaderId = QJsonDocument::fromJson(original)
                          .object()
                          .value(QStringLiteral("inheritsFrom"))
                          .toString();
    }
    // ① 先存快照并回读核对：这一步失败就一行都不改。
    AgentLoaderTransaction::Record record;
    QString prepareProblem;
    if (!AgentLoaderTransaction::prepare(pending.context.instanceId, relative, original, existed,
                                         oldLoaderId, pending.loaderId, &record,
                                         &prepareProblem)) {
        if (problem != nullptr) *problem = prepareProblem;
        return false;
    }
    // ② 再原子改这一份 json（保留其它字段，只改 id / inheritsFrom）。
    QJsonObject json = existed ? QJsonDocument::fromJson(original).object() : QJsonObject{};
    json.insert(QStringLiteral("id"), pending.context.instanceId);
    json.insert(QStringLiteral("inheritsFrom"), pending.loaderId);
    if (!json.contains(QStringLiteral("type"))) {
        json.insert(QStringLiteral("type"), QStringLiteral("release"));
    }
    QDir().mkpath(AppPaths::versionDir(pending.context.instanceId));
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly) ||
        out.write(QJsonDocument(json).toJson(QJsonDocument::Indented)) < 0 || !out.commit()) {
        AgentLoaderTransaction::setState(record.id, QStringLiteral("failed"), out.errorString(),
                                         nullptr);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools",
                                                   "写实例 json 失败：%1").arg(out.errorString());
        }
        return false;
    }
    AgentLoaderTransaction::setState(record.id, QStringLiteral("applied"), QString(), nullptr);
    // ③ 回读核对：写进去的 inheritsFrom 必须就是目标。
    QFile check(path);
    const QString written =
        check.open(QIODevice::ReadOnly)
            ? QJsonDocument::fromJson(check.readAll())
                  .object()
                  .value(QStringLiteral("inheritsFrom"))
                  .toString()
            : QString();
    if (written != pending.loaderId) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools",
                                                   "写入后回读不一致（%1），记录 %2")
                           .arg(written, record.id);
        }
        return false;
    }
    if (result != nullptr) {
        result->status = AgentToolResult::Status::Ok;
        result->summary = QCoreApplication::translate("AgentLauncherTools",
                                                      "已切到加载器 %1（快照 %2）")
                              .arg(pending.loaderId, record.id);
        result->data = QJsonObject{{QStringLiteral("loaderId"), pending.loaderId},
                                   {QStringLiteral("previousLoaderId"), oldLoaderId},
                                   {QStringLiteral("recordId"), record.id},
                                   {QStringLiteral("changed"), true}};
    }
    return true;
}
