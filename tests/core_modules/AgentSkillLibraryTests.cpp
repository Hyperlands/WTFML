/**
 * @file AgentSkillLibraryTests.cpp
 * @brief #317 E1 skill 底座：文件头校验、索引、skill.load、加载记账与自动附上。
 *
 * 正式 skill 文件由 E2 写；这里的 skill 全部落在临时目录，用
 * `AgentSkillLibrary::setResourceRootForTest()` 指过去，不进 `assets/agent/agent.qrc`。
 */

#include "Support.hpp"

#include "agent/AgentCompositeToolEngine.hpp"
#include "agent/AgentExecutionController.hpp"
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
    // 超过 8 KB 预算。
    QByteArray hugeBody(9000, 'x');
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
              "skill：超过 8 KB 被拒", problem);
    }
    {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(QStringLiteral("missing"), &problem);
        check(!doc.ok() && !problem.isEmpty(), "skill：未注册的 id 明确报错", problem);
    }
    check(AgentSkillLibrary::maxSkillBytes() == 8 * 1024, "skill：单个 skill 上限是 8 KB");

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

        const AgentToolResult again = controller.invoke(call);
        check(again.data.value(QStringLiteral("reusedRepeat")).toBool(),
              "skill.load：压缩前同参重复读回去重", again.summary);

        // 压缩之后正文已经被摘要掉：同参再加载必须真的执行。
        controller.setCompacted(true);
        const AgentToolResult afterCompaction = controller.invoke(call);
        check(afterCompaction.status == AgentToolResult::Status::Ok &&
                  !afterCompaction.data.contains(QStringLiteral("reusedRepeat")) &&
                  afterCompaction.data.value(QStringLiteral("text")).toString().contains(
                      QStringLiteral("Alpha body line one.")),
              "skill.load：压缩之后可以再加载", afterCompaction.summary);
        check(controller.repairState().loadedSkills.size() == 1,
              "skill.load：loadedSkills 不重复记",
              QString::number(controller.repairState().loadedSkills.size()));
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
                  "Loaded skills: alpha, beta (details were compacted; reload with skill.load if "
                  "needed)")),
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
}
