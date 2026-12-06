/**
 * @file AgentLoopTests.cpp
 * @brief 无工具 loop：文本→完成、重试、取消、部分流不自动重发、无 key 报错。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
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
                emit finished(request.requestId, reply);
            });
            return;
        }
        const int mode = behaviours.isEmpty() ? 0 : behaviours.takeFirst();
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
        if (useTools && toolRounds < toolRoundLimit) {
            ++toolRounds;
            QTimer::singleShot(0, this, [this, request, mode] {
                Q_UNUSED(mode);
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content.clear();
                reply.message.status = Agent::MessageStatus::Complete;
                for (int i = 0; i < qMax(1, toolCallsPerRound); ++i) {
                    Agent::ToolCall call;
                    call.id = i == 0 ? QStringLiteral("call-1")
                                     : QStringLiteral("call-%1").arg(i + 1);
                    call.name = toolName;
                    // 每轮换一个路径：默认同一个参数会被 `AgentLoop` 的去重（kRepeatReuseWindow）
                    // 直接复用，测不到"不设限"那一条。
                    call.arguments = QJsonObject{
                        {QStringLiteral("path"), QStringLiteral("dir-%1").arg(repeatArguments ? 1 : toolRounds)}};
                    reply.message.toolCalls.append(call);
                }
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
            reply.usage = Agent::Usage{reportedPromptTokens, 2, false};
            if (!finishReasons.isEmpty()) reply.finishReason = finishReasons.takeFirst();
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
    bool repeatArguments = false;
    bool holdCompaction = false;
    QString heldCompactionId;
    QString compactionReplyText = QStringLiteral("HAND-OFF SUMMARY");
    QString toolName = QStringLiteral("fs.list");
    /// 服务端回报的输入 token；在线校准拿它跟本机估算比。
    qint64 reportedPromptTokens = 10;
    /// 每次回复的 `finish_reason`，按顺序消耗；空 = 不带这个字段。
    QStringList finishReasons;
    QList<int> behaviours;
    QList<int> compactBehaviours;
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
        return QJsonArray{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
    }
    AgentToolResult invoke(const Agent::ToolCall &) override {
        ++invokeCount;
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QStringLiteral("依赖图：87 个模组、381 条边");
        result.data = QJsonObject{{QStringLiteral("nodes"), QString(payloadChars, QLatin1Char('x'))}};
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
};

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
            Agent::Message message = user(QString(210, QChar(u'文')));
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
                      chat.messages.constFirst().content.contains(QString(210, QChar(u'文'))),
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
            Agent::Message message = user(QString(210, QChar(u'文')));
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
            Agent::Message message = user(QString(210, QChar(u'文')));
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
            Agent::Message message = user(QString(210, QChar(u'文')));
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
        loop.setHistory({user(QString(900, QChar(u'文')))});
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
        loop.cancel();
        check(loop.state() == AgentLoop::State::Cancelled && engine.cancelled,
              "Loop 工具：待审批时取消会清空 pending，不执行");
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

        client.toolRounds = 0;  // 再让模型发一次工具调用
        loop.setHistory({user(QStringLiteral("再查一次"))});
        loop.start();
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }),
              "Loop 会话上限：第二次工具调用被挡");
        check(loop.sessionToolCalls() == 1, "Loop 会话上限：被挡的那次不计入次数");
        bool sawLimit = false;
        for (const Agent::Message &message : loop.history()) {
            if (message.role == Agent::Role::Assistant &&
                message.errorText.contains(QStringLiteral("上限"))) {
                sawLimit = true;
            }
        }
        check(sawLimit, "Loop 会话上限：失败原因写清是会话上限");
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
        check(waitFor([&] { return seededLoop.state() == AgentLoop::State::Failed; }),
              "Loop 会话上限：切会话带过来的计数生效");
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
        check(waitFor([&] { return loop.state() == AgentLoop::State::Failed; }),
              "#163 连续只重复读同一份结果时停止循环");
        check(firstEngine.invokeCount == 1 && client.starts == AgentLoop::kRepeatReuseWindow + 1,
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
        // #288 在线校准：服务端回报的输入 token 远大于本机估算时，下一次预算判断按放大后的
        // 占用算。原始估算放得下、校正后放不下的那一发直接拒绝，不再发出去。
        FakeModelClient client;
        client.reportedPromptTokens = 4000;
        AgentLoop loop(&client);
        AgentLoop::Config config;
        config.profile.baseUrl = QStringLiteral("https://api.example.com/v1");
        config.profile.model = QStringLiteral("m");
        config.profile.contextWindow = 2048;
        config.profile.maxOutput = 512;
        config.apiKey = QStringLiteral("k");
        loop.setConfig(config);
        loop.setRetryDelaysForTest({0, 0});
        Agent::ErrorKind failedKind = Agent::ErrorKind::None;
        QObject::connect(&loop, &AgentLoop::turnFailed, &loop,
                         [&failedKind](const Agent::Error &error) { failedKind = error.kind; });
        loop.setHistory({user(QString(300, QChar(u'文')))});
        loop.start();
        const bool firstDone = waitFor([&] { return loop.state() == AgentLoop::State::Completed; });
        check(firstDone && client.requests.size() == 1,
              "#288 第一发按未校正的估算发出去", QString::number(client.requests.size()));
        loop.setHistory({user(QString(300, QChar(u'文')))});
        loop.start();
        const bool refused = waitFor([&] { return failedKind != Agent::ErrorKind::None; });
        check(refused && failedKind == Agent::ErrorKind::ContextOverflow &&
                  client.requests.size() == 1,
              "#288 校正后放不下的一发直接拒绝，不再发请求",
              QString::number(client.requests.size()));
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

}
