/**
 * @file AgentCompactionTests.cpp
 * @brief 摘要压缩：压缩请求的内容、覆盖点、压缩后的请求投影与不变式。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentContextCompactor.hpp"
#include "agent/AgentSessionStateBlock.hpp"
#include "agent/AgentSkillLibrary.hpp"
#include "agent/AgentTool.hpp"

#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

namespace {

Agent::Message msg(const QString &id, Agent::Role role, const QString &text) {
    Agent::Message message;
    message.id = id;
    message.role = role;
    message.content = text;
    message.status = Agent::MessageStatus::Complete;
    return message;
}

Agent::Message call(const QString &id, const QString &callId, const QString &name) {
    Agent::Message message;
    message.id = id;
    message.role = Agent::Role::Assistant;
    message.status = Agent::MessageStatus::Complete;
    message.toolCalls.append(Agent::ToolCall{callId, name, QJsonObject{{QStringLiteral("path"), id}}});
    return message;
}

Agent::Message result(const QString &id, const QString &callId, const QString &name,
                      const QString &text) {
    Agent::Message message = msg(id, Agent::Role::Tool, text);
    message.toolCallId = callId;
    message.toolName = name;
    return message;
}

bool hasAdjacentUsers(const QList<Agent::Message> &messages) {
    for (qsizetype i = 1; i < messages.size(); ++i) {
        if (messages.at(i - 1).role == Agent::Role::User &&
            messages.at(i).role == Agent::Role::User) {
            return true;
        }
    }
    return false;
}

bool hasUnpairedToolResults(const QList<Agent::Message> &messages) {
    QSet<QString> declared;
    QSet<QString> answered;
    for (const Agent::Message &message : messages) {
        if (message.role == Agent::Role::Assistant) {
            for (const Agent::ToolCall &toolCall : message.toolCalls) declared.insert(toolCall.id);
        } else if (message.role == Agent::Role::Tool) {
            if (!declared.contains(message.toolCallId)) return true;
            answered.insert(message.toolCallId);
        }
    }
    for (const QString &id : declared) {
        if (!answered.contains(id)) return true;
    }
    return false;
}

/// 投影出去的所有消息里，每个 skill id 带了几份正文块。
QHash<QString, int> skillBlockCounts(const QList<Agent::Message> &messages) {
    QHash<QString, int> counts;
    for (const Agent::Message &message : messages) {
        QString text = message.modelContext;
        if (message.role == Agent::Role::Tool) {
            text = QJsonDocument::fromJson(message.content.toUtf8())
                       .object()
                       .value(QStringLiteral("attachedSkills"))
                       .toString();
        }
        for (const auto &block : AgentSkillLibrary::attachedBlocksIn(text)) counts[block.first] += 1;
    }
    return counts;
}

/// 工具结果的正文写法同 `AgentLoop::handleToolOutcome`：`{ok, summary, data}`，附上的 skill
/// 在截断之后另拼 `attachedSkills`。
Agent::Message toolMessage(const QString &id, const QString &callId, const QString &name,
                           const QJsonObject &data, const QString &attachedSkills = QString()) {
    QJsonObject body{{QStringLiteral("ok"), true},
                     {QStringLiteral("summary"), QStringLiteral("结果")},
                     {QStringLiteral("data"), data}};
    if (!attachedSkills.isEmpty()) body.insert(QStringLiteral("attachedSkills"), attachedSkills);
    return result(id, callId, name, QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact)));
}

/// #317 E7b 退步：一轮中途压缩把附在首条用户消息 `modelContext` 上的 crash-rescue /
/// repair-plan 丢了，模型压缩后照记忆乱做。用正式 skill 文件验证压缩投影把它们捡回来。
void runCompactionKeepsSkillsTests() {
    // 捡回的 skill 正文受预算约束（#502-6）：给一份装得下两份 9 KB 手册的输入预算，
    // 这几段验证的是「原样捡回、按 id 去重、两次压缩之间不变」，不是预算边界。
    constexpr int kSkillCarryBudget = 20000;
    Agent::Message forwarded = msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("游戏崩了"));
    forwarded.modelContext = QStringLiteral("Interface language: zh-CN");
    const QStringList attached = AgentSkillLibrary::attachSkillsToUserMessage(
        &forwarded, {QStringLiteral("crash-rescue"), QStringLiteral("repair-plan")});
    check(attached == QStringList({QStringLiteral("crash-rescue"), QStringLiteral("repair-plan")}),
          "压缩保留 skill：夹具先附上两份手册", attached.join(QLatin1Char(',')));

    const QList<Agent::Message> history{
        forwarded,
        call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("diagnostics.crashSnapshot")),
        toolMessage(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("diagnostics.crashSnapshot"),
                    QJsonObject{{QStringLiteral("phase"), QStringLiteral("startup")}}),
        call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("logs.tail")),
        toolMessage(QStringLiteral("t2"), QStringLiteral("c2"), QStringLiteral("logs.tail"),
                    QJsonObject{{QStringLiteral("content"), QStringLiteral("日志")}}),
    };

    // 一轮中途压缩：覆盖到 t1，窗口从 a2（assistant）开始，摘要前补一条用户消息。
    AgentContextCompactor::State state;
    state.summary = QStringLiteral("交接摘要");
    state.coveredThroughId = QStringLiteral("t1");
    const auto midTurn = AgentContextCompactor::project(history, state, kSkillCarryBudget);
    check(midTurn.problem.isEmpty() && !midTurn.messages.isEmpty() &&
              midTurn.messages.constFirst().role == Agent::Role::User,
          "压缩保留 skill：中途压缩投影成功", midTurn.problem);
    const QHash<QString, int> counts = skillBlockCounts(midTurn.messages);
    check(counts.value(QStringLiteral("crash-rescue")) == 1 &&
              counts.value(QStringLiteral("repair-plan")) == 1,
          "压缩保留 skill：中途压缩后下一发仍带 crash-rescue 与 repair-plan 正文，各一份",
          QStringLiteral("crash-rescue=%1 repair-plan=%2")
              .arg(counts.value(QStringLiteral("crash-rescue")))
              .arg(counts.value(QStringLiteral("repair-plan"))));
    check(midTurn.messages.constFirst().modelContext.contains(QStringLiteral("Interface language: zh-CN")) &&
              midTurn.messages.constFirst().modelContext.contains(QStringLiteral("diagnostics.crashSnapshot")),
          "压缩保留 skill：补出来的用户消息继承本轮首条用户消息的 modelContext");

    // 两次压缩之间：后面又追加了消息（含新附上 skill 的工具结果），第一条（含捡回的正文）
    // 仍只看覆盖点之前的历史，逐字不变，前缀缓存放得住。
    AgentToolResult lateAttached;
    AgentSkillLibrary::attachSkillsToToolResult(&lateAttached, {QStringLiteral("mod-maintenance")});
    QList<Agent::Message> longer = history;
    longer.append(call(QStringLiteral("a3c"), QStringLiteral("c3"), QStringLiteral("mods.list")));
    longer.append(toolMessage(QStringLiteral("t3"), QStringLiteral("c3"), QStringLiteral("mods.list"),
                              QJsonObject{}, lateAttached.attachedSkills));
    longer.append(msg(QStringLiteral("a3"), Agent::Role::Assistant, QStringLiteral("已回滚")));
    longer.append(msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("继续")));
    const auto later = AgentContextCompactor::project(longer, state, kSkillCarryBudget);
    check(later.problem.isEmpty() &&
              later.messages.constFirst().content == midTurn.messages.constFirst().content &&
              later.messages.constFirst().modelContext == midTurn.messages.constFirst().modelContext,
          "压缩保留 skill：两次压缩之间第一条消息逐字不变（覆盖点之后的新附 skill 不改前缀）");

    // 连续两次压缩（同一轮中途再压一次，覆盖点后移到 t3）：窗口仍从 assistant 开始，
    // 第二次压缩后刚被覆盖的 mod-maintenance 被捡回，且 crash-rescue / repair-plan 不重复。
    AgentContextCompactor::State secondMid;
    secondMid.summary = QStringLiteral("第二份中途摘要");
    secondMid.coveredThroughId = QStringLiteral("t3");
    const auto againMid = AgentContextCompactor::project(longer, secondMid, kSkillCarryBudget);
    const QHash<QString, int> againMidCounts = skillBlockCounts(againMid.messages);
    check(againMid.problem.isEmpty() &&
              againMidCounts.value(QStringLiteral("crash-rescue")) == 1 &&
              againMidCounts.value(QStringLiteral("repair-plan")) == 1 &&
              againMidCounts.value(QStringLiteral("mod-maintenance")) == 1,
          "压缩保留 skill：连续两次中途压缩后历史里新附的 skill 也被捡回，且三份都不重复",
          againMid.problem);
    QList<Agent::Message> evenLonger = longer;
    evenLonger.append(msg(QStringLiteral("a4"), Agent::Role::Assistant, QStringLiteral("后续回复")));
    const auto afterSecondMid = AgentContextCompactor::project(evenLonger, secondMid, kSkillCarryBudget);
    check(afterSecondMid.problem.isEmpty() &&
              afterSecondMid.messages.constFirst().content == againMid.messages.constFirst().content &&
              afterSecondMid.messages.constFirst().modelContext ==
                  againMid.messages.constFirst().modelContext,
          "压缩保留 skill：第二次压缩后继续追加消息，第一条消息仍逐字不变");

    // 第二次压缩（覆盖点后移到 a3，一轮开头）：窗口第一条是当前用户消息 u2，上一轮附上的正文
    // 挂到它上面；仍各一份，且 crash-rescue / repair-plan 块与第一次压缩时一致。
    AgentContextCompactor::State second;
    second.summary = QStringLiteral("第二份交接摘要");
    second.coveredThroughId = QStringLiteral("a3");
    const auto again = AgentContextCompactor::project(longer, second, kSkillCarryBudget);
    const QHash<QString, int> againCounts = skillBlockCounts(again.messages);
    const auto firstBlocks = AgentSkillLibrary::attachedBlocksIn(midTurn.messages.constFirst().modelContext);
    const auto secondBlocks = AgentSkillLibrary::attachedBlocksIn(again.messages.constFirst().modelContext);
    check(again.problem.isEmpty() && again.messages.constFirst().id == QStringLiteral("u2") &&
              againCounts.value(QStringLiteral("crash-rescue")) == 1 &&
              againCounts.value(QStringLiteral("repair-plan")) == 1 &&
              againCounts.value(QStringLiteral("mod-maintenance")) == 1 &&
              secondBlocks.size() == 3 && secondBlocks.at(0) == firstBlocks.at(0) &&
              secondBlocks.at(1) == firstBlocks.at(1),
          "压缩保留 skill：一轮开头压缩把历史 skill 挂到当前用户消息上，各一份且前两块与首次一致",
          again.problem);

    // 工具结果里附上的（回合内首次发现崩溃）与 skill.load 回的全文也能捡回来。
    AgentToolResult crashResult;
    AgentSkillLibrary::attachSkillsToToolResult(&crashResult, {QStringLiteral("crash-rescue")});
    QString loadProblem;
    const AgentSkillDoc play = AgentSkillLibrary::load(QStringLiteral("play"), &loadProblem);
    check(play.ok() && !crashResult.attachedSkills.isEmpty(), "压缩保留 skill：夹具 skill 可用", loadProblem);
    const QList<Agent::Message> viaTools{
        msg(QStringLiteral("v1"), Agent::Role::User, QStringLiteral("帮我看看")),
        call(QStringLiteral("b1"), QStringLiteral("d1"), QStringLiteral("diagnostics.crashSnapshot")),
        toolMessage(QStringLiteral("w1"), QStringLiteral("d1"), QStringLiteral("diagnostics.crashSnapshot"),
                    QJsonObject{{QStringLiteral("phase"), QStringLiteral("startup")}},
                    crashResult.attachedSkills),
        call(QStringLiteral("b2"), QStringLiteral("d2"), QStringLiteral("skill_load")),
        toolMessage(QStringLiteral("w2"), QStringLiteral("d2"), QStringLiteral("skill_load"),
                    QJsonObject{{QStringLiteral("id"), play.id},
                                {QStringLiteral("version"), play.version},
                                {QStringLiteral("text"), play.text}}),
        call(QStringLiteral("b3"), QStringLiteral("d3"), QStringLiteral("logs.tail")),
        toolMessage(QStringLiteral("w3"), QStringLiteral("d3"), QStringLiteral("logs.tail"), QJsonObject{}),
    };
    AgentContextCompactor::State toolState;
    toolState.summary = QStringLiteral("交接摘要");
    toolState.coveredThroughId = QStringLiteral("w2");
    const auto fromTools = AgentContextCompactor::project(viaTools, toolState, kSkillCarryBudget);
    const QHash<QString, int> toolCounts = skillBlockCounts(fromTools.messages);
    check(fromTools.problem.isEmpty() && toolCounts.value(QStringLiteral("crash-rescue")) == 1 &&
              toolCounts.value(QStringLiteral("play")) == 1 &&
              fromTools.messages.constFirst().modelContext.contains(play.text.left(80)),
          "压缩保留 skill：工具结果附上的与 skill.load 回的全文也捡回来", fromTools.problem);
    check(AgentContextCompactor::skillIdsInContext(viaTools) ==
              QStringList({QStringLiteral("crash-rescue"), QStringLiteral("play")}),
          "压缩保留 skill：skillIdsInContext 列出带正文的 id",
          AgentContextCompactor::skillIdsInContext(viaTools).join(QLatin1Char(',')));
}

}  // namespace

void runAgentCompactionTests() {
    check(AgentContextCompactor::triggerPercent() == 85,
          "压缩：发送前在输入预算的 85% 触发");
    check(AgentContextCompactor::recentUserPercent() == 10,
          "压缩：摘要加最近原话不超过输入预算的 10%");

    {
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("m7");
        state.compactCount = 2;
        state.summarizedAt = QStringLiteral("2026-12-01T00:00:00Z");
        state.stateBlock = QStringLiteral("Machine state:\n- locked instance: 整合包 (inst-1)");
        const auto parsed = AgentContextCompactor::State::fromJson(state.toJson());
        check(parsed.summary == state.summary && parsed.coveredThroughId == state.coveredThroughId &&
                  parsed.compactCount == 2 && parsed.summarizedAt == state.summarizedAt &&
                  parsed.stateBlock == state.stateBlock,
              "压缩：摘要状态进会话 JSON 后可原样读回（含程序状态块）");
        check(!AgentContextCompactor::State::fromJson({}).valid(),
              "压缩：空状态表示没压缩过");
        AgentContextCompactor::State orphan;
        orphan.summary = QStringLiteral("只有摘要没有覆盖点");
        check(!orphan.valid(), "压缩：没有覆盖点的摘要按没压缩过处理");
    }

    check(AgentContextCompactor::summaryFromReply(
              QStringLiteral("```\n交接摘要\n```")) == QStringLiteral("交接摘要"),
          "压缩：去掉模型包的代码块围栏");
    check(AgentContextCompactor::summaryFromReply(QStringLiteral("   ")).isEmpty(),
          "压缩：空回复不算摘要");

    // 压缩边界：当前轮用户消息；本轮已有完整工具组时取最近一组。
    const QList<Agent::Message> turnStart{
        msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("第一问")),
        msg(QStringLiteral("a0"), Agent::Role::Assistant, QStringLiteral("第一答")),
        msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("第二问")),
    };
    check(AgentContextCompactor::compactionStart(turnStart) == 2,
          "压缩：在新一轮开口前压缩时，保留当前用户消息");
    const QList<Agent::Message> midTurn{
        msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("修一下")),
        call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("fs.list")),
        result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("fs.list"),
               QStringLiteral("第一组结果")),
        call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("logs.tail")),
        result(QStringLiteral("t2"), QStringLiteral("c2"), QStringLiteral("logs.tail"),
               QStringLiteral("第二组结果")),
    };
    check(AgentContextCompactor::compactionStart(midTurn) == 3,
          "压缩：一轮之中压缩时，保留最近一组完整工具调用");
    check(AgentContextCompactor::compactionStart({msg(QStringLiteral("u"), Agent::Role::User,
                                                      QStringLiteral("单独一问"))}) == 0,
          "压缩：只有当前一条消息时没有可压缩的历史");

    {
        // 压缩请求的内容：上一份摘要 + 边界之前的记录，不含边界之后的消息。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("上一份摘要");
        state.coveredThroughId = QStringLiteral("a0");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("很早的问题")),
            msg(QStringLiteral("a0"), Agent::Role::Assistant, QStringLiteral("很早的回答")),
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("要压缩的追问")),
            msg(QStringLiteral("a1"), Agent::Role::Assistant, QStringLiteral("要压缩的回答")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("当前这一轮")),
        };
        QString problem;
        const QList<Agent::Message> ask = AgentContextCompactor::requestMessages(
            history, state, 4, 4000, &problem);
        check(problem.isEmpty() && ask.size() == 1 && ask.constFirst().role == Agent::Role::User,
              "压缩：压缩请求是一条用户消息", problem);
        const QString record = ask.value(0).content;
        check(record.contains(QStringLiteral("上一份摘要")) &&
                  record.contains(QStringLiteral("要压缩的追问")) &&
                  record.contains(QStringLiteral("要压缩的回答")) &&
                  !record.contains(QStringLiteral("当前这一轮")) &&
                  !record.contains(QStringLiteral("很早的问题")),
              "压缩：只带覆盖点之后、保留边界之前的对话，叠加上一份摘要");

        QString smallProblem;
        const auto tooBig = AgentContextCompactor::requestMessages(
            history, state, 4, 10, &smallProblem);
        check(tooBig.isEmpty() && !smallProblem.isEmpty(),
              "压缩：记录放不进预算时明确失败，不截掉整段历史", smallProblem);

        QString emptyProblem;
        const auto nothing = AgentContextCompactor::requestMessages(
            history, {}, 0, 4000, &emptyProblem);
        check(nothing.isEmpty() && !emptyProblem.isEmpty(),
              "压缩：边界之前没有消息时不发空请求", emptyProblem);
    }

    {
        // 一轮开头压缩：覆盖到上一轮最后一条；当前用户消息带摘要前缀，原样保留。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("用户在修 1.20.1 Forge 的 mixin 崩溃。");
        state.coveredThroughId = QStringLiteral("a0");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("上一轮的问题")),
            msg(QStringLiteral("a0"), Agent::Role::Assistant, QStringLiteral("上一轮的回答")),
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("接着修")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 4000);
        check(projection.problem.isEmpty() && projection.messages.size() == 1,
              "压缩：投影只保留当前用户消息", projection.problem);
        const Agent::Message &head = projection.messages.constFirst();
        check(head.id == QStringLiteral("u1") && head.role == Agent::Role::User &&
                  head.content.contains(QStringLiteral("用户在修 1.20.1 Forge 的 mixin 崩溃。")) &&
                  head.content.endsWith(QStringLiteral("接着修")),
              "压缩：摘要拼在当前用户消息前面，原话保留在后");
        check(!hasAdjacentUsers(projection.messages) && !hasUnpairedToolResults(projection.messages),
              "压缩：投影不出现连续 user，也没有孤立工具结果");
    }

    {
        // 两次工具调用之间压缩：覆盖到第一组之后，窗口从第二组开始，摘要前补一条用户消息。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("t1");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("修一下 mixin 冲突")),
            call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("fs.list")),
            result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("fs.list"),
                   QStringLiteral("第一组结果")),
            call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("logs.tail")),
            result(QStringLiteral("t2"), QStringLiteral("c2"), QStringLiteral("logs.tail"),
                   QStringLiteral("第二组结果")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 4000);
        check(projection.problem.isEmpty() && projection.messages.size() == 3,
              "压缩：投影 = 摘要 + 最近一组工具调用", projection.problem);
        const QList<Agent::Message> &messages = projection.messages;
        check(messages.at(0).role == Agent::Role::User &&
                  messages.at(0).content.contains(QStringLiteral("交接摘要")) &&
                  messages.at(0).content.contains(QStringLiteral("修一下 mixin 冲突")),
              "压缩：窗口从工具组开始时，摘要补在当前轮用户消息上");
        check(messages.at(1).id == QStringLiteral("a2") && messages.at(2).id == QStringLiteral("t2"),
              "压缩：只保留最近一组已完成的工具调用");
        check(!hasAdjacentUsers(messages) && !hasUnpairedToolResults(messages),
              "压缩：两次工具调用之间压缩后仍然成对");
        const auto again = AgentContextCompactor::project(history, state, 4000);
        check(again.messages.size() == messages.size() &&
                  again.messages.constFirst().content == messages.constFirst().content,
              "压缩：同一份摘要与边界下，请求开头保持不变");
    }

    {
        // 压缩后又聊了一轮：中途压缩固定的覆盖点前用户消息不随后续轮次变，相邻两轮请求前两条消息逐字相同。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("t1");
        const QList<Agent::Message> midTurnBeforeNext{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("最早的问题")),
            msg(QStringLiteral("a0"), Agent::Role::Assistant, QStringLiteral("最早的回答")),
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("第一问")),
            call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("fs.list")),
            result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("fs.list"),
                   QStringLiteral("第一组结果")),
            call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("logs.tail")),
            result(QStringLiteral("t2"), QStringLiteral("c2"), QStringLiteral("logs.tail"),
                   QStringLiteral("第二组结果")),
        };
        const auto firstProjection = AgentContextCompactor::project(midTurnBeforeNext, state, 4000);
        QList<Agent::Message> afterNextTurn = midTurnBeforeNext;
        afterNextTurn.append(msg(QStringLiteral("a3"), Agent::Role::Assistant, QStringLiteral("已完成排查")));
        afterNextTurn.append(msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("第二问")));
        const auto secondProjection = AgentContextCompactor::project(afterNextTurn, state, 4000);
        check(firstProjection.problem.isEmpty() && secondProjection.problem.isEmpty() &&
                  firstProjection.messages.size() == 3 && secondProjection.messages.size() == 5,
              "压缩：中途压缩后再进行一轮，窗口保留旧工具组与新轮次消息",
              secondProjection.problem);
        check(firstProjection.messages.at(0).role == Agent::Role::User &&
                  firstProjection.messages.at(0).content == secondProjection.messages.at(0).content &&
                  firstProjection.messages.at(1).id == secondProjection.messages.at(1).id &&
                  firstProjection.messages.at(1).content == secondProjection.messages.at(1).content &&
                  firstProjection.messages.at(1).toolCalls.size() ==
                      secondProjection.messages.at(1).toolCalls.size(),
              "压缩：中途压缩后再进行一轮，两次请求的前两条消息逐字相同");
        const QList<Agent::Message> &messages = secondProjection.messages;
        check(messages.at(0).content.contains(QStringLiteral("交接摘要")) &&
                  messages.at(0).content.contains(QStringLiteral("第一问")) &&
                  !messages.at(0).content.contains(QStringLiteral("第二问")),
              "压缩：首条消息固定带覆盖点前最后一条用户原话，不混入后续轮次",
              messages.value(0).content.left(120));
        int asked = 0;
        for (const Agent::Message &message : messages) {
            asked += message.content.count(QStringLiteral("第二问"));
        }
        check(asked == 1 && messages.constLast().content == QStringLiteral("第二问"),
              "压缩：当前这轮的原话不重复，按时间顺序留在末尾");
        check(!hasAdjacentUsers(messages) && !hasUnpairedToolResults(messages),
              "压缩：后续轮次的投影同样成对");
    }

    {
        // 不配对收尾：没有结果的 tool_calls 去掉调用但保留正文；没有声明的结果丢掉。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("摘要");
        state.coveredThroughId = QStringLiteral("u1");
        Agent::Message orphanCall =
            call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("fs.read"));
        orphanCall.content = QStringLiteral("顺手看一眼配置");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("问题")),
            orphanCall,
            result(QStringLiteral("t9"), QStringLiteral("c9"), QStringLiteral("fs.read"),
                   QStringLiteral("没有对应调用的结果")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 4000);
        check(projection.problem.isEmpty() && projection.messages.size() == 2,
              "压缩：孤立结果被丢掉，保留正文", projection.problem);
        check(projection.messages.at(1).toolCalls.isEmpty() &&
                  projection.messages.at(1).content == QStringLiteral("顺手看一眼配置"),
              "压缩：没有结果的调用只保留正文，不留未完成的 tool_calls");
    }

    {
        // 10% 上限：摘要压到预算内，最近原话按从旧到新排列，且使用固定英文前缀。
        AgentContextCompactor::State state;
        state.summary = QString(40, QChar(u'文'));
        state.coveredThroughId = QStringLiteral("a2");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User,
                QStringLiteral("较早原话：") + QString(110, QChar(u'文'))),
            msg(QStringLiteral("u1"), Agent::Role::User,
                QStringLiteral("较新原话：") + QString(110, QChar(u'文'))),
            msg(QStringLiteral("a2"), Agent::Role::Assistant, QStringLiteral("答")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("当前问题")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 4000);
        check(projection.problem.isEmpty(), projection.problem);
        const QString head = projection.messages.constFirst().content;
        QString headPrefix = head;
        if (headPrefix.endsWith(QStringLiteral("当前问题"))) {
            headPrefix.chop(QStringLiteral("当前问题").size());
        }
        const int prefixTokens = AgentContextBuilder::estimateTokens(headPrefix.trimmed());
        check(prefixTokens <= 400, "压缩：摘要加最近原话不超过输入预算的 10%",
              QString::number(prefixTokens));
        const qsizetype olderPos = head.indexOf(QStringLiteral("较早原话："));
        const qsizetype newerPos = head.indexOf(QStringLiteral("较新原话："));
        check(head.contains(QStringLiteral("当前问题")) &&
                  head.contains(QStringLiteral(
                      "Summary of the earlier conversation (original messages were compacted):")) &&
                  head.contains(QStringLiteral("Recent user messages (oldest first):")) &&
                  olderPos >= 0 && newerPos > olderPos,
              "压缩：10% 预算内用固定英文前缀带最近原话，且按从旧到新排列");

        // 预算极小时摘要本身也要压住，不能把 10% 挤爆。
        AgentContextCompactor::State huge = state;
        huge.summary = QString(4000, QChar(u'文'));
        const auto clamped = AgentContextCompactor::project(history, huge, 1000);
        QString clampedHead = clamped.messages.constFirst().content;
        if (clampedHead.endsWith(QStringLiteral("当前问题"))) {
            clampedHead.chop(QStringLiteral("当前问题").size());
        }
        const int clampedTokens = AgentContextBuilder::estimateTokens(clampedHead.trimmed());
        check(clamped.problem.isEmpty() && clampedTokens <= 100,
              "压缩：摘要超过前缀预算时截断到 10% 以内",
              QString::number(clampedTokens));

        const auto withoutSummary = [&] {
            AgentContextCompactor::State noSummary;
            return AgentContextCompactor::project(history, noSummary, 1000);
        }();
        check(!withoutSummary.problem.isEmpty() && withoutSummary.messages.isEmpty(),
              "压缩：没有摘要时不投影");
        AgentContextCompactor::State stale = state;
        stale.coveredThroughId = QStringLiteral("missing");
        check(!AgentContextCompactor::coverageFound(history, stale),
              "压缩：覆盖点不在历史里时报告对不上");
        const auto noCoverage = AgentContextCompactor::project(history, stale, 1000);
        check(!noCoverage.problem.isEmpty(),
              "压缩：覆盖点对不上时停止本轮，不发断开的请求");
    }

    {
        // 状态块（#300）：程序生成的那一段拼在摘要前面，不进模型摘要、不被截断。
        AgentContextCompactor::State state;
        state.summary = QString(4000, QChar(u'文'));
        state.coveredThroughId = QStringLiteral("u0");
        state.stateBlock = QStringLiteral(
            "Machine state (written by the program at compaction time; authoritative; never "
            "restate, summarize or contradict it):\n- locked instance: 整合包 (inst-1)\n"
            "- open repair transaction: tx-1 (workspace ws-1)");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("较早原话")),
            msg(QStringLiteral("a2"), Agent::Role::Assistant, QStringLiteral("答")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("当前问题")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 1000);
        const QString head = projection.messages.constFirst().content;
        check(projection.problem.isEmpty() && head.startsWith(state.stateBlock),
              "★ 压缩：状态块原样拼在摘要前面，摘要被压也不动它", projection.problem);
        check(projection.messages.size() == 3 &&
                  projection.messages.constLast().id == QStringLiteral("u2") &&
                  projection.messages.constLast().content == QStringLiteral("当前问题") &&
                  head.indexOf(state.stateBlock) < head.indexOf(QStringLiteral("Summary of the")),
              "★ 压缩：状态块在摘要前缀之前，当前这轮原话照旧原样在最后");

        // 压缩请求里也带同一份：模型不用自己重推机器状态。
        QString problem;
        const QList<Agent::Message> ask = AgentContextCompactor::requestMessages(
            history, state, 2, 8000, &problem, state.stateBlock);
        check(problem.isEmpty() && ask.size() == 1 &&
                  ask.constFirst().content.startsWith(state.stateBlock),
              "★ 压缩：压缩请求最前面带状态块", problem);
    }

    {
        // 压缩请求里的工具名一律点号形式：模型照抄下划线写法在下一轮不是合法工具名。
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("查一下版本")),
            call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("mods_listVersions")),
            result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("mods_listVersions"),
                   QStringLiteral("版本列表")),
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("当前这一轮")),
        };
        QString problem;
        const QList<Agent::Message> ask =
            AgentContextCompactor::requestMessages(history, {}, 3, 8000, &problem);
        const QString record = ask.constFirst().content;
        check(record.contains(QStringLiteral("mods.listVersions")) &&
                  !record.contains(QStringLiteral("mods_listVersions")),
              "★ 压缩：记录里的工具名统一成点号形式", record);
    }

    {
        // 状态块本身：实例、事务、计划、写入流水、证据、封口与文件名/版本号不一致的条目。
        AgentSessionStateBlock::Input input;
        input.instanceId = QStringLiteral("inst-1");
        input.instanceName = QStringLiteral("整合包");
        input.transactionId = QStringLiteral("tx-1");
        input.workspaceId = QStringLiteral("ws-1");
        input.planApproved = true;
        input.planSteps = 7;
        input.planExecuted = 3;
        input.planFailed = 1;
        input.evidenceIds = {QStringLiteral("E1"), QStringLiteral("E2")};
        input.sealedCalls = {QStringLiteral("mods.installFix {\"projectId\":\"gca\"}")};
        AgentRepairState::WriteRecord direct;
        direct.tool = QStringLiteral("resources.install");
        direct.paths = {QStringLiteral("mods/sodium-fabric-0.9.2+mc26.2.jar")};
        direct.backupId = QStringLiteral("backup-res-1");
        input.writes.append(direct);
        AgentRepairState::WriteRecord inTransaction;
        inTransaction.tool = QStringLiteral("mods.installFix");
        inTransaction.paths = {QStringLiteral("mods/gca.jar")};
        inTransaction.transactionId = QStringLiteral("tx-1");
        inTransaction.workspaceId = QStringLiteral("ws-1");
        input.writes.append(inTransaction);
        AgentRepairState::ResolvedProject resolved;
        resolved.fileName = QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar");
        resolved.versionNumber = QStringLiteral("0.9.4-beta.1");
        resolved.projectId = QStringLiteral("sodium");
        input.resolvedProjects.append(resolved);
        AgentRepairState::ResolvedProject matched;
        matched.fileName = QStringLiteral("fabric-api-0.92.2.jar");
        matched.versionNumber = QStringLiteral("0.92.2");
        input.resolvedProjects.append(matched);

        const QString block = AgentSessionStateBlock::render(input);
        check(block.contains(QStringLiteral("locked instance: 整合包 (inst-1)")) &&
                  block.contains(QStringLiteral("open repair transaction: tx-1 (workspace ws-1)")) &&
                  block.contains(QStringLiteral("plan: approved, 3/7 steps executed (1 failed)")) &&
                  block.contains(QStringLiteral("evidence ids already collected: E1, E2")) &&
                  block.contains(QStringLiteral("mods.installFix {\"projectId\":\"gca\"}")),
              "★ 状态块：实例、事务、计划、证据与封口签名各占一行", block);
        check(block.contains(QStringLiteral(
                  "resources.install | mods/sodium-fabric-0.9.2+mc26.2.jar | direct write to the "
                  "original instance (undo backup backup-res-1)")) &&
                  block.contains(QStringLiteral("mods.installFix | mods/gca.jar | tx-1")),
              "★ 状态块：写入流水按「工具 | 路径 | 事务」列，直写原实例的单独标明", block);
        check(block.contains(QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar")) &&
                  block.contains(QStringLiteral("0.9.4-beta.1")) &&
                  !block.contains(QStringLiteral("fabric-api-0.92.2.jar")),
              "★ 状态块：只列文件名与版本号不一致的条目", block);

        // 什么都没发生过也照出，格式不变。
        const QString empty = AgentSessionStateBlock::render(AgentSessionStateBlock::Input{});
        check(empty.contains(QStringLiteral("- locked instance: none")) &&
                  empty.contains(QStringLiteral("- files written in this session: none")) &&
                  empty.contains(QStringLiteral("- sealed calls (already failed, not retryable): none")) &&
                  !empty.contains(QStringLiteral("- mode:")),
              "★ 状态块：空输入也出固定格式，不再有 `- mode:` 行", empty);
    }

    // ---------- #389：压缩转录里留附件元数据 ----------
    {
        Agent::Message withImage = msg(QStringLiteral("u-img"), Agent::Role::User, QStringLiteral("看图"));
        Agent::Attachment image;
        image.fileName = QStringLiteral("shot.png");
        image.mimeType = QStringLiteral("image/png");
        image.width = 1200;
        image.height = 800;
        withImage.attachments = {image};
        Agent::Message withText = msg(QStringLiteral("u-txt"), Agent::Role::User, QStringLiteral("看文件"));
        Agent::Attachment file;
        file.fileName = QStringLiteral("pasted-text-1.txt");
        file.mimeType = QStringLiteral("text/plain");
        file.bytes = 4096;
        withText.attachments = {file};

        QString problem;
        const QList<Agent::Message> request = AgentContextCompactor::requestMessages(
            {withImage, withText}, AgentContextCompactor::State{}, 2, 8000, &problem);
        const QString record = request.isEmpty() ? QString() : request.constFirst().content;
        check(record.contains(QStringLiteral("[image #1 (1200x800)]")) &&
                  record.contains(QStringLiteral("[text file #1 (4096 bytes)]")) &&
                  !record.contains(image.fileName) && !record.contains(file.fileName),
              "#389 压缩：转录里出现图片与文本附件的元数据", problem.isEmpty() ? record : problem);
    }

    {
        // #502-2：状态块自己就占满前缀预算时，摘要不能被压成一个省略号。
        AgentContextCompactor::State state;
        state.summary = QString(600, QChar(u'文'));
        state.coveredThroughId = QStringLiteral("u0");
        state.stateBlock = QString(3000, QLatin1Char('s'));
        const QList<Agent::Message> squeezed{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("较早原话")),
            msg(QStringLiteral("a2"), Agent::Role::Assistant, QStringLiteral("答")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("当前问题")),
        };
        const auto squeezedProjection = AgentContextCompactor::project(squeezed, state, 4000);
        const QString squeezedHead =
            squeezedProjection.messages.isEmpty() ? QString()
                                                  : squeezedProjection.messages.constFirst().content;
        check(squeezedProjection.problem.isEmpty() && squeezedHead.startsWith(state.stateBlock) &&
                  squeezedHead.contains(state.summary.left(120)),
              "#502-2 压缩：状态块占满前缀预算时交接摘要仍按保底保留",
              QStringLiteral("摘要保留 %1 字")
                  .arg(squeezedHead.count(QChar(u'文'))));

        // 状态块自己按 token 上限出：超了就对半砍各段条数，头几行照旧。
        AgentSessionStateBlock::Input busy;
        busy.instanceId = QStringLiteral("inst-1");
        busy.instanceName = QStringLiteral("整合包");
        for (int i = 0; i < 40; ++i) {
            AgentRepairState::WriteRecord write;
            write.tool = QStringLiteral("mods.installFix");
            write.paths = {QStringLiteral("mods/some-mod-%1.jar").arg(i)};
            write.transactionId = QStringLiteral("tx-1");
            busy.writes.append(write);
            busy.sealedCalls.append(QStringLiteral("mods.installFix {\"projectId\":\"p%1\"}").arg(i));
        }
        const QString fullBlock = AgentSessionStateBlock::render(busy);
        const QString fitted = AgentSessionStateBlock::render(busy, 200);
        check(AgentContextBuilder::estimateTokens(fullBlock) > 200 &&
                  AgentContextBuilder::estimateTokens(fitted) <= 200 &&
                  fitted.contains(QStringLiteral("- locked instance: 整合包 (inst-1)")) &&
                  fitted.contains(QStringLiteral("earlier writes not listed")),
              "#502-2 状态块：超 token 上限时对半砍条数，实例行与未列出的条数照旧",
              QStringLiteral("%1 -> %2 token")
                  .arg(AgentContextBuilder::estimateTokens(fullBlock))
                  .arg(AgentContextBuilder::estimateTokens(fitted)));
    }

    {
        // #502-4：压缩时定下的前缀预算随摘要状态一起存，之后输入预算变小也不重新裁前缀。
        AgentContextCompactor::State state;
        state.summary = QString(600, QChar(u'文'));
        state.coveredThroughId = QStringLiteral("u0");
        state.prefixBudget = 400;
        const QList<Agent::Message> frozen{
            msg(QStringLiteral("u0"), Agent::Role::User, QStringLiteral("较早原话")),
            msg(QStringLiteral("a2"), Agent::Role::Assistant, QStringLiteral("答")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("当前问题")),
        };
        const auto atCompaction = AgentContextCompactor::project(frozen, state, 4000);
        const auto smallerBudget = AgentContextCompactor::project(frozen, state, 3000);
        check(atCompaction.problem.isEmpty() && smallerBudget.problem.isEmpty() &&
                  atCompaction.messages.constFirst().content ==
                      smallerBudget.messages.constFirst().content,
              "#502-4 压缩：前缀预算冻结后输入预算变小也不重新裁前缀",
              smallerBudget.problem);
        const auto quarterBudget = AgentContextCompactor::project(frozen, state, 1000);
        check(quarterBudget.problem.isEmpty() &&
                  quarterBudget.messages.constFirst().content !=
                      smallerBudget.messages.constFirst().content,
              "#502-4 压缩：输入预算缩到四分之一时安全阀生效，前缀改回现算",
              quarterBudget.problem);
        check(AgentContextCompactor::State::fromJson(state.toJson()).prefixBudget == 400,
              "#502-4 压缩：前缀预算进会话 JSON 后可原样读回");
    }

    {
        // #502-6：压缩请求的记录放不下时逐级收紧每条消息的字符上限，而不是一超就整轮失败。
        QList<Agent::Message> bulky;
        for (int i = 0; i < 6; ++i) {
            bulky.append(msg(QStringLiteral("bulk-u%1").arg(i), Agent::Role::User,
                             QString(1500, QChar(u'文'))));
        }
        bulky.append(msg(QStringLiteral("bulk-a"), Agent::Role::Assistant,
                         QString(1500, QChar(u'文'))));
        bulky.append(msg(QStringLiteral("bulk-now"), Agent::Role::User, QStringLiteral("当前这一轮")));
        QString tightProblem;
        const auto tightened =
            AgentContextCompactor::requestMessages(bulky, {}, bulky.size() - 1, 4000, &tightProblem);
        const int recordTokens = tightened.isEmpty()
                                     ? -1
                                     : AgentContextBuilder::estimateTokens(tightened.constFirst().content);
        check(tightProblem.isEmpty() && tightened.size() == 1 && recordTokens > 0 &&
                  recordTokens <= 3600 && !tightened.constFirst().content.contains(
                                              QStringLiteral("当前这一轮")),
              "#502-6 压缩：记录放不下时逐级收紧字符上限（原来直接整轮失败）",
              QStringLiteral("%1 token / %2").arg(recordTokens).arg(tightProblem));
    }
    {
        // #502-6：一轮中途压缩补出来的那条用户消息要带上本轮用户消息的附件。
        Agent::Message withImage = msg(QStringLiteral("u-att"), Agent::Role::User, QStringLiteral("看图"));
        Agent::Attachment image;
        image.id = QStringLiteral("att-1");
        image.fileName = QStringLiteral("shot.png");
        image.mimeType = QStringLiteral("image/png");
        image.width = 800;
        image.height = 600;
        withImage.attachments = {image};
        const QList<Agent::Message> withAttachment{
            withImage,
            call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("logs.tail")),
            result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("logs.tail"),
                   QStringLiteral("第一组结果")),
            call(QStringLiteral("a2"), QStringLiteral("c2"), QStringLiteral("fs.list")),
            result(QStringLiteral("t2"), QStringLiteral("c2"), QStringLiteral("fs.list"),
                   QStringLiteral("第二组结果")),
        };
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("t1");
        const auto projection = AgentContextCompactor::project(withAttachment, state, 4000);
        check(projection.problem.isEmpty() && !projection.messages.isEmpty() &&
                  projection.messages.constFirst().attachments.size() == 1 &&
                  projection.messages.constFirst().attachments.constFirst().id ==
                      QStringLiteral("att-1"),
              "#502-6 压缩：轮中压缩补出的用户消息带着本轮用户消息的附件", projection.problem);
    }
    {
        // #502-6：捡回的 skill 正文也受预算约束：小预算截断，大预算原样。
        AgentToolResult attached;
        AgentSkillLibrary::attachSkillsToToolResult(&attached, {QStringLiteral("crash-rescue")});
        const QList<Agent::Message> viaTool{
            msg(QStringLiteral("v1"), Agent::Role::User, QStringLiteral("帮我看看")),
            call(QStringLiteral("b1"), QStringLiteral("d1"), QStringLiteral("diagnostics.crashSnapshot")),
            toolMessage(QStringLiteral("w1"), QStringLiteral("d1"), QStringLiteral("diagnostics.crashSnapshot"),
                        QJsonObject{}, attached.attachedSkills),
            call(QStringLiteral("b2"), QStringLiteral("d2"), QStringLiteral("logs.tail")),
            toolMessage(QStringLiteral("w2"), QStringLiteral("d2"), QStringLiteral("logs.tail"), QJsonObject{}),
        };
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("w1");
        const auto tight = AgentContextCompactor::project(viaTool, state, 400);
        const auto roomy = AgentContextCompactor::project(viaTool, state, 20000);
        const QString tightText =
            tight.messages.isEmpty() ? QString() : tight.messages.constFirst().modelContext;
        const QString roomyText =
            roomy.messages.isEmpty() ? QString() : roomy.messages.constFirst().modelContext;
        check(tight.problem.isEmpty() && roomy.problem.isEmpty() &&
                  tightText.contains(QStringLiteral("Attached skill: crash-rescue")) &&
                  AgentContextBuilder::estimateTokens(tightText) <= 200 &&
                  roomyText.size() > tightText.size(),
              "#502-6 压缩：捡回的 skill 正文受预算约束（小预算截断，大预算原样）",
              QStringLiteral("%1 / %2 token")
                  .arg(AgentContextBuilder::estimateTokens(tightText))
                  .arg(AgentContextBuilder::estimateTokens(roomyText)));
    }

    runCompactionKeepsSkillsTests();
}
