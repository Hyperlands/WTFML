/**
 * @file AgentLoop.cpp
 * @brief 无工具对话循环（见 .hpp 的重试/取消边界）。
 */

#include "AgentLoop.hpp"

#include "AgentProviderAdapters.hpp"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <utility>

namespace {

bool hasTrailingUserMessage(const QList<Agent::Message> &history) {
    for (auto it = history.crbegin(); it != history.crend(); ++it) {
        if (it->role == Agent::Role::System) continue;
        return it->role == Agent::Role::User;
    }
    return false;
}

}  // namespace

AgentLoop::AgentLoop(AgentModelClient *client, QObject *parent)
    : QObject(parent) {
    setClient(client);
}

void AgentLoop::setClient(AgentModelClient *client) {
    if (client == m_client) return;
    if (m_client != nullptr) disconnect(m_client, nullptr, this, nullptr);
    m_client = client;
    if (m_client != nullptr) {
        connect(m_client, &AgentModelClient::textDelta, this,
                [this](const QString &requestId, const QString &text) {
                    if (requestId != m_requestId || m_state != State::Requesting) return;
                    m_assistant.content += text;
                    emit assistantUpdated(m_assistant);
                });
        connect(m_client, &AgentModelClient::reasoningDelta, this,
                [this](const QString &requestId, const QString &text) {
                    if (requestId != m_requestId || m_state != State::Requesting) return;
                    m_assistant.reasoning += text;
                    emit assistantUpdated(m_assistant);
                });
        connect(m_client, &AgentModelClient::finished, this,
                [this](const QString &requestId, const Agent::ModelReply &reply) {
                    handleFinished(requestId, reply);
                });
        connect(m_client, &AgentModelClient::failed, this,
                [this](const QString &requestId, const Agent::Error &error) {
                    handleFailed(requestId, error);
                });
        connect(m_client, &AgentModelClient::requestUsageRecorded,
                this, &AgentLoop::requestUsageRecorded);
        connect(m_client, &AgentModelClient::streamUsageUnsupported,
                this, &AgentLoop::streamUsageUnsupported);
    }
}

void AgentLoop::setConfig(const Config &config) {
    if (!m_config.sessionId.isEmpty() && config.sessionId != m_config.sessionId) {
        m_compaction = {};
        m_compactionStart = 0;
    }
    if (config.profile.id != m_config.profile.id ||
        config.profile.baseUrl != m_config.profile.baseUrl ||
        config.profile.model != m_config.profile.model) {
        // 换了端点或模型：之前那几次的比值是别家的，不拿来校正这一家。
        m_estimateRatios.clear();
        m_outputOverride = 0;
    }
    m_config = config;
}

double AgentLoop::estimateCalibration() const {
    double worst = 1.0;
    for (const double ratio : m_estimateRatios) worst = qMax(worst, ratio);
    return qMin(worst, 4.0);
}

int AgentLoop::toolResultTokenCap(int contextWindow, int maxOutput) {
    const int budget = AgentContextBuilder::budgetFor(contextWindow, maxOutput);
    return qBound(2000, budget / 8, 12000);
}

void AgentLoop::setToolEngine(AgentToolEngine *engine) {
    m_toolEngine = engine;
    if (m_toolEngine != nullptr) {
        m_toolEngine->setCompletionSink(
            [this](const Agent::ToolCall &call, const AgentToolResult &result) {
                onAsyncToolDone(call, result);
            });
    }
}

void AgentLoop::setHistory(const QList<Agent::Message> &history) {
    // 补齐缺席的工具结果，跟 `AgentContextBuilder::pairToolMessages()` 同一种划批：
    // 「一条 Assistant(tool_calls) + 紧跟的连续 Tool 段」才算一批。旧会话里某个调用没留下结果时
    // 补一条错误结果（不推断真实结果），而不是把调用剪掉 —— 两边一个补一个剪，模型看到的
    // 历史形状会不一样（#293-4）。
    m_history.clear();
    m_history.reserve(history.size());
    for (qsizetype i = 0; i < history.size(); ++i) {
        const Agent::Message &message = history.at(i);
        if (message.role == Agent::Role::Tool) continue;  // 位置不对的结果：下一轮由配对清洗丢掉
        m_history.append(message);
        if (message.role != Agent::Role::Assistant || message.toolCalls.isEmpty()) continue;
        QSet<QString> answered;
        while (i + 1 < history.size() && history.at(i + 1).role == Agent::Role::Tool) {
            const Agent::Message &tool = history.at(i + 1);
            ++i;
            if (tool.toolCallId.isEmpty() || answered.contains(tool.toolCallId)) continue;
            answered.insert(tool.toolCallId);
            m_history.append(tool);
        }
        for (const Agent::ToolCall &call : std::as_const(message.toolCalls)) {
            if (call.id.isEmpty() || answered.contains(call.id)) continue;
            answered.insert(call.id);
            Agent::Message missing;
            missing.id = QStringLiteral("missing-result:") + call.id;
            missing.role = Agent::Role::Tool;
            missing.status = Agent::MessageStatus::Error;
            missing.toolCallId = call.id;
            missing.toolName = call.name;
            missing.content = QStringLiteral(R"({"ok":false,"summary":"Tool result unavailable in saved history."})");
            m_history.append(missing);
        }
    }
}

void AgentLoop::setRetryDelaysForTest(const QList<int> &delays) {
    m_config.retryDelaysMs = delays;
}

bool AgentLoop::busy() const {
    return m_state == State::Preparing || m_state == State::Compacting ||
           m_state == State::Requesting || m_state == State::AwaitingApproval ||
           m_state == State::ExecutingTool;
}

QString AgentLoop::stateName(State state) {
    switch (state) {
    case State::Idle: return QStringLiteral("idle");
    case State::Preparing: return QStringLiteral("preparing");
    case State::Compacting: return QStringLiteral("compacting");
    case State::Requesting: return QStringLiteral("requesting");
    case State::AwaitingApproval: return QStringLiteral("awaiting-approval");
    case State::ExecutingTool: return QStringLiteral("executing-tool");
    case State::Completed: return QStringLiteral("completed");
    case State::Failed: return QStringLiteral("failed");
    case State::Cancelled: return QStringLiteral("cancelled");
    }
    return QStringLiteral("idle");
}

void AgentLoop::setState(State state) {
    if (m_state == state) return;
    m_state = state;
    emit stateChanged(state);
}

Agent::Error AgentLoop::configurationError() const {
    Agent::Error error;
    error.kind = Agent::ErrorKind::NoConfiguration;
    if (m_client == nullptr) {
        error.message = tr("模型客户端未就绪。");
        return error;
    }
    QString problem;
    if (!AgentProviderAdapters::validateProfile(m_config.profile, &problem)) {
        error.message = problem;
        return error;
    }
    if (m_config.apiKey.isEmpty() && m_config.profile.authMode != QLatin1String("none")) {
        error.message = tr("无可用 API Key，需先在设置中配置。");
        return error;
    }
    return {};
}

void AgentLoop::start() {
    if (busy()) return;
    if (!hasTrailingUserMessage(m_history)) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::NoConfiguration;
        error.message = tr("无可用用户消息。");
        emit turnFailed(error);
        return;
    }
    m_generation += 1;
    m_retryAttempt = 0;
    m_toolSteps = 0;
    m_nextToolCall = 0;
    m_toolQueue.clear();
    m_recentResults.clear();
    m_reusedToolRounds = 0;
    m_invokedToolThisRound = false;
    m_approvalId.clear();
    m_cancelled = false;
    m_lastError = {};
    m_overflowCompactions = 0;
    m_compactionStart = 0;
    m_assistant = {};
    m_assistantAppended = false;
    m_lastRawEstimate = 0;
    m_lastEstimate = 0;
    m_outputOverride = 0;
    m_lengthRetries = 0;
    beginRequest(false);
}

void AgentLoop::retry() {
    if (busy()) return;
    if (!m_history.isEmpty() && m_history.constLast().role == Agent::Role::Assistant) {
        m_history.removeLast();
    }
    if (!hasTrailingUserMessage(m_history)) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::NoConfiguration;
        error.message = tr("无可用重发用户消息。");
        emit turnFailed(error);
        return;
    }
    m_generation += 1;
    m_retryAttempt = 0;
    m_toolSteps = 0;
    m_nextToolCall = 0;
    m_toolQueue.clear();
    m_recentResults.clear();
    m_reusedToolRounds = 0;
    m_invokedToolThisRound = false;
    m_approvalId.clear();
    m_cancelled = false;
    m_lastError = {};
    m_overflowCompactions = 0;
    m_compactionStart = 0;
    m_assistant = {};
    m_assistantAppended = false;
    m_lastRawEstimate = 0;
    m_lastEstimate = 0;
    m_outputOverride = 0;
    m_lengthRetries = 0;
    beginRequest(false);
}

QJsonArray AgentLoop::requestTools() {
    if (m_toolEngine == nullptr) return {};
    // 主入口的白名单本来就是全量，不再有「只给评测用的全量下发」这条路（#209）。
    const auto candidates = m_toolEngine->schemas();
    const auto nameOf = [](const QJsonValue &tool) {
        return tool.toObject().value(QStringLiteral("function")).toObject()
                   .value(QStringLiteral("name")).toString();
    };
    QList<QPair<QString, QJsonValue>> ordered;
    ordered.reserve(candidates.size());
    for (const auto &tool : candidates) ordered.append({nameOf(tool), tool});
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto &left, const auto &right) {
        constexpr auto mcp = QLatin1String("mcp__");
        const bool leftMcp = left.first.startsWith(mcp);
        const bool rightMcp = right.first.startsWith(mcp);
        if (leftMcp != rightMcp) return !leftMcp;
        return left.first < right.first;
    });

    const auto &profile = m_config.profile;
    const QStringList key{m_config.sessionId, profile.id, profile.baseUrl, profile.model};
    QHash<QString, QJsonValue> live;
    for (const auto &[name, tool] : std::as_const(ordered)) {
        if (!name.isEmpty() && !live.contains(name)) live.insert(name, tool);
    }
    QJsonArray tools;
    QStringList order;
    const auto append = [&](const QString &name) {
        const auto available = live.constFind(name);
        if (available == live.cend()) return;
        order.append(name);
        tools.append(*available);
        live.erase(available);
    };
    // 会话内已有工具保持位置、新发现的追加；与是否下发全量无关。
    const bool reuseOrder = !m_config.sessionId.isEmpty();
    if (reuseOrder) {
        for (const QString &name : m_toolInventories.value(key)) append(name);
    }
    for (const auto &entry : std::as_const(ordered)) append(entry.first);
    if (reuseOrder) m_toolInventories.insert(key, order);
    return tools;
}

void AgentLoop::startCompaction() {
    QString problem;
    const QString prompt = AgentContextCompactor::systemPrompt(&problem);
    const int budget = AgentContextBuilder::budgetFor(m_config.profile.contextWindow,
                                                      m_config.profile.maxOutput);
    qsizetype start = 0;
    QList<Agent::Message> ask;
    if (problem.isEmpty()) {
        start = AgentContextCompactor::compactionStart(m_history);
        if (start > 0) {
            ask = AgentContextCompactor::requestMessages(m_history, m_compaction, start, budget,
                                                         &problem);
        } else {
            problem = QStringLiteral("没有可压缩的早期消息");  // i18n-ignore
        }
    }
    if (!problem.isEmpty() || ask.isEmpty()) {
        failContextSize();
        return;
    }

    Agent::ModelRequest request;
    request.requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.baseUrl = m_config.profile.baseUrl;
    request.model = m_config.profile.model;
    request.profileId = m_config.profile.id;
    request.sessionId = m_config.sessionId;
    request.apiKey = m_config.apiKey;
    request.messages = ask;
    request.systemPrompt = prompt;
    request.contextWindow = m_config.profile.contextWindow;
    request.maxOutput = AgentContextBuilder::reservedOutputTokens(
        m_config.profile.contextWindow, m_config.profile.maxOutput);
    request.temperature = m_config.profile.temperature;
    request.timeoutSec = m_config.profile.timeoutSec;
    request.authMode = m_config.profile.authMode;
    request.stream = m_config.profile.stream;
    request.maxTokensField = m_config.profile.maxTokensField;
    request.systemRole = m_config.profile.systemRole;
    request.reasoningEcho = m_config.profile.reasoningEcho;
    request.sendTemperature = m_config.profile.sendTemperature;
    request.sendToolChoice = false;
    request.streamUsageUnsupported = m_config.profile.streamUsageUnsupported;
    request.purpose = QStringLiteral("compaction");
    m_compactionStart = start;
    m_compactRequestId = request.requestId;
    setState(State::Compacting);
    if (m_client == nullptr) {
        failContextSize();
        return;
    }
    m_client->start(request);
}

void AgentLoop::finishCompaction(const QString &replyText) {
    const QString text = AgentContextCompactor::summaryFromReply(replyText);
    if (text.isEmpty()) {
        failContextSize();
        return;
    }
    m_compaction.summary = text;
    m_compaction.coveredThroughId =
        m_compactionStart > 0 ? m_history.at(m_compactionStart - 1).id : QString();
    m_compaction.compactCount += 1;
    m_compaction.summarizedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    m_compactionStart = 0;
    emit compacted(m_compaction);
    // 压缩完继续本轮：重新组请求，这次用摘要替换掉早先历史。
    m_retryAttempt = 0;
    beginRequest(false);
}

void AgentLoop::failContextSize() {
    Agent::Error error;
    error.kind = Agent::ErrorKind::ContextOverflow;
    error.message = tr("上下文已超出模型上限，请新建会话。");
    deliverFailure(error);
}

void AgentLoop::beginRequest(bool isRetry) {
    Q_UNUSED(isRetry);
    const Agent::Error configuration = configurationError();
    if (!configuration.isEmpty()) {
        deliverFailure(configuration);
        return;
    }
    const int generation = m_generation;
    setState(State::Preparing);
    if (m_generation != generation || m_state != State::Preparing) return;
    const QString systemPrompt = m_config.systemPrompt;
    const QJsonArray tools = requestTools();
    const QString sessionId = m_config.sessionId;
    const bool echoReasoning = m_config.profile.reasoningEcho == QLatin1String("send-back");
    // 回复被截断后的重发用翻倍后的单次输出上限：预算也跟着按它算。
    const int maxOutput = m_outputOverride > 0 ? m_outputOverride : m_config.profile.maxOutput;

    // 摘要生效后，发给模型的是「摘要 + 覆盖点之后的原始消息」；覆盖点对不上就丢掉摘要。
    QList<Agent::Message> outgoing = m_history;
    if (m_compaction.valid()) {
        if (!AgentContextCompactor::coverageFound(m_history, m_compaction)) {
            m_compaction = {};
        } else {
            const int inputBudget = AgentContextBuilder::budgetFor(
                m_config.profile.contextWindow, maxOutput);
            const auto projection =
                AgentContextCompactor::project(m_history, m_compaction, inputBudget);
            if (!projection.problem.isEmpty()) {
                failContextSize();
                return;
            }
            outgoing = projection.messages;
        }
    }

    AgentContextReport report;
    const QList<Agent::Message> context = AgentContextBuilder::build(
        outgoing, systemPrompt, m_config.profile.contextWindow, maxOutput,
        &report, tools, echoReasoning, estimateCalibration());
    m_lastRawEstimate = report.rawEstimatedTokens;
    m_lastEstimate = report.estimatedTokens;

    // 发送前估算达到输入预算的 85%：先压缩再发。还要有更早的消息可压，否则说明当前这一轮
    // 自己就放不下，交给下面的 overBudget 判断。
    // 摘要覆盖点之后的消息不能压第二次：再压也只会得到同一段边界，直接按预算判断发不发。
    const qsizetype retained =
        AgentContextCompactor::retainedStart(m_history, m_compaction);
    const qsizetype compactionStart = AgentContextCompactor::compactionStart(m_history);
    if (compactionStart > retained && report.budgetTokens > 0 &&
        qint64(report.estimatedTokens) * 100 >=
            qint64(report.budgetTokens) * AgentContextCompactor::triggerPercent()) {
        startCompaction();
        return;
    }
    if (report.overBudget) {
        failContextSize();
        return;
    }
    emit contextBudgetUpdated(report.usedPercent, report.estimatedTokens);
    if (m_generation != generation || m_state != State::Preparing) return;
    if (m_assistant.id.isEmpty() || m_assistant.status != Agent::MessageStatus::Streaming) {
        m_assistant = {};
        m_assistant.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        m_assistant.role = Agent::Role::Assistant;
        m_assistant.status = Agent::MessageStatus::Streaming;
        m_assistant.createdAt = QDateTime::currentDateTimeUtc();
        m_assistantAppended = false;
    }
    Agent::ModelRequest request;
    request.requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.baseUrl = m_config.profile.baseUrl;
    request.model = m_config.profile.model;
    request.profileId = m_config.profile.id;
    request.streamUsageUnsupported = m_config.profile.streamUsageUnsupported;
    request.sessionId = sessionId;
    request.apiKey = m_config.apiKey;
    request.messages = context;
    request.systemPrompt = systemPrompt;
    request.commonPromptLength = m_config.commonPromptLength;
    request.contextWindow = m_config.profile.contextWindow;
    // 请求的输出上限还受本轮输入长度约束，避免输入与声明的输出之和超过模型窗口。
    request.maxOutput = qMin(maxOutput, m_config.profile.contextWindow - report.estimatedTokens - 512);
    request.temperature = m_config.profile.temperature;
    request.timeoutSec = m_config.profile.timeoutSec;
    request.authMode = m_config.profile.authMode;
    request.stream = m_config.profile.stream;
    request.maxTokensField = m_config.profile.maxTokensField;
    request.systemRole = m_config.profile.systemRole;
    request.reasoningEcho = m_config.profile.reasoningEcho;
    request.sendTemperature = m_config.profile.sendTemperature;
    request.sendToolChoice = m_config.profile.sendToolChoice;
    request.tools = tools;
    request.purpose = QStringLiteral("chat");
    m_requestId = request.requestId;
    setState(State::Requesting);
    if (m_requestId != request.requestId || m_state != State::Requesting) return;
    emit assistantUpdated(m_assistant);
    if (m_requestId == request.requestId && m_state == State::Requesting && m_client != nullptr) {
        m_client->start(request);
    }
}

void AgentLoop::handleFinished(const QString &requestId, const Agent::ModelReply &reply) {
    // 压缩请求有自己的 id：它不算一轮对话的回复，只用来取摘要。
    if (!m_compactRequestId.isEmpty() && requestId == m_compactRequestId) {
        m_compactRequestId.clear();
        if (m_state != State::Compacting) return;
        finishCompaction(reply.message.content);
        return;
    }
    if (requestId != m_requestId || m_state != State::Requesting) return;
    m_requestId.clear();
    // 在线校准：服务端回报的真实输入 token 与本机估算的比值，记最近几次里最坏的那一个。
    // 压缩请求不走这里（它有自己的 id），不参与校准。
    const int sentEstimate = m_lastEstimate;
    if (reply.usage.promptTokens > 0 && m_lastRawEstimate > 0) {
        m_estimateRatios.append(double(reply.usage.promptTokens) / double(m_lastRawEstimate));
        while (m_estimateRatios.size() > kEstimateRatioWindow) m_estimateRatios.removeFirst();
    }
    m_lastRawEstimate = 0;
    m_lastEstimate = 0;
    // 回复撞到单次输出上限（finish_reason=length）：把上限翻倍重发一次。翻倍后装不下这一发
    // （或者会触发压缩）就不重发，照收已到的部分并告诉控制器这一轮被截断。
    const bool truncated = reply.finishReason == QLatin1String("length");
    if (truncated && m_lengthRetries < 1) {
        const int raised = (m_outputOverride > 0 ? m_outputOverride : m_config.profile.maxOutput) * 2;
        const int budget = AgentContextBuilder::budgetFor(m_config.profile.contextWindow, raised);
        const int availableOutput = m_config.profile.contextWindow - sentEstimate - 512;
        if (availableOutput > m_config.profile.maxOutput &&
            raised < m_config.profile.contextWindow && budget > 0 && sentEstimate > 0 &&
            qint64(sentEstimate) * 100 < qint64(budget) * AgentContextCompactor::triggerPercent()) {
            ++m_lengthRetries;
            m_outputOverride = raised;
            m_assistant.content.clear();
            m_assistant.reasoning.clear();
            m_assistant.toolCalls.clear();
            emit assistantUpdated(m_assistant);
            beginRequest(false);
            return;
        }
    }
    if (!reply.message.content.isEmpty()) m_assistant.content = reply.message.content;
    if (!reply.message.reasoning.isEmpty()) m_assistant.reasoning = reply.message.reasoning;
    if (!reply.message.toolCalls.isEmpty()) m_assistant.toolCalls = reply.message.toolCalls;
    m_assistant.status = Agent::MessageStatus::Complete;
    m_assistant.errorText.clear();
    m_assistant.errorKind = Agent::ErrorKind::None;
    appendAssistantToHistory();
    emit assistantUpdated(m_assistant);
    emit messageAdded(m_assistant);
    if (truncated) {
        // 截断时 tool_calls 的参数可能只到一半：不执行，逐条回一个错误结果，模型下一轮自己重发。
        if (!m_assistant.toolCalls.isEmpty()) {
            closePendingToolCalls(tr("回复被单次输出上限截断，工具参数可能不完整。"));
        }
        emit replyTruncated(m_assistant);
        setState(State::Completed);
        emit turnFinished(m_assistant);
        return;
    }
    if (!m_assistant.toolCalls.isEmpty()) {
        m_toolQueue = m_assistant.toolCalls;
        m_nextToolCall = 0;
        m_batchResults.clear();  // 新的一批：同参重复只在这一批里复用
        // 引擎那边也有自己的同批复用表（执行控制器按 epoch 记），一并让它换代。
        if (m_toolEngine != nullptr) m_toolEngine->beginToolBatch();
        processToolCalls();
        return;
    }
    setState(State::Completed);
    emit turnFinished(m_assistant);
}

void AgentLoop::handleFailed(const QString &requestId, const Agent::Error &error) {
    if (!m_compactRequestId.isEmpty() && requestId == m_compactRequestId) {
        m_compactRequestId.clear();
        m_compactionStart = 0;
        if (m_state != State::Compacting) return;
        if (error.kind == Agent::ErrorKind::Cancelled) {
            setState(State::Cancelled);
            emit turnFinished(m_assistant);
            return;
        }
        if (error.kind == Agent::ErrorKind::ContextOverflow) {
            failContextSize();
            return;
        }
        // 429、5xx、超时等非上下文超长错误按原分类报出，保留重试入口。
        deliverFailure(error);
        return;
    }
    if (requestId != m_requestId || m_state != State::Requesting) return;
    m_requestId.clear();
    m_lastError = error;
    if (error.kind == Agent::ErrorKind::Cancelled) {
        m_assistant.status = Agent::MessageStatus::Interrupted;
        closePendingToolCalls(error.message);
        appendAssistantToHistory();
        setState(State::Cancelled);
        emit assistantUpdated(m_assistant);
        emit turnFinished(m_assistant);
        return;
    }
    // 端点说上下文超长：还没压过就先压一次再重试（每次请求最多一次）。
    if (error.kind == Agent::ErrorKind::ContextOverflow && m_overflowCompactions < 1) {
        m_overflowCompactions += 1;
        m_assistant.content.clear();
        m_assistant.reasoning.clear();
        m_assistant.toolCalls.clear();
        emit assistantUpdated(m_assistant);
        startCompaction();
        return;
    }
    // 首字节前可重试；已经有文本就不自动重发（避免重复计费/拼接错乱）。
    const bool noContent = m_assistant.content.isEmpty() && m_assistant.reasoning.isEmpty();
    if (error.retryable && noContent && m_retryAttempt < m_config.maxRetry) {
        const int index = qMin(m_retryAttempt, m_config.retryDelaysMs.size() - 1);
        int delay = index >= 0 ? m_config.retryDelaysMs.at(index) : 0;
        if (error.retryAfterSec >= 0) {
            delay = qMax(delay, qBound(0, error.retryAfterSec, 60) * 1000);
        }
        m_retryAttempt += 1;
        setState(State::Preparing);
        const int generation = m_generation;
        QTimer::singleShot(qMax(0, delay), this, [this, generation] {
            if (generation != m_generation || m_state != State::Preparing) return;
            beginRequest(true);
        });
        return;
    }
    if (noContent) {
        m_assistant.status = Agent::MessageStatus::Error;
    } else {
        m_assistant.status = Agent::MessageStatus::Interrupted;
    }
    m_assistant.errorText = error.message;
    m_assistant.errorKind = error.kind;
    // 取消/中断时模型已经发出去的 tool_calls 也得补齐，否则下一条消息带出去的就是
    // 一段对不上 tool_call_id 的历史（服务端会整轮拒绕）。
    closePendingToolCalls(error.message);
    appendAssistantToHistory();
    setState(State::Failed);
    emit assistantUpdated(m_assistant);
    emit turnFinished(m_assistant);
    emit turnFailed(error);
}

void AgentLoop::deliverFailure(const Agent::Error &error) {
    m_lastError = error;
    // 先把这一条 assistant 里已经发出去、还没拿到结果的工具调用补齐：
    // 直接清掉 m_assistant 会把它们变成“没有 response 的 tool_call_id”。
    closePendingToolCalls(error.message);
    m_assistantAppended = false;
    m_assistant = {};
    m_assistant.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_assistant.role = Agent::Role::Assistant;
    m_assistant.status = Agent::MessageStatus::Error;
    m_assistant.errorText = error.message;
    m_assistant.errorKind = error.kind;
    m_assistant.createdAt = QDateTime::currentDateTimeUtc();
    appendAssistantToHistory();
    setState(State::Failed);
    emit assistantUpdated(m_assistant);
    emit turnFinished(m_assistant);
    emit turnFailed(error);
}

void AgentLoop::closePendingToolCalls(const QString &reason, const QString &interruptedId) {
    if (m_assistant.toolCalls.isEmpty() || !m_assistantAppended) return;
    QSet<QString> answered;
    bool ownedBatch = false;
    for (auto it = m_history.crbegin(); it != m_history.crend(); ++it) {
        if (it->role == Agent::Role::System) continue;
        if (it->role == Agent::Role::Tool) {
            answered.insert(it->toolCallId);
            continue;
        }
        ownedBatch = it->role == Agent::Role::Assistant && it->id == m_assistant.id;
        break;
    }
    if (!ownedBatch) return;
    for (const Agent::ToolCall &call : std::as_const(m_assistant.toolCalls)) {
        if (call.id.isEmpty() || answered.contains(call.id)) continue;
        answered.insert(call.id);
        Agent::Message toolMessage;
        toolMessage.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        toolMessage.role = Agent::Role::Tool;
        toolMessage.toolCallId = call.id;
        toolMessage.toolName = call.name;
        toolMessage.status = Agent::MessageStatus::Error;
        toolMessage.errorKind = Agent::ErrorKind::Cancelled;
        const bool interrupted = call.id == interruptedId;
        toolMessage.errorText = interrupted ? tr("工具调用已中断。")
                               : reason.isEmpty() ? tr("本轮已结束，该调用未执行。")
                                                  : reason.left(300);
        toolMessage.createdAt = QDateTime::currentDateTimeUtc();
        const QJsonObject body{
            {QStringLiteral("ok"), false},
            {QStringLiteral("summary"), toolMessage.errorText},
            {QStringLiteral("data"),
             QJsonObject{{interrupted ? QStringLiteral("interrupted")
                                      : QStringLiteral("notExecuted"), true}}}};
        toolMessage.content = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
        m_history.append(toolMessage);
        emit messageAdded(toolMessage);
    }
}

void AgentLoop::appendAssistantToHistory() {
    if (m_assistant.id.isEmpty() || m_assistantAppended) return;
    m_history.append(m_assistant);
    m_assistantAppended = true;
}

void AgentLoop::setSessionToolCalls(int used) { m_sessionToolCalls = qMax(0, used); }

void AgentLoop::processToolCalls() {
    while (m_nextToolCall < m_toolQueue.size()) {
        if (m_config.maxSessionToolCalls > 0 &&
            m_sessionToolCalls >= m_config.maxSessionToolCalls) {
            Agent::Error error;
            error.kind = Agent::ErrorKind::ToolError;
            error.message = tr("本会话的工具调用已达上限（%1 次）。需要继续排查时开一个新会话。")
                                .arg(m_config.maxSessionToolCalls);
            m_toolQueue.clear();
            m_nextToolCall = 0;
            deliverFailure(error);
            return;
        }
        const Agent::ToolCall call = m_toolQueue.at(m_nextToolCall);
        const bool reusable = canReuseResult(call);
        if (reusable && m_toolEngine != nullptr && m_toolEngine->allowsResultReuse(call) &&
            (reuseRepeatedResult(call) || reuseBatchResult(call))) {
            ++m_nextToolCall;
            continue;
        }
        if (!reusable) {
            // 写一类工具：最近调用窗口与同一批的复用表都作废 —— 「读→写→读」里的第二次读
            // 不能拿到写之前的旧内容（#294-1）。
            m_recentResults.clear();
            m_batchResults.clear();
        }
        emit toolCallStarted(call);
        if (m_toolEngine == nullptr) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::Error;
            result.summary = tr("工具未注册。");
            result.error.kind = Agent::ErrorKind::ToolError;
            result.error.message = result.summary;
            handleToolOutcome(call, result);
            ++m_nextToolCall;
            continue;
        }
        setState(State::ExecutingTool);
        const AgentToolResult result = m_toolEngine->invoke(call);
        if (result.status == AgentToolResult::Status::Pending) {
            // 异步工具（MCP）：等它自己回来，不推进 m_nextToolCall。
            m_asyncPending = true;
            m_asyncGeneration = m_generation;
            return;
        }
        if (result.status == AgentToolResult::Status::ApprovalRequired) {
            m_pendingCall = call;
            m_approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
            setState(State::AwaitingApproval);
            emit approvalRequested(m_approvalId, call, result.approval);
            return;
        }
        handleToolOutcome(call, result);
        ++m_nextToolCall;
    }
    m_toolQueue.clear();
    m_nextToolCall = 0;
    m_reusedToolRounds = m_invokedToolThisRound ? 0 : m_reusedToolRounds + 1;
    m_invokedToolThisRound = false;
    if (m_reusedToolRounds >= kRepeatReuseWindow) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("智能体因重复调用已停止。可基于现有结果继续提问。");
        deliverFailure(error);
        return;
    }
    m_toolSteps += 1;
    if (m_config.maxToolSteps > 0 && m_toolSteps > m_config.maxToolSteps) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("超过最大工具步数，已停止。");
        deliverFailure(error);
        return;
    }
    setState(State::Preparing);
    beginRequest(false);
}

void AgentLoop::handleToolOutcome(const Agent::ToolCall &call, const AgentToolResult &result,
                                  bool recordForReuse) {
    if (!result.data.value(QStringLiteral("reusedRepeat")).toBool()) m_invokedToolThisRound = true;
    Agent::Message toolMessage;
    toolMessage.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    toolMessage.role = Agent::Role::Tool;
    toolMessage.toolCallId = call.id;
    toolMessage.toolName = call.name;
    toolMessage.status = result.status == AgentToolResult::Status::Ok
                             ? Agent::MessageStatus::Complete
                             : Agent::MessageStatus::Error;
    toolMessage.errorText = result.error.message;
    toolMessage.errorKind = result.error.kind;
    toolMessage.createdAt = QDateTime::currentDateTimeUtc();
    QJsonObject body{{QStringLiteral("ok"), result.status == AgentToolResult::Status::Ok},
                     {QStringLiteral("summary"), result.summary},
                     {QStringLiteral("data"), result.data}};
    if (!result.error.isEmpty()) body.insert(QStringLiteral("error"), result.error.toJson());
    QString content = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
    // 超限：整份落成模型可读 artifact，上下文里只留摘要与引用，模型用 `artifact_read` 分页取。
    // 落不成（没接 sink、没会话、配额满）就照原样发：宁可大一点，也不把结果弄丢。
    const int cap = toolResultTokenCap(m_config.profile.contextWindow, m_config.profile.maxOutput);
    if (m_resultArtifactSink && AgentContextBuilder::estimateTokens(content) > cap) {
        const QString artifactId = m_resultArtifactSink(call.name, content);
        if (!artifactId.isEmpty()) {
            const QJsonObject pointer{
                {QStringLiteral("artifactId"), artifactId},
                {QStringLiteral("chars"), content.size()},
                {QStringLiteral("estimatedTokens"), AgentContextBuilder::estimateTokens(content)},
                {QStringLiteral("hint"), QStringLiteral("结果超过单次上限，整份存成模型可读 artifact：用 %1 按 offset / length 分页读。")  // i18n-ignore
                                  .arg(AgentToolRegistry::wireName(QStringLiteral("artifact.read")))}};
            body = QJsonObject{{QStringLiteral("ok"), result.status == AgentToolResult::Status::Ok},
                               {QStringLiteral("summary"), result.summary},
                               {QStringLiteral("data"), pointer},
                               {QStringLiteral("truncated"), true}};
            if (!result.error.isEmpty()) body.insert(QStringLiteral("error"), result.error.toJson());
            content = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
        }
    }
    toolMessage.content = content;
    m_history.append(toolMessage);
    m_sessionToolCalls += 1;
    // 复用来的那一份不再写回两张表：否则下次复用会拿带着「已复用」前缀的摘要再叠一层（#294-1）。
    if (recordForReuse && canReuseResult(call)) {
        m_batchResults.insert(callSignature(call), result);
        m_recentResults.append({callSignature(call), result});
        while (m_recentResults.size() > kRepeatReuseWindow) m_recentResults.removeFirst();
    } else if (!canReuseResult(call)) {
        m_recentResults.clear();
        m_batchResults.clear();
    }
    emit messageAdded(toolMessage);
    emit toolCallFinished(call, result);
}

bool AgentLoop::canReuseResult(const Agent::ToolCall &call) {
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    // 联网读（`mods.listVersions` 这类平台查询）同样值得去重：一轮里同参数问五次不划算。
    return !spec.name.isEmpty() &&
           (spec.risk == AgentRisk::ReadOnly || spec.risk == AgentRisk::NetworkRead) &&
           !name.startsWith(QStringLiteral("workflow.")) &&
           name != QStringLiteral("launcher.openPage") && name != QStringLiteral("upgrade.openWizard");
}

QString AgentLoop::callSignature(const Agent::ToolCall &call) {
    // 参数按键排序后序列化：同一份参数换一个键顺序不算「不同调用」。
    QJsonObject sorted;
    const QStringList keys = call.arguments.keys();
    QStringList ordered = keys;
    ordered.sort();
    for (const QString &key : std::as_const(ordered)) sorted.insert(key, call.arguments.value(key));
    return AgentToolRegistry::internalName(call.name) + QLatin1Char('\n') +
           QString::fromUtf8(QJsonDocument(sorted).toJson(QJsonDocument::Compact));
}

bool AgentLoop::reuseRepeatedResult(const Agent::ToolCall &call) {
    const QString signature = callSignature(call);
    for (auto entry = m_recentResults.crbegin(); entry != m_recentResults.crend(); ++entry) {
        if (entry->first != signature) continue;
        if (entry->second.status != AgentToolResult::Status::Ok) return false;
        AgentToolResult reused = entry->second;
        // 两张表里存的一律是**原样**结果（只有 `recordForReuse` 那一发会写进去），所以这句
        // 说明不会随「复用再被复用」一层层往上叠（#294-1）。
        reused.summary = tr("与上一次调用参数相同，已复用上次结果（没有重新执行）。") +
                         (reused.summary.isEmpty() ? QString() : QLatin1Char('\n') + reused.summary);
        reused.data.insert(QStringLiteral("reusedRepeat"), true);
        handleToolOutcome(call, reused, false);  // 复用的不再入窗口，否则会无限续期
        return true;
    }
    return false;
}

bool AgentLoop::reuseBatchResult(const Agent::ToolCall &call) {
    const auto found = m_batchResults.constFind(callSignature(call));
    if (found == m_batchResults.constEnd()) return false;
    AgentToolResult reused = found.value();
    reused.summary = tr("与本轮上一次调用参数相同，已复用上次结果（没有重新执行）。") +
                     (reused.summary.isEmpty() ? QString() : QLatin1Char('\n') + reused.summary);
    reused.data.insert(QStringLiteral("reusedRepeat"), true);
    handleToolOutcome(call, reused, false);
    return true;
}

void AgentLoop::resolveSessionApproval() {
    if (m_state != State::AwaitingApproval || m_toolEngine == nullptr) return;
    const QString approvalId = m_approvalId;
    m_approvalId.clear();
    setState(State::ExecutingTool);
    const AgentToolResult result = m_toolEngine->resolveSessionApproval(approvalId);
    if (result.status == AgentToolResult::Status::Pending) {
        m_asyncPending = true;
        m_asyncGeneration = m_generation;
        m_pendingCall = {};
        return;
    }
    handleToolOutcome(m_pendingCall, result);
    m_pendingCall = {};
    ++m_nextToolCall;
    processToolCalls();
}

void AgentLoop::resolveApproval(bool approved) {
    if (m_state != State::AwaitingApproval || m_toolEngine == nullptr) return;
    const QString approvalId = m_approvalId;
    m_approvalId.clear();
    setState(State::ExecutingTool);
    const AgentToolResult result = m_toolEngine->resolveApproval(approvalId, approved);
    if (result.status == AgentToolResult::Status::Pending) {
        // 批准之后才开始真正的异步调用：等 sink 回来再推进。
        m_asyncPending = true;
        m_asyncGeneration = m_generation;
        m_pendingCall = {};
        return;
    }
    handleToolOutcome(m_pendingCall, result);
    m_pendingCall = {};
    ++m_nextToolCall;
    processToolCalls();
}

void AgentLoop::invalidateRequest() {
    m_generation += 1;
    m_compactionStart = 0;
    const QString requestId = std::exchange(m_requestId, {});
    if (!requestId.isEmpty() && m_client != nullptr) {
        m_client->cancel(requestId);
    }
    const QString compactId = std::exchange(m_compactRequestId, {});
    if (!compactId.isEmpty() && m_client != nullptr) {
        m_client->cancel(compactId);
    }
}

void AgentLoop::onAsyncToolDone(const Agent::ToolCall &call, const AgentToolResult &result) {
    if (!m_asyncPending) return;
    if (m_generation != m_asyncGeneration) return;  // 换会话/取消后的旧回调
    if (m_state != State::ExecutingTool || m_nextToolCall >= m_toolQueue.size()) return;
    const Agent::ToolCall original = m_toolQueue.at(m_nextToolCall);
    if (call.id != original.id) return;
    m_asyncPending = false;
    if (result.status == AgentToolResult::Status::ApprovalRequired) {
        // 异步工具也能在结果里要一次审批：先查一次在线列表、查回来再弹确认卡那一类
        // （`play.install` 装 Fabric 时要先查 Fabric API 的默认版）。与同步那一趟同样处理。
        m_pendingCall = original;
        m_approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
        setState(State::AwaitingApproval);
        emit approvalRequested(m_approvalId, original, result.approval);
        return;
    }
    handleToolOutcome(original, result);
    ++m_nextToolCall;
    processToolCalls();
}

void AgentLoop::cancel() {
    if (!busy() || m_cancelled) return;
    m_cancelled = true;
    const QString interruptedId = m_asyncPending && m_nextToolCall < m_toolQueue.size()
                                      ? m_toolQueue.at(m_nextToolCall).id
                                      : QString();
    m_asyncPending = false;
    if (m_toolEngine != nullptr) m_toolEngine->cancelPending();
    m_approvalId.clear();
    m_pendingCall = {};
    m_toolQueue.clear();
    m_nextToolCall = 0;
    invalidateRequest();
    m_assistant.status = Agent::MessageStatus::Interrupted;
    appendAssistantToHistory();
    closePendingToolCalls({}, interruptedId);
    setState(State::Cancelled);
    emit assistantUpdated(m_assistant);
    emit turnFinished(m_assistant);
}
