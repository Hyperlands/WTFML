/**
 * @file AgentCompactionTests.cpp
 * @brief 摘要压缩：压缩请求的内容、覆盖点、压缩后的请求投影与不变式。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentContextCompactor.hpp"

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
        const auto parsed = AgentContextCompactor::State::fromJson(state.toJson());
        check(parsed.summary == state.summary && parsed.coveredThroughId == state.coveredThroughId &&
                  parsed.compactCount == 2 && parsed.summarizedAt == state.summarizedAt,
              "压缩：摘要状态进会话 JSON 后可原样读回");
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
        // 压缩后又聊了一轮：摘要只补一条用户消息，当前这轮的原话不重复，也不排到旧结果前。
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("交接摘要");
        state.coveredThroughId = QStringLiteral("u1");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("第一问")),
            call(QStringLiteral("a1"), QStringLiteral("c1"), QStringLiteral("fs.list")),
            result(QStringLiteral("t1"), QStringLiteral("c1"), QStringLiteral("fs.list"),
                   QStringLiteral("第一组结果")),
            msg(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("第二问")),
        };
        const auto projection = AgentContextCompactor::project(history, state, 4000);
        check(projection.problem.isEmpty() && projection.messages.size() == 4,
              "压缩：压缩后再聊一轮，窗口保留旧结果与新的用户消息", projection.problem);
        const QList<Agent::Message> &messages = projection.messages;
        check(messages.at(0).role == Agent::Role::User &&
                  messages.at(0).content.contains(QStringLiteral("交接摘要")) &&
                  !messages.at(0).content.contains(QStringLiteral("第二问")),
              "压缩：窗口里有用户消息时摘要只出现一次", messages.value(0).content.left(80));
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
        // 10% 上限：摘要压到预算内，最近原话按从新到旧补。
        AgentContextCompactor::State state;
        state.summary = QString(40, QChar(u'文'));
        state.coveredThroughId = QStringLiteral("a2");
        const QList<Agent::Message> history{
            msg(QStringLiteral("u0"), Agent::Role::User, QString(120, QChar(u'文'))),
            msg(QStringLiteral("u1"), Agent::Role::User, QString(120, QChar(u'文'))),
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
        check(head.contains(QStringLiteral("当前问题")) &&
                  head.contains(QStringLiteral("最近的原话")),
              "压缩：10% 预算内仍带最近原话");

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
}
