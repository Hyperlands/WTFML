/**
 * @file AgentCompactionTests.cpp
 * @brief 摘要压缩（#207）：触发阈值、摘要拼装、压缩后历史的发送形态、失败兜底。
 *
 * 断言看结构化结果（消息序列、摘要状态、是否触发），不看提示词原文。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentContextCompactor.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace {

Agent::Message makeMessage(const QString &id, Agent::Role role, const QString &content) {
    Agent::Message message;
    message.id = id;
    message.role = role;
    message.content = content;
    message.status = Agent::MessageStatus::Complete;
    return message;
}

}  // namespace

void runAgentCompactionTests() {
    // ---------------------------------------------------------------- 触发阈值
    {
        QList<Agent::Message> history{
            makeMessage(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("游戏崩了")),
            makeMessage(QStringLiteral("a1"), Agent::Role::Assistant, QStringLiteral("正在看日志")),
        };
        AgentContextCompactor::State none;
        check(AgentContextCompactor::triggerPercent() == 85,
              "压缩：触发阈值是输入预算的 85%",
              QString::number(AgentContextCompactor::triggerPercent()));
        check(!AgentContextCompactor::shouldCompact(800, 1000, history, none),
              "压缩：80% 不触发");
        check(AgentContextCompactor::shouldCompact(850, 1000, history, none),
              "压缩：85% 触发");
        check(!AgentContextCompactor::shouldCompact(900, 1000,
                                                    {makeMessage(QStringLiteral("u1"),
                                                                 Agent::Role::User,
                                                                 QStringLiteral("只有一条"))},
                                                    none),
              "压缩：只有一条消息时不触发（没东西可压）");
    }

    // ---------------------------------------------------------------- 摘要状态落盘
    {
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("目标：修好崩溃");
        state.coveredThroughId = QStringLiteral("a9");
        state.compactCount = 2;
        state.summarizedAt = QStringLiteral("2026-12-01T10:00:00Z");
        const AgentContextCompactor::State back =
            AgentContextCompactor::State::fromJson(state.toJson());
        check(back.summary == state.summary && back.coveredThroughId == state.coveredThroughId &&
                  back.compactCount == 2 && back.summarizedAt == state.summarizedAt,
              "压缩：摘要状态可往返保存");
        check(!AgentContextCompactor::State{}.valid(),
              "压缩：没有摘要时状态无效（不会误当已压缩）");
    }

    // ---------------------------------------------------------------- 摘要取正文
    {
        check(AgentContextCompactor::summaryFromReply(QStringLiteral("  摘要正文  ")) ==
                  QStringLiteral("摘要正文"),
              "压缩：去掉摘要首尾空白");
        const QString fenced =
            QStringLiteral("```\n摘要正文\n```");
        check(AgentContextCompactor::summaryFromReply(fenced) == QStringLiteral("摘要正文"),
              "压缩：去掉最外层代码块围栏",
              AgentContextCompactor::summaryFromReply(fenced));
        check(AgentContextCompactor::summaryFromReply(QStringLiteral("   ")).isEmpty(),
              "压缩：空白回复不算摘要");
    }

    // ---------------------------------------------------------------- 压缩后的发送形态
    {
        QList<Agent::Message> history{
            makeMessage(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("游戏崩了")),
            makeMessage(QStringLiteral("a1"), Agent::Role::Assistant, QStringLiteral("看日志")),
            makeMessage(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("继续")),
        };
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("此前：已确认是 sodium 冲突");
        state.coveredThroughId = QStringLiteral("a1");  // 覆盖到 a1，当前轮是 u2
        QString problem;
        const QList<Agent::Message> out =
            AgentContextCompactor::compactedHistory(history, state, 4000, &problem);
        check(problem.isEmpty() && out.size() == 1 && out.constFirst().id == QStringLiteral("u2") &&
                  out.constFirst().content.contains(state.summary) &&
                  out.constFirst().content.contains(QStringLiteral("继续")),
              "压缩：只发摘要前缀 + 当前用户消息，没有连续两条 user",
              problem.isEmpty() ? QString::number(out.size()) : problem);
        check(out.constFirst().role == Agent::Role::User,
              "压缩：压缩后不发 system 消息（只有开头那一条由调用方另给）");
    }

    // 摘要 + 最近一组完整工具调用：工具结果必须成对带上。
    {
        Agent::Message assistant =
            makeMessage(QStringLiteral("a2"), Agent::Role::Assistant, QString());
        Agent::ToolCall call;
        call.id = QStringLiteral("call-1");
        call.name = QStringLiteral("logs.tail");
        call.arguments = QJsonObject{{QStringLiteral("lines"), 120}};
        assistant.toolCalls.append(call);
        assistant.status = Agent::MessageStatus::Complete;
        Agent::Message result = makeMessage(QStringLiteral("t1"), Agent::Role::Tool, QStringLiteral("{}"));
        result.toolCallId = call.id;
        result.toolName = call.name;
        QList<Agent::Message> history{
            makeMessage(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("旧问题")),
            assistant,
            result,
            makeMessage(QStringLiteral("u2"), Agent::Role::User, QStringLiteral("继续")),
        };
        AgentContextCompactor::State state;
        state.summary = QStringLiteral("此前：看过日志尾");
        state.coveredThroughId = QStringLiteral("u1");
        QString problem;
        const QList<Agent::Message> out =
            AgentContextCompactor::compactedHistory(history, state, 4000, &problem);
        bool paired = false;
        for (const Agent::Message &message : out) {
            if (message.role == Agent::Role::Tool && message.toolCallId == call.id) paired = true;
        }
        check(problem.isEmpty() && paired && out.constLast().role == Agent::Role::User,
              "压缩：最近一组工具调用连结果一起带上，最后一条是用户消息",
              problem.isEmpty() ? QString::number(out.size()) : problem);
        bool twoUsersInARow = false;
        for (int i = 1; i < out.size(); ++i) {
            if (out.at(i).role == Agent::Role::User && out.at(i - 1).role == Agent::Role::User) {
                twoUsersInARow = true;
            }
        }
        check(!twoUsersInARow, "压缩：不出现连续两条 user 消息");
    }

    // 没有摘要时压缩不出东西：调用方据此退回完整历史。
    {
        AgentContextCompactor::State empty;
        QString problem;
        check(AgentContextCompactor::compactedHistory(
                  {makeMessage(QStringLiteral("u1"), Agent::Role::User, QStringLiteral("a"))}, empty,
                  1000, &problem).isEmpty() &&
                  !problem.isEmpty(),
              "压缩：没有摘要时不构造历史，并给出原因", problem);
    }

    // ---------------------------------------------------------------- 输入估算
    {
        const QList<Agent::Message> history{
            makeMessage(QStringLiteral("u1"), Agent::Role::User, QString(100, QChar(u'文'))),
        };
        const int raw = AgentContextCompactor::estimateInputTokens(history, QString(), QJsonArray());
        check(raw >= 100, "压缩：输入估算把历史算进去", QString::number(raw));
        const int withTools = AgentContextCompactor::estimateInputTokens(
            history, QStringLiteral("system"), QJsonArray{QJsonObject{
                {QStringLiteral("type"), QStringLiteral("function")}}});
        check(withTools > raw, "压缩：输入估算把系统提示与工具算进去",
              QStringLiteral("raw=%1 with=%2").arg(raw).arg(withTools));
    }
}
