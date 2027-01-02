/**
 * @file AgentSkillLibraryTests.cpp
 * @brief #317 E1 skill 底座：文件头校验、索引、skill.load、加载记账与自动附上。
 *
 * 底座用例的 skill 全部落在临时目录，用 `AgentSkillLibrary::setResourceRootForTest()` 指过去，
 * 不进 `assets/agent/agent.qrc`；文件末尾 E2 一组用例改回默认根，查正式的 `assets/agent/skills/`。
 */

#include "Support.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentKnowledgeRules.hpp"
#include "agent/AgentLauncherTools.hpp"
#include "agent/AgentPromptLibrary.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentSessionStateBlock.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentSkillLibrary.hpp"
#include "agent/AgentSkillToolEngine.hpp"
#include "agent/AgentTool.hpp"
#include "agent/AgentWorkflow.hpp"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QStringList>
#include <QTemporaryDir>

namespace {

QByteArray skillFile(const QString &id, const QString &when, int version, const QByteArray &body) {
    return QByteArray("id: ") + id.toUtf8() + "\nwhen: " + when.toUtf8() + "\nversion: " +
           QByteArray::number(version) + "\n\n" + body + "\n";
}

bool writeFile(const QString &dir, const QString &name, const QByteArray &content) {
    QFile file(dir + QLatin1Char('/') + name);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(content) == content.size();
}

Agent::ToolCall skillCall(const QString &id, const QString &callId = QStringLiteral("call-skill")) {
    Agent::ToolCall call;
    call.id = callId;
    call.name = QStringLiteral("skill.load");
    call.arguments = QJsonObject{{QStringLiteral("id"), id}};
    return call;
}

/// #317 E2：正式 skill（`assets/agent/skills/`，经 qrc 内嵌）与常驻段 `core.md`。
void runOfficialSkillChecks() {
    // 资源里登记的 skill 与源码目录里的文件一一对应（少登记、多登记都算错）。
    QStringList onDisk = QDir(QStringLiteral(REPO_ROOT_PATH) + QStringLiteral("/assets/agent/skills"))
                             .entryList(QStringList{QStringLiteral("*.md")}, QDir::Files, QDir::Name);
    for (QString &name : onDisk) name.chop(3);
    const QStringList registered = AgentSkillLibrary::registeredIds();
    check(registered.size() == 9 && registered == onDisk, "正式 skill：注册表与 assets/agent/skills 一一对应",
          registered.join(QLatin1Char(',')) + QStringLiteral(" vs ") + onDisk.join(QLatin1Char(',')));

    // 反引号里 `ns.name` 形态的词：命名空间是工具命名空间的，必须是注册表里的工具；
    // 设置键（`memory.xmx`）与文件名（`options.txt`）不算工具。
    QStringList namespaces;
    for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
        const QString ns = spec.name.section(QLatin1Char('.'), 0, 0);
        if (!namespaces.contains(ns)) namespaces.append(ns);
    }
    const QStringList settingsKeys = AgentLauncherTools::settingsKeys();
    const QRegularExpression toolRef(QStringLiteral("`([a-z]+)\\.([A-Za-z]+)`"));
    const AgentKnowledge::CrashRuleSet rules = AgentKnowledge::loadCrashRules();
    check(!rules.rules.isEmpty(), "正式 skill：崩溃规则可读（签名检查的前提）");

    for (const QString &id : registered) {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
        check(doc.ok() && doc.id == id && doc.version > 0 && !doc.when.isEmpty() &&
                  !doc.when.contains(QLatin1Char('\n')),
              QStringLiteral("正式 skill：%1 能加载、文件头合法").arg(id), problem);
        if (!doc.ok()) continue;

        QStringList unknown;
        auto it = toolRef.globalMatch(doc.text);
        while (it.hasNext()) {
            const QRegularExpressionMatch match = it.next();
            const QString name = match.captured(1) + QLatin1Char('.') + match.captured(2);
            if (!namespaces.contains(match.captured(1)) || settingsKeys.contains(name)) continue;
            // 预算与受阻上报由执行控制器自己提供，不在 builtins() 里。
            const bool controllerTool = name == AgentExecutionController::budgetToolName() ||
                                        name == AgentExecutionController::blockedToolName();
            if (!controllerTool && AgentToolRegistry::find(name).name != name && !unknown.contains(name)) {
                unknown.append(name);
            }
        }
        check(unknown.isEmpty(), QStringLiteral("正式 skill：%1 引用的工具都在注册表里").arg(id),
              unknown.join(QStringLiteral(", ")));

        // 沿用 AgentSkillsTests 的规则：知识库里 ≥ 8 字符的签名串不许出现在提示词里。
        QStringList leaked;
        for (const AgentKnowledge::CrashRule &rule : rules.rules) {
            for (const QString &needle : rule.match) {
                if (needle.size() >= 8 && doc.text.contains(needle)) leaked.append(needle);
            }
        }
        check(leaked.isEmpty(), QStringLiteral("正式 skill：%1 没有崩溃签名").arg(id),
              leaked.join(QStringLiteral("; ")));
    }

    // 常驻段预算：core.md + 一个空行 + 索引不超过 `AgentPromptLibrary` 的常驻上限。
    QString problem;
    const AgentPrompt core = AgentPromptLibrary::load(QStringLiteral("core"), &problem);
    const QString index = AgentSkillLibrary::indexText();
    check(core.ok(), "常驻段：core.md 能加载", problem);
    check(index.count(QStringLiteral("\n- ")) == registered.size(), "常驻段：索引每个 skill 一行", index);
    const qsizetype resident = core.text.trimmed().toUtf8().size() + 2 + index.toUtf8().size();
    // 预算只有常量一处（`AgentPromptLibrary::maxResidentPromptBytes()`）；这里不另写一份数字。
    check(core.ok() && resident <= AgentPromptLibrary::maxResidentPromptBytes(),
          "常驻段：core.md + 索引不超过常驻预算", QString::number(resident));
}

}  // namespace

void runAgentSkillLibraryTests() {
    QTemporaryDir fixture;
    check(fixture.isValid(), "skill：临时目录可用");
    if (!fixture.isValid()) return;
    const QString dir = fixture.path();

    check(writeFile(dir, QStringLiteral("alpha.md"),
                    skillFile(QStringLiteral("alpha"),
                              QStringLiteral("Alpha tasks: something broke and needs a playbook."), 3,
                              QByteArray("Alpha body line one.\nUse skill.load or fs.read."))),
          "skill：alpha 测试文件写入");
    check(writeFile(dir, QStringLiteral("beta.md"),
                    skillFile(QStringLiteral("beta"), QStringLiteral("Beta tasks: install and verify."),
                              1, QByteArray("Beta body line one."))),
          "skill：beta 测试文件写入");
    // 文件头 id 与文件名不一致。
    check(writeFile(dir, QStringLiteral("broken.md"),
                    QByteArray("id: other\nwhen: Wrong id.\nversion: 1\n\nBody.\n")),
          "skill：坏文件头测试文件写入");
    // 超过预算：按当前上限造，不写死字节数。
    QByteArray hugeBody(AgentSkillLibrary::maxSkillBytes() + 1024, 'x');
    check(writeFile(dir, QStringLiteral("huge.md"),
                    skillFile(QStringLiteral("huge"), QStringLiteral("Huge tasks."), 1, hugeBody)),
          "skill：超大测试文件写入");

    AgentSkillLibrary::setResourceRootForTest(dir);

    // ---------------------------------------------------------------- 注册与加载
    const QStringList registered = AgentSkillLibrary::registeredIds();
    check(registered == QStringList{QStringLiteral("alpha"), QStringLiteral("beta"),
                                    QStringLiteral("broken"), QStringLiteral("huge")},
          "skill：注册表按文件名顺序列出全部文件", registered.join(QLatin1Char(',')));

    {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("alpha"), &problem);
        check(doc.ok() && problem.isEmpty(), "skill：正常加载", problem);
        check(doc.id == QStringLiteral("alpha") && doc.version == 3,
              "skill：解出 id 与 version", QStringLiteral("%1 v%2").arg(doc.id).arg(doc.version));
        check(doc.when == QStringLiteral("Alpha tasks: something broke and needs a playbook."),
              "skill：解出 when", doc.when);
        check(doc.text.startsWith(QStringLiteral("Alpha body line one.")) &&
                  !doc.text.contains(QStringLiteral("id: alpha")),
              "skill：正文不含文件头", doc.text.left(40));
        check(doc.hash.size() == 64, "skill：有 SHA-256", doc.hash);
    }
    {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("broken"), &problem);
        check(!doc.ok() && problem.contains(QStringLiteral("不一致")),
              "skill：文件头 id 与文件名不一致被拒", problem);
    }
    {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("huge"), &problem);
        check(!doc.ok() && problem.contains(QStringLiteral("预算")),
              "skill：超过预算被拒", problem);
    }
    {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("missing"), &problem);
        check(!doc.ok() && !problem.isEmpty(), "skill：未注册的 id 明确报错", problem);
    }
    check(AgentSkillLibrary::maxSkillBytes() == 10 * 1024, "skill：单个 skill 上限是 10 KB");

    // ---------------------------------------------------------------- 索引
    {
        const QString index = AgentSkillLibrary::indexText();
        check(index.startsWith(QStringLiteral("## Skills\n")), "skill 索引：固定标题", index.left(20));
        check(index.contains(QStringLiteral(
                  "Built-in playbooks. Load one with `skill.load` before acting on that kind of "
                  "task. The launcher may already have attached one (under an \"Attached skill:\" "
                  "heading); do not load it again.")),
              "skill 索引：固定说明");
        const int alphaLine = index.indexOf(QStringLiteral(
            "- alpha: Alpha tasks: something broke and needs a playbook."));
        const int betaLine =
            index.indexOf(QStringLiteral("- beta: Beta tasks: install and verify."));
        check(alphaLine > 0 && betaLine > alphaLine, "skill 索引：按注册顺序一行一个");
        check(!index.contains(QStringLiteral("- broken:")) &&
                  !index.contains(QStringLiteral("- huge:")),
              "skill 索引：坏文件不进行");
    }

    // ---------------------------------------------------------------- skill.load 工具
    {
        const AgentToolSpec spec = AgentToolRegistry::find(QStringLiteral("skill.load"));
        check(!spec.name.isEmpty() && spec.risk == AgentRisk::ReadOnly,
              "skill.load：在注册表里，风险是只读");
        QStringList options;
        for (const QJsonValue &value : spec.schema.value(QStringLiteral("properties"))
                                           .toObject()
                                           .value(QStringLiteral("id"))
                                           .toObject()
                                           .value(QStringLiteral("enum"))
                                           .toArray()) {
            options.append(value.toString());
        }
        check(options == registered, "skill.load：id 的 enum 由注册表生成",
              options.join(QLatin1Char(',')));
    }

    // ---------------------------------------------------------------- 加载与重复读
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentSkillToolEngine skillEngine;
        AgentCompositeToolEngine composite;
        composite.addEngine(&skillEngine);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.setSessionId(QStringLiteral("skill-session"));
        controller.setRepairState(
            QStringLiteral("skill-session"),
            AgentRepairState::fresh(QStringLiteral("skill-session"), QString(), QStringLiteral("general")),
            {});

        const Agent::ToolCall call = skillCall(QStringLiteral("alpha"));
        const AgentToolResult first = controller.invoke(call);
        check(first.status == AgentToolResult::Status::Ok &&
                  first.data.value(QStringLiteral("id")).toString() == QStringLiteral("alpha") &&
                  first.data.value(QStringLiteral("version")).toInt() == 3 &&
                  first.data.value(QStringLiteral("text")).toString().contains(
                      QStringLiteral("Alpha body line one.")),
              "skill.load：正常加载返回 {id, version, text}", first.summary);
        check(controller.repairState().loadedSkills == QStringList{QStringLiteral("alpha")},
              "skill.load：加载记进 loadedSkills",
              controller.repairState().loadedSkills.join(QLatin1Char(',')));

        // 同参再读：不走去重缓存（那会把全文原样再回一遍），由引擎按加载记账只回短句。
        const AgentToolResult again = controller.invoke(call);
        check(again.status == AgentToolResult::Status::Ok &&
                  again.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  !again.data.contains(QStringLiteral("text")) &&
                  !again.data.contains(QStringLiteral("reusedRepeat")),
              "skill.load：压缩前同参再读只回短句，不重复正文", again.summary);

        // 压缩之后正文没被捡回（skillsInContext 里没有）：同参再加载必须回全文。
        controller.setCompacted(true);
        const AgentToolResult afterCompaction = controller.invoke(call);
        check(afterCompaction.status == AgentToolResult::Status::Ok &&
                  !afterCompaction.data.contains(QStringLiteral("reusedRepeat")) &&
                  afterCompaction.data.value(QStringLiteral("text")).toString().contains(
                      QStringLiteral("Alpha body line one.")),
              "skill.load：压缩之后可以再加载", afterCompaction.summary);
        // 刚回过全文，正文就在上下文里：再读又只回短句。
        const AgentToolResult afterReload = controller.invoke(call);
        check(afterReload.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  !afterReload.data.contains(QStringLiteral("text")),
              "skill.load：压缩后重载过一次，再读只回短句", afterReload.summary);
        // 压缩投影已经捡回了 alpha 的正文：只回短句。
        controller.setCompacted(true, {QStringLiteral("alpha")});
        const AgentToolResult carried = controller.invoke(call);
        check(carried.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  !carried.data.contains(QStringLiteral("text")),
              "skill.load：压缩后正文已被捡回的只回短句", carried.summary);
        check(controller.repairState().loadedSkills.size() == 1,
              "skill.load：loadedSkills 不重复记",
              QString::number(controller.repairState().loadedSkills.size()));
    }

    // ---------------------------------------------------------------- 已附上/加载过的 skill 不再回全文（#317 E5）
    {
        AgentWorkflow workflow;
        workflow.setSkill(AgentSkillRegistry::find(QStringLiteral("general")));
        AgentSkillToolEngine skillEngine;
        AgentCompositeToolEngine composite;
        composite.addEngine(&skillEngine);
        composite.setWorkflow(&workflow);
        AgentExecutionController controller;
        controller.setEngine(&composite);
        controller.setWorkflow(&workflow);
        controller.setSessionId(QStringLiteral("skill-reload"));
        controller.setRepairState(
            QStringLiteral("skill-reload"),
            AgentRepairState::fresh(QStringLiteral("skill-reload"), QString(), QStringLiteral("general")),
            {});

        // 启动器已经附上（等同崩溃卡片转发）：加载记账里就有 alpha。
        Agent::Message user;
        user.role = Agent::Role::User;
        const QStringList attached =
            controller.attachSkillsToUserMessage(&user, {QStringLiteral("alpha")});
        check(attached == QStringList{QStringLiteral("alpha")},
              "skill.load 去重：先附上 alpha", attached.join(QLatin1Char(',')));

        const Agent::ToolCall alphaCall = skillCall(QStringLiteral("alpha"));
        const AgentToolResult repeated = controller.invoke(alphaCall);
        check(repeated.status == AgentToolResult::Status::Ok &&
                  repeated.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  repeated.data.value(QStringLiteral("id")).toString() == QStringLiteral("alpha") &&
                  repeated.data.value(QStringLiteral("version")).toInt() == 3 &&
                  !repeated.data.contains(QStringLiteral("text")) &&
                  repeated.summary.contains(QStringLiteral("已在本对话中附加或加载")),
              "skill.load 去重：附上过的只回 {id, version, alreadyLoaded}，不回正文",
              repeated.summary);

        // 压缩过之后正文可能已经被摘要掉：照旧回全文，且不再标 alreadyLoaded。
        controller.setCompacted(true);
        const AgentToolResult afterCompaction = controller.invoke(alphaCall);
        check(afterCompaction.status == AgentToolResult::Status::Ok &&
                  !afterCompaction.data.contains(QStringLiteral("alreadyLoaded")) &&
                  afterCompaction.data.value(QStringLiteral("text")).toString().contains(
                      QStringLiteral("Alpha body line one.")),
              "skill.load 去重：压缩过之后照旧回全文", afterCompaction.summary);

        // 没附上也没加载过的：第一次照旧回全文。
        const AgentToolResult beta = controller.invoke(skillCall(QStringLiteral("beta")));
        check(beta.data.value(QStringLiteral("text")).toString().contains(
                  QStringLiteral("Beta body line one.")) &&
                  !beta.data.contains(QStringLiteral("alreadyLoaded")),
              "skill.load 去重：没加载过的照旧回全文", beta.summary);

        // 压缩过之后自动附上的新 skill（正文就在本条用户消息里）：紧接着 skill.load 只回短句。
        AgentExecutionController postCompact;
        postCompact.setEngine(&composite);
        postCompact.setWorkflow(&workflow);
        postCompact.setSessionId(QStringLiteral("skill-post-compact"));
        postCompact.setRepairState(
            QStringLiteral("skill-post-compact"),
            AgentRepairState::fresh(QStringLiteral("skill-post-compact"), QString(),
                                    QStringLiteral("general")),
            {});
        postCompact.setCompacted(true);
        Agent::Message followUp;
        followUp.role = Agent::Role::User;
        const QStringList attachedBeta =
            postCompact.attachSkillsToUserMessage(&followUp, {QStringLiteral("beta")});
        check(attachedBeta == QStringList{QStringLiteral("beta")},
              "skill.load 去重：压缩后新附上 beta", attachedBeta.join(QLatin1Char(',')));
        const AgentToolResult betaRepeated = postCompact.invoke(skillCall(QStringLiteral("beta")));
        check(betaRepeated.status == AgentToolResult::Status::Ok &&
                  betaRepeated.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  !betaRepeated.data.contains(QStringLiteral("text")),
              "skill.load 去重：压缩后刚附上的 beta 只回短句，不重复正文", betaRepeated.summary);

        // 引擎这一层自己也要认：加载过一次再问，回摘要。
        skillEngine.setSkillLoadState({QStringLiteral("beta")}, false);
        const AgentToolResult betaAgain = skillEngine.invoke(skillCall(QStringLiteral("beta")));
        check(betaAgain.data.value(QStringLiteral("alreadyLoaded")).toBool() &&
                  !betaAgain.data.contains(QStringLiteral("text")) &&
                  betaAgain.summary.contains(QStringLiteral("已在本对话中附加或加载")),
              "skill.load 去重：引擎按加载记账回摘要", betaAgain.summary);
    }

    // ---------------------------------------------------------------- 自动附上
    {
        AgentRepairState::State state =
            AgentRepairState::fresh(QStringLiteral("attach"), QString(), QStringLiteral("general"));
        Agent::Message user;
        user.role = Agent::Role::User;
        user.modelContext = QStringLiteral("runtime context");
        const QStringList attached = AgentSkillLibrary::attachSkillsToUserMessage(
            &user, {QStringLiteral("alpha"), QStringLiteral("alpha"), QStringLiteral("beta")}, &state);
        check(attached == QStringList{QStringLiteral("alpha"), QStringLiteral("beta")},
              "附上（用户消息）：一次附上两个、重复 id 只算一次", attached.join(QLatin1Char(',')));
        check(user.modelContext.startsWith(QStringLiteral("runtime context")) &&
                  user.modelContext.contains(
                      QStringLiteral("Attached skill: alpha (v3)\nAlpha body line one.")) &&
                  user.modelContext.contains(
                      QStringLiteral("Attached skill: beta (v1)\nBeta body line one.")),
              "附上（用户消息）：正文并进 modelContext，标题带版本", user.modelContext.left(80));
        check(state.loadedSkills == QStringList{QStringLiteral("alpha"), QStringLiteral("beta")},
              "附上（用户消息）：记进 loadedSkills",
              state.loadedSkills.join(QLatin1Char(',')));

        const int sizeBefore = user.modelContext.size();
        const QStringList second = AgentSkillLibrary::attachSkillsToUserMessage(
            &user, {QStringLiteral("alpha")}, &state);
        check(second.isEmpty() && user.modelContext.size() == sizeBefore,
              "附上（用户消息）：已加载过的跳过");

        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        const QStringList alreadyLoaded = AgentSkillLibrary::attachSkillsToToolResult(
            &result, {QStringLiteral("alpha"), QStringLiteral("beta")}, &state);
        check(alreadyLoaded.isEmpty() && result.attachedSkills.isEmpty(),
              "附上（工具结果）：同一个 state 里已加载的不再附");

        AgentRepairState::State toolState =
            AgentRepairState::fresh(QStringLiteral("attach-tool"), QString(), QStringLiteral("general"));
        const QStringList toolAttached = AgentSkillLibrary::attachSkillsToToolResult(
            &result, {QStringLiteral("beta")}, &toolState);
        check(toolAttached == QStringList{QStringLiteral("beta")} &&
                  result.attachedSkills.contains(
                      QStringLiteral("Attached skill: beta (v1)\nBeta body line one.")) &&
                  toolState.loadedSkills == QStringList{QStringLiteral("beta")},
              "附上（工具结果）：正文进 attachedSkills 并记账", result.attachedSkills.left(60));
        const int toolSize = result.attachedSkills.size();
        AgentSkillLibrary::attachSkillsToToolResult(&result, {QStringLiteral("beta")}, &toolState);
        check(result.attachedSkills.size() == toolSize, "附上（工具结果）：重复调用不叠加");
        check(!result.data.contains(QStringLiteral("attachedSkills")),
              "附上（工具结果）：不写进 data，所以不算进截断上限");
    }

    // ---------------------------------------------------------------- 压缩状态块与落盘
    {
        AgentSessionStateBlock::Input input;
        input.loadedSkills = {QStringLiteral("alpha"), QStringLiteral("beta")};
        const QString block = AgentSessionStateBlock::render(input);
        check(block.contains(QStringLiteral(
                  "Loaded skills: alpha, beta (their text is carried into this hand-off; load "
                  "another one with skill.load)")),
              "状态块：带上已加载的 skill");
        AgentSessionStateBlock::Input empty;
        check(!AgentSessionStateBlock::render(empty).contains(QStringLiteral("Loaded skills:")),
              "状态块：没加载过就不出行");
    }
    {
        AgentRepairState::State state =
            AgentRepairState::fresh(QStringLiteral("persist"), QString(), QStringLiteral("general"));
        state.loadedSkills = {QStringLiteral("alpha"), QStringLiteral("beta")};
        const AgentRepairState::State loaded = AgentRepairState::State::fromJson(state.toJson());
        check(loaded.loadedSkills == state.loadedSkills, "状态落盘：loadedSkills 跟着会话走",
              loaded.loadedSkills.join(QLatin1Char(',')));
    }

    AgentSkillLibrary::resetResourceRoot();
    runOfficialSkillChecks();
}
