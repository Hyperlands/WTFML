/**
 * @file AgentOperationReportToolsTests.cpp
 * @brief 操作报告只读工具：`operations.list` / `operations.report` 的字段、报告 id 校验、
 *        路径不入参、脱敏、超限落 artifact 与审批。
 */

#include "Support.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentOperationReportTools.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentTool.hpp"
#include "operations/OperationReport.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-1");
    call.name = name;
    call.arguments = arguments;
    return call;
}

/// 写一份报告（连同 `<报告>.failure.txt`）；成功回空串，失败回原因。
/// @param reasonPadding 每条未完成项的原因后面再垫多少个字符（把 `failure.txt` 撑过内联上限用）。
QString writeReport(const QString &dataRoot, const QString &id, OperationReport::Kind kind,
                    const QString &instanceId, const QDateTime &startedAt, bool complete,
                    const QString &reason, int entryCount = 3, int reasonPadding = 0) {
    OperationReport::Report report;
    report.id = id;
    report.kind = kind;
    report.title = QStringLiteral("模组适配替换：%1").arg(instanceId);
    report.instanceId = instanceId;
    // 故意带一个本机绝对路径：读出来必须被换成 `<path>`。
    report.targetRoot = QStringLiteral("D:/game/versions/%1").arg(instanceId);
    report.totalFiles = entryCount;
    report.failedFiles = entryCount;
    report.complete = complete;
    report.failureReason = reason;
    report.startedAt = startedAt;
    report.updatedAt = startedAt;
    for (int i = 0; i < entryCount; ++i) {
        report.entries.append(OperationReport::Entry{
            QStringLiteral("mods/mod-%1.jar").arg(i), 0,
            i % 2 == 0 ? OperationReport::EntryState::Failed : OperationReport::EntryState::Pending,
            QStringLiteral("前置缺失：some-long-dependency-%1").arg(i) +
                QString(reasonPadding, QLatin1Char('x'))});
    }
    const QString path = OperationReport::reportPath(dataRoot, id);
    QString problem;
    if (!OperationReport::saveReport(path, report, &problem)) return problem;
    OperationReport::writeFailureText(path, report, &problem);
    return QString();
}

}  // namespace

void runAgentOperationReportTests() {
    QTemporaryDir fixture;
    check(fixture.isValid(), "操作报告：临时目录可用");
    if (!fixture.isValid()) return;

    const QString originalGameDir = AppPaths::minecraftDir();
    AppPaths::setMinecraftDir(fixture.path());
    struct GameDirGuard {
        QString dir;
        ~GameDirGuard() { AppPaths::setMinecraftDir(dir); }
    } gameDirGuard{originalGameDir};
    const QString dataRoot = AppPaths::launcherGameDataDir();

    const QDateTime now = QDateTime::currentDateTime();
    const QString upgradeId = QStringLiteral("11111111-1111-1111-1111-111111111111");
    const QString importId = QStringLiteral("22222222-2222-2222-2222-222222222222");
    const QString hugeId = QStringLiteral("33333333-3333-3333-3333-333333333333");
    QString problem = writeReport(dataRoot, upgradeId, OperationReport::Kind::ModReplacement,
                                  QStringLiteral("inst-a"), now, false,
                                  QStringLiteral("平台适配模组下载失败"));
    check(problem.isEmpty(), "操作报告：升级失败报告写得进去", problem);
    problem = writeReport(dataRoot, importId, OperationReport::Kind::WorldImport,
                          QStringLiteral("inst-b"), now.addSecs(-600), true, QString());
    check(problem.isEmpty(), "操作报告：导入报告写得进去", problem);
    // 200 条未完成项、每条原因三百来字：`failure.txt` 会超过 16 KB 的内联上限。
    problem = writeReport(dataRoot, hugeId, OperationReport::Kind::ModReplacement,
                          QStringLiteral("inst-a"), now.addSecs(-1200), false,
                          QStringLiteral("大量未完成项"), 200, 300);
    check(problem.isEmpty(), "操作报告：超大报告写得进去", problem);

    AgentArtifactStore artifacts(fixture.path() + QStringLiteral("/artifacts"));
    AgentOperationReportTools engine(&artifacts, [] { return QStringLiteral("s1"); });

    // ---------- 登记 ----------
    check(AgentOperationReportTools::isOperationReportTool(QStringLiteral("operations.list")) &&
              AgentOperationReportTools::isOperationReportTool(QStringLiteral("operations.report")) &&
              !AgentOperationReportTools::isOperationReportTool(QStringLiteral("fs.read")),
          "操作报告：引擎只认这两个工具");
    check(AgentToolRegistry::scopeOf(QStringLiteral("operations.list")) == AgentToolScope::Session &&
              AgentToolRegistry::scopeOf(QStringLiteral("operations.report")) == AgentToolScope::Session,
          "操作报告：不依赖实例锁（会话级作用域）");
    AgentToolAvailability server;
    server.serverSession = true;
    check(AgentToolRegistry::availableInSession(QStringLiteral("operations.report"), server),
          "操作报告：服务端会话也下发");
    check(AgentToolRegistry::find(QStringLiteral("operations.report")).risk == AgentRisk::ReadOnly,
          "操作报告：只读风险等级");

    // ---------- operations.list ----------
    const AgentToolResult listed = engine.invoke(callFor(QStringLiteral("operations.list"), {}));
    check(listed.status == AgentToolResult::Status::Ok, "操作报告：列表直接返回（自动审批档）",
          listed.summary);
    const QJsonArray reports = listed.data.value(QStringLiteral("reports")).toArray();
    check(reports.size() == 3, "操作报告：列全部三份", QString::number(reports.size()));
    QStringList ids;
    for (const QJsonValue &value : reports) {
        const QJsonObject item = value.toObject();
        ids.append(item.value(QStringLiteral("reportId")).toString());
        check(item.contains(QStringLiteral("kind")) && item.contains(QStringLiteral("title")) &&
                  item.contains(QStringLiteral("instanceId")) &&
                  item.contains(QStringLiteral("startedAt")) &&
                  item.contains(QStringLiteral("complete")) &&
                  item.contains(QStringLiteral("failedFiles")) &&
                  item.contains(QStringLiteral("failureReason")),
              QStringLiteral("操作报告：列表项字段齐（%1）").arg(item.value(QStringLiteral("reportId")).toString()));
    }
    check(ids.contains(upgradeId) && ids.contains(importId) && ids.contains(hugeId),
          "操作报告：列表含全部报告 id", ids.join(QLatin1Char(',')));

    const AgentToolResult byKind = engine.invoke(callFor(
        QStringLiteral("operations.list"),
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("world-import")}}));
    check(byKind.status == AgentToolResult::Status::Ok &&
              byKind.data.value(QStringLiteral("reports")).toArray().size() == 1,
          "操作报告：按 kind 过滤", byKind.summary);

    const AgentToolResult byInstance = engine.invoke(callFor(
        QStringLiteral("operations.list"),
        QJsonObject{{QStringLiteral("instanceId"), QStringLiteral("inst-b")}}));
    check(byInstance.status == AgentToolResult::Status::Ok &&
              byInstance.data.value(QStringLiteral("reports")).toArray().size() == 1,
          "操作报告：按 instanceId 过滤", byInstance.summary);

    const AgentToolResult limited = engine.invoke(callFor(
        QStringLiteral("operations.list"), QJsonObject{{QStringLiteral("limit"), 1}}));
    check(limited.status == AgentToolResult::Status::Ok &&
              limited.data.value(QStringLiteral("reports")).toArray().size() == 1,
          "操作报告：limit 生效", limited.summary);

    // ---------- operations.report ----------
    const AgentToolResult report = engine.invoke(callFor(
        QStringLiteral("operations.report"),
        QJsonObject{{QStringLiteral("reportId"), upgradeId}}));
    check(report.status == AgentToolResult::Status::Ok, "操作报告：按 id 读得到明细", report.summary);
    check(report.data.value(QStringLiteral("kind")).toString() == QStringLiteral("mod-replacement") &&
              report.data.value(QStringLiteral("instanceId")).toString() == QStringLiteral("inst-a"),
          "操作报告：kind 与 instanceId 原样返回");
    check(report.data.value(QStringLiteral("failureReason")).toString().contains(
              QStringLiteral("平台适配模组下载失败")),
          "操作报告：失败原因原样返回");
    check(!report.data.value(QStringLiteral("summary")).toString().isEmpty(),
          "操作报告：汇总非空");
    const QJsonArray unfinished = report.data.value(QStringLiteral("unfinished")).toArray();
    check(unfinished.size() == 3 &&
              unfinished.at(0).toObject().value(QStringLiteral("state")).toString() ==
                  QStringLiteral("failed"),
          "操作报告：未完成项逐条列出（path / state / reason）",
          QString::number(unfinished.size()));
    const QString failureText = report.data.value(QStringLiteral("failureText")).toString();
    check(failureText.contains(QStringLiteral("前置缺失")), "操作报告：原因报告全文带逐条明细");
    check(!failureText.contains(QStringLiteral("D:/game")) && !failureText.contains(QStringLiteral("D:\\game")),
          "操作报告：本机绝对路径换成 <path>，不进模型上下文", failureText.left(200));

    const AgentToolResult badId = engine.invoke(callFor(
        QStringLiteral("operations.report"),
        QJsonObject{{QStringLiteral("reportId"), QStringLiteral("../../etc/passwd")}}));
    check(badId.status == AgentToolResult::Status::Error &&
              badId.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "操作报告：非 UUID 的 reportId 直接拒（拼不出路径）", badId.summary);

    const AgentToolResult missing = engine.invoke(callFor(
        QStringLiteral("operations.report"),
        QJsonObject{{QStringLiteral("reportId"),
                     QStringLiteral("44444444-4444-4444-4444-444444444444")}}));
    check(missing.status == AgentToolResult::Status::Error &&
              missing.data.value(QStringLiteral("errorCode")).toString() == QStringLiteral("not_found"),
          "操作报告：id 合法但盘上没有回 not_found", missing.summary);

    const AgentToolResult withPath = engine.invoke(callFor(
        QStringLiteral("operations.report"),
        QJsonObject{{QStringLiteral("reportId"), upgradeId},
                    {QStringLiteral("path"), QStringLiteral("config/a.toml")}}));
    check(withPath.status == AgentToolResult::Status::Error &&
              withPath.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("invalid_arguments"),
          "操作报告：不接受路径参数", withPath.summary);

    // 超限：正文落模型可读 artifact，内联只留前 16 KB。
    const AgentToolResult huge = engine.invoke(callFor(
        QStringLiteral("operations.report"), QJsonObject{{QStringLiteral("reportId"), hugeId}}));
    check(huge.status == AgentToolResult::Status::Ok &&
              !huge.data.value(QStringLiteral("failureTextArtifact")).toString().isEmpty() &&
              huge.data.value(QStringLiteral("failureText")).toString().size() < 17 * 1024,
          "操作报告：超过 16 KB 的原因报告落 artifact",
          huge.data.value(QStringLiteral("failureTextArtifact")).toString());
    check(huge.data.value(QStringLiteral("unfinished")).toArray().size() == 50 &&
              huge.data.value(QStringLiteral("unfinishedTotal")).toInt() == 200,
          "操作报告：未完成项只回前 50 条并给总数");

    // ---------- 逐项确认档：先弹卡，放行/拒绝各验一次 ----------
    const AgentPermissionMode modeBefore = AgentSettings::permissionMode();
    AgentSettings::setPermissionMode(AgentPermissionMode::Ask);
    const AgentToolResult asked = engine.invoke(callFor(
        QStringLiteral("operations.report"), QJsonObject{{QStringLiteral("reportId"), upgradeId}}));
    const QString approvalId = asked.approval.value(QStringLiteral("approvalId")).toString();
    check(asked.status == AgentToolResult::Status::ApprovalRequired && !approvalId.isEmpty(),
          "操作报告：逐项确认档先弹卡", asked.summary);
    const AgentToolResult allowed = engine.resolveApproval(approvalId, true);
    check(allowed.status == AgentToolResult::Status::Ok &&
              allowed.data.value(QStringLiteral("reportId")).toString() == upgradeId,
          "操作报告：批准后交回明细");
    const AgentToolResult askedAgain = engine.invoke(callFor(
        QStringLiteral("operations.report"), QJsonObject{{QStringLiteral("reportId"), upgradeId}}));
    const AgentToolResult denied =
        engine.resolveApproval(askedAgain.approval.value(QStringLiteral("approvalId")).toString(), false);
    check(denied.status == AgentToolResult::Status::Error &&
              denied.data.value(QStringLiteral("denied")).toBool(),
          "操作报告：拒绝后不交明细");
    AgentSettings::setPermissionMode(modeBefore);
}
