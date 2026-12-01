/**
 * @file AgentContextTests.cpp
 * @brief 预算估算、请求投影（不再裁剪）、界面语言。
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
    check(kept.size() == history.size() && kept.constLast().id == QStringLiteral("m19"),
          "上下文：投影保留完整历史，不在这里裁剪");
    check(report.overBudget && report.usedPercent == 100,
          "上下文：超预算由报告标出，交给压缩或停止本轮",
          QString("%1/%2").arg(report.estimatedTokens).arg(report.budgetTokens));

    QList<Agent::Message> withLocalNotice = history;
    Agent::Message notice;
    notice.id = QStringLiteral("local");
    notice.role = Agent::Role::System;
    notice.content = QStringLiteral("早先的对话已压缩为摘要。");
    withLocalNotice.insert(2, notice);
    const QList<Agent::Message> projected = AgentContextBuilder::build(
        withLocalNotice, QStringLiteral("system"), 1200, 200, &report);
    check(projected.size() == history.size() && report.messageCount == history.size(),
          "上下文：本地说明不进请求投影，也不计 token");

    {
        // 128K 窗口下，70k token 量级的历史原样带上（不截断）。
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
        check(!window128k.overBudget && kept128.size() == big.size(),
              "上下文：128K 窗口装得下约 70k token 的历史",
              QString("%1/%2").arg(window128k.estimatedTokens).arg(window128k.budgetTokens));
        check(window128k.usedPercent > 30 && window128k.usedPercent < 90,
              "上下文：128K 窗口下这一份只用掉三到九成",
              QString::number(window128k.usedPercent));

        AgentContextReport window32k;
        AgentContextBuilder::build(big, QStringLiteral("system"), 32768, 4096, &window32k);
        check(window32k.overBudget && window32k.usedPercent == 100,
              "上下文：32K 窗口装不下时按超预算报告，不在这里裁",
              QString::number(window32k.usedPercent));
        check(AgentContextBuilder::budgetFor(131072, 8192) ==
                  131072 - 8192 - 512,
              "上下文：预算 = 窗口 - 预留输出 - 512");
        check(AgentContextBuilder::usedPercent(0, 131072, 8192) == 0 &&
                  AgentContextBuilder::usedPercent(131072, 131072, 8192) == 100,
              "上下文：占比在 0–100 之间");
    }

    {
        // 1712 - 200 - 512 = 1000：系统提示和工具 schema 都从输入预算里扣。
        const QString systemPrompt(96, QChar(u'文'));
        const QJsonArray tools{QJsonObject{{QStringLiteral("description"), QString(400, QChar(u'文'))}}};
        const Agent::Message older = messageWithCost(QStringLiteral("old"), Agent::Role::User, 100);
        const Agent::Message current = messageWithCost(QStringLiteral("new"), Agent::Role::User, 500);
        AgentContextBuilder::build({older, current}, systemPrompt, 1712, 200, &report);
        check(!report.overBudget && report.estimatedTokens == 700,
              "上下文：不计工具时 700 token 在硬预算内");
        AgentContextBuilder::build({older, current}, systemPrompt, 1712, 200, &report, tools);
        check(report.overBudget && report.estimatedTokens > 1000,
              "上下文：扣除实际工具 schema 后报告超预算");
        check(AgentContextBuilder::estimateRequest({older, current}, systemPrompt, tools) ==
                  report.estimatedTokens,
              "上下文：estimateRequest 与 build 的报告口径一致");
        check(AgentContextBuilder::estimateMessage(older) == 100 &&
                  AgentContextBuilder::estimateMessage(current) == 500,
              "上下文：单条消息的估算可单独用（摘要压缩按它拼记录）");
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
