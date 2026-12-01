/**
 * @file AgentLoopTests.cpp
 * @brief 无工具 loop：文本→完成、重试、取消、部分流不自动重发、无 key 报错。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentLoop.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/AgentTool.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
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
        // 压缩请求先回一段固定摘要，不占 behaviours 的档位。
        if (request.purpose == QStringLiteral("compaction")) {
            QTimer::singleShot(0, this, [this, request] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content = QStringLiteral("HAND-OFF SUMMARY");
                reply.message.status = Agent::MessageStatus::Complete;
                emit finished(request.requestId, reply);
            });
            return;
        }
        const int mode = behaviours.isEmpty() ? 0 : behaviours.takeFirst();
        if (useTools && toolRounds < toolRoundLimit) {
            ++toolRounds;
            QTimer::singleShot(0, this, [this, request] {
                Agent::ModelReply reply;
                reply.message.role = Agent::Role::Assistant;
                reply.message.content.clear();
                reply.message.status = Agent::MessageStatus::Complete;
                Agent::ToolCall call;
                call.id = QStringLiteral("call-1");
                call.name = toolName;
                // 每轮换一个路径：默认同一个参数会被 `AgentLoop` 的去重（kRepeatReuseWindow）
                // 直接复用，测不到"不设限"那一条。
                call.arguments = QJsonObject{
                    {QStringLiteral("path"), QStringLiteral("dir-%1").arg(repeatArguments ? 1 : toolRounds)}};
                reply.message.toolCalls.append(call);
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
            reply.usage = Agent::Usage{10, 2, false};
            emit finished(request.requestId, reply);
        });
    }
    void cancel(const QString &requestId) override { cancelled.append(requestId); }
    void testConnection(const Agent::ModelRequest &) override {}

    int starts = 0;
    int toolRounds = 0;
    /// 连续发几轮工具调用（默认 1 = 老行为：只发一次，之后收尾）。
    int toolRoundLimit = 1;
    bool useTools = false;
    bool repeatArguments = false;
    QString toolName = QStringLiteral("fs.list");
    QList<int> behaviours;
    QList<Agent::ModelRequest> requests;
    QStringList cancelled;
};

class FakeToolEngine : public AgentToolEngine {
public:
    QJsonArray schemas() const override {
        ++schemaReads;
        return QJsonArray{QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}}};
    }
    QJsonArray inventorySchemas() const override { return inventory; }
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
        config.fullToolInventory = true;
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
              "Loop：完整工具声明按内置、MCP 及名称排序");
        engine.inventory = QJsonArray{newMcp, first, second, oldMcp};
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, oldMcp, newMcp},
              "Loop：同会话新发现的 MCP 追加，现有声明保持位置");
        config.profile.model = QStringLiteral("another");
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, newMcp, oldMcp},
              "Loop：换模型时独立建立工具声明");
        engine.inventory = QJsonArray{newMcp, first, second};
        check(send() && client.requests.constLast().tools == QJsonArray{first, second, newMcp},
              "Loop：移除 MCP 后不再发送其声明");
        config.fullToolInventory = false;
        check(send() && client.requests.constLast().tools == engine.schemas(),
              "Loop：默认仅下发当前模式工具");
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

}
