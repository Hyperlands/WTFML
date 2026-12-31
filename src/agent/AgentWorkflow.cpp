/**
 * @file AgentWorkflow.cpp
 * @brief 工作流状态机与计划校验（见 .hpp）。
 */

#include "AgentWorkflow.hpp"

#include "AgentRepairTransaction.hpp"
#include "AgentToolError.hpp"


#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>

namespace {

// 上限与 `AgentWorkflowEngine::specs()` 里的 schema 一一对应：改一处要同时改另一处。
constexpr int kMaxGoalLength = 1000;
constexpr int kMaxReasonLength = 600;

/// 等价工具组：组里任一个碰过就算满足（#317 E3 起只用于「崩溃处置要先拿现场」）。
///
/// 为什么要有组：提示词让模型用 `diagnostics.crashSnapshot` 开局，评测夹具也只开放它 ——
/// 只认 `diagnostics.crash` 的话，修得再好 `workflow.finish` 都会以「缺少必需的工具调用」失败。
/// 两个都是真工具（一个读最近一次异常退出事实，一个解析崩溃报告），任一个都足以支撑结论。
QStringList equivalentTools(const QString &tool) {
    if (tool == QStringLiteral("diagnostics.crash") ||
        tool == QStringLiteral("diagnostics.crashSnapshot")) {
        return {QStringLiteral("diagnostics.crash"), QStringLiteral("diagnostics.crashSnapshot")};
    }
    return {tool};
}

bool isWriteRisk(AgentRisk risk) {
    return risk == AgentRisk::Write || risk == AgentRisk::Destructive ||
           risk == AgentRisk::Command || risk == AgentRisk::ExternalMcp;
}

int editDistance(const QString &left, const QString &right) {
    QList<int> previous(right.size() + 1);
    QList<int> current(right.size() + 1);
    for (int j = 0; j <= right.size(); ++j) previous[j] = j;
    for (int i = 1; i <= left.size(); ++i) {
        current[0] = i;
        for (int j = 1; j <= right.size(); ++j) {
            const int cost = left.at(i - 1) == right.at(j - 1) ? 0 : 1;
            current[j] = std::min({previous[j] + 1, current[j - 1] + 1,
                                   previous[j - 1] + cost});
        }
        previous = current;
    }
    return previous.constLast();
}

/// 计划校验里未知工具名要找最接近的合法工具名：内部名与线上名都比一遍，最终给点号内部名。
/// 只从当前会话白名单里挑，模型换到被禁用的工具上没有意义。
QStringList closestPlanToolNames(const QString &unknown, const AgentSkill &skill) {
    const QString wanted = unknown.trimmed().toLower();
    if (wanted.isEmpty()) return {};
    struct Candidate {
        int distance = 0;
        int order = 0;
        QString name;
    };
    QList<Candidate> candidates;
    int order = 0;
    for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
        if (spec.name.startsWith(QStringLiteral("workflow."))) continue;
        if (!skill.allows(spec.name)) continue;
        const int internalDistance = editDistance(wanted, spec.name.toLower());
        const int wireDistance =
            editDistance(wanted, AgentToolRegistry::wireName(spec.name).toLower());
        candidates.append(Candidate{qMin(internalDistance, wireDistance), order++, spec.name});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate &left, const Candidate &right) {
                  if (left.distance != right.distance) return left.distance < right.distance;
                  return left.order < right.order;
              });
    QStringList names;
    const int count = qMin(3, int(candidates.size()));
    for (int i = 0; i < count; ++i) names.append(candidates.at(i).name);
    return names;
}

/// `{"$from":"step:N.result.data.workspaceId"}`：提交时只留路径，执行到这一步再解析。
/// 为什么不在提交时就取值 —— `repair.begin` 跑完才有 `workspaceId`，提交时它根本不存在。
bool isDeferredReference(const QJsonValue &value) {
    if (!value.isObject()) return false;
    const QJsonObject object = value.toObject();
    return object.size() == 1 && object.value(QStringLiteral("$from")).isString() &&
           !object.value(QStringLiteral("$from")).toString().trimmed().isEmpty();
}

/// 执行控制器会按当前活动事务自动补上的两个上下文键：计划步骤里可以省略它们。
bool isImpliedContextKey(const QString &key) {
    return key == QStringLiteral("workspaceId") || key == QStringLiteral("transactionId");
}

/// 各工具明确定义的可选参数默认值：计划与执行一侧显式写了默认值、另一侧省略时视为等价。
bool isDefaultArgumentValue(const QString &internalTool, const QString &key,
                            const QJsonValue &value) {
    const auto isString = [&value](const char *expected) {
        return value.isString() && value.toString() == QLatin1String(expected);
    };
    const auto isInt = [&value](int expected) {
        return value.isDouble() && value.toDouble() == double(expected);
    };
    const auto isBool = [&value](bool expected) {
        return value.isBool() && value.toBool() == expected;
    };
    if (internalTool == QStringLiteral("mods.installFix")) {
        return (key == QStringLiteral("source") && isString("modrinth")) ||
               (key == QStringLiteral("installDependencies") && isBool(true)) ||
               (key == QStringLiteral("replace") && value.isArray() && value.toArray().isEmpty());
    }
    if (internalTool == QStringLiteral("mods.analyzeCompatibility")) {
        return key == QStringLiteral("offline") && isBool(false);
    }
    if (internalTool == QStringLiteral("mods.verifyFiles")) {
        return key == QStringLiteral("platform") && isBool(false);
    }
    if (internalTool == QStringLiteral("mods.dependencyGraph")) {
        return key == QStringLiteral("detail") && isString("summary");
    }
    if (internalTool == QStringLiteral("mods.listVersions")) {
        return (key == QStringLiteral("source") && isString("modrinth")) ||
               (key == QStringLiteral("includeDependencies") && isBool(false)) ||
               (key == QStringLiteral("offset") && isInt(0));
    }
    if (internalTool == QStringLiteral("mods.resolveProject")) {
        return (key == QStringLiteral("source") && isString("modrinth")) ||
               (key == QStringLiteral("includeDisabled") && isBool(false));
    }
    if (internalTool == QStringLiteral("mods.resolveCompatibleSet")) {
        return (key == QStringLiteral("source") && isString("modrinth")) ||
               (key == QStringLiteral("allowDisable") && isBool(true)) ||
               (key == QStringLiteral("ignoreInstalledViolations") && isBool(false));
    }
    if (internalTool == QStringLiteral("mods.bisect")) {
        return (key == QStringLiteral("respectDependencies") && isBool(true)) ||
               (key == QStringLiteral("maxLaunches") && isInt(8)) ||
               (key == QStringLiteral("repeatPerCandidate") && isInt(2)) ||
               (key == QStringLiteral("timeoutSeconds") && isInt(120));
    }
    if (internalTool == QStringLiteral("repair.verify")) {
        return (key == QStringLiteral("milestone") && isString("main_menu")) ||
               (key == QStringLiteral("timeoutSeconds") && isInt(120)) ||
               (key == QStringLiteral("settleSeconds") && isInt(10)) ||
               (key == QStringLiteral("repeat") && isInt(1)) ||
               (key == QStringLiteral("keepWorkspaceOnFailure") && isBool(false));
    }
    if (internalTool == QStringLiteral("repair.finish")) {
        return key == QStringLiteral("allowNonFatal") && isBool(false);
    }
    if (internalTool == QStringLiteral("instance.testLaunch")) {
        return (key == QStringLiteral("milestone") && isString("main_menu")) ||
               (key == QStringLiteral("timeoutSeconds") && isInt(120)) ||
               (key == QStringLiteral("settleSeconds") && isInt(10)) ||
               (key == QStringLiteral("repeat") && isInt(1)) ||
               (key == QStringLiteral("captureLogs") && isBool(true)) ||
               (key == QStringLiteral("expect") && isString("stable")) ||
               (key == QStringLiteral("keepWorkspace") && isBool(false));
    }
    if (internalTool == QStringLiteral("resources.install")) {
        return (key == QStringLiteral("source") && isString("modrinth")) ||
               (key == QStringLiteral("installDependencies") && isBool(true));
    }
    if (internalTool == QStringLiteral("logs.tail")) {
        return key == QStringLiteral("source") && isString("auto");
    }
    if (internalTool == QStringLiteral("logs.search")) {
        return (key == QStringLiteral("source") && isString("auto")) ||
               (key == QStringLiteral("before") && isInt(0)) ||
               (key == QStringLiteral("after") && isInt(0)) ||
               (key == QStringLiteral("countOnly") && isBool(false));
    }
    if (internalTool == QStringLiteral("logs.readRange")) {
        return key == QStringLiteral("source") && isString("auto");
    }
    if (internalTool == QStringLiteral("instance.classpath") ||
        internalTool == QStringLiteral("mods.list") ||
        internalTool == QStringLiteral("crash.list") ||
        internalTool == QStringLiteral("instance.list") ||
        internalTool == QStringLiteral("upgrade.inspect")) {
        return key == QStringLiteral("detail") && isString("summary");
    }
    return false;
}

bool isRollbackCleanupStep(const AgentPlanStep &step) {
    const QString tool = AgentToolRegistry::internalName(step.tool);
    return (tool == QStringLiteral("repair.finish") ||
            tool == QStringLiteral("repair.recover")) &&
           step.arguments.value(QStringLiteral("action")).toString() ==
               QLatin1String("rollback");
}

bool isRollbackOnlySteps(const QList<AgentPlanStep> &steps) {
    if (steps.isEmpty()) return false;
    for (const AgentPlanStep &step : steps) {
        if (!isRollbackCleanupStep(step)) return false;
    }
    return true;
}

/// 把一步的参数拆成两份：静态值（现在就能校验）与待解析引用（执行时才有值）。
/// 引用路径的语法也在这里判：写错路径和一个根本填不出来的参数不应该拖到执行期才发现。
bool splitDeferred(const QJsonObject &arguments, QJsonObject *staticOut,
                   QJsonObject *deferredOut, QString *problem) {
    QJsonObject staticArgs;
    QJsonObject deferred;
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (!isDeferredReference(it.value())) {
            staticArgs.insert(it.key(), it.value());
            continue;
        }
        const QString path = it.value().toObject().value(QStringLiteral("$from")).toString().trimmed();
        // 只接受 `step:<下标>.<路径>`：不开放上下文快照、环境变量这类入口。
        static const QRegularExpression pattern(QStringLiteral("^step:(\\d{1,3})\\.([A-Za-z0-9_.\\[\\]]{1,120})$"));
        const QRegularExpressionMatch match = pattern.match(path);
        if (!match.hasMatch()) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate(
                               "AgentWorkflow",
                               "参数 %1 的引用格式有误（%2）；仅支持 step:<步骤号>.result.data.<字段>。")
                               .arg(it.key(), path);
            }
            return false;
        }
        deferred.insert(it.key(), QJsonObject{{QStringLiteral("$from"), path}});
    }
    if (staticOut != nullptr) *staticOut = staticArgs;
    if (deferredOut != nullptr) *deferredOut = deferred;
    return true;
}

}  // namespace

QJsonObject AgentPlanStep::toJson() const {
    QJsonObject object{{QStringLiteral("tool"), tool},
                       {QStringLiteral("arguments"), arguments},
                       {QStringLiteral("reason"), reason},
                       {QStringLiteral("verify"), verify}};
    // 每步的回退方式：计划卡与计划预览按它显示，schema 收、解析时也留着。
    if (!rollback.isEmpty()) object.insert(QStringLiteral("rollback"), rollback);
    // 计划卡上把待解析的引用标出来：人眼能看出“这一步的 workspaceId 取决于上一步”。
    if (!deferredArguments.isEmpty()) {
        object.insert(QStringLiteral("deferredArguments"), deferredArguments);
    }
    return object;
}

void AgentWorkflow::setSkill(const AgentSkill &skill) {
    // 同 id 只换定义、不重置：发送前 `applySkillToLoop()` 每次都会调一遍，重置会把这一轮的
    // 阶段与计划抹掉。换会话要归零的入口在控制器（`AgentController::resumeIncident()`）。
    if (m_skill.id == skill.id) {
        m_skill = skill;
        return;
    }
    m_skill = skill;
    reset();
}

QString AgentWorkflow::stageName() const {
    switch (m_stage) {
    case AgentWorkflowStage::Collect: return QStringLiteral("collect");
    case AgentWorkflowStage::AwaitPlanApproval: return QStringLiteral("await-plan-approval");
    case AgentWorkflowStage::Execute: return QStringLiteral("execute");
    case AgentWorkflowStage::Verify: return QStringLiteral("verify");
    case AgentWorkflowStage::Report: return QStringLiteral("report");
    case AgentWorkflowStage::Failed: return QStringLiteral("failed");
    case AgentWorkflowStage::Blocked: return QStringLiteral("blocked");
    }
    return QStringLiteral("collect");
}

QString AgentWorkflow::stageLabel() const {
    switch (m_stage) {
    case AgentWorkflowStage::Collect: return QCoreApplication::translate("AgentWorkflow", "收集信息");
    case AgentWorkflowStage::AwaitPlanApproval: return QCoreApplication::translate("AgentWorkflow", "等待确认计划");
    case AgentWorkflowStage::Execute: return QCoreApplication::translate("AgentWorkflow", "执行计划");
    case AgentWorkflowStage::Verify: return QCoreApplication::translate("AgentWorkflow", "验证结果");
    case AgentWorkflowStage::Report: return QCoreApplication::translate("AgentWorkflow", "汇总报告");
    case AgentWorkflowStage::Failed: return QCoreApplication::translate("AgentWorkflow", "已失败");
    case AgentWorkflowStage::Blocked: return QCoreApplication::translate("AgentWorkflow", "受阻");
    }
    return {};
}

void AgentWorkflow::reset(const QString &reason) {
    m_stage = AgentWorkflowStage::Collect;
    m_goal.clear();
    m_steps.clear();
    m_planApproved = false;
    m_evidenceIds.clear();
    m_touchedTools.clear();
    m_executedSteps = 0;
    m_failedSteps = 0;
    m_stepRetries.clear();
    m_lastFailureRetryable = false;
    m_haltedSteps = 0;
    m_haltedReason.clear();
    m_verified = false;
    m_failureReason = reason;
    m_blockedReason.clear();
    // 换处置：崩溃要求跟着处置走，等控制器把新处置的 crashKey 同步过来。
    m_hasCrash = false;
}

void AgentWorkflow::setCrashKey(const QString &crashKey) { m_hasCrash = !crashKey.isEmpty(); }

bool AgentWorkflow::isRepairStep(const AgentPlanStep &step) const {
    const AgentToolSpec toolSpec = AgentToolRegistry::find(step.tool);
    return isWriteRisk(toolSpec.risk);
}

bool AgentWorkflow::isVerifyStep(const AgentPlanStep &step) const {
    if (step.verify) return true;
    const AgentToolSpec toolSpec = AgentToolRegistry::find(step.tool);
    return step.tool.startsWith(QStringLiteral("diagnostics.")) ||
           step.tool == QStringLiteral("instance.integrity") ||
           step.tool == QStringLiteral("instance.context") ||
           step.tool == QStringLiteral("settings.get") ||
           step.tool == QStringLiteral("mods.list") ||
           step.tool == QStringLiteral("instance.testLaunch") ||
           step.tool == QStringLiteral("repair.verify");
}

bool AgentWorkflow::validateSteps(const QList<AgentPlanStep> &steps,
                                  QList<AgentPlanStep> *normalized, QString *problem,
                                  int completedCount) const {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return false;
    };
    if (steps.isEmpty()) return fail(QCoreApplication::translate("AgentWorkflow", "计划未包含任何步骤。"));
    if (m_skill.maxSteps > 0 && steps.size() + completedCount > m_skill.maxSteps) {
        return fail(QCoreApplication::translate("AgentWorkflow", "计划步数超过上限（%1）。").arg(m_skill.maxSteps));
    }
    // 目标与步骤各自一条：只说“缺 goal”模型可能以为指的是 steps 里的字段名（#304 那次
    // `arguments is missing required field goal` 就是这么撞的），所以两句都把字段与模板给全。
    bool hasVerify = false;
    bool hasRepair = false;
    for (int i = 0; i < completedCount; ++i) {
        hasRepair |= isRepairStep(m_steps.at(i));
    }
    normalized->clear();
    normalized->reserve(steps.size());
    for (int i = 0; i < steps.size(); ++i) {
        const AgentPlanStep &step = steps.at(i);
        const QString label = QCoreApplication::translate("AgentWorkflow", "第 %1 步").arg(completedCount + i + 1);
        const AgentToolSpec toolSpec = AgentToolRegistry::find(step.tool);
        if (toolSpec.name.isEmpty()) {
            QString message = QCoreApplication::translate(
                                  "AgentWorkflow", "%1 的工具 %2 不存在。")
                                  .arg(label, step.tool);
            const QStringList suggestions = closestPlanToolNames(step.tool, m_skill);
            if (!suggestions.isEmpty()) {
                message += QCoreApplication::translate(
                               "AgentWorkflow", "最接近的合法工具名：%1。")
                               .arg(suggestions.join(QStringLiteral(", ")));
            }
            message += QCoreApplication::translate(
                "AgentWorkflow",
                "工具内部名用点号写法（例如 %1），不是下划线写法。")
                .arg(QStringLiteral("mods.setEnabled"));
            return fail(message);
        }
        if (step.tool.startsWith(QStringLiteral("workflow."))) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1 不能为工作流工具本身。").arg(label));
        }
        if (!m_skill.allows(step.tool)) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1 的工具 %2 在当前会话中不可用。").arg(label, step.tool));
        }
        if (m_skill.readOnly && isWriteRisk(toolSpec.risk)) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1 为写操作，当前会话仅限只读。").arg(label));
        }
        // 引用与被引用都判：引用只能指前序步骤，往前指会让执行顺序无解。
        QJsonObject staticArgs;
        QJsonObject deferred;
        QString referenceProblem;
        if (!splitDeferred(step.arguments, &staticArgs, &deferred, &referenceProblem)) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1：%2").arg(label, referenceProblem));
        }
        for (auto it = deferred.begin(); it != deferred.end(); ++it) {
            const QString path = it.value().toObject().value(QStringLiteral("$from")).toString();
            const int source = path.mid(int(qstrlen("step:")),
                                        path.indexOf(QLatin1Char('.')) - int(qstrlen("step:")))
                                   .toInt();
            if (source >= completedCount + i) {
                const int maxIndex = completedCount + i - 1;
                QString rangeHint = QCoreApplication::translate(
                    "AgentWorkflow",
                    "已完成 %1 步；本次剩余步骤从第 %2 步开始（索引 %3）；")
                    .arg(completedCount)
                    .arg(completedCount + 1)
                    .arg(completedCount);
                if (maxIndex >= 0) {
                    const int pathStart = path.indexOf(QLatin1Char('.'));
                    const QString rewritten = pathStart > 0
                        ? QStringLiteral("step:%1").arg(maxIndex) + path.mid(pathStart)
                        : QStringLiteral("step:%1.result.data.<field>").arg(maxIndex);
                    rangeHint += QCoreApplication::translate(
                        "AgentWorkflow",
                        "合法引用范围是索引 0–%1。请将 %2 的 %3 改为 "
                        "{\"$from\":\"%4\"} 后重新提交。")
                        .arg(maxIndex)
                        .arg(label, it.key(), rewritten);
                } else {
                    rangeHint += QCoreApplication::translate(
                        "AgentWorkflow",
                        "当前步骤没有可引用的前序步骤，不能使用 $from；"
                        "请删除该字段，改用具体值。");
                }
                return fail(QCoreApplication::translate(
                                "AgentWorkflow",
                                "%1 的参数 %2 引用了第 %3 步（或更后），只能引用前序步骤。")
                                .arg(label, it.key())
                                .arg(source + 1) +
                            rangeHint);
            }
        }
        QString schemaProblem;
        // 缺 transactionId / workspaceId 时把模板直接给出来：这两个值由 `repair.begin` 执行后才
        // 产生，提交时只能写成引用；只说"缺字段"模型会在同一面墙上撞五次（#290）。
        const auto schemaFailure = [&](const QString &problem) {
            const bool wantsTransaction = problem.contains(QStringLiteral("transactionId")) ||
                                          problem.contains(QStringLiteral("workspaceId"));
            int beginAt = -1;
            if (wantsTransaction) {
                for (int j = 0; j < completedCount + i; ++j) {
                    const AgentPlanStep &prior = j < completedCount ? m_steps.at(j)
                                                                  : steps.at(j - completedCount);
                    if (prior.tool == QStringLiteral("repair.begin")) {
                        beginAt = j;
                        break;
                    }
                }
            }
            if (beginAt < 0) {
                return QCoreApplication::translate("AgentWorkflow", "%1 的参数无效：%2")
                    .arg(label, problem);
            }
            return QCoreApplication::translate(
                       "AgentWorkflow",
                       "%1 的参数无效：%2。transactionId 与 workspaceId 由第 %3 步 %4 执行后才产生，"
                       "提交计划时写成 "
                       "{\"$from\":\"step:%5.result.data.transactionId\"}（workspaceId 同理）。")
                .arg(label, problem)
                .arg(beginAt + 1)
                // 计划里写的是内部名（点号）：这里给点号名，别把线上名混进来（#499 第 5 项）。
                .arg(QStringLiteral("repair.begin"))
                .arg(beginAt);
        };
        // 前置 repair.begin 存在时，workspaceId / transactionId 可以在执行期按活动事务自动注入，
        // 计划步骤里允许省略；校验用的副本补一个占位值，计划卡与快照里仍保留用户写的原参数。
        int priorBeginIndex = -1;
        for (int j = 0; j < completedCount + i; ++j) {
            const AgentPlanStep &prior = j < completedCount ? m_steps.at(j)
                                                            : steps.at(j - completedCount);
            if (prior.tool == QStringLiteral("repair.begin")) {
                priorBeginIndex = j;
                break;
            }
        }
        QJsonObject schemaArgs = AgentToolRegistry::normalizeToolArguments(
            AgentToolRegistry::internalName(step.tool),
            AgentToolRegistry::stripNullOptionals(toolSpec.schema, staticArgs));
        staticArgs = schemaArgs;
        if (priorBeginIndex >= 0) {
            const QJsonObject properties =
                toolSpec.schema.value(QStringLiteral("properties")).toObject();
            for (const QString &field : {QStringLiteral("workspaceId"),
                                         QStringLiteral("transactionId")}) {
                if (!properties.contains(field) || staticArgs.contains(field) ||
                    deferred.contains(field)) {
                    continue;
                }
                schemaArgs.insert(field, QStringLiteral("__implied_context__"));
            }
        }
        // 静态部分照旧逐个字段校：缺字段、多字段、类型不对都在提交时指出来。空参数也要校 ——
        // `repair.verify` 传 `{}` 少一个必填的 transactionId 时，原先因为 `staticArgs` 为空直接
        // 跳过了校验，计划能提交、能进快照、能弹审批卡，直到执行时才失败（#294-4）。
        if (!AgentToolRegistry::validateArguments(toolSpec.schema, schemaArgs, &schemaProblem)) {
            const bool onlyDeferredMissing =
                schemaProblem.contains(QStringLiteral("is missing required field"));
            if (!onlyDeferredMissing || deferred.isEmpty()) {
                return fail(schemaFailure(schemaProblem));
            }
            // 缺的字段正好全在引用里：只校验引用覆盖了哪些必填字段，不再要求现在就给值。
            const QJsonObject schema = toolSpec.schema;
            const bool covered = [&] {
                const QJsonArray required = schema.value(QStringLiteral("required")).toArray();
                for (const QJsonValue &field : required) {
                    const QString name = field.toString();
                    if (staticArgs.contains(name)) continue;
                    if (!deferred.contains(name)) return false;
                }
                return true;
            }();
            if (!covered) {
                return fail(schemaFailure(schemaProblem));
            }
        }
        if (step.reason.size() > kMaxReasonLength) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1 的说明过长（上限 %2 字）。")
                            .arg(label)
                            .arg(kMaxReasonLength));
        }
        if (step.rollback.size() > kMaxReasonLength) {
            return fail(QCoreApplication::translate("AgentWorkflow", "%1 的回退方式过长（上限 %2 字）。")
                            .arg(label)
                            .arg(kMaxReasonLength));
        }
        if (isRepairStep(step)) hasRepair = true;
        AgentPlanStep normalizedStep = step;
        // 验证步可以由工具本身认出来：`repair.verify` / `instance.testLaunch` 就是验证动作，
        // 模型漏写 `"verify": true` 不该让整份计划被拒。
        const bool executionVerify = step.tool == QStringLiteral("instance.testLaunch") ||
                                     step.tool == QStringLiteral("repair.verify");
        if (executionVerify) normalizedStep.verify = true;
        if (normalizedStep.verify) {
            // 测试启动会起进程（risk=Command），但不写原实例；它是 S5.1 的验证步。
            if (isWriteRisk(toolSpec.risk) && !executionVerify) {
                return fail(QCoreApplication::translate("AgentWorkflow", "%1 被标记为验证步，但其为写操作。").arg(label));
            }
            hasVerify = true;
        }
        // `arguments` 只留静态部分：执行期再和 `deferredArguments` 合成。
        // 这样计划卡上“这一步现在就知道什么”和“等上一步给出什么”不会混在一起。
        normalizedStep.arguments = staticArgs;
        normalizedStep.deferredArguments = deferred;
        normalized->append(normalizedStep);
    }
    const bool rollbackCleanupOnly = completedCount > 0 && isRollbackOnlySteps(steps);
    if (!hasRepair && !rollbackCleanupOnly) {
        return fail(QCoreApplication::translate("AgentWorkflow", "计划未包含任何修复步骤，不能仅包含只读步骤。"));
    }
    if (!hasVerify && !rollbackCleanupOnly) {
        // 把模板直接给出来：只说“缺验证步”模型会反复交同一份（#304）。
        int beginIndex = -1;
        for (int j = 0; j < completedCount + int(steps.size()); ++j) {
            const AgentPlanStep &prior = j < completedCount ? m_steps.at(j)
                                                            : steps.at(j - completedCount);
            if (prior.tool == QStringLiteral("repair.begin")) {
                beginIndex = j;
                break;
            }
        }
        const int referenceIndex = beginIndex >= 0 ? beginIndex : 0;
        const QString reason =
            QCoreApplication::translate("AgentWorkflow", "验证修复结果");
        const QString templateText = QStringLiteral(
            "{\"tool\":\"repair.verify\",\"arguments\":{\"transactionId\":"
            "{\"$from\":\"step:%1.result.data.transactionId\"}},"
            "\"reason\":\"%2\",\"verify\":true}")
            .arg(referenceIndex)
            .arg(reason);
        return fail(QCoreApplication::translate(
            "AgentWorkflow",
            "计划须至少包含一个验证步骤：将某一步设为 `\"verify\": true`，或直接使用 repair.verify / "
            "instance.testLaunch（这两个工具本身即为验证步骤）。当前计划的所有步骤都是写操作，"
            "没有任何一步能验证修复结果。可直接复制到 planSteps 的修正模板：%1。")
            .arg(templateText));
    }
    return true;
}

bool AgentWorkflow::submitPlan(const QString &goal, const QList<AgentPlanStep> &steps,
                               QString *problem) {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return false;
    };
    // 计划不再是写操作的前提：任何会话都可以提交，批准一次覆盖计划内多步。
    if (goal.trimmed().isEmpty()) {
        // 模板给全：`goal` 是顶层字段，不在 steps 里。
        return fail(QCoreApplication::translate(
            "AgentWorkflow",
            "计划缺少目标：顶层 `goal`（≤ %1 字）没有写。整个参数是 "\
            "{\"goal\":\"…\",\"steps\":[{\"tool\":\"…\",\"arguments\":{},\"reason\":\"…\"}]}；"
            "`goal` 与 `steps` 平级。")
            .arg(kMaxGoalLength));
    }
    if (goal.size() > kMaxGoalLength) {
        return fail(QCoreApplication::translate("AgentWorkflow", "计划目标过长（上限 %1 字）。")
                        .arg(kMaxGoalLength));
    }
    QList<AgentPlanStep> normalized;
    if (!validateSteps(steps, &normalized, problem)) return false;

    m_goal = goal.trimmed();
    m_steps = normalized;
    m_planApproved = false;
    m_executedSteps = 0;
    m_failedSteps = 0;
    m_stepRetries.clear();
    m_lastFailureRetryable = false;
    m_haltedSteps = 0;
    m_haltedReason.clear();
    m_failureReason.clear();
    m_verified = false;
    m_stage = AgentWorkflowStage::AwaitPlanApproval;
    return true;
}

bool AgentWorkflow::canAmendPlan() const {
    if (!m_planApproved) return false;
    if (m_stage != AgentWorkflowStage::Execute && m_stage != AgentWorkflowStage::Verify &&
        m_stage != AgentWorkflowStage::Failed) {
        return false;
    }
    // 至少要还能换掉一步：已经全跑完的计划没有可改的部分。
    return m_executedSteps < m_steps.size();
}

bool AgentWorkflow::amendPlan(const QList<AgentPlanStep> &remainingSteps, QString *problem) {
    if (!canAmendPlan()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                "AgentWorkflow",
                "当前无法修改计划：仅已批准且未结束的计划可以修改剩余步骤。");
        }
        return false;
    }
    // 剩余步骤没写验证步时，有活动事务就直接补一步：缺验证步是 amendPlan 最常见的协议
    // 失败，模型只剩这一步可改，补上比退回一条错误更安全。没有活动事务就不擅自补，
    // 由 validateSteps 的报错给出可复制的修正模板。
    QList<AgentPlanStep> stepsToValidate = remainingSteps;
    bool needsVerify = !isRollbackOnlySteps(remainingSteps);
    for (const AgentPlanStep &step : remainingSteps) {
        if (isVerifyStep(step)) {
            needsVerify = false;
            break;
        }
    }
    if (needsVerify && !remainingSteps.isEmpty()) {
        int beginIndex = -1;
        for (int j = 0; j < m_executedSteps; ++j) {
            if (m_steps.at(j).tool == QStringLiteral("repair.begin")) beginIndex = j;
        }
        for (int j = 0; j < remainingSteps.size(); ++j) {
            if (remainingSteps.at(j).tool == QStringLiteral("repair.begin")) {
                beginIndex = m_executedSteps + j;
                break;
            }
        }
        AgentRepairTransactionRecord active;
        const bool hasActive = !m_instanceId.isEmpty() &&
                               AgentRepairTransactionStore().activeForInstance(
                                   m_instanceId, &active, nullptr);
        if (hasActive) {
            QJsonObject verifyArgs;
            if (beginIndex >= 0) {
                verifyArgs.insert(
                    QStringLiteral("transactionId"),
                    QJsonObject{{QStringLiteral("$from"),
                                 QStringLiteral("step:%1.result.data.transactionId")
                                     .arg(beginIndex)}});
            } else if (!active.id.trimmed().isEmpty()) {
                verifyArgs.insert(QStringLiteral("transactionId"), active.id.trimmed());
            }
            if (!verifyArgs.isEmpty()) {
                AgentPlanStep verifyStep;
                verifyStep.tool = QStringLiteral("repair.verify");
                verifyStep.arguments = verifyArgs;
                verifyStep.reason =
                    QCoreApplication::translate("AgentWorkflow", "自动补上的验证步");
                verifyStep.verify = true;
                int insertAt = stepsToValidate.size();
                for (int j = 0; j < stepsToValidate.size(); ++j) {
                    if (stepsToValidate.at(j).tool == QStringLiteral("repair.finish")) {
                        insertAt = j;
                        break;
                    }
                }
                stepsToValidate.insert(insertAt, verifyStep);
            }
        }
    }
    QList<AgentPlanStep> normalized;
    if (!validateSteps(stepsToValidate, &normalized, problem, m_executedSteps)) return false;
    // 已执行的步数不动：改的只是排在这一步之后的那几格。
    m_steps = m_steps.mid(0, m_executedSteps) + normalized;
    m_planApproved = false;
    m_failedSteps = 0;
    m_stepRetries.clear();
    m_lastFailureRetryable = false;
    m_haltedSteps = 0;
    m_haltedReason.clear();
    m_failureReason.clear();
    // 改完要重新点一次头：计划批准的是“这几步具体写什么”。
    m_stage = AgentWorkflowStage::AwaitPlanApproval;
    return true;
}

QJsonObject AgentWorkflow::planJson() const {
    QJsonArray steps;
    for (const AgentPlanStep &step : m_steps) steps.append(step.toJson());
    return QJsonObject{{QStringLiteral("goal"), m_goal},
                       {QStringLiteral("steps"), steps},
                       {QStringLiteral("approved"), m_planApproved},
                       {QStringLiteral("stage"), stageName()}};
}

QString AgentWorkflow::planPreview() const {
    QString text = QCoreApplication::translate("AgentWorkflow", "目标：%1\n").arg(m_goal);
    int index = 1;
    for (const AgentPlanStep &step : m_steps) {
        text += QStringLiteral("%1. %2 — %3").arg(index).arg(step.tool, step.reason);
        if (step.verify) text += QCoreApplication::translate("AgentWorkflow", "（验证步）");
        text += QLatin1Char('\n');
        if (!step.rollback.isEmpty()) {
            text += QCoreApplication::translate("AgentWorkflow", "回退：%1\n").arg(step.rollback);
        }
        if (!step.arguments.isEmpty()) {
            text += QString::fromUtf8(
                QJsonDocument(step.arguments).toJson(QJsonDocument::Compact));
            text += QLatin1Char('\n');
        }
        ++index;
    }
    return text.trimmed();
}

void AgentWorkflow::approvePlan(bool approved) {
    if (m_stage != AgentWorkflowStage::AwaitPlanApproval) return;
    m_planApproved = approved;
    if (!approved) {
        reset(QCoreApplication::translate("AgentWorkflow", "用户拒绝了修复计划。"));
        m_stage = AgentWorkflowStage::Collect;
        return;
    }
    m_stage = AgentWorkflowStage::Execute;
}

bool AgentWorkflow::stepAllows(const QString &tool) const {
    if (!requiresPlan()) return true;
    if (!m_planApproved) return false;
    // 只放行**当前这一**步：修复和验证是有顺序的，跳过验证直接再写一遍不算数。
    if (m_executedSteps >= m_steps.size()) return false;
    return m_steps.at(m_executedSteps).tool == tool;
}

bool AgentWorkflow::matchesPlannedStep(const AgentPlanStep &step, const QJsonObject &arguments) {
    const QString tool = AgentToolRegistry::internalName(step.tool);
    // 静态字段必须全在、且逐个相等；计划里写了等价默认值而调用省略了也放行。
    for (auto it = step.arguments.begin(); it != step.arguments.end(); ++it) {
        if (!arguments.contains(it.key())) {
            if (isDefaultArgumentValue(tool, it.key(), it.value())) continue;
            return false;
        }
        if (arguments.value(it.key()) != it.value()) return false;
    }
    // 多出来的键只许是引用字段、自动注入的上下文或已知默认值。
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (step.arguments.contains(it.key())) continue;
        if (step.deferredArguments.contains(it.key())) continue;
        if (isImpliedContextKey(it.key()) && it.value().isString() &&
            !it.value().toString().trimmed().isEmpty()) {
            continue;
        }
        if (isDefaultArgumentValue(tool, it.key(), it.value())) continue;
        return false;
    }
    return true;
}

bool AgentWorkflow::stepArgumentsMatch(const AgentPlanStep &step, const QJsonObject &arguments) {
    const QString tool = AgentToolRegistry::internalName(step.tool);
    // 整份参数对象比：计划这一步的静态参数，加上执行控制器从 `$from` 解析出来填进去的字段，
    // 以及自动注入的 workspaceId / transactionId 与已知等价默认值。静态字段的值必须相同；
    // `$from` 字段的取值只有执行控制器能给，计划里存的是引用路径，这里确认它确实属于这一步就够了。
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (step.arguments.contains(it.key())) {
            if (step.arguments.value(it.key()) != it.value()) return false;
            continue;
        }
        if (step.deferredArguments.contains(it.key())) continue;
        if (isImpliedContextKey(it.key()) && it.value().isString() &&
            !it.value().toString().trimmed().isEmpty()) {
            continue;
        }
        if (isDefaultArgumentValue(tool, it.key(), it.value())) continue;
        return false;
    }
    for (auto it = step.arguments.begin(); it != step.arguments.end(); ++it) {
        if (!arguments.contains(it.key())) {
            if (isDefaultArgumentValue(tool, it.key(), it.value())) continue;
            return false;
        }
    }
    for (auto it = step.deferredArguments.begin(); it != step.deferredArguments.end(); ++it) {
        if (!arguments.contains(it.key())) return false;
    }
    return true;
}

bool AgentWorkflow::planCovers(const QString &tool, const QJsonObject &resolvedArguments) const {
    // 读回的计划不带批准（B2-2：盘上的 PlanRecord 一律 approved=false），所以 `m_planApproved`
    // 为假时这里直接返回假，不需要另判来源。
    if (!m_planApproved) return false;
    // 失败或受阻之后计划不再覆盖任何一步：先说明原因、重新提交计划。
    // 原地重发同一步且还有重试次数时例外：那一步的批准仍然有效，不重新审批。
    const bool retrying = stepRetryAvailable(tool, resolvedArguments);
    if (!retrying && m_stage != AgentWorkflowStage::Execute &&
        m_stage != AgentWorkflowStage::Verify) {
        return false;
    }
    if (m_executedSteps >= m_steps.size()) return false;
    const AgentPlanStep &step = m_steps.at(m_executedSteps);
    if (AgentToolRegistry::internalName(step.tool) != AgentToolRegistry::internalName(tool)) return false;
    return stepArgumentsMatch(step, resolvedArguments);
}

int AgentWorkflow::nextStepIndex() const { return m_executedSteps; }

bool AgentWorkflow::stepRetryAvailable(const QString &tool, const QJsonObject &arguments) const {
    if (!m_planApproved || m_executedSteps >= m_steps.size()) return false;
    if (!m_lastFailureRetryable) return false;
    if (m_stepRetries.value(m_executedSteps, 0) >= AgentToolError::kMaxStepRetries) return false;
    const AgentPlanStep &step = m_steps.at(m_executedSteps);
    if (AgentToolRegistry::internalName(step.tool) != AgentToolRegistry::internalName(tool)) {
        return false;
    }
    return stepArgumentsMatch(step, arguments);
}

void AgentWorkflow::recordResult(const Agent::ToolCall &call, const AgentToolResult &result) {
    const QString internalTool = AgentToolRegistry::internalName(call.name);
    m_touchedTools.insert(internalTool);
    const QJsonArray evidenceIds = result.data.value(QStringLiteral("evidenceIds")).toArray();
    for (const QJsonValue &value : evidenceIds) {
        const QString id = value.toString();
        if (!id.isEmpty() && !m_evidenceIds.contains(id)) m_evidenceIds.append(id);
    }
    for (const QJsonValue &value : result.data.value(QStringLiteral("evidence")).toArray()) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && !m_evidenceIds.contains(id)) m_evidenceIds.append(id);
    }
    const auto resetAfterRollback = [this] {
        m_steps.clear();
        m_goal.clear();
        m_planApproved = false;
        m_executedSteps = 0;
        m_failedSteps = 0;
        m_stepRetries.clear();
        m_lastFailureRetryable = false;
        m_haltedSteps = 0;
        m_haltedReason.clear();
        m_failureReason.clear();
        m_verified = false;
        m_stage = AgentWorkflowStage::Collect;
    };
    // 失败之后事务已经回滚：这份计划写下的东西全部作废，回到 Collect 重新规划或单步做。
    // 不退出来的话，工作流一直停在 Failed，`repair.begin` / `loader.install` 这类写工具会
    // 被审批闸按「计划已停在这一步」一直拦着，模型只能反复交同一份计划。
    //
    // Auto-safe 自动回滚（D12）是同一件事的另一种走法：`repair.verify` 失败时事务工具自己把
    // 事务回滚了，结果里带 `autoRollback.ok`。这条结果本身是失败（Error），阶段还没走到
    // Failed，不认它的话工作流停在 Failed 并建议再调 `repair.finish` 回滚 —— 而事务早已结束。
    const bool verifyAutoRolledBack =
        internalTool == QStringLiteral("repair.verify") &&
        result.data.value(QStringLiteral("autoRollback"))
            .toObject()
            .value(QStringLiteral("ok"))
            .toBool(false);
    if (verifyAutoRolledBack ||
        (m_stage == AgentWorkflowStage::Failed && result.status == AgentToolResult::Status::Ok &&
         (internalTool == QStringLiteral("repair.finish") ||
          internalTool == QStringLiteral("repair.recover")) &&
         call.arguments.value(QStringLiteral("action")).toString() == QLatin1String("rollback"))) {
        resetAfterRollback();
        return;
    }
    if (m_stage != AgentWorkflowStage::Execute && m_stage != AgentWorkflowStage::Verify) return;
    if (m_steps.isEmpty()) return;
    // 计划里的一步：按顺序推进；失败即停（不让模型跳过失败继续“成功”）。
    if (m_steps.size() > m_executedSteps) {
        const AgentPlanStep &step = m_steps.at(m_executedSteps);
        // 同名不同参的调用不算这一步：它按计划外处理（逐次确认），也不推进步号。
        if (AgentToolRegistry::internalName(step.tool) != internalTool ||
            !stepArgumentsMatch(step, call.arguments)) {
            return;
        }
        // 挂起（异步还没出终态、或中途又要一张卡）：步号与阶段都不动，结果从别的出口回来再记。
        if (result.status == AgentToolResult::Status::Pending ||
            result.status == AgentToolResult::Status::ApprovalRequired) {
            return;
        }
        // 用户拒绝 / 策略阻断：记成 halted，与工具失败分开 —— 不推进步号、不把计划判死，
        // 模型可以换一步、改计划或原地重发。
        if (result.status == AgentToolResult::Status::Cancelled ||
            result.status == AgentToolResult::Status::Blocked) {
            ++m_haltedSteps;
            m_haltedReason =
                QCoreApplication::translate("AgentWorkflow",
                                            "第 %1 步（%2）被中止（用户拒绝或策略阻断）：%3")
                    .arg(m_executedSteps + 1)
                    .arg(step.tool, result.summary);
            return;
        }
        if (result.status != AgentToolResult::Status::Ok) {
            const bool retryable = AgentToolError::isRetryableStepFailure(result);
            m_lastFailureRetryable = retryable;
            const int used = m_stepRetries.value(m_executedSteps, 0);
            if (retryable && used < AgentToolError::kMaxStepRetries) {
                // 原地重发同一步：不转失败、不重交计划、不重新审批、不重开事务。
                m_stepRetries.insert(m_executedSteps, used + 1);
                return;
            }
            ++m_failedSteps;
            m_failureReason = QCoreApplication::translate("AgentWorkflow", "第 %1 步（%2）失败：%3")
                                  .arg(m_executedSteps + 1)
                                  .arg(step.tool, result.summary);
            if (retryable) {
                m_failureReason += QCoreApplication::translate(
                    "AgentWorkflow", "（已原地重试 %1 次）").arg(used);
            }
            m_stage = AgentWorkflowStage::Failed;
            return;
        }
        m_lastFailureRetryable = false;
        ++m_executedSteps;
        if (step.verify) {
            m_verified = true;
            m_stage = AgentWorkflowStage::Verify;
        } else if (m_executedSteps == m_steps.size() && !m_verified &&
                   isRollbackCleanupStep(step)) {
            resetAfterRollback();
        }
    }
}

bool AgentWorkflow::canFinish(QString *problem) const {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return false;
    };
    if (m_stage == AgentWorkflowStage::Failed) {
        return fail(m_failureReason.isEmpty() ? QCoreApplication::translate("AgentWorkflow", "工作流已失败。") : m_failureReason);
    }
    // 受阻是一条独立的终止路：已经上报“缺能力/权限/信息”，完成闸就不该再要求
    // 已批准的计划、全执行、已验证 —— 那些要求只会逼模型反复重提计划。
    if (m_stage == AgentWorkflowStage::Blocked) return true;
    // 计划是可选的，但一旦提交并批准了，完成闸就按计划验收：不能半途报完成。
    if (m_skill.requiresPlan || m_planApproved) {
        if (!m_planApproved) {
            return fail(QCoreApplication::translate(
                "AgentWorkflow",
                "修复计划尚未通过审批。无法继续时，请先调用 workflow.reportBlocked 说明原因。"));
        }
        if (m_executedSteps < m_steps.size()) {
            const auto describeSteps = [this](int from, int to) {
                QStringList parts;
                constexpr int kListLimit = 12;
                for (int i = from; i < to; ++i) {
                    if (parts.size() >= kListLimit) {
                        parts.append(QCoreApplication::translate(
                                         "AgentWorkflow", "…（共 %1 步）")
                                         .arg(to - from));
                        break;
                    }
                    parts.append(QCoreApplication::translate(
                                     "AgentWorkflow", "第 %1 步 %2")
                                     .arg(i + 1)
                                     .arg(m_steps.at(i).tool));
                }
                if (parts.isEmpty()) {
                    return QCoreApplication::translate("AgentWorkflow", "无");
                }
                return parts.join(QStringLiteral("; "));
            };
            return fail(QCoreApplication::translate(
                            "AgentWorkflow",
                            "计划仍有 %1 步未执行（已完成 %2 步：%3；还差：%4）。"
                            "直接调用成功不算计划步骤，须按计划顺序补齐；"
                            "无法继续时，请先调用 workflow.reportBlocked 说明原因。")
                            .arg(m_steps.size() - m_executedSteps)
                            .arg(m_executedSteps)
                            .arg(describeSteps(0, m_executedSteps),
                                 describeSteps(m_executedSteps, int(m_steps.size()))) +
                        (m_haltedReason.isEmpty()
                             ? QString()
                             : QCoreApplication::translate("AgentWorkflow", "被中止的那一步：%1")
                                   .arg(m_haltedReason)));
        }
        if (!m_verified) {
            return fail(QCoreApplication::translate(
                "AgentWorkflow",
                "未执行验证步，不能标记完成。无法继续时，请先调用 workflow.reportBlocked 说明原因。"));
        }
    }
    // 崩溃处置：要求先拿到现场（#317 E3）。两个诊断工具任一个碰过就够：一个读最近一次异常
    // 退出事实，一个解析崩溃报告，都足以支撑结论。
    if (m_hasCrash) {
        bool touchedCrash = false;
        for (const QString &equivalent : equivalentTools(QStringLiteral("diagnostics.crash"))) {
            if (m_touchedTools.contains(equivalent)) {
                touchedCrash = true;
                break;
            }
        }
        if (!touchedCrash) {
            return fail(QCoreApplication::translate(
                "AgentWorkflow",
                "本次处置始于崩溃：结束前须先调用 diagnostics.crash 或 diagnostics.crashSnapshot 获取现场。"));
        }
    }
    if (m_evidenceIds.isEmpty()) return fail(QCoreApplication::translate("AgentWorkflow", "缺少证据 id，不能标记完成。"));
    if (!m_instanceId.isEmpty()) {
        AgentRepairTransactionStore transactions;
        AgentRepairTransactionRecord active;
        if (transactions.activeForInstance(m_instanceId, &active, nullptr)) {
            return fail(QCoreApplication::translate("AgentWorkflow", "仍有未结束的修复事务（%1）；需先通过 repair.finish 提交或回滚。")
                            .arg(active.id));
        }
    }
    return true;
}

void AgentWorkflow::markFinished() {
    if (m_stage != AgentWorkflowStage::Failed) m_stage = AgentWorkflowStage::Report;
}

void AgentWorkflow::markFailed(const QString &reason) {
    m_stage = AgentWorkflowStage::Failed;
    m_failureReason = reason;
}

void AgentWorkflow::markBlocked(const QString &reason) {
    m_stage = AgentWorkflowStage::Blocked;
    m_blockedReason = reason;
}

void AgentWorkflow::syncEvidenceIds(const QStringList &ids) {
    m_evidenceIds.clear();
    for (const QString &id : ids) {
        if (!id.isEmpty() && !m_evidenceIds.contains(id)) m_evidenceIds.append(id);
    }
}

QJsonObject AgentWorkflow::statusJson() const {
    const bool needsPlan = m_skill.requiresPlan;
    QJsonObject object{{QStringLiteral("skill"), m_skill.id},
                       {QStringLiteral("skillName"), m_skill.name},
                       {QStringLiteral("stage"), stageName()},
                       {QStringLiteral("readOnly"), m_skill.readOnly},
                       {QStringLiteral("requiresPlan"), needsPlan},
                       {QStringLiteral("planApproved"), m_planApproved},
                       {QStringLiteral("steps"), m_steps.size()},
                       {QStringLiteral("executedSteps"), m_executedSteps},
                       {QStringLiteral("evidenceIds"), QJsonArray::fromStringList(m_evidenceIds)}};
    if (!m_blockedReason.isEmpty()) object.insert(QStringLiteral("blockedReason"), m_blockedReason);
    // 被中止的步数与原因：与工具失败分开，模型看得见「这一步是被拒绝的，不是坏了」。
    if (m_haltedSteps > 0) object.insert(QStringLiteral("haltedSteps"), m_haltedSteps);
    if (!m_haltedReason.isEmpty()) object.insert(QStringLiteral("haltedReason"), m_haltedReason);
    return object;
}

QString AgentWorkflow::statusLine() const {
    if (!active()) return QString();
    QString line = QCoreApplication::translate("AgentWorkflow", "阶段：%1").arg(stageLabel());
    if (!m_steps.isEmpty()) {
        line += QCoreApplication::translate("AgentWorkflow", " · 计划 %1/%2 步").arg(m_executedSteps).arg(m_steps.size());
    }
    if (!m_evidenceIds.isEmpty()) {
        line += QCoreApplication::translate("AgentWorkflow", " · 证据 %1 条").arg(m_evidenceIds.size());
    }
    return line;
}
