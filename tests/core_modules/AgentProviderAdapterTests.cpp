/**
 * @file AgentProviderAdapterTests.cpp
 * @brief 枚举化协议适配与 URL 边界（本地假服务不会发请求）。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentProviderAdapters.hpp"

void runAgentProviderAdapterTests() {
    QString problem;
    bool loopback = false;
    check(!AgentProviderAdapters::validateBaseUrl("http://api.example.com/v1", &loopback, &problem),
          "URL：远程 http 被拒绝");
    check(AgentProviderAdapters::validateBaseUrl("http://127.0.0.1:11434/v1", &loopback, &problem) &&
              loopback,
          "URL：本机回环地址的 http 直接通过，不再另设开关");
    check(AgentProviderAdapters::validateBaseUrl("http://localhost:1234/v1", &loopback, &problem) &&
              loopback &&
              AgentProviderAdapters::validateBaseUrl("http://[::1]:8080/v1", &loopback, &problem) &&
              loopback,
          "URL：localhost 与 ::1 也按本机处理");
    check(!AgentProviderAdapters::validateBaseUrl("http://192.168.1.5:3425/v1", &loopback, &problem) &&
              !loopback,
          "URL：局域网地址按云端处理，http 被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("https://user:pass@api.example.com/v1", &loopback,
                                                  &problem),
          "URL：userinfo 被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1?x=1", &loopback, &problem),
          "URL：查询串被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1#frag", &loopback, &problem),
          "URL：片段被拒绝");
    check(AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1/", &loopback, &problem) &&
              !loopback,
          "URL：https 通过，按云端处理");

    AgentProviderProfile profile;
    profile.id = QStringLiteral("p");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("m");
    check(AgentProviderAdapters::validateProfile(profile, &problem),
          "profile：基础字段有效", problem);
    profile.authMode = QStringLiteral("api-key-header");
    const QByteArray name = AgentProviderAdapters::authHeaderName(profile);
    const QByteArray value = AgentProviderAdapters::authHeaderValue(profile, QStringLiteral("secret-key"));
    check(name == QByteArray("api-key") && value == QByteArray("secret-key"),
          "adapter：api-key-header 固定头名");
    profile.authMode = QStringLiteral("bearer");
    check(AgentProviderAdapters::authHeaderValue(profile, QStringLiteral("secret-key")) ==
              QByteArray("Bearer secret-key"),
          "adapter：bearer 头");
    profile.authMode = QStringLiteral("bogus");
    check(!profile.validateEnumFields(&problem), "adapter：未知认证模式拒绝");

    profile.authMode = QStringLiteral("bearer");
    profile.maxTokensField = QStringLiteral("max_completion_tokens");
    profile.systemRole = QStringLiteral("developer");
    profile.reasoningEcho = QStringLiteral("send-back");
    profile.sendTemperature = false;
    profile.sendToolChoice = false;
    profile.stream = false;
    Agent::Message user;
    user.role = Agent::Role::User;
    user.content = QStringLiteral("hi");
    Agent::Message assistant;
    assistant.role = Agent::Role::Assistant;
    assistant.content = QStringLiteral("hello");
    assistant.reasoning = QStringLiteral("think");
    QJsonArray tools;
    tools.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("function")},
                             {QStringLiteral("function"),
                              QJsonObject{{QStringLiteral("name"), QStringLiteral("fs.list")}}}});
    const QJsonObject request = AgentProviderAdapters::buildRequest(
        profile, {user, assistant}, QStringLiteral("system prompt"), tools);
    check(request.value(QStringLiteral("stream")).toBool(true) == false,
          "adapter：stream=off 写进请求");
    check(request.contains(QStringLiteral("max_completion_tokens")) &&
              !request.contains(QStringLiteral("max_tokens")),
          "adapter：max_tokens 字段名切换");
    check(!request.contains(QStringLiteral("temperature")),
          "adapter：temperature 可以省略");
    check(!request.contains(QStringLiteral("tool_choice")),
          "adapter：tool_choice 可以省略");
    const QJsonArray messages = request.value(QStringLiteral("messages")).toArray();
    check(messages.size() == 3, "adapter：system + user + assistant", QString::number(messages.size()));
    check(messages.at(0).toObject().value(QStringLiteral("role")).toString() ==
              QStringLiteral("developer"),
          "adapter：system role 可映射成 developer");
    {
        Agent::Message old = user;
        old.content = QString(1800, QLatin1Char('a'));
        Agent::Message local;
        local.role = Agent::Role::System;
        local.content = QStringLiteral("local-only");
        const auto retained = AgentContextBuilder::build(
            {old, assistant, local, user}, QStringLiteral("system prompt"), 1024, 256);
        const auto sent = AgentProviderAdapters::buildMessages(profile, retained, QStringLiteral("system prompt"));
        // 只有开头那一条 system（按配置的角色），本地 System 消息不再单独发送：
        // 多一条 system 部分聊天模板会直接拒绝。
        int systemCount = 0;
        for (const QJsonValue &value : sent) {
            const QString role = value.toObject().value(QStringLiteral("role")).toString();
            if (role == QLatin1String("system") || role == QLatin1String("developer")) {
                ++systemCount;
            }
        }
        check(sent.size() == 4 && systemCount == 1 &&
                  sent.at(0).toObject().value(QStringLiteral("role")) == QLatin1String("developer") &&
                  sent.at(0).toObject().value(QStringLiteral("content")) ==
                      QStringLiteral("system prompt"),
              "adapter：只有开头一条 system，本地 System 消息不再单独发送",
              QStringLiteral("size=%1 system=%2").arg(sent.size()).arg(systemCount));
    }
    check(messages.at(2).toObject().value(QStringLiteral("reasoning_content")).toString() ==
              QStringLiteral("think"),
          "adapter：reasoning 按 send-back 回传");

    profile.baseUrl = QStringLiteral("https://api.openai.com/v1");
    profile.stream = true;
    const auto openAi = AgentProviderAdapters::buildRequest(profile, {user}, {}, {});
    check(openAi.value(QStringLiteral("stream_options")).toObject()
              .value(QStringLiteral("include_usage")).toBool(),
          "#163 OpenAI 流式请求要求返回用量");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    check(AgentProviderAdapters::buildRequest(profile, {user}, {}, {})
              .value(QStringLiteral("stream_options")).toObject()
              .value(QStringLiteral("include_usage")).toBool() &&
              !request.contains(QStringLiteral("stream_options")),
          "#207 兼容端点默认请求流式用量，非流式不发送选项");

    // 配置上记住过「端点不支持」：不再发这个选项（否则每次启动都要先撞一次 400）。
    profile.streamUsageUnsupported = true;
    profile.stream = true;
    const QJsonObject remembered =
        AgentProviderAdapters::buildRequest(profile, {user}, {}, {});
    check(!remembered.contains(QStringLiteral("stream_options")),
          "#207 配置记住「不支持流式用量」后不再发送该选项");
    const AgentProviderProfile roundTrip =
        AgentProviderProfile::fromJson(profile.toJson());
    check(roundTrip.streamUsageUnsupported,
          "#207 「不支持流式用量」随配置落盘并读回");
}
