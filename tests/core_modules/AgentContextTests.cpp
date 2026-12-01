/**
 * @file AgentContextTests.cpp
 * @brief 预算裁剪、CJK 估算、保留最后 user、省略标记。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"

#include <QCoreApplication>
#include <QTranslator>

namespace {

class EnglishUiTranslator final : public QTranslator {
public:
    QString translate(const char *context, const char *sourceText,
                      const char *disambiguation = nullptr, int n = -1) const override {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        if (qstrcmp(context, "UiLanguage") == 0 && qstrcmp(sourceText, "zh") == 0) {
            return QStringLiteral("en");
        }
        return {};
    }
};

Agent::Message messageWithCost(const QString &id, Agent::Role role, int tokens) {
    Agent::Message message;
    message.id = id;
    message.role = role;
    message.content = QString(tokens - 4, QChar(u'文'));
    return message;
}

}  // namespace

void runAgentContextTests() {
    check(AgentContextBuilder::estimateTokens(QStringLiteral("hello")) >= 1,
          "上下文：ASCII 估算非零");
    const int cjk = AgentContextBuilder::estimateTokens(QStringLiteral("启动崩溃"));
    const int ascii = AgentContextBuilder::estimateTokens(QStringLiteral("abcd"));
    check(cjk >= 4 && cjk > ascii, "上下文：CJK 权重高于同长度 ASCII",
          QString("%1 vs %2").arg(cjk).arg(ascii));

    QList<Agent::Message> history;
    for (int i = 0; i < 20; ++i) {
        Agent::Message message;
        message.id = QStringLiteral("m%1").arg(i);
        message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
        message.content = QString(200, QLatin1Char('a')) + QString::number(i);
        message.status = Agent::MessageStatus::Complete;
        history.append(message);
    }
    AgentContextReport report;
    const QList<Agent::Message> kept = AgentContextBuilder::build(
        history, QStringLiteral("system"), 1200, 200, &report);
    check(!kept.isEmpty() && kept.size() == history.size() &&
              kept.constLast().id == QStringLiteral("m19"),
          "上下文：最后一条永远在，且整段历史原样带上");
    check(!report.truncated && report.omittedMessages == 0,
          "上下文：不再按轮裁剪，omittedMessages 恒为 0",
          QString::number(report.omittedMessages));
    check(report.overBudget && report.estimatedTokens > report.budgetTokens,
          "上下文：超预算时原样带上并置 overBudget（交给摘要压缩处理）",
          QString("%1/%2").arg(report.estimatedTokens).arg(report.budgetTokens));

    AgentContextReport smallReport;
    const QList<Agent::Message> one = AgentContextBuilder::build(
        {history.constLast()}, QStringLiteral("system"), 1200, 200, &smallReport);
    check(one.size() == 1 && one.constFirst().id == QStringLiteral("m19"),
          "上下文：单条历史原样返回");
    check(!smallReport.truncated && !smallReport.omittedMessages,
          "上下文：未裁剪时 truncated/omittedMessages 都是 0");

    QList<Agent::Message> huge;
    Agent::Message hugeMessage = history.constLast();
    hugeMessage.role = Agent::Role::User;
    hugeMessage.content = QString(100000, QLatin1Char('x'));
    huge.append(hugeMessage);
    AgentContextReport hugeReport;
    const QList<Agent::Message> keptHuge = AgentContextBuilder::build(
        huge, QStringLiteral("system"), 1200, 200, &hugeReport);
    check(keptHuge.size() == 1 && keptHuge.constLast().content.size() == 100000 &&
              hugeReport.overBudget && hugeReport.estimatedTokens > hugeReport.budgetTokens,
          "上下文：最后一条 user 即使超预算也保留，并向 Loop 报告超限");

    {
        // 「顶满模型上限」：128K 窗口下，70k token 量级的历史不该被截掉；预算按真实窗口算。
        QList<Agent::Message> big;
        for (int i = 0; i < 40; ++i) {
            Agent::Message message;
            message.id = QStringLiteral("big%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            message.content = QString(6000, QLatin1Char('a')) + QString::number(i);
            message.status = Agent::MessageStatus::Complete;
            big.append(message);
        }
        AgentContextReport window128k;
        const QList<Agent::Message> kept128 = AgentContextBuilder::build(
            big, QStringLiteral("system"), 131072, 8192, &window128k);
        check(!window128k.truncated && kept128.size() == big.size(),
              "上下文：128K 窗口装得下约 70k token 的历史（不截断）",
              QString("%1/%2").arg(window128k.estimatedTokens).arg(window128k.budgetTokens));
        check(window128k.usedPercent > 30 && window128k.usedPercent < 90,
              "上下文：128K 窗口下这一份只用掉三到九成",
              QString::number(window128k.usedPercent));

        // 同一个 32K 默认窗口装不下：不再裁剪，置 overBudget 交给摘要压缩。
        AgentContextReport window32k;
        const QList<Agent::Message> kept32k =
            AgentContextBuilder::build(big, QStringLiteral("system"), 32768, 4096, &window32k);
        check(!window32k.truncated && window32k.overBudget && kept32k.size() == big.size(),
              "上下文：32K 窗口装不下时原样返回并置 overBudget（交给压缩）",
              QStringLiteral("%1/%2").arg(window32k.estimatedTokens).arg(window32k.budgetTokens));
        check(AgentContextBuilder::budgetFor(131072, 8192) ==
                  131072 - 8192 - 512,
              "上下文：预算 = 窗口 - 预留输出 - 512");
        check(AgentContextBuilder::usedPercent(0, 131072, 8192) == 0 &&
                  AgentContextBuilder::usedPercent(131072, 131072, 8192) == 100,
              "上下文：占比在 0–100 之间");
    }

    {
        // 不再按轮裁剪：任何窗口下都是整段带上，超预算只置 overBudget。
        QList<Agent::Message> turns{
            messageWithCost(QStringLiteral("u0"), Agent::Role::User, 200),
            messageWithCost(QStringLiteral("a0"), Agent::Role::Assistant, 200),
            messageWithCost(QStringLiteral("u1"), Agent::Role::User, 200),
            messageWithCost(QStringLiteral("a1"), Agent::Role::Assistant, 199),
        };
        const auto whole = AgentContextBuilder::build(turns, {}, 1712, 200, &report);
        check(whole.size() == 4 && report.estimatedTokens == 799 && !report.truncated,
              "上下文：79.9% 原样带上整段历史");
        turns.last().content.append(QChar(u'文'));
        const auto stillWhole = AgentContextBuilder::build(turns, {}, 1712, 200, &report);
        check(stillWhole.size() == 4 && !report.truncated && report.omittedMessages == 0,
              "上下文：越过 80% 也不裁，交给摘要压缩",
              QString::number(report.omittedMessages));
        turns.append(messageWithCost(QStringLiteral("u2"), Agent::Role::User, 100));
        const auto appended = AgentContextBuilder::build(turns, {}, 1712, 200, &report);
        bool prefixStable = appended.size() == 5;
        for (int i = 0; i < stillWhole.size() && prefixStable; ++i) {
            if (appended.at(i).toJson() != stillWhole.at(i).toJson()) prefixStable = false;
        }
        check(prefixStable, "上下文：追加下一轮时旧前缀逐字不变");
    }
    {
        // 系统消息（历史里的旧提示）不进请求，工具调用与结果原样保留、不成对也不拆。
        Agent::Message caller = messageWithCost(QStringLiteral("call"), Agent::Role::Assistant, 230);
        caller.toolCalls = {{QStringLiteral("one"), QStringLiteral("tool"), {}},
                            {QStringLiteral("two"), QStringLiteral("tool"), {}}};
        Agent::Message firstResult = messageWithCost(QStringLiteral("r1"), Agent::Role::Tool, 100);
        firstResult.toolCallId = QStringLiteral("one");
        Agent::Message secondResult = messageWithCost(QStringLiteral("r2"), Agent::Role::Tool, 50);
        secondResult.toolCallId = QStringLiteral("two");
        Agent::Message notice = messageWithCost(QStringLiteral("ui"), Agent::Role::System, 600);
        const Agent::Message older = messageWithCost(QStringLiteral("old"), Agent::Role::User, 200);
        const Agent::Message between = messageWithCost(QStringLiteral("a1"), Agent::Role::Assistant, 30);
        const Agent::Message current = messageWithCost(QStringLiteral("new"), Agent::Role::User, 375);
        const auto context = AgentContextBuilder::build(
            {older, caller, firstResult, notice, between, secondResult, current}, {},
            1712, 200, &report);
        bool hasSystem = false;
        for (const Agent::Message &message : context) {
            if (message.role == Agent::Role::System) hasSystem = true;
        }
        check(context.size() == 6 && !hasSystem && context.constLast().id == current.id &&
                  context.at(2).toolCallId == QStringLiteral("one") &&
                  context.at(4).toolCallId == QStringLiteral("two"),
              "上下文：不裁剪时工具组原样保留，System 消息过滤掉",
              QString::number(context.size()));
        const auto inFlight = AgentContextBuilder::build(
            {older, current, caller, notice, firstResult, secondResult}, {}, 1712, 200, &report);
        check(inFlight.size() == 5 && !report.overBudget &&
                  inFlight.at(1).id == current.id && inFlight.at(2).id == caller.id &&
                  inFlight.at(3).toolCallId == QStringLiteral("one") &&
                  inFlight.at(4).toolCallId == QStringLiteral("two"),
              "上下文：本轮中途的工具组也原样保留");
        const QString systemPrompt(96, QChar(u'文'));
        const QJsonArray tools{QJsonObject{{QStringLiteral("description"), QString(400, QChar(u'文'))}}};
        const Agent::Message cheap = messageWithCost(QStringLiteral("old"), Agent::Role::User, 100);
        const Agent::Message heavy = messageWithCost(QStringLiteral("new"), Agent::Role::User, 500);
        AgentContextBuilder::build({cheap, heavy}, systemPrompt, 1712, 200, &report);
        check(!report.truncated && report.estimatedTokens == 700,
              "上下文：扣除系统提示后低于水位，原样带上");
        AgentContextBuilder::build({cheap, heavy}, systemPrompt, 1712, 200, &report, tools);
        check(report.overBudget && report.estimatedTokens > 1000,
              "上下文：扣除实际工具 schema 后判为超预算（交给压缩）");
        const Agent::Message atLimit =
            messageWithCost(QStringLiteral("limit"), Agent::Role::User, 1000);
        const auto exact = AgentContextBuilder::build({atLimit}, {}, 1712, 200, &report);
        check(exact.size() == 1 && exact.constFirst().id == atLimit.id &&
                  !report.truncated && !report.overBudget && report.estimatedTokens == 1000,
              "上下文：刚好装满预算时不算超");
    }
    {
        check(AgentContextBuilder::interfaceLanguageName() == QStringLiteral("Simplified Chinese"),
              "上下文：未装英文翻译时界面语言为 Simplified Chinese");
        check(AgentContextBuilder::withRuntimeContext(QStringLiteral("sys")) ==
                  QStringLiteral("sys\n\nInterface language: Simplified Chinese"),
              "上下文：运行时系统提示带 Simplified Chinese");
        EnglishUiTranslator translator;
        QCoreApplication::installTranslator(&translator);
        check(AgentContextBuilder::interfaceLanguageName() == QStringLiteral("English"),
              "上下文：安装英文翻译后动态切为 English");
        check(AgentContextBuilder::withRuntimeContext(QStringLiteral("sys")) ==
                  QStringLiteral("sys\n\nInterface language: English"),
              "上下文：运行时系统提示即时切为 English");
        QCoreApplication::removeTranslator(&translator);
        check(AgentContextBuilder::interfaceLanguageName() == QStringLiteral("Simplified Chinese"),
              "上下文：移除英文翻译后即时回到 Simplified Chinese");
    }
}
