/**
 * @file AgentSkillsTests.cpp
 * @brief 唯一的会话定义（#317 E3）：常驻 core + skill 索引、工具白名单与 skill 正文。
 */

#include "Support.hpp"

#include "agent/AgentKnowledgeRules.hpp"
#include "agent/AgentPromptLibrary.hpp"
#include "agent/AgentSettings.hpp"
#include "agent/AgentSkill.hpp"
#include "agent/AgentSkillLibrary.hpp"
#include "agent/AgentTool.hpp"

void runAgentSkillsTests() {
    const QList<AgentSkill> skills = AgentSkillRegistry::builtins();
    // #317 E3：去模式之后只剩 `general` 一个会话定义，id 不改，旧会话免迁移。
    check(skills.size() == 1, "技能：只剩一个内置会话定义", QString::number(skills.size()));

    const AgentSkill general = AgentSkillRegistry::find(QStringLiteral("general"));
    check(general.id == QStringLiteral("general"), "技能：general 可查");
    check(general.name == QStringLiteral("智能体"), "技能：名字是智能体");
    check(general.promptId == QStringLiteral("core"), "提示词：常驻段是 core.md");
    check(general.promptVersion == 14, "提示词：promptVersion 是 14",
          QString::number(general.promptVersion));
    check(general.promptProblem.isEmpty(), "提示词：常驻段可加载", general.promptProblem);
    check(general.promptHash.size() == 64, "提示词：有 SHA-256", general.promptHash);

    // 预算数字是产品约定（docs/features/AGENT.md §11.4）：改了要同步那里的表格与提示词正文。
    check(AgentPromptLibrary::maxCorePromptBytes() == 6 * 1024 &&
              AgentPromptLibrary::maxSkillPromptBytes() == 10 * 1024 &&
              AgentPromptLibrary::maxResidentPromptBytes() == 8 * 1024,
          "提示词：预算常量与文档一致（core 6 KB / skill 10 KB / 常驻 8 KB）");

    // 系统提示 = core.md + 空行 + 由 skill 注册表生成的索引。
    {
        QString coreProblem;
        const AgentPrompt core = AgentPromptLibrary::load(QStringLiteral("core"), &coreProblem);
        check(core.ok() && core.text.toUtf8().size() <= AgentPromptLibrary::maxCorePromptBytes(),
              "提示词：core.md 可加载且在预算内", coreProblem);
        check(general.systemPrompt.startsWith(core.text),
              "提示词：系统提示以 core.md 开头");
        const QString index = AgentSkillLibrary::indexText();
        check(!index.isEmpty() && general.systemPrompt.contains(index),
              "提示词：系统提示带 skill 索引");
        check(general.systemPrompt.toUtf8().size() <=
                  AgentPromptLibrary::maxResidentPromptBytes(),
              "提示词：常驻组合（core + 索引）不超过预算",
              QString::number(general.systemPrompt.toUtf8().size()));
        check(general.commonPromptLength == core.text.size(),
              "提示词：记录常驻段长度");
    }

    // 白名单：注册表里的全部内置工具（含 play.* 与 skill.load），加控制器两件与 MCP。
    check(general.allowedTools.contains(QStringLiteral("play.launch")) &&
              general.allowedTools.contains(QStringLiteral("play.install")) &&
              general.allowedTools.contains(QStringLiteral("skill.load")) &&
              general.allowedTools.contains(QStringLiteral("fs.read")) &&
              general.allowedTools.contains(QStringLiteral("workflow.requestBudget")) &&
              general.allowedTools.contains(QStringLiteral("workflow.reportBlocked")) &&
              general.allowedTools.contains(QStringLiteral("mcp__*")),
          "技能：白名单含 play.*、skill.load、控制器两件与 MCP",
          general.allowedTools.join(QLatin1Char(',')));
    check(general.allows(QStringLiteral("mcp__server__tool")) &&
              general.allows(QStringLiteral("play.launch")),
          "技能：通配白名单只放行对应前缀");
    check(!general.requiresPlan && !general.readOnly && general.maxSteps == 0,
          "技能：计划可选、可写、不限计划步数");
    check(!AgentSkillRegistry::contains(QStringLiteral("crash-rescue")) &&
              AgentSkillRegistry::find(QStringLiteral("play")).id.isEmpty(),
          "技能：crash-rescue / play 两个定义已删");

    // 按配置下发的例外（#317 E3、#204）：按当前设置算。
    {
        const bool diagnoseBefore = AgentSettings::diagnoseCommandsEnabled();
        const bool gameBefore = AgentSettings::gameAskEnabled();
        AgentSettings::setDiagnoseCommandsEnabled(false);
        AgentSettings::setGameAskEnabled(false);
        const AgentSkill plain = AgentSkillRegistry::find(QStringLiteral("general"));
        check(!plain.allowedTools.contains(QStringLiteral("command.diagnose")) &&
                  plain.allowedTools.contains(QStringLiteral("web.search")) &&
                  plain.allowedTools.contains(QStringLiteral("web.fetch")) &&
                  !plain.allowedTools.contains(QStringLiteral("game.context")) &&
                  !plain.allowedTools.contains(QStringLiteral("game.items")) &&
                  !plain.allowedTools.contains(QStringLiteral("game.recipes")),
              "技能：诊断命令与 game.* 在设置关着时不下发，web.* 默认就有");
        AgentSettings::setDiagnoseCommandsEnabled(true);
        AgentSettings::setGameAskEnabled(true);
        const AgentSkill full = AgentSkillRegistry::find(QStringLiteral("general"));
        check(full.allowedTools.contains(QStringLiteral("command.diagnose")) &&
                  full.allowedTools.contains(QStringLiteral("web.search")) &&
                  full.allowedTools.contains(QStringLiteral("web.fetch")) &&
                  full.allowedTools.contains(QStringLiteral("game.context")) &&
                  full.allowedTools.contains(QStringLiteral("game.items")) &&
                  full.allowedTools.contains(QStringLiteral("game.recipes")),
              "技能：设置打开后下发诊断命令与 game.*，web.* 不变");
        AgentSettings::setDiagnoseCommandsEnabled(diagnoseBefore);
        AgentSettings::setGameAskEnabled(gameBefore);
    }

    // 每个注册的 skill 都能加载；正文引用的工具都在白名单里。
    //
    // NOTE: 两项按配置下发的工具的**开关先打开**：这检查的是"skill 正文里写的工具名有没有
    // 拼错 / 有没有从白名单里掉出去"，关着的时候 `game.*` 和 `command.diagnose` 本来就不在
    // 白名单里，拿关着的那份白名单比会把「开关默认关」误报成「正文写错了」（步 148 之后
    // 游戏内提问默认关，这一条就是这么红起来的）。
    QStringList ids;
    QStringList broken;
    QStringList outside;
    {
        const bool diagnoseBefore = AgentSettings::diagnoseCommandsEnabled();
        const bool gameBefore = AgentSettings::gameAskEnabled();
        AgentSettings::setDiagnoseCommandsEnabled(true);
        AgentSettings::setGameAskEnabled(true);
        const AgentSkill full = AgentSkillRegistry::find(QStringLiteral("general"));
        ids = AgentSkillLibrary::registeredIds();
        check(!ids.isEmpty(), "skill：注册表非空", QString::number(ids.size()));
        for (const QString &id : ids) {
            QString problem;
            const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
            if (!doc.ok()) {
                broken.append(id + QStringLiteral(": ") + problem);
                continue;
            }
            for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
                if (!doc.text.contains(spec.name)) continue;
                if (!full.allows(spec.name)) outside.append(id + QStringLiteral("→") + spec.name);
            }
        }
        AgentSettings::setDiagnoseCommandsEnabled(diagnoseBefore);
        AgentSettings::setGameAskEnabled(gameBefore);
    }
    check(broken.isEmpty(), "skill：注册的 skill 都能加载", broken.join(QStringLiteral("; ")));
    check(outside.isEmpty(), "skill：正文引用的工具都在白名单里",
          outside.join(QStringLiteral("; ")));

    // 崩溃手册要写清用哪个诊断工具开局（原来的 crash-rescue 提示词断言挪到这里）。
    {
        QString problem;
        const AgentSkillDoc crash = AgentSkillLibrary::load(QStringLiteral("crash-rescue"), &problem);
        check(crash.ok() && crash.text.contains(QStringLiteral("diagnostics.crashSnapshot")) &&
                  crash.text.contains(QStringLiteral("repair.verify")) &&
                  crash.text.contains(QStringLiteral("repair-plan")),
              "skill：崩溃手册指向诊断、计划与验证", problem);
        check(crash.text.contains(QStringLiteral("Pre-flight")) &&
                  crash.text.contains(QStringLiteral("repair-plan")) &&
                  crash.text.contains(QStringLiteral("Same-version `loader.attach` is a no-op")) &&
                  crash.text.contains(QStringLiteral("requiredCapability")) &&
                  crash.text.contains(QStringLiteral("fabricResolution")) &&
                  crash.text.contains(QStringLiteral("workflow.reportBlocked")) &&
                  crash.text.contains(QStringLiteral("`task`")),
              "skill：崩溃手册写清 pre-flight、阻断阶梯、诊断口径与 reportBlocked 必填项", problem);
    }

    // 提示词正文（#317 E3）：以前对 general / crash-rescue / play 整份提示词的断言，改成对
    // 常驻 core.md 与各 skill 正文断言。正文一律用 `AgentSkillLibrary::load` 取。
    {
        QString coreProblem;
        const AgentPrompt core = AgentPromptLibrary::load(QStringLiteral("core"), &coreProblem);
        check(core.ok() &&
                  core.text.contains(QStringLiteral("Never ask for or repeat credentials")),
              "提示词：core 不索要、不复述凭据", coreProblem);
        check(core.text.contains(
                  QStringLiteral("Reply in the language of the player's most recent message")) &&
                  core.text.contains(QStringLiteral("interface language")),
              "提示词：core 要求按最新消息或界面语言回复");
        check(core.text.contains(QStringLiteral("Cite an evidence id")) &&
                  core.text.contains(QStringLiteral("cannot confirm")),
              "提示词：core 要求证据编号，拿不到就写 cannot confirm");
        check(core.text.contains(QStringLiteral("workflow.reportBlocked")) &&
                  core.text.contains(QStringLiteral("missing_capability")) &&
                  core.text.contains(QStringLiteral("missing_permission")) &&
                  core.text.contains(QStringLiteral("missing_information")) &&
                  core.text.contains(QStringLiteral("requiredCapability")),
              "提示词：core 写清 reportBlocked、三种阻塞原因与 requiredCapability");
        check(core.text.contains(QStringLiteral("profile.unknown")) &&
                  core.text.contains(QStringLiteral("state the conflict")) &&
                  core.text.contains(QStringLiteral("false positive")) &&
                  core.text.contains(QStringLiteral("Do not put unverified causality")) &&
                  core.text.contains(QStringLiteral("out-of-scope changes")),
              "提示词：core 写清冲突口径、未验证因果与越界改动");
        check(core.text.contains(QStringLiteral("In-game context")) &&
                  core.text.contains(QStringLiteral("write no URLs")),
              "提示词：core 写明带 In-game context 的消息不写网址（照 in-game 手册）");
    }
    {
        QString problem;
        const AgentSkillDoc plan = AgentSkillLibrary::load(QStringLiteral("repair-plan"), &problem);
        check(plan.ok() && plan.text.contains(QStringLiteral("$from")) &&
                  plan.text.contains(QStringLiteral("step:0.result.data.workspaceId")) &&
                  plan.text.contains(QStringLiteral("errorCode")),
              "skill：repair-plan 写清 $from 引用与 errorCode", problem);
        check(plan.text.contains(QStringLiteral("Pre-flight")) &&
                  plan.text.contains(QStringLiteral("instance.classpath")) &&
                  plan.text.contains(QStringLiteral("loader.verify")) &&
                  plan.text.contains(QStringLiteral("instance.integrity")) &&
                  plan.text.contains(QStringLiteral("Same-version `loader.attach` is a no-op")) &&
                  plan.text.contains(QStringLiteral("`$from` placeholder is rejected")) &&
                  plan.text.contains(QStringLiteral("Out-of-range `$from` errors")),
              "skill：repair-plan 写清 pre-flight、同版本 attach 空操作与计划协议错误", problem);
        check(plan.text.contains(QStringLiteral("workflow.amendPlan")) &&
                  plan.text.contains(QStringLiteral("Do not resubmit the whole plan")),
              "skill：repair-plan 要求失败后改计划，不重交整份");
    }
    {
        QString problem;
        const AgentSkillDoc crash = AgentSkillLibrary::load(QStringLiteral("crash-rescue"), &problem);
        check(crash.ok() && crash.text.contains(QStringLiteral("fixed_verified")) &&
                  crash.text.contains(QStringLiteral("fixed_unverified")) &&
                  crash.text.contains(QStringLiteral("mitigated")) &&
                  crash.text.contains(QStringLiteral("not_fixed")) &&
                  crash.text.contains(QStringLiteral("needs_user")),
              "skill：崩溃手册写清五个报告状态", problem);
        check(crash.text.contains(QStringLiteral("rollback")) &&
                  crash.text.contains(QStringLiteral("rolled back")),
              "skill：崩溃手册要求失败回滚（not_fixed 是回滚过的）");
    }
    {
        QString problem;
        const AgentSkillDoc play = AgentSkillLibrary::load(QStringLiteral("play"), &problem);
        check(play.ok() && play.text.contains(QStringLiteral("`play.install` exactly once")),
              "skill：启动游戏要求 play.install 恰好一次", problem);
        check(play.text.contains(QStringLiteral("`queued`")) &&
                  play.text.contains(
                      QStringLiteral("do not call `play.launch` for an instance you just installed")),
              "skill：排队成功后不再 play.launch，这一轮到此为止");
    }

    // 提示词里不许背崩溃类型表：知识库里的签名串一个都不能出现。
    const AgentKnowledge::CrashRuleSet rules = AgentKnowledge::loadCrashRules();
    check(rules.ok(), "提示词：知识库规则可用", rules.resourceProblem);
    QStringList leaked;
    for (const QString &id : ids) {
        QString problem;
        const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
        for (const AgentKnowledge::CrashRule &rule : rules.rules) {
            for (const QString &needle : rule.match) {
                if (needle.size() >= 8 && doc.text.contains(needle)) {
                    leaked.append(id + QStringLiteral("→") + needle);
                }
            }
        }
    }
    check(leaked.isEmpty(), "提示词：没有崩溃签名清单", leaked.join(QStringLiteral("; ")));

    // 压缩提示词独立，不属于任何 skill。
    {
        QString compactionProblem;
        const AgentPrompt compaction =
            AgentPromptLibrary::load(QStringLiteral("compaction"), &compactionProblem);
        check(compaction.ok() && compactionProblem.isEmpty(),
              "提示词：压缩请求的提示词可加载", compactionProblem);
        check(compaction.text.toUtf8().size() <= AgentPromptLibrary::maxSkillPromptBytes(),
              "提示词：压缩提示词在预算内",
              QString::number(compaction.text.toUtf8().size()));
    }

    // 缺失资源与非法 id。
    QString missingProblem;
    const AgentPrompt missing = AgentPromptLibrary::load(QStringLiteral("missing"), &missingProblem);
    check(missing.text.isEmpty() && !missingProblem.isEmpty(),
          "提示词：缺失资源明确报错", missingProblem);
    check(AgentPromptLibrary::resourcePath(QStringLiteral("../core")).isEmpty(),
          "提示词：非法 id 不拼资源路径");
    check(AgentPromptLibrary::validId(QStringLiteral("crash_rescue")) &&
              !AgentPromptLibrary::validId(QStringLiteral("crash/rescue")),
          "提示词：id 只接受安全字符");
    check(AgentPromptLibrary::maxPromptBytes() > 0, "提示词：有大小上限");

    check(AgentSkillRegistry::contains(QStringLiteral("general")), "技能：注册表 contains");
    check(!AgentSkillRegistry::contains(QStringLiteral("diagnose")),
          "技能：未注册的 id 仍然被拒");
    check(AgentSkillRegistry::find(QStringLiteral("missing")).id.isEmpty(),
          "技能：未知 id 返回空结构");
}
