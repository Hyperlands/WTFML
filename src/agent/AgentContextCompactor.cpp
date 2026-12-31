/**
 * @file AgentContextCompactor.cpp
 * @brief 摘要压缩的提示词、压缩请求与压缩后的请求投影（见 .hpp）。
 */

#include "AgentContextCompactor.hpp"

#include "AgentContextBuilder.hpp"
#include "AgentPromptLibrary.hpp"
#include "AgentSkillLibrary.hpp"
#include "AgentTool.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPair>
#include <QUuid>

#include <utility>

namespace {

constexpr int kTriggerPercent = 85;
constexpr int kRecentUserPercent = 10;
/// 压缩请求的对话记录最多占输入预算的多少：其余留给输出与摘要。
constexpr int kTranscriptPercent = 90;
/// 交接摘要的保底预算（token）：状态块和标签把前缀预算占满时，摘要至少还要留这么多，
/// 否则整份交接摘要被压成一个省略号（#502-2）。前缀因此可以越过 10% 这一档 —— 它是软约定，
/// 真正拦输入的是 `AgentContextBuilder::build()` 的预算判断。
constexpr int kSummaryFloorTokens = 600;

/// 压缩请求里各类消息保留多少字符：只要结论与证据 id，不要整段日志原文。
constexpr int kUserChars = 1500;
constexpr int kAssistantChars = 1500;
constexpr int kToolChars = 800;
constexpr int kArgumentChars = 200;

QString capped(const QString &text, int maxChars) {
    if (maxChars <= 0 || text.size() <= maxChars) return text;
    return text.left(maxChars) + QStringLiteral("…");
}

/// 压到 @p budgetTokens 以内，超出部分用省略号收尾。预算极小时也至少留一个省略号。
QString clampToTokens(const QString &text, int budgetTokens) {
    if (budgetTokens <= 0 || text.isEmpty()) return {};
    if (AgentContextBuilder::estimateTokens(text) <= budgetTokens) return text;
    qsizetype low = 0;
    qsizetype high = text.size();
    while (low < high) {
        const qsizetype mid = (low + high + 1) / 2;
        if (AgentContextBuilder::estimateTokens(text.left(mid)) + 1 <= budgetTokens) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return text.left(low) + QStringLiteral("…");
}

/// 一条消息里带正文的 skill 块，按 id 去重追加进 @p blocks（已在 @p seen 里的跳过）。
/// 三个来源：用户消息 `modelContext` 里附上的、工具结果 `attachedSkills` 里附上的、
/// `skill.load` 回的全文（换成同一种附上块写法）。落成 artifact 的结果取不到正文，不算。
void collectSkillBlocks(const Agent::Message &message, QList<QPair<QString, QString>> *blocks,
                        QStringList *seen) {
    const auto add = [blocks, seen](const QString &id, const QString &block) {
        if (id.isEmpty() || block.isEmpty() || seen->contains(id)) return;
        seen->append(id);
        blocks->append({id, block});
    };
    if (message.role == Agent::Role::User) {
        for (const auto &block : AgentSkillLibrary::attachedBlocksIn(message.modelContext)) {
            add(block.first, block.second);
        }
        return;
    }
    if (message.role != Agent::Role::Tool) return;
    const QJsonObject body = QJsonDocument::fromJson(message.content.toUtf8()).object();
    for (const auto &block :
         AgentSkillLibrary::attachedBlocksIn(body.value(QStringLiteral("attachedSkills")).toString())) {
        add(block.first, block.second);
    }
    if (AgentToolRegistry::internalName(message.toolName) != QStringLiteral("skill.load")) return;
    const QJsonObject data = body.value(QStringLiteral("data")).toObject();
    const QString text = data.value(QStringLiteral("text")).toString();
    if (!body.value(QStringLiteral("ok")).toBool() || text.isEmpty()) return;
    const QString id = data.value(QStringLiteral("id")).toString();
    add(id, AgentSkillLibrary::attachedBlock(id, data.value(QStringLiteral("version")).toInt(), text));
}

qsizetype coverageIndex(const QList<Agent::Message> &history,
                        const AgentContextCompactor::State &state) {
    if (state.coveredThroughId.isEmpty()) return -1;
    for (qsizetype i = history.size() - 1; i >= 0; --i) {
        if (history.at(i).id == state.coveredThroughId) return i;
    }
    return -1;
}

QString messageLine(const Agent::Message &message, double scale = 1.0) {
    // 逐级收紧时每类消息的字符上限按 scale 缩，最少也留 40 个字符（#502-6）。
    const auto cap = [scale](int chars) { return qMax(40, int(double(chars) * scale)); };
    switch (message.role) {
    case Agent::Role::User: {
        QString line = QStringLiteral("User: ") + capped(message.content, cap(kUserChars));
        // 压缩时只保留序号和规格，不把本地文件名带进摘要。
        int index = 0;
        for (const Agent::Attachment &attachment : message.attachments) {
            ++index;
            line += attachment.isText()
                        ? QStringLiteral("\n[text file #%1 (%2 bytes)]")
                              .arg(index)
                              .arg(attachment.bytes)
                        : QStringLiteral("\n[image #%1 (%2x%3)]")
                              .arg(index)
                              .arg(attachment.width)
                              .arg(attachment.height);
        }
        return line;
    }
    case Agent::Role::Assistant: {
        QString line = QStringLiteral("Assistant: ") + capped(message.content, cap(kAssistantChars));
        for (const Agent::ToolCall &call : message.toolCalls) {
            const QString arguments =
                QString::fromUtf8(QJsonDocument(call.arguments).toJson(QJsonDocument::Compact));
            // 工具名一律用点号形式：模型照抄的下划线写法（`mods_listVersions`）在下一轮
            // 不是合法工具名，摘要里两种写法混着就有人照着写错（#300 第 3 项）。
            line += QStringLiteral("\nTool call %1: %2")
                        .arg(AgentToolRegistry::internalName(call.name), capped(arguments, cap(kArgumentChars)));
        }
        return line;
    }
    case Agent::Role::Tool:
        return QStringLiteral("Tool result (%1): ").arg(
                   AgentToolRegistry::internalName(message.toolName)) +
               capped(message.content, cap(kToolChars));
    case Agent::Role::System:
        break;
    }
    return {};
}

/// 最近一组「assistant 带 tool_calls 且每个调用都有结果」的起点；没有则 -1。
qsizetype lastCompleteGroupStart(const QList<Agent::Message> &history, qsizetype from) {
    QHash<QString, qsizetype> resultAt;
    for (qsizetype i = from; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role == Agent::Role::Tool) resultAt.insert(message.toolCallId, i);
    }
    qsizetype found = -1;
    for (qsizetype i = from; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role != Agent::Role::Assistant || message.toolCalls.isEmpty()) continue;
        bool complete = true;
        for (const Agent::ToolCall &call : message.toolCalls) {
            const auto at = resultAt.constFind(call.id);
            if (call.id.isEmpty() || at == resultAt.constEnd() || *at <= i) {
                complete = false;
                break;
            }
        }
        if (complete) found = i;
    }
    return found;
}

qsizetype lastUserBefore(const QList<Agent::Message> &history, qsizetype before) {
    for (qsizetype i = qMin(before, history.size()) - 1; i >= 0; --i) {
        if (history.at(i).role == Agent::Role::User) return i;
    }
    return -1;
}

}  // namespace

namespace AgentContextCompactor {

int triggerPercent() { return kTriggerPercent; }

int recentUserPercent() { return kRecentUserPercent; }

QJsonObject State::toJson() const {
    QJsonObject object{{QStringLiteral("schema"), 1},
                       {QStringLiteral("summary"), summary},
                       {QStringLiteral("coveredThroughId"), coveredThroughId},
                       {QStringLiteral("compactCount"), compactCount}};
    if (!summarizedAt.isEmpty()) object.insert(QStringLiteral("summarizedAt"), summarizedAt);
    if (!stateBlock.isEmpty()) object.insert(QStringLiteral("stateBlock"), stateBlock);
    if (prefixBudget > 0) object.insert(QStringLiteral("prefixBudget"), prefixBudget);
    return object;
}

State State::fromJson(const QJsonObject &object) {
    State state;
    state.summary = object.value(QStringLiteral("summary")).toString();
    state.coveredThroughId = object.value(QStringLiteral("coveredThroughId")).toString();
    state.compactCount = object.value(QStringLiteral("compactCount")).toInt();
    state.summarizedAt = object.value(QStringLiteral("summarizedAt")).toString();
    state.stateBlock = object.value(QStringLiteral("stateBlock")).toString();
    state.prefixBudget = object.value(QStringLiteral("prefixBudget")).toInt(0);
    return state;
}

QString systemPrompt(QString *problem) {
    const AgentPrompt prompt = AgentPromptLibrary::load(QStringLiteral("compaction"), problem);
    return prompt.text;
}

bool coverageFound(const QList<Agent::Message> &history, const State &state) {
    if (state.coveredThroughId.isEmpty()) return false;
    return coverageIndex(history, state) >= 0;
}

qsizetype retainedStart(const QList<Agent::Message> &history, const State &state) {
    if (state.coveredThroughId.isEmpty()) return 0;
    const qsizetype at = coverageIndex(history, state);
    return at < 0 ? 0 : at + 1;
}

qsizetype compactionStart(const QList<Agent::Message> &history) {
    const qsizetype userAt = lastUserBefore(history, history.size());
    if (userAt < 0) return 0;
    const qsizetype group = lastCompleteGroupStart(history, userAt);
    if (group > userAt) return group;
    return userAt;
}

QList<Agent::Message> requestMessages(const QList<Agent::Message> &history, const State &state,
                                      qsizetype startIndex, int budgetTokens, QString *problem,
                                      const QString &stateBlock) {
    if (problem != nullptr) problem->clear();
    const auto fail = [problem](const QString &text) {
        if (problem != nullptr) *problem = text;
        return QList<Agent::Message>{};
    };
    const qsizetype from = retainedStart(history, state);
    if (startIndex <= from) return fail(QStringLiteral("没有可压缩的早期消息"));  // i18n-ignore
    if (startIndex > history.size()) return fail(QStringLiteral("压缩边界超出历史"));  // i18n-ignore

    // 记录放不下时先把每条消息的字符上限逐级收紧（1/2、1/4、1/10），而不是一超就整轮失败（#502-6）。
    // 收紧到头还放不下才如实失败：宁可停这一轮，也不把整段历史悄悄截掉。
    const int limit = qMax(1, budgetTokens * kTranscriptPercent / 100);
    QString record;
    for (const double scale : {1.0, 0.5, 0.25, 0.1}) {
        QStringList lines;
        // 机器状态块原样带在记录最前面：模型不用自己重推，也不该把它抄进摘要。
        if (!stateBlock.isEmpty()) lines.append(stateBlock);
        if (state.valid()) {
            lines.append(QStringLiteral("Previous hand-off summary:\n") + state.summary);
        }
        for (qsizetype i = from; i < startIndex; ++i) {
            const QString line = messageLine(history.at(i), scale);
            if (!line.isEmpty()) lines.append(line);
        }
        if (lines.isEmpty()) return fail(QStringLiteral("没有可压缩的早期消息"));  // i18n-ignore
        record = lines.join(QStringLiteral("\n\n"));
        if (AgentContextBuilder::estimateTokens(record) <= limit) break;
        record.clear();
    }
    if (record.isEmpty()) {
        return fail(QStringLiteral("早期对话记录放不进压缩请求的输入预算"));  // i18n-ignore
    }

    Agent::Message ask;
    ask.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    ask.role = Agent::Role::User;
    ask.status = Agent::MessageStatus::Complete;
    ask.createdAt = QDateTime::currentDateTimeUtc();
    ask.content = record;
    return {ask};
}

QString summaryFromReply(const QString &replyText) {
    QString text = replyText.trimmed();
    if (text.isEmpty()) return {};
    if (text.startsWith(QStringLiteral("```"))) {
        const qsizetype firstNewline = text.indexOf(QLatin1Char('\n'));
        if (firstNewline > 0) text = text.mid(firstNewline + 1);
        if (text.endsWith(QStringLiteral("```"))) text.chop(3);
        text = text.trimmed();
    }
    return text;
}

Projection project(const QList<Agent::Message> &history, const State &state, int budgetTokens) {
    Projection result;
    if (!state.valid()) {
        result.problem = QStringLiteral("没有可用的摘要");  // i18n-ignore
        return result;
    }
    if (!state.coveredThroughId.isEmpty() && !coverageFound(history, state)) {
        result.problem = QStringLiteral("摘要覆盖点不在历史里");  // i18n-ignore
        return result;
    }
    const qsizetype start = retainedStart(history, state);
    if (start >= history.size()) {
        result.problem = QStringLiteral("摘要覆盖点之后没有可发送的消息");  // i18n-ignore
        return result;
    }

    QList<Agent::Message> window;
    for (qsizetype i = start; i < history.size(); ++i) {
        if (history.at(i).role != Agent::Role::System) window.append(history.at(i));
    }
    if (window.isEmpty()) {
        result.problem = QStringLiteral("摘要覆盖点之后没有可发送的消息");  // i18n-ignore
        return result;
    }

    // 摘要与最近用户原话合计不超过输入预算的 10%；先保证摘要，再尽量补入覆盖点前的用户原话
    // （按从旧到新排列）。前缀发给模型、不显示给用户，固定用英文常量以保持跨语言缓存稳定。
    // 压缩时定下的前缀预算优先（#502-4）：在线校准系数变了也不重新裁前缀，KV 缓存才留得住。
    // 安全阀：系数翻倍以上时当前输入预算缩到原来的几分之一，冻结的前缀不能反过来把整轮顶穿，
    // 超过当前预算的 20% 就改回现算的（这种情况下本来就要重新压缩，前缀缓存作废无所谓）。
    const int computedPrefixBudget = qMax(1, budgetTokens * kRecentUserPercent / 100);
    const int prefixBudget = state.prefixBudget > 0
                                 ? qMin(state.prefixBudget, qMax(computedPrefixBudget, budgetTokens / 5))
                                 : computedPrefixBudget;
    const QString summaryTemplate = QStringLiteral(  // i18n-ignore
        "Summary of the earlier conversation (original messages were compacted):\n%1");  // i18n-ignore
    // 标签和正文之间的空行也算前缀的 token，先扣掉再压摘要。
    const int labelTokens = AgentContextBuilder::estimateTokens(summaryTemplate.arg(QString()));
    // 状态块不截断：它先占额度，摘要与最近原话只能用剩下的；摘要自己另有保底（#502-2）。
    QString prefixText;
    if (!state.stateBlock.isEmpty()) prefixText = state.stateBlock + QStringLiteral("\n\n");
    int used = AgentContextBuilder::estimateTokens(prefixText);
    const int summaryFloor = qMin(kSummaryFloorTokens, qMax(1, prefixBudget - labelTokens - 2));
    prefixText += summaryTemplate.arg(clampToTokens(
        state.summary, qMax(summaryFloor, prefixBudget - used - labelTokens - 2)));
    used = AgentContextBuilder::estimateTokens(prefixText);

    // 窗口从 assistant 开始（一轮中途压缩）时，摘要后补一条用户消息，固定带覆盖点之前的最后一条
    // 用户原话（压缩时定下、不随后续轮次新增用户消息而变），保证两次压缩之间请求开头一致；
    // 这份原话不再重复进「Recent user messages」。
    const qsizetype currentUserAt =
        window.constFirst().role == Agent::Role::User ? -1 : lastUserBefore(history, start);

    QStringList recent;
    for (qsizetype i = start - 1; i >= 0; --i) {
        if (i == currentUserAt) continue;
        const Agent::Message &message = history.at(i);
        if (message.role != Agent::Role::User) continue;
        const QString text = message.content.trimmed();
        if (text.isEmpty()) continue;
        const int cost = AgentContextBuilder::estimateTokens(text);
        if (used + cost > prefixBudget) break;
        recent.prepend(text);
        used += cost;
    }
    if (!recent.isEmpty()) {
        prefixText += QStringLiteral("\n\nRecent user messages (oldest first):\n%1")  // i18n-ignore
                          .arg(recent.join(QStringLiteral("\n---\n")));
    }

    QList<Agent::Message> kept = window;
    if (kept.constFirst().role == Agent::Role::User) {
        // 窗口从用户消息开始（一轮开头压缩）：摘要拼在它前面。
        Agent::Message &head = kept.first();
        head.content = prefixText + QStringLiteral("\n\n") + head.content;
    } else {
        // 压缩发生在两次工具调用之间：窗口从 assistant 开始，摘要前补一条用户消息，
        // 固定附带覆盖点之前的最后一条用户原话，后续轮次不再改变这一条消息。
        Agent::Message head;
        head.id = QStringLiteral("agent-compaction-summary");
        head.role = Agent::Role::User;
        head.status = Agent::MessageStatus::Complete;
        head.content = prefixText;
        if (currentUserAt >= 0) {
            head.content += QStringLiteral("\n\n") + history.at(currentUserAt).content;
            // 本轮首条用户消息的 modelContext 里有自动附上的 skill（#317）：跟着它走，否则
            // 一压缩模型就丢了手册，照着记忆乱做（#317 E7b 评测退步）。
            head.modelContext = history.at(currentUserAt).modelContext;
            // 附件也跟着走：轮中压缩不能把本轮用户消息的截图与文本附件丢掉（#502-6）。
            head.attachments = history.at(currentUserAt).attachments;
        }
        kept.prepend(head);
    }

    // 被摘要掉的那段里附上 / 加载过的 skill 正文原样捡回：只看覆盖点之前的历史，不看窗口里
    // 后来追加的消息，所以两次压缩之间这条前缀不变。第一条消息里已有的 id 不重复带。
    {
        Agent::Message &first = kept.first();
        QStringList seen;
        QList<QPair<QString, QString>> present;
        collectSkillBlocks(first, &present, &seen);
        QList<QPair<QString, QString>> carried;
        for (qsizetype i = 0; i < start; ++i) collectSkillBlocks(history.at(i), &carried, &seen);
        QStringList texts;
        // 捡回的 skill 正文也要有上限（#502-6）：它原先不受任何预算约束，两份 9 KB 的手册就能
        // 把输入预算整个吃掉。整块放进得下的先放；第一块放不下就截断；后面的块留给 skill.load 重载。
        const int skillBudget = qMax(prefixBudget, budgetTokens / 2);
        int carriedTokens = 0;
        for (const auto &block : carried) {
            const int cost = AgentContextBuilder::estimateTokens(block.second);
            if (carriedTokens + cost <= skillBudget) {
                texts.append(block.second);
                carriedTokens += cost;
                continue;
            }
            if (texts.isEmpty()) texts.append(clampToTokens(block.second, skillBudget));
            break;
        }
        if (!texts.isEmpty()) {
            const QString joined = texts.join(QStringLiteral("\n\n"));
            first.modelContext = first.modelContext.isEmpty()
                                     ? joined
                                     : first.modelContext + QStringLiteral("\n\n") + joined;
        }
    }

    // 不配对收尾：没有结果的 tool_calls 去掉调用（保留正文），没有声明的 tool 结果丢掉。
    result.messages = AgentContextBuilder::pairToolMessages(kept);
    return result;
}

QStringList skillIdsInContext(const QList<Agent::Message> &history) {
    QStringList seen;
    QList<QPair<QString, QString>> blocks;
    for (const Agent::Message &message : history) collectSkillBlocks(message, &blocks, &seen);
    return seen;
}

}  // namespace AgentContextCompactor
