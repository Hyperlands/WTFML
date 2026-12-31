/**
 * @file AgentAutoSafeTests.cpp
 * @brief S5.7：Auto-safe 收窄之后放行的四类（同一事务工作区的写入与测试启动、开事务、建备份）、
 *        其余写操作回到逐次确认、收养与会话复核、审计落盘，以及复合引擎在授权范围内替用户
 *        点"允许"、范围外仍旧逐次确认。
 */

#include "Support.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentAutoSafe.hpp"
#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWorkflow.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QUuid>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-auto-safe");
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentPlanStep stepFor(const QString &tool, const QJsonObject &arguments = {}) {
    AgentPlanStep step;
    step.tool = tool;
    step.arguments = arguments;
    step.reason = QStringLiteral("测试");
    return step;
}

/// 每个工具都先要审批；批准后回 Ok。用来观察复合层有没有替用户点"允许"。
class FakeWriteEngine final : public AgentToolEngine {
public:
    QStringList tools{QStringLiteral("mods.setEnabled"), QStringLiteral("fs.write"),
                      QStringLiteral("settings.set"), QStringLiteral("repair.begin"),
                      QStringLiteral("repair.finish"), QStringLiteral("instance.testLaunch"),
                      QStringLiteral("instance.repairCore"), QStringLiteral("backup.restore"),
                      QStringLiteral("mods.analyzeCompatibility")};

    QJsonArray schemas() const override { return {}; }
    bool handles(const QString &internalName) const override {
        return tools.contains(internalName);
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QJsonObject request = AgentApprovalPolicy::request(
            call.name, QStringLiteral("测试"), QString(), QStringLiteral("需要审批"), QString(),
            QString(), QString(), QJsonObject{});
        request.insert(QStringLiteral("approvalId"), id);
        result.approval = request;
        m_pending.insert(id, call);
        return result;
    }
    AgentToolResult resolveApproval(const QString &approvalId, bool approved) override {
        if (!m_pending.contains(approvalId)) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::Error;
            return result;
        }
        const Agent::ToolCall call = m_pending.take(approvalId);
        ++resolveCalls;
        AgentToolResult result;
        if (approved && asyncApproval) {
            asyncCall = call;
            result.status = AgentToolResult::Status::Pending;
            return result;
        }
        result.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
        result.summary = approved ? QStringLiteral("已执行") : QStringLiteral("被拒");
        result.data = QJsonObject{{QStringLiteral("executed"), approved}};
        return result;
    }
    void discardApproval(const QString &approvalId) override { m_pending.remove(approvalId); }
    void cancelPending() override { m_pending.clear(); }
    void setCompletionSink(AgentToolSink sink) override { completion = std::move(sink); }

    int resolveCalls = 0;
    bool asyncApproval = false;
    Agent::ToolCall asyncCall;
    AgentToolSink completion;
    QHash<QString, Agent::ToolCall> m_pending;
};

QDateTime baseTime() {
    return QDateTime(QDate(2026, 11, 24), QTime(12, 0, 0), QTimeZone::UTC);
}

/// 往某个工作区写一个配置文件的调用（Auto-safe 的事务来源用例共用）。
Agent::ToolCall workspaceWriteCall(const QString &workspaceId) {
    return callFor(QStringLiteral("fs.write"),
                   {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                    {QStringLiteral("content"), QStringLiteral("{}")},
                    {QStringLiteral("expectedSha256"), QString(64, QLatin1Char('a'))},
                    {QStringLiteral("fileIdentityToken"), QStringLiteral("token")},
                    {QStringLiteral("workspaceId"), workspaceId}});
}

/// 事务来源用例的夹具：崩溃处置（附 crash-rescue 技能）下开着 Auto-safe，事务与工作区由外部来源提供
/// （#209 B2-3：不再由 `bindTransaction` 自己绑一份副本）。
struct TransactionSourceRig {
    explicit TransactionSourceRig(bool withSource) {
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        composite.addEngine(&engine);
        composite.setWorkflow(&workflow);
        composite.setAutoSafe(&authorizer);
        composite.setAutoSafeContext(QStringLiteral("session-1"), QStringLiteral("inst-1"));
        if (withSource) {
            composite.setTransactionSource([this] {
                return QPair<QString, QString>{transactionId, workspaceId};
            });
        }
    }

    AgentAutoSafe::Authorizer authorizer;
    AgentWorkflow workflow;
    FakeWriteEngine engine;
    AgentCompositeToolEngine composite;
    QString transactionId;
    QString workspaceId;
};

}  // namespace

void runAgentAutoSafeTests() {
    // ---------------------------------------------------------------- 判定：四类自动，其余逐次
    {
        AgentAutoSafe::Authorizer authorizer;
        check(!authorizer.enabled(), "Auto-safe：默认关闭");
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"), baseTime());
        check(authorizer.enabled() && authorizer.matchesInstance(QStringLiteral("inst-1")) &&
                  !authorizer.matchesInstance(QStringLiteral("inst-2")),
              "Auto-safe：只对开启时的实例生效");
        // 2026-11-27：去掉时效 —— 开多久都算有效，没有到期这一说。
        check(!authorizer.deadline().isValid(),
              "Auto-safe：没有到期时间", authorizer.deadline().toString(Qt::ISODate));
        check(!authorizer.expired(baseTime().addDays(30)),
              "Auto-safe：开一个月也不过期");

        authorizer.bindTransaction(QStringLiteral("tx-1"), QStringLiteral("ws-1"));

        const QDateTime now = baseTime().addSecs(60);
        QString reason;
        int launches = 0;
        const auto decide = [&](const Agent::ToolCall &call) {
            reason.clear();
            launches = 0;
            return authorizer.authorize(call, now, &reason, &launches);
        };

        check(decide(callFor(QStringLiteral("fs.list"))) ==
                   AgentAutoSafe::Decision::RequireApproval,
               "Auto-safe：只读工具仍不走自动授权");
        check(decide(callFor(QStringLiteral("mods.setEnabled"),
                             {{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：同工作区的模组启停放行");
        check(decide(callFor(QStringLiteral("mods.setEnabled"),
                             {{QStringLiteral("fileName"), QStringLiteral("y.jar")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：计划外的模组也放行（工作区里的写不用逐步确认）");
        check(decide(callFor(QStringLiteral("mods.setEnabled"),
                             {{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-2")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：别的工区写入回到逐次确认（不再硬拒）", reason);
        check(decide(callFor(QStringLiteral("fs.write"),
                             {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：工作区里的配置写入放行");
        check(decide(callFor(QStringLiteral("fs.write"),
                             {{QStringLiteral("path"), QStringLiteral("options.txt")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：计划外的 options.txt 也放行", reason);
        check(decide(callFor(QStringLiteral("fs.write"),
                             {{QStringLiteral("path"), QStringLiteral("saves/level.dat")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：世界/存档逐次确认（决定 2 的逐次清单）", reason);
        check(decide(callFor(QStringLiteral("fs.write"),
                             {{QStringLiteral("path"), QStringLiteral("options.txt")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：不带工作区的写入（改原实例）逐次确认", reason);
        check(decide(callFor(QStringLiteral("fs.write"),
                             {{QStringLiteral("path"), QStringLiteral("config/../options.txt")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Deny,
              "Auto-safe：路径里带 .. 照样拒绝", reason);
        check(decide(callFor(QStringLiteral("settings.set"),
                             {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：带工作区的设置键放行");
        check(decide(callFor(QStringLiteral("settings.set"),
                             {{QStringLiteral("key"), QStringLiteral("memory.xmx")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：不带工作区的设置写逐次确认", reason);
        check(decide(callFor(QStringLiteral("settings.set"),
                             {{QStringLiteral("key"), QStringLiteral("args.extraJvm")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：args.extraJvm 逐次确认（决定 2 的逐次清单）", reason);
        check(decide(callFor(QStringLiteral("settings.set"),
                             {{QStringLiteral("key"), QStringLiteral("java.path")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：java.path 逐次确认（决定 2 的逐次清单）", reason);
        check(decide(callFor(QStringLiteral("settings.set"),
                             {{QStringLiteral("key"), QStringLiteral("memory.xms")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：计划外的设置键也放行");
        check(decide(callFor(QStringLiteral("mods.installFix"),
                             {{QStringLiteral("projectId"), QStringLiteral("proj-1")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：模组修复放行");
        check(decide(callFor(QStringLiteral("mods.installFix"),
                             {{QStringLiteral("projectId"), QStringLiteral("proj-2")},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：计划外的项目也放行");
        check(decide(callFor(QStringLiteral("backup.create"))) == AgentAutoSafe::Decision::Allow,
              "Auto-safe：建备份放行");
        check(decide(callFor(QStringLiteral("repair.begin"),
                             {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：开隔离事务放行");
        check(decide(callFor(QStringLiteral("backup.restore"))) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：恢复备份逐次确认（决定 2 的逐次清单）");
        check(decide(callFor(QStringLiteral("instance.repairCore"))) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：核心文件修复逐次确认（决定 2 的逐次清单）");
        check(decide(callFor(QStringLiteral("repair.finish"),
                             {{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
                              {QStringLiteral("action"), QStringLiteral("commit")}})) ==
                  AgentAutoSafe::Decision::RequireApproval,
              "Auto-safe：没有计划覆盖的提交仍要确认一次（Q4）", reason);
        check(decide(callFor(QStringLiteral("repair.finish"),
                             {{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
                              {QStringLiteral("action"), QStringLiteral("rollback")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：回滚照旧自动");

        // 启动次数：2026-11-27 起不再限次；次数只进审计。
        check(decide(callFor(QStringLiteral("instance.testLaunch"),
                             {{QStringLiteral("repeat"), 2},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow && launches == 2,
              "Auto-safe：工作区里的启动放行并记次数", QString::number(launches));
        check(decide(callFor(QStringLiteral("instance.testLaunch"),
                             {{QStringLiteral("repeat"), 2}})) ==
                  AgentAutoSafe::Decision::Allow && launches == 2,
              "#500：不带工作区的启动自己新建临时工作区，自动审批档放行并记次数",
              QString::number(launches));
        check(decide(callFor(QStringLiteral("mods.bisect"),
                             {{QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow && launches > 0,
              "Auto-safe：工作区里的二分放行并记次数", QString::number(launches));
        AgentToolResult ok;
        ok.status = AgentToolResult::Status::Ok;
        for (int i = 0; i < 40; ++i) {
            authorizer.record(callFor(QStringLiteral("instance.testLaunch")), ok, 2, now);
        }
        check(authorizer.launchesUsed() == 80,
              "Auto-safe：启动次数照样记账", QString::number(authorizer.launchesUsed()));
        check(decide(callFor(QStringLiteral("instance.testLaunch"),
                             {{QStringLiteral("repeat"), 3},
                              {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}})) ==
                  AgentAutoSafe::Decision::Allow,
              "Auto-safe：启动 80 次之后照样放行（不再有次数上限）", reason);

        // 实时复核：会话 / 实例换掉就当场失效。
        check(authorizer.revalidate(QStringLiteral("session-1"), QStringLiteral("inst-1")) &&
                  authorizer.enabled(),
              "Auto-safe 复核：会话与实例都对得上就继续有效");
        check(!authorizer.revalidate(QStringLiteral("session-2"), QStringLiteral("inst-1")) &&
                  !authorizer.enabled(),
              "Auto-safe 复核：换了会话当场失效");
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"), baseTime());
        check(!authorizer.revalidate(QStringLiteral("session-1"), QStringLiteral("inst-2")) &&
                  !authorizer.enabled(),
              "Auto-safe 复核：换了实例当场失效");
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"), baseTime());
        authorizer.disable(baseTime(), QStringLiteral("用户关闭"));
        check(!authorizer.revalidate(QStringLiteral("session-1"), QStringLiteral("inst-1")),
              "Auto-safe 复核：手动关掉之后不复活");

        // 空会话不再放行：没有会话时开的授权只能靠 `adoptSession()` 延续。
        AgentAutoSafe::Authorizer noSession;
        noSession.enable(QStringLiteral("inst-1"), QString(), baseTime());
        check(!noSession.revalidate(QStringLiteral("session-1"), QStringLiteral("inst-1")) &&
                  !noSession.enabled(),
              "Auto-safe 复核：授权里的 sessionId 为空时，带会话的调用当场失效");
        // 收养：没有会话时打开，补建出会话之后绑到它上面；再换会话照样失效。
        AgentAutoSafe::Authorizer adopted;
        adopted.enable(QStringLiteral("inst-1"), QString(), baseTime());
        check(adopted.adoptSession(QStringLiteral("session-9")) &&
                  adopted.sessionId() == QStringLiteral("session-9") &&
                  adopted.revalidate(QStringLiteral("session-9"), QStringLiteral("inst-1")),
              "Auto-safe 收养：没有会话时打开的授权认领新会话", adopted.sessionId());
        check(!adopted.adoptSession(QStringLiteral("session-10")) &&
                  adopted.sessionId() == QStringLiteral("session-9"),
              "Auto-safe 收养：已经有会话的授权不换绑");
        check(!adopted.revalidate(QStringLiteral("session-10"), QStringLiteral("inst-1")) &&
                  !adopted.enabled(),
              "Auto-safe 收养：之后切到别的会话仍然失效");
    }

    // ---------------------------------------------------------------- 审计落盘
    {
        AgentAutoSafe::Authorizer authorizer;
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"), baseTime());
        authorizer.bindTransaction(QStringLiteral("tx-audit"), QStringLiteral("ws-1"));
        AgentToolResult ok;
        ok.status = AgentToolResult::Status::Ok;
        ok.summary = QStringLiteral("已写入");
        authorizer.record(callFor(QStringLiteral("fs.write"),
                                  {{QStringLiteral("path"), QStringLiteral("config/a.toml")}}),
                          ok, 0, baseTime().addSecs(30));
        authorizer.noteVerification(QJsonObject{{QStringLiteral("ok"), true}});
        const QJsonObject audit =
            authorizer.finish(QStringLiteral("committed"), QString(), baseTime().addSecs(300));
        check(authorizer.enabled(), "Auto-safe：事务结束不关开关（开关是这次对话的）");
        check(audit.value(QStringLiteral("state")).toString() == QStringLiteral("committed"),
              "Auto-safe：审计写最终状态");
        check(audit.value(QStringLiteral("scope")).toObject()
                      .value(QStringLiteral("transactionId"))
                      .toString() == QStringLiteral("tx-audit"),
              "Auto-safe：审计带事务 id");
        check(audit.value(QStringLiteral("operations")).toArray().size() == 1,
              "Auto-safe：审计记了实际操作");
        check(audit.value(QStringLiteral("verification")).toObject()
                  .value(QStringLiteral("ok"))
                  .toBool(),
              "Auto-safe：审计带验证结果");
        const QString path = audit.value(QStringLiteral("path")).toString();
        check(path == QStringLiteral("transactions/tx-audit/audit.json"), "Auto-safe：审计路径",
              path);
        const QString absolute = AgentPaths::transactionsDir() + QStringLiteral("/tx-audit/audit.json");
        check(QFileInfo::exists(absolute), "Auto-safe：审计写进了事务目录", absolute);
        QFile file(absolute);
        check(file.open(QIODevice::ReadOnly) &&
                  QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("state"))
                          .toString() == QStringLiteral("committed"),
              "Auto-safe：审计文件内容可读");
        check(authorizer.finish(QStringLiteral("committed"), QString(), baseTime().addSecs(400))
                      .value(QStringLiteral("state"))
                      .toString() == QStringLiteral("committed"),
              "Auto-safe：重复收尾返回同一份审计");

        // 事务结束不关：收尾只清事务绑定，下一个事务到来时换绑，记帐从新的一笔重来。
        authorizer.bindTransaction(QString(), QString());
        check(authorizer.enabled() && authorizer.transactionId().isEmpty(),
              "Auto-safe：事务收尾只清绑定，开关还开着");
        authorizer.bindTransaction(QStringLiteral("tx-next"), QStringLiteral("ws-2"));
        check(authorizer.transactionId() == QStringLiteral("tx-next") &&
                  authorizer.workspaceId() == QStringLiteral("ws-2") &&
                  authorizer.launchesUsed() == 0 &&
                  authorizer.audit().value(QStringLiteral("state")).toString() !=
                      QStringLiteral("committed"),
              "Auto-safe：下一个事务开始后授权换绑到新事务");
    }

    // ---------------------------------------------------------------- 复合引擎替用户点"允许"
    {
        AgentAutoSafe::Authorizer authorizer;
        // 复合层用的是真实时钟（QDateTime::currentDateTimeUtc），这里按"现在"开启。
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        authorizer.bindTransaction(QStringLiteral("tx-1"), QStringLiteral("ws-1"));

        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString planProblem;
        // 顺序就是执行顺序；step 带完整参数（计划校验按 schema 查）。
        QList<AgentPlanStep> verifiedPlan{
            stepFor(QStringLiteral("settings.set"),
                    {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                     {QStringLiteral("value"), QStringLiteral("4096")}}),
            stepFor(QStringLiteral("fs.write"),
                    {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                     {QStringLiteral("content"), QStringLiteral("{}")},
                     {QStringLiteral("expectedSha256"), QString(64, QLatin1Char('a'))},
                     {QStringLiteral("fileIdentityToken"), QStringLiteral("token")}}),
            stepFor(QStringLiteral("mods.setEnabled"),
                    {{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                     {QStringLiteral("enabled"), false}}),
            stepFor(QStringLiteral("logs.search"),
                    {{QStringLiteral("query"), QStringLiteral("ERROR")}})};
        verifiedPlan.last().verify = true;
        check(workflow.submitPlan(QStringLiteral("修一下"), verifiedPlan, &planProblem),
              "Auto-safe：计划提交成功", planProblem);
        workflow.approvePlan(true);
        check(workflow.planApproved(), "Auto-safe：计划已批准");

        FakeWriteEngine engine;
        AgentCompositeToolEngine composite;
        composite.addEngine(&engine);
        composite.setWorkflow(&workflow);
        composite.setAutoSafe(&authorizer);
        composite.setAutoSafeContext(QStringLiteral("session-1"), QStringLiteral("inst-1"));

        // 计划外的写操作：开着 Auto-safe 就自动放行（r139 反馈的那条）。
        {
            AgentAutoSafe::Authorizer outside;
            outside.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                           QDateTime::currentDateTimeUtc());
            outside.bindTransaction(QStringLiteral("tx-outside"), QStringLiteral("ws-1"));
            AgentWorkflow outsideWorkflow;
            outsideWorkflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            QString outsideProblem;
            AgentPlanStep verifyStep = stepFor(QStringLiteral("logs.search"),
                                               {{QStringLiteral("query"), QStringLiteral("ERROR")}});
            verifyStep.verify = true;
            check(outsideWorkflow.submitPlan(
                      QStringLiteral("只改一个键"),
                      {stepFor(QStringLiteral("settings.set"),
                               {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                                {QStringLiteral("value"), QStringLiteral("4096")}}),
                       verifyStep},
                      &outsideProblem),
                  "Auto-safe 计划外：计划提交成功", outsideProblem);
            outsideWorkflow.approvePlan(true);

            FakeWriteEngine outsideEngine;
            AgentCompositeToolEngine outsideComposite;
            outsideComposite.addEngine(&outsideEngine);
            outsideComposite.setWorkflow(&outsideWorkflow);
            outsideComposite.setAutoSafe(&outside);
            outsideComposite.setAutoSafeContext(QStringLiteral("session-1"),
                                                QStringLiteral("inst-1"));

            const AgentToolResult options = outsideComposite.invoke(callFor(
                QStringLiteral("fs.write"),
                {{QStringLiteral("path"), QStringLiteral("options.txt")},
                 {QStringLiteral("content"), QStringLiteral("x")},
                 {QStringLiteral("expectedSha256"), QString(64, QLatin1Char('b'))},
                 {QStringLiteral("fileIdentityToken"), QStringLiteral("token")},
                 {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
            check(options.status == AgentToolResult::Status::Ok,
                  "Auto-safe：计划外的 options.txt 也自动放行", options.summary);

            // 没有事务工作区时写操作回到逐次确认：Auto-safe 只管本事务的工作区（不再硬拒）。
            outside.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                           QDateTime::currentDateTimeUtc());
            const AgentToolResult noWorkspace = outsideComposite.invoke(callFor(
                QStringLiteral("fs.write"),
                {{QStringLiteral("path"), QStringLiteral("options.txt")},
                 {QStringLiteral("content"), QStringLiteral("x")},
                 {QStringLiteral("expectedSha256"), QString(64, QLatin1Char('b'))},
                 {QStringLiteral("fileIdentityToken"), QStringLiteral("token")},
                 {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
            check(noWorkspace.status == AgentToolResult::Status::ApprovalRequired,
                  "Auto-safe：没有事务工作区时写操作回到逐次确认", noWorkspace.summary);
            outsideComposite.cancelPending();
        }

        // 计划里没有 args.extraJvm：逐次确认（不消耗计划步骤）。
        AgentToolResult result = composite.invoke(callFor(
            QStringLiteral("settings.set"),
            {{QStringLiteral("key"), QStringLiteral("args.extraJvm")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe：args.extraJvm 逐次确认", result.summary);
        check(engine.resolveCalls == 0, "Auto-safe：逐次确认的调用没有替用户批准");
        check(workflow.nextStepIndex() == 0, "Auto-safe：逐次确认的调用不消耗计划步骤");
        composite.cancelPending();

        // 计划内的设置键：计划批准覆盖这一步，替用户点"允许"。
        result = composite.invoke(callFor(
            QStringLiteral("settings.set"),
            {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
             {QStringLiteral("value"), QStringLiteral("4096")}}));
        check(result.status == AgentToolResult::Status::Ok && engine.resolveCalls == 1,
              "Auto-safe：计划内的设置写入不再弹审批", result.summary);
        check(workflow.nextStepIndex() == 1, "Auto-safe：执行过的步骤推进计划");

        result = composite.invoke(callFor(
            QStringLiteral("fs.write"),
            {{QStringLiteral("path"), QStringLiteral("config/a.toml")},
             {QStringLiteral("content"), QStringLiteral("{}")},
             {QStringLiteral("expectedSha256"), QString(64, QLatin1Char('a'))},
             {QStringLiteral("fileIdentityToken"), QStringLiteral("token")},
             {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(result.status == AgentToolResult::Status::Ok && engine.resolveCalls == 2,
              "Auto-safe：工作区配置写入不再弹审批（这一发是计划外，靠 Auto-safe）", result.summary);

        result = composite.invoke(callFor(
            QStringLiteral("mods.setEnabled"),
            {{QStringLiteral("fileName"), QStringLiteral("x.jar")},
             {QStringLiteral("enabled"), false},
             {QStringLiteral("workspaceId"), QStringLiteral("ws-1")}}));
        check(result.status == AgentToolResult::Status::Ok && engine.resolveCalls == 3,
              "Auto-safe：工作区模组启停不再弹审批（计划外，靠 Auto-safe）", result.summary);

        // 外发确认不归 Auto-safe 管。
        result = composite.invoke(callFor(QStringLiteral("mods.analyzeCompatibility")));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe：外发确认不归它管（NetworkRead 仍要审批）");
        engine.cancelPending();

        // 提交不在 Auto-safe 的放行范围里：没有计划覆盖时仍弹一张卡（卡上是最终差异）。
        result = composite.invoke(callFor(
            QStringLiteral("repair.finish"),
            {{QStringLiteral("transactionId"), QStringLiteral("tx-1")},
             {QStringLiteral("action"), QStringLiteral("commit")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe：没有计划覆盖的提交仍要确认一次（Q4）", result.summary);
        check(engine.resolveCalls == 3, "Auto-safe：提交没有被替用户批准");
        const QString commitApproval =
            result.approval.value(QStringLiteral("approvalId")).toString();
        check(!commitApproval.isEmpty(), "Auto-safe：提交的确认卡带 approvalId");
        const AgentToolResult committed = composite.resolveApproval(commitApproval, true);
        check(committed.status == AgentToolResult::Status::Ok &&
                  committed.data.contains(QStringLiteral("autoSafeAudit")),
              "Auto-safe：提交确认之后把事务审计挂进结果", committed.summary);
        check(authorizer.enabled(), "Auto-safe：事务收尾之后开关仍然开着");
    }

    {
        AgentAutoSafe::Authorizer authorizer;
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"), baseTime());
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        const AgentPlanStep begin = stepFor(QStringLiteral("repair.begin"),
            {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}});
        AgentPlanStep verify = stepFor(QStringLiteral("instance.testLaunch"));
        verify.verify = true;
        QString problem;
        check(workflow.submitPlan(QStringLiteral("修复并验证"), {begin, verify}, &problem),
              "#163 异步 Auto-safe 计划有效", problem);
        workflow.approvePlan(true);

        FakeWriteEngine engine;
        engine.asyncApproval = true;
        AgentCompositeToolEngine composite;
        composite.addEngine(&engine);
        composite.setWorkflow(&workflow);
        composite.setAutoSafe(&authorizer);
        composite.setAutoSafeContext(QStringLiteral("session-1"), QStringLiteral("inst-1"));
        int completions = 0;
        composite.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &) { ++completions; });

        const auto pending = composite.invoke(callFor(begin.tool, begin.arguments));
        check(pending.status == AgentToolResult::Status::Pending && engine.resolveCalls == 1 &&
                  workflow.stage() == AgentWorkflowStage::Execute && workflow.nextStepIndex() == 0,
              "#163 Auto-safe 自动批准异步事务后等待实际结果");
        AgentToolResult done;
        done.status = AgentToolResult::Status::Ok;
        done.data = QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-async")},
                                {QStringLiteral("workspaceId"), QStringLiteral("ws-async")}};
        engine.completion(engine.asyncCall, done);
        check(completions == 1 && workflow.nextStepIndex() == 1 &&
                  authorizer.workspaceId() == QStringLiteral("ws-async"),
              "#163 收到事务结果才绑定工作区并推进一步");
        check(composite.invoke(callFor(verify.tool)).status == AgentToolResult::Status::Pending &&
                  workflow.nextStepIndex() == 1,
              "#163 异步测试启动也等实际结果");
        engine.completion(engine.asyncCall, done);
        check(completions == 2 && workflow.nextStepIndex() == 2 &&
                  workflow.stage() == AgentWorkflowStage::Verify,
              "#163 验证完成后推进到验证阶段");
    }

    // ---------------------------------------------------------------- 复合层每次调用前复核
    // 会话/实例换掉之后，复合引擎在**下一次**工具调用前就把授权关掉，不再替用户点允许。
    {
        AgentAutoSafe::Authorizer authorizer;
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        authorizer.bindTransaction(QStringLiteral("tx-live"), QStringLiteral("ws-1"));

        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString planProblem;
        // 计划必须有至少一个修复步 + 一个只读验证步（本地校验，见 AgentWorkflow）。
        AgentPlanStep verifyStep = stepFor(QStringLiteral("logs.tail"), {});
        verifyStep.verify = true;
        check(workflow.submitPlan(
                  QStringLiteral("改内存"),
                  {stepFor(QStringLiteral("settings.set"),
                           {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
                            {QStringLiteral("value"), QStringLiteral("6144")}}),
                   verifyStep},
                  &planProblem),
              "Auto-safe 复核：计划提交成功", planProblem);
        workflow.approvePlan(true);

        FakeWriteEngine engine;
        AgentCompositeToolEngine composite;
        composite.addEngine(&engine);
        composite.setWorkflow(&workflow);
        composite.setAutoSafe(&authorizer);
        composite.setAutoSafeContext(QStringLiteral("session-2"), QStringLiteral("inst-1"));

        // 参数与计划这一步不同（6145 对 6144）：计划不覆盖，这一发只能靠 Auto-safe 放行。
        const AgentToolResult result = composite.invoke(callFor(
            QStringLiteral("settings.set"),
            {{QStringLiteral("key"), QStringLiteral("memory.xmx")},
             {QStringLiteral("value"), QStringLiteral("6145")}}));
        check(result.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe 复核：会话对不上时不替用户点允许", result.summary);
        check(!authorizer.enabled(), "Auto-safe 复核：对不上就当场关掉");
        check(engine.resolveCalls == 0, "Auto-safe 复核：一次都没有自动批准");
        composite.cancelPending();
    }

    // ---------------------------------------------------------------- 事务来源取自任务状态
    // #209 B2-3：Auto-safe 的事务与工作区每次调用前从本处置的任务状态现查，不再靠自己的一份副本。
    {
        // 先开事务后开开关：开着 Auto-safe 时来源现给事务，第一发写就落在它的工作区里。
        TransactionSourceRig rig(true);
        check(rig.authorizer.transactionId().isEmpty(),
              "Auto-safe 事务来源：启用时不带事务");
        rig.transactionId = QStringLiteral("tx-1");
        rig.workspaceId = QStringLiteral("ws-1");
        const AgentToolResult allowed = rig.composite.invoke(workspaceWriteCall(QStringLiteral("ws-1")));
        check(allowed.status == AgentToolResult::Status::Ok &&
                  !allowed.data.value(QStringLiteral("autoSafeDenied")).toBool() &&
                  rig.authorizer.transactionId() == QStringLiteral("tx-1") &&
                  rig.authorizer.workspaceId() == QStringLiteral("ws-1"),
              "Auto-safe 事务来源：先开事务后开开关，写入自动放行", allowed.summary);
        rig.composite.cancelPending();
    }

    {
        // 没有来源：没有事务工作区，写操作回到逐次确认（不再硬拒）。
        TransactionSourceRig rig(false);
        const AgentToolResult asked = rig.composite.invoke(workspaceWriteCall(QStringLiteral("ws-1")));
        check(asked.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe 事务来源：没有来源时写操作回到逐次确认", asked.summary);
        rig.composite.cancelPending();
    }

    {
        // 事务已经结束：来源回空，绑定跟着清掉，下一次写回到逐次确认。
        TransactionSourceRig rig(true);
        rig.transactionId = QStringLiteral("tx-1");
        rig.workspaceId = QStringLiteral("ws-1");
        const AgentToolResult before = rig.composite.invoke(workspaceWriteCall(QStringLiteral("ws-1")));
        check(before.status == AgentToolResult::Status::Ok,
              "Auto-safe 事务来源：事务结束时那一发照旧放行", before.summary);
        rig.transactionId.clear();
        rig.workspaceId.clear();
        const AgentToolResult after = rig.composite.invoke(workspaceWriteCall(QStringLiteral("ws-1")));
        check(after.status == AgentToolResult::Status::ApprovalRequired &&
                  rig.authorizer.transactionId().isEmpty() && rig.authorizer.enabled(),
              "Auto-safe 事务来源：事务结束后下一次写入回到逐次确认，开关还开着", after.summary);
        rig.composite.cancelPending();
    }

    {
        // 跨工作区：来源只给 ws-1，写 ws-2 不归 Auto-safe 管，回到逐次确认。
        TransactionSourceRig rig(true);
        rig.transactionId = QStringLiteral("tx-1");
        rig.workspaceId = QStringLiteral("ws-1");
        const AgentToolResult asked = rig.composite.invoke(workspaceWriteCall(QStringLiteral("ws-2")));
        check(asked.status == AgentToolResult::Status::ApprovalRequired,
              "Auto-safe 事务来源：写到别的工作区回到逐次确认", asked.summary);
        rig.composite.cancelPending();
    }

    // ---------------------------------------------------------------- 异步 repair.finish(commit) 审计不提前落 failed
    {
        TransactionSourceRig rig(true);
        rig.transactionId = QStringLiteral("tx-async-commit");
        rig.workspaceId = QStringLiteral("ws-async-commit");
        rig.engine.asyncApproval = true;
        rig.authorizer.bindTransaction(rig.transactionId, rig.workspaceId);
        rig.composite.setPermissionMode(AgentPermissionMode::Full);

        bool delivered = false;
        AgentToolResult finalResult;
        rig.composite.setCompletionSink([&](const Agent::ToolCall &, const AgentToolResult &res) {
            delivered = true;
            finalResult = res;
        });
        const Agent::ToolCall finishCall = callFor(
            QStringLiteral("repair.finish"),
            {{QStringLiteral("transactionId"), rig.transactionId},
             {QStringLiteral("action"), QStringLiteral("commit")}});
        const AgentToolResult pending = rig.composite.invoke(finishCall);
        check(pending.status == AgentToolResult::Status::Pending,
              "Auto-safe 审计：异步 repair.finish 放行后先返回 Pending", pending.summary);
        check(rig.authorizer.audit().value(QStringLiteral("state")).toString() ==
                  QStringLiteral("active"),
              "Auto-safe 审计：Pending 期间不提前写成 failed",
              rig.authorizer.audit().value(QStringLiteral("state")).toString());

        AgentToolResult completed;
        completed.status = AgentToolResult::Status::Ok;
        completed.summary = QStringLiteral("修复已应用。");
        completed.data = QJsonObject{{QStringLiteral("transactionId"), rig.transactionId},
                                     {QStringLiteral("committed"), true}};
        rig.engine.completion(finishCall, completed);
        check(delivered &&
                  finalResult.data.value(QStringLiteral("autoSafeAudit")).toObject()
                          .value(QStringLiteral("state")).toString() == QStringLiteral("committed") &&
                  finalResult.data.value(QStringLiteral("autoSafe")).toObject()
                          .value(QStringLiteral("state")).toString() == QStringLiteral("committed"),
              "Auto-safe 审计：异步提交完成后 audit.state 记为 committed 而非 failed",
              finalResult.data.value(QStringLiteral("autoSafeAudit")).toObject()
                  .value(QStringLiteral("state")).toString());
    }

    // ---------------------------------------------------------------- PR3：计划覆盖步骤、repair.verify 与精简审计记账
    {
        AgentAutoSafe::Authorizer authorizer;
        authorizer.enable(QStringLiteral("inst-1"), QStringLiteral("session-1"),
                          QDateTime::currentDateTimeUtc());
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        const AgentPlanStep beginStep = stepFor(
            QStringLiteral("repair.begin"),
            {{QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")}}});
        const AgentPlanStep writeStep = stepFor(
            QStringLiteral("mods.setEnabled"),
            {{QStringLiteral("fileName"), QStringLiteral("a.jar")},
             {QStringLiteral("enabled"), false},
             {QStringLiteral("workspaceId"), QStringLiteral("ws-plan-audit")}});
        AgentPlanStep verifyStep = stepFor(
            QStringLiteral("repair.verify"),
            {{QStringLiteral("transactionId"), QStringLiteral("tx-plan-audit")}});
        verifyStep.verify = true;
        check(workflow.submitPlan(QStringLiteral("审计计划步"),
                                  {beginStep, writeStep, verifyStep}, &problem),
              "PR3 审计：计划提交成功", problem);
        workflow.approvePlan(true);

        class PlanAuditEngine final : public AgentToolEngine {
        public:
            QJsonArray schemas() const override { return {}; }
            bool handles(const QString &name) const override {
                return name == QStringLiteral("repair.begin") ||
                       name == QStringLiteral("mods.setEnabled") ||
                       name == QStringLiteral("repair.verify") ||
                       name == QStringLiteral("repair.finish");
            }
            AgentToolResult invoke(const Agent::ToolCall &call) override {
                const QString name = AgentToolRegistry::internalName(call.name);
                if (name == QStringLiteral("repair.verify")) {
                    AgentToolResult res;
                    res.status = AgentToolResult::Status::Ok;
                    res.summary = QStringLiteral("验证通过");
                    res.data = QJsonObject{
                        {QStringLiteral("transactionId"), QStringLiteral("tx-plan-audit")},
                        {QStringLiteral("verification"),
                         QJsonObject{
                             {QStringLiteral("ok"), true},
                             {QStringLiteral("logTail"), QStringLiteral("SHOULD_BE_STRIPPED")},
                             {QStringLiteral("evidence"),
                              QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")}}}},
                             {QStringLiteral("runs"),
                              QJsonArray{QJsonObject{{QStringLiteral("milestoneReached"), true},
                                                     {QStringLiteral("logTail"),
                                                      QStringLiteral("RUN_LOG_STRIPPED")}}}}}}};
                    return res;
                }
                AgentToolResult ask;
                ask.status = AgentToolResult::Status::ApprovalRequired;
                const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
                ask.approval = QJsonObject{{QStringLiteral("approvalId"), id},
                                           {QStringLiteral("tool"), call.name}};
                m_pending.insert(id, call);
                return ask;
            }
            AgentToolResult resolveApproval(const QString &id, bool approved) override {
                const Agent::ToolCall call = m_pending.take(id);
                AgentToolResult res;
                res.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
                const QString name = AgentToolRegistry::internalName(call.name);
                if (name == QStringLiteral("repair.begin")) {
                    res.data = QJsonObject{
                        {QStringLiteral("transactionId"), QStringLiteral("tx-plan-audit")},
                        {QStringLiteral("workspaceId"), QStringLiteral("ws-plan-audit")}};
                } else if (name == QStringLiteral("repair.finish")) {
                    res.data = QJsonObject{
                        {QStringLiteral("transactionId"), QStringLiteral("tx-plan-audit")},
                        {QStringLiteral("committed"), true}};
                }
                return res;
            }
            void discardApproval(const QString &id) override { m_pending.remove(id); }
            void cancelPending() override { m_pending.clear(); }
            void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
            QHash<QString, Agent::ToolCall> m_pending;
            AgentToolSink m_sink;
        };

        PlanAuditEngine planEngine;
        AgentCompositeToolEngine composite;
        composite.addEngine(&planEngine);
        composite.setWorkflow(&workflow);
        composite.setAutoSafe(&authorizer);
        composite.setAutoSafeContext(QStringLiteral("session-1"), QStringLiteral("inst-1"));
        composite.setPermissionMode(AgentPermissionMode::Full);

        check(composite.invoke(callFor(beginStep.tool, beginStep.arguments)).status ==
                      AgentToolResult::Status::Ok &&
                  composite.invoke(callFor(writeStep.tool, writeStep.arguments)).status ==
                      AgentToolResult::Status::Ok &&
                  composite.invoke(callFor(verifyStep.tool, verifyStep.arguments)).status ==
                      AgentToolResult::Status::Ok,
              "PR3 审计：计划覆盖的 begin / write / verify 依次执行");
        const AgentToolResult finished = composite.invoke(callFor(
            QStringLiteral("repair.finish"),
            {{QStringLiteral("transactionId"), QStringLiteral("tx-plan-audit")},
             {QStringLiteral("action"), QStringLiteral("commit")}}));
        const QJsonObject audit = finished.data.value(QStringLiteral("autoSafeAudit")).toObject();
        const QJsonArray ops = audit.value(QStringLiteral("operations")).toArray();
        QStringList opTools;
        for (const QJsonValue &val : ops) {
            opTools.append(val.toObject().value(QStringLiteral("tool")).toString());
        }
        const QJsonObject auditVerify = audit.value(QStringLiteral("verification")).toObject();
        check(finished.status == AgentToolResult::Status::Ok &&
                  opTools.contains(QStringLiteral("repair.begin")) &&
                  opTools.contains(QStringLiteral("mods.setEnabled")) &&
                  opTools.contains(QStringLiteral("repair.verify")) &&
                  audit.value(QStringLiteral("launches")).toInt() == 1 &&
                  !auditVerify.contains(QStringLiteral("logTail")) &&
                  !auditVerify.contains(QStringLiteral("evidence")) &&
                  !auditVerify.value(QStringLiteral("runs")).toArray().first().toObject()
                       .contains(QStringLiteral("logTail")),
              "PR3 审计：计划覆盖写操作与 verify 均入账，且 verification 不含 logTail/evidence",
              opTools.join(QLatin1Char(',')));
    }
}
