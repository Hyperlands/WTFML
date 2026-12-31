/**
 * @file AgentLoopTests.cpp
 * @brief 无工具 loop：文本→完成、重试、取消、部分流不自动重发、无 key 报错。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentExecutionController.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/AgentProviderAdapters.hpp"
#include "agent/AgentRedaction.hpp"
#include "agent/AgentTool.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSet>
#include <QThread>
#include <QTimer>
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

class FakeModelClient : public AgentModelClient {
public:
    explicit FakeModelClient(QObject *parent = nullptr) : AgentModelClient(parent) {}

    void start(const Agent::ModelRequest &request) override {
        starts += 1;
        requests.append(request);
        // 压缩请求先回一段固定摘要，不占 behaviours 的档位；可用 compactBehaviours / holdCompaction 控行为。
        if (request.purpose == QStringLiteral("compaction")) {
            if (holdCompaction) {
                heldCompactionId = request.requestId;
                return;
            }
            const int compactMode = compactBehaviours.isEmpty() ? 0 : compactBehaviours.takeFirst();
            QTimer::singleShot(0, this, [this, request, compactMode] {
                if (compactMode == 503) {
                    emit failed(request.requestId,
                                Agent::Error{Agent::ErrorKind::Network,
                                             QStringLiteral("模型服务暂时不可用（HTTP 503）。"),
                                             503, -1, true});
                    return;
                }
                if (compactMode == 400) {
                    emit failed(request.requestId,
                                Agent::Error{Agent::ErrorKind::ContextOverflow,
                                             QStringLiteral("context_length_exceeded"),
                                             400, -1, false});
                    return;
                }
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content = compactionReplyText;
                reply.message.status = Agent::MessageStatus::Complete;
                reply.finishReason = compactionFinishReason;
                emit finished(request.requestId, reply);
            });
            return;
        }
        const int mode = behaviours.isEmpty() ? 0 : behaviours.takeFirst();
        // 收尾轮（不带工具表）：默认回一句结论；1 = 请求失败；2 = 只回工具调用、没正文。
        if (request.purpose == QStringLiteral("closing")) {
            const int closingMode = closingBehaviours.isEmpty() ? 0 : closingBehaviours.takeFirst();
            QTimer::singleShot(0, this, [this, request, closingMode] {
                if (closingMode == 1) {
                    emit failed(request.requestId,
                                Agent::Error{Agent::ErrorKind::Network,
                                             QStringLiteral("收尾请求失败"), 0, -1, true});
                    return;
                }
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.status = Agent::MessageStatus::Complete;
                if (closingMode == 2) {
                    Agent::ToolCall call;
                    call.id = QStringLiteral("closing-call");
                    call.name = QStringLiteral("fs.list");
                    reply.message.toolCalls.append(call);
                } else {
                    reply.message.content = closingReplyText;
                }
                emit finished(request.requestId, reply);
            });
            return;
        }
        if (!scriptedRounds.isEmpty()) {
            const QList<Agent::ToolCall> calls = scriptedRounds.takeFirst();
            QTimer::singleShot(0, this, [this, request, calls] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.status = Agent::MessageStatus::Complete;
                reply.message.content = scriptedContent;
                reply.message.toolCalls = calls;
                emit finished(request.requestId, reply);
            });
            return;
        }
        if (useTools && starts > toolStarts && toolRounds < toolRoundLimit) {
            ++toolRounds;
            QTimer::singleShot(0, this, [this, request] {
                if (toolRoundPartialDeltas) {
                    // 工具轮先流出一段正文与推理再收尾（#292-3：截断时要留下已收到的内容）。
                    emit textDelta(request.requestId, QStringLiteral("半截正文"));
                    emit reasoningDelta(request.requestId, QStringLiteral("半截推理"));
                }
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content.clear();
                reply.message.status = Agent::MessageStatus::Complete;
                for (int i = 0; i < qMax(1, toolCallsPerRound); ++i) {
                    Agent::ToolCall call;
                    call.id = QStringLiteral("call-%1").arg((toolRounds - 1) * toolCallsPerRound + i + 1);
                    call.name = nextToolNames.isEmpty() ? toolName : nextToolNames.takeFirst();
                    // 每轮换一个路径：默认同一个参数会被 `AgentLoop` 的去重（kRepeatReuseWindow）
                    // 直接复用，测不到"不设限"那一条。
                    call.arguments = call.name == QLatin1String("artifact_read")
                        ? QJsonObject{{QStringLiteral("artifactId"), QStringLiteral("artifact-1")}}
                        : QJsonObject{{QStringLiteral("path"),
                                       QStringLiteral("dir-%1").arg(repeatArguments ? 1 : toolRounds)}};
                    reply.message.toolCalls.append(call);
                }
                reply.usage = Agent::Usage{reportedPromptTokens, 2, usageEstimated};
                if (!finishReasons.isEmpty()) reply.finishReason = finishReasons.takeFirst();
                emit finished(request.requestId, reply);
            });
            return;
        }
        QTimer::singleShot(0, this, [this, request, mode] {
            if (mode == 1) {
                emit failed(request.requestId,
                            Agent::Error{Agent::ErrorKind::Network, QStringLiteral("断网"),
                                         0, -1, true});
                return;
            }
            if (mode == 2) {
                emit textDelta(request.requestId, QStringLiteral("半截"));
                emit failed(request.requestId,
                            Agent::Error{Agent::ErrorKind::Network, QStringLiteral("流中断"),
                                         0, -1, true});
                return;
            }
            if (mode == 3) {
                emit failed(request.requestId,
                            Agent::Error{Agent::ErrorKind::ContextOverflow,
                                         QStringLiteral("This model's maximum context length is 8192 tokens."),
                                         400, -1, false});
                return;
            }
            emit textDelta(request.requestId, QStringLiteral("你"));
            emit textDelta(request.requestId, QStringLiteral("好"));
            Agent::ModelReply reply;
            reply.message.role = Agent::Role::Assistant;
            reply.message.content = QStringLiteral("你好");
            reply.message.status = Agent::MessageStatus::Complete;
            reply.usage = Agent::Usage{reportedPromptTokens, 2, usageEstimated};
            if (!finishReasons.isEmpty()) reply.finishReason = finishReasons.takeFirst();
            if (!reasoningTexts.isEmpty()) reply.message.reasoning = reasoningTexts.takeFirst();
            if (!replyTexts.isEmpty()) {
                // 按剧本给正文：截断重发两次拿到的长短不一时用（#502-6）。
                const QString scripted = replyTexts.takeFirst();
                reply.message.content = scripted;
                emit textDelta(request.requestId, scripted);
            }
            emit finished(request.requestId, reply);
        });
    }
    void cancel(const QString &requestId) override { cancelled.append(requestId); }
    void testConnection(const Agent::ModelRequest &) override {}
    void deliverLateCompaction(const QString &requestId, const QString &summary) {
        Agent::ModelReply reply;
        reply.message.role = Agent::Role::Assistant;
        reply.message.content = summary;
        reply.message.status = Agent::MessageStatus::Complete;
        emit finished(requestId, reply);
    }

    int starts = 0;
    int toolRounds = 0;
    /// 连续发几轮工具调用（默认 1 = 老行为：只发一次，之后收尾）。
    int toolRoundLimit = 1;
    /// 一次回复里发几条工具调用（默认 1）；参数都一样，用来测同一批里的同参重复。
    int toolCallsPerRound = 1;
    /// 按剧本一轮一轮发工具调用（每条回复用掉一份）。非空时优先于 `useTools`。
    QList<QList<Agent::ToolCall>> scriptedRounds;
    /// 剧本那一轮 assistant 的正文（和工具调用一起，用来测"正文 + 工具"的形状）。
    QString scriptedContent;
    bool useTools = false;
    /// 前 N 次请求只回文本，第 N+1 次起才回工具调用（#292-3：截断重发后的工具续轮）。0 = 默认老行为。
    int toolStarts = 0;
    /// 工具轮按顺序取工具名（#292 回读用例：第一轮 fs.list、第二轮 artifact.read）；空 = 用 toolName。
    QStringList nextToolNames;
    /// 每次文本回复带的推理文本，按顺序消耗（#292-3：截断保留推理）。
    QStringList reasoningTexts;
    /// 每次文本回复的正文，按顺序消耗；空 = 默认「你好」（#502-6：两次截断比长短）。
    QStringList replyTexts;
    /// 压缩请求回复的 `finish_reason`（空 = 不带）。
    QString compactionFinishReason;
    /// 工具轮收尾前先流出一段正文与推理（#292-3/4：截断重发时要留住首次已收到的内容）。
    bool toolRoundPartialDeltas = false;
    bool repeatArguments = false;
    bool holdCompaction = false;
    QString heldCompactionId;
    QString compactionReplyText = QStringLiteral("HAND-OFF SUMMARY");
    QString toolName = QStringLiteral("fs.list");
    /// 服务端回报的输入 token；在线校准拿它跟本机估算比。
    qint64 reportedPromptTokens = 10;
    /// 回报的 usage 是否标记为估算值（#292-5：estimated 的用量不参与校准）。
    bool usageEstimated = false;
    /// 每次回复的 `finish_reason`，按顺序消耗；空 = 不带这个字段。
    QStringList finishReasons;
    QList<int> behaviours;
    QList<int> compactBehaviours;
    /// 收尾轮的行为：0 = 回一句结论；1 = 请求失败；2 = 只回工具调用、没正文。
    QList<int> closingBehaviours;
    QString closingReplyText = QStringLiteral("结论：现有证据够，缺的是 X。");
    QList<Agent::ModelRequest> requests;
    QStringList cancelled;
};

class FakeToolEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        ++schemaReads;
        if (!inventory.isEmpty()) return inventory;
        return QJsonArray{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &) override {
        invokeCount += 1;
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a1")},
                                      {QStringLiteral("tool"), QStringLiteral("fs.list")}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        resolvedCount += 1;
        AgentToolResult result;
        if (approved) {
            result.status = AgentToolResult::Status::Ok;
            result.summary = QStringLiteral("目录元数据");
            result.data = QJsonObject{{QStringLiteral("entries"), 2}};
        } else {
            result.status = AgentToolResult::Status::Error;
            result.summary = QStringLiteral("用户拒绝");
            result.error.kind = Agent::ErrorKind::ApprovalDenied;
            result.error.message = result.summary;
        }
        return result;
    }
    void cancelPending() override { cancelled = true; }
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list");
    }
    int invokeCount = 0;
    int resolvedCount = 0;
    mutable int schemaReads = 0;
    QJsonArray inventory;
    bool cancelled = false;
};

/// 每发都要审批的只读引擎：`batchMergeable` 决定这些卡能不能并成一张。
class BatchApprovalEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        return QJsonArray{
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_list")}}}},
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_read")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        ++invokeCount;
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a-") + call.id},
                                      {QStringLiteral("tool"), call.name},
                                      {QStringLiteral("batchMergeable"), mergeable}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        ++resolvedCount;
        AgentToolResult result;
        result.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
        result.summary = QStringLiteral("已放行");
        return result;
    }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list") || internalName == QStringLiteral("fs.read");
    }
    int invokeCount = 0;
    int resolvedCount = 0;
    bool mergeable = true;
};

/// 异步引擎：invoke 立刻回 Pending，结果从 completion sink 回来（MCP 就是这个形状）。
class AsyncFakeEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        return QJsonArray{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &) override {
        ++invokeCount;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Pending;
        result.summary = QStringLiteral("等异步结果");
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        ++resolvedCount;
        AgentToolResult result;
        if (approved) {
            result.status = AgentToolResult::Status::Ok;
            result.summary = QStringLiteral("异步批准");
        } else {
            result.status = AgentToolResult::Status::Error;
            result.summary = QStringLiteral("用户拒绝");
            result.error.kind = Agent::ErrorKind::ApprovalDenied;
            result.error.message = result.summary;
        }
        return result;
    }
    void cancelPending() override { cancelled = true; }
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list");
    }
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 异步回来的结果里要一次审批（`play.install` 先查在线列表再弹卡就是这个形状）。
    void deliverApproval(const QString &toolName) {
        Agent::ToolCall call;
        call.id = QStringLiteral("call-1");
        call.name = toolName;
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a-async")},
                                      {QStringLiteral("tool"), toolName}};
        if (m_sink) m_sink(call, result);
    }
    void deliver(const QString &toolName) {
        Agent::ToolCall call;
        call.id = QStringLiteral("call-1");
        call.name = toolName;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("异步完成");
        result.data = QJsonObject{{QStringLiteral("entries"), 3}};
        if (m_sink) m_sink(call, result);
    }

    int invokeCount = 0;
    int resolvedCount = 0;
    bool cancelled = false;
    AgentToolSink m_sink;
};

/// #500：`fs.list` 同步要一张可并卡的审批；`fs.read` 先回 Pending、回来再要一张可并卡的审批。
class AsyncBatchEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        return QJsonArray{
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_list")}}}},
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_read")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        ++invokeCount;
        const QString internal = AgentToolRegistry::internalName(call.name);
        if (internal == QStringLiteral("fs.read")) {
            asyncCall = call;
            AgentToolResult result;
            result.status = AgentToolResult::Status::Pending;
            result.summary = QStringLiteral("等异步结果");
            return result;
        }
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a-") + call.id},
                                      {QStringLiteral("tool"), call.name},
                                      {QStringLiteral("batchMergeable"), true}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool approved) override {
        ++resolvedCount;
        AgentToolResult result;
        result.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
        result.summary = QStringLiteral("已放行");
        return result;
    }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list") || internalName == QStringLiteral("fs.read");
    }
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    /// 异步那一发回来要一次审批（可并卡）。
    void deliverApproval() {
        AgentToolResult result;
        result.status = AgentToolResult::Status::ApprovalRequired;
        result.summary = QStringLiteral("需要审批");
        result.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a-async")},
                                      {QStringLiteral("tool"), asyncCall.name},
                                      {QStringLiteral("batchMergeable"), true}};
        if (m_sink) m_sink(asyncCall, result);
    }

    int invokeCount = 0;
    int resolvedCount = 0;
    Agent::ToolCall asyncCall;
    AgentToolSink m_sink;
};

class CountingEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        return QJsonArray{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &) override {
        ++invokeCount;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QStringLiteral("无法开始查询版本列表。");
        result.error.kind = Agent::ErrorKind::ToolError;
        result.error.message = result.summary;
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list");
    }
    int invokeCount = 0;
};

class BigResultEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        QJsonArray tools{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
        // #292-2：当前技能白名单里有没有下发 artifact_read（线上名）。只有它在外置才有意义。
        if (advertiseArtifactRead) {
            tools.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("function")},
                {QStringLiteral("function"),
                 QJsonObject{{QStringLiteral("name"), QStringLiteral("artifact_read")}}}});
        }
        return tools;
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        ++invokeCount;
        lastCall = call;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("依赖图：87 个模组、381 条边");
        result.data = QJsonObject{{QStringLiteral("nodes"), payload.isEmpty() ? QString(payloadChars, QLatin1Char('x')) : payload}};
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool) override {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Error;
        result.summary = QStringLiteral("不审批");
        return result;
    }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list");
    }
    int invokeCount = 0;
    int payloadChars = 60000;
    QString payload;  ///< 非空时代替 `payloadChars` 个 x
    bool advertiseArtifactRead = true;
    Agent::ToolCall lastCall;
};

/// 按调用回一份现成结果的引擎（结果体量远超单次上限，`data` 里带指针要取的关键字段）。
class ScriptedResultEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        QJsonArray tools;
        for (const QString &wire : {QStringLiteral("repair_verify"),
                                    QStringLiteral("mods_listVersions"),
                                    QStringLiteral("logs_readRange"),
                                    QStringLiteral("fs_list")}) {
            tools.append(QJsonObject{
                {QStringLiteral("type"), QStringLiteral("function")},
                {QStringLiteral("function"), QJsonObject{{QStringLiteral("name"), wire}}}});
        }
        // 指针只在模型本批能读回 artifact 时才落盘（#292-2）。
        tools.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("artifact_read")}}}});
        return tools;
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        ++invokeCount;
        lastCall = call;
        return result;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("repair.verify") ||
               internalName == QStringLiteral("mods.listVersions") ||
               internalName == QStringLiteral("logs.readRange") ||
               internalName == QStringLiteral("fs.list");
    }
    int invokeCount = 0;
    Agent::ToolCall lastCall;
    AgentToolResult result;
};

/// 批准前 @p approvals 张卡，然后等这一轮收尾（Completed / Failed）。
void settleApprovals(AgentLoop &loop, int approvals, int timeoutMs = 2000) {
    QElapsedTimer clock;
    clock.start();
    int granted = 0;
    while (clock.elapsed() < timeoutMs) {
        if (loop.state() == AgentLoop::State::AwaitingApproval && granted < approvals) {
            loop.resolveApproval(true);
            ++granted;
            continue;
        }
        if (loop.state() == AgentLoop::State::Completed ||
            loop.state() == AgentLoop::State::Failed) {
            return;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
}

bool waitFor(const std::function<bool()> &predicate, int timeoutMs = 2000) {
    QElapsedTimer clock;
    clock.start();
    while (!predicate() && clock.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    return predicate();
}

Agent::Message user(const QString &text) {
    Agent::Message message;
    message.id = QStringLiteral("u1");
    message.role = Agent::Role::User;
    message.content = text;
    message.status = Agent::MessageStatus::Complete;
    message.createdAt = QDateTime::currentDateTimeUtc();
    return message;
}

/// 一轮「模型发一条工具调用 → 引擎回一份超限结果」的收尾事实。
struct OversizeRun {
    bool done = false;
    QString toolContent;
    QStringList sunk;
};

/// 跑一轮超限结果：返回那一条 tool 消息的正文与落盘次数（供 B2 指针断言用）。
OversizeRun runOversizeTool(const QString &wireToolName, const AgentToolResult &result) {
    FakeModelClient client;
    client.scriptedRounds.append(QList<Agent::ToolCall>{
        {QStringLiteral("call-1"), wireToolName, {}}});
    ScriptedResultEngine engine;
    engine.result = result;
    AgentLoop loop(&client);
    loop.setToolEngine(&engine);
    AgentLoop::Config config;
    config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    config.profile.model = QStringLiteral("m");
    config.profile.contextWindow = 8192;
    config.profile.maxOutput = 512;
    config.apiKey = QStringLiteral("k");
    config.sessionId = QStringLiteral("key-fields");
    loop.setConfig(config);
    loop.setRetryDelaysForTest({0, 0});
    OversizeRun run;
    loop.setResultArtifactSink([&run](const QString &, const QString &) {
        run.sunk.append(QStringLiteral("artifact-1"));
        return QStringLiteral("artifact-1");
    });
    loop.setHistory({user(QStringLiteral("看这份大结果"))});
    loop.start();
    run.done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
    for (const Agent::Message &message : loop.history()) {
        if (message.role == Agent::Role::Tool) run.toolContent = message.content;
    }
    return run;
}

/// 那一条 tool 消息里的指针（`data`）。
QJsonObject pointerOf(const OversizeRun &run) {
    return QJsonDocument::fromJson(run.toolContent.toUtf8()).object()
        .value(QStringLiteral("data")).toObject();
}

/// 并发只读引擎（#499 第 2 项）：`fs.list` 立刻回 Pending 并声明可并发；`fs.write` 同步回结果。
class ConcurrentFakeEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        return QJsonArray{
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_list")}}}},
            QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_write")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &call) override {
        invoked.append(call.id);
        if (AgentToolRegistry::internalName(call.name) == QStringLiteral("fs.write")) {
            AgentToolResult written;
            written.status = AgentToolResult::Status::Ok;
            written.summary = QStringLiteral("已写入");
            return written;
        }
        AgentToolResult pending;
        pending.status = AgentToolResult::Status::Pending;
        pending.summary = QStringLiteral("等异步结果");
        return pending;
    }
    AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
    void cancelPending() override {}
    bool handles(const QString &internalName) const override {
        return internalName == QStringLiteral("fs.list") || internalName == QStringLiteral("fs.write");
    }
    void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
    bool allowsConcurrentRead(const Agent::ToolCall &call) const override {
        return AgentToolRegistry::internalName(call.name) == QStringLiteral("fs.list");
    }
    void deliver(const QString &callId) {
        Agent::ToolCall call;
        call.id = callId;
        call.name = QStringLiteral("fs.list");
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("异步完成");
        result.data = QJsonObject{{QStringLiteral("entries"), 1}};
        if (m_sink) m_sink(call, result);
    }

    QStringList invoked;
    AgentToolSink m_sink;
};

}  // namespace

void runAgentLoopTests() {
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        Agent::Message old;
        old.role = Agent::Role::Assistant;
        old.id = QStringLiteral("legacy-assistant");
        old.toolCalls = {{QStringLiteral("legacy-call"), QStringLiteral("fs_list"), {}}};
        loop.setHistory({user(QStringLiteral("before")), old, user(QStringLiteral("continue"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.constLast().messages.size() == 4 &&
                  client.requests.constLast().messages.at(2).role == Agent::Role::Tool &&
                  client.requests.constLast().messages.at(2).toolCallId == QStringLiteral("legacy-call"),
              "Loop：发送旧会话时补齐缺失的工具结果，不重执行工具");

        // #293-4：`setHistory()` 补出来的结果与 `pairToolMessages()` 的划批一致 ——
        // 同一条 assistant 的两个调用只回来一个时，补一条错误结果，而**不是**把调用剪掉；
        // 经配对清洗之后两个调用都还在，各有一条结果。
        {
            Agent::Message partial;
            partial.role = Agent::Role::Assistant;
            partial.id = QStringLiteral("legacy-partial");
            partial.toolCalls = {{QStringLiteral("pc-1"), QStringLiteral("fs_list"), {}},
                                 {QStringLiteral("pc-2"), QStringLiteral("fs_list"), {}}};
            Agent::Message onlyFirst;
            onlyFirst.id = QStringLiteral("pc-t1");
            onlyFirst.role = Agent::Role::Tool;
            onlyFirst.toolCallId = QStringLiteral("pc-1");
            onlyFirst.toolName = QStringLiteral("fs_list");
            onlyFirst.content = QStringLiteral("{}");
            FakeModelClient partialClient;
            AgentLoop partialLoop(&partialClient);
            partialLoop.setHistory({user(QStringLiteral("before")), partial, onlyFirst,
                                    user(QStringLiteral("continue"))});
            const QList<Agent::Message> normalized = partialLoop.history();
            int toolResults = 0;
            for (const Agent::Message &message : normalized) {
                if (message.role == Agent::Role::Tool) ++toolResults;
            }
            check(toolResults == 2, "#293-4 setHistory 给每个调用都补一条结果",
                  QString::number(toolResults));
            const QList<Agent::Message> paired =
                AgentContextBuilder::pairToolMessages(normalized);
            int keptCalls = 0;
            for (const Agent::Message &message : paired) {
                if (message.role != Agent::Role::System) {
                    keptCalls += int(message.toolCalls.size());
                }
            }
            check(keptCalls == 2, "#293-4 配对清洗之后两个调用都还在（与 setHistory 同一套划批）",
                  QString::number(keptCalls));
        }
    }
    {
        FakeModelClient client;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("inventory-session");
        const auto tool = [](const QString &name) {
            return QJsonObject{{QStringLiteral("function"), QJsonObject{{QStringLiteral("name"), name}}}};
        };
        const auto first = tool(QStringLiteral("a"));
        const auto second = tool(QStringLiteral("z"));
        const auto oldMcp = tool(QStringLiteral("mcp__z__old"));
        const auto newMcp = tool(QStringLiteral("mcp__a__new"));
        engine.inventory = QJsonArray{oldMcp, second, first};
        const auto send = [&] {
            loop.setConfig(config);
            loop.setHistory({user(QStringLiteral("hi"))});
            loop.start();
            return waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        };
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, oldMcp},
              "Loop：工具声明按内置、MCP 及名称排序");
        engine.inventory = QJsonArray{newMcp, first, second, oldMcp};
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, oldMcp, newMcp},
              "Loop：同会话新发现的 MCP 追加，现有声明保持位置");
        config.profile.model = QStringLiteral("another");
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, newMcp, oldMcp},
              "Loop：换模型时独立建立工具声明");
        engine.inventory = QJsonArray{newMcp, first, second};
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, newMcp},
              "Loop：移除 MCP 后不再发送其声明");
    }
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        QObject::connect(&loop, &AgentLoop::stateChanged, &loop, [&](AgentLoop::State state) {
            if (state == AgentLoop::State::Requesting) loop.cancel();
        });
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        check(loop.state() == AgentLoop::State::Cancelled && client.starts == 0,
              "Loop：发出请求前同步停止不发送 HTTP 请求");
    }
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.systemPrompt = QStringLiteral("system");
        loop.setConfig(config);
        Agent::Message finished;
        QObject::connect(&loop, &AgentLoop::turnFinished, &loop,
                         [&finished](const Agent::Message &message) { finished = message; });
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop：文本流完成后进入 Completed");
        check(finished.content == QStringLiteral("你好") &&
                  finished.status == Agent::MessageStatus::Complete,
              "Loop：合并 delta 成完整回复", finished.content);
        check(loop.history().size() == 2 && loop.history().constLast().role == Agent::Role::Assistant,
              "Loop：完成后历史追加 assistant");
        check(client.starts == 1, "Loop：只发一次请求");
        check(client.requests.constFirst().systemPrompt == config.systemPrompt,
              "Loop：发出配置中的系统提示", client.requests.constFirst().systemPrompt);

        // 界面语言随新 user 的快照发出，切换翻译后系统提示仍能复用同一前缀。
        EnglishUiTranslator translator;
        QCoreApplication::installTranslator(&translator);
        QList<Agent::Message> secondHistory = loop.history();
        Agent::Message next = user(QStringLiteral("hi again"));
        next.modelContext = AgentContextBuilder::runtimeContextLine();
        secondHistory.append(next);
        loop.setHistory(secondHistory);
        loop.start();
        check(waitFor([&] { return client.starts == 2 && loop.state() == AgentLoop::State::Completed; }),
              "Loop：切语言后第二轮完成");
        check(client.starts == 2 && client.requests.constLast().systemPrompt == config.systemPrompt &&
                  client.requests.constLast().messages.constLast().modelContext ==
                      QStringLiteral("Interface language: English"),
              "Loop：切换语言后沿用系统提示并保留新 user 的快照");
        QCoreApplication::removeTranslator(&translator);
    }
    {
        FakeModelClient client;
        client.behaviours = {1, 0};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop：首字节前网络失败自动重试后完成");
        check(client.starts == 2, "Loop：重试一次", QString::number(client.starts));
    }
    {
        FakeModelClient client;
        client.behaviours = {2};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }),
              "Loop：流已开始后失败进入 Failed");
        check(client.starts == 1, "Loop：已有文本时不自动重发");
        check(loop.history().constLast().status == Agent::MessageStatus::Interrupted,
              "Loop：保留部分文本并标为中断");
        check(loop.history().constLast().content == QStringLiteral("半截"),
              "Loop：中断时保留已收到文本");
    }
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        check(loop.busy(), "Loop：发出后处于 busy");
        loop.cancel();
        check(!loop.busy() && loop.state() == AgentLoop::State::Cancelled,
              "Loop：取消后立即回到非 busy / Cancelled");
        check(!client.cancelled.isEmpty(), "Loop：取消会通知客户端");
        check(loop.history().constLast().status == Agent::MessageStatus::Interrupted,
              "Loop：取消保留中断消息");
    }
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey.clear();
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("hi"))});
        Agent::Error error;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&error](const Agent::Error &value) { error = value; });
        loop.start();
        check(error.kind == Agent::ErrorKind::NoConfiguration,
              "Loop：没有 API Key 时拒绝发送");
        check(client.starts == 0, "Loop：配置不完整时不发网络请求");
    }
    {
        FakeModelClient client;
        client.behaviours = {1, 0};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("hi"))});
        loop.start();
        waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(client.requests.size() == 2 &&
                  client.requests.at(1).messages.constLast().role == Agent::Role::User,
              "Loop：重试请求仍以同一条 user 结尾（不重复追加）");
    }
    {
        // 发送前估算达到输入预算的 85%：先发一次不带工具的压缩请求，再用摘要 + 当前用户
        // 消息发正式请求；本轮不结束。
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1712;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("session-a");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QList<Agent::Message> history;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 600 : 115, QChar(u'文')));
            message.id = QStringLiteral("message-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        QString compactedSummary;
        QObject::connect(&loop, &AgentLoop::compacted, &loop,
                         [&compactedSummary](const AgentContextCompactor::State &state) {
                             compactedSummary = state.summary;
                         });
        loop.start();
        const auto completed = [&] { return loop.state() == AgentLoop::State::Completed; };
        check(waitFor(completed) && client.requests.size() == 2,
              "Loop：达到 85% 时先压缩再发送，本轮继续",
              QString::number(client.requests.size()));
        if (client.requests.size() == 2) {
            const Agent::ModelRequest &compaction = client.requests.at(0);
            const Agent::ModelRequest &chat = client.requests.at(1);
            check(compaction.purpose == QStringLiteral("compaction") &&
                      compaction.tools.isEmpty() && compaction.messages.size() == 1 &&
                      compaction.systemPrompt.contains(QStringLiteral("hand-off summary")),
                  "Loop：压缩请求不带工具，系统提示用 compaction.md");
            check(chat.purpose == QStringLiteral("chat") && chat.messages.size() == 1 &&
                      chat.messages.constFirst().content.contains(compactedSummary) &&
                      chat.messages.constFirst().content.contains(QString(600, QChar(u'文'))),
                  "Loop：压缩后只发摘要 + 当前用户原话");
        }
        const auto state = loop.compaction();
        check(state.valid() && state.compactCount == 1 &&
                  state.coveredThroughId == history.at(3).id,
              "Loop：摘要覆盖到当前轮之前，记录压缩次数");
        check(loop.history().size() == history.size() + 1,
              "Loop：压缩不改会话历史，只改发给模型的内容");

        // #211-5a：会话 A 压缩后切到会话 B 再发送，B 的请求里不含 A 的摘要与覆盖点。
        AgentLoop::Config configB = config;
        configB.sessionId = QStringLiteral("session-b");
        loop.setConfig(configB);
        Agent::Message userB = user(QStringLiteral("新会话 B 的独立问题"));
        userB.id = history.at(3).id;  // 故意复用与 A 覆盖点相同的 id，确保不串会话
        loop.setHistory({userB});
        const int beforeB = client.requests.size();
        loop.start();
        check(waitFor(completed) && client.requests.size() == beforeB + 1,
              "#211 切到会话 B 后只发一次普通请求，不沿用 A 的压缩状态",
              QString::number(client.requests.size() - beforeB));
        const Agent::ModelRequest &reqB = client.requests.constLast();
        check(reqB.purpose == QStringLiteral("chat") && reqB.messages.size() == 1 &&
                  reqB.messages.constFirst().content == QStringLiteral("新会话 B 的独立问题") &&
                  !reqB.messages.constFirst().content.contains(compactedSummary) &&
                  !loop.compaction().valid(),
              "#211 会话 B 的请求不含会话 A 的摘要与覆盖点");
    }
    {
        // #300：压缩那一刻由控制器给一份程序状态块；压缩请求与压缩后的正式请求都带它，
        // 摘要状态里也存一份。
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 2300;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("session-state-block");
        config.profile.reasoningEffort = QStringLiteral("high");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        const QString stateBlock =
            QStringLiteral("Machine state:\n- locked instance: 整合包 (inst-1)\n"
                           "- files written in this session: resources.install | mods/a.jar");
        int providerCalls = 0;
        loop.setStateBlockProvider([&](int) {
            ++providerCalls;
            return stateBlock;
        });
        QList<Agent::Message> history;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 1290 : 160, QChar(u'文')));
            message.id = QStringLiteral("message-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        loop.start();
        const auto completed = [&] { return loop.state() == AgentLoop::State::Completed; };
        check(waitFor(completed) && client.requests.size() == 2,
              "★ Loop：带状态块时照样先压缩再发送", QString::number(client.requests.size()));
        if (client.requests.size() == 2) {
            const Agent::ModelRequest &compaction = client.requests.at(0);
            const Agent::ModelRequest &chat = client.requests.at(1);
            check(compaction.messages.size() == 1 &&
                      compaction.messages.constFirst().content.startsWith(stateBlock),
                  "★ Loop：压缩请求最前面带程序状态块");
            check(chat.messages.constFirst().content.startsWith(stateBlock) &&
                      loop.compaction().stateBlock == stateBlock && providerCalls == 1,
                  "★ Loop：压缩后的请求以状态块开头，状态块只取一次并存进摘要状态");
            check(compaction.reasoningEffort.isEmpty() &&
                      chat.reasoningEffort == QStringLiteral("high"),
                  "#502 思考强度：对话请求带上配置档位，压缩请求不发");
            check(compaction.maxOutput == config.profile.maxOutput,
                  "★ Loop：压缩请求遵守配置的输出上限",
                  QString::number(compaction.maxOutput));
        }
    }
    {
        // #211-1：压缩后本轮失败（压缩说明是一条本地 System 消息，排在失败的助手消息之前），
        // 删掉失败助手消息后末尾是 System；点重试（start / retry）应跳过末尾 System 并重新发出。
        FakeModelClient client;
        client.behaviours = {1, 1, 1, 0};  // 压缩后的首次 chat 连续失败至终态，重试时成功
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1712;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("session-retry-after-compact");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QList<Agent::Message> history;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 600 : 115, QChar(u'文')));
            message.id = QStringLiteral("rc-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        QList<Agent::Message> sessionMessages = history;
        QObject::connect(&loop, &AgentLoop::compacted, &loop,
                         [&sessionMessages](const AgentContextCompactor::State &) {
                             Agent::Message note;
                             note.id = QStringLiteral("sys-compact-note");
                             note.role = Agent::Role::System;
                             note.status = Agent::MessageStatus::Complete;
                             note.content = QStringLiteral("早先的对话已压缩为摘要。");
                             sessionMessages.append(note);
                         });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }),
              "#211 压缩后本轮聊天失败进入 Failed");
        // 模拟 AgentController::onRetry 删掉末尾失败的助手消息，保留末尾本地 System 提示。
        check(sessionMessages.constLast().role == Agent::Role::System,
              "#211 删掉失败助手消息后末尾为本地 System 压缩提示");
        loop.setHistory(sessionMessages);
        const int beforeRetry = client.requests.size();
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == beforeRetry + 1,
              "#211 压缩后本轮失败，跳过末尾 System 后 start 能重新发出并完成");

        // 同时验证 AgentLoop::retry() 遇到 [User, System, Assistant(Error)] 时也能重新发出。
        QList<Agent::Message> withFailedAssistant = sessionMessages;
        Agent::Message failedAssistant;
        failedAssistant.id = QStringLiteral("failed-a");
        failedAssistant.role = Agent::Role::Assistant;
        failedAssistant.status = Agent::MessageStatus::Error;
        withFailedAssistant.append(failedAssistant);
        loop.setHistory(withFailedAssistant);
        const int beforeDirectRetry = client.requests.size();
        loop.retry();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == beforeDirectRetry + 1,
              "#211 AgentLoop::retry 删掉失败助手消息后跳过末尾 System 能重新发出");
    }
    {
        // #211-4：压缩请求遇到 503 时按原分类报出（不误报「上下文已超出」），且可重试。
        FakeModelClient client;
        client.compactBehaviours = {503, 0};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1712;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("session-compact-503");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QList<Agent::Message> history;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 600 : 115, QChar(u'文')));
            message.id = QStringLiteral("c503-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        Agent::Error compactFailure;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&compactFailure](const Agent::Error &error) { compactFailure = error; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }),
              "#211 压缩请求返回 503 后进入 Failed");
        check(compactFailure.kind == Agent::ErrorKind::Network && compactFailure.httpStatus == 503 &&
                  compactFailure.retryable &&
                  !compactFailure.message.contains(QStringLiteral("上下文已超出")),
              "#211 压缩请求返回 503 时提示不是「上下文已超出」，保留 Network 分类与可重试标志",
              compactFailure.message);
        loop.retry();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  loop.compaction().valid(),
              "#211 压缩请求 503 失败后点重试能重新压缩并完成本轮");
    }
    {
        // #211-5b：压缩请求在途时取消，再在新会话发送，旧压缩响应迟到时被丢弃：不写进当前会话、不再起请求。
        FakeModelClient client;
        client.holdCompaction = true;
        AgentLoop loop(&client);
        AgentLoop::Config configA;
        configA.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        configA.profile.model = QStringLiteral("m");
        configA.profile.contextWindow = 1712;
        configA.profile.maxOutput = 200;
        configA.apiKey = QStringLiteral("k");
        configA.sessionId = QStringLiteral("session-cancel-a");
        loop.setConfig(configA);
        QList<Agent::Message> historyA;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 600 : 115, QChar(u'文')));
            message.id = QStringLiteral("ca-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            historyA.append(message);
        }
        loop.setHistory(historyA);
        int compactedEmitted = 0;
        QObject::connect(&loop, &AgentLoop::compacted, &loop,
                         [&compactedEmitted](const AgentContextCompactor::State &) {
                             ++compactedEmitted;
                         });
        loop.start();
        check(loop.state() == AgentLoop::State::Compacting && !client.heldCompactionId.isEmpty(),
              "#211 压缩请求在途进入 Compacting 状态");
        const QString staleCompactId = client.heldCompactionId;
        loop.cancel();
        check(loop.state() == AgentLoop::State::Cancelled &&
                  client.cancelled.contains(staleCompactId),
              "#211 取消在途压缩请求");

        // 切到新会话并发送，再投递旧压缩请求的迟到响应。
        client.holdCompaction = false;
        AgentLoop::Config configB = configA;
        configB.sessionId = QStringLiteral("session-cancel-b");
        loop.setConfig(configB);
        loop.setHistory({user(QStringLiteral("新会话消息"))});
        const int beforeNewSession = client.requests.size();
        loop.start();
        client.deliverLateCompaction(staleCompactId, QStringLiteral("STALE SESSION A SUMMARY"));
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "#211 新会话正常完成");
        check(compactedEmitted == 0 && !loop.compaction().valid() &&
                  client.requests.size() == beforeNewSession + 1,
              "#211 旧压缩响应迟到时被丢弃：不写进当前会话、不再起额外请求",
              QStringLiteral("compacted=%1 requests=%2")
                  .arg(compactedEmitted)
                  .arg(client.requests.size() - beforeNewSession));
    }
    if (const QString samplePath = qEnvironmentVariable("WTFML_DUMP_207_SAMPLES");
        !samplePath.isEmpty()) {
        FakeModelClient client;
        client.compactionReplyText = QStringLiteral(
            "User goal: troubleshoot 1.20.1 Fabric crash.\n"
            "Instance: Fabric 1.20.1 (loader 0.16.14).\n"
            "Confirmed findings: OutOfMemoryError in latest.log [E1].\n"
            "Pending: increase memory or disable conflicting mod.");
        FakeToolEngine sampleTools;
        AgentLoop loop(&client);
        loop.setToolEngine(&sampleTools);
        AgentLoop::Config config;
        config.profile.id = QStringLiteral("sample-profile");
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("deepseek-chat");
        config.profile.contextWindow = 2300;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("sk-sample-secret-1234567890abcdef");
        config.sessionId = QStringLiteral("sample-207");
        config.systemPrompt = QStringLiteral("You are WTFML Agent (sample system prompt).");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        const QStringList turns{
            QStringLiteral("My 1.20.1 Fabric instance crashes on startup with OutOfMemoryError; "
                           "here is the launcher note (api_key=sk-sample-secret-1234567890abcdef)."),
            QStringLiteral("Checked latest.log [E1]: heap exhausted during mod loading. ") +
                QString(580, QChar(u'日')),
            QStringLiteral("Can we keep Sodium enabled and check which mod uses most memory?"),
            QStringLiteral("Reviewed mod list and memory allocation settings. ") +
                QString(580, QChar(u'志')),
            QStringLiteral("Please summarize next steps and check if 4 GB heap is enough "
                           "(token=sk-sample-secret-1234567890abcdef). ") +
                QString(220, QChar(u'问')),
        };
        QList<Agent::Message> history;
        for (int i = 0; i < turns.size(); ++i) {
            Agent::Message message = user(turns.at(i));
            message.id = QStringLiteral("sample-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        loop.start();
        waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        if (client.requests.size() >= 2) {
            const auto redactField = [&](QString value) {
                value.replace(config.apiKey, AgentRedaction::replacement());
                return AgentRedaction::redact(value).text;
            };
            const auto formatRedacted = [&](const Agent::ModelRequest &req) {
                AgentProviderProfile wire = config.profile;
                wire.sendToolChoice = req.sendToolChoice;
                QList<Agent::Message> safeMessages = req.messages;
                for (Agent::Message &m : safeMessages) {
                    m.content = redactField(m.content);
                    m.modelContext = redactField(m.modelContext);
                }
                const QJsonObject payload = AgentProviderAdapters::buildRequest(
                    wire, safeMessages, redactField(req.systemPrompt), req.tools);
                QString text = QString::fromUtf8(
                    QJsonDocument(payload).toJson(QJsonDocument::Indented));
                text.replace(config.apiKey, AgentRedaction::replacement());
                return text;
            };
            QDir().mkpath(QFileInfo(samplePath).absolutePath());
            QFile outFile(samplePath);
            if (outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                QString md;
                md += QStringLiteral("# Issue #207 摘要压缩脱敏请求样张\n\n");
                md += QStringLiteral("由 `AgentLoopTests` 测试夹具（假模型）采集，经 `AgentProviderAdapters::buildRequest` 序列化并由 `AgentRedaction::redact` 脱敏。\n\n");
                md += QStringLiteral("## 1. 压缩请求（`purpose=compaction`）\n\n```json\n");
                md += formatRedacted(client.requests.at(0));
                md += QStringLiteral("```\n\n## 2. 压缩后首个正式请求（`purpose=chat`）\n\n```json\n");
                md += formatRedacted(client.requests.at(1));
                md += QStringLiteral("```\n");
                outFile.write(md.toUtf8());
                outFile.close();
            }
        }
    }
    {
        // 端点报上下文超长：先压缩一次再重试。
        FakeModelClient client;
        client.behaviours = {3, 0};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QList<Agent::Message> history{user(QStringLiteral("第一问")),
                                      user(QStringLiteral("第一答")),
                                      user(QStringLiteral("接着修"))};
        history[0].id = QStringLiteral("u0");
        history[1].id = QStringLiteral("a0");
        history[1].role = Agent::Role::Assistant;
        history[2].id = QStringLiteral("u1");
        loop.setHistory(history);
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop：端点报上下文超长后压缩并重试一次");
        const bool compacted = std::any_of(client.requests.begin(), client.requests.end(),
                                           [](const Agent::ModelRequest &request) {
                                               return request.purpose == QStringLiteral("compaction");
                                           });
        check(compacted, "Loop：超长错误触发了一次压缩请求");
    }
    {
        // 一轮之中（两次工具调用之间）压缩：压缩后继续这一轮，不终止。
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 2048;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        auto first = user(QString(480, QChar(u'文')));
        first.modelContext = QString(420, QChar(u'文'));
        loop.setHistory({first});
        QStringList purposes;
        QObject::connect(&loop, &AgentLoop::compacted, &loop,
                         [&purposes](const AgentContextCompactor::State &) {
                             purposes.append(QStringLiteral("compacted"));
                         });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }) &&
                  client.starts == 1,
              "Loop：本轮第一条消息尚未触发压缩");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop：两次工具调用之间压缩后继续这一轮");
        check(purposes.size() == 1, "Loop：一轮之中压缩了一次");
        const bool compactedRequest = std::any_of(
            client.requests.begin(), client.requests.end(), [](const Agent::ModelRequest &request) {
                return request.purpose == QStringLiteral("compaction") &&
                       request.messages.size() == 1;
            });
        check(compactedRequest, "Loop：中途压缩请求不带工具与历史工具结果");
        const auto &last = client.requests.constLast();
        check(last.purpose == QStringLiteral("chat") && !last.messages.isEmpty() &&
                  last.messages.constFirst().content.contains(QStringLiteral("HAND-OFF SUMMARY")),
              "Loop：压缩后继续用摘要发正式请求");
        check(loop.history().size() == 4,
              "Loop：中途压缩不改历史，当前用户消息与工具组都在");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1024;
        config.profile.maxOutput = 64;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        Agent::Error failure;
        int estimatedTokens = 0;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&failure](const Agent::Error &error) { failure = error; });
        QObject::connect(&loop, &AgentLoop::contextBudgetUpdated, &loop,
                         [&estimatedTokens](int, int tokens) { estimatedTokens = tokens; });
        const Agent::Message current = user(QString(416, QChar(u'文')));
        loop.setHistory({current});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }) &&
                  engine.schemaReads == 1 && engine.invokeCount == 1 && client.starts == 1,
              "Loop：当前用户消息超过 80% 仍调用模型并照常等审批");
        if (!client.requests.isEmpty()) {
            const QByteArray tools = QJsonDocument(client.requests.constFirst().tools)
                                         .toJson(QJsonDocument::Compact);
            check(estimatedTokens == 420 + AgentContextBuilder::estimateTokens(QString::fromUtf8(tools)),
                  "Loop：计入实际随请求发出的工具 schema");
        }
        loop.resolveApproval(true);
        check(loop.state() == AgentLoop::State::Failed && failure.kind == Agent::ErrorKind::ContextOverflow &&
                  client.starts == 1 && engine.resolvedCount == 1,
              "Loop：保留工具结果后超过硬预算，在续发前报告 ContextOverflow");
        const auto saved = loop.history();
        check(saved.size() == 4 && saved.at(0).id == current.id && saved.at(1).toolCalls.size() == 1 &&
                  saved.at(2).toolCallId == saved.at(1).toolCalls.constFirst().id,
              "Loop：超限时历史仍包含当前用户消息与完整工具组");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        QString approvalId;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&approvalId](const QString &id, const Agent::ToolCall &,
                                       const QJsonObject &) { approvalId = id; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "Loop 工具：有工具调用时暂停等待审批");
        check(engine.invokeCount == 1 && !approvalId.isEmpty(),
              "Loop 工具：审批请求带 id");
        check(!client.requests.constFirst().tools.isEmpty(),
              "Loop 工具：请求里带工具 schema");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop 工具：审批通过后继续请求并完成");
        check(engine.resolvedCount == 1, "Loop 工具：引擎收到审批结果");
        const QList<Agent::Message> history = loop.history();
        check(history.size() == 4, "Loop 工具：user + assistant(tool_calls) + tool + assistant",
              QString::number(history.size()));
        check(history.at(1).toolCalls.size() == 1 && history.at(2).role == Agent::Role::Tool &&
                  history.at(3).content == QStringLiteral("你好"),
              "Loop 工具：历史顺序正确");
        check(history.at(2).content.contains(QStringLiteral("目录元数据")),
              "Loop 工具：tool 结果回灌给模型");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        loop.start();
        waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; });
        loop.resolveApproval(false);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop 工具：拒绝后仍把拒绝事实回灌并完成");
        const QList<Agent::Message> history = loop.history();
        check(history.size() == 4 && history.at(2).status == Agent::MessageStatus::Error &&
                  history.at(2).content.contains(QStringLiteral("用户拒绝")),
              "Loop 工具：拒绝以 tool 错误结果回灌，不假装成功");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        loop.start();
        waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; });
        Agent::Message finishedOnCancel;
        QObject::connect(&loop, &AgentLoop::turnFinished, &loop,
                         [&](const Agent::Message &message) { finishedOnCancel = message; });
        loop.cancel();
        check(loop.state() == AgentLoop::State::Cancelled && engine.cancelled,
              "Loop 工具：待审批时取消会清空 pending，不执行");
        // #502-6：待审批阶段取消时，上一步已完成的 assistant 不改标成中断。
        check(finishedOnCancel.status == Agent::MessageStatus::Complete &&
                  loop.history().size() >= 2 &&
                  loop.history().at(1).status == Agent::MessageStatus::Complete,
              "#502-6 取消：待审批阶段不把已完成的 assistant 改标成中断",
              Agent::statusKey(finishedOnCancel.status));
    }
    {
        // 单会话工具调用总数（设计 40）：跨回合累计，超过就不再执行工具。
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.profile.reasoningEffort = QStringLiteral("low");
        config.maxSessionToolCalls = 1;
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "Loop 会话上限：第一次工具调用照常审批");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop 会话上限：第一次工具调用完成");
        check(loop.sessionToolCalls() == 1, "Loop 会话上限：会话计数 +1",
              QString::number(loop.sessionToolCalls()));

        QString limitFailure;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&limitFailure](const Agent::Error &error) { limitFailure = error.message; });
        client.toolRounds = 0;  // 再让模型发一次工具调用
        loop.setHistory({user(QStringLiteral("再查一次"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop 会话上限：第二次工具调用被挡，先走收尾轮");
        check(loop.sessionToolCalls() == 1, "Loop 会话上限：被挡的那次不计入次数");
        check(limitFailure.contains(QStringLiteral("上限")),
              "Loop 会话上限：终止原因照样报给用户", limitFailure);
        bool sawConclusion = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Assistant &&
                message.status == Agent::MessageStatus::Complete &&
                message.content.contains(QStringLiteral("结论"))) {
                sawConclusion = true;
            }
        }
        check(sawConclusion, "Loop 会话上限：收尾轮的结论写进了历史");
        // 收尾请求不带工具表。
        check(!client.requests.isEmpty() &&
                  client.requests.constLast().purpose == QStringLiteral("closing") &&
                  client.requests.constLast().tools.isEmpty() &&
                  !client.requests.constLast().sendToolChoice,
              "Loop 会话上限：收尾请求不带工具表");
        check(client.requests.constLast().reasoningEffort == QStringLiteral("low"),
              "#502 思考强度：收尾轮同样带上配置档位");
        // 超限时模型刚发来的那几条 tool_calls 必须逐条补上 tool 消息：
        // 只清掉 assistant 的 toolCalls 会留下一串没有 response 的 id，
        // 下一次发消息会被服务端整轮拒绕。
        const auto pairedHistory = [](const QList<Agent::Message> &history) {
            QSet<QString> answered;
            for (const Agent::Message &message : history) {
                if (message.role == Agent::Role::Tool) answered.insert(message.toolCallId);
            }
            for (const Agent::Message &message : history) {
                if (message.role != Agent::Role::Assistant) continue;
                for (const Agent::ToolCall &call : message.toolCalls) {
                    if (answered.contains(call.id)) continue;
                    // 失败收尾那条错误 assistant 自己不带工具时合法的；带了就必须配对。
                    if (message.status == Agent::MessageStatus::Error &&
                        message.content.isEmpty()) {
                        continue;
                    }
                    return false;
                }
            }
            return true;
        };
        check(pairedHistory(loop.history()),
              "Loop 会话上限：超限收尾后历史里的 tool_calls 都有对应的 tool 消息");

        // 切会话时控制器写入已用次数：从 40 开始，第一条工具调用就挡住。
        FakeModelClient seeded;
        seeded.useTools = true;
        FakeToolEngine seededEngine;
        AgentLoop seededLoop(&seeded);
        seededLoop.setToolEngine(&seededEngine);
        seededLoop.setConfig(config);
        seededLoop.setSessionToolCalls(config.maxSessionToolCalls);
        seededLoop.setHistory({user(QStringLiteral("查一下目录"))});
        seededLoop.start();
        check(waitFor([&] { return seededLoop.state() == AgentLoop::State::Completed; }),
              "Loop 会话上限：切会话带过来的计数生效（先走收尾轮）");
        check(seededEngine.invokeCount == 0, "Loop 会话上限：超限的工具一次都不执行");
    }
    {
        // 2026-11-27：工具调用不再有次数上限。默认配置连跑多轮也不该被挡住。
        FakeModelClient client;
        client.useTools = true;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        check(config.maxToolSteps == 0 && config.maxSessionToolCalls == 0,
              "Loop 不设限：默认配置就是 0（0 = 不限）");
        loop.setConfig(config);
        client.toolRoundLimit = 45;  // 连发 45 轮，跨过原来的 40 次会话上限
        loop.setHistory({user(QStringLiteral("一直查"))});
        loop.start();
        int rounds = 0;
        while (rounds < 60) {
            if (loop.state() == AgentLoop::State::AwaitingApproval) {
                loop.resolveApproval(true);
                ++rounds;
                continue;
            }
            if (loop.state() == AgentLoop::State::Completed ||
                loop.state() == AgentLoop::State::Failed) {
                break;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        check(loop.state() != AgentLoop::State::Failed,
              "Loop 不设限：撞不到「最大工具步数」/「会话上限」");
        check(loop.sessionToolCalls() > 40,
              "Loop 不设限：会话累计超过原来的 40 次也照样跑",
              QString::number(loop.sessionToolCalls()));
    }
    {
        // 同一轮反复要求同一份只读结果：只执行一次，连续复用时收尾。
        FakeModelClient client;
        client.useTools = true;
        client.repeatArguments = true;
        client.toolRoundLimit = 10;
        FakeToolEngine firstEngine;
        AgentLoop loop(&client);
        loop.setToolEngine(&firstEngine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一次目录"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "Loop 去重：第一次调用照常审批");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "#163 连续只重复读同一份结果时先走收尾轮再停");
        check(firstEngine.invokeCount == 1 && client.starts == AgentLoop::kRepeatReuseWindow + 2,
              "#163 同参数只读工具只执行一次", QString::number(firstEngine.invokeCount));
        check(loop.assistantMessage().toolCalls.isEmpty(),
              "#163 循环停止时的错误消息没有待执行工具");
        bool sawReuse = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool &&
                message.content.contains(QStringLiteral("reusedRepeat"))) {
                sawReuse = true;
            }
        }
        check(sawReuse, "Loop 去重：结果里标了 reusedRepeat");
        client.toolRounds = 0;
        loop.setHistory({user(QStringLiteral("重新检查目录"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }) &&
                  firstEngine.invokeCount == 2,
              "#163 新一轮显式检查会重新执行工具");
        loop.cancel();
    }
    {
        FakeModelClient client;
        client.useTools = true;
        client.repeatArguments = true;
        client.toolRoundLimit = 2;
        client.toolName = QStringLiteral("instance.testLaunch");
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("启动验证两次"))});
        loop.start();
        const auto waiting = [&] { return loop.state() == AgentLoop::State::AwaitingApproval; };
        check(waitFor(waiting), "#163 第一次测试启动进入审批");
        loop.resolveApproval(true);
        check(waitFor(waiting) && engine.invokeCount == 2,
              "#163 同参数测试启动仍走第二次实际调用");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) && engine.resolvedCount == 2,
              "#163 测试启动的两次独立结果均来自执行器");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        AsyncFakeEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("异步工具"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::ExecutingTool; }),
              "Loop 异步：异步工具进入执行中");
        check(loop.busy(), "Loop 异步：等待异步结果时仍算忙");
        engine.deliver(QStringLiteral("fs.list"));
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "Loop 异步：结果回来后这一轮完成");
        bool sawToolMessage = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool &&
                message.content.contains(QStringLiteral("异步完成"))) {
                sawToolMessage = true;
            }
        }
        check(sawToolMessage, "Loop 异步：异步工具结果进了历史");
    }
    {
        // 异步结果里带 ApprovalRequired：进 AwaitingApproval，批准后这一轮收尾
        // （`play.install` 装 Fabric 时要先查一次 Fabric API 的版本列表，再弹确认卡）。
        FakeModelClient client;
        client.useTools = true;
        AsyncFakeEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("异步工具要审批"))});
        QString askedId;
        QObject::connect(&loop, &AgentLoop::approvalRequested,
                         [&askedId](const QString &approvalId, const Agent::ToolCall &,
                                    const QJsonObject &) { askedId = approvalId; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::ExecutingTool; }),
              "Loop 异步审批：先等异步结果");
        engine.deliverApproval(QStringLiteral("fs.list"));
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "★ Loop 异步审批：异步结果要审批时进入审批");
        check(askedId == QStringLiteral("a-async"), "Loop 异步审批：审批号透传", askedId);
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  engine.resolvedCount == 1,
              "Loop 异步审批：批准之后这一轮完成");
    }
    {
        // #500：同一批里先弹的那张合并卡批准之后，异步回来又要审批的那一发直接放行，不再弹第二张卡。
        FakeModelClient client;
        Agent::ToolCall listCall;
        listCall.id = QStringLiteral("call-list");
        listCall.name = QStringLiteral("fs.list");
        listCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}};
        Agent::ToolCall readCall;
        readCall.id = QStringLiteral("call-read");
        readCall.name = QStringLiteral("fs.read");
        readCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}};
        client.scriptedRounds = {{listCall, readCall}};
        AsyncBatchEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查目录并读配置"))});
        int cards = 0;
        int batchCount = 0;
        int batchApplied = 0;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&](const QString &, const Agent::ToolCall &, const QJsonObject &request) {
                             ++cards;
                             batchCount = request.value(QStringLiteral("batch"))
                                              .toObject()
                                              .value(QStringLiteral("count"))
                                              .toInt(0);
                         });
        QObject::connect(&loop, &AgentLoop::batchApprovalApplied, &loop,
                         [&](const Agent::ToolCall &, const QString &) { ++batchApplied; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "#500 异步合并：同步那一发先弹卡");
        check(cards == 1 && batchCount == 2, "#500 异步合并：卡上写明本批共 2 项只读操作",
              QStringLiteral("cards=%1 batch=%2").arg(cards).arg(batchCount));
        loop.resolveApproval(true);
        check(waitFor([&] {
                  return loop.state() == AgentLoop::State::ExecutingTool &&
                         engine.asyncCall.id == readCall.id;
              }),
              "#500 异步合并：批准后异步那一发进入等待");
        engine.deliverApproval();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "#500 异步合并：异步那一发放行后这一轮跑完");
        check(cards == 1 && engine.resolvedCount == 2 && batchApplied == 1,
              "#500 异步合并：异步要审批的那一发由本批批准覆盖，不再弹卡",
              QStringLiteral("cards=%1 resolved=%2 applied=%3")
                  .arg(cards).arg(engine.resolvedCount).arg(batchApplied));
    }
    {
        // #500：异步那一发回来要审批时，本批后面还能并进同一张卡的那几条照样列在卡上。
        FakeModelClient client;
        Agent::ToolCall readCall;
        readCall.id = QStringLiteral("call-read");
        readCall.name = QStringLiteral("fs.read");
        readCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}};
        Agent::ToolCall listCall;
        listCall.id = QStringLiteral("call-list");
        listCall.name = QStringLiteral("fs.list");
        listCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}};
        client.scriptedRounds = {{readCall, listCall}};
        AsyncBatchEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("读配置并查目录"))});
        int cards = 0;
        int batchCount = 0;
        QStringList peerIds;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&](const QString &, const Agent::ToolCall &, const QJsonObject &request) {
                             ++cards;
                             const QJsonObject batch = request.value(QStringLiteral("batch")).toObject();
                             batchCount = batch.value(QStringLiteral("count")).toInt(0);
                             for (const QJsonValue &peer : batch.value(QStringLiteral("peers")).toArray()) {
                                 peerIds.append(peer.toObject().value(QStringLiteral("callId")).toString());
                             }
                         });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::ExecutingTool; }),
              "#500 异步并卡：先等异步结果");
        engine.deliverApproval();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "#500 异步并卡：异步结果要审批时弹卡");
        check(cards == 1 && batchCount == 2 && peerIds.contains(listCall.id),
              "#500 异步并卡：卡上列出本批后面的可合并调用",
              QStringLiteral("cards=%1 batch=%2 peers=%3")
                  .arg(cards).arg(batchCount).arg(peerIds.join(QLatin1Char(','))));
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  cards == 1 && engine.resolvedCount == 2,
              "#500 异步并卡：批准后本批剩下的只读调用直接放行",
              QStringLiteral("cards=%1 resolved=%2").arg(cards).arg(engine.resolvedCount));
    }
    {
        FakeModelClient client;
        client.useTools = true;
        AsyncFakeEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("异步工具然后取消"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::ExecutingTool; }),
              "Loop 异步：取消前在等结果");
        loop.cancel();
        check(engine.cancelled, "Loop 异步：取消会通知引擎");
        engine.deliver(QStringLiteral("fs.list"));
        QCoreApplication::processEvents();
        check(loop.state() == AgentLoop::State::Cancelled,
              "Loop 异步：取消后的迟到结果被丢弃");
    }
    {
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 65536;
        config.profile.maxOutput = 32768;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QString(42000, QChar(u'文')))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        const auto request = client.requests.value(0);
        const int input = AgentContextBuilder::estimateRequest(request.messages, request.systemPrompt, request.tools);
        const int margin = AgentContextBuilder::safetyMargin(request.contextWindow, input);
        check(done && client.requests.size() == 1 && margin > 512 &&
                  request.maxOutput == request.contextWindow - input - margin,
              "#291-4 首发实际输出上限扣除随输入增长的安全余量");
    }
    {
        // #288 在线校准（按 #311 #292-5 契约修订）：短样本（raw<2048）被门槛挡住后，长样本
        // （raw≈2104、实测 8400 → 比值≈4）照常记录；下一发（raw≈3004）只有校正后才超预算
        // （3004 ≤ 6826 < 3004×3.99）→ 本地拒发不请求，并标记「校准单因拒」；同一条 retry()
        // 清掉比值后必须能再发出去，拒发不能把会话永久卡死。
        FakeModelClient client;
        client.reportedPromptTokens = 8400;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 1024;  // 预算 6826：3004 放得下，×3.99≈11986 放不下
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("calib-292");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        Agent::Error failure;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&failure](const Agent::Error &error) { failure = error; });
        loop.setHistory({user(QStringLiteral("先给个短问题"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == 1,
              "#288 短样本第一发按未校正的估算发出去",
              QString::number(client.requests.size()));
        loop.setHistory({user(QString(2100, QChar(u'文')))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == 2,
              "#288 长样本（raw≥2048）第一发完成并记入校准");
        loop.setHistory({user(QString(3000, QChar(u'文')))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }) &&
                  failure.kind == Agent::ErrorKind::ContextOverflow &&
                  client.requests.size() == 2,
              "#288 校正后放不下的一发直接拒绝，不再发请求",
              QString::number(client.requests.size()));
        loop.retry();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == 3,
              "#292-5 校准单因拒发后 retry()：清掉比值，同一条能再发出去并完成",
              QString("%1 次请求 / 状态 %2").arg(client.requests.size())
                  .arg(AgentLoop::stateName(loop.state())));
    }
    {
        // #288 回复撞到单次输出上限：把上限翻倍重发一次，不弹截断提示。
        FakeModelClient client;
        client.finishReasons = {QStringLiteral("length")};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.declaredMaxOutput = 1024;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QStringLiteral("写一份长报告"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 2 && client.requests.at(1).maxOutput == 1024 &&
                  truncatedNotices == 0,
              "#288 被截断时把单次输出上限翻倍重发一次",
              QString("%1 次请求 / maxOutput %2").arg(client.requests.size())
                  .arg(client.requests.size() > 1 ? client.requests.at(1).maxOutput : 0));
    }
    {
        // #288 翻倍后装不下就不重发：照收已到的部分、提示被截断，截断那一发的 tool_calls 不执行。
        FakeModelClient client;
        client.useTools = true;
        client.finishReasons = {QStringLiteral("length")};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1200;
        config.profile.maxOutput = 600;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QStringLiteral("列目录"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 1 && truncatedNotices == 1 &&
                  engine.invokeCount == 0 && loop.history().constLast().role == Agent::Role::Tool,
              "#288 装不下就不重发：截断的工具调用不执行，只提示",
              QString("%1 次请求 / 工具执行 %2 次").arg(client.requests.size()).arg(engine.invokeCount));
    }
    {
        // #502-6：二次截断时保留更长的那一份 —— 重发（上限翻倍）拿到的更长就不被第一次覆盖。
        const auto runTruncatedTwice = [](const QString &first, const QString &second) {
            FakeModelClient client;
            client.finishReasons = {QStringLiteral("length"), QStringLiteral("length")};
            client.replyTexts = {first, second};
            AgentLoop loop(&client);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = 8192;
            config.profile.maxOutput = 512;
            config.declaredMaxOutput = 1024;
            config.apiKey = QStringLiteral("k");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            loop.setHistory({user(QStringLiteral("写一份长报告"))});
            loop.start();
            const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            return QPair<bool, QString>{done && client.requests.size() == 2,
                                        loop.history().constLast().content};
        };
        const auto longer = runTruncatedTwice(QString(10, QLatin1Char('a')),
                                              QString(200, QLatin1Char('b')));
        check(longer.first && longer.second == QString(200, QLatin1Char('b')),
              "#502-6 二次截断：重发拿到的更长时保留重发那份",
              QStringLiteral("%1 字符").arg(longer.second.size()));
        const auto shorter = runTruncatedTwice(QString(200, QLatin1Char('a')),
                                               QString(10, QLatin1Char('b')));
        check(shorter.first && shorter.second == QString(200, QLatin1Char('a')),
              "#502-6 二次截断：重发拿到的更短时保留第一次那份",
              QStringLiteral("%1 字符").arg(shorter.second.size()));
    }
    {
        // #502-6：压缩摘要被单次输出上限截断时不再采用，直接报出来。
        FakeModelClient client;
        client.compactionFinishReason = QStringLiteral("length");
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 1712;
        config.profile.maxOutput = 200;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("compaction-truncated");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QList<Agent::Message> history;
        for (int i = 0; i < 5; ++i) {
            Agent::Message message = user(QString(i == 4 ? 600 : 115, QChar(u'文')));
            message.id = QStringLiteral("ct-%1").arg(i);
            message.role = i % 2 == 0 ? Agent::Role::User : Agent::Role::Assistant;
            history.append(message);
        }
        loop.setHistory(history);
        Agent::Error failure;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&](const Agent::Error &error) { failure = error; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }) &&
                  failure.kind == Agent::ErrorKind::ContextOverflow &&
                  !loop.compaction().valid() && client.requests.size() == 1,
              "#502-6 压缩：摘要被输出上限截断时不采用，直接报出",
              Agent::errorKey(failure.kind) + QStringLiteral(" / ") + failure.message);
    }
    {
        // #288 工具结果超过单次上限：整份落成模型可读 artifact，上下文里只留摘要与引用；
        // 没超限的结果照原样发。
        for (const int payload : {60000, 100}) {
            FakeModelClient client;
            client.useTools = true;
            BigResultEngine engine;
            engine.payloadChars = payload;
            AgentLoop loop(&client);
            loop.setToolEngine(&engine);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = 8192;
            config.profile.maxOutput = 512;
            config.apiKey = QStringLiteral("k");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            QStringList sunk;
            loop.setResultArtifactSink([&sunk](const QString &toolName, const QString &content) {
                sunk.append(toolName + QLatin1Char(':') + QString::number(content.size()));
                return QStringLiteral("artifact-1");
            });
            loop.setHistory({user(QStringLiteral("看依赖图"))});
            loop.start();
            const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            QString toolContent;
            for (const Agent::Message &message : loop.history()) {
                if (message.role == Agent::Role::Tool) toolContent = message.content;
            }
            if (payload > 1000) {
                check(done && sunk.size() == 1 && engine.invokeCount == 1 &&
                          toolContent.contains(QStringLiteral("artifact-1")) &&
                          toolContent.contains(QStringLiteral("truncated")) &&
                          // #294-7：hint 里给模型的是线上名，不是内部点号名。
                          toolContent.contains(QStringLiteral("artifact_read")) &&
                          !toolContent.contains(QStringLiteral("artifact.read")) &&
                          toolContent.size() < 1000,
                      "#288 超限的工具结果落成 artifact，上下文只留摘要与引用（hint 用线上名）",
                      QString("落盘 %1 / 上下文 %2 字符").arg(sunk.value(0)).arg(toolContent.size()));
            } else {
                check(done && sunk.isEmpty() && toolContent.contains(QString(payload, QLatin1Char('x'))),
                      "#288 没超限的工具结果照原样发",
                      QString("上下文 %1 字符").arg(toolContent.size()));
            }
        }
    }
    {
        // #290 同一批里同名同参的重复调用只执行一次：其余直接复用上一条结果，失败也算
        // （12-02 那次一轮里连发 5 次 mods.listVersions，同一个错）。
        FakeModelClient client;
        client.useTools = true;
        client.toolCallsPerRound = 5;
        CountingEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("列版本"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        int toolMessages = 0;
        int reused = 0;
        for (const Agent::Message &message : loop.history()) {
            if (message.role != Agent::Role::Tool) continue;
            ++toolMessages;
            if (message.content.contains(QStringLiteral("reusedRepeat"))) ++reused;
        }
        check(done && engine.invokeCount == 1 && toolMessages == 5 && reused == 4,
              "#290 同一批里同参重复调用只执行一次，其余复用结果",
              QString("执行 %1 次 / 结果 %2 条 / 复用 %3 条")
                  .arg(engine.invokeCount)
                  .arg(toolMessages)
                  .arg(reused));
    }
    {
        // #294-1 复用前缀不叠加：同一个参数在一批里出现三次，第三次的说明只能有一句前缀。
        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("c1"), QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}},
            {QStringLiteral("c2"), QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}},
            {QStringLiteral("c3"), QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}}});
        CountingEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("列目录"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        int prefixCount = 0;
        for (const Agent::Message &message : loop.history()) {
            if (message.role != Agent::Role::Tool) continue;
            prefixCount += message.content.count(QStringLiteral("与本轮上一次调用参数相同"));
        }
        check(done && engine.invokeCount == 1 && prefixCount == 2,
              "#294-1 复用说明不叠加（两条复用结果各一句前缀）",
              QString("执行 %1 次 / 前缀 %2 句").arg(engine.invokeCount).arg(prefixCount));
    }
    {
        // #294-1 读→写→读：同一批里写之后的读不能拿到写之前的旧内容。
        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("c1"), QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}}},
            {QStringLiteral("c2"), QStringLiteral("mods.setEnabled"),
             QJsonObject{{QStringLiteral("fileName"), QStringLiteral("a.jar")},
                         {QStringLiteral("enabled"), true}}},
            {QStringLiteral("c3"), QStringLiteral("fs.list"), QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}}}});
        class ReadWriteEngine final : public AgentToolEngine {
        public:
            QJsonArray schemas() const override {
                return QJsonArray{QJsonObject{
                    {QStringLiteral("type"), QStringLiteral("function")},
                    {QStringLiteral("function"),
                     QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_list")}}}}};
            }
            AgentToolResult invoke(const Agent::ToolCall &call) override {
                ++invokes;
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = QStringLiteral("ok");
                result.data = QJsonObject{{QStringLiteral("invoke"), invokes}};
                lastCall = call;
                return result;
            }
            AgentToolResult resolveApproval(const QString &, bool) override {
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = QStringLiteral("已批准");
                return result;
            }
            void cancelPending() override {}
            bool handles(const QString &internalName) const override {
                return internalName == QStringLiteral("fs.list") ||
                       internalName == QStringLiteral("mods.setEnabled");
            }
            int invokes = 0;
            Agent::ToolCall lastCall;
        } engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("读→写→读"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && engine.invokes >= 3,
              "#294-1 读→写→读：写之后那一次读重新执行（不是复用写之前的旧结果）",
              QStringLiteral("invokes=%1").arg(engine.invokes));
    }

    // ==== #311 事后审查 #292-1..6：截断重发、校准与 artifact 外置的本地 fake 回归 ====
    {
        // #292-3 顶满后撞 length：可信声明上限（declaredMaxOutput）与 profile.maxOutput 相同即
        // 「已顶满」，不得再翻倍增发；已流出的正文与推理要留在历史里，截断那一发的 tool_calls
        // 不执行、逐条补未执行结果，按截断收尾（replyTruncated 一次、Completed、turnFinished 一次）。
        FakeModelClient client;
        client.useTools = true;
        client.toolRoundPartialDeltas = true;
        client.finishReasons = {QStringLiteral("length")};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 1024;
        config.declaredMaxOutput = 1024;  // #291 已按声明顶满：翻倍必然越过可信上限
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QStringLiteral("写一份长报告"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 1 && truncatedNotices == 1,
              "#292-3 顶满后撞 length：不翻倍增发，按截断收尾",
              QString("%1 次请求 / 截断提示 %2").arg(client.requests.size()).arg(truncatedNotices));
        check(engine.invokeCount == 0, "#292-3 顶满截断的工具调用不执行",
              QString::number(engine.invokeCount));
        QString assistantText;
        QString assistantReasoning;
        bool sawNotExecuted = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Assistant && !message.toolCalls.isEmpty()) {
                assistantText = message.content;
                assistantReasoning = message.reasoning;
            }
            if (message.role == Agent::Role::Tool &&
                message.content.contains(QStringLiteral("notExecuted"))) {
                sawNotExecuted = true;
            }
        }
        check(assistantText == QStringLiteral("半截正文") &&
                  assistantReasoning == QStringLiteral("半截推理"),
              "#292-3 顶满截断保留已收到的正文与推理",
              QStringLiteral("%1 / %2").arg(assistantText, assistantReasoning));
        check(sawNotExecuted, "#292-3 顶满截断的未执行 tool_calls 逐条补结果");
    }
    {
        // #292-3 手调边界：用户在设置里手调过上限（modelLimitsManual）时，配置值就是可信边界，
        // 内置 declaredMaxOutput 更大也不许翻倍增发。
        FakeModelClient client;
        client.finishReasons = {QStringLiteral("length")};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.profile.modelLimitsManual = true;
        config.declaredMaxOutput = 4096;  // 手调后声明值不再作为可翻倍的上限
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QStringLiteral("写一份长报告"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 1 && truncatedNotices == 1,
              "#292-3 手调上限时按配置硬顶：已顶满不增发",
              QString("%1 次请求 / 截断提示 %2").arg(client.requests.size()).arg(truncatedNotices));
    }
    {
        // #292-3 正例（对齐已有 #288）：有可信上限 1024、首发 512，撞 length 恰好翻倍到 1024；
        // 同一回合后面的工具续轮要恢复到 512，不能把翻倍值一直带下去。
        FakeModelClient client;
        client.useTools = true;
        client.toolStarts = 1;  // 第一发先回截断文本，翻倍重发那一发才带工具调用
        client.toolRoundLimit = 1;
        client.finishReasons = {QStringLiteral("length")};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.declaredMaxOutput = 1024;  // 可信上限允许 512→1024 翻一倍
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QStringLiteral("查目录再写报告"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }) &&
                  client.requests.size() == 2 && client.requests.at(1).maxOutput == 1024 &&
                  truncatedNotices == 0,
              "#292-3 可信上限 1024、首发 512：翻倍重发一次",
              QString("%1 次请求 / 重发上限 %2").arg(client.requests.size())
                  .arg(client.requests.size() > 1 ? client.requests.at(1).maxOutput : 0));
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  client.requests.size() == 3,
              "#292-3 批准后工具续轮完成", QString::number(client.requests.size()));
        check(client.requests.size() == 3 && client.requests.at(2).maxOutput == 512,
              "#292-3 截断重发成功后，同回合工具续轮恢复到声明上限 512",
              client.requests.size() == 3 ? QString::number(client.requests.at(2).maxOutput)
                                          : QStringLiteral("无第三条请求"));
    }
    {
        // #292-3 候选失败保留首次内容：翻倍重发那一发失败（本轮不再重试）时，
        // 上一发已经完整收到的内容不能随清空丢掉。
        FakeModelClient client;
        client.finishReasons = {QStringLiteral("length")};
        client.behaviours = {0, 1};  // 首发回截断文本，重发那一发断网失败
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.declaredMaxOutput = 1024;  // 可信上限允许 512→1024
        config.apiKey = QStringLiteral("k");
        config.maxRetry = 0;
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QStringLiteral("写一份长报告"))});
        loop.start();
        const bool settled = waitFor([&] {
            return loop.state() == AgentLoop::State::Failed ||
                   loop.state() == AgentLoop::State::Completed;
        });
        check(settled && client.requests.size() == 2, "#292-3 截断重发确实发出候选那一发",
              QString::number(client.requests.size()));
        bool keptFirst = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Assistant &&
                message.content.contains(QStringLiteral("你好"))) {
                keptFirst = true;
            }
        }
        check(keptFirst, "#292-3 候选重发失败时保留首次已收到的内容");
    }
    {
        FakeModelClient client;
        client.useTools = true;
        client.toolRoundPartialDeltas = true;
        client.finishReasons = {QStringLiteral("length"), QStringLiteral("length")};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.declaredMaxOutput = 768;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("列目录"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 2 && client.requests.at(1).maxOutput == 768 &&
                  loop.assistantMessage().content == QStringLiteral("半截正文") &&
                  loop.assistantMessage().reasoning == QStringLiteral("半截推理") && engine.invokeCount == 0 &&
                  loop.history().constLast().toolCallId == QLatin1String("call-1"),
              "#292-3 重发夹到可信上限，再次截断时保留首答与未执行的工具配对",
              QStringLiteral("requests=%1 cap=%2 content=%3 reasoning=%4 tools=%5 lastCall=%6")
                  .arg(client.requests.size()).arg(client.requests.value(1).maxOutput)
                  .arg(loop.assistantMessage().content, loop.assistantMessage().reasoning)
                  .arg(engine.invokeCount).arg(loop.history().constLast().toolCallId));
    }
    {
        // #292-4 隐患：截断重发按「更新后的校准与本次实测取大者」重算投影；实测 6000 远超本机
        // 1504，越过 raised 预算的压缩线，重发候选被拒——此时既不增发也不压缩，更不该把已收到的
        // 第一发丢掉，按截断收尾、正文/推理留在历史里。基线用发请求前的旧估算判定 → 本用例基线红。
        FakeModelClient client;
        client.reportedPromptTokens = 6000;  // 实测输入；本机 raw≈1504（短样本不记比值）
        client.finishReasons = {QStringLiteral("length")};
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 1024;
        config.declaredMaxOutput = 2048;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        int truncatedNotices = 0;
        int compactRequests = 0;
        QObject::connect(&loop, &AgentLoop::replyTruncated, &loop,
                         [&truncatedNotices](const Agent::Message &) { ++truncatedNotices; });
        loop.setHistory({user(QString(1500, QChar(u'文')))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        for (const Agent::ModelRequest &request : client.requests) {
            if (request.purpose == QStringLiteral("compaction")) ++compactRequests;
        }
        check(done && client.requests.size() == 1 && truncatedNotices == 1 && compactRequests == 0,
              "#292-4 新校准使重发投影越过压缩线：不增发也不压缩",
              QString("%1 次请求 / 压缩 %2 / 截断提示 %3 / 状态 %4")
                  .arg(client.requests.size())
                  .arg(compactRequests)
                  .arg(truncatedNotices)
                  .arg(AgentLoop::stateName(loop.state())));
        check(loop.history().constLast().role == Agent::Role::Assistant &&
                  loop.history().constLast().content.contains(QStringLiteral("你好")),
              "#292-4 装不下的截断回复留在历史里（不丢回复）");
    }
    {
        // #311 #292-5：短样本门槛 kMinCalibrationSampleTokens=2048——原始估算低于门槛、或服务端
        // 标了 usage.estimated（非实测）都不进校准窗口。基线没有这两道门，比值被顶到上限 4，
        // 后面一条预算内（原始 2504 ≤ 6826）的请求被误判拒发 → 本用例基线红。
        struct CalibCase { QString firstText; int reported; bool estimated; };
        const QList<CalibCase> cases{
            {QString(300, QChar(u'文')), 4000, false},   // raw≈304 < 2048：短样本
            {QString(2100, QChar(u'文')), 9000, true},   // raw≥2048 但 usage 非实测
        };
        for (const CalibCase &scenario : cases) {
            FakeModelClient client;
            client.reportedPromptTokens = scenario.reported;
            client.usageEstimated = scenario.estimated;
            AgentLoop loop(&client);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = 8192;
            config.profile.maxOutput = 1024;  // 预算 6826：2504 放得下，×4=10016 放不下
            config.apiKey = QStringLiteral("k");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            Agent::Error failure;
            QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                             [&failure](const Agent::Error &error) { failure = error; });
            loop.setHistory({user(scenario.firstText)});
            loop.start();
            const bool firstDone = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            loop.setHistory({user(QString(2500, QChar(u'文')))});
            loop.start();
            const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            check(firstDone && done && client.requests.size() == 2 &&
                      failure.kind != Agent::ErrorKind::ContextOverflow,
                  QStringLiteral("#292-5 %1不进校准：预算内的下一发照常发出")
                      .arg(scenario.estimated ? QStringLiteral("estimated 用量")
                                              : QStringLiteral("短样本")),
                  QString("%1 次请求 / %2").arg(client.requests.size()).arg(failure.message));
        }
    }
    {
        // #292-5 换会话清比值：会话 A 的实测样本（raw≈2104，比值 6300/2104≈3）不该带到同端点
        // 同模型的新会话里。新会话第一条（raw≈2504，×3=7512 > 预算 6826，原始放得下）要按未
        // 校正估算发出。基线换 sessionId 不清比值 → 新会话第一发就被本地拒掉 → 本用例基线红。
        FakeModelClient client;
        client.reportedPromptTokens = 6300;
        AgentLoop loop(&client);
        AgentLoop::Config configA;
        configA.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        configA.profile.model = QStringLiteral("m");
        configA.profile.contextWindow = 8192;
        configA.profile.maxOutput = 1024;  // 预算 6826：2504×3 超预算，1× 放得下
        configA.apiKey = QStringLiteral("k");
        configA.sessionId = QStringLiteral("calib-session-a");
        loop.setConfig(configA);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QString(2100, QChar(u'文')))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "#292-5 会话 A 积累校准后完成");
        AgentLoop::Config configB = configA;
        configB.sessionId = QStringLiteral("calib-session-b");
        loop.setConfig(configB);
        loop.setHistory({user(QString(2500, QChar(u'文')))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && client.requests.size() == 2,
              "#292-5 换会话/新建会话清掉校准比值：新会话第一发照常发出",
              QString("%1 次请求 / 状态 %2").arg(client.requests.size())
                  .arg(AgentLoop::stateName(loop.state())));
    }
    {
        FakeModelClient client;
        client.useTools = true;
        client.reportedPromptTokens = 6400;
        BigResultEngine engine;
        engine.payloadChars = 8000;
        engine.advertiseArtifactRead = false;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QString(2200, QChar(u'文')))});
        loop.start();
        const bool rejected = waitFor([&] { return loop.state() == AgentLoop::State::Failed; });
        const auto chatCount = [&] {
            return std::count_if(client.requests.cbegin(), client.requests.cend(), [](const auto &request) {
                return request.purpose == QLatin1String("chat");
            });
        };
        check(rejected && chatCount() == 1 && engine.invokeCount == 1,
              "#292-5 已完成工具结果使校准后的续轮超预算",
              QStringLiteral("state=%1 chat=%2 tools=%3").arg(AgentLoop::stateName(loop.state()))
                  .arg(chatCount()).arg(engine.invokeCount));
        auto history = loop.history();
        if (rejected && !history.isEmpty()) history.removeLast();
        loop.setHistory(history);  // 设置页重试入口同样去掉失败消息，再用现有工具结果调用 start()
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(done && chatCount() == 2 && engine.invokeCount == 1 &&
                  !client.requests.constLast().messages.isEmpty() &&
                  client.requests.constLast().messages.constLast().role == Agent::Role::Tool,
              "#292-5 清除校准后从已有工具结果继续，工具只执行一次",
              QStringLiteral("state=%1 chat=%2 tools=%3").arg(AgentLoop::stateName(loop.state()))
                  .arg(chatCount()).arg(engine.invokeCount));
    }
    {
        // #292-1 回读不递归：artifact 片段读回来就算超过单条上限，也不该再落成新的 artifact
        // 套娃（否则模型永远拿不到原文）；这条结果原样进上下文。
        // 窗口取大：外置豁免后 60000 字符原文要放得下，不干扰本条断言。
        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("explicit-page"), QStringLiteral("artifact_read"),
             {{QStringLiteral("artifactId"), QStringLiteral("artifact-1")},
              {QStringLiteral("length"), 65536}}}});
        BigResultEngine engine;  // advertiseArtifactRead 默认 true
        engine.payloadChars = 60000;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 81920;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("artifact-readback");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QStringList sunk;
        loop.setResultArtifactSink([&sunk](const QString &toolName, const QString &content) {
            sunk.append(toolName + QLatin1Char(':') + QString::number(content.size()));
            return QStringLiteral("artifact-1");
        });
        loop.setHistory({user(QStringLiteral("读回上一段依赖图"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        QString toolContent;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool) toolContent = message.content;
        }
        check(engine.lastCall.arguments.value(QStringLiteral("length")).toInt() ==
                  AgentLoop::toolResultCharCap(81920, 512),
              "#292-1 回读显式 length 超出预算时按当前预算分页");
        check(done && sunk.isEmpty() &&
                  toolContent.contains(QString(1000, QLatin1Char('x'))),
              "#292-1 artifact_read 的回读结果不再外置，原文进上下文",
              QStringLiteral("落盘 %1 次 / 上下文 %2 字符").arg(sunk.size()).arg(toolContent.size()));
    }
    {
        // 联网结果由工具自己裁过长度：上限放宽到历史预算的三分之一，不让模型多跑一轮回读；
        // 小上下文装不下时照旧落盘。12000 个汉字约 12000 token，超过通用上限。
        for (const int window : {131072, 16384}) {
            FakeModelClient client;
            client.scriptedRounds.append(QList<Agent::ToolCall>{
                {QStringLiteral("web"), QStringLiteral("web_search"), {{QStringLiteral("goal"), window}}}});
            BigResultEngine engine;
            engine.payload = QString(12000, QChar(0x5B57));
            AgentLoop loop(&client);
            loop.setToolEngine(&engine);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = window;
            config.profile.maxOutput = 512;
            config.apiKey = QStringLiteral("k");
            config.sessionId = QStringLiteral("artifact-web");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            int sunk = 0;
            loop.setResultArtifactSink([&sunk](const QString &, const QString &) {
                ++sunk;
                return QStringLiteral("artifact-1");
            });
            loop.setHistory({user(QStringLiteral("查一下"))});
            loop.start();
            const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            check(done && sunk == (window > 100000 ? 0 : 1),
                  QStringLiteral("联网结果：上下文 %1 时%2落盘")
                      .arg(window)
                      .arg(window > 100000 ? QStringLiteral("不") : QString()),
                  QString::number(sunk));
        }
    }
    {
        // #292-1 指针契约：外置后的引用要写明 tool=artifact_read、suggestedLength（每页建议
        // 长度=当前上限）与 chars/estimatedTokens，模型按它分页回读不会再撞超限。
        FakeModelClient client;
        client.useTools = true;
        BigResultEngine engine;
        engine.payloadChars = 60000;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("artifact-pointer");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QStringList sunk;
        loop.setResultArtifactSink([&sunk](const QString &, const QString &) {
            sunk.append(QStringLiteral("artifact-1"));
            return QStringLiteral("artifact-1");
        });
        loop.setHistory({user(QStringLiteral("看依赖图"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        QString toolContent;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool) toolContent = message.content;
        }
        const int expectedCap = AgentLoop::toolResultCharCap(8192, 512);
        const auto pointer = QJsonDocument::fromJson(toolContent.toUtf8()).object()
                                 .value(QStringLiteral("data")).toObject();
        check(done && sunk.size() == 1 &&
                  pointer.value(QStringLiteral("suggestedLength")).toInt() == expectedCap &&
                  toolContent.contains(QStringLiteral("artifact-1")) &&
                  toolContent.contains(QStringLiteral("\"truncated\":true")) &&
                  toolContent.contains(QStringLiteral("artifact_read")) &&
                  toolContent.contains(QStringLiteral("suggestedLength")),
              "#292-1 指针写明 artifact_read 与每页建议长度",
              QStringLiteral("落盘 %1 次 / 上限 %2 / %3").arg(sunk.size()).arg(expectedCap).arg(toolContent.left(200)));
    }
    {
        // #292-2 白名单闸：当前技能没下发 artifact_read 时，超限结果不落盘（模型读不回来的
        // artifact 只会丢内容），照原样发给模型。窗口取大，原样发也要装得下。
        FakeModelClient client;
        client.useTools = true;
        BigResultEngine engine;
        engine.advertiseArtifactRead = false;
        engine.payloadChars = 60000;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 81920;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("artifact-gate");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QStringList sunk;
        loop.setResultArtifactSink([&sunk](const QString &toolName, const QString &content) {
            sunk.append(toolName + QLatin1Char(':') + QString::number(content.size()));
            return QStringLiteral("artifact-1");
        });
        loop.setHistory({user(QStringLiteral("看依赖图"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        QString toolContent;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool) toolContent = message.content;
        }
        check(done && sunk.isEmpty() && toolContent.contains(QString(1000, QLatin1Char('x'))),
              "#292-2 schema 没有 artifact_read 时不外置大结果",
              QStringLiteral("落盘 %1 次 / 上下文 %2 字符").arg(sunk.size()).arg(toolContent.size()));
    }
    {
        // #292-6 复用不重复落盘：同一份大结果被去重复用时，指针 ID 只落一次（每次重落
        // 白占会话配额）；两条 tool 消息引用同一个 artifactId。
        FakeModelClient client;
        client.useTools = true;
        client.repeatArguments = true;
        client.toolRoundLimit = 2;
        BigResultEngine engine;
        engine.payloadChars = 60000;
        AgentExecutionController execution;
        execution.setEngine(&engine);
        execution.setSessionId(QStringLiteral("artifact-reuse"));
        AgentLoop loop(&client);
        loop.setToolEngine(&execution);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        config.sessionId = QStringLiteral("artifact-reuse");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        QStringList sunk;
        loop.setResultArtifactSink([&sunk](const QString &toolName, const QString &content) {
            sunk.append(toolName + QLatin1Char(':') + QString::number(content.size()));
            return QStringLiteral("artifact-%1").arg(sunk.size());  // 每次真正落盘给一个新 ID
        });
        int toolMessages = 0;
        loop.setHistory({user(QStringLiteral("再看一次依赖图"))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        QJsonObject firstPointer;
        bool samePointerWithFreshSummary = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role != Agent::Role::Tool) continue;
            const auto body = QJsonDocument::fromJson(message.content.toUtf8()).object();
            const auto pointer = body.value(QStringLiteral("data")).toObject();
            if (++toolMessages == 1) {
                firstPointer = pointer;
            } else {
                samePointerWithFreshSummary = pointer == firstPointer &&
                    message.toolCallId == QLatin1String("call-2") &&
                    body.value(QStringLiteral("summary")).toString().contains(QStringLiteral("复用"));
            }
        }
        check(done && engine.invokeCount == 1 && toolMessages == 2 && sunk.size() == 1 &&
                  firstPointer.value(QStringLiteral("artifactId")) == QLatin1String("artifact-1") &&
                  samePointerWithFreshSummary,
              "#292-6 复用的大结果指针只落一次",
              QString("执行 %1 次 / 结果 %2 条 / 落盘 %3 次")
                  .arg(engine.invokeCount)
                  .arg(toolMessages)
                  .arg(sunk.size()));
    }
    {
        // #292-6 指纹边界：复用只认「同一调用 + 同一份稳定 payload」。
        // (a) 换了参数/内容的大结果不复用指针；(b) 中途来了写操作，缓存作废，之后的读重新落盘。
        struct SinkCase { QStringList names; bool reuseArgs; int expectSinks; const char *label; };
        const QList<SinkCase> cases{
            {{QStringLiteral("fs.list"), QStringLiteral("fs.list")}, false, 2,
             "不同参数的同工具大结果"},
            {{QStringLiteral("fs.list"), QStringLiteral("fs.write"), QStringLiteral("fs.list")},
             true, 3, "写操作之后的读"},
        };
        for (const SinkCase &scenario : cases) {
            FakeModelClient client;
            client.useTools = true;
            client.toolRoundLimit = scenario.names.size();
            client.nextToolNames = scenario.names;
            client.repeatArguments = scenario.reuseArgs;
            BigResultEngine engine;
            engine.payloadChars = 60000;
            AgentLoop loop(&client);
            loop.setToolEngine(&engine);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = 8192;
            config.profile.maxOutput = 512;
            config.apiKey = QStringLiteral("k");
            config.sessionId = QStringLiteral("artifact-fingerprint");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            QStringList sunk;
            loop.setResultArtifactSink([&sunk](const QString &, const QString &) {
                sunk.append(QStringLiteral("artifact-%1").arg(sunk.size() + 1));
                return sunk.constLast();
            });
            loop.setHistory({user(QStringLiteral("查依赖图"))});
            loop.start();
            const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
            // 场景 b 的第二轮同参会走循环自身的去重复用（payload 相同、指纹相同，本可命中），
            // 但中间那次写操作必须清掉缓存；场景 a 两轮参数不同，指纹不同，各落一次。
            const int expect = scenario.reuseArgs ? 3 : 2;
            check(done && sunk.size() == expect,
                  QStringLiteral("#292-6 %1不复用已落 artifact 指针").arg(QLatin1String(scenario.label)),
                  QStringLiteral("落盘 %1 次（期望 %2）").arg(sunk.size()).arg(expect));
        }
    }
    {
        // #291-4/#292-5 关联：发出的请求里 maxOutput 同时受「窗口 − 输入 − safetyMargin」约束，
        // 安全余量取 max(512, ceil(W/100), ceil(E/20))——这里由输入 5% 主导（525 > 512 > 328），
        // 首轮本机低估时「输入 + max_tokens」不会顶穿窗口。
        FakeModelClient client;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 32768;
        config.profile.maxOutput = 22000;  // 不设输入余量的话会发出 22000，输入 10484 时超窗
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        loop.setHistory({user(QString(10480, QChar(u'文')))});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        const int raw = 10480 + 4;  // estimateMessage：CJK 1/字 + 4 消息开销
        const int expected = qMin(22000, 32768 - raw - AgentContextBuilder::safetyMargin(32768, raw));
        check(done && !client.requests.isEmpty() &&
                  client.requests.at(0).maxOutput == expected &&
                  AgentContextBuilder::safetyMargin(32768, raw) == 525,
              "#291-4 请求输出上限按 max(512, W/100, E/20) 的余量收敛",
              QString("maxOutput=%1 / 期望=%2").arg(client.requests.isEmpty() ? 0 : client.requests.at(0).maxOutput)
                  .arg(expected));
    }
    {
        // A9 收尾轮：步数用尽先发一次不带工具的请求，拿到结论才结束。
        FakeModelClient client;
        client.useTools = true;
        client.toolRoundLimit = 5;
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.maxToolSteps = 1;
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        QString failure;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&failure](const Agent::Error &error) { failure = error.message; });
        loop.start();
        // 两批工具（步数上限 1）之后撞上「超过最大工具步数」。
        settleApprovals(loop, 2);
        check(loop.state() == AgentLoop::State::Completed,
              "A9 收尾轮：步数用尽后给出结论再结束");
        check(!client.requests.isEmpty() &&
                  client.requests.constLast().purpose == QStringLiteral("closing") &&
                  client.requests.constLast().tools.isEmpty(),
              "A9 收尾轮：收尾请求不带工具表");
        check(loop.assistantMessage().content.contains(QStringLiteral("结论")),
              "A9 收尾轮：结论进了助手消息");
        check(failure.contains(QStringLiteral("步数")), "A9 收尾轮：终止原因照样报出", failure);
    }
    {
        // A9 收尾轮自己失败：按原终止原因收尾，不重试。
        FakeModelClient client;
        client.useTools = true;
        client.toolRoundLimit = 5;
        client.closingBehaviours = {1};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.maxToolSteps = 1;
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        loop.start();
        settleApprovals(loop, 2);
        check(loop.state() == AgentLoop::State::Failed,
              "A9 收尾失败：收尾请求失败时按原错误收尾");
        check(loop.history().constLast().status == Agent::MessageStatus::Error &&
                  loop.history().constLast().errorText.contains(QStringLiteral("步数")),
              "A9 收尾失败：失败原因还是原来的终止原因");
    }
    {
        // A9 收尾轮没给出正文（只回工具调用）：按原终止原因收尾。
        FakeModelClient client;
        client.useTools = true;
        client.toolRoundLimit = 5;
        client.closingBehaviours = {2};
        FakeToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        config.maxToolSteps = 1;
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查一下目录"))});
        loop.start();
        settleApprovals(loop, 2);
        check(loop.state() == AgentLoop::State::Failed,
              "A9 收尾无正文：拿不到结论就按原错误收尾");
    }
    {
        // A10 合并卡：同一批里的只读调用一张卡，批准后本批不再逐条弹。
        FakeModelClient client;
        Agent::ToolCall listCall;
        listCall.id = QStringLiteral("call-list");
        listCall.name = QStringLiteral("fs.list");
        listCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}};
        Agent::ToolCall readCall;
        readCall.id = QStringLiteral("call-read");
        readCall.name = QStringLiteral("fs.read");
        readCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")}};
        client.scriptedRounds = {{listCall, readCall}};
        BatchApprovalEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查目录并读配置"))});
        int cards = 0;
        int batchCount = 0;
        int batchApplied = 0;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&](const QString &, const Agent::ToolCall &, const QJsonObject &request) {
                             ++cards;
                             batchCount = request.value(QStringLiteral("batch"))
                                              .toObject()
                                              .value(QStringLiteral("count"))
                                              .toInt(0);
                         });
        QObject::connect(&loop, &AgentLoop::batchApprovalApplied, &loop,
                         [&](const Agent::ToolCall &, const QString &) { ++batchApplied; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "A10 合并卡：第一条只读调用弹卡");
        check(cards == 1 && batchCount == 2, "A10 合并卡：卡上写明本批共 2 项只读操作",
              QStringLiteral("cards=%1 batch=%2").arg(cards).arg(batchCount));
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "A10 合并卡：批准后这一轮跑完");
        check(cards == 1 && engine.resolvedCount == 2 && batchApplied == 1,
              "A10 合并卡：第二条由本批批准覆盖，不再弹卡",
              QStringLiteral("cards=%1 resolved=%2 applied=%3")
                  .arg(cards).arg(engine.resolvedCount).arg(batchApplied));
    }
    {
        // A10 不给并卡的档位（严格外发、不可批量放行）：本批每条各弹一张。
        FakeModelClient client;
        Agent::ToolCall listCall;
        listCall.id = QStringLiteral("call-list");
        listCall.name = QStringLiteral("fs.list");
        listCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("mods")}};
        Agent::ToolCall readCall;
        readCall.id = QStringLiteral("call-read");
        readCall.name = QStringLiteral("fs.read");
        readCall.arguments = QJsonObject{{QStringLiteral("path"), QStringLiteral("config/b.toml")}};
        client.scriptedRounds = {{listCall, readCall}};
        BatchApprovalEngine engine;
        engine.mergeable = false;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("查目录并读配置"))});
        int cards = 0;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&](const QString &, const Agent::ToolCall &, const QJsonObject &) { ++cards; });
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "A10 不并卡：第一条只读调用弹卡");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }) && cards == 2,
              "A10 不并卡：第二条照样弹自己的卡");
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }) &&
                  engine.resolvedCount == 2,
              "A10 不并卡：两条各自批准后跑完");
    }
    {
        // B2 指针带关键字段：验证失败的结果落成 artifact 后，指针里直接摆出这次验证的结论，
        // 模型不必再 artifact_search 往返一趟；长字符串截到上限，artifactId 照旧留着深挖。
        AgentToolResult failed;
        failed.status = AgentToolResult::Status::Error;
        failed.summary = QStringLiteral("事务验证未达到目标：核心库缺失");
        failed.error.kind = Agent::ErrorKind::ToolError;
        failed.error.message = failed.summary;
        failed.data = QJsonObject{
            {QStringLiteral("transactionId"), QStringLiteral("tx-1")},
            {QStringLiteral("success"), false},
            {QStringLiteral("exitCode"), 1},
            {QStringLiteral("failureSummary"), QString(600, QLatin1Char('f'))},
            {QStringLiteral("targetSymptomResolved"), false},
            {QStringLiteral("verificationOverridable"), false},
            {QStringLiteral("logTail"), QString(60000, QLatin1Char('x'))},
            {QStringLiteral("verification"),
             QJsonObject{{QStringLiteral("milestoneReached"), false},
                         {QStringLiteral("exitCode"), 1}}}};
        const OversizeRun run = runOversizeTool(QStringLiteral("repair_verify"), failed);
        const QJsonObject pointer = pointerOf(run);
        const QJsonObject keyFields = pointer.value(QStringLiteral("keyFields")).toObject();
        const QString failureSummary = keyFields.value(QStringLiteral("failureSummary")).toString();
        check(run.done && run.sunk.size() == 1 &&
                  pointer.value(QStringLiteral("artifactId")).toString() ==
                      QStringLiteral("artifact-1") &&
                  keyFields.size() == 5 &&
                  keyFields.contains(QStringLiteral("verification.milestoneReached")) &&
                  !keyFields.value(QStringLiteral("verification.milestoneReached")).toBool() &&
                  keyFields.value(QStringLiteral("exitCode")).toInt() == 1 &&
                  keyFields.contains(QStringLiteral("targetSymptomResolved")) &&
                  !keyFields.value(QStringLiteral("targetSymptomResolved")).toBool() &&
                  keyFields.contains(QStringLiteral("verificationOverridable")) &&
                  !keyFields.value(QStringLiteral("verificationOverridable")).toBool() &&
                  failureSummary.size() == 241 && failureSummary.endsWith(QStringLiteral("…")) &&
                  pointer.value(QStringLiteral("hint")).toString().contains(
                      QStringLiteral("keyFields")),
              "B2 验证失败的指针带关键字段（长字符串截断，artifactId 留着深挖）",
              QStringLiteral("落盘 %1 次 / keyFields %2 格 / failureSummary %3 字符")
                  .arg(run.sunk.size())
                  .arg(keyFields.size())
                  .arg(failureSummary.size()));
    }
    {
        // B2 数组字段只带前 3 项：版本列表整页落 artifact，指针里留总数、翻页游标与前 3 个 versionId。
        QJsonArray versions;
        for (int i = 0; i < 5; ++i) {
            versions.append(QJsonObject{{QStringLiteral("versionId"), QStringLiteral("v%1").arg(i)},
                                        {QStringLiteral("versionNumber"),
                                         QStringLiteral("1.%1").arg(i)}});
        }
        AgentToolResult page;
        page.status = AgentToolResult::Status::Ok;
        page.summary = QStringLiteral("可用版本 42 个（本页 5 条）");
        page.data = QJsonObject{{QStringLiteral("total"), 42},
                                {QStringLiteral("count"), 5},
                                {QStringLiteral("nextCursor"), QStringLiteral("5")},
                                {QStringLiteral("versions"), versions},
                                {QStringLiteral("source"), QStringLiteral("modrinth")},
                                {QStringLiteral("blob"), QString(60000, QLatin1Char('y'))}};
        const OversizeRun run = runOversizeTool(QStringLiteral("mods_listVersions"), page);
        const QJsonObject keyFields =
            pointerOf(run).value(QStringLiteral("keyFields")).toObject();
        const QJsonArray ids = keyFields.value(QStringLiteral("versions[].versionId")).toArray();
        check(run.done && run.sunk.size() == 1 && keyFields.size() == 4 &&
                  keyFields.value(QStringLiteral("total")).toInt() == 42 &&
                  keyFields.value(QStringLiteral("count")).toInt() == 5 &&
                  keyFields.value(QStringLiteral("nextCursor")).toString() ==
                      QStringLiteral("5") &&
                  ids.size() == 3 && ids.at(0).toString() == QStringLiteral("v0") &&
                  ids.at(1).toString() == QStringLiteral("v1") &&
                  ids.at(2).toString() == QStringLiteral("v2"),
              "B2 版本列表的指针带总数、翻页游标与前 3 个 versionId",
              QStringLiteral("落盘 %1 次 / keyFields %2 格 / versionId %3 个")
                  .arg(run.sunk.size())
                  .arg(keyFields.size())
                  .arg(ids.size()));
    }
    {
        // 读网页一次最多 5 个：落成 artifact 后仍全列，没读到的也留着，联网卡重开会话才数得对。
        QJsonArray pages;
        for (int i = 0; i < 5; ++i) {
            pages.append(QJsonObject{{QStringLiteral("url"), QStringLiteral("https://p%1.example/").arg(i)},
                                     {QStringLiteral("text"), QString(20000, QLatin1Char('z'))}});
        }
        AgentToolResult read;
        read.status = AgentToolResult::Status::Ok;
        read.data = QJsonObject{
            {QStringLiteral("pages"), pages},
            {QStringLiteral("failed"),
             QJsonArray{QJsonObject{{QStringLiteral("url"), QStringLiteral("https://bad.example/")},
                                    {QStringLiteral("reason"), QStringLiteral("目标返回 HTTP 404。")}}}}};
        const QJsonObject keyFields = pointerOf(runOversizeTool(QStringLiteral("web_fetch"), read))
                                          .value(QStringLiteral("keyFields")).toObject();
        check(keyFields.value(QStringLiteral("pages[].url")).toArray().size() == 5 &&
                  keyFields.value(QStringLiteral("failed[].reason")).toArray().size() == 1,
              "B2 读网页的指针带全部网址与没读到的原因",
              QString::fromUtf8(QJsonDocument(keyFields).toJson(QJsonDocument::Compact)));
    }
    {
        // B2 边界：没登记关键字段的工具不带 keyFields；超限的对象整格丢掉，null 照留（没有下一页）。
        AgentToolResult plain;
        plain.status = AgentToolResult::Status::Ok;
        plain.summary = QStringLiteral("目录元数据");
        plain.data = QJsonObject{{QStringLiteral("nodes"), QString(60000, QLatin1Char('z'))}};
        const OversizeRun plainRun = runOversizeTool(QStringLiteral("fs_list"), plain);
        const QJsonObject plainPointer = pointerOf(plainRun);
        check(plainRun.done && plainRun.sunk.size() == 1 &&
                  !plainPointer.contains(QStringLiteral("keyFields")) &&
                  !plainPointer.value(QStringLiteral("hint")).toString().contains(
                      QStringLiteral("keyFields")),
              "B2 没登记关键字段的工具指针不带 keyFields");

        AgentToolResult range;
        range.status = AgentToolResult::Status::Ok;
        range.summary = QStringLiteral("日志第 1–2000 行");
        range.data = QJsonObject{
            {QStringLiteral("resolvedSource"), QStringLiteral("instance")},
            {QStringLiteral("firstLine"), 1},
            {QStringLiteral("lastLine"), 2000},
            {QStringLiteral("truncatedBy"), QStringLiteral("char_budget")},
            {QStringLiteral("suggestedNext"),
             QJsonObject{{QStringLiteral("startLine"), 2001},
                         {QStringLiteral("lineCount"), 500},
                         {QStringLiteral("maxChars"), QString(60000, QLatin1Char('w'))}}},
            {QStringLiteral("lines"), QString(60000, QLatin1Char('v'))}};
        const OversizeRun rangeRun = runOversizeTool(QStringLiteral("logs_readRange"), range);
        const QJsonObject rangeFields =
            pointerOf(rangeRun).value(QStringLiteral("keyFields")).toObject();
        check(rangeRun.done && rangeRun.sunk.size() == 1 && rangeFields.size() == 4 &&
                  rangeFields.value(QStringLiteral("resolvedSource")).toString() ==
                      QStringLiteral("instance") &&
                  rangeFields.value(QStringLiteral("firstLine")).toInt() == 1 &&
                  rangeFields.value(QStringLiteral("lastLine")).toInt() == 2000 &&
                  rangeFields.value(QStringLiteral("truncatedBy")).toString() ==
                      QStringLiteral("char_budget") &&
                  !rangeFields.contains(QStringLiteral("suggestedNext")),
              "B2 超限的对象整格丢掉，其余关键字段照带",
              QStringLiteral("keyFields %1 格").arg(rangeFields.size()));

        AgentToolResult lastPage = range;
        lastPage.data.insert(QStringLiteral("suggestedNext"), QJsonValue(QJsonValue::Null));
        const OversizeRun lastPageRun = runOversizeTool(QStringLiteral("logs_readRange"), lastPage);
        const QJsonObject lastPageFields =
            pointerOf(lastPageRun).value(QStringLiteral("keyFields")).toObject();
        check(lastPageRun.done && lastPageRun.sunk.size() == 1 &&
                  lastPageFields.size() == 5 &&
                  lastPageFields.contains(QStringLiteral("suggestedNext")) &&
                  lastPageFields.value(QStringLiteral("suggestedNext")).isNull(),
              "B2 null 的关键字段照留（没有下一页）",
              QStringLiteral("keyFields %1 格").arg(lastPageFields.size()));

        // #502-5：指针统一保留预算、证据编号与错误码；`artifact.read` 的 length 按字符换算。
        {
            AgentToolResult budgeted;
            budgeted.status = AgentToolResult::Status::Ok;
            budgeted.summary = QStringLiteral("日志结尾");
            budgeted.data = QJsonObject{
                {QStringLiteral("budget"),
                 QJsonObject{{QStringLiteral("tool"), QStringLiteral("logs.tail")},
                             {QStringLiteral("used"), 3},
                             {QStringLiteral("limit"), 6},
                             {QStringLiteral("remaining"), 3}}},
                {QStringLiteral("evidenceIds"), QJsonArray{QStringLiteral("E3")}},
                {QStringLiteral("evidence"),
                 QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("E1")}},
                            QJsonObject{{QStringLiteral("id"), QStringLiteral("E2")}}}},
                {QStringLiteral("blob"), QString(60000, QLatin1Char('x'))}};
            const OversizeRun budgetRun = runOversizeTool(QStringLiteral("logs_tail"), budgeted);
            const QJsonObject budgetPointer = pointerOf(budgetRun);
            const QJsonArray ids = budgetPointer.value(QStringLiteral("evidenceIds")).toArray();
            check(budgetRun.done && budgetRun.sunk.size() == 1 &&
                      budgetPointer.value(QStringLiteral("budget")).toObject()
                          .value(QStringLiteral("remaining")).toInt() == 3 &&
                      ids.size() == 3 && ids.at(0).toString() == QStringLiteral("E3") &&
                      ids.at(1).toString() == QStringLiteral("E1") &&
                      ids.at(2).toString() == QStringLiteral("E2") &&
                      !budgetPointer.contains(QStringLiteral("errorCode")),
                  "#502-5 指针保留预算与证据编号（evidenceIds 与 evidence[].id 的并集）",
                  QStringLiteral("ids=%1").arg(ids.size()));

            AgentToolResult failed = budgeted;
            failed.status = AgentToolResult::Status::Error;
            failed.error.kind = Agent::ErrorKind::ToolError;
            failed.error.message = QStringLiteral("读不到这份日志");
            failed.data.insert(QStringLiteral("errorCode"), QStringLiteral("not_found"));
            const OversizeRun failedRun = runOversizeTool(QStringLiteral("logs_tail"), failed);
            check(failedRun.done &&
                      pointerOf(failedRun).value(QStringLiteral("errorCode")).toString() ==
                          QStringLiteral("not_found"),
                  "#502-5 指针保留错误码");

            // fs.read 的正文已经存成模型可读 artifact：不再裹第二层，指针直接指向那一份，
            // sha256 / fileIdentityToken 带进关键字段。
            AgentToolResult read;
            read.status = AgentToolResult::Status::Ok;
            read.summary = QStringLiteral("读取文本：config/a.toml");
            read.data = QJsonObject{{QStringLiteral("path"), QStringLiteral("config/a.toml")},
                                    {QStringLiteral("content"), QString(60000, QLatin1Char('y'))},
                                    {QStringLiteral("modelArtifact"), QStringLiteral("inner-1")},
                                    {QStringLiteral("sha256"), QString(64, QLatin1Char('a'))},
                                    {QStringLiteral("fileIdentityToken"), QStringLiteral("tok-1")},
                                    {QStringLiteral("truncated"), true}};
            const OversizeRun readRun = runOversizeTool(QStringLiteral("fs_read"), read);
            const QJsonObject readPointer = pointerOf(readRun);
            const QJsonObject readFields = readPointer.value(QStringLiteral("keyFields")).toObject();
            check(readRun.done && readRun.sunk.isEmpty() &&
                      readPointer.value(QStringLiteral("artifactId")).toString() ==
                          QStringLiteral("inner-1") &&
                      readFields.value(QStringLiteral("sha256")).toString() ==
                          QString(64, QLatin1Char('a')) &&
                      readFields.value(QStringLiteral("fileIdentityToken")).toString() ==
                          QStringLiteral("tok-1") &&
                      readFields.value(QStringLiteral("modelArtifact")).toString() ==
                          QStringLiteral("inner-1"),
                  "#502-5 fs.read：不再二次包裹已有 artifact，关键字段带进指针",
                  QStringLiteral("落盘 %1 次 / keyFields %2 格")
                      .arg(readRun.sunk.size())
                      .arg(readFields.size()));

            check(AgentLoop::toolResultCharCap(8192, 512) ==
                      AgentLoop::toolResultTokenCap(8192, 512) * 3,
                  "#502-5 artifact.read 的 length 按字符换算（token 上限的 3 倍）",
                  QString::number(AgentLoop::toolResultCharCap(8192, 512)));
        }
    }

    // ---------- P0：argumentsError 不派发也不误命中 {} 缓存 ----------
    {
        class ImmediateOkToolEngine : public FakeToolEngine {
        public:
            AgentToolResult invoke(const Agent::ToolCall &) override {
                invokeCount += 1;
                AgentToolResult result;
                result.status = AgentToolResult::Status::Ok;
                result.summary = QStringLiteral("目录元数据");
                result.data = QJsonObject{{QStringLiteral("entries"), 2}};
                return result;
            }
        };
        FakeModelClient client;
        ImmediateOkToolEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 8192;
        config.profile.maxOutput = 1024;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});

        Agent::ToolCall goodCall;
        goodCall.id = QStringLiteral("call-good");
        goodCall.name = QStringLiteral("fs_list");
        goodCall.arguments = QJsonObject{};
        Agent::ToolCall badCall;
        badCall.id = QStringLiteral("call-bad-json");
        badCall.name = QStringLiteral("fs_list");
        badCall.arguments = QJsonObject{};
        badCall.argumentsError = QStringLiteral("unterminated object");
        badCall.rawArguments = QStringLiteral("{\"path\":\"cut");
        client.scriptedRounds = {{goodCall, badCall}};

        Agent::Message user;
        user.id = QStringLiteral("u-p0-bad-args");
        user.role = Agent::Role::User;
        user.content = QStringLiteral("check files");
        loop.setHistory({user});
        loop.start();
        const bool done = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        QString badToolContent;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool && message.toolCallId == badCall.id) {
                badToolContent = message.content;
            }
        }
        check(done && engine.invokeCount == 1 &&
                  badToolContent.contains(QStringLiteral("invalid_arguments")) &&
                  badToolContent.contains(QStringLiteral("unterminated object")) &&
                  !badToolContent.contains(QStringLiteral("reusedRepeat")),
              "P0：argumentsError 在 AgentLoop 直接回 invalid_arguments，不复用 {} 缓存也不派发",
              QStringLiteral("done=%1 invokes=%2 content=%3")
                  .arg(done)
                  .arg(engine.invokeCount)
                  .arg(badToolContent));
    }

    // ---------- P2：reusedEvidence / 连续失败 / 同工具连续失败 / 混合无进展熔断 & 双层缓存收敛 ----------
    {
        class ScriptedP2Engine : public AgentToolEngine {
        public:
            enum class Mode { ReusedEvidence, AlwaysFail, MixedNoProgress, WriteFailListOk, CountOnlyOk };
            explicit ScriptedP2Engine(Mode m) : mode(m) {}
            QJsonArray schemas() const override { return {}; }
            AgentToolResult resolveApproval(const QString &, bool) override { return {}; }
            void cancelPending() override {}
            bool handles(const QString &) const override { return true; }
            bool allowsResultReuse(const Agent::ToolCall &) const override { return allowReuse; }
            AgentToolResult invoke(const Agent::ToolCall &call) override {
                ++invokeCount;
                AgentToolResult r;
                const QString internal = AgentToolRegistry::internalName(call.name);
                switch (mode) {
                case Mode::ReusedEvidence:
                    r.status = AgentToolResult::Status::Ok;
                    r.summary = QStringLiteral("证据仍有效");
                    r.data = QJsonObject{{QStringLiteral("reusedEvidence"), true}};
                    return r;
                case Mode::AlwaysFail:
                    r.status = AgentToolResult::Status::Error;
                    r.summary = QStringLiteral("模拟工具失败");
                    r.error.kind = Agent::ErrorKind::ToolError;
                    r.error.message = r.summary;
                    return r;
                case Mode::MixedNoProgress:
                    if (internal == QStringLiteral("diagnostics.crashSnapshot")) {
                        r.status = AgentToolResult::Status::Ok;
                        r.summary = QStringLiteral("证据仍有效");
                        r.data = QJsonObject{{QStringLiteral("reusedEvidence"), true}};
                    } else {
                        r.status = AgentToolResult::Status::Error;
                        r.summary = QStringLiteral("其他工具失败");
                        r.error.kind = Agent::ErrorKind::ToolError;
                        r.error.message = r.summary;
                    }
                    return r;
                case Mode::WriteFailListOk:
                    if (internal == QStringLiteral("fs.list")) {
                        r.status = AgentToolResult::Status::Ok;
                        r.summary = QStringLiteral("列表成功");
                    } else {
                        r.status = AgentToolResult::Status::Error;
                        r.summary = QStringLiteral("写入失败");
                        r.error.kind = Agent::ErrorKind::ToolError;
                        r.error.message = r.summary;
                    }
                    return r;
                case Mode::CountOnlyOk:
                    r.status = AgentToolResult::Status::Ok;
                    r.summary = QStringLiteral("新鲜结果");
                    return r;
                }
                return r;
            }
            Mode mode;
            bool allowReuse = false;
            int invokeCount = 0;
        };

        auto runScenario = [](ScriptedP2Engine &engine,
                              const QList<QList<Agent::ToolCall>> &rounds,
                              QString *failureText) {
            FakeModelClient client;
            client.scriptedRounds = rounds;
            AgentLoop loop(&client);
            loop.setToolEngine(&engine);
            AgentLoop::Config config;
            config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
            config.profile.model = QStringLiteral("m");
            config.profile.contextWindow = 8192;
            config.profile.maxOutput = 1024;
            config.apiKey = QStringLiteral("k");
            loop.setConfig(config);
            loop.setRetryDelaysForTest({0, 0});
            QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                             [failureText](const Agent::Error &err) { *failureText = err.message; });
            Agent::Message user;
            user.id = QStringLiteral("u-p2");
            user.role = Agent::Role::User;
            user.content = QStringLiteral("p2 test");
            loop.setHistory({user});
            loop.start();
            return waitFor([&] {
                return loop.state() == AgentLoop::State::Completed ||
                       loop.state() == AgentLoop::State::Failed;
            });
        };

        // 1. reusedEvidence 连续 3 轮触发重复调用收尾轮。
        {
            ScriptedP2Engine engine(ScriptedP2Engine::Mode::ReusedEvidence);
            QList<QList<Agent::ToolCall>> rounds;
            for (int i = 0; i < 6; ++i) {
                rounds.append({Agent::ToolCall{QStringLiteral("ev-%1").arg(i),
                                               QStringLiteral("diagnostics.crashSnapshot"),
                                               QJsonObject{}}});
            }
            QString err;
            const bool done = runScenario(engine, rounds, &err);
            check(done && engine.invokeCount == AgentLoop::kRepeatReuseWindow &&
                      err.contains(QStringLiteral("重复调用")),
                  "P2：reusedEvidence 连续 3 轮触发重复调用熔断",
                  QStringLiteral("invokes=%1 err=%2").arg(engine.invokeCount).arg(err));
        }

        // 2. 不同参数连续 4 轮全部失败触发连续失败熔断。
        {
            ScriptedP2Engine engine(ScriptedP2Engine::Mode::AlwaysFail);
            QList<QList<Agent::ToolCall>> rounds;
            for (int i = 0; i < 7; ++i) {
                rounds.append({Agent::ToolCall{QStringLiteral("fl-%1").arg(i),
                                               QStringLiteral("logs.search"),
                                               QJsonObject{{QStringLiteral("query"),
                                                            QStringLiteral("q-%1").arg(i)}}}});
            }
            QString err;
            const bool done = runScenario(engine, rounds, &err);
            check(done && engine.invokeCount == AgentLoop::kMaxConsecutiveFailedRounds &&
                      err.contains(QStringLiteral("全部调用失败")),
                  "P2：连续 4 轮全部调用失败触发熔断",
                  QStringLiteral("invokes=%1 err=%2").arg(engine.invokeCount).arg(err));
        }

        // 3. A 成功 + B（同一工具）失败交替 4 轮触发同工具连续失败熔断。
        {
            ScriptedP2Engine engine(ScriptedP2Engine::Mode::WriteFailListOk);
            QList<QList<Agent::ToolCall>> rounds;
            for (int i = 0; i < 7; ++i) {
                rounds.append({
                    Agent::ToolCall{QStringLiteral("ok-%1").arg(i), QStringLiteral("fs.list"),
                                    QJsonObject{{QStringLiteral("path"), QStringLiteral("d-%1").arg(i)}}},
                    Agent::ToolCall{QStringLiteral("wf-%1").arg(i), QStringLiteral("fs.write"),
                                    QJsonObject{{QStringLiteral("path"), QStringLiteral("config/%1.toml").arg(i)},
                                                {QStringLiteral("content"), QStringLiteral("x")}}}});
            }
            QString err;
            const bool done = runScenario(engine, rounds, &err);
            check(done && engine.invokeCount == AgentLoop::kMaxSameToolFailures * 2 &&
                      err.contains(QStringLiteral("fs.write")) &&
                      err.contains(QStringLiteral("连续失败")),
                  "P2：A/B 交替时同工具连续失败 4 次触发熔断",
                  QStringLiteral("invokes=%1 err=%2").arg(engine.invokeCount).arg(err));
        }

        // 4. reusedEvidence Ok + 不同工具轮流失败，连续 4 轮无新鲜 Ok 触发无进展熔断。
        {
            ScriptedP2Engine engine(ScriptedP2Engine::Mode::MixedNoProgress);
            const QStringList failingTools{QStringLiteral("logs.search"),
                                           QStringLiteral("logs.tail"),
                                           QStringLiteral("mods.list"),
                                           QStringLiteral("instance.integrity"),
                                           QStringLiteral("instance.classpath")};
            QList<QList<Agent::ToolCall>> rounds;
            for (int i = 0; i < failingTools.size(); ++i) {
                rounds.append({
                    Agent::ToolCall{QStringLiteral("m-ev-%1").arg(i),
                                    QStringLiteral("diagnostics.crashSnapshot"), QJsonObject{}},
                    Agent::ToolCall{QStringLiteral("m-fl-%1").arg(i), failingTools.at(i),
                                    QJsonObject{}}});
            }
            QString err;
            const bool done = runScenario(engine, rounds, &err);
            check(done && engine.invokeCount == AgentLoop::kMaxNoProgressRounds * 2 &&
                      err.contains(QStringLiteral("未获得新的有效工具结果")),
                  "P2：复用 Ok + 轮流失败连续 4 轮触发无进展熔断",
                  QStringLiteral("invokes=%1 err=%2").arg(engine.invokeCount).arg(err));
        }

        // 5. allowsResultReuse() == false 时，AgentLoop 不在 Loop 侧维护第二份缓存，全部交由引擎。
        {
            ScriptedP2Engine engine(ScriptedP2Engine::Mode::CountOnlyOk);
            engine.allowReuse = false;
            QList<QList<Agent::ToolCall>> rounds;
            rounds.append({
                Agent::ToolCall{QStringLiteral("nr-1"), QStringLiteral("fs.list"),
                                QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}},
                Agent::ToolCall{QStringLiteral("nr-2"), QStringLiteral("fs.list"),
                                QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}}}});
            QString err;
            const bool done = runScenario(engine, rounds, &err);
            check(done && engine.invokeCount == 2 && err.isEmpty(),
                  "P2：引擎 allowsResultReuse()==false 时 Loop 不重复缓存同参只读调用",
                  QStringLiteral("invokes=%1 err=%2").arg(engine.invokeCount).arg(err));
        }
    }

    {
        // #499 第 2 项：同一批里两条互不依赖的只读调用并发派发；结果乱序回来也按槽位顺序写回历史。
        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("c-read-1"), QStringLiteral("fs.list"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("a")}}},
            {QStringLiteral("c-read-2"), QStringLiteral("fs.list"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("b")}}}});
        ConcurrentFakeEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("并发只读"))});
        loop.start();
        check(waitFor([&] { return engine.invoked.size() == 2; }),
              "并发只读：两条只读调用在第一条结果回来之前都已派发",
              engine.invoked.join(QLatin1Char(',')));
        engine.deliver(QStringLiteral("c-read-2"));
        engine.deliver(QStringLiteral("c-read-1"));
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "并发只读：两条结果都回来后这一轮完成");
        QStringList order;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Tool) order.append(message.toolCallId);
        }
        check(order == QStringList{QStringLiteral("c-read-1"), QStringLiteral("c-read-2")},
              "并发只读：结果乱序回来也按调用顺序写回历史", order.join(QLatin1Char(',')));
    }
    {
        // 写操作前的串行屏障：只读调用还在飞时，后面的写调用不派发。
        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("w-read"), QStringLiteral("fs.list"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("a")}}},
            {QStringLiteral("w-write"), QStringLiteral("fs.write"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("b")}}}});
        ConcurrentFakeEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("写屏障"))});
        loop.start();
        check(waitFor([&] { return engine.invoked.size() == 1; }) &&
                  !engine.invoked.contains(QStringLiteral("w-write")),
              "写屏障：只读调用还在飞时写调用不派发", engine.invoked.join(QLatin1Char(',')));
        engine.deliver(QStringLiteral("w-read"));
        check(waitFor([&] { return engine.invoked.contains(QStringLiteral("w-write")); }),
              "写屏障：只读结果回来之后才派发写调用", engine.invoked.join(QLatin1Char(',')));
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "写屏障：这一轮完成");
    }
    {
        // #499 + #500：两条并发只读异步调用都回来要可合并审批时，只弹一张卡（count=2），
        // 批准第一张后队列里的第二张自动放行。
        class ConcurrentApprovalEngine : public AgentToolEngine {
        public:
            QJsonArray schemas() const override {
                return QJsonArray{
                    QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                                {QStringLiteral("function"),
                                 QJsonObject{{QStringLiteral("name"), QStringLiteral("fs_list")}}}}};
            }
            AgentToolResult invoke(const Agent::ToolCall &call) override {
                invoked.append(call.id);
                AgentToolResult pending;
                pending.status = AgentToolResult::Status::Pending;
                pending.summary = QStringLiteral("等待异步结果");
                return pending;
            }
            AgentToolResult resolveApproval(const QString &, bool approved) override {
                ++resolvedCount;
                AgentToolResult out;
                out.status = approved ? AgentToolResult::Status::Ok : AgentToolResult::Status::Error;
                out.summary = QStringLiteral("已放行");
                return out;
            }
            void cancelPending() override {}
            bool handles(const QString &internalName) const override {
                return internalName == QStringLiteral("fs.list");
            }
            void setCompletionSink(AgentToolSink sink) override { m_sink = std::move(sink); }
            bool allowsConcurrentRead(const Agent::ToolCall &call) const override {
                return AgentToolRegistry::internalName(call.name) == QStringLiteral("fs.list");
            }
            void deliverApproval(const QString &callId) {
                Agent::ToolCall call;
                call.id = callId;
                call.name = QStringLiteral("fs.list");
                AgentToolResult out;
                out.status = AgentToolResult::Status::ApprovalRequired;
                out.summary = QStringLiteral("需要审批");
                out.approval = QJsonObject{{QStringLiteral("approvalId"), QStringLiteral("a-") + callId},
                                           {QStringLiteral("tool"), call.name},
                                           {QStringLiteral("batchMergeable"), true}};
                if (m_sink) m_sink(call, out);
            }
            QStringList invoked;
            int resolvedCount = 0;
            AgentToolSink m_sink;
        };

        FakeModelClient client;
        client.scriptedRounds.append(QList<Agent::ToolCall>{
            {QStringLiteral("ca-1"), QStringLiteral("fs.list"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("a")}}},
            {QStringLiteral("ca-2"), QStringLiteral("fs.list"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("b")}}}});
        ConcurrentApprovalEngine engine;
        AgentLoop loop(&client);
        loop.setToolEngine(&engine);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setHistory({user(QStringLiteral("并发只读审批合并"))});
        int cards = 0;
        int batchCount = 0;
        int batchApplied = 0;
        QObject::connect(&loop, &AgentLoop::approvalRequested, &loop,
                         [&](const QString &, const Agent::ToolCall &, const QJsonObject &request) {
                             ++cards;
                             batchCount = request.value(QStringLiteral("batch"))
                                              .toObject()
                                              .value(QStringLiteral("count"))
                                              .toInt(0);
                         });
        QObject::connect(&loop, &AgentLoop::batchApprovalApplied, &loop,
                         [&](const Agent::ToolCall &, const QString &) { ++batchApplied; });
        loop.start();
        check(waitFor([&] { return engine.invoked.size() == 2; }),
              "并发异步合并：两条只读调用已同时派发");
        engine.deliverApproval(QStringLiteral("ca-1"));
        check(waitFor([&] { return loop.state() == AgentLoop::State::AwaitingApproval; }),
              "并发异步合并：第一条回来弹卡");
        check(cards == 1 && batchCount == 2,
              "并发异步合并：仍在飞的并发只读调用也计入合并卡 count=2",
              QStringLiteral("cards=%1 batch=%2").arg(cards).arg(batchCount));
        engine.deliverApproval(QStringLiteral("ca-2"));
        loop.resolveApproval(true);
        check(waitFor([&] { return loop.state() == AgentLoop::State::Completed; }),
              "并发异步合并：批准第一张后这一轮完成");
        check(cards == 1 && engine.resolvedCount == 2 && batchApplied == 1,
              "并发异步合并：排队中的第二张卡自动放行，不再弹第二张卡",
              QStringLiteral("cards=%1 resolved=%2 applied=%3")
                  .arg(cards).arg(engine.resolvedCount).arg(batchApplied));
    }
}

