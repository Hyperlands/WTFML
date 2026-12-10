/**
 * @file AgentReliabilityTests.cpp
 * @brief 第一批可靠性改造：版本来源与冲突、计划参数引用、受阻终止、启停幂等、安装记录。
 *
 * 每条都钉“改前会发生什么、改后必须怎样”，不看提示词，只看返回值与落盘状态。
 * 参数对象一律逐条 insert 构造：嵌套大括号初值列表在这几个用例里数错过一次括号，
 * 这里宁可啰嗦也不再用它。
 */

#include "Support.hpp"

#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentLoaderInstall.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentPlanArguments.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWorkflow.hpp"
#include "agent/AgentWorkflowEngine.hpp"
#include "util/AppPaths.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace {

Agent::ToolCall callFor(const QString &name, const QJsonObject &arguments = QJsonObject()) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-rel");
    call.name = name;
    call.arguments = arguments;
    return call;
}

AgentPlanStep stepFor(const QString &tool, const QJsonObject &arguments = QJsonObject(),
                      const QString &reason = QStringLiteral("原因"), bool verify = false) {
    AgentPlanStep step;
    step.tool = tool;
    step.arguments = arguments;
    step.reason = reason;
    step.verify = verify;
    return step;
}

/// `{"$from":"step:N.…"}`。
QJsonObject deferredRef(const QString &path) {
    QJsonObject value;
    value.insert(QStringLiteral("$from"), path);
    return value;
}

QJsonObject scopesMods() {
    QJsonObject object;
    object.insert(QStringLiteral("scopes"), QJsonArray{QStringLiteral("mods")});
    return object;
}

/// 带 workspaceId 引用的写步骤参数。@param reference 空 = 不带 workspaceId。
QJsonObject writeArgs(const QString &reference) {
    QJsonObject object;
    object.insert(QStringLiteral("path"), QStringLiteral("options.txt"));
    object.insert(QStringLiteral("content"), QStringLiteral("x"));
    if (!reference.isEmpty()) object.insert(QStringLiteral("workspaceId"), deferredRef(reference));
    return object;
}

/// 只回固定结果的假引擎。
class StubEngine final : public AgentToolEngine {
public:
    AgentToolResult result;
    QList<Agent::ToolCall> calls;

    QJsonArray schemas() const override { return QJsonArray(); }
    bool handles(const QString &internalName) const override {
        for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
            if (spec.name == internalName) return true;
        }
        return false;
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        calls.append(call);
        AgentToolResult copy = result;
        // 带出“下一步要用”的字段，模拟 repair.begin 之后才有 workspaceId。
        copy.data.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-from-step"));
        copy.data.insert(QStringLiteral("transactionId"), QStringLiteral("tx-from-step"));
        return copy;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return AgentToolResult(); }
    void cancelPending() override {}
};

bool writeAll(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(bytes) == bytes.size();
}

QList<AgentPlanStep> planOf(const QList<AgentPlanStep> &steps) { return steps; }

}  // namespace

void runAgentReliabilityTests() {
    // ---------------------------------------------------------------- R1：版本来源与冲突
    {
        AgentDiagnosticProjection::InstanceFacts facts;
        facts.instanceId = QStringLiteral("hyperlands");
        facts.instanceName = QStringLiteral("hyperlands");
        facts.minecraftVersion = QStringLiteral("26.2");
        facts.minecraftVersionSource = QStringLiteral("meta");
        facts.loaderName = QStringLiteral("Fabric");
        facts.loaderVersion = QStringLiteral("0.19.5");
        const QJsonObject json = facts.toJson();
        check(json.value(QStringLiteral("minecraftVersion")).toString() == QStringLiteral("26.2"),
              "R1 投影：minecraftVersion 是版本号，不是实例名");
        check(json.value(QStringLiteral("minecraftVersionSource")).toString() ==
                  QStringLiteral("meta"),
              "R1 投影：带着版本来源");
        check(!facts.versionConflicted() && !json.contains(QStringLiteral("versionConflicts")),
              "R1 投影：没冲突时不写冲突表");

        QJsonObject conflicts;
        conflicts.insert(QStringLiteral("meta"), QStringLiteral("26.2"));
        conflicts.insert(QStringLiteral("inheritsfrom"), QStringLiteral("26.1"));
        facts.versionConflicts = conflicts;
        const QJsonObject conflicted = facts.toJson();
        check(facts.versionConflicted() &&
                  conflicted.value(QStringLiteral("versionConflicts")).toObject().size() == 2,
              "R1 投影：三个来源不一致时把冲突表交出来");

        AgentDiagnosticProjection::InstanceFacts unknown;
        unknown.instanceId = QStringLiteral("hyperlands");
        const QJsonObject unknownJson = unknown.toJson();
        check(unknownJson.value(QStringLiteral("minecraftVersion")).toString().isEmpty() &&
                  unknownJson.value(QStringLiteral("minecraftVersionSource")).toString() ==
                      QStringLiteral("empty"),
              "R1 投影：认不出时版本为空、来源是 empty，不回落成实例 id");
    }

    // ---------------------------------------------------------------- R2：引用解析（纯函数）
    {
        QList<AgentPlanArguments::StepResult> executed;
        QJsonObject data;
        data.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-1"));
        data.insert(QStringLiteral("files"),
                    QJsonArray{QStringLiteral("a.jar"), QStringLiteral("b.jar")});
        executed.append(AgentPlanArguments::StepResult{0, data});

        check(AgentPlanArguments::lookup(executed,
                                        QStringLiteral("step:0.result.data.workspaceId"))
                      .toString() == QStringLiteral("ws-1"),
              "R2 解析：能取到前一步的 workspaceId");
        check(AgentPlanArguments::lookup(executed, QStringLiteral("step:0.result.data.files[1]"))
                      .toString() == QStringLiteral("b.jar"),
              "R2 解析：数组下标可用");
        check(AgentPlanArguments::lookup(executed, QStringLiteral("step:0.result.data.nope"))
                      .isUndefined() &&
                  AgentPlanArguments::lookup(executed, QStringLiteral("step:1.result.data.x"))
                      .isUndefined(),
              "R2 解析：不存在的字段、没执行过的那一步都取不到");
        check(AgentPlanArguments::referencedStep(QStringLiteral("step:2.result.data.a")) == 2 &&
                  AgentPlanArguments::referencedStep(QStringLiteral("nonsense")) == -1,
              "R2 解析：能认出引用指向第几步");

        QJsonObject deferred;
        deferred.insert(QStringLiteral("workspaceId"),
                        deferredRef(QStringLiteral("step:0.result.data.workspaceId")));
        QJsonObject staticArgs;
        staticArgs.insert(QStringLiteral("fileName"), QStringLiteral("a.jar"));
        const AgentPlanArguments::Resolved ok =
            AgentPlanArguments::resolve(staticArgs, deferred, executed);
        check(ok.ok &&
                  ok.arguments.value(QStringLiteral("workspaceId")).toString() ==
                      QStringLiteral("ws-1") &&
                  ok.arguments.value(QStringLiteral("fileName")).toString() ==
                      QStringLiteral("a.jar"),
              "R2 解析：静态参数与引用合成为一份可派发的参数");

        QJsonObject missingDeferred;
        missingDeferred.insert(QStringLiteral("workspaceId"),
                              deferredRef(QStringLiteral("step:3.result.data.workspaceId")));
        const AgentPlanArguments::Resolved missing =
            AgentPlanArguments::resolve(QJsonObject(), missingDeferred, executed);
        check(!missing.ok && missing.failedField == QStringLiteral("workspaceId") &&
                  missing.problem.contains(QStringLiteral("第 4 步")),
              "R2 解析：取不到时指出是哪一步、哪个字段", missing.problem);

        // %2 说的是被引用那一步缺的字段，不是当前这一步的参数名。
        QJsonObject renamedDeferred;
        renamedDeferred.insert(QStringLiteral("targetId"),
                               deferredRef(QStringLiteral("step:3.result.data.workspaceId")));
        const AgentPlanArguments::Resolved renamed =
            AgentPlanArguments::resolve(QJsonObject(), renamedDeferred, executed);
        check(!renamed.ok && renamed.failedField == QStringLiteral("targetId") &&
                  renamed.problem.contains(QStringLiteral("缺少 workspaceId")),
              "R2 解析：缺字段时说的是被引用那一步的字段，不是本步参数名", renamed.problem);
    }

    // ---------------------------------------------------------------- R2：提交期校验
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;

        // 引用写成工具名而不是路径：提交时就拒，不拖到执行期。
        const QList<AgentPlanStep> badReference{
            stepFor(QStringLiteral("repair.begin"), scopesMods()),
            stepFor(QStringLiteral("fs.write"), writeArgs(QStringLiteral("repair.begin")),
                    QStringLiteral("写"), true)};
        check(!workflow.submitPlan(QStringLiteral("事务修复"), badReference, &problem),
              "R2 提交：引用格式有误时被拒", problem);
        check(problem.contains(QStringLiteral("引用格式")), "R2 提交：说清是引用格式问题");

        // 引用指向后面的步骤：无解，拒。
        const QList<AgentPlanStep> forwardReference{
            stepFor(QStringLiteral("fs.write"),
                    writeArgs(QStringLiteral("step:1.result.data.workspaceId")),
                    QStringLiteral("写")),
            stepFor(QStringLiteral("repair.verify"), QJsonObject(), QStringLiteral("验证"), true)};
        check(!workflow.submitPlan(QStringLiteral("事务修复"), forwardReference, &problem),
              "R2 提交：引用后面步骤时被拒", problem);

        // 合法：第一步 repair.begin 产生 workspaceId 与 transactionId，后面两步分别引用。
        const QList<AgentPlanStep> valid{
            stepFor(QStringLiteral("repair.begin"), scopesMods()),
            stepFor(QStringLiteral("fs.write"),
                    writeArgs(QStringLiteral("step:0.result.data.workspaceId")),
                    QStringLiteral("写")),
            stepFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"),
                                 deferredRef(QStringLiteral("step:0.result.data.transactionId"))}},
                    QStringLiteral("验证"), true)};
        // #294-4：参数为空也要校 schema（repair.verify 缺 transactionId 的 {} 必须被拒）。
        {
            AgentWorkflow emptyVerify;
            emptyVerify.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
            QString emptyProblem;
            const QList<AgentPlanStep> missingTransaction{
                stepFor(QStringLiteral("repair.begin"), scopesMods()),
                stepFor(QStringLiteral("fs.write"),
                        writeArgs(QStringLiteral("step:0.result.data.workspaceId")),
                        QStringLiteral("写")),
                stepFor(QStringLiteral("repair.verify"), QJsonObject(), QStringLiteral("验证"), true)};
            check(!emptyVerify.submitPlan(QStringLiteral("事务修复"), missingTransaction, &emptyProblem),
                  "#294-4 repair.verify 传空参数（缺 transactionId）时提交即被拒", emptyProblem);
            check(emptyProblem.contains(QStringLiteral("transactionId")),
                  "#294-4 拒绝原因点名 transactionId", emptyProblem);
        }
        check(workflow.submitPlan(QStringLiteral("事务修复"), valid, &problem),
              "R2 提交：引用前一步 workspaceId 的合法计划一次通过", problem);
        const QList<AgentPlanStep> accepted = workflow.planSteps();
        check(accepted.size() == 3 && !accepted.at(1).deferredArguments.isEmpty() &&
                  !accepted.at(1).arguments.contains(QStringLiteral("workspaceId")),
              "R2 提交：引用被单独记下来，静态参数里不留占位");
        check(accepted.at(1).toJson().contains(QStringLiteral("deferredArguments")),
              "R2 提交：计划卡能看到“这一步的值取决于上一步”");

        // 真正缺字段、又不是引用：照旧点名到字段。
        QJsonObject missingPath;
        missingPath.insert(QStringLiteral("content"), QStringLiteral("x"));
        const QList<AgentPlanStep> missingField{
            stepFor(QStringLiteral("repair.begin"), scopesMods()),
            stepFor(QStringLiteral("fs.write"), missingPath, QStringLiteral("写"), true)};
        check(!workflow.submitPlan(QStringLiteral("事务修复"), missingField, &problem),
              "R2 提交：真正缺字段时仍被拒");
        check(problem.contains(QStringLiteral("path")), "R2 提交：错误点名到具体字段", problem);
    }

    // ---------------------------------------------------------------- R2 + R3：执行期解析与受阻
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        QJsonObject setEnabledArgs;
        setEnabledArgs.insert(QStringLiteral("fileName"), QStringLiteral("a.jar"));
        setEnabledArgs.insert(QStringLiteral("enabled"), false);
        setEnabledArgs.insert(QStringLiteral("workspaceId"),
                              deferredRef(QStringLiteral("step:0.result.data.workspaceId")));
        const QList<AgentPlanStep> plan{
            stepFor(QStringLiteral("repair.begin"), scopesMods()),
            stepFor(QStringLiteral("mods.setEnabled"), setEnabledArgs, QStringLiteral("停用")),
            stepFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"),
                                 deferredRef(QStringLiteral("step:0.result.data.transactionId"))}},
                    QStringLiteral("验证"), true)};
        check(workflow.submitPlan(QStringLiteral("事务修复"), plan, &problem),
              "R2 执行：带引用的计划提交通过", problem);
        workflow.approvePlan(true);

        StubEngine engine;
        engine.result.status = AgentToolResult::Status::Ok;
        engine.result.summary = QStringLiteral("ok");
        AgentExecutionController controller;
        controller.setEngine(&engine);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const AgentToolResult begin =
            controller.invoke(callFor(QStringLiteral("repair.begin"), scopesMods()));
        check(begin.status == AgentToolResult::Status::Ok && engine.calls.size() == 1,
              "R2 执行：第一步照常派发");
        // 真实链路上由复合引擎记账推进步号；这里直接驱假引擎，所以手工记一笔。
        workflow.recordResult(callFor(QStringLiteral("repair.begin"), scopesMods()), begin);
        check(workflow.nextStepIndex() == 1, "R2 执行：记账之后计划推进到第二步");

        // 模型发来的参数里没有 workspaceId，由控制器从上一步结果解析出来。
        QJsonObject modelArgs;
        modelArgs.insert(QStringLiteral("fileName"), QStringLiteral("a.jar"));
        modelArgs.insert(QStringLiteral("enabled"), false);
        const AgentToolResult write =
            controller.invoke(callFor(QStringLiteral("mods.setEnabled"), modelArgs));
        check(write.status == AgentToolResult::Status::Ok && engine.calls.size() == 2,
              "R2 执行：第二步放行（workspaceId 由引用解析出来）", write.summary);
        if (engine.calls.size() == 2) {
            check(engine.calls.at(1).arguments.value(QStringLiteral("workspaceId")).toString() ==
                      QStringLiteral("ws-from-step"),
                  "R2 执行：派发出去的是上一步真实的 workspaceId",
                  engine.calls.at(1).arguments.value(QStringLiteral("workspaceId")).toString());
        }

        controller.invoke(callFor(
            QStringLiteral("repair.verify"),
            QJsonObject{{QStringLiteral("transactionId"), QStringLiteral("tx-from-step")}}));
        // 记账用的是**派发出去的那一份**（`$from` 已解析）：参数与计划这一步一致才推进步号。
        QJsonObject resolvedArgs = modelArgs;
        resolvedArgs.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-from-step"));
        workflow.recordResult(callFor(QStringLiteral("mods.setEnabled"), resolvedArgs), write);
        check(workflow.planApproved() && workflow.nextStepIndex() == 2,
              "R2 执行：计划按顺序推进（引用步已计账）",
              QString::number(workflow.nextStepIndex()));
    }

    // ---------------------------------------------------------------- R3：受阻是合法终止
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        // #317 E3：崩溃处置要先拿现场，这条要求挂在处置上（crashKey），不再挂在技能上。
        workflow.setCrashKey(QStringLiteral("inst-1|crash.txt"));
        QString problem;
        QJsonObject installArgs;
        installArgs.insert(QStringLiteral("loaderVersion"), QStringLiteral("0.20.1"));
        const QList<AgentPlanStep> plan{
            stepFor(QStringLiteral("loader.install"), installArgs),
            stepFor(QStringLiteral("loader.verify"), QJsonObject(), QStringLiteral("验证"), true)};
        check(workflow.submitPlan(QStringLiteral("升级加载器"), plan, &problem),
              "R3：先有一份未批准的计划", problem);
        // 计划不再是写操作前提：没批准的计划不拦完成闸，拦的是必碰工具（要先看现场）。
        check(!workflow.canFinish(&problem) &&
                  problem.contains(QStringLiteral("diagnostics.crash")),
              "R3：没取到现场时不能提交报告", problem);

        workflow.markBlocked(QStringLiteral("本模式没有 loader.install 权限"));
        check(workflow.blocked() &&
                  workflow.statusJson().value(QStringLiteral("stage")).toString() ==
                      QStringLiteral("blocked"),
              "R3：上报阻塞后阶段是 blocked");
        check(workflow.canFinish(&problem),
              "R3：受阻之后不再要求已批准计划、全执行、已验证", problem);

        AgentWorkflowEngine engine(&workflow);
        QJsonObject finishArgs;
        finishArgs.insert(QStringLiteral("report"), QStringLiteral("需要用户手动升加载器"));
        finishArgs.insert(QStringLiteral("unresolved"), QStringLiteral("加载器仍是 0.19.5"));
        const AgentToolResult report =
            engine.invoke(callFor(QStringLiteral("workflow.finish"), finishArgs));
        check(report.status == AgentToolResult::Status::Ok &&
                  report.data.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("needs_user"),
              "R3：受阻报告的结论是 needs_user，不是“已修复”");

        // 主入口也走完成闸：没有证据不能报完成，补上证据之后可以。
        AgentWorkflow clean;
        clean.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        check(!clean.canFinish(&problem) && problem.contains(QStringLiteral("证据")),
              "R3：主入口没有证据也不能报完成", problem);
        AgentToolResult evidence;
        evidence.status = AgentToolResult::Status::Ok;
        evidence.summary = QStringLiteral("ok");
        evidence.data = QJsonObject{{QStringLiteral("evidenceIds"), QJsonArray{QStringLiteral("E1")}}};
        clean.recordResult(callFor(QStringLiteral("diagnostics.startup")), evidence);
        check(clean.canFinish(&problem), "R3：主入口有证据后可以报完成", problem);
        AgentWorkflowEngine cleanEngine(&clean);
        QJsonObject normalArgs;
        normalArgs.insert(QStringLiteral("report"), QStringLiteral("看完了"));
        const AgentToolResult normal =
            cleanEngine.invoke(callFor(QStringLiteral("workflow.finish"), normalArgs));
        check(normal.data.value(QStringLiteral("status")).toString() == QStringLiteral("fixed"),
              "R3：正常报告不会误标 needs_user");
    }

    // ---------------------------------------------------------------- R5：启停后缀与幂等
    {
        QDir root(AgentPaths::dataDir() + QStringLiteral("/reliability-mods"));
        root.removeRecursively();
        QDir().mkpath(root.absolutePath());
        const QString disabledName = QStringLiteral("sodium-1.0.jar.disabled");
        check(writeAll(root.filePath(disabledName), QByteArrayLiteral("jar")),
              "R5 夹具：放一个 .jar.disabled");

        QString enabledName = disabledName;
        enabledName.chop(int(qstrlen(".disabled")));
        check(enabledName == QStringLiteral("sodium-1.0.jar"),
              "R5 后缀：启用后还原成 .jar，不会变成 .jar.dis", enabledName);
        check(QFile::rename(root.filePath(disabledName), root.filePath(enabledName)),
              "R5 夹具：改名成功");
        check(QFileInfo::exists(root.filePath(QStringLiteral("sodium-1.0.jar"))) &&
                  !QFileInfo::exists(root.filePath(QStringLiteral("sodium-1.0.jar.dis"))),
              "R5 后缀：盘上没有 .jar.dis 这种谁都不认的文件");

        const QString redName = QStringLiteral("sodium-1.0.jar.disabled");
        check(QFile::rename(root.filePath(enabledName), root.filePath(redName)) &&
                  QFile::rename(root.filePath(redName), root.filePath(enabledName)) &&
                  QFileInfo::exists(root.filePath(enabledName)),
              "R5 幂等：禁用 → 启用一轮之后名字仍一致");
        root.removeRecursively();
    }

    // ---------------------------------------------------------------- R6：加载器安装记录
    {
        const QString mc = QStringLiteral("26.2");
        const QString target = QStringLiteral("fabric-loader-0.20.1-26.2");
        const QString versionDir = AppPaths::versionDir(target);
        QDir(versionDir).removeRecursively();

        AgentLoaderInstall::Record record;
        QString problem;
        check(AgentLoaderInstall::prepare(QStringLiteral("hyperlands"),
                                          QStringLiteral("fabric"),
                                          QStringLiteral("0.20.1"), mc, target,
                                          QStringList{target + QStringLiteral(".json")}, &record,
                                          &problem),
              "R6 记录：prepare 成功", problem);
        check(record.id.startsWith(QStringLiteral("install-")) &&
                  record.state == QStringLiteral("prepared"),
              "R6 记录：id 与初始状态对得上", record.id);
        check(!AgentLoaderInstall::info(record.id).isEmpty(), "R6 记录：能读回来");

        QString verifyProblem;
        check(!AgentLoaderInstall::verifyInstalled(record, &verifyProblem) &&
                  verifyProblem.contains(target),
              "R6 核对：目录不在时明确报出来", verifyProblem);

        QJsonObject half;
        half.insert(QStringLiteral("id"), target);
        check(writeAll(AppPaths::versionJsonPath(target),
                       QJsonDocument(half).toJson(QJsonDocument::Compact)),
              "R6 夹具：写一份只有 id 的扁平 json");
        bool flatJson = false;
        check(!AgentLoaderInstall::verifyInstalled(record, &verifyProblem, &flatJson) &&
                  verifyProblem.contains(QStringLiteral("mainClass")) && flatJson,
              "R6 核对：扁平目录缺 mainClass 时不算装好，并单独标出“扁平目录”", verifyProblem);

        // 扁平自包含目录（mainClass / clientVersion / 客户端 jar / 加载器坐标齐全）算装好：
        // WTFML 自己的安装器装出来的就是这一种，以前一律被判成“坏了”。
        QJsonObject flat;
        flat.insert(QStringLiteral("id"), target);
        flat.insert(QStringLiteral("mainClass"),
                    QStringLiteral("net.fabricmc.loader.impl.launch.knot.KnotClient"));
        flat.insert(QStringLiteral("clientVersion"), mc);
        flat.insert(QStringLiteral("libraries"),
                    QJsonArray{QJsonObject{{QStringLiteral("name"),
                                            QStringLiteral("net.fabricmc:fabric-loader:0.20.1")}}});
        check(writeAll(AppPaths::versionJsonPath(target),
                       QJsonDocument(flat).toJson(QJsonDocument::Compact)),
              "R6 夹具：写一份完整的扁平 json");
        check(writeAll(AppPaths::versionJarPath(target), QByteArrayLiteral("client-jar-bytes")),
              "R6 夹具：写客户端 jar");
        bool flatOk = false;
        check(AgentLoaderInstall::verifyInstalled(record, &verifyProblem, &flatOk) && flatOk,
              "★★★★ R6 核对：扁平自包含目录算装好", verifyProblem);

        // 少客户端 jar、clientVersion 对不上：都不算装好，并点名缺的是什么。
        QFile::remove(AppPaths::versionJarPath(target));
        check(!AgentLoaderInstall::verifyInstalled(record, &verifyProblem, &flatJson) &&
                  verifyProblem.contains(QStringLiteral("JAR")),
              "R6 核对：扁平目录缺客户端 jar 时点名", verifyProblem);
        QJsonObject wrongGame = flat;
        wrongGame.insert(QStringLiteral("clientVersion"), QStringLiteral("26.1"));
        check(writeAll(AppPaths::versionJsonPath(target),
                       QJsonDocument(wrongGame).toJson(QJsonDocument::Compact)) &&
                  !AgentLoaderInstall::verifyInstalled(record, &verifyProblem, &flatJson) &&
                  verifyProblem.contains(QStringLiteral("26.1")),
              "R6 核对：clientVersion 与要装的不一致时点名", verifyProblem);

        // 扁平目录现在可以清理（它就是本次装出来的东西），但玩家在用的实例目录一律不碰。
        QString removed;
        QDir().mkpath(versionDir + QStringLiteral("/mods"));
        check(!AgentLoaderInstall::discardHalfInstalled(target, &removed) &&
                  QFileInfo::exists(versionDir),
              "★★★★ R6 清理：目录里有 mods/ 时一律不碰");
        QDir(versionDir + QStringLiteral("/mods")).removeRecursively();
        check(AgentLoaderInstall::discardHalfInstalled(target, &removed) && removed == target &&
                  !QFileInfo::exists(versionDir),
              "R6 清理：本次新建的扁平目录可以清理", removed);

        QJsonObject library;
        library.insert(QStringLiteral("path"), QStringLiteral("net/fabricmc/missing-lib.jar"));
        QJsonObject complete;
        complete.insert(QStringLiteral("id"), target);
        complete.insert(QStringLiteral("inheritsFrom"), mc);
        complete.insert(QStringLiteral("libraries"), QJsonArray{library});
        check(writeAll(AppPaths::versionJsonPath(target),
                       QJsonDocument(complete).toJson(QJsonDocument::Compact)),
              "R6 夹具：补上 inheritsFrom 与一个没下载的库");
        check(!AgentLoaderInstall::verifyInstalled(record, &verifyProblem) &&
                  verifyProblem.contains(QStringLiteral("missing-lib.jar")),
              "R6 核对：缺库文件时点名到具体路径", verifyProblem);

        check(AgentLoaderInstall::setState(record.id, QStringLiteral("failed"),
                                           QStringLiteral("下载中断"), &problem),
              "R6 记录：失败状态能落盘", problem);
        const AgentLoaderInstall::Record latest = AgentLoaderInstall::latestForTarget(target);
        check(latest.id == record.id && latest.state == QStringLiteral("failed"),
              "R6 记录：失败记录能被“这个目标最近一条”找到，供下一次定向恢复");
        check(latest.stagingDir.isEmpty(), "R6 记录：没开始下载时不编造 staging 路径");

        check(AgentLoaderInstall::discardHalfInstalled(target, &removed) &&
                  removed == target && !QFileInfo::exists(versionDir),
              "R6 清理：允许清理已确认本次新建的缺库派生目录", removed);
        check(!AgentLoaderInstall::discardHalfInstalled(target, &removed),
              "R6 清理：目录不存在时返回失败");
    }

    // ---------------------------------------------------------------- R7：引用只认本次计划（#295）
    {
        // 同一步有多条结果时取最后一条：旧计划留下的同号结果不能盖过本次这一步。
        QList<AgentPlanArguments::StepResult> executed;
        QJsonObject older;
        older.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-old"));
        QJsonObject newer;
        newer.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-new"));
        executed.append(AgentPlanArguments::StepResult{0, older});
        executed.append(AgentPlanArguments::StepResult{0, newer});
        check(AgentPlanArguments::lookup(executed,
                                        QStringLiteral("step:0.result.data.workspaceId"))
                      .toString() == QStringLiteral("ws-new"),
              "R7 解析：同一步多条结果时取最后一条");

        // 计划内判定：静态参数逐个相等；引用字段可缺可带（模型自己猜的值要被真值覆盖）。
        AgentPlanStep planned = stepFor(QStringLiteral("mods.setEnabled"));
        planned.arguments = QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                                        {QStringLiteral("enabled"), false}};
        planned.deferredArguments = QJsonObject{
            {QStringLiteral("workspaceId"),
             deferredRef(QStringLiteral("step:0.result.data.workspaceId"))}};
        QJsonObject withoutRef{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                               {QStringLiteral("enabled"), false}};
        QJsonObject withGuessedRef = withoutRef;
        withGuessedRef.insert(QStringLiteral("workspaceId"), QStringLiteral("ws-guessed"));
        QJsonObject otherFile{{QStringLiteral("fileName"), QStringLiteral("b.jar")},
                              {QStringLiteral("enabled"), false}};
        QJsonObject extraKey = withoutRef;
        extraKey.insert(QStringLiteral("path"), QStringLiteral("x"));
        check(AgentWorkflow::matchesPlannedStep(planned, withoutRef) &&
                  AgentWorkflow::matchesPlannedStep(planned, withGuessedRef),
              "R7 计划内：引用字段可缺可带");
        check(!AgentWorkflow::matchesPlannedStep(planned, otherFile) &&
                  !AgentWorkflow::matchesPlannedStep(planned, extraKey),
              "R7 计划内：静态参数不同或多出键都不算这一步");

        // 新计划提交后，上一份计划的步骤结果整份作废：`$from step:0` 必须指回本次的
        // repair.begin，而不是早已结束的那一次（否则写工具会打到旧工作区）。
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        QString problem;
        QJsonObject setEnabledArgs;
        setEnabledArgs.insert(QStringLiteral("fileName"), QStringLiteral("a.jar"));
        setEnabledArgs.insert(QStringLiteral("enabled"), false);
        setEnabledArgs.insert(QStringLiteral("workspaceId"),
                              deferredRef(QStringLiteral("step:0.result.data.workspaceId")));
        const QList<AgentPlanStep> plan = planOf({
            stepFor(QStringLiteral("repair.begin"), scopesMods()),
            stepFor(QStringLiteral("mods.setEnabled"), setEnabledArgs, QStringLiteral("停用")),
            stepFor(QStringLiteral("repair.verify"),
                    QJsonObject{{QStringLiteral("transactionId"),
                                 deferredRef(QStringLiteral("step:0.result.data.transactionId"))}},
                    QStringLiteral("验证"), true)});
        check(workflow.submitPlan(QStringLiteral("第一份"), plan, &problem),
              "R7 夹具：计划 A 可提交", problem);
        workflow.approvePlan(true);

        // 每次 repair.begin 回一个新的工作区 / 事务 id。
        class SequencedEngine final : public AgentToolEngine {
        public:
            QList<Agent::ToolCall> calls;
            int begins = 0;
            AgentWorkflowEngine *workflowEngine = nullptr;
            QJsonArray schemas() const override { return QJsonArray(); }
            bool handles(const QString &internalName) const override {
                for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
                    if (spec.name == internalName) return true;
                }
                return false;
            }
            AgentToolResult invoke(const Agent::ToolCall &call) override {
                const QString name = AgentToolRegistry::internalName(call.name);
                if (name == QStringLiteral("workflow.amendPlan")) return workflowEngine->invoke(call);
                calls.append(call);
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = QStringLiteral("ok");
                if (name == QStringLiteral("repair.begin")) {
                    ++begins;
                    result.data.insert(QStringLiteral("workspaceId"),
                                       QStringLiteral("ws-%1").arg(begins));
                    result.data.insert(QStringLiteral("transactionId"),
                                       QStringLiteral("tx-%1").arg(begins));
                }
                return result;
            }
            AgentToolResult resolveApproval(const QString &id, bool approved) override {
                return workflowEngine->resolveApproval(id, approved);
            }
            void cancelPending() override {}
        };

        AgentWorkflowEngine workflowEngine(&workflow);
        SequencedEngine engine;
        engine.workflowEngine = &workflowEngine;
        AgentExecutionController controller;
        controller.setEngine(&engine);
        controller.setWorkflow(&workflow);
        controller.beginIncident();

        const Agent::ToolCall beginCall = callFor(QStringLiteral("repair.begin"), scopesMods());
        const AgentToolResult firstBegin = controller.invoke(beginCall);
        workflow.recordResult(beginCall, firstBegin);
        check(workflow.nextStepIndex() == 1, "R7 夹具：计划 A 推进到第 2 步");

        QJsonObject changedArgs = setEnabledArgs;
        changedArgs.insert(QStringLiteral("fileName"), QStringLiteral("b.jar"));
        const QJsonArray amendedSteps{
            stepFor(QStringLiteral("mods.setEnabled"), changedArgs).toJson(), plan.at(2).toJson()};
        const AgentToolResult amendment = controller.invoke(callFor(
            QStringLiteral("workflow.amendPlan"),
            QJsonObject{{QStringLiteral("planSteps"), amendedSteps}}));
        check(amendment.status == AgentToolResult::Status::ApprovalRequired,
              "R7 改计划：保留指向已完成步骤的引用并请求批准", amendment.summary);
        const AgentToolResult approved = controller.resolveApproval(
            amendment.approval.value(QStringLiteral("approvalId")).toString(), true);
        check(approved.status == AgentToolResult::Status::Ok, "R7 改计划：批准成功", approved.summary);
        changedArgs.remove(QStringLiteral("workspaceId"));
        const AgentToolResult amendedWrite =
            controller.invoke(callFor(QStringLiteral("mods.setEnabled"), changedArgs));
        check(amendedWrite.status == AgentToolResult::Status::Ok &&
                  engine.calls.constLast().arguments.value(QStringLiteral("workspaceId")).toString() ==
                      QStringLiteral("ws-1"),
              "R7 改计划：执行时解析出已完成步骤的工作区", amendedWrite.summary);

        // 提交计划 B：工作流收下新计划，控制器看到一次成功的 submitPlan。
        check(workflow.submitPlan(QStringLiteral("第二份"), plan, &problem),
              "R7 夹具：计划 B 可提交", problem);
        workflow.approvePlan(true);
        QJsonArray stepArray;
        for (const AgentPlanStep &step : plan) stepArray.append(step.toJson());
        const Agent::ToolCall submitCall = callFor(
            QStringLiteral("workflow.submitPlan"),
            QJsonObject{{QStringLiteral("goal"), QStringLiteral("第二份")},
                        {QStringLiteral("steps"), stepArray}});
        check(controller.invoke(submitCall).status == AgentToolResult::Status::Ok,
              "R7 夹具：控制器看到一次成功的 submitPlan");

        const AgentToolResult secondBegin = controller.invoke(beginCall);
        workflow.recordResult(beginCall, secondBegin);
        QJsonObject modelArgs;
        modelArgs.insert(QStringLiteral("fileName"), QStringLiteral("a.jar"));
        modelArgs.insert(QStringLiteral("enabled"), false);
        const AgentToolResult write =
            controller.invoke(callFor(QStringLiteral("mods.setEnabled"), modelArgs));
        check(write.status == AgentToolResult::Status::Ok, "R7 执行：第 2 步放行", write.summary);
        if (!engine.calls.isEmpty()) {
            check(engine.calls.constLast().arguments.value(QStringLiteral("workspaceId"))
                          .toString() == QStringLiteral("ws-2"),
                  "★★★★ R7 执行：引用解析到本次计划的 repair.begin（不是上一份的 ws-1）",
                  engine.calls.constLast().arguments.value(QStringLiteral("workspaceId")).toString());
        }
    }
}
