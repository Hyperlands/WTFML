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
        check(AgentContextBuilder::budgetFor(131072, 8192) == 117028,
              "上下文：预算 = 窗口 - 预留输出 - 随输入增长的安全余量（闭式）");
        check(AgentContextBuilder::budgetFor(1048576, 384000) == 748982 &&
                  AgentContextBuilder::reservedOutputTokens(1048576, 384000) == 262144,
              "上下文：超长输出最多预留窗口四分之一，预算再扣安全余量");
        check(AgentContextBuilder::usedPercent(0, 131072, 8192) == 0 &&
                  AgentContextBuilder::usedPercent(131072, 131072, 8192) == 100,
              "上下文：占比在 0–100 之间");
    }

    {
        // #311/#291-4 输入预算安全余量：纯函数边界回归。
        check(AgentContextBuilder::safetyMargin(0, 0) == 512,
              "#311 上下文：安全余量下限 512");
        check(AgentContextBuilder::safetyMargin(100000, 0) == 1000 &&
                  AgentContextBuilder::safetyMargin(0, 20000) == 1000,
              "#311 上下文：余量取窗口 1% 与输入 5% 的较大者");
        check(AgentContextBuilder::safetyMargin(51200, 0) == 512 &&
                  AgentContextBuilder::safetyMargin(0, 10240) == 512 &&
                  AgentContextBuilder::safetyMargin(51300, 0) == 513 &&
                  AgentContextBuilder::safetyMargin(0, 10241) == 513,
              "#311 上下文：1% / 5% 恰好跨越 512 的下界");
        check(AgentContextBuilder::safetyMargin(2000000000, 2000000000) == 100000000,
              "#311 上下文：大参数不溢出 int");

        // 小窗口：预留输出后没有可用空间，预算为 0。
        check(AgentContextBuilder::budgetFor(0, 0) == 0 &&
                  AgentContextBuilder::budgetFor(100, 0) == 0,
              "#311 上下文：小窗口预算为 0");
        // 1024 窗口：余量下限 512 恰好主导，预算 = 1023 - 512。
        check(AgentContextBuilder::budgetFor(1024, 0) == 511,
              "#311 上下文：512 余量下限主导时预算 = 可用空间 - 512");

        // 有效输入与预算共用同一公式：E 合法 ⟺ E <= budgetFor(W,O)，
        // 且 budgetFor 是最大合法输入（无 off-by-one）。
        const auto legalInput = [](int w, int o, int e) {
            return qint64(e) <= qint64(w) - AgentContextBuilder::reservedOutputTokens(w, o) -
                                    AgentContextBuilder::safetyMargin(w, e);
        };
        const int b128 = AgentContextBuilder::budgetFor(131072, 8192);
        const int b1m = AgentContextBuilder::budgetFor(1048576, 384000);
        check(legalInput(131072, 8192, b128) && !legalInput(131072, 8192, b128 + 1),
              "#311 上下文：128K 预算即最大合法输入，无 off-by-one");
        check(legalInput(1048576, 384000, b1m) && !legalInput(1048576, 384000, b1m + 1),
              "#311 上下文：1M 窗口预算即最大合法输入，无 off-by-one");
        check(legalInput(1024, 0, 511) && !legalInput(1024, 0, 512),
              "#311 上下文：512 余量下界的合法边界");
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
        // #289 配对清洗：没有声明的工具结果丢掉，没有结果的 tool_calls 去掉（正文留着）。
        Agent::Message assistant;
        assistant.id = QStringLiteral("a1");
        assistant.role = Agent::Role::Assistant;
        assistant.content = QStringLiteral("调工具");
        assistant.toolCalls = {{QStringLiteral("call-1"), QStringLiteral("fs_list"), {}},
                               {QStringLiteral("call-2"), QStringLiteral("fs_list"), {}}};
        Agent::Message answered;
        answered.id = QStringLiteral("t1");
        answered.role = Agent::Role::Tool;
        answered.toolCallId = QStringLiteral("call-1");
        answered.toolName = QStringLiteral("fs_list");
        answered.content = QStringLiteral("{}");
        Agent::Message orphan;
        orphan.id = QStringLiteral("t2");
        orphan.role = Agent::Role::Tool;
        orphan.toolCallId = QStringLiteral("call-9");
        orphan.toolName = QStringLiteral("fs_list");
        orphan.content = QStringLiteral("{}");
        const QList<Agent::Message> paired =
            AgentContextBuilder::pairToolMessages({assistant, answered, orphan});
        check(paired.size() == 2 && paired.at(0).toolCalls.size() == 1 &&
                  paired.at(0).toolCalls.constFirst().id == QStringLiteral("call-1") &&
                  paired.at(0).content == QStringLiteral("调工具") &&
                  paired.at(1).toolCallId == QStringLiteral("call-1"),
              "#289 上下文：没有声明的工具结果丢掉，没有结果的调用去掉",
              QString("%1 条 / %2 个调用").arg(paired.size())
                  .arg(paired.isEmpty() ? 0 : paired.at(0).toolCalls.size()));
        AgentContextReport pairedReport;
        const QList<Agent::Message> built = AgentContextBuilder::build(
            {assistant, answered, orphan}, QStringLiteral("system"), 4096, 512, &pairedReport);
        check(built.size() == 2 && pairedReport.messageCount == 2,
              "#289 上下文：build() 发出去的消息同样配对", QString::number(built.size()));

        // #293-1：端点只认「一条 assistant + 紧跟的连续 tool 段」这种形状。下面四种以前
        // 都能穿过去，每一种都会被严格网关整轮拒。
        const auto toolFor = [](const QString &id, const QString &callId) {
            Agent::Message tool;
            tool.id = id;
            tool.role = Agent::Role::Tool;
            tool.toolCallId = callId;
            tool.toolName = QStringLiteral("fs_list");
            tool.content = QStringLiteral("{}");
            return tool;
        };
        const auto assistantFor = [](const QString &id, const QString &content,
                                     const QList<Agent::ToolCall> &calls) {
            Agent::Message message;
            message.id = id;
            message.role = Agent::Role::Assistant;
            message.content = content;
            message.toolCalls = calls;
            return message;
        };
        {
            // 顺序倒过来：tool 在调用前面。两个都丢掉，不能只丢结果、留下没有响应的调用。
            const QList<Agent::Message> reversed =
                AgentContextBuilder::pairToolMessages(
                    {toolFor(QStringLiteral("t1"), QStringLiteral("c1")),
                     assistantFor(QStringLiteral("a1"), QStringLiteral("正文"),
                                  {{QStringLiteral("c1"), QStringLiteral("fs_list"), {}}})});
            check(reversed.size() == 1 && reversed.constFirst().role == Agent::Role::Assistant &&
                      reversed.constFirst().toolCalls.isEmpty() &&
                      reversed.constFirst().content == QStringLiteral("正文"),
                  "#293-1 配对：结果排在调用前面的整组丢掉（正文留着）",
                  QString::number(reversed.size()));
        }
        {
            // 中间夹一条 User：tool 不再紧跟 assistant，两边都丢掉。
            Agent::Message user;
            user.id = QStringLiteral("u1");
            user.role = Agent::Role::User;
            user.content = QStringLiteral("继续");
            const QList<Agent::Message> separated =
                AgentContextBuilder::pairToolMessages(
                    {assistantFor(QStringLiteral("a1"), QStringLiteral("正文"),
                                  {{QStringLiteral("c1"), QStringLiteral("fs_list"), {}}}),
                     user, toolFor(QStringLiteral("t1"), QStringLiteral("c1"))});
            check(separated.size() == 2 && separated.constFirst().toolCalls.isEmpty() &&
                      separated.constLast().role == Agent::Role::User,
                  "#293-1 配对：不相邻的结果不算配对",
                  QString::number(separated.size()));
        }
        {
            // 同一个 id 两条结果：只留第一条，不能两条都发。
            const QList<Agent::Message> duplicated =
                AgentContextBuilder::pairToolMessages(
                    {assistantFor(QStringLiteral("a1"), QString(),
                                  {{QStringLiteral("c1"), QStringLiteral("fs_list"), {}},
                                   {QStringLiteral("c1"), QStringLiteral("fs_read"), {}}}),
                     toolFor(QStringLiteral("t1"), QStringLiteral("c1")),
                     toolFor(QStringLiteral("t2"), QStringLiteral("c1"))});
            check(duplicated.size() == 2 && duplicated.constLast().id == QStringLiteral("t1") &&
                      duplicated.constFirst().toolCalls.size() == 1 &&
                      duplicated.constFirst().toolCalls.constFirst().name == QStringLiteral("fs_list"),
                  "#293-1 配对：同一 id 的重复结果只留第一条",
                  QString::number(duplicated.size()));
        }
        {
            // 空 id 不能当成合法配对。
            const QList<Agent::Message> emptyIds =
                AgentContextBuilder::pairToolMessages(
                    {assistantFor(QStringLiteral("a1"), QStringLiteral("正文"),
                                  {{QString(), QStringLiteral("fs_list"), {}}}),
                     toolFor(QStringLiteral("t1"), QString())});
            check(emptyIds.size() == 1 && emptyIds.constFirst().toolCalls.isEmpty() &&
                      emptyIds.constFirst().content == QStringLiteral("正文"),
                  "#293-1 配对：空 id 的调用与结果都不发（正文留着）");
        }
        {
            // #293-2：调用被剥光、正文也为空的 assistant 整条不发。
            const QList<Agent::Message> emptyAssistant =
                AgentContextBuilder::pairToolMessages(
                    {assistantFor(QStringLiteral("a1"), QString(),
                                  {{QStringLiteral("c1"), QStringLiteral("fs_list"), {}}})});
            check(emptyAssistant.isEmpty(), "#293-2 配对：剥光后的空 assistant 整条丢掉",
                  QString::number(emptyAssistant.size()));
        }
        {
            // 正常的一批：base 正文 + 两个结果都在时形状不变。
            const QList<Agent::Message> normal =
                AgentContextBuilder::pairToolMessages(
                    {assistantFor(QStringLiteral("a1"), QStringLiteral("查"),
                                  {{QStringLiteral("c1"), QStringLiteral("fs_list"), {}},
                                   {QStringLiteral("c2"), QStringLiteral("fs_list"), {}}}),
                     toolFor(QStringLiteral("t1"), QStringLiteral("c2")),
                     toolFor(QStringLiteral("t2"), QStringLiteral("c1"))});
            check(normal.size() == 3 && normal.at(0).toolCalls.size() == 2 &&
                      normal.at(1).toolCallId == QStringLiteral("c2") &&
                      normal.at(2).toolCallId == QStringLiteral("c1"),
                  "#293-1 配对：同一批里顺序不同的结果照样配对");
        }
        {
            // #502-6：不把推理发回去时，只有推理、没有正文也没有调用的 assistant 整条丢掉。
            Agent::Message reasoningOnly;
            reasoningOnly.id = QStringLiteral("a-reasoning");
            reasoningOnly.role = Agent::Role::Assistant;
            reasoningOnly.reasoning = QStringLiteral("只想了一步");
            const QList<Agent::Message> keptEcho =
                AgentContextBuilder::pairToolMessages({reasoningOnly}, true);
            const QList<Agent::Message> dropped =
                AgentContextBuilder::pairToolMessages({reasoningOnly}, false);
            check(keptEcho.size() == 1 && dropped.isEmpty(),
                  "#502-6 上下文：display-only 下纯推理 assistant 不序列化成空 assistant",
                  QStringLiteral("echo=%1 display-only=%2").arg(keptEcho.size()).arg(dropped.size()));
        }
        // #288 在线校准：系数把占用放大，预算判断跟着变；小于 1 的系数不缩小。
        QList<Agent::Message> one;
        Agent::Message message;
        message.id = QStringLiteral("u1");
        message.role = Agent::Role::User;
        message.content = QString(400, QLatin1Char('a'));
        one.append(message);
        AgentContextReport plain;
        AgentContextBuilder::build(one, QStringLiteral("system"), 912, 200, &plain);
        AgentContextReport scaled;
        AgentContextBuilder::build(one, QStringLiteral("system"), 912, 200, &scaled, {}, false, 2.0);
        AgentContextReport shrunk;
        AgentContextBuilder::build(one, QStringLiteral("system"), 912, 200, &shrunk, {}, false, 0.5);
        check(!plain.overBudget && scaled.rawEstimatedTokens == plain.estimatedTokens &&
                  scaled.estimatedTokens == plain.estimatedTokens * 2 && scaled.overBudget,
              "#288 上下文：校正系数把占用放大，放不下的一发按校正后判",
              QString("%1 -> %2 / 预算 %3").arg(plain.estimatedTokens).arg(scaled.estimatedTokens)
                  .arg(scaled.budgetTokens));
        check(shrunk.estimatedTokens == plain.estimatedTokens,
              "#288 上下文：系数小于 1 时不缩小估算");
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

    // ---------- #389：附件按元数据估算，不读盘 ----------
    {
        Agent::Message plain;
        plain.id = QStringLiteral("u-att");
        plain.role = Agent::Role::User;
        plain.content = QStringLiteral("看图");
        const int base = AgentContextBuilder::estimateMessage(plain, false);

        Agent::Attachment image;
        image.mimeType = QStringLiteral("image/png");
        image.width = 1024;
        image.height = 1024;
        Agent::Message withImage = plain;
        withImage.attachments = {image};
        check(AgentContextBuilder::estimateMessage(withImage, false) - base == 85 + 170 * 4,
              "#389 上下文：1024×1024 的图增量 85 + 170×4");

        Agent::Attachment large = image;
        large.width = 1568;
        large.height = 1568;
        Agent::Message withLarge = plain;
        withLarge.attachments = {large};
        check(AgentContextBuilder::estimateMessage(withLarge, false) - base == 1600,
              "#389 上下文：图片估算封顶 1600");

        Agent::Attachment file;
        file.mimeType = QStringLiteral("text/plain");
        file.bytes = 3000;
        Agent::Message withText = plain;
        withText.attachments = {file};
        check(AgentContextBuilder::estimateMessage(withText, false) - base == 3000 / 3 + 16,
              "#389 上下文：文本附件按字节 / 3");
    }
}
