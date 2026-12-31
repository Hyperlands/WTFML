/**
 * @file AgentLoop.cpp
 * @brief 无工具对话循环（见 .hpp 的重试/取消边界）。
 */

#include "AgentLoop.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentProviderAdapters.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

bool canSendHistory(const QList<Agent::Message> &history, bool resumingToolRound) {
    for (auto it = history.crbegin(); it != history.crend(); ++it) {
        if (it->role == Agent::Role::System) continue;
        return it->role == Agent::Role::User || (resumingToolRound && it->role == Agent::Role::Tool);
    }
    return false;
}

/// 超限结果指针里的关键字段：每个工具 3–5 个，值从结果 `data` 里按路径取。模型拿到指针就能
/// 判断下一步（验证要不要继续修、列表要不要翻页），不必先 `artifact_search` 往返一趟。
/// 路径写法：`a.b` 走嵌套对象；`a[].b` 取数组前 `kKeyFieldArrayLimit` 项的 `b`。
constexpr int kKeyFieldArrayLimit = 3;
/// 读过的网页要全列：联网卡重开会话后照它数网页，「网址出现过没有」也照它判。等于 `web.fetch` 一次的上限。
constexpr int kKeyFieldPageLimit = 5;
/// 单格上限（字符）：关键字段只要一眼结论，超长的截断，细节仍在 artifact 里。
constexpr int kKeyFieldMaxChars = 240;
/// 指针里最多带几个证据编号：与状态块的 `kMaxEvidenceIds` 同一口径。
constexpr int kPointerEvidenceLimit = 20;

/// 标量原样收（字符串截到 `kKeyFieldMaxChars`）；对象与数组只在紧凑 JSON 不超上限时收，
/// 超了整格丢掉 —— 指针不能自己长成第二份结果。
QJsonValue fitKeyField(const QJsonValue &value) {
    if (value.isString()) {
        const QString text = value.toString();
        if (text.size() <= kKeyFieldMaxChars) return value;
        return QJsonValue(text.left(kKeyFieldMaxChars) + QStringLiteral("…"));
    }
    if (value.isObject() || value.isArray()) {
        const QJsonDocument document = value.isObject() ? QJsonDocument(value.toObject())
                                                        : QJsonDocument(value.toArray());
        if (document.toJson(QJsonDocument::Compact).size() > kKeyFieldMaxChars) {
            return QJsonValue(QJsonValue::Undefined);
        }
    }
    return value;
}

QJsonValue resolveKeyFieldFrom(const QJsonValue &value, const QStringList &segments, int index, int limit) {
    if (index >= segments.size()) return fitKeyField(value);
    if (!value.isObject()) return QJsonValue(QJsonValue::Undefined);
    const QString segment = segments.at(index);
    const bool fromArray = segment.endsWith(QStringLiteral("[]"));
    const QString key = fromArray ? segment.left(segment.size() - 2) : segment;
    const QJsonValue next = value.toObject().value(key);
    if (next.isUndefined()) return QJsonValue(QJsonValue::Undefined);
    if (!fromArray) return resolveKeyFieldFrom(next, segments, index + 1, limit);
    if (!next.isArray()) return QJsonValue(QJsonValue::Undefined);
    // 数组只带前几项：整份列表留在 artifact 里。
    QJsonArray picked;
    const QJsonArray items = next.toArray();
    for (int i = 0; i < items.size() && picked.size() < limit; ++i) {
        const QJsonValue item = resolveKeyFieldFrom(items.at(i), segments, index + 1, limit);
        if (!item.isUndefined()) picked.append(item);
    }
    return QJsonValue(picked);
}

QJsonValue resolveKeyField(const QJsonObject &data, const QString &path, int limit) {
    return resolveKeyFieldFrom(QJsonValue(data),
                               path.split(QLatin1Char('.'), Qt::SkipEmptyParts), 0, limit);
}

/// 这个工具声明了哪些关键字段（内部工具名 → 字段路径）。没登记的工具指针里不带 `keyFields`。
QStringList keyFieldPaths(const QString &internalToolName) {
    if (internalToolName == QStringLiteral("repair.verify")) {
        return {QStringLiteral("verification.milestoneReached"), QStringLiteral("exitCode"),
                QStringLiteral("failureSummary"), QStringLiteral("targetSymptomResolved"),
                QStringLiteral("verificationOverridable"), QStringLiteral("logArtifactId")};
    }
    if (internalToolName == QStringLiteral("instance.testLaunch")) {
        return {QStringLiteral("milestoneReached"), QStringLiteral("exitCode"),
                QStringLiteral("failureSummary"), QStringLiteral("targetSymptomResolved"),
                QStringLiteral("logArtifactId"), QStringLiteral("crashDetected"),
                QStringLiteral("milestone")};
    }
    if (internalToolName == QStringLiteral("mods.listVersions")) {
        return {QStringLiteral("total"), QStringLiteral("count"), QStringLiteral("nextCursor"),
                QStringLiteral("versions[].versionId")};
    }
    if (internalToolName == QStringLiteral("mods.analyzeCompatibility")) {
        return {QStringLiteral("issueTotal"), QStringLiteral("counts"), QStringLiteral("graphRef"),
                QStringLiteral("nextOffset"), QStringLiteral("truncated"),
                QStringLiteral("filesArtifactId")};
    }
    if (internalToolName == QStringLiteral("logs.readRange")) {
        return {QStringLiteral("resolvedSource"), QStringLiteral("firstLine"),
                QStringLiteral("lastLine"), QStringLiteral("truncatedBy"),
                QStringLiteral("suggestedNext"), QStringLiteral("nextStartLine"),
                QStringLiteral("totalLines")};
    }
    if (internalToolName == QStringLiteral("logs.search")) {
        return {QStringLiteral("resolvedSource"), QStringLiteral("totalMatches"),
                QStringLiteral("returned"), QStringLiteral("truncated"),
                QStringLiteral("budgetExceeded")};
    }
    // #502-5：下面这几个高频工具原先没登记，超限落盘后模型拿不到「文件对不对得上、崩溃在哪个
    // 阶段、图和日志指向哪一份」这些一眼结论，只能再 artifact_search 往返一趟。
    if (internalToolName == QStringLiteral("fs.read")) {
        return {QStringLiteral("sha256"), QStringLiteral("fileIdentityToken"),
                QStringLiteral("modelArtifact"), QStringLiteral("nextOffset"),
                QStringLiteral("truncated"), QStringLiteral("size"),
                QStringLiteral("bytesRead"), QStringLiteral("workspaceId")};
    }
    if (internalToolName == QStringLiteral("diagnostics.crashSnapshot")) {
        return {QStringLiteral("crashDetected"), QStringLiteral("signature"),
                QStringLiteral("crash.phase"), QStringLiteral("crash.exception"),
                QStringLiteral("matchedRules"), QStringLiteral("suspects[].modId"),
                QStringLiteral("matchesLockedInstance"), QStringLiteral("staleCrashReport"),
                QStringLiteral("source.reportId"), QStringLiteral("suggestedAction"),
                QStringLiteral("truncated")};
    }
    if (internalToolName == QStringLiteral("logs.tail")) {
        return {QStringLiteral("resolvedSource"), QStringLiteral("lines"),
                QStringLiteral("failureSummary"), QStringLiteral("failureSignals")};
    }
    if (internalToolName == QStringLiteral("mods.dependencyGraph")) {
        return {QStringLiteral("graphRef"), QStringLiteral("nodeCount"), QStringLiteral("edgeCount"),
                QStringLiteral("constraintsTruncated"), QStringLiteral("missingTruncated"),
                QStringLiteral("artifactId"), QStringLiteral("truncated")};
    }
    if (internalToolName == QStringLiteral("mods.listIssues")) {
        return {QStringLiteral("issueTotal"), QStringLiteral("nextOffset"), QStringLiteral("graphRef")};
    }
    if (internalToolName == QStringLiteral("mods.verifyFiles")) {
        return {QStringLiteral("scanned"), QStringLiteral("hashed"), QStringLiteral("corrupt"),
                QStringLiteral("unknown"), QStringLiteral("platformUnknown"),
                QStringLiteral("truncated"), QStringLiteral("platform.complete")};
    }
    if (internalToolName == QStringLiteral("web.search")) {
        return {QStringLiteral("items[].title"), QStringLiteral("items[].url"),
                QStringLiteral("independentSites")};
    }
    if (internalToolName == QStringLiteral("web.fetch")) {
        return {QStringLiteral("pages[].title"), QStringLiteral("pages[].url"),
                QStringLiteral("failed[].url"), QStringLiteral("failed[].reason")};
    }
    if (internalToolName == QStringLiteral("mods.resolveCompatibleSet")) {
        return {QStringLiteral("solved"), QStringLiteral("exhausted"), QStringLiteral("explanation"),
                QStringLiteral("verificationRequired"), QStringLiteral("candidateCount"),
                QStringLiteral("errorCode")};
    }
    return {};
}

/// 指针里统一保留的三样（#502-5）：预算、证据编号、错误码。超限结果整块换成指针时丢了这三样，
/// 模型就不知道自己还能调几次、该引用哪个证据、这次到底错在哪一类。
/// 证据编号取 `data.evidenceIds` 与 `data.evidence[].id` 的并集，最多带 @p limit 个。
QJsonObject preservedPointerFields(const QJsonObject &data, int limit) {
    QJsonObject preserved;
    const QJsonValue budget = data.value(QStringLiteral("budget"));
    if (!budget.isUndefined()) preserved.insert(QStringLiteral("budget"), fitKeyField(budget));
    const QJsonValue errorCode = data.value(QStringLiteral("errorCode"));
    if (!errorCode.isUndefined()) preserved.insert(QStringLiteral("errorCode"), fitKeyField(errorCode));
    QStringList evidenceIds;
    for (const QJsonValue &item : data.value(QStringLiteral("evidenceIds")).toArray()) {
        const QString id = item.toString();
        if (!id.isEmpty() && !evidenceIds.contains(id)) evidenceIds.append(id);
    }
    for (const QJsonValue &item : data.value(QStringLiteral("evidence")).toArray()) {
        const QString id = item.toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && !evidenceIds.contains(id)) evidenceIds.append(id);
    }
    if (!evidenceIds.isEmpty()) {
        preserved.insert(QStringLiteral("evidenceIds"),
                         QJsonArray::fromStringList(evidenceIds.mid(0, limit)));
    }
    return preserved;
}

/// 结果 `data` 里这个工具声明的关键字段；取不到（字段不存在）的格子直接不写。
QJsonObject keyFieldsFor(const QString &internalToolName, const QJsonObject &data) {
    QJsonObject fields;
    const int limit = internalToolName == QStringLiteral("web.fetch") ? kKeyFieldPageLimit : kKeyFieldArrayLimit;
    for (const QString &path : keyFieldPaths(internalToolName)) {
        const QJsonValue value = resolveKeyField(data, path, limit);
        if (!value.isUndefined()) fields.insert(path, value);
    }
    return fields;
}

/// 一条 assistant 的体量（估算 token）：截断重发拿到两份回复时比谁更完整（#502-6）。
int replyWeight(const Agent::Message &message) {
    int weight = AgentContextBuilder::estimateTokens(message.content) +
                 AgentContextBuilder::estimateTokens(message.reasoning);
    for (const Agent::ToolCall &call : message.toolCalls) {
        weight += AgentContextBuilder::estimateTokens(call.name) + 16;
    }
    return weight;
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
    const bool sessionChanged = config.sessionId != m_config.sessionId;
    if (sessionChanged) {
        m_compaction = {};
        m_compactionStart = 0;
        m_pendingStateBlock.clear();
        m_pendingPrefixBudget = 0;
    }
    if (sessionChanged || config.profile.id != m_config.profile.id ||
        config.profile.baseUrl != m_config.profile.baseUrl ||
        config.profile.model != m_config.profile.model) {
        if (busy()) cancel();
        m_estimateRatios.clear();
        m_calibrationRejected = false;
        m_hasArtifactRead = false;
        m_artifactPointers.clear();
        m_artifactOrder.clear();
    }
    m_config = config;
}

double AgentLoop::estimateCalibration() const {
    double worst = 1.0;
    for (const double ratio : m_estimateRatios) worst = qMax(worst, ratio);
    return qMin(worst, 4.0);
}

int AgentLoop::outputHardCap() const {
    // 手调或接口给过上限时，配置值就是可信边界；只有纯内置声明才允许重发越过配置值。
    if (m_config.declaredMaxOutput > 0 && !m_config.profile.modelLimitsManual &&
        !m_config.profile.modelLimitsFromInterface) {
        return m_config.declaredMaxOutput;
    }
    return m_config.profile.maxOutput;
}

bool AgentLoop::toolsIncludeArtifactRead(const QJsonArray &tools) {
    for (const QJsonValue &tool : tools) {
        const QString wire = tool.toObject().value(QStringLiteral("function")).toObject()
                                 .value(QStringLiteral("name")).toString();
        if (wire == QStringLiteral("artifact_read")) return true;
    }
    return false;
}

void AgentLoop::rememberArtifact(const QString &fingerprint, const QJsonObject &pointer) {
    m_artifactOrder.append(fingerprint);
    m_artifactPointers.insert(fingerprint, pointer);
    while (m_artifactOrder.size() > kArtifactReuseWindow) {
        m_artifactPointers.remove(m_artifactOrder.takeFirst());
    }
}

int AgentLoop::toolResultTokenCap(int contextWindow, int maxOutput, double calibration) {
    const int budget = AgentContextBuilder::budgetFor(contextWindow, maxOutput);
    const int cap = qMin(budget, qBound(2000, budget / 8, 12000));
    return qMax(1, int(double(cap) / qMax(1.0, calibration)));
}

int AgentLoop::toolResultCharCap(int contextWindow, int maxOutput, double calibration) {
    // `AgentArtifactStore::readModel()` 单次最多读 1 MB 字符。
    constexpr int kStoreReadLimit = 1024 * 1024;
    return qBound(1, toolResultTokenCap(contextWindow, maxOutput, calibration) * 3, kStoreReadLimit);
}

void AgentLoop::setResultArtifactSink(ResultArtifactSink sink) {
    m_artifactPointers.clear();
    m_artifactOrder.clear();
    m_resultArtifactSink = std::move(sink);
}

void AgentLoop::setToolEngine(AgentToolEngine *engine) {
    if (engine != m_toolEngine) {
        m_artifactPointers.clear();
        m_artifactOrder.clear();
    }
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
    if (!canSendHistory(m_history, m_calibrationRejected)) {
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
    m_commitIndex = 0;
    m_toolQueue.clear();
    m_inFlight.clear();
    m_slotResults.clear();
    m_queuedApprovals.clear();
    m_pendingSlot = -1;
    m_recentResults.clear();
    m_reusedToolRounds = 0;
    m_invokedToolThisRound = false;
    m_consecutiveFailedRounds = 0;
    m_noProgressRounds = 0;
    m_hadOkThisRound = false;
    m_hadFreshOkThisRound = false;
    m_toolFailureStreak.clear();
    m_trippedFailureTool.clear();
    m_approvalId.clear();
    m_cancelled = false;
    m_lastError = {};
    m_batchApproved = false;
    m_batchCardCovers = false;
    m_closingRound = false;
    m_closingError = {};
    m_overflowCompactions = 0;
    m_compactionStart = 0;
    m_assistant = {};
    m_assistantAppended = false;
    m_lengthResent = false;
    // 校准单因被拒后的新用户消息同样按原始估算再试一次，服务端回报后重新校准。
    if (std::exchange(m_calibrationRejected, false)) m_estimateRatios.clear();
    m_hasArtifactRead = false;
    beginRequest(false);
}

void AgentLoop::retry() {
    if (busy()) return;
    if (!m_history.isEmpty() && m_history.constLast().role == Agent::Role::Assistant) {
        m_history.removeLast();
    }
    if (!canSendHistory(m_history, m_calibrationRejected)) {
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
    m_commitIndex = 0;
    m_toolQueue.clear();
    m_inFlight.clear();
    m_slotResults.clear();
    m_queuedApprovals.clear();
    m_pendingSlot = -1;
    m_recentResults.clear();
    m_reusedToolRounds = 0;
    m_invokedToolThisRound = false;
    m_consecutiveFailedRounds = 0;
    m_noProgressRounds = 0;
    m_hadOkThisRound = false;
    m_hadFreshOkThisRound = false;
    m_toolFailureStreak.clear();
    m_trippedFailureTool.clear();
    m_approvalId.clear();
    m_cancelled = false;
    m_lastError = {};
    m_batchApproved = false;
    m_batchCardCovers = false;
    m_closingRound = false;
    m_closingError = {};
    m_overflowCompactions = 0;
    m_compactionStart = 0;
    m_assistant = {};
    m_assistantAppended = false;
    m_lengthResent = false;
    m_hasArtifactRead = false;
    if (std::exchange(m_calibrationRejected, false)) m_estimateRatios.clear();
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
    m_pendingStateBlock.clear();
    QString problem;
    const QString prompt = AgentContextCompactor::systemPrompt(&problem);
    const int window = m_config.profile.contextWindow;
    const int maxOutput = qMin(m_config.profile.maxOutput, outputHardCap());
    const int budget = AgentContextBuilder::budgetFor(window, maxOutput);
    const double calibration = estimateCalibration();
    const int transcriptBudget = int(double(budget) / calibration);
    // 状态块最多占前缀预算的一半：剩下的一半留给交接摘要与最近原话（#502-2）。
    const int prefixBudget =
        qMax(1, transcriptBudget * AgentContextCompactor::recentUserPercent() / 100);
    const QString stateBlock =
        m_stateBlockProvider ? m_stateBlockProvider(qMax(64, prefixBudget / 2)) : QString();
    qsizetype start = 0;
    QList<Agent::Message> ask;
    if (problem.isEmpty()) {
        start = AgentContextCompactor::compactionStart(m_history);
        if (start > 0) {
            ask = AgentContextCompactor::requestMessages(m_history, m_compaction, start,
                                                         transcriptBudget, &problem, stateBlock);
            if (ask.isEmpty() && calibration > 1.0) {
                const auto unscaled = AgentContextCompactor::requestMessages(
                    m_history, m_compaction, start, budget, nullptr, stateBlock);
                m_calibrationRejected = !unscaled.isEmpty() &&
                    AgentContextBuilder::estimateRequest(unscaled, prompt, {}) <= budget;
            }
        } else {
            problem = QStringLiteral("没有可压缩的早期消息");  // i18n-ignore
        }
    }
    if (!problem.isEmpty() || ask.isEmpty()) {
        failContextSize();
        return;
    }
    const int rawEstimate = AgentContextBuilder::estimateRequest(ask, prompt, {});
    if (std::ceil(double(rawEstimate) * calibration) > budget) {
        m_calibrationRejected = rawEstimate <= budget;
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
    request.contextWindow = window;
    request.maxOutput = AgentContextBuilder::reservedOutputTokens(window, maxOutput);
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
    // 压缩请求不带思考强度：摘要只是机械转写，按用户档位再推理一遍只是白花 token。
    request.reasoningEffort.clear();
    request.purpose = QStringLiteral("compaction");
    m_compactionStart = start;
    m_pendingStateBlock = stateBlock;
    m_pendingPrefixBudget = prefixBudget;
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
    m_compaction.stateBlock = m_pendingStateBlock;
    m_compaction.prefixBudget = m_pendingPrefixBudget;
    m_pendingStateBlock.clear();
    m_pendingPrefixBudget = 0;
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

void AgentLoop::resolveAttachments(QList<Agent::Message> *context) const {
    if (context == nullptr || !m_config.resolveAttachment) return;
    // #389：把附件解析成请求里那一份。`context` 已经是副本，不改 `m_history`；
    // 读不到的留空，请求构造时降级成占位文本。压缩请求走 `requestMessages()` 的文本转录，不经过这里。
    for (Agent::Message &message : *context) {
        if (message.attachments.isEmpty()) continue;
        message.inlinePayloads.clear();
        message.inlinePayloads.reserve(message.attachments.size());
        for (const Agent::Attachment &attachment : message.attachments) {
            QString payload;
            QString problem;
            const bool ok = m_config.resolveAttachment(attachment, &payload, &problem);
            message.inlinePayloads.append(ok ? payload : QString());
        }
    }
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
    const int maxOutput = qMin(m_config.profile.maxOutput, outputHardCap());

    // 摘要生效后，发给模型的是「摘要 + 覆盖点之后的原始消息」；覆盖点对不上就丢掉摘要。
    QList<Agent::Message> outgoing = m_history;
    if (m_compaction.valid()) {
        if (!AgentContextCompactor::coverageFound(m_history, m_compaction)) {
            m_compaction = {};
        } else {
            // 完整投影也按校准收紧预算：前缀（摘要 + 最近原话）不至于顶穿校正后的输入预算。
            const int inputBudget = qMax(
                1, int(double(AgentContextBuilder::budgetFor(m_config.profile.contextWindow,
                                                             maxOutput)) /
                       estimateCalibration()));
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
    QList<Agent::Message> context = AgentContextBuilder::build(
        outgoing, systemPrompt, m_config.profile.contextWindow, maxOutput,
        &report, tools, echoReasoning, estimateCalibration());
    resolveAttachments(&context);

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
        // 原始估算放得下、只有校正系数把它顶出去：拒绝记成「校准单因」，下一次显式重试可恢复。
        if (report.rawEstimatedTokens > 0 && report.rawEstimatedTokens <= report.budgetTokens) {
            m_calibrationRejected = true;
        }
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
    // 余量按窗口比例与输入估算留（#291-4）：首轮还没校准时，本机低估不至于让输入 + max_tokens 超窗。
    const int safety = AgentContextBuilder::safetyMargin(m_config.profile.contextWindow,
                                                         report.estimatedTokens);
    request.maxOutput = qMin(maxOutput, m_config.profile.contextWindow - report.estimatedTokens - safety);
    request.temperature = m_config.profile.temperature;
    request.timeoutSec = m_config.profile.timeoutSec;
    request.authMode = m_config.profile.authMode;
    request.stream = m_config.profile.stream;
    request.maxTokensField = m_config.profile.maxTokensField;
    request.systemRole = m_config.profile.systemRole;
    request.reasoningEcho = m_config.profile.reasoningEcho;
    request.reasoningEffort = m_config.profile.reasoningEffort;
    request.sendTemperature = m_config.profile.sendTemperature;
    request.sendToolChoice = m_config.profile.sendToolChoice;
    request.tools = tools;
    request.purpose = QStringLiteral("chat");
    sendChatRequest(request, report.rawEstimatedTokens);
}

void AgentLoop::sendChatRequest(const Agent::ModelRequest &request, int rawEstimate) {
    m_sentRequest = request;
    m_lastRawEstimate = rawEstimate;
    m_hasArtifactRead = toolsIncludeArtifactRead(request.tools);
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
        if (reply.finishReason == QLatin1String("length")) {
            // 摘要被单次输出上限截断：半份交接摘要会把没写完的部分当成结论，照样不能用（#502-6）。
            m_compactionStart = 0;
            m_pendingStateBlock.clear();
            m_pendingPrefixBudget = 0;
            Agent::Error error;
            error.kind = Agent::ErrorKind::ContextOverflow;
            error.message = tr("压缩摘要被单次输出上限截断，无法安全交接，请新建会话。");
            deliverFailure(error);
            return;
        }
        finishCompaction(reply.message.content);
        return;
    }
    if (requestId != m_requestId || m_state != State::Requesting) return;
    m_requestId.clear();
    // 收尾轮：没有工具表，答复就是结论。
    if (m_closingRound) {
        finishClosingRound(reply);
        return;
    }
    // 在线校准：服务端回报的真实输入 token 与本机估算的比值，记最近几次里最坏的那一个。
    // 压缩请求不走这里（它有自己的 id），不参与校准。短样本受固定开销支配、比值虚高，跳过。
    const int sentRawEstimate = std::exchange(m_lastRawEstimate, 0);
    auto sentRequest = std::exchange(m_sentRequest, {});
    const qint64 promptTokens = reply.usage.estimated ? 0 : reply.usage.promptTokens;
    if (promptTokens > 0 && sentRawEstimate >= kMinCalibrationSampleTokens) {
        m_estimateRatios.append(double(promptTokens) / double(sentRawEstimate));
        if (m_estimateRatios.size() > kEstimateRatioWindow) m_estimateRatios.removeFirst();
    }
    const bool truncated = reply.finishReason == QLatin1String("length");
    // 先把这一发的内容收进 m_assistant（流式分片已经拼过一遍，这里兜底非流式与漏掉的字段）。
    if (!reply.message.content.isEmpty()) m_assistant.content = reply.message.content;
    if (!reply.message.reasoning.isEmpty()) m_assistant.reasoning = reply.message.reasoning;
    if (!reply.message.toolCalls.isEmpty()) m_assistant.toolCalls = reply.message.toolCalls;
    // 二次截断：重发（上限翻倍）拿到的更长就留重发这份，别用较短的第一次覆盖它（#502-6）。
    if (truncated && !m_firstTruncatedReply.id.isEmpty()) {
        if (replyWeight(m_firstTruncatedReply) > replyWeight(m_assistant)) {
            m_assistant = std::exchange(m_firstTruncatedReply, {});
        }
        m_firstTruncatedReply = {};
    }
    if (truncated) {
        if (!tryLengthResend(std::move(sentRequest), sentRawEstimate, promptTokens)) finishTruncatedReply();
        return;
    }
    m_firstTruncatedReply = {};
    QSet<QString> callIds;
    m_assistant.toolCalls.removeIf([&callIds](const Agent::ToolCall &call) {
        if (call.id.isEmpty() || callIds.contains(call.id)) return true;
        callIds.insert(call.id);
        return false;
    });
    m_assistant.status = Agent::MessageStatus::Complete;
    m_assistant.errorText.clear();
    m_assistant.errorKind = Agent::ErrorKind::None;
    appendAssistantToHistory();
    emit assistantUpdated(m_assistant);
    emit messageAdded(m_assistant);
    if (!m_assistant.toolCalls.isEmpty()) {
        m_toolQueue = m_assistant.toolCalls;
        m_nextToolCall = 0;
        m_commitIndex = 0;
        m_inFlight.clear();
        m_slotResults.clear();
        m_queuedApprovals.clear();
        m_pendingSlot = -1;
        m_batchResults.clear();  // 新的一批：同参重复只在这一批里复用
        m_invokedToolThisRound = false;
        m_hadOkThisRound = false;
        m_hadFreshOkThisRound = false;
        m_trippedFailureTool.clear();
        // 上一批的合并卡不跨批生效：模型下一轮再问同一个，必须重新确认。
        m_batchApproved = false;
        m_batchCardCovers = false;
        // 引擎那边也有自己的同批复用表（执行控制器按 epoch 记），一并让它换代。
        if (m_toolEngine != nullptr) m_toolEngine->beginToolBatch();
        processToolCalls();
        return;
    }
    setState(State::Completed);
    emit turnFinished(m_assistant);
}

bool AgentLoop::tryLengthResend(Agent::ModelRequest request, int rawEstimate, qint64 promptTokens) {
    const int sentOutput = request.maxOutput;
    if (m_lengthResent || m_client == nullptr || sentOutput <= 0 || rawEstimate <= 0) return false;
    // 以实际下发的投影为准，使用这次实测用量和更新后的校准估算中的较大者。
    const auto calibrated = qint64(std::ceil(double(rawEstimate) * estimateCalibration()));
    const qint64 estimated = qMax(calibrated, promptTokens);
    const int window = request.contextWindow;
    if (estimated >= window) return false;
    const auto available = window - estimated - AgentContextBuilder::safetyMargin(window, int(estimated));
    const qint64 raised = std::min({qint64(sentOutput) * 2, qint64(outputHardCap()), available});
    if (raised <= sentOutput) return false;
    const int budget = AgentContextBuilder::budgetFor(window, int(raised));
    if (estimated * 100 >= qint64(budget) * AgentContextCompactor::triggerPercent()) return false;

    m_lengthResent = true;
    m_firstTruncatedReply = m_assistant;
    m_assistant.content.clear();
    m_assistant.reasoning.clear();
    m_assistant.toolCalls.clear();
    request.requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.maxOutput = int(raised);
    sendChatRequest(request, rawEstimate);
    return true;
}

void AgentLoop::finishTruncatedReply() {
    m_assistant.status = Agent::MessageStatus::Complete;
    appendAssistantToHistory();
    emit assistantUpdated(m_assistant);
    emit messageAdded(m_assistant);
    // 截断时工具参数可能只到一半，逐条补错误结果，保持历史配对。
    closePendingToolCalls(tr("回复被单次输出上限截断，工具参数可能不完整。"));
    emit replyTruncated(m_assistant);
    setState(State::Completed);
    emit turnFinished(m_assistant);
}

void AgentLoop::handleFailed(const QString &requestId, const Agent::Error &error) {
    if (!m_compactRequestId.isEmpty() && requestId == m_compactRequestId) {
        m_compactRequestId.clear();
        m_compactionStart = 0;
        m_pendingStateBlock.clear();
        m_pendingPrefixBudget = 0;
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
    m_sentRequest = {};
    m_lastRawEstimate = 0;
    if (m_closingRound) {
        // 收尾请求自己没成：按原来的终止原因收尾，不再重试。
        const Agent::Error closing = m_closingError;
        m_closingRound = false;
        m_closingError = {};
        deliverFailure(closing.isEmpty() ? error : closing);
        return;
    }
    if (!m_firstTruncatedReply.id.isEmpty()) {
        m_assistant = std::exchange(m_firstTruncatedReply, {});
        if (error.kind != Agent::ErrorKind::Cancelled) {
            finishTruncatedReply();
            return;
        }
    }
    m_lastError = error;
    if (error.kind == Agent::ErrorKind::Cancelled) {
        m_assistant.status = Agent::MessageStatus::Interrupted;
        appendAssistantToHistory();
        closePendingToolCalls(error.message);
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

void AgentLoop::startClosingRound(const Agent::Error &error) {
    m_toolQueue.clear();
    m_nextToolCall = 0;
    m_commitIndex = 0;
    m_inFlight.clear();
    m_slotResults.clear();
    m_queuedApprovals.clear();
    m_pendingSlot = -1;
    // 收尾轮只发一次：拿不到答复（或已经收过一次尾）就按原终止原因收尾。
    const Agent::Error configuration = configurationError();
    if (m_closingRound || m_cancelled || m_client == nullptr || !configuration.isEmpty()) {
        deliverFailure(error);
        return;
    }
    m_closingRound = true;
    m_closingError = error;
    // 收尾轮是新的一发：上一轮的「截断后翻倍重发」不带过来（#502-6）。
    m_lengthResent = false;
    m_firstTruncatedReply = {};
    // 这一批里已经发出去、还没拿到结果的调用先补齐，否则收尾请求带出去的是一段对不上
    // `tool_call_id` 的历史（服务端会整轮拒绕）。
    closePendingToolCalls(error.message);

    const int generation = m_generation;
    setState(State::Preparing);
    if (m_generation != generation || m_state != State::Preparing) return;

    const int maxOutput = qMin(m_config.profile.maxOutput, outputHardCap());
    const bool echoReasoning = m_config.profile.reasoningEcho == QLatin1String("send-back");
    QList<Agent::Message> outgoing = m_history;
    if (m_compaction.valid()) {
        if (!AgentContextCompactor::coverageFound(m_history, m_compaction)) {
            m_compaction = {};
        } else {
            const int inputBudget = qMax(
                1, int(double(AgentContextBuilder::budgetFor(m_config.profile.contextWindow,
                                                             maxOutput)) /
                       estimateCalibration()));
            const auto projection =
                AgentContextCompactor::project(m_history, m_compaction, inputBudget);
            if (!projection.problem.isEmpty()) {
                m_closingRound = false;
                m_closingError = {};
                deliverFailure(error);
                return;
            }
            outgoing = projection.messages;
        }
    }
    // 收尾请求的正文只给模型看，不进会话正文（控制器只收 `messageAdded` 上的助手与工具消息）。
    Agent::Message instruction;
    instruction.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    instruction.role = Agent::Role::User;
    instruction.status = Agent::MessageStatus::Complete;
    instruction.createdAt = QDateTime::currentDateTimeUtc();
    instruction.content = QStringLiteral("本轮不能再调用工具，请给出结论。");  // i18n-ignore
    instruction.modelContext = QStringLiteral(
        "Launcher note, not a user message: tools are disabled for this closing turn (%1). "
        "Reply with the conclusion the collected evidence supports and list what is still "
        "missing. Do not call any tool.")  // i18n-ignore
                                   .arg(error.message);
    outgoing.append(instruction);

    AgentContextReport report;
    QList<Agent::Message> context = AgentContextBuilder::build(
        outgoing, m_config.systemPrompt, m_config.profile.contextWindow, maxOutput,
        &report, {}, echoReasoning, estimateCalibration());
    // 收尾轮同样要把附件解析成请求里那一份，否则这一轮的截图与文本附件全丢（#502-6）。
    resolveAttachments(&context);
    if (report.overBudget) {
        m_closingRound = false;
        m_closingError = {};
        deliverFailure(error);
        return;
    }
    if (m_generation != generation || m_state != State::Preparing) return;

    m_assistant = {};
    m_assistant.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_assistant.role = Agent::Role::Assistant;
    m_assistant.status = Agent::MessageStatus::Streaming;
    m_assistant.createdAt = QDateTime::currentDateTimeUtc();
    m_assistantAppended = false;

    Agent::ModelRequest request;
    request.requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.baseUrl = m_config.profile.baseUrl;
    request.model = m_config.profile.model;
    request.profileId = m_config.profile.id;
    request.streamUsageUnsupported = m_config.profile.streamUsageUnsupported;
    request.sessionId = m_config.sessionId;
    request.apiKey = m_config.apiKey;
    request.messages = context;
    request.systemPrompt = m_config.systemPrompt;
    request.commonPromptLength = m_config.commonPromptLength;
    request.contextWindow = m_config.profile.contextWindow;
    request.maxOutput = qMin(maxOutput, m_config.profile.contextWindow - report.estimatedTokens -
                                          AgentContextBuilder::safetyMargin(
                                              m_config.profile.contextWindow, report.estimatedTokens));
    request.temperature = m_config.profile.temperature;
    request.timeoutSec = m_config.profile.timeoutSec;
    request.authMode = m_config.profile.authMode;
    request.stream = m_config.profile.stream;
    request.maxTokensField = m_config.profile.maxTokensField;
    request.systemRole = m_config.profile.systemRole;
    request.reasoningEcho = m_config.profile.reasoningEcho;
    request.reasoningEffort = m_config.profile.reasoningEffort;
    request.sendTemperature = m_config.profile.sendTemperature;
    // 空工具表：收尾轮不给工具，模型只能写字。
    request.tools = {};
    request.sendToolChoice = false;
    request.purpose = QStringLiteral("closing");
    sendChatRequest(request, report.rawEstimatedTokens);
}

void AgentLoop::finishClosingRound(const Agent::ModelReply &reply) {
    const Agent::Error error = m_closingError;
    m_closingRound = false;
    m_closingError = {};
    m_sentRequest = {};
    m_lastRawEstimate = 0;
    // 收尾轮没给出正文（只回了工具调用、或空响应）：拿不到结论，按原终止原因收尾。
    if (reply.message.content.trimmed().isEmpty()) {
        Agent::Error fallback = error;
        if (fallback.isEmpty()) {
            fallback.kind = Agent::ErrorKind::ToolError;
            fallback.message = tr("最后一轮未给出结论。");
        }
        deliverFailure(fallback);
        return;
    }
    if (!reply.message.content.isEmpty()) m_assistant.content = reply.message.content;
    if (!reply.message.reasoning.isEmpty()) m_assistant.reasoning = reply.message.reasoning;
    m_assistant.toolCalls.clear();
    m_assistant.status = Agent::MessageStatus::Complete;
    m_assistant.errorText.clear();
    m_assistant.errorKind = Agent::ErrorKind::None;
    appendAssistantToHistory();
    emit assistantUpdated(m_assistant);
    emit messageAdded(m_assistant);
    setState(State::Completed);
    emit turnFinished(m_assistant);
    // 结论已经给出；工具为什么停了照样告诉用户（提示条与轮次日志）。
    if (!error.isEmpty()) emit turnFailed(error);
}

bool AgentLoop::batchMergeableCall(const Agent::ToolCall &call) {
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    if (spec.name.isEmpty()) return false;
    if (spec.risk != AgentRisk::ReadOnly && spec.risk != AgentRisk::NetworkRead) return false;
    if (AgentApprovalPolicy::alwaysConfirm(call)) return false;
    const AgentApprovalPolicy::TierInfo tier = AgentApprovalPolicy::infoFor(
        AgentApprovalPolicy::tierOf(
            name, spec.risk, call.arguments.value(QStringLiteral("workspaceId")).toString()));
    return !tier.batchForbidden && tier.tier != AgentApprovalPolicy::Tier::ExternalMcp;
}

QJsonArray AgentLoop::batchMergeablePeers(int currentSlot) const {
    QSet<int> slotsSeen;
    const auto collect = [&](int slot) {
        if (slot < 0 || slot >= m_toolQueue.size() || slot == currentSlot) return;
        if (slotsSeen.contains(slot)) return;
        if (!batchMergeableCall(m_toolQueue.at(slot))) return;
        slotsSeen.insert(slot);
    };
    for (int index = m_nextToolCall; index < m_toolQueue.size(); ++index) collect(index);
    for (const QueuedApproval &entry : m_queuedApprovals) collect(entry.slot);
    for (auto it = m_inFlight.constBegin(); it != m_inFlight.constEnd(); ++it) collect(it.value());

    QList<int> ordered = slotsSeen.values();
    std::sort(ordered.begin(), ordered.end());
    QJsonArray peers;
    for (int slot : ordered) {
        const Agent::ToolCall &peer = m_toolQueue.at(slot);
        const QString name = AgentToolRegistry::internalName(peer.name);
        peers.append(QJsonObject{{QStringLiteral("callId"), peer.id},
                                {QStringLiteral("tool"), name},
                                {QStringLiteral("displayName"),
                                 AgentToolRegistry::find(name).displayName}});
    }
    return peers;
}

bool AgentLoop::handleApprovalRequired(int slot, const Agent::ToolCall &call,
                                       const AgentToolResult &result) {
    const QString approvalId = result.approval.value(QStringLiteral("approvalId")).toString();
    const bool mergeable =
        result.approval.value(QStringLiteral("batchMergeable")).toBool() &&
        !result.approval.value(QStringLiteral("requiresUserConfirm")).toBool() &&
        !result.approval.value(QStringLiteral("budgetRequiresConfirm")).toBool() &&
        batchMergeableCall(call);
    if (mergeable && m_batchApproved && m_toolEngine != nullptr) {
        // 本批的只读调用已经被上一张卡批准盖住：直接放行，不再弹第二张卡。
        const AgentToolResult resolved = m_toolEngine->resolveApproval(approvalId, true);
        emit batchApprovalApplied(call, approvalId);
        if (resolved.status == AgentToolResult::Status::Pending) {
            // 批准之后才开始真正的异步调用：记入在飞表，等 sink 回来再推进。
            m_inFlight.insert(call.id, slot);
            return true;
        }
        deliverSlotResult(slot, resolved);
        return true;
    }
    m_pendingCall = call;
    m_pendingSlot = slot;
    m_approvalId = approvalId;
    QJsonObject request = result.approval;
    m_batchCardCovers = false;
    if (mergeable) {
        const QJsonArray peers = batchMergeablePeers(slot);
        if (!peers.isEmpty()) {
            m_batchCardCovers = true;
            request.insert(QStringLiteral("batch"),
                           QJsonObject{{QStringLiteral("count"), peers.size() + 1},
                                       {QStringLiteral("peers"), peers}});
        }
    }
    setState(State::AwaitingApproval);
    emit approvalRequested(m_approvalId, call, request);
    return false;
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
    flushSlots();
    // 等用户点头期间不派发新调用；已回来的结果照样按槽位写回。
    if (m_state == State::AwaitingApproval) return;
    while (m_nextToolCall < m_toolQueue.size()) {
        if (m_config.maxSessionToolCalls > 0 &&
            m_sessionToolCalls >= m_config.maxSessionToolCalls) {
            if (!m_inFlight.isEmpty() && m_toolEngine != nullptr) m_toolEngine->cancelPending();
            Agent::Error error;
            error.kind = Agent::ErrorKind::ToolError;
            error.message = tr("本会话的工具调用已达上限（%1 次）。需要继续排查时开一个新会话。")
                                .arg(m_config.maxSessionToolCalls);
            startClosingRound(error);
            return;
        }
        const int slot = m_nextToolCall;
        const Agent::ToolCall call = m_toolQueue.at(slot);
        // 写操作前的串行屏障：还有在飞的调用时，下一发必须能并发才接着派发，否则等它们回来。
        if (!m_inFlight.isEmpty() && !canDispatchConcurrently(call)) break;
        if (!call.argumentsError.isEmpty()) {
            AgentToolResult parseFailed;
            parseFailed.status = AgentToolResult::Status::Error;
            parseFailed.summary =
                tr("工具参数 JSON 无法解析（%1）。请输出合法的 JSON 对象后重试。")
                    .arg(call.argumentsError);
            parseFailed.error.kind = Agent::ErrorKind::ToolError;
            parseFailed.error.message = parseFailed.summary;
            parseFailed.data = QJsonObject{
                {QStringLiteral("errorCode"), QStringLiteral("invalid_arguments")},
                {QStringLiteral("parseError"), call.argumentsError},
                {QStringLiteral("rawArguments"), call.rawArguments}};
            emit toolCallStarted(call);
            ++m_nextToolCall;
            deliverSlotResult(slot, parseFailed, /*recordForReuse=*/false);
            continue;
        }
        const bool reusable = canReuseResult(call);
        if (reusable && m_toolEngine != nullptr && m_toolEngine->allowsResultReuse(call)) {
            AgentToolResult reused;
            if (reuseRepeatedResult(call, &reused) || reuseBatchResult(call, &reused)) {
                ++m_nextToolCall;
                deliverSlotResult(slot, reused, /*recordForReuse=*/false);
                continue;
            }
        }
        if (!reusable) {
            // 写一类工具：最近调用窗口与同一批的复用表都作废 —— 「读→写→读」里的第二次读
            // 不能拿到写之前的旧内容（#294-1）。
            m_recentResults.clear();
            m_batchResults.clear();
        }
        const auto risk = AgentToolRegistry::find(AgentToolRegistry::internalName(call.name)).risk;
        if (risk != AgentRisk::ReadOnly && risk != AgentRisk::NetworkRead) {
            m_artifactPointers.clear();
            m_artifactOrder.clear();
        }
        emit toolCallStarted(call);
        if (m_toolEngine == nullptr) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::Error;
            result.summary = tr("工具未注册。");
            result.error.kind = Agent::ErrorKind::ToolError;
            result.error.message = result.summary;
            ++m_nextToolCall;
            deliverSlotResult(slot, result);
            continue;
        }
        setState(State::ExecutingTool);
        Agent::ToolCall routed = call;
        if (AgentToolRegistry::internalName(call.name) == QStringLiteral("artifact.read")) {
            const int cap = toolResultCharCap(m_config.profile.contextWindow,
                                              qMin(m_config.profile.maxOutput, outputHardCap()),
                                              estimateCalibration());
            const QString lengthKey = QStringLiteral("length");
            if (!call.arguments.contains(lengthKey) ||
                (call.arguments.value(lengthKey).toInt() > cap &&
                 AgentToolRegistry::validateArguments(
                     AgentToolRegistry::find(QStringLiteral("artifact.read")).schema, call.arguments, nullptr))) {
                routed.arguments.insert(lengthKey, cap);
            }
        }
        const AgentToolResult result = m_toolEngine->invoke(routed);
        if (result.status == AgentToolResult::Status::Pending) {
            // 异步工具（MCP / 联网查询）：记下槽位，结果从 sink 回来；接着看下一发能不能并发。
            m_inFlight.insert(call.id, slot);
            ++m_nextToolCall;
            continue;
        }
        if (result.status == AgentToolResult::Status::ApprovalRequired) {
            // 这一发已经派发过了：审批回来或已放行入在飞表时不再推进 m_nextToolCall。
            ++m_nextToolCall;
            if (handleApprovalRequired(slot, call, result)) continue;
            return;
        }
        ++m_nextToolCall;
        deliverSlotResult(slot, result);
    }
    // 派发结束、或被写屏障挡住：还有在飞的就等 sink 回来再接着派发。
    if (m_state == State::AwaitingApproval) return;
    if (!m_inFlight.isEmpty()) return;
    if (m_commitIndex < m_toolQueue.size()) {
        // 派发过的槽位要么已交付、要么在飞、要么在等审批，走不到这里；真发生时把没结果的
        // 调用补齐，否则下一次请求会被端点整轮拒掉。
        closePendingToolCalls({});
    }
    finishToolRound();
}

bool AgentLoop::canDispatchConcurrently(const Agent::ToolCall &call) const {
    if (m_inFlight.size() >= kMaxConcurrentReads) return false;
    const QString name = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = AgentToolRegistry::find(name);
    if (spec.name.isEmpty()) return false;
    if (spec.risk != AgentRisk::ReadOnly && spec.risk != AgentRisk::NetworkRead) return false;
    if (m_toolEngine == nullptr || !m_toolEngine->allowsConcurrentRead(call)) return false;
    // 同参的不并发：结果回来之前没法去重，执行控制器那边也按签名记账。
    const QString signature = callSignature(call);
    for (auto it = m_inFlight.constBegin(); it != m_inFlight.constEnd(); ++it) {
        if (it.value() < 0 || it.value() >= m_toolQueue.size()) continue;
        if (callSignature(m_toolQueue.at(it.value())) == signature) return false;
    }
    for (auto it = m_slotResults.constBegin(); it != m_slotResults.constEnd(); ++it) {
        if (it.key() < 0 || it.key() >= m_toolQueue.size()) continue;
        if (callSignature(m_toolQueue.at(it.key())) == signature) return false;
    }
    return true;
}

void AgentLoop::deliverSlotResult(int slot, const AgentToolResult &result, bool recordForReuse) {
    if (slot < 0 || slot >= m_toolQueue.size()) return;
    SlotResult entry;
    entry.result = result;
    entry.recordForReuse = recordForReuse;
    m_slotResults.insert(slot, entry);
    flushSlots();
}

void AgentLoop::flushSlots() {
    while (m_commitIndex < m_nextToolCall && m_slotResults.contains(m_commitIndex)) {
        if (m_commitIndex >= m_toolQueue.size()) break;
        const Agent::ToolCall call = m_toolQueue.at(m_commitIndex);
        const SlotResult entry = m_slotResults.take(m_commitIndex);
        ++m_commitIndex;
        handleToolOutcome(call, entry.result, entry.recordForReuse);
    }
}

void AgentLoop::finishToolRound() {
    m_toolQueue.clear();
    m_nextToolCall = 0;
    m_commitIndex = 0;
    m_slotResults.clear();
    m_inFlight.clear();
    m_queuedApprovals.clear();
    m_pendingSlot = -1;
    const bool invokedFresh = std::exchange(m_invokedToolThisRound, false);
    const bool hadOk = std::exchange(m_hadOkThisRound, false);
    const bool hadFreshOk = std::exchange(m_hadFreshOkThisRound, false);
    const QString trippedTool = std::exchange(m_trippedFailureTool, {});

    m_reusedToolRounds = invokedFresh ? 0 : m_reusedToolRounds + 1;
    m_consecutiveFailedRounds = hadOk ? 0 : m_consecutiveFailedRounds + 1;
    m_noProgressRounds = hadFreshOk ? 0 : m_noProgressRounds + 1;

    if (m_reusedToolRounds >= kRepeatReuseWindow) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("智能体因重复调用已停止。可基于现有结果继续提问。");
        startClosingRound(error);
        return;
    }
    if (m_consecutiveFailedRounds >= kMaxConsecutiveFailedRounds) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("工具连续 %1 轮全部调用失败，已停止重试。可基于现有结果继续提问。")
                            .arg(m_consecutiveFailedRounds);
        startClosingRound(error);
        return;
    }
    if (!trippedTool.isEmpty()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("工具 %1 连续失败 %2 次，已停止重试。可基于现有结果继续提问。")
                            .arg(trippedTool)
                            .arg(m_toolFailureStreak.value(trippedTool));
        startClosingRound(error);
        return;
    }
    if (m_noProgressRounds >= kMaxNoProgressRounds) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("智能体连续 %1 轮未获得新的有效工具结果，已停止重试。可基于现有结果继续提问。")
                            .arg(m_noProgressRounds);
        startClosingRound(error);
        return;
    }
    m_toolSteps += 1;
    if (m_config.maxToolSteps > 0 && m_toolSteps > m_config.maxToolSteps) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::ToolError;
        error.message = tr("超过最大工具步数，已停止。");
        startClosingRound(error);
        return;
    }
    // 新的一轮模型请求：上一轮的「截断后翻倍重发」不跨工具步生效（#502-6）。
    m_lengthResent = false;
    m_firstTruncatedReply = {};
    setState(State::Preparing);
    beginRequest(false);
}

void AgentLoop::handleToolOutcome(const Agent::ToolCall &call, const AgentToolResult &result,
                                  bool recordForReuse) {
    const QString internalToolName = AgentToolRegistry::internalName(call.name);
    const bool reusedResult =
        result.data.value(QStringLiteral("reusedRepeat")).toBool() ||
        result.data.value(QStringLiteral("reusedEvidence")).toBool();
    if (!reusedResult) m_invokedToolThisRound = true;
    const bool okResult = result.status == AgentToolResult::Status::Ok;
    if (okResult) {
        m_hadOkThisRound = true;
        if (!reusedResult) m_hadFreshOkThisRound = true;
    }
    if (okResult) {
        if (!reusedResult) {
            m_toolFailureStreak.remove(internalToolName);
            if (!canReuseResult(call)) m_toolFailureStreak.clear();
        }
    } else if (!reusedResult && result.error.kind != Agent::ErrorKind::Cancelled) {
        // 同批去重复用的失败不重复累计，只有真实失败才推进连续失败计数（保留 #290 语义）。
        const int streak = m_toolFailureStreak.value(internalToolName, 0) + 1;
        m_toolFailureStreak.insert(internalToolName, streak);
        if (streak >= kMaxSameToolFailures && m_trippedFailureTool.isEmpty()) {
            m_trippedFailureTool = internalToolName;
        }
    }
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
    // 超限：整份落成模型可读 artifact，上下文里只留摘要与引用，模型用 artifact_read 分页取。
    // 只有本批实际下发的 tools 里有 artifact_read 才落盘（play 技能白名单没有它，模型读不回来）；
    // artifact.read 自己的返回不再二次落盘，避免一层套一层永远拿不到原文。
    // 落不成（没接 sink、没会话、配额满）就照原样发：宁可大一点，也不把结果弄丢。
    int cap = toolResultTokenCap(m_config.profile.contextWindow,
                                 qMin(m_config.profile.maxOutput, outputHardCap()),
                                 estimateCalibration());
    // 联网结果已经由工具自己裁过长度：中文网页按通用上限几乎每次都会落盘，模型得多跑一轮才读得到。
    // 放宽到历史预算的三分之一，小上下文模型照旧落盘。
    if (internalToolName.startsWith(QLatin1String("web."))) {
        cap = qMax(cap, AgentContextBuilder::budgetFor(
                            m_config.profile.contextWindow,
                            qMin(m_config.profile.maxOutput, outputHardCap())) / 3);
    }
    const bool isArtifactRead =
        internalToolName == QStringLiteral("artifact.read") ||
        internalToolName == QStringLiteral("artifact.search");
    const int estimate = AgentContextBuilder::estimateTokens(content);
    if (m_resultArtifactSink && m_hasArtifactRead && !isArtifactRead && estimate > cap) {
        // 复用只认「同一调用 + 同一份稳定 payload」：reusedRepeat 等外围标记和当次 summary
        // 不进指纹，控制器复用回来的结果照样命中同一个 artifact，但摘要保留本次的。
        QJsonObject stableData = result.data;
        stableData.remove(QStringLiteral("reusedRepeat"));
        const QJsonObject stable{{QStringLiteral("data"), stableData},
                                 {QStringLiteral("ok"), result.status == AgentToolResult::Status::Ok},
                                 {QStringLiteral("error"), result.error.toJson()}};
        const QByteArray payload = QJsonDocument(stable).toJson(QJsonDocument::Compact);
        const QString fingerprint =
            callSignature(call) + QLatin1Char('\n') +
            QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
        const bool reusableArtifact = !m_config.sessionId.isEmpty() &&
            result.status == AgentToolResult::Status::Ok && result.error.isEmpty();
        QJsonObject pointer = reusableArtifact ? m_artifactPointers.value(fingerprint) : QJsonObject{};
        if (pointer.isEmpty()) {
            // 结果里的正文已经存成模型可读 artifact（`fs.read` 的大文件）：不再把整份 JSON 再裹
            // 一层，指针直接指向那一份（#502-5）。
            const QString innerArtifact =
                result.data.value(QStringLiteral("modelArtifact")).toString();
            const QString artifactId = innerArtifact.isEmpty()
                                           ? m_resultArtifactSink(call.name, content)
                                           : innerArtifact;
            if (!artifactId.isEmpty()) {
                pointer = {{QStringLiteral("artifactId"), artifactId},
                           {QStringLiteral("chars"), content.size()},
                           {QStringLiteral("estimatedTokens"), estimate}};
                if (reusableArtifact) rememberArtifact(fingerprint, pointer);
            }
        }
        if (!pointer.isEmpty()) {
            pointer.insert(QStringLiteral("tool"), QStringLiteral("artifact_read"));
            // `length` 的单位是字符：给模型的上限按字符算（#502-5）。
            const int charCap = toolResultCharCap(m_config.profile.contextWindow,
                                                  qMin(m_config.profile.maxOutput, outputHardCap()),
                                                  estimateCalibration());
            pointer.insert(QStringLiteral("suggestedLength"), charCap);
            QString hint = QStringLiteral("结果超过单次上限，整份存成模型可读 artifact：可用 artifact_search 按关键词定位，或用 artifact_read 按 offset / length 分页读，每页 length 建议不超过 %1。").arg(charCap);  // i18n-ignore
            // 关键字段摆进指针：验证失败这类结果不用再 artifact_search 一趟就能判断下一步。
            const QJsonObject keyFields = keyFieldsFor(internalToolName, result.data);
            if (!keyFields.isEmpty()) {
                pointer.insert(QStringLiteral("keyFields"), keyFields);
                hint += QStringLiteral("keyFields 是这份结果的关键字段，先按它判断下一步，需要细节再回读。");  // i18n-ignore
            }
            // 预算、证据编号、错误码统一保留：丢了它们模型不知道自己还能调几次、该引用哪个证据。
            const QJsonObject preserved = preservedPointerFields(result.data, kPointerEvidenceLimit);
            for (auto it = preserved.constBegin(); it != preserved.constEnd(); ++it) {
                if (!pointer.contains(it.key())) pointer.insert(it.key(), it.value());
            }
            pointer.insert(QStringLiteral("hint"), hint);
            body = QJsonObject{{QStringLiteral("ok"), result.status == AgentToolResult::Status::Ok},
                               {QStringLiteral("summary"), result.summary},
                               {QStringLiteral("data"), pointer},
                               {QStringLiteral("truncated"), true}};
            if (!result.error.isEmpty()) body.insert(QStringLiteral("error"), result.error.toJson());
            content = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
        }
    }
    // 自动附上的 skill 正文（#317 E1）走 `attachedSkills`：在截断/落 artifact 之后才拼进正文，
    // 所以超过工具结果上限也不会被截掉，也不会把整份结果挤成 artifact。
    if (!result.attachedSkills.isEmpty()) {
        body.insert(QStringLiteral("attachedSkills"), result.attachedSkills);
        content = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
    }
    toolMessage.content = content;
    m_history.append(toolMessage);
    m_sessionToolCalls += 1;
    // 复用来的那一份不再写回两张表：否则下次复用会拿带着「已复用」前缀的摘要再叠一层（#294-1）。
    // 接了执行控制器（allowsResultReuse() == false）时不再在 Loop 侧重复维护第二份缓存。
    const bool loopCachesReuse =
        m_toolEngine != nullptr && m_toolEngine->allowsResultReuse(call);
    if (recordForReuse && canReuseResult(call) && loopCachesReuse) {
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
           name != QStringLiteral("artifact.read") &&
           name != QStringLiteral("artifact.search") &&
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

bool AgentLoop::reuseRepeatedResult(const Agent::ToolCall &call, AgentToolResult *reused) {
    if (reused == nullptr) return false;
    const QString signature = callSignature(call);
    for (auto entry = m_recentResults.crbegin(); entry != m_recentResults.crend(); ++entry) {
        if (entry->first != signature) continue;
        if (entry->second.status != AgentToolResult::Status::Ok) return false;
        AgentToolResult copy = entry->second;
        // 两张表里存的一律是**原样**结果（只有 `recordForReuse` 那一发会写进去），所以这句
        // 说明不会随「复用再被复用」一层层往上叠（#294-1）。
        copy.summary = tr("与上一次调用参数相同，已复用上次结果（未重新执行）。") +
                       (copy.summary.isEmpty() ? QString() : QLatin1Char('\n') + copy.summary);
        copy.data.insert(QStringLiteral("reusedRepeat"), true);
        *reused = copy;
        return true;
    }
    return false;
}

bool AgentLoop::reuseBatchResult(const Agent::ToolCall &call, AgentToolResult *reused) {
    if (reused == nullptr) return false;
    const auto found = m_batchResults.constFind(callSignature(call));
    if (found == m_batchResults.constEnd()) return false;
    AgentToolResult copy = found.value();
    copy.summary = tr("与本轮上一次调用参数相同，已复用上次结果（未重新执行）。") +
                   (copy.summary.isEmpty() ? QString() : QLatin1Char('\n') + copy.summary);
    copy.data.insert(QStringLiteral("reusedRepeat"), true);
    *reused = copy;
    return true;
}

void AgentLoop::resolveSessionApproval() {
    if (m_state != State::AwaitingApproval || m_toolEngine == nullptr) return;
    const QString approvalId = m_approvalId;
    const bool coversBatch = m_batchCardCovers;
    m_approvalId.clear();
    m_batchCardCovers = false;
    if (coversBatch) m_batchApproved = true;
    setState(State::ExecutingTool);
    const AgentToolResult result = m_toolEngine->resolveSessionApproval(approvalId);
    const Agent::ToolCall call = m_pendingCall;
    const int slot = m_pendingSlot;
    m_pendingCall = {};
    m_pendingSlot = -1;
    if (result.status == AgentToolResult::Status::Pending) {
        m_inFlight.insert(call.id, slot);
    } else {
        deliverSlotResult(slot, result);
    }
    if (showNextQueuedApproval()) return;
    processToolCalls();
}

void AgentLoop::resolveApproval(bool approved) {
    if (m_state != State::AwaitingApproval || m_toolEngine == nullptr) return;
    const QString approvalId = m_approvalId;
    const bool coversBatch = approved && m_batchCardCovers;
    m_approvalId.clear();
    m_batchCardCovers = false;
    if (coversBatch) m_batchApproved = true;
    setState(State::ExecutingTool);
    const AgentToolResult result = m_toolEngine->resolveApproval(approvalId, approved);
    const Agent::ToolCall call = m_pendingCall;
    const int slot = m_pendingSlot;
    m_pendingCall = {};
    m_pendingSlot = -1;
    if (result.status == AgentToolResult::Status::Pending) {
        // 批准之后才开始真正的异步调用：等 sink 回来再推进。
        m_inFlight.insert(call.id, slot);
    } else {
        deliverSlotResult(slot, result);
    }
    if (showNextQueuedApproval()) return;
    processToolCalls();
}

bool AgentLoop::showNextQueuedApproval() {
    if (m_toolEngine == nullptr) return false;
    while (!m_queuedApprovals.isEmpty()) {
        const QueuedApproval next = m_queuedApprovals.takeFirst();
        if (next.slot < 0 || next.slot >= m_toolQueue.size()) continue;
        if (!handleApprovalRequired(next.slot, next.call, next.result)) return true;
    }
    return false;
}

void AgentLoop::invalidateRequest() {
    m_generation += 1;
    m_compactionStart = 0;
    m_sentRequest = {};
    m_lastRawEstimate = 0;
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
    // 取消 / 换代 / 收尾之后在飞的表已经清空：迟到的结果直接丢。
    const auto found = m_inFlight.constFind(call.id);
    if (found == m_inFlight.constEnd()) return;
    const int slot = found.value();
    m_inFlight.remove(call.id);
    if (slot < 0 || slot >= m_toolQueue.size()) return;
    if (result.status == AgentToolResult::Status::ApprovalRequired) {
        // 异步工具也能在结果里要一次审批：先查一次在线列表、查回来再弹确认卡那一类
        // （`play.install` 装 Fabric 时要先查 Fabric API 的默认版）。与同步那一趟走同一个出口：
        // 本批已被上一张合并卡盖住就直接放行，否则挂起并把本批还能并进同一张卡的那几条列上去。
        if (m_state == State::AwaitingApproval) {
            // 卡上已经有一张：这一发先排队，批完前一张再按同一出口处理（已并卡批准时自动放行）。
            QueuedApproval queued;
            queued.slot = slot;
            queued.call = m_toolQueue.at(slot);
            queued.result = result;
            m_queuedApprovals.append(queued);
            return;
        }
        if (!handleApprovalRequired(slot, m_toolQueue.at(slot), result)) return;
        processToolCalls();
        return;
    }
    deliverSlotResult(slot, result);
    processToolCalls();
}

void AgentLoop::cancel() {
    if (!busy() || m_cancelled) return;
    m_cancelled = true;
    m_batchApproved = false;
    m_batchCardCovers = false;
    m_closingRound = false;
    m_closingError = {};
    // 并发时挑槽位最靠前的那一发标「已中断」：其余的按「本轮已结束」补齐。
    int interruptedSlot = -1;
    for (auto it = m_inFlight.constBegin(); it != m_inFlight.constEnd(); ++it) {
        if (interruptedSlot < 0 || it.value() < interruptedSlot) interruptedSlot = it.value();
    }
    const QString interruptedId =
        interruptedSlot >= 0 && interruptedSlot < m_toolQueue.size()
            ? m_toolQueue.at(interruptedSlot).id
            : QString();
    m_inFlight.clear();
    m_slotResults.clear();
    m_queuedApprovals.clear();
    m_commitIndex = 0;
    m_pendingSlot = -1;
    if (m_toolEngine != nullptr) m_toolEngine->cancelPending();
    m_approvalId.clear();
    m_pendingCall = {};
    m_toolQueue.clear();
    m_nextToolCall = 0;
    invalidateRequest();
    if (!m_firstTruncatedReply.id.isEmpty()) m_assistant = std::exchange(m_firstTruncatedReply, {});
    // 只有请求在途（这一条 assistant 还在流）时才标中断：压缩、工具执行、待审批阶段取消时，
    // 上一步已经完成的 assistant 不能被改标成中断、把历史与界面覆盖掉（#502-6）。
    const bool streaming = m_assistant.status == Agent::MessageStatus::Streaming;
    if (streaming) {
        m_assistant.status = Agent::MessageStatus::Interrupted;
        appendAssistantToHistory();
    }
    closePendingToolCalls({}, interruptedId);
    setState(State::Cancelled);
    if (streaming) emit assistantUpdated(m_assistant);
    emit turnFinished(m_assistant);
}
