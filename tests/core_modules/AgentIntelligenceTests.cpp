/**
 * @file AgentIntelligenceTests.cpp
 * @brief 智能化一批：错误分类、处置状态落盘与证据新鲜度、验证里程碑、审批分档、
 *        版本列表过滤分页、项目号解析的本地部分、兼容版本集求解。
 *
 * 断言看结果（返回值、落盘文件、约束是否真的满足），不看提示词。
 */

#include "Support.hpp"

#include "agent/AgentApprovalPolicy.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentModSolve.hpp"
#include "agent/AgentModToolEngine.hpp"
#include "agent/AgentPaths.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentToolError.hpp"
#include "agent/AgentWorkflow.hpp"
#include "operations/ModVersionDeclaration.hpp"
#include "util/AppPaths.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>

namespace {

AgentToolResult failedResult(Agent::ErrorKind kind, const QString &message,
                            const QJsonObject &data = QJsonObject()) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    result.data = data;
    return result;
}

bool writeAll(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(bytes) == bytes.size();
}

AgentModSolve::Candidate candidate(const QString &modId, const QString &version,
                                   const QString &gameVersion = QStringLiteral("26.2")) {
    AgentModSolve::Candidate value;
    value.projectId = QStringLiteral("proj-") + modId;
    value.modId = modId;
    value.versionId = modId + QLatin1Char('-') + version;
    value.versionNumber = version;
    value.gameVersions = {gameVersion};
    value.loaders = {QStringLiteral("fabric")};
    return value;
}

AgentModSolve::Installed installed(const QString &modId, const QString &version,
                                   const QStringList &provides = QStringList()) {
    AgentModSolve::Installed value;
    value.modId = modId;
    value.fileName = modId + QStringLiteral(".jar");
    value.version = version;
    value.enabled = true;
    value.provides = provides;
    return value;
}

Agent::ToolCall toolCall(const QString &name, const QJsonObject &arguments = {}) {
    Agent::ToolCall call;
    call.id = QStringLiteral("call-b24");
    call.name = name;
    call.arguments = arguments;
    return call;
}

/// 执行控制器给某个工具算出来的额度（`statusJson()` 的 `budgets` 那一格，只含用过的工具）。
int budgetOf(const AgentExecutionController &controller, const QString &internal) {
    return controller.statusJson()
        .value(QStringLiteral("budgets"))
        .toObject()
        .value(internal)
        .toObject()
        .value(QStringLiteral("limit"))
        .toInt();
}

/// #209 B2-4：只认 `logs.search`，每次回一条证据的假引擎；用来观察执行控制器的账本。
class EvidenceEngine final : public AgentToolEngine {
public:
    QJsonArray schemas() const override { return {}; }
    bool handles(const QString &internalName) const override {
        return internalName == QLatin1String("logs.search");
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        Q_UNUSED(call);
        ++invokes;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("ok");
        result.data = QJsonObject{
            {QStringLiteral("evidence"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")},
                                    {QStringLiteral("kind"), QStringLiteral("tool")}}}}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}

    int invokes = 0;
};

}  // namespace

void runAgentIntelligenceTests() {
    // ---------------------------------------------------------------- R11 错误分类
    {
        // 参数错：改完能再来，但不是"到此为止"，也不是"可以原样重试"。
        const AgentToolResult invalid = failedResult(
            Agent::ErrorKind::ToolError, QStringLiteral("参数无效"),
            QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("invalid_arguments")}});
        const AgentToolError::Info info = AgentToolError::describe(invalid);
        check(info.code == AgentToolError::Code::InvalidArguments && !info.retryable &&
                  !info.terminal,
              "R11：参数错 = 不可原样重试、但不终止", info.key);

        // 不支持的：到此为止 —— 同一调用不再执行第二次。
        const AgentToolResult unsupported = failedResult(
            Agent::ErrorKind::ToolError, QStringLiteral("本模式不支持"),
            QJsonObject{{QStringLiteral("errorCode"), QStringLiteral("unsupported_operation")}});
        check(AgentToolError::isTerminal(unsupported),
              "R11：unsupported_operation 是终止错误");
        // 网络错：允许重试，且有次数上限。
        const AgentToolResult network = failedResult(Agent::ErrorKind::Network,
                                                     QStringLiteral("断网"));
        const AgentToolError::Info networkInfo = AgentToolError::describe(network);
        check(networkInfo.code == AgentToolError::Code::NetworkError && networkInfo.retryable &&
                  networkInfo.maxRetries > 0 && !networkInfo.terminal,
              "R11：网络错可重试且有上限", QString::number(networkInfo.maxRetries));

        // 缺上下文要补证据；权限错要授权；事务冲突要收尾。
        check(AgentToolError::infoFor(AgentToolError::Code::MissingRequiredContext).needsEvidence,
              "R11：缺上下文要求先补证据");
        check(AgentToolError::infoFor(AgentToolError::Code::PermissionDenied).needsApproval,
              "R11：权限错要求授权");
        check(AgentToolError::infoFor(AgentToolError::Code::TransactionConflict).terminal,
              "R11：事务冲突终止（先收尾再谈）");
        // #221：求解器没算出可行方案不是终结错 —— 换掉候选可以再解一次。
        const AgentToolError::Code noSolutionCode =
            AgentToolError::codeFromKey(QStringLiteral("no_solution"));
        const AgentToolError::Info noSolutionInfo = AgentToolError::infoFor(noSolutionCode);
        check(noSolutionCode != AgentToolError::Code::None && noSolutionInfo.retryable &&
                  !noSolutionInfo.terminal,
              "R11：no_solution 可重试且不终结", noSolutionInfo.key);
        // 每个码都有稳定 key 且可反查（落盘要靠它）。
        bool keysRoundTrip = true;
        for (const AgentToolError::Code code :
             {AgentToolError::Code::InvalidArguments,
              AgentToolError::Code::MissingRequiredContext,
              AgentToolError::Code::UnsupportedOperation,
              AgentToolError::Code::NetworkError, AgentToolError::Code::NotFound,
              AgentToolError::Code::PermissionDenied, AgentToolError::Code::IntegrityFailure,
              AgentToolError::Code::Timeout, AgentToolError::Code::TransactionConflict,
              noSolutionCode}) {
            const AgentToolError::Info one = AgentToolError::infoFor(code);
            if (one.key.isEmpty() || AgentToolError::codeFromKey(one.key) != code) {
                keysRoundTrip = false;
            }
        }
        check(keysRoundTrip, "R11：错误码的 key 可往返");

        // annotate 把分类挂到结果上，且幂等。
        AgentToolResult annotated = failedResult(Agent::ErrorKind::Network, QStringLiteral("断网"));
        AgentToolError::annotate(&annotated);
        check(annotated.data.value(QStringLiteral("errorCode")).toString() ==
                      QStringLiteral("network_error") &&
                  annotated.data.value(QStringLiteral("retryable")).toBool(),
              "R11：annotate 把分类字段挂进结果");
        AgentToolError::annotate(&annotated);
        check(annotated.data.value(QStringLiteral("errorCode")).toString() ==
                  QStringLiteral("network_error"),
              "R11：annotate 幂等");
        // 成功的调用不该被加错误字段。
        AgentToolResult okResult;
        okResult.status = AgentToolResult::Status::Ok;
        AgentToolError::annotate(&okResult);
        check(!okResult.data.contains(QStringLiteral("errorCode")),
              "R11：成功结果不加错误字段");
    }

    // ---------------------------------------------------------------- R7 状态落盘
    {
        QTemporaryDir sandbox;
        check(sandbox.isValid(), "R7 夹具：临时目录");
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-1");

        // 没有状态文件不是错误：第一次处置本来就没有。
        AgentRepairState::State empty;
        QString problem;
        check(!store.load(sessionId, &empty, &problem) && !empty.isValid() && problem.isEmpty(),
              "R7：没有状态文件时返回空状态，不算错误");

        AgentRepairState::State state = AgentRepairState::fresh(sessionId,
                                                               QStringLiteral("hyperlands"),
                                                               QStringLiteral("crash-rescue"));
        check(state.incidentId.startsWith(QStringLiteral("incident-")) &&
                  state.stage == QStringLiteral("collecting"),
              "R7：新处置有 incidentId 与初始阶段", state.incidentId);

        AgentRepairState::Evidence evidence;
        evidence.key = QStringLiteral("diagnostics.crashSnapshot\n{}");
        evidence.tool = QStringLiteral("diagnostics.crashSnapshot");
        evidence.fingerprint = QStringLiteral("fp-1");
        evidence.summary = QStringLiteral("崩溃在 mod_initialization");
        evidence.evidenceIds = {QStringLiteral("E1")};
        state.evidence.insert(evidence.key, evidence);
        state.stage = QStringLiteral("diagnosing");
        state.transactionId = QStringLiteral("tx-1");
        QJsonObject diagnosis;
        diagnosis.insert(QStringLiteral("signature"), QStringLiteral("crash:x|phase:mod_initialization"));
        state.diagnosis = diagnosis;

        check(store.save(sessionId, state, &problem), "R7：状态能落盘", problem);
        check(QFileInfo::exists(store.pathFor(sessionId)), "R7：落盘路径是 sessions/<id>.state.json");

        AgentRepairState::State loaded;
        check(store.load(sessionId, &loaded, &problem) && loaded.isValid(),
              "R7：能读回来", problem);
        check(loaded.stage == QStringLiteral("diagnosing") &&
                  loaded.transactionId == QStringLiteral("tx-1") &&
                  loaded.evidence.contains(evidence.key),
              "R7：阶段、事务、证据都保住了");
        check(loaded.evidence.value(evidence.key).fingerprint == QStringLiteral("fp-1"),
              "R7：证据带着采集时的指纹");

        // 重置换新的一次处置，但保留实例归属。
        AgentRepairState::State reset;
        check(store.reset(sessionId, &reset, &problem) && reset.isValid() &&
                  reset.incidentId != state.incidentId &&
                  reset.instanceId == state.instanceId && reset.evidence.isEmpty(),
              "R7：reset 换 incidentId、清证据、留实例归属");

        // 非法会话 id 不写盘（它同时是文件名）。
        check(store.pathFor(QStringLiteral("../escape")).isEmpty(),
              "R7：非法会话 id 不给路径");
        check(!store.save(QStringLiteral("../escape"), state, &problem),
              "R7：非法会话 id 拒绝写盘");
    }

    // ---------------------------------------------------------------- #221 第 4、8 项：会话之间不串状态
    {
        // 新建会话：盘上没有状态文件，入口必须给 fresh()，不是"空状态"。
        const AgentRepairState::State newSession = AgentRepairState::stateForSession(
            AgentRepairState::State{}, QStringLiteral("session-b"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        check(newSession.isValid() && newSession.sessionId == QStringLiteral("session-b") &&
                  newSession.instanceId == QStringLiteral("inst-1") && newSession.evidence.isEmpty(),
              "第 4 项：新会话没有状态文件时用 fresh() 覆盖内存状态", newSession.incidentId);

        // 换过实例的旧状态也不沿用（那是另一次事故的账）。
        AgentRepairState::State other = AgentRepairState::fresh(
            QStringLiteral("session-c"), QStringLiteral("inst-A"), QStringLiteral("crash-rescue"));
        AgentRepairState::Evidence evidence;
        evidence.key = QStringLiteral("loader.inspect\n{}");
        evidence.tool = QStringLiteral("loader.inspect");
        evidence.summary = QStringLiteral("fabric 0.16.9");
        other.evidence.insert(evidence.key, evidence);
        other.transactionId = QStringLiteral("tx-stale");
        const AgentRepairState::State moved = AgentRepairState::stateForSession(
            other, QStringLiteral("session-d"), QStringLiteral("inst-B"), QStringLiteral("crash-rescue"));
        check(moved.evidence.isEmpty() && moved.instanceId == QStringLiteral("inst-B") &&
                  moved.incidentId != other.incidentId,
              "第 4 项：换了实例的旧状态按新的一次处置重来");

        // 同一个会话、同一个实例：原样接着用。
        check(AgentRepairState::stateForSession(other, QStringLiteral("session-c"),
                                                QStringLiteral("inst-A"),
                                                QStringLiteral("crash-rescue"))
                      .incidentId == other.incidentId,
              "第 4 项：同一会话同一实例的状态照用");

        // 阶段只作说明文字：`completed` 也照样算"有进度"，没有证据才算没有。
        AgentRepairState::State done = other;
        done.stage = QStringLiteral("completed");
        check(AgentRepairState::hasResumeProgress(done),
              "第 8 项：阶段不参与判断（completed 也可能还没收尾）");
        check(!AgentRepairState::hasResumeProgress(AgentRepairState::fresh(
                  QStringLiteral("session-e"), QStringLiteral("inst-A"), QStringLiteral("crash-rescue"))),
              "第 8 项：没有证据就没有恢复说明");

        // 恢复说明：固定英文，只进 modelContext，事务 id 用现查的那一份。
        Agent::Message message;
        message.content = QStringLiteral("继续");
        AgentRepairState::attachResumeNotice(&message, other, QStringLiteral("tx-live"),
                                             QStringLiteral("ws-live"));
        check(message.content == QStringLiteral("继续"),
              "第 4 项：恢复说明不进 content（气泡里还是用户自己那句话）", message.content);
        check(message.modelContext.contains(QStringLiteral("tx-live")) &&
                  message.modelContext.contains(QStringLiteral("ws-live")) &&
                  message.modelContext.contains(QStringLiteral("loader.inspect")),
              "第 4 项：恢复说明带事务、工作区与已有证据", message.modelContext);
        check(!message.modelContext.contains(QStringLiteral("tx-stale")),
              "第 8 项：事务 id 用现查的，不用状态文件里的副本", message.modelContext);
        bool hasChinese = false;
        for (const QChar ch : message.modelContext) {
            if (ch.unicode() >= 0x4E00 && ch.unicode() <= 0x9FFF) hasChinese = true;
        }
        check(!hasChinese, "第 4 项：恢复说明固定英文、不走翻译", message.modelContext);

        // 加密会话落盘前把证据摘要去掉。
        const AgentRepairState::State redacted = AgentRepairState::withoutEvidenceSummaries(other);
        check(redacted.evidence.value(evidence.key).summary.isEmpty() &&
                  !redacted.evidence.value(evidence.key).tool.isEmpty() &&
                  redacted.evidence.value(evidence.key).fingerprint == evidence.fingerprint,
              "第 9 项：加密会话不存证据摘要原文，指纹与工具名照旧");
        check(!other.evidence.value(evidence.key).summary.isEmpty(),
              "第 9 项：只在落盘那一份上去掉，内存里的不动");
    }

    // ---------------------------------------------------------------- #209 B2-4 P3：新的一次处置清内存账本
    {
        EvidenceEngine engine;
        AgentExecutionController controller;
        controller.setEngine(&engine);
        controller.beginIncident();

        const Agent::ToolCall search = toolCall(
            QStringLiteral("logs.search"), {{QStringLiteral("query"), QStringLiteral("ERROR")}});
        const AgentToolResult first = controller.invoke(search);
        check(first.status == AgentToolResult::Status::Ok &&
                  controller.evidenceIds() == QStringList{QStringLiteral("E1")},
              "B2-4：处置里采到的证据 id 记进了账",
              controller.evidenceIds().join(QStringLiteral(",")));

        // 先跑一次，`budgets` 里才会有这一项；这时是默认额度。
        const int baseBudget = budgetOf(controller, QStringLiteral("logs.search"));
        check(baseBudget > 0, "B2-4：logs.search 有默认预算", QString::number(baseBudget));
        controller.invoke(toolCall(QStringLiteral("workflow.requestBudget"),
                                   {{QStringLiteral("tool"), QStringLiteral("logs.search")},
                                    {QStringLiteral("reason"), QStringLiteral("同一条日志要看两遍")},
                                    {QStringLiteral("extraCalls"), 3}}));
        check(budgetOf(controller, QStringLiteral("logs.search")) == baseBudget + 3,
              "B2-4：申请到的追加额度当场生效",
              QString::number(budgetOf(controller, QStringLiteral("logs.search"))));

        // 新的一次处置：上一次的证据 id 与追加额度都不跟过来。
        controller.beginIncident();
        check(controller.evidenceIds().isEmpty(), "B2-4：新的一次处置没有上一次的证据 id",
              controller.evidenceIds().join(QStringLiteral(",")));
        const AgentToolResult again = controller.invoke(search);
        const int afterReset = budgetOf(controller, QStringLiteral("logs.search"));
        check(again.status == AgentToolResult::Status::Ok && afterReset == baseBudget,
              "B2-4：新的一次处置没有上一次的追加额度", QString::number(afterReset));
    }

    // ---------------------------------------------------------------- R7/R12 现场指纹
    {
        QTemporaryDir sandbox;
        QDir root(sandbox.path());
        const QString versionDir = root.filePath(QStringLiteral("version"));
        const QString jsonPath = versionDir + QStringLiteral("/inst.json");
        check(QDir().mkpath(versionDir + QStringLiteral("/mods")) &&
                  writeAll(jsonPath, QByteArrayLiteral("{\"id\":\"inst\"}")) &&
                  writeAll(versionDir + QStringLiteral("/mods/a.jar"), QByteArrayLiteral("aaa")),
              "R7 指纹夹具：造一个实例目录");

        const QString first = AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
        check(!first.isEmpty(), "R7 指纹：算得出来", first.left(16));
        check(AgentRepairState::fingerprintOfInstance(versionDir, jsonPath) == first,
              "R7 指纹：什么都没改时一致（这就是\"证据仍有效\"的判据）");

        // 加一个模组 = 现场变了。
        check(writeAll(versionDir + QStringLiteral("/mods/b.jar"), QByteArrayLiteral("bbb")),
              "R7 指纹夹具：再加一个模组");
        const QString afterMod = AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
        check(afterMod != first && !afterMod.isEmpty(),
              "R7 指纹：模组清单变了指纹就变");

        // 改版本 json（换加载器）也算变了。
        check(writeAll(jsonPath, QByteArrayLiteral("{\"id\":\"inst\",\"inheritsFrom\":\"fabric\"}")),
              "R7 指纹夹具：改版本 json");
        check(AgentRepairState::fingerprintOfInstance(versionDir, jsonPath) != afterMod,
              "R7 指纹：版本 json 变了指纹就变");

        // 目录不存在时返回空（空 = 不确定，不当成"没变"）。
        check(AgentRepairState::fingerprintOfInstance(root.filePath(QStringLiteral("nope")),
                                                      jsonPath)
                      .isEmpty(),
              "R7 指纹：目录不在时返回空，不冒充\"没变\"");

        check(AgentRepairState::isCollectTool(QStringLiteral("diagnostics.crashSnapshot")) &&
                  AgentRepairState::isCollectTool(QStringLiteral("mods.analyzeCompatibility")) &&
                  !AgentRepairState::isCollectTool(QStringLiteral("mods.setEnabled")),
              "R12：只有采集类工具能被\"证据仍有效\"复用");
    }

    // ---------------------------------------------------------------- #221 第 15 项：config/ 里的增删也要算进指纹
    {
        QTemporaryDir sandbox;
        QDir root(sandbox.path());
        const QString versionDir = root.filePath(QStringLiteral("version"));
        const QString jsonPath = versionDir + QStringLiteral("/inst.json");
        check(QDir().mkpath(versionDir + QStringLiteral("/mods")) &&
                  QDir().mkpath(versionDir + QStringLiteral("/config")) &&
                  writeAll(jsonPath, QByteArrayLiteral("{\"id\":\"inst\"}")) &&
                  writeAll(versionDir + QStringLiteral("/mods/a.jar"), QByteArrayLiteral("aaa")),
              "第 15 项夹具：造一个实例目录");

        const QString first = AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
        check(!first.isEmpty(), "第 15 项：算得出指纹", first.left(16));
        check(AgentRepairState::fingerprintOfInstance(versionDir, jsonPath) == first,
              "第 15 项：现场没动时结果一致");

        // 子目录里加文件：父目录的时间不一定会动，`config/` 自己那一级要算进来。
        check(writeAll(versionDir + QStringLiteral("/config/x.toml"), QByteArrayLiteral("a=1")),
              "第 15 项夹具：往 config/ 里加文件");
        check(AgentRepairState::fingerprintOfInstance(versionDir, jsonPath) != first,
              "第 15 项：config/ 里加了一个文件，指纹跟着变");
    }

    // ---------------------------------------------------------------- #221 第 15 项回归：原地改写配置
    {
        // 记事本、VS Code 保存已有文件都是原地写：目录里的条目没增没删，`config/` 的修改时间不变。
        // 只拿目录时间当判据就会漏掉这种改动，用户改完配置再诊断，智能体仍拿旧证据。
        QTemporaryDir sandbox;
        QDir root(sandbox.path());
        const QString versionDir = root.filePath(QStringLiteral("version"));
        const QString jsonPath = versionDir + QStringLiteral("/inst.json");
        const QString configPath = versionDir + QStringLiteral("/config/options.txt");
        check(QDir().mkpath(versionDir + QStringLiteral("/config")) &&
                  writeAll(jsonPath, QByteArrayLiteral("{\"id\":\"inst\"}")) &&
                  writeAll(configPath, QByteArrayLiteral("fov:70\n")),
              "第 15 项回归夹具：造一个带配置文件的实例");

        const QString before = AgentRepairState::fingerprintOfInstance(versionDir, jsonPath);
        check(!before.isEmpty(), "第 15 项回归：先算出一份指纹", before.left(16));

        // 同名覆盖写（不新建、不删除条目），再把修改时间改晚，模拟编辑器保存。
        check(writeAll(configPath, QByteArrayLiteral("fov:110\n")),
              "第 15 项回归夹具：原地改写已有配置文件");
        QFile touched(configPath);
        const QDateTime later = QDateTime::currentDateTime().addSecs(3);
        check(touched.open(QIODevice::ReadWrite) &&
                  touched.setFileTime(later, QFileDevice::FileModificationTime),
              "第 15 项回归夹具：把配置文件的修改时间改晚");
        touched.close();

        check(AgentRepairState::fingerprintOfInstance(versionDir, jsonPath) != before,
              "第 15 项回归：原地改写 config/ 里已有文件、不增删条目，指纹也要变");
    }

    // ---------------------------------------------------------------- R12 验证里程碑
    {
        // 判据是"在哪一阶段显形"，不是模组名。
        check(AgentRepairState::milestoneForFault(
                  QStringLiteral("fabric_mod_resolution"), QString()) ==
                  QStringLiteral("main_menu"),
              "R12：Fabric 依赖冲突到主菜单");
        check(AgentRepairState::milestoneForFault(QString(), QStringLiteral("mod_initialization")) ==
                  QStringLiteral("main_menu"),
              "R12：mixin/初始化阶段的崩溃到主菜单");
        check(AgentRepairState::milestoneForFault(QStringLiteral("world_crash"), QString()) ==
                  QStringLiteral("world_loaded"),
              "R12：世界崩溃要进世界");
        // 观测不到的档位（资源加载完成 / 持续运行 / 渲染就绪）不拿来当目标，统一降到进入世界。
        check(AgentRepairState::milestoneForFault(QStringLiteral("resource_pack"), QString()) ==
                  QStringLiteral("world_loaded"),
              "R12：资源包问题降到进入世界");
        check(AgentRepairState::milestoneForFault(QStringLiteral("random_crash"), QString()) ==
                  QStringLiteral("world_loaded"),
              "R12：随机崩溃降到进入世界");
        check(AgentRepairState::milestoneForFault(QStringLiteral("graphics"), QString()) ==
                  QStringLiteral("world_loaded"),
              "R12：图形驱动问题降到进入世界");

        QJsonObject diagnosis;
        diagnosis.insert(QStringLiteral("matchedRules"),
                         QJsonArray{QStringLiteral("FABRIC_MOD_RESOLUTION")});
        check(AgentRepairState::faultTypeOf(diagnosis) == QStringLiteral("fabric_mod_resolution"),
              "R12：从命中规则认出故障类型");
        QJsonObject plainDiagnosis;
        plainDiagnosis.insert(QStringLiteral("matchedRules"),
                              QJsonArray{QStringLiteral("MEMORY_OOM")});
        check(AgentRepairState::faultTypeOf(plainDiagnosis) == QStringLiteral("memory"),
              "R12：OOM 归到内存那一类");

        // #501 第 7 节：世界/实体/数据包崩溃与 world_load 阶段都归为 world_crash → world_loaded。
        for (const QString &rule : {QStringLiteral("WORLD_LOAD_FAILURE"),
                                    QStringLiteral("WORLD_LOCK_CONFLICT"),
                                    QStringLiteral("DATAPACK_LOAD_FAILED"),
                                    QStringLiteral("ENTITY_TICK_CRASH")}) {
            const QJsonObject worldDiagnosis{
                {QStringLiteral("matchedRules"), QJsonArray{rule}}};
            const QString fault = AgentRepairState::faultTypeOf(worldDiagnosis);
            check(fault == QStringLiteral("world_crash") &&
                      AgentRepairState::milestoneForFault(fault, QString()) ==
                          QStringLiteral("world_loaded"),
                  "#501-7：世界相关崩溃规则映射为 world_crash / world_loaded",
                  rule + QLatin1Char('=') + fault);
        }
        const QJsonObject phaseDiagnosis{{QStringLiteral("phase"), QStringLiteral("world_load")}};
        check(AgentRepairState::faultTypeOf(phaseDiagnosis) == QStringLiteral("world_crash") &&
                  AgentRepairState::milestoneForFault(
                      AgentRepairState::faultTypeOf(phaseDiagnosis),
                      phaseDiagnosis.value(QStringLiteral("phase")).toString()) ==
                      QStringLiteral("world_loaded"),
              "#501-7：phase=world_load 映射为 world_crash / world_loaded");

        // 控制器记录 diagnostics.crashSnapshot 结果时兼容读取嵌套的 data.crash.phase。
        class CrashSnapshotEngine final : public AgentToolEngine {
        public:
            QJsonArray schemas() const override { return {}; }
            bool handles(const QString &internalName) const override {
                return internalName == QLatin1String("diagnostics.crashSnapshot");
            }
            AgentToolResult invoke(const Agent::ToolCall &) override {
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = QStringLiteral("world crash snapshot");
                result.data = QJsonObject{
                    {QStringLiteral("crash"),
                     QJsonObject{{QStringLiteral("phase"), QStringLiteral("world_load")}}},
                    {QStringLiteral("matchedRules"),
                     QJsonArray{QStringLiteral("WORLD_LOAD_FAILURE")}}};
                return result;
            }
            AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
            void cancelPending() override {}
        };
        CrashSnapshotEngine crashEngine;
        AgentExecutionController controller;
        controller.setEngine(&crashEngine);
        controller.beginIncident();
        const AgentToolResult snapshotResult =
            controller.invoke(toolCall(QStringLiteral("diagnostics.crashSnapshot")));
        check(snapshotResult.status == AgentToolResult::Status::Ok &&
                  controller.repairState().requiredMilestone == QStringLiteral("world_loaded"),
              "#501-7：recordEvidence 从 data.crash.phase 推导 world_loaded 验证目标",
              controller.repairState().requiredMilestone);
    }

    // ---------------------------------------------------------------- R13 审批分档
    {
        check(AgentApprovalPolicy::tierOf(QStringLiteral("diagnostics.crashSnapshot"),
                                          AgentRisk::ReadOnly) ==
                  AgentApprovalPolicy::Tier::LocalRead,
              "R13：只读诊断是本地只读档");
        check(AgentApprovalPolicy::tierOf(QStringLiteral("mods.listVersions"),
                                          AgentRisk::NetworkRead) ==
                  AgentApprovalPolicy::Tier::PlatformQuery,
              "R13：版本查询是外部平台查询档");
        check(AgentApprovalPolicy::tierOf(QStringLiteral("fs.write"), AgentRisk::Write,
                                          QStringLiteral("ws-1")) ==
                  AgentApprovalPolicy::Tier::WorkspaceWrite,
              "R13：带工作区的写是工作区修改档");
        check(AgentApprovalPolicy::tierOf(QStringLiteral("loader.install"),
                                          AgentRisk::Destructive) ==
                  AgentApprovalPolicy::Tier::RealVersionWrite,
              "R13：loader.* 是真实 versions/ 写入档");
        check(AgentApprovalPolicy::tierOf(QStringLiteral("instance.repairCore"),
                                          AgentRisk::Destructive) ==
                  AgentApprovalPolicy::Tier::SharedLibraryWrite,
              "R13：repairCore 是共享 libraries/ 写入档");

        // 放行策略：联网与平台查询两档可以"本会话允许"（严格外发下一律不给）。
        check(AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("mods.listVersions")),
              "第 5 项：平台查询在非严格外发下给本会话放行");
        check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("fs.write"),
                                                          QStringLiteral("ws-1")),
              "第 5 项：工作区修改不给本会话放行");
        check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("loader.install")),
              "R13：真实 versions/ 写入不可批量放行");
        check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("loader.attach")),
              "R13：切换加载器也不可批量放行");
        check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("instance.repairCore")),
              "R13：共享 libraries/ 写入不可批量放行");
        // 不带工作区的写直接落到真实实例上：比工作区那一档重，不能放行。
        check(!AgentApprovalPolicy::allowsSessionApproval(QStringLiteral("fs.write")),
              "R13：不带工作区的写按真实写入档处理，不可批量放行");
        check(AgentApprovalPolicy::tierOf(QStringLiteral("fs.write"), AgentRisk::Write) ==
                  AgentApprovalPolicy::Tier::RealVersionWrite,
              "R13：不带 workspaceId 的 fs.write 不是工作区档");

        // 审批卡上写明档位与"不可批量"。
        QJsonObject request = AgentApprovalPolicy::requestForTool(
            QStringLiteral("loader.attach"), QString(), QStringLiteral("切换加载器"),
            QStringLiteral("实例"), QStringLiteral("切到 0.20.1"), QString(), QString(),
            QString(), QJsonObject());
        check(request.value(QStringLiteral("approvalTier")).toString() ==
                      QStringLiteral("real_version_write") &&
                  request.value(QStringLiteral("batchForbidden")).toBool() &&
                  !request.value(QStringLiteral("sessionAllowAvailable")).toBool(),
              "R13：审批卡带档位与不可批量标记");

        QJsonObject readRequest = AgentApprovalPolicy::requestForTool(
            QStringLiteral("mods.listVersions"), QString(), QStringLiteral("查版本"),
            QStringLiteral("proj"), QStringLiteral("列版本"), QString(), QString(), QString(),
            QJsonObject());
        check(readRequest.value(QStringLiteral("approvalTier")).toString() ==
                      QStringLiteral("platform_query") &&
                  readRequest.value(QStringLiteral("sessionAllowAvailable")).toBool() &&
                  readRequest.value(QStringLiteral("batchMergeable")).toBool(),
              "第 5 项：平台查询那一档给「本会话允许」并可并卡");
    }

    // ---------------------------------------------------------------- R9 版本区间
    {
        using AgentModSolve::rangeMatches;
        check(rangeMatches(QStringLiteral("*"), QStringLiteral("1.2.3")) == QStringLiteral("yes"),
              "R9 区间：* 恒成立");
        check(rangeMatches(QStringLiteral("[0.9.4,0.9.4]"), QStringLiteral("0.9.4")) ==
                  QStringLiteral("yes"),
              "R9 区间：闭区间精确匹配");
        // 预发布低于同数字段的正式版（semver）：所以 0.9.4-beta.1 不满足 >=0.9.4，
        // 也不满足精确的 0.9.4。带尾巴的边界 `>=0.9.4-` 才把预发布算进来
        // （Fabric 的声明里 `>=0.9.2-` 就是这个意思）。
        check(rangeMatches(QStringLiteral(">=0.9.4"), QStringLiteral("0.9.4-beta.1")) ==
                      QStringLiteral("no") &&
                  rangeMatches(QStringLiteral("[0.9.4,0.9.4]"), QStringLiteral("0.9.4-beta.1")) ==
                      QStringLiteral("no"),
              "R9 区间：预发布低于同数字段的正式版");
        check(rangeMatches(QStringLiteral(">=0.9.4-"), QStringLiteral("0.9.4-beta.1")) ==
                  QStringLiteral("yes"),
              "R9 区间：边界带 - 时把预发布算进来");
        check(rangeMatches(QStringLiteral(">=0.20.1"), QStringLiteral("0.19.5")) ==
                  QStringLiteral("no"),
              "R9 区间：>= 低版本不满足");
        check(rangeMatches(QStringLiteral(">=0.9.2- <=0.9.2"), QStringLiteral("0.9.4")) ==
                  QStringLiteral("no"),
              "R9 区间：双端约束把 0.9.4 挡掉");
        check(rangeMatches(QStringLiteral("~26.2"), QStringLiteral("26.2.1")) ==
                  QStringLiteral("yes"),
              "R9 区间：~26.2 接受 26.2.x");
        check(rangeMatches(QStringLiteral("^1.2"), QStringLiteral("2.0")) ==
                  QStringLiteral("no"),
              "R9 区间：^1.2 不接受 2.0");
        check(rangeMatches(QStringLiteral("1.2"), QString()) == QStringLiteral("unknown"),
              "R9 区间：版本不知道时返回 unknown，不冒充不满足");
        check(rangeMatches(QStringLiteral("nonsense"), QStringLiteral("1.0")) ==
                  QStringLiteral("unknown"),
              "R9 区间：读不懂的区间返回 unknown");
    }

    // ---------------------------------------------------------------- R9 求解
    {
        // 现场：sodium 0.9.4 与 iris、bbe 冲突；voxy 要求 sodium 0.9.1/0.9.2。
        AgentModSolve::Request request;
        request.gameVersion = QStringLiteral("26.2");
        request.loader = QStringLiteral("fabric");
        request.loaderVersion = QStringLiteral("0.19.5");
        request.installed = {installed(QStringLiteral("sodium"), QStringLiteral("0.9.4")),
                             installed(QStringLiteral("iris"), QStringLiteral("1.11.4")),
                             installed(QStringLiteral("betterblockentities"), QStringLiteral("1.3.9")),
                             installed(QStringLiteral("voxy"), QStringLiteral("0.2.19"))};
        request.mayDisable = {QStringLiteral("iris"), QStringLiteral("betterblockentities"),
                             QStringLiteral("voxy"), QStringLiteral("sodium")};

        AgentModSolve::Candidate sodium921;
        sodium921 = candidate(QStringLiteral("sodium"), QStringLiteral("0.9.2"));
        sodium921.breaks = {QStringLiteral("nothing-else")};
        AgentModSolve::Candidate voxyWith922;
        voxyWith922 = candidate(QStringLiteral("voxy"), QStringLiteral("0.2.20"));
        AgentModSolve::Candidate iris112;
        iris112 = candidate(QStringLiteral("iris"), QStringLiteral("1.12.0"));
        AgentModSolve::Candidate bbe140;
        bbe140 = candidate(QStringLiteral("betterblockentities"), QStringLiteral("1.4.0"));
        // 0.9.4 明确 breaks iris<=1.11.4 与 bbe<=1.3.9（用区间表达）
        AgentModSolve::Candidate sodium094 = candidate(QStringLiteral("sodium"), QStringLiteral("0.9.4"));
        sodium094.breaks = {QStringLiteral("iris"), QStringLiteral("betterblockentities")};
        request.candidates = {sodium094, sodium921, voxyWith922, iris112, bbe140};

        const AgentModSolve::Solution solved = AgentModSolve::solve(request);
        check(solved.solved, "R9 求解：能给出方案", solved.explanation);
        // 方案里的每一条都要能复算：选 sodium 0.9.2 之后，没有任何已选候选与自己声明的 breaks 撞上。
        bool breaksHold = true;
        for (const AgentModSolve::Change &change : solved.changes) {
            if (change.kind != AgentModSolve::ChangeKind::Install &&
                change.kind != AgentModSolve::ChangeKind::Upgrade &&
                change.kind != AgentModSolve::ChangeKind::Replace &&
                change.kind != AgentModSolve::ChangeKind::Enable) {
                continue;
            }
            for (const AgentModSolve::Candidate &one : request.candidates) {
                if (one.versionId != change.versionId) continue;
                for (const QString &target : one.breaks) {
                    if (solved.selectedVersions.contains(target)) breaksHold = false;
                }
            }
        }
        check(breaksHold, "R9 求解：方案里没有把 breaks 的目标留在启用集合里");
        check(solved.verificationRequired,
              "R9 求解：有方案也要求验证（静态求解不等于游戏能起来）");

        // 无解：目标模组要求的前置在候选里根本没有。
        AgentModSolve::Request impossible;
        impossible.gameVersion = QStringLiteral("26.2");
        impossible.loader = QStringLiteral("fabric");
        impossible.mustEnable = {QStringLiteral("ghost-mod")};
        const AgentModSolve::Solution none = AgentModSolve::solve(impossible);
        check(!none.solved && !none.unsatisfiedConstraints.isEmpty(),
              "R9 求解：无解时回具体没满足的约束", none.explanation);
        check(none.unsatisfiedConstraints.first().detail.contains(QStringLiteral("ghost-mod")),
              "R9 求解：无解说明点名到那个模组");

        // 目标模组有候选、但它的必需前置没有候选：无解且不崩。
        AgentModSolve::Request missingDep;
        missingDep.gameVersion = QStringLiteral("26.2");
        missingDep.loader = QStringLiteral("fabric");
        missingDep.mustEnable = {QStringLiteral("target")};
        AgentModSolve::Candidate needsMissing = candidate(QStringLiteral("target"),
                                                          QStringLiteral("1.0"));
        needsMissing.depends = {QStringLiteral("absent-lib")};
        missingDep.candidates = {needsMissing};
        const AgentModSolve::Solution missingSolution = AgentModSolve::solve(missingDep);
        check(!missingSolution.solved, "R9 求解：缺必需前置时不谎报有解");

        // 候选不支持当前游戏版本时被筛掉。
        check(!AgentModSolve::supportsGame(candidate(QStringLiteral("a"), QStringLiteral("1"),
                                                     QStringLiteral("1.20.1")),
                                           QStringLiteral("26.2")),
              "R9：不支持目标游戏版本的候选被筛掉");
        check(AgentModSolve::supportsGame(candidate(QStringLiteral("a"), QStringLiteral("1")),
                                          QStringLiteral("26.2")),
              "R9：声明为空时不当作不支持");
    }

    // ---------------------------------------------------------------- R9 求解：禁用真从世界里拿掉、换版本是替换
    {
        const ModVersionDeclaration::Syntax semver = ModVersionDeclaration::Syntax::Semver;

        // 候选声明与已装模组冲突，而那个已装模组没有候选可换：得真能禁它才解得开。
        AgentModSolve::Request disable;
        disable.gameVersion = QStringLiteral("26.2");
        disable.loader = QStringLiteral("fabric");
        disable.installed = {installed(QStringLiteral("old-renderer"), QStringLiteral("1.0"))};
        disable.mayDisable = {QStringLiteral("old-renderer")};
        disable.mustEnable = {QStringLiteral("target")};
        AgentModSolve::Candidate target = candidate(QStringLiteral("target"), QStringLiteral("2.0"));
        target.breaks = {QStringLiteral("old-renderer")};
        disable.candidates = {target};
        const AgentModSolve::Solution disabled = AgentModSolve::solve(disable);
        check(disabled.solved &&
                  disabled.disabledMods == QStringList{QStringLiteral("old-renderer")},
              "R9 求解：与没有候选可换的已装模组冲突时，禁用它才解得开", disabled.explanation);
        check(!disabled.selectedVersions.contains(QStringLiteral("old-renderer")),
              "R9 求解：被禁用的模组不进 selectedVersions");
        AgentModSolve::Request keep = disable;
        keep.mayDisable.clear();
        const AgentModSolve::Solution kept = AgentModSolve::solve(keep);
        check(!kept.solved, "R9 求解：不允许禁用时如实报无解", kept.explanation);

        // 换版本是**替换**：旧版本不能继续留在区间判定里。
        AgentModSolve::Request replace;
        replace.gameVersion = QStringLiteral("26.2");
        replace.loader = QStringLiteral("fabric");
        AgentModSolve::Installed pinned = installed(QStringLiteral("needy"), QStringLiteral("1.0"));
        pinned.depends.append({QStringLiteral("lib"), QStringLiteral("<2.0"), semver});
        replace.installed = {installed(QStringLiteral("lib"), QStringLiteral("1.0")), pinned};
        replace.candidates = {candidate(QStringLiteral("lib"), QStringLiteral("2.0"))};
        const AgentModSolve::Solution replaced = AgentModSolve::solve(replace);
        check(!replaced.solved,
              "R9 求解：换成 2.0 后旧版本不再顶替区间判定，如实报无解", replaced.explanation);

        // 被禁用的模组自己声明的依赖不再核对：它已经从盘上拿掉了。
        AgentModSolve::Request chain;
        chain.gameVersion = QStringLiteral("26.2");
        chain.loader = QStringLiteral("fabric");
        AgentModSolve::Installed provider = installed(QStringLiteral("provider"),
                                                       QStringLiteral("1.0"),
                                                       QStringList{QStringLiteral("shared-lib")});
        AgentModSolve::Installed dependent = installed(QStringLiteral("dependent"),
                                                       QStringLiteral("1.0"));
        dependent.depends.append({QStringLiteral("shared-lib"), QStringLiteral("*"), semver});
        chain.installed = {provider, dependent};
        chain.mayDisable = {QStringLiteral("provider"), QStringLiteral("dependent")};
        chain.mustEnable = {QStringLiteral("target2")};
        AgentModSolve::Candidate target2 = candidate(QStringLiteral("target2"), QStringLiteral("1.0"));
        target2.breaks = {QStringLiteral("provider"), QStringLiteral("dependent")};
        chain.candidates = {target2};
        const AgentModSolve::Solution chained = AgentModSolve::solve(chain);
        check(chained.solved && chained.disabledMods.size() == 2 &&
                  !chained.selectedVersions.contains(QStringLiteral("provider")) &&
                  !chained.selectedVersions.contains(QStringLiteral("dependent")),
              "R9 求解：禁掉提供方与依赖它的模组后，它自己的声明不再核对", chained.explanation);

        // 候选声明与已装模组提供的 provides 别名冲突，而提供方也有候选（排序靠后）且允许禁用：
        // 前向检查要认得出所有提供方都还没定且可禁用，不能提前把唯一解剪掉。
        AgentModSolve::Request aliasBreak;
        aliasBreak.gameVersion = QStringLiteral("26.2");
        aliasBreak.loader = QStringLiteral("fabric");
        aliasBreak.installed = {installed(QStringLiteral("alias-provider"), QStringLiteral("1.0"),
                                          QStringList{QStringLiteral("shared-alias")})};
        aliasBreak.mayDisable = {QStringLiteral("alias-provider")};
        aliasBreak.mustEnable = {QStringLiteral("alias-breaker")};
        AgentModSolve::Candidate breaker = candidate(QStringLiteral("alias-breaker"),
                                                     QStringLiteral("1.0"));
        breaker.breaks = {QStringLiteral("shared-alias")};
        AgentModSolve::Candidate provider11 =
            candidate(QStringLiteral("alias-provider"), QStringLiteral("1.1"));
        provider11.provides = {QStringLiteral("shared-alias")};
        AgentModSolve::Candidate provider12 =
            candidate(QStringLiteral("alias-provider"), QStringLiteral("1.2"));
        provider12.provides = {QStringLiteral("shared-alias")};
        aliasBreak.candidates = {breaker, provider11, provider12};
        const AgentModSolve::Solution aliasSolved = AgentModSolve::solve(aliasBreak);
        check(aliasSolved.solved &&
                  aliasSolved.disabledMods == QStringList{QStringLiteral("alias-provider")},
              "R9 求解：冲突指向 provides 别名且提供方还没定并允许禁用时，前向检查放行并禁用提供方",
              aliasSolved.explanation);
    }

    // ---------------------------------------------------------------- R9 求解：Maven 声明、只靠 provides 的文件、放过旧约束
    {
        const ModVersionDeclaration::Syntax maven = ModVersionDeclaration::Syntax::Maven;

        // mods.toml 的裸版本号是 Maven「推荐版本」，不限制版本：citadel 2.6.1 满足 citadel_fix 的 "1.0.0"。
        AgentModSolve::Request recommended;
        recommended.gameVersion = QStringLiteral("1.20.1");
        recommended.loader = QStringLiteral("forge");
        AgentModSolve::Installed fixer = installed(QStringLiteral("citadel_fix"),
                                                   QStringLiteral("1.2"));
        fixer.depends.append({QStringLiteral("citadel"), QStringLiteral("1.0.0"), maven});
        recommended.installed = {fixer, installed(QStringLiteral("citadel"),
                                                  QStringLiteral("2.6.1"))};
        const AgentModSolve::Solution recommendedSolution = AgentModSolve::solve(recommended);
        check(recommendedSolution.solved && recommendedSolution.unsatisfiedConstraints.isEmpty(),
              "R9 求解：mods.toml 裸版本号不判成不满足", recommendedSolution.explanation);

        // 带限定符的版本（2.4-Fix）与区间边界比不出大小：保守判未知，不冒充不满足。
        AgentModSolve::Request qualified;
        qualified.gameVersion = QStringLiteral("1.20.1");
        qualified.loader = QStringLiteral("forge");
        AgentModSolve::Installed cataclysm = installed(QStringLiteral("cataclysm"),
                                                       QStringLiteral("3.07"));
        cataclysm.depends.append({QStringLiteral("lionfishapi"), QStringLiteral("[2.4,)"), maven});
        qualified.installed = {cataclysm, installed(QStringLiteral("lionfishapi"),
                                                    QStringLiteral("2.4-Fix"))};
        const AgentModSolve::Solution qualifiedSolution = AgentModSolve::solve(qualified);
        check(qualifiedSolution.solved && qualifiedSolution.unsatisfiedConstraints.isEmpty(),
              "R9 求解：带限定符的版本不因比不出大小而报不满足", qualifiedSolution.explanation);

        // 只靠 provides / 嵌套 JAR 提供 id 的文件（读不出顶层 mod id 的库 JAR）也算提供方。
        AgentModSolve::Request provided;
        provided.gameVersion = QStringLiteral("1.20.1");
        provided.loader = QStringLiteral("forge");
        AgentModSolve::Installed fzzy = installed(QStringLiteral("fzzy_config"),
                                                  QStringLiteral("1.0.0"));
        fzzy.depends.append({QStringLiteral("kotlinforforge"),
                             QStringLiteral("[4.11.0,4.99.0]"), maven});
        AgentModSolve::Installed kff;
        kff.fileName = QStringLiteral("kotlinforforge-4.11.0-all.jar");
        kff.enabled = true;
        kff.provides = {QStringLiteral("kotlinforforge")};
        kff.providedVersions.insert(QStringLiteral("kotlinforforge"), QStringLiteral("4.11.0"));
        provided.installed = {fzzy, kff};
        const AgentModSolve::Solution providedSolution = AgentModSolve::solve(provided);
        check(providedSolution.solved && providedSolution.unsatisfiedConstraints.isEmpty(),
              "R9 求解：只靠 provides 提供 id 的文件不再被当成缺口", providedSolution.explanation);

        // 与本次目标无关的旧声明：默认如实报无解；显式放过时进 ignoredConstraints。
        AgentModSolve::Request dead;
        dead.gameVersion = QStringLiteral("1.20.1");
        dead.loader = QStringLiteral("forge");
        AgentModSolve::Installed needy = installed(QStringLiteral("needy"), QStringLiteral("1.0"));
        needy.depends.append({QStringLiteral("absent-lib"), QStringLiteral("[1.0,)"), maven});
        dead.installed = {needy};
        const AgentModSolve::Solution deadSolution = AgentModSolve::solve(dead);
        check(!deadSolution.solved && !deadSolution.unsatisfiedConstraints.isEmpty(),
              "R9 求解：补不上的已装约束默认如实报无解");
        AgentModSolve::Request ignored = dead;
        ignored.ignoreInstalledViolations = true;
        const AgentModSolve::Solution ignoredSolution = AgentModSolve::solve(ignored);
        check(ignoredSolution.solved && ignoredSolution.unsatisfiedConstraints.isEmpty() &&
                  ignoredSolution.ignoredConstraints.size() == 1 &&
                  ignoredSolution.ignoredConstraints.constFirst().to ==
                      QStringLiteral("absent-lib"),
              "R9 求解：ignoreInstalledViolations 放过旧约束但如实列出",
              ignoredSolution.explanation);
        const QJsonObject ignoredJson = ignoredSolution.toJson();
        check(ignoredJson.value(QStringLiteral("ignoredConstraints")).toArray().size() == 1,
              "R9 求解：被放过的约束写进结果 JSON");
    }

    // ---------------------------------------------------------------- R10 版本列表分页
    {
        auto entry = [](const QString &version, const QString &type) {
            QJsonObject object;
            object.insert(QStringLiteral("versionId"), QStringLiteral("v-") + version);
            object.insert(QStringLiteral("versionNumber"), version);
            object.insert(QStringLiteral("versionType"), type);
            object.insert(QStringLiteral("gameVersions"), QJsonArray{QStringLiteral("26.2")});
            object.insert(QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")});
            return object;
        };
        const QJsonArray versions{entry(QStringLiteral("1.0.0"), QStringLiteral("release")),
                                  entry(QStringLiteral("1.2.0"), QStringLiteral("release")),
                                  entry(QStringLiteral("1.3.0-beta"), QStringLiteral("beta")),
                                  entry(QStringLiteral("0.9.0"), QStringLiteral("release"))};

        int total = 0;
        const QJsonObject page = AgentModToolEngine::pageVersions(
            versions, QString(), QStringLiteral("26.2"), QStringLiteral("fabric"), 2,
            QString(), &total);
        check(total == 4 && page.value(QStringLiteral("count")).toInt() == 2,
              "R10：总数与首页条数对得上",
              QStringLiteral("total=%1 count=%2")
                  .arg(total)
                  .arg(page.value(QStringLiteral("count")).toInt()));
        const QJsonArray firstPage = page.value(QStringLiteral("versions")).toArray();
        check(firstPage.at(0).toObject().value(QStringLiteral("versionNumber")).toString() ==
                      QStringLiteral("1.2.0") &&
                  firstPage.at(1).toObject().value(QStringLiteral("versionNumber")).toString() ==
                      QStringLiteral("1.0.0"),
              "R10：稳定版在前、同档版本号降序（beta 不排第一）");
        check(page.contains(QStringLiteral("nextCursor")), "R10：还有下一页时给游标");

        const QJsonObject second = AgentModToolEngine::pageVersions(
            versions, QString(), QStringLiteral("26.2"), QStringLiteral("fabric"), 2,
            page.value(QStringLiteral("nextCursor")).toString(), &total);
        check(second.value(QStringLiteral("count")).toInt() == 2 &&
                  !second.contains(QStringLiteral("nextCursor")),
              "R10：第二页取完、不再给游标");

        // 按发布状态过滤：只剩 release。
        const QJsonObject releaseOnly = AgentModToolEngine::pageVersions(
            versions, QStringLiteral("release"), QStringLiteral("26.2"), QStringLiteral("fabric"),
            10, QString(), &total);
        check(total == 3 && releaseOnly.value(QStringLiteral("filtered")).toInt() == 1,
              "R10：versionType 过滤生效", QString::number(total));

        // 游标越界当空页，不报错。
        const QJsonObject beyond = AgentModToolEngine::pageVersions(
            versions, QString(), QStringLiteral("26.2"), QStringLiteral("fabric"), 10,
            QStringLiteral("99"), &total);
        check(beyond.value(QStringLiteral("count")).toInt() == 0 && total == 4,
              "R10：游标越界回空页");

        // A5：行只留六格；gameVersions 只给前 3 个；主文件 sha1 提到行顶层。
        QJsonObject fat;
        fat.insert(QStringLiteral("versionId"), QStringLiteral("v-fat"));
        fat.insert(QStringLiteral("versionNumber"), QStringLiteral("9.9.9"));
        fat.insert(QStringLiteral("versionType"), QStringLiteral("release"));
        fat.insert(QStringLiteral("gameVersions"),
                   QJsonArray{QStringLiteral("1.20.1"), QStringLiteral("1.20.2"),
                              QStringLiteral("1.20.3"), QStringLiteral("1.20.4")});
        fat.insert(QStringLiteral("loaders"), QJsonArray{QStringLiteral("fabric")});
        fat.insert(QStringLiteral("publishedAt"), QStringLiteral("2026-01-02T03:04:05Z"));
        fat.insert(QStringLiteral("files"),
                   QJsonArray{QJsonObject{{QStringLiteral("fileName"), QStringLiteral("x.jar")},
                                          {QStringLiteral("primary"), false},
                                          {QStringLiteral("sha1"), QStringLiteral("secondary")}},
                              QJsonObject{{QStringLiteral("fileName"), QStringLiteral("y.jar")},
                                          {QStringLiteral("primary"), true},
                                          {QStringLiteral("sha1"), QStringLiteral("primarysha")}}});
        fat.insert(QStringLiteral("dependencies"),
                   QJsonArray{QJsonObject{{QStringLiteral("projectId"), QStringLiteral("p")},
                                          {QStringLiteral("dependencyType"),
                                           QStringLiteral("required")}}});
        const QJsonObject fatPage = AgentModToolEngine::pageVersions(
            QJsonArray{fat}, QString(), QStringLiteral("1.20.1"), QStringLiteral("fabric"), 10,
            QString(), &total);
        const QJsonObject fatRow = fatPage.value(QStringLiteral("versions")).toArray().at(0).toObject();
        QStringList fatKeys = fatRow.keys();
        fatKeys.sort();
        check(fatKeys == QStringList({QStringLiteral("datePublished"),
                                      QStringLiteral("gameVersions"), QStringLiteral("loaders"),
                                      QStringLiteral("sha1"), QStringLiteral("versionId"),
                                      QStringLiteral("versionNumber")}) &&
                  fatRow.value(QStringLiteral("gameVersions")).toArray().size() == 3 &&
                  fatRow.value(QStringLiteral("sha1")).toString() == QStringLiteral("primarysha") &&
                  fatRow.value(QStringLiteral("datePublished")).toString() ==
                      QStringLiteral("2026-01-02T03:04:05Z"),
              "A5：版本行瘦身（只留六格、游戏版本前 3 个、主文件 sha1）",
              fatKeys.join(QLatin1Char(',')));

        QJsonObject pinnedEntry = fat;
        pinnedEntry.insert(QStringLiteral("dependencies"),
                           QJsonArray{QJsonObject{{QStringLiteral("projectId"), QStringLiteral("AANobbMI")},
                                                  {QStringLiteral("versionId"), QStringLiteral("xJZxADzI")},
                                                  {QStringLiteral("dependencyType"), QStringLiteral("required")}},
                                      QJsonObject{{QStringLiteral("projectId"), QStringLiteral("dep-no-pin")},
                                                  {QStringLiteral("dependencyType"), QStringLiteral("required")}}});
        const QJsonObject pinnedPage = AgentModToolEngine::pageVersions(
            QJsonArray{pinnedEntry}, QString(), QStringLiteral("1.20.1"), QStringLiteral("fabric"),
            10, QString(), &total, true);
        const QJsonObject pinnedRow =
            pinnedPage.value(QStringLiteral("versions")).toArray().at(0).toObject();
        check(pinnedRow.value(QStringLiteral("requiredDependencies")).toArray().size() == 2 &&
                  pinnedRow.value(QStringLiteral("pinnedDependencies")).toObject().value(
                      QStringLiteral("AANobbMI")).toString() == QStringLiteral("xJZxADzI") &&
                  !pinnedRow.value(QStringLiteral("pinnedDependencies")).toObject().contains(
                      QStringLiteral("dep-no-pin")),
              "A5：includeDependencies=true 时透出带精确 versionId 的 pinnedDependencies",
              QString::fromUtf8(QJsonDocument(pinnedRow).toJson(QJsonDocument::Compact)));
    }
}
