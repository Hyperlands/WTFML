/**
 * @file AgentOpenAiClientTests.cpp
 * @brief 本地假服务器：请求适配、流式用量协商、实际请求用量和错误处理。
 */

#include "Support.hpp"

#include "agent/AgentArtifactStore.hpp"
#include "agent/AgentFileToolEngine.hpp"
#include "agent/AgentFileTools.hpp"
#include "agent/AgentSessionLog.hpp"
#include "agent/OpenAiCompatibleClient.hpp"

#include <QCryptographicHash>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QNetworkProxy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <tuple>

void runAgentOpenAiClientTests() {
    QTcpServer server;
    check(server.listen(QHostAddress::LocalHost, 0), "客户端：本地假服务器启动");
    QByteArray requestBody;
    QByteArray response;
    QList<QByteArray> wireRequests;
    QList<QByteArray> queuedResponses;
    const auto httpResponse = [](const QByteArray &status, const QByteArray &type, const QByteArray &body) {
        return "HTTP/1.1 " + status + "\r\nContent-Type: " + type +
               "\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) +
               "\r\n\r\n" + body;
    };
    const auto prepareResponse = [&](const QByteArray &status, const QByteArray &type,
                                     const QByteArray &body) {
        response = httpResponse(status, type, body);
    };
    const auto payload = [](const QByteArray &http) {
        const qsizetype boundary = http.indexOf("\r\n\r\n");
        return boundary < 0 ? QJsonObject() : QJsonDocument::fromJson(http.mid(boundary + 4)).object();
    };
    prepareResponse("400 Bad Request", "application/json",
        R"({"error":{"message":"Invalid 'tools[0].function.name': string does not match pattern. Expected a string that matches the pattern '^[a-zA-Z0-9_-]+$'.","type":"invalid_request_error"}})");
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&] {
        QTcpSocket *socket = server.nextPendingConnection();
        if (socket == nullptr) return;
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, socket,
                         [&, socket, data = QByteArray(), responded = false]() mutable {
            if (responded) return;
            data.append(socket->readAll());
            const qsizetype headerEnd = data.indexOf("\r\n\r\n");
            if (headerEnd < 0) return;
            const QByteArray headers = data.left(headerEnd);
            int contentLength = 0;
            for (const QByteArray &line : headers.split('\n')) {
                if (line.toLower().startsWith("content-length:")) {
                    contentLength = line.mid(15).trimmed().toInt();
                }
            }
            if (data.size() < headerEnd + 4 + contentLength) return;
            responded = true;
            requestBody = data;
            wireRequests.append(data);
            socket->write(queuedResponses.isEmpty() ? response : queuedResponses.takeFirst());
            socket->flush();
            socket->disconnectFromHost();
        });
    });

    QTemporaryDir fixture;
    AgentFileTools files;
    AgentArtifactStore artifacts(fixture.path());
    AgentFileToolEngine engine(&files, &artifacts, [](QString *) { return AgentToolContext{}; });

    QList<QPair<QString, Agent::RequestUsage>> records;
    OpenAiCompatibleClient client;
    QObject::connect(&client, &AgentModelClient::requestUsageRecorded, &client,
                     [&records](const QString &sessionId, const Agent::RequestUsage &record) {
                         records.emplaceBack(sessionId, record);
                     });
    Agent::ModelRequest request;
    request.requestId = QStringLiteral("req-1");
    request.profileId = QStringLiteral("profile-a");
    request.sessionId = QStringLiteral("session-a");
    request.baseUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    request.model = QStringLiteral("deepseek-flash");
    request.apiKey = QStringLiteral("test-key-123456");
    request.stream = true;
    request.tools = engine.schemas();
    request.systemPrompt = QStringLiteral("system");
    Agent::Message user;
    user.role = Agent::Role::User;
    user.content = QStringLiteral("hi");
    request.messages = {user};

    Agent::Error captured;
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    int failures = 0;
    int successes = 0;
    QObject::connect(&client, &AgentModelClient::failed, &loop,
                     [&](const QString &id, const Agent::Error &error) {
                         if (id != request.requestId) return;
                         ++failures;
                         captured = error;
                         loop.quit();
                     });
    deadline.start(4000);
    client.start(request);
    if (captured.isEmpty()) loop.exec();
    check(captured.kind == Agent::ErrorKind::Protocol,
          "客户端：HTTP 400 分类为 Protocol", Agent::errorKey(captured.kind));
    check(captured.message.contains(QStringLiteral("tools[0].function.name")),
          "客户端：400 的非流式错误体不会被 SSE 解析丢掉", captured.message);
    // 判据不看错误体：带 stream_options 的 400 一律去掉重试一次，所以这里两次请求、
    // 两条用量记录；重试仍是同一份 400，报的是重试那次的错误。
    check(wireRequests.size() == 2 && records.size() == 2 && failures == 1 &&
              records.value(0).second.purpose == QStringLiteral("chat") &&
              records.value(0).second.usage.promptTokens == -1 &&
              records.value(0).second.usage.completionTokens == -1 &&
              !payload(wireRequests.value(1)).contains(QStringLiteral("stream_options")),
          "#207 无关 HTTP 400 也去掉用量选项重试一次，缺失用量为未知",
          QStringLiteral("posts=%1 records=%2").arg(wireRequests.size()).arg(records.size()));

    const QJsonArray tools = payload(requestBody).value(QStringLiteral("tools")).toArray();
    bool allWireNamesSafe = !tools.isEmpty();
    for (const QJsonValue &value : tools) {
        const QString name = value.toObject()
                                 .value(QStringLiteral("function"))
                                 .toObject()
                                 .value(QStringLiteral("name"))
                                 .toString();
        allWireNamesSafe = allWireNamesSafe && !name.contains(QLatin1Char('.'));
    }
    check(allWireNamesSafe, "客户端：请求里的 function name 不含点号，符合 DeepSeek/OpenAI 规则");

    Agent::Usage usage;
    QObject::connect(&client, &AgentModelClient::finished, &loop,
                     [&](const QString &id, const Agent::ModelReply &reply) {
                         if (id != request.requestId) return;
                         ++successes;
                         usage = reply.usage;
                         loop.quit();
                     });
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ready"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1200,"completion_tokens":2,"prompt_cache_hit_tokens":1024,"prompt_cache_miss_tokens":176}})");
    requestBody.clear();
    request.requestId = QStringLiteral("req-cache-json");
    request.purpose = QStringLiteral("compaction");
    request.stream = false;
    request.reasoningEcho = QStringLiteral("send-back");
    request.messages.first().modelContext = QStringLiteral("Workflow state: collect");
    Agent::Message assistant;
    assistant.role = Agent::Role::Assistant;
    assistant.reasoning = QStringLiteral("previous reasoning");
    assistant.content = QStringLiteral("previous reply");
    request.messages.append(assistant);
    deadline.start(4000);
    client.start(request);
    loop.exec();
    check(usage.cachedPromptTokens == 1024 && usage.cacheMissTokens == 176 && usage.promptTokens == 1200 &&
              !records.isEmpty() && records.constLast().second.usage.cacheMissTokens == 176 &&
              records.constLast().second.purpose == QStringLiteral("compaction"),
          "#207 客户端读取 DeepSeek 非流式缓存命中和未命中，压缩请求标为 compaction");
    request.purpose = QStringLiteral("chat");
    check(Agent::Usage::fromJson(usage.toJson()).cachedPromptTokens == 1024 &&
              Agent::Usage::fromJson({}).cachedPromptTokens == -1,
          "#163 缓存统计可往返保存，旧会话缺省为未知");
    const auto jsonRequest = QJsonDocument::fromJson(requestBody.mid(requestBody.indexOf("\r\n\r\n") + 4)).object();
    const auto jsonMessages = jsonRequest.value(QStringLiteral("messages")).toArray();
    check(jsonRequest.value(QStringLiteral("stream")).isBool() && !jsonRequest.value(QStringLiteral("stream")).toBool() &&
              jsonMessages.at(2).toObject().value(QStringLiteral("reasoning_content")).toString() == assistant.reasoning,
          "#163 实际 API 请求按配置发送非流式与历史推理");

    prepareResponse("200 OK", "text/event-stream",
        "data: {\"choices\":[{\"delta\":{\"content\":\"ready\"},\"finish_reason\":\"stop\"}],\"usage\":null}\n\n"
        "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":1200,\"completion_tokens\":2,\"prompt_tokens_details\":{\"cached_tokens\":0}}}\n\n"
        "data: [DONE]\n\n");
    requestBody.clear();
    request.requestId = QStringLiteral("req-cache-sse");
    request.stream = true;
    user.content = QStringLiteral("continue");
    user.modelContext = QStringLiteral("Workflow state: execute");
    request.messages.append(user);
    usage = {};
    deadline.start(4000);
    client.start(request);
    loop.exec();
    check(usage.cachedPromptTokens == 0 && usage.promptTokens == 1200 && usage.cacheMissTokens == 1200,
          "#207 OpenAI 流式零命中有明确计数，可计算未命中量");
    const auto sseRequest = QJsonDocument::fromJson(requestBody.mid(requestBody.indexOf("\r\n\r\n") + 4)).object();
    auto sseMessages = sseRequest.value(QStringLiteral("messages")).toArray();
    const bool grewByOne = sseMessages.size() == jsonMessages.size() + 1 && !jsonMessages.isEmpty();
    if (grewByOne) sseMessages.removeLast();
    check(grewByOne && sseMessages == jsonMessages &&
              sseRequest.value(QStringLiteral("tools")) == jsonRequest.value(QStringLiteral("tools")),
          "#163 实际 API 请求保留已有消息和工具定义");

    const auto runChat = [&](const QString &id) {
        request.requestId = id;
        requestBody.clear();
        wireRequests.clear();
        records.clear();
        failures = successes = 0;
        captured = {};
        usage = {};
        deadline.start(4000);
        client.start(request);
        if (failures + successes == 0) loop.exec();
        deadline.stop();
        check(failures + successes == 1, "#207 对外仅发送一次终止信号", id);
    };

    prepareResponse("400 Bad Request", "application/json",
        R"({"error":{"message":"This model's maximum context length is 8192 tokens. However, you requested 9000 tokens. Please reduce the length of the messages."}})");
    runChat(QStringLiteral("req-context-overflow"));
    check(failures == 1 && captured.kind == Agent::ErrorKind::ContextOverflow,
          "#207 端点报上下文超长时归到 ContextOverflow，Loop 据此压缩重试",
          Agent::errorKey(captured.kind) + QStringLiteral(" / ") + captured.message);

    const QString streamOptions = QStringLiteral("stream_options");
    const QByteArray readySse =
        "data: {\"choices\":[{\"delta\":{\"content\":\"ready\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    const QByteArray rejectedOptions =
        R"({"error":{"message":"Unrecognized request argument supplied: stream_options","param":"stream_options"}})";
    prepareResponse("200 OK", "text/event-stream", readySse);
    queuedResponses.append(httpResponse("400 Bad Request", "application/json", rejectedOptions));
    request.systemRole = QStringLiteral("developer");
    request.model = QStringLiteral("gateway/") + request.apiKey;
    Agent::Message ignoredSystem;
    ignoredSystem.role = Agent::Role::System;
    ignoredSystem.content = QStringLiteral("旧系统消息不会在线上发送");
    request.messages.prepend(ignoredSystem);
    request.tools = QJsonArray{
        QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                    {QStringLiteral("function"), QJsonObject{{QStringLiteral("name"), QStringLiteral("b")}}}},
        QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                    {QStringLiteral("function"), QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}}}},
    };
    runChat(QStringLiteral("req-fallback"));
    QJsonObject firstPayload = payload(wireRequests.value(0));
    const QJsonObject retryPayload = payload(wireRequests.value(1));
    check(successes == 1 && failures == 0 && wireRequests.size() == 2 &&
              firstPayload.value(streamOptions).toObject().value(QStringLiteral("include_usage")).toBool() &&
              !retryPayload.contains(streamOptions),
          "#207 明确拒绝用量选项后只重试一次，沿用对外请求 ID",
          QStringLiteral("posts=%1 records=%2 successes=%3 failures=%4 HTTP=%5 options=%6 result=%7")
              .arg(wireRequests.size()).arg(records.size()).arg(successes).arg(failures)
              .arg(captured.httpStatus).arg(firstPayload.contains(streamOptions)).arg(captured.message));
    firstPayload.remove(streamOptions);
    check(firstPayload == retryPayload &&
              firstPayload.value(QStringLiteral("model")).toString() == request.model,
          "#207 重试仅省略用量选项，模型 ID 仍按原值发送");
    const auto original = records.value(0).second;
    const auto fallback = records.value(1).second;
    check(records.size() == 2 && records.value(0).first == request.sessionId &&
              records.value(1).first == request.sessionId && original.requestId == request.requestId &&
              !fallback.requestId.isEmpty() && fallback.requestId != original.requestId &&
              original.durationMs >= 0 && fallback.durationMs >= 0 &&
              original.usage.promptTokens == -1 && fallback.usage.cacheMissTokens == -1 &&
              original.model == QStringLiteral("gateway/<redacted>") && fallback.model == original.model,
          "#207 失败与降级尝试各记录一次，模型字段遮盖实际密钥");

    const auto hash = [](const QJsonArray &array) {
        return QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(array).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    };
    const QJsonArray sentMessages = firstPayload.value(QStringLiteral("messages")).toArray();
    const QJsonArray sentTools = firstPayload.value(QStringLiteral("tools")).toArray();
    check(!sentMessages.isEmpty() && sentTools.size() == 2 && original.messageCount == sentMessages.size() &&
              original.messageCount == request.messages.size() &&
              original.systemPromptHash == hash(QJsonArray{sentMessages.first()}) &&
              original.toolsSchemaHash == hash(QJsonArray{sentTools.at(1), sentTools.at(0)}) &&
              original.toolsOrderHash == hash(QJsonArray{QStringLiteral("b"), QStringLiteral("a")}) &&
              fallback.systemPromptHash == original.systemPromptHash &&
              fallback.toolsSchemaHash == original.toolsSchemaHash && fallback.toolsOrderHash == original.toolsOrderHash,
          "#207 根据线上开发者消息、按名称排序的工具定义和工具原始顺序散列");

    request.tools = QJsonArray{request.tools.at(1), request.tools.at(0)};
    request.model = QStringLiteral("other-model");
    runChat(QStringLiteral("req-suppression"));
    const auto reordered = records.value(0).second;
    check(successes == 1 && wireRequests.size() == 1 && !payload(requestBody).contains(streamOptions) &&
              reordered.toolsSchemaHash == original.toolsSchemaHash &&
              reordered.toolsOrderHash != original.toolsOrderHash,
          "#207 端点级拒绝适用于同一配置的其他模型，调换工具只改变顺序散列");

    const QString originalEndpoint = request.baseUrl;
    request.baseUrl += QStringLiteral("/other");
    runChat(QStringLiteral("req-other-endpoint"));
    check(successes == 1 && wireRequests.size() == 1 && payload(requestBody).contains(streamOptions),
          "#207 同一配置的不同端点独立协商");
    request.baseUrl = originalEndpoint;
    request.profileId = QStringLiteral("profile-b");
    queuedResponses.append(httpResponse("400 Bad Request", "application/json",
        R"({"error":{"message":"This model does not support the stream_options parameter."}})"));
    runChat(QStringLiteral("req-other-profile"));
    check(successes == 1 && wireRequests.size() == 2 && payload(wireRequests.value(0)).contains(streamOptions) &&
              !payload(wireRequests.value(1)).contains(streamOptions),
          "#207 不同配置独立协商，可识别模型级拒绝");
    runChat(QStringLiteral("req-model-suppression"));
    check(successes == 1 && wireRequests.size() == 1 && !payload(requestBody).contains(streamOptions),
          "#207 同一模型保留已协商的选项能力");
    request.model = QStringLiteral("third-model");
    runChat(QStringLiteral("req-model-independent"));
    check(successes == 1 && wireRequests.size() == 1 && payload(requestBody).contains(streamOptions),
          "#207 模型级拒绝保留其他模型的用量选项");

    prepareResponse("200 OK", "text/event-stream",
        "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"input_tokens\":50,\"cache_read_input_tokens\":800}}\n\n"
        "data: {\"usage\":{\"cache_creation_input_tokens\":150,\"output_tokens\":2}}\n\n"
        "data: [DONE]\n\n");
    runChat(QStringLiteral("req-anthropic"));
    check(successes == 1 && usage.promptTokens == 1000 && usage.cachedPromptTokens == 800 &&
              usage.cacheMissTokens == 200 && usage.completionTokens == 2 &&
              records.value(0).second.usage.cacheMissTokens == 200,
          "#207 Anthropic 原生输入不含缓存读取和写入，合并分片并按本次总输入计数");

    request.stream = false;
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"cached_tokens":4000000000,"usage":{"completion_tokens":0}})");
    runChat(QStringLiteral("req-gateway"));
    check(successes == 1 && !payload(requestBody).contains(streamOptions) && usage.cachedPromptTokens == 4000000000LL &&
              usage.promptTokens == -1 && usage.completionTokens == 0 && usage.cacheMissTokens == -1,
          "#207 网关顶层缓存计数保留 64 位值，明确零值与未知值区分");
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":13,"cached_tokens":10}})");
    runChat(QStringLiteral("req-gateway-miss"));
    check(successes == 1 && usage.cacheMissTokens == 3,
          "#207 网关用量字段有明确的输入和命中计数时可计算未命中量");
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":9,"cached_tokens":10}})");
    runChat(QStringLiteral("req-gateway-inconsistent"));
    check(successes == 1 && usage.cacheMissTokens == -1,
          "#207 命中计数大于输入总量时不计算未命中量");
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_cache_hit_tokens":10,"prompt_cache_miss_tokens":3}})");
    runChat(QStringLiteral("req-deepseek-split"));
    check(successes == 1 && usage.promptTokens == 13 && usage.cacheMissTokens == 3,
          "#207 DeepSeek 缺少输入总量时合并显式命中和未命中量");
    prepareResponse("200 OK", "application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1000,"cache_read_input_tokens":800,"cache_creation_input_tokens":150}})");
    runChat(QStringLiteral("req-anthropic-normalized"));
    check(successes == 1 && usage.promptTokens == 1000 && usage.cachedPromptTokens == 800 &&
              usage.cacheMissTokens == 200 && usage.completionTokens == -1,
          "#207 兼容层 prompt_tokens 已含读取和写入，写入量不等于总未命中量");

    request.stream = true;
    prepareResponse("400 Bad Request", "text/event-stream", readySse);
    int deltas = 0;
    int reasoningDeltas = 0;
    const auto textConnection = QObject::connect(&client, &AgentModelClient::textDelta, &loop,
        [&](const QString &id, const QString &) {
            if (id != request.requestId) return;
            ++deltas;
            if (id == QLatin1String("req-cancel")) client.cancel(id);
        });
    const auto reasoningConnection = QObject::connect(&client, &AgentModelClient::reasoningDelta, &loop,
        [&](const QString &id, const QString &) {
            if (id == request.requestId) ++reasoningDeltas;
        });
    runChat(QStringLiteral("req-http-error-sse-body"));
    check(failures == 1 && captured.httpStatus == 400 && deltas == 0 &&
              !payload(wireRequests.value(wireRequests.size() - 1))
                   .contains(QStringLiteral("stream_options")),
          "#207 HTTP 400 响应即使形似 SSE 也不会交付增量，只去掉用量选项重试一次",
          QStringLiteral("posts=%1").arg(wireRequests.size()));

    const auto truncatedResponse = [](const QByteArray &type, const QByteArray &body) {
        return "HTTP/1.1 200 OK\r\nContent-Type: " + type + "\r\nConnection: close\r\nContent-Length: " +
               QByteArray::number(body.size() + 512) + "\r\n\r\n" + body;
    };
    const QByteArray partialSse = "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n";
    response = truncatedResponse("text/event-stream", partialSse);
    runChat(QStringLiteral("req-partial-failure"));
    check(failures == 1 && !captured.retryable && deltas == 1 && records.size() == 1 &&
              wireRequests.size() == 1,
          "#207 收到部分流式内容后连接中断，记录一次且不重放");

    response = truncatedResponse("text/event-stream",
        "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":11}}\n\n");
    runChat(QStringLiteral("req-usage-only-disconnect"));
    check(failures == 1 && !captured.retryable && records.size() == 1 &&
              records.value(0).second.usage.promptTokens == 11,
          "#207 已接收正数用量后断开连接，不标记为可重试");

    response = truncatedResponse("text/event-stream", readySse);
    runChat(QStringLiteral("req-done-disconnect"));
    check(successes == 1 && records.size() == 1,
          "#207 已收到 DONE 时按完整流处理，随后断开不覆盖成功结果");

    request.stream = false;
    response = truncatedResponse("application/json",
        R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}]})");
    runChat(QStringLiteral("req-nonstream-disconnect"));
    check(failures == 1 && captured.kind == Agent::ErrorKind::Network && records.size() == 1,
          "#207 非流式传输提前断开时仍报告网络错误");
    request.stream = true;

    prepareResponse("200 OK", "text/event-stream",
        "data: {\"choices\":[{\"delta\":{\"content\":\"cancel\",\"reasoning\":\"stale\"}}],"
        "\"usage\":{\"prompt_tokens\":11}}\n\n" + readySse);
    deltas = 0;
    runChat(QStringLiteral("req-cancel"));
    check(failures == 1 && captured.kind == Agent::ErrorKind::Cancelled &&
              records.size() == 1 && records.value(0).second.usage.promptTokens == 11 &&
              deltas == 1 && reasoningDeltas == 0 && wireRequests.size() == 1,
          "#207 在增量回调内取消只终止一次，保留已收用量，丢弃后续增量");
    QObject::disconnect(textConnection);
    QObject::disconnect(reasoningConnection);

    prepareResponse("400 Bad Request", "application/json",
        R"({"error":{"message":"Unknown parameter: stream_options[include_usage]"}})");
    request.profileId = QStringLiteral("profile-rejected-twice");
    runChat(QStringLiteral("req-no-second-fallback"));
    check(failures == 1 && wireRequests.size() == 2 && records.size() == 2 &&
              payload(wireRequests.value(0)).contains(streamOptions) &&
              !payload(wireRequests.value(1)).contains(streamOptions),
          "#207 降级后仍报 HTTP 400 时结束请求");

    // 评审要求的三类"识别不到"的拒绝：中文报错、不点名参数的 400、FastAPI 的 422。
    // 判据不看错误体，只看"带了 stream_options 又收到 400/422"，各降级一次并成功。
    struct RejectionCase {
        const char *profileId;
        const char *status;
        const char *body;
        const char *label;
    };
    const RejectionCase rejections[] = {
        {"profile-reject-chinese", "400 Bad Request", "application/json",
         R"({"error":{"message":"请求参数不支持：流式用量选项"}})"},
        {"profile-reject-unnamed", "400 Bad Request", "application/json",
         R"({"error":{"message":"Invalid request"}})"},
        {"profile-reject-422", "422 Unprocessable Entity", "application/json",
         R"({"detail":[{"type":"extra_forbidden","loc":["body","stream_options"]}]})"},
    };
    for (const RejectionCase &one : rejections) {
        prepareResponse("200 OK", "text/event-stream", readySse);
        queuedResponses.append(httpResponse(one.status, "application/json", one.body));
        request.profileId = QString::fromLatin1(one.profileId);
        runChat(QString::fromLatin1(one.label));
        check(successes == 1 && failures == 0 && wireRequests.size() == 2 &&
                  payload(wireRequests.value(0)).contains(streamOptions) &&
                  !payload(wireRequests.value(1)).contains(streamOptions),
              QStringLiteral("#207 降级判据不依赖错误体：%1").arg(QString::fromLatin1(one.label)),
              QStringLiteral("posts=%1 successes=%2 failures=%3")
                  .arg(wireRequests.size()).arg(successes).arg(failures));
    }

    // 重试仍失败：报重试那次的错误，并且**不**记住"不支持"（下一个请求照样带选项）。
    // 第一次 400（触发降级），重试给 500：应当报重试那次的错误。
    prepareResponse("200 OK", "text/event-stream", readySse);
    queuedResponses.append(httpResponse("400 Bad Request", "application/json",
                                       R"({"error":{"message":"Invalid request"}})"));
    queuedResponses.append(httpResponse("500 Internal Server Error", "application/json",
                                       R"({"error":{"message":"boom"}})"));
    request.profileId = QStringLiteral("profile-reject-then-fail");
    runChat(QStringLiteral("req-degrade-then-fail"));
    check(failures == 1 && wireRequests.size() == 2,
          "#207 降级重试仍失败时结束请求");
    prepareResponse("200 OK", "text/event-stream", readySse);
    runChat(QStringLiteral("req-after-failed-degrade"));
    check(successes == 1 && wireRequests.size() == 1 &&
              payload(wireRequests.value(0)).contains(streamOptions),
          "#207 降级重试失败不记住「不支持」，下个请求仍带用量选项",
          QStringLiteral("options=%1").arg(payload(wireRequests.value(0)).contains(streamOptions)));

    // 第一次就是「拒绝用量选项」的 400：用量回调里取消，不应再发起降级请求。
    prepareResponse("400 Bad Request", "application/json",
                    R"({"error":{"message":"Unknown parameter: stream_options[include_usage]"}})");
    request.profileId = QStringLiteral("profile-cancel-fallback");
    const auto cancelFallback = QObject::connect(&client, &AgentModelClient::requestUsageRecorded,
        &loop, [&](const QString &, const Agent::RequestUsage &record) {
            if (record.requestId == QLatin1String("req-cancel-fallback")) client.cancel(request.requestId);
        });
    runChat(QStringLiteral("req-cancel-fallback"));
    QObject::disconnect(cancelFallback);
    check(failures == 1 && captured.kind == Agent::ErrorKind::Cancelled && records.size() == 1 &&
              wireRequests.size() == 1,
          "#207 在首次尝试的用量回调取消时不再发起降级请求",
          QStringLiteral("posts=%1 records=%2 failures=%3 kind=%4")
              .arg(wireRequests.size()).arg(records.size()).arg(failures)
              .arg(Agent::errorKey(captured.kind)));

    prepareResponse("200 OK", "text/event-stream", "data: invalid-json\n\n" + readySse);
    runChat(QStringLiteral("req-malformed-sse"));
    check(failures == 1 && captured.kind == Agent::ErrorKind::Protocol && records.size() == 1 &&
              wireRequests.size() == 1,
          "#207 SSE 解析失败后中止只交付一次协议错误和用量记录");

    request.baseUrl = QStringLiteral("http://api.example.com/v1");
    runChat(QStringLiteral("req-invalid-settings"));
    check(failures == 1 && captured.kind == Agent::ErrorKind::NoConfiguration &&
              records.isEmpty() && wireRequests.isEmpty(),
          "#207 配置校验失败未发 HTTP 请求，也无尝试用量记录");
    request.baseUrl = originalEndpoint;
    request.requestId = QStringLiteral("req-connection-test");
    prepareResponse("200 OK", "application/json", "{}");
    bool connectionTested = false;
    const auto testConnection = QObject::connect(&client, &AgentModelClient::connectionTested, &loop,
        [&](const QString &id, bool ok, int status, const QString &) {
            if (id != request.requestId) return;
            connectionTested = ok && status == 200;
            loop.quit();
        });
    deadline.start(4000);
    client.testConnection(request);
    if (!connectionTested) loop.exec();
    deadline.stop();
    QObject::disconnect(testConnection);
    check(connectionTested && wireRequests.size() == 1 && requestBody.startsWith("GET /models HTTP/1.1") &&
              requestBody.endsWith("\r\n\r\n") && records.isEmpty(),
          "#207 测试连接 GET 没有请求体和聊天用量记录");

    // #456 列模型：没有密钥也发（不带认证头），回环地址不走进程级代理；失败按状态码写清原因。
    const QNetworkProxy previousProxy = QNetworkProxy::applicationProxy();
    QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 1));
    const auto listModels = [&](const QString &id, const QString &key) {
        bool listedOk = false;
        QStringList listed;
        QString summary;
        QMetaObject::Connection connection = QObject::connect(
            &client, &AgentModelClient::modelsListed, &loop,
            [&](const QString &replyId, bool ok, const QStringList &models, const QString &text) {
                if (replyId != id) return;
                listedOk = ok;
                listed = models;
                summary = text;
                loop.quit();
            });
        Agent::ModelRequest list;
        list.requestId = id;
        list.baseUrl = request.baseUrl + QStringLiteral("/v1/");
        list.apiKey = key;
        list.authMode = QStringLiteral("bearer");
        requestBody.clear();
        deadline.start(4000);
        client.listModels(list);
        loop.exec();
        QObject::disconnect(connection);
        return std::make_tuple(listedOk, listed, summary);
    };
    prepareResponse("200 OK", "application/json",
        R"({"object":"list","data":[{"id":"gpt-test","object":"model"},{"id":"group/ds","object":"model"},{"id":"gpt-test"}]})");
    {
        [[maybe_unused]] const auto [ok, models, summary] = listModels(QStringLiteral("models-nokey"), QString());
        check(ok && models == QStringList{QStringLiteral("gpt-test"), QStringLiteral("group/ds")},
              "#456 列模型：没有密钥也发出请求并解析 data[].id（去重、排序）",
              summary + QStringLiteral(" / ") + models.join(QLatin1Char(',')));
        check(requestBody.startsWith("GET /v1/models HTTP/1.1"),
              "#456 列模型：请求路径为 <接口地址>/models，末尾斜杠不重复", QString::fromLatin1(requestBody.left(40)));
        check(!requestBody.toLower().contains("authorization:"), "#456 列模型：没有密钥时不带认证头");
    }
    {
        [[maybe_unused]] const auto [ok, models, summary] = listModels(QStringLiteral("models-key"), QStringLiteral("sk-test-123"));
        check(ok && requestBody.contains("Authorization: Bearer sk-test-123"), "#456 列模型：有密钥时带 Bearer 头");
    }
    prepareResponse("401 Unauthorized", "application/json", R"({"error":{"message":"bad key"}})");
    {
        [[maybe_unused]] const auto [ok, models, summary] = listModels(QStringLiteral("models-401"), QString());
        check(!ok && summary == QStringLiteral("接口返回 401：密钥无效或未填写。"), "#456 列模型：401 写明密钥问题",
              summary);
    }
    prepareResponse("404 Not Found", "text/plain", "nope");
    {
        [[maybe_unused]] const auto [ok, models, summary] = listModels(QStringLiteral("models-404"), QString());
        check(!ok && summary == QStringLiteral("接口返回 404：该服务不提供模型列表。"),
              "#456 列模型：404 写明不提供列表", summary);
    }
    prepareResponse("200 OK", "application/json", R"({"data":[]})");
    {
        [[maybe_unused]] const auto [ok, models, summary] = listModels(QStringLiteral("models-empty"), QString());
        check(!ok && summary == QStringLiteral("接口未返回任何模型。"), "#456 列模型：空列表按失败处理", summary);
    }
    QNetworkProxy::setApplicationProxy(previousProxy);
    check(records.isEmpty(), "#207 列模型 GET 不产生聊天用量记录");

    // ---------------------------------------------------------------- #207 R16 客户端路径
    // 评审要求：纯函数之外还要覆盖客户端。开关关闭时日志里没有 prefix-diff；
    // 开关打开时那条记录只含哈希与区块名，不含提示词原文。
    {
        const QString diagSession = QStringLiteral("session-prefix-diag");
        const QString logPath = AgentSessionLog::pathFor(diagSession);
        QFile::remove(logPath);

        request.sessionId = diagSession;
        request.profileId = QStringLiteral("profile-prefix");
        request.systemPrompt = QStringLiteral("SYSTEM-PROMPT-SECRET-TEXT");
        request.messages = {user};
        user.content = QStringLiteral("hi");
        request.messages = {user};

        prepareResponse("200 OK", "text/event-stream", readySse);
        qunsetenv("WTFML_AGENT_PREFIX_DIAGNOSTICS");
        runChat(QStringLiteral("req-diag-off"));
        const auto readLog = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
        };
        const QString offText = readLog(logPath);
        check(!offText.contains(QStringLiteral("prefix-diff")),
              "#207 R16 诊断开关关闭时日志里没有 prefix-diff", offText.left(120));

        qputenv("WTFML_AGENT_PREFIX_DIAGNOSTICS", "1");
        prepareResponse("200 OK", "text/event-stream", readySse);
        runChat(QStringLiteral("req-diag-on"));
        qunsetenv("WTFML_AGENT_PREFIX_DIAGNOSTICS");
        const QString onText = readLog(logPath);
        check(onText.contains(QStringLiteral("prefix-diff")),
              "#207 R16 开关打开时写入 prefix-diff 记录", onText.left(120));
        // 记录体必须是「区块名 → 64 位十六进制哈希」，只带首处差异的位置信息。
        QString diffLine;
        for (const QString &line : onText.split(QLatin1Char('\n'))) {
            if (line.contains(QStringLiteral("prefix-diff"))) diffLine = line;
        }
        check(!diffLine.isEmpty() &&
                  !diffLine.contains(QStringLiteral("SYSTEM-PROMPT-SECRET-TEXT")) &&
                  !diffLine.contains(QStringLiteral("\"hi\"")),
              "#207 R16 prefix-diff 记录不含提示词与消息原文", diffLine.left(160));
        const qsizetype marker = diffLine.indexOf(QStringLiteral("prefix-diff"));
        const QString json = marker < 0 ? QString() : diffLine.mid(marker + 11).trimmed();
        const QJsonObject diff = QJsonDocument::fromJson(json.toUtf8()).object();
        const QJsonObject hashes = diff.value(QStringLiteral("hashes")).toObject();
        bool allHashes64 = !hashes.isEmpty();
        for (auto it = hashes.begin(); it != hashes.end(); ++it) {
            const QString value = it.value().toString();
            if (value.size() != 64 || value.contains(QRegularExpression(
                                              QStringLiteral("[^0-9a-f]")))) {
                allHashes64 = false;
            }
        }
        check(allHashes64,
              "#207 R16 prefix-diff 的区块值都是 64 位十六进制哈希", json.left(160));
        check(hashes.contains(QStringLiteral("system")) &&
                  hashes.contains(QStringLiteral("tools")) &&
                  hashes.contains(QStringLiteral("history")),
              "#207 R16 prefix-diff 覆盖 system / tools / history 区块", hashes.keys().join(','));

        request.sessionId = QStringLiteral("session-a");
    }
}
