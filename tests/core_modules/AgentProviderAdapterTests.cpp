/**
 * @file AgentProviderAdapterTests.cpp
 * @brief 枚举化协议适配与 URL 边界（本地假服务不会发请求）。
 */

#include "Support.hpp"

#include "agent/AgentContextBuilder.hpp"
#include "agent/AgentContextCompactor.hpp"
#include "agent/AgentProviderAdapters.hpp"

void runAgentProviderAdapterTests() {
    AgentProviderProfile first;
    first.baseUrl = QStringLiteral("https://API.example.com:443/V1/");
    auto second = first;
    second.baseUrl = QStringLiteral("https://api.example.com/V1");
    using AgentProviderAdapters::modelSecretId;
    check(!modelSecretId(first).isEmpty() && modelSecretId(first) == modelSecretId(second),
          "模型密钥：标准端口、主机大小写与末尾斜杠等价");
    for (const QString &changed : {QStringLiteral("https://api.example.com/v1"),
                                   QStringLiteral("https://api.example.com:444/V1"),
                                   QStringLiteral("https://other.example.com/V1")}) {
        second.baseUrl = changed;
        check(!AgentProviderAdapters::sameEndpoint(first.baseUrl, changed) &&
                  modelSecretId(first) != modelSecretId(second), "模型密钥：地址变化后不复用");
    }
    QString problem;
    bool localOrLan = false;
    check(!AgentProviderAdapters::validateBaseUrl("http://api.example.com/v1", &localOrLan, &problem) &&
              !localOrLan && problem.contains(QStringLiteral("公网服务必须使用 https://")),
          "URL：远程 http 被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("ftp://127.0.0.1:11434/v1", &localOrLan, &problem) &&
              problem.contains(QStringLiteral("接口地址必须以 https:// 开头")),
          "URL：非 http/https 协议被拒绝");
    check(AgentProviderAdapters::validateBaseUrl("http://127.0.0.1:11434/v1", &localOrLan, &problem) &&
              localOrLan,
          "URL：本机回环地址的 http 直接通过，不再另设开关");
    check(AgentProviderAdapters::validateBaseUrl("http://localhost:1234/v1", &localOrLan, &problem) &&
              localOrLan &&
              AgentProviderAdapters::validateBaseUrl("http://[::1]:8080/v1", &localOrLan, &problem) &&
              localOrLan,
          "URL：localhost 与 ::1 也按本机处理");
    for (const QString &lanUrl : {
             QStringLiteral("http://10.0.0.2:8080/v1"),
             QStringLiteral("http://172.16.5.1:8080/v1"),
             QStringLiteral("http://192.168.1.5:3425/v1"),
             QStringLiteral("http://100.98.117.121:3425/v1"),
             QStringLiteral("http://169.254.1.1:8080/v1"),
             QStringLiteral("http://[fd00::1]:8080/v1"),
             QStringLiteral("http://[fe80::1]:8080/v1"),
             QStringLiteral("http://nas:8080/v1"),
             QStringLiteral("http://nas.local:8080/v1"),
             QStringLiteral("http://router.lan:8080/v1"),
             QStringLiteral("http://srv.home.arpa:8080/v1"),
             QStringLiteral("http://host.internal:8080/v1"),
             QStringLiteral("http://box.ts.net:8080/v1"),
         }) {
        check(AgentProviderAdapters::validateBaseUrl(lanUrl, &localOrLan, &problem) && localOrLan,
              QStringLiteral("URL：局域网地址允许 http 并判为本机或局域网：%1").arg(lanUrl), problem);
    }
    for (const QString &publicHttpUrl : {
             QStringLiteral("http://172.32.0.1:8080/v1"),
             QStringLiteral("http://100.128.0.1:8080/v1"),
             QStringLiteral("http://8.8.8.8/v1"),
             QStringLiteral("http://[2606:4700::1111]:8080/v1"),
             QStringLiteral("http://api.example.com/v1"),
         }) {
        check(!AgentProviderAdapters::validateBaseUrl(publicHttpUrl, &localOrLan, &problem) &&
                  !localOrLan,
              QStringLiteral("URL：公网地址的 http 仍被拒绝：%1").arg(publicHttpUrl));
    }
    check(!AgentProviderAdapters::validateBaseUrl("https://user:pass@api.example.com/v1", &localOrLan,
                                                  &problem),
          "URL：userinfo 被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1?x=1", &localOrLan, &problem),
          "URL：查询串被拒绝");
    check(!AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1#frag", &localOrLan, &problem),
          "URL：片段被拒绝");
    check(AgentProviderAdapters::validateBaseUrl("https://api.example.com/v1/", &localOrLan, &problem) &&
              !localOrLan,
          "URL：https 通过，按云端处理");

    AgentProviderProfile profile;
    profile.id = QStringLiteral("p");
    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
    profile.model = QStringLiteral("m");
    check(AgentProviderAdapters::validateProfile(profile, &problem),
          "profile：基础字段有效", problem);
    {
        AgentProviderProfile lanNoAuth = profile;
        lanNoAuth.baseUrl = QStringLiteral("http://100.98.117.121:3425/v1");
        lanNoAuth.authMode = QStringLiteral("none");
        check(AgentProviderAdapters::validateProfile(lanNoAuth, &problem),
              "profile：局域网 + 不认证可通过", problem);

        AgentProviderProfile publicNoAuth = profile;
        publicNoAuth.baseUrl = QStringLiteral("https://api.example.com/v1");
        publicNoAuth.authMode = QStringLiteral("none");
        check(!AgentProviderAdapters::validateProfile(publicNoAuth, &problem) &&
                  problem.contains(QStringLiteral("不认证模式仅适用于本机或局域网服务")),
              "profile：公网 + 不认证仍被拒绝");
    }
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
    {
        const auto original = AgentProviderAdapters::snapshotPrefix(request, 6, true);
        auto appendedMessages = messages;
        appendedMessages.append(QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                           {QStringLiteral("content"), QStringLiteral("next turn")}});
        auto next = request;
        next.insert(QStringLiteral("messages"), appendedMessages);
        const auto expanded = AgentProviderAdapters::snapshotPrefix(next, 6, true);
        const auto appendDiff = AgentProviderAdapters::comparePrefix(original, expanded);
        check(appendDiff.value(QStringLiteral("firstChangedBlock")).toString().isEmpty() &&
                  original.hashes.value(QStringLiteral("dynamic")) != expanded.hashes.value(QStringLiteral("dynamic")),
              "adapter：用户动态消息转为历史时，纯追加不改变旧请求前缀");

        QJsonObject changedUser = appendedMessages.at(1).toObject();
        changedUser.insert(QStringLiteral("content"), QStringLiteral("edited"));
        appendedMessages.replace(1, changedUser);
        next.insert(QStringLiteral("messages"), appendedMessages);
        const auto historyDiff = AgentProviderAdapters::comparePrefix(expanded,
            AgentProviderAdapters::snapshotPrefix(next, 6, true));
        check(historyDiff.value(QStringLiteral("firstChangedBlock")) == QLatin1String("history") &&
                  historyDiff.value(QStringLiteral("firstChangedIndex")).toInt(-1) == 0,
              "adapter：定位首个改动历史消息，无原文输出");

        const auto skillOnly = AgentProviderAdapters::buildRequest(
            profile, {user, assistant}, QStringLiteral("system alternate"), tools);
        const auto skillDiff = AgentProviderAdapters::comparePrefix(original,
            AgentProviderAdapters::snapshotPrefix(skillOnly, 6, true));
        check(skillDiff.value(QStringLiteral("firstChangedBlock")) == QLatin1String("skill"),
              "adapter：公共提示不变时先定位到模式提示");

        // #212：压缩前后的两次正常请求，system / skill / tools 不变，首变区块为 history、索引为 0。
        Agent::Message u0 = user;
        u0.id = QStringLiteral("u0");
        u0.content = QStringLiteral("first question");
        Agent::Message a0 = assistant;
        a0.id = QStringLiteral("a0");
        a0.content = QStringLiteral("first answer");
        Agent::Message u1 = user;
        u1.id = QStringLiteral("u1");
        u1.content = QStringLiteral("follow-up");
        const QList<Agent::Message> beforeHistory{u0, a0, u1};
        AgentContextCompactor::State compactedState;
        compactedState.summary = QStringLiteral("compacted hand-off");
        compactedState.coveredThroughId = QStringLiteral("a0");
        const auto projected = AgentContextCompactor::project(beforeHistory, compactedState, 4000);
        const auto preCompactReq = AgentProviderAdapters::buildRequest(
            profile, beforeHistory, QStringLiteral("system prompt"), tools);
        const auto postCompactReq = AgentProviderAdapters::buildRequest(
            profile, projected.messages, QStringLiteral("system prompt"), tools);
        const auto preSnap = AgentProviderAdapters::snapshotPrefix(preCompactReq, 6, true);
        const auto postSnap = AgentProviderAdapters::snapshotPrefix(postCompactReq, 6, true);
        const auto compactDiff = AgentProviderAdapters::comparePrefix(preSnap, postSnap);
        check(projected.problem.isEmpty() &&
                  compactDiff.value(QStringLiteral("firstChangedBlock")) == QLatin1String("history") &&
                  compactDiff.value(QStringLiteral("firstChangedIndex")).toInt(-1) == 0 &&
                  preSnap.hashes.value(QStringLiteral("system")) ==
                      postSnap.hashes.value(QStringLiteral("system")) &&
                  preSnap.hashes.value(QStringLiteral("skill")) ==
                      postSnap.hashes.value(QStringLiteral("skill")) &&
                  preSnap.hashes.value(QStringLiteral("tools")) ==
                      postSnap.hashes.value(QStringLiteral("tools")),
              "#212 adapter：压缩前后两次正常请求首变区块为 history[0]，system 与 tools 不变");
    }
    check(messages.size() == 3, "adapter：system + user + assistant", QString::number(messages.size()));
    check(messages.at(0).toObject().value(QStringLiteral("role")).toString() ==
              QStringLiteral("developer"),
          "adapter：system role 可映射成 developer");
    {
        // 本地 system 说明（压缩提示这类）只在界面显示，不进消息数组。
        Agent::Message local;
        local.role = Agent::Role::System;
        local.content = QStringLiteral("local-only");
        const auto retained = AgentContextBuilder::build(
            {user, assistant, local}, QStringLiteral("system prompt"), 1024, 256);
        const auto sent = AgentProviderAdapters::buildMessages(profile, retained,
                                                               QStringLiteral("system prompt"));
        check(sent.size() == 3 &&
                  sent.at(0).toObject().value(QStringLiteral("role")) == QLatin1String("developer") &&
                  sent.at(0).toObject().value(QStringLiteral("content")) ==
                      QStringLiteral("system prompt") &&
                  sent.at(1).toObject().value(QStringLiteral("role")) == QLatin1String("user"),
              "adapter：本地 system 说明不进请求，系统提示用配置的系统角色");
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
    profile.modelLimitsManual = true;
    const AgentProviderProfile roundTrip =
        AgentProviderProfile::fromJson(profile.toJson());
    check(roundTrip.streamUsageUnsupported,
          "#207 「不支持流式用量」随配置落盘并读回");
    check(roundTrip.modelLimitsManual, "模型上限：手动配置标记随 profile 保存");
    QJsonObject legacy = profile.toJson();
    legacy.remove(QStringLiteral("endpointBoundSecret"));
    check(roundTrip.endpointBoundSecret && !AgentProviderProfile::fromJson(legacy).endpointBoundSecret,
          "模型密钥：已绑定接口的新配置不再迁移旧凭据");
    legacy.remove(QStringLiteral("modelLimitsManual"));
    legacy.insert(QStringLiteral("contextWindow"), 65536);
    legacy.insert(QStringLiteral("maxOutput"), 4098);
    check(!AgentProviderProfile::fromJson(legacy).modelLimitsManual,
          "模型上限：已知旧默认值可迁移");
    legacy.insert(QStringLiteral("contextWindow"), 60000);
    check(AgentProviderProfile::fromJson(legacy).modelLimitsManual,
          "模型上限：无来源的旧自定义值按手动保留");

    // ---------- #389：附件的请求形态 ----------
    {
        AgentProviderProfile plain;
        plain.id = QStringLiteral("p");
        plain.baseUrl = QStringLiteral("https://api.example.com/v1");
        plain.model = QStringLiteral("m");

        Agent::Message bare;
        bare.id = QStringLiteral("u0");
        bare.role = Agent::Role::User;
        bare.content = QStringLiteral("hello");
        const QJsonArray before =
            AgentProviderAdapters::buildMessages(plain, {bare}, QStringLiteral("sys"));
        check(before.size() == 2 && before.at(1).toObject().value(QStringLiteral("content")).isString(),
              "#389 附件：无附件时 content 仍是字符串");

        Agent::Attachment image;
        image.id = QStringLiteral("a1");
        image.fileName = QStringLiteral("shot.png");
        image.mimeType = QStringLiteral("image/png");
        image.bytes = 2048;
        image.width = 1200;
        image.height = 800;
        Agent::Message withImage = bare;
        withImage.attachments = {image};
        withImage.inlinePayloads = {QStringLiteral("data:image/png;base64,AAAA")};
        const QJsonArray parts =
            AgentProviderAdapters::buildMessages(plain, {withImage}, QStringLiteral("sys"));
        const QJsonObject user = parts.at(1).toObject();
        const QJsonArray content = user.value(QStringLiteral("content")).toArray();
        check(content.size() == 2 && content.at(0).toObject().value(QStringLiteral("type")) ==
                                        QLatin1String("text") &&
                  content.at(1).toObject().value(QStringLiteral("image_url")).toObject()
                          .value(QStringLiteral("url")).toString()
                          .startsWith(QStringLiteral("data:image/png;base64,")),
              "#389 附件：一张图时 content 是数组，先文本后图片");

        Agent::Attachment file;
        file.id = QStringLiteral("a2");
        file.fileName = QStringLiteral("pasted-text-1.txt");
        file.mimeType = QStringLiteral("text/plain");
        file.bytes = 3000;
        Agent::Message withText = bare;
        withText.attachments = {file};
        withText.inlinePayloads = {QStringLiteral("正文内容")};
        const QJsonArray textOnly =
            AgentProviderAdapters::buildMessages(plain, {withText}, QStringLiteral("sys"));
        const QJsonValue textContent = textOnly.at(1).toObject().value(QStringLiteral("content"));
        check(textContent.isString() &&
                  textContent.toString().contains(QStringLiteral("[Attached file: pasted-text-1.txt")) &&
                  textContent.toString().contains(QStringLiteral("正文内容")),
              "#389 附件：只带文本附件时 content 仍是字符串");

        Agent::Message unresolved = bare;
        unresolved.attachments = {image};
        const QJsonArray fallback =
            AgentProviderAdapters::buildMessages(plain, {unresolved}, QStringLiteral("sys"));
        const QJsonValue fallbackContent = fallback.at(1).toObject().value(QStringLiteral("content"));
        check(fallbackContent.isString() &&
                  fallbackContent.toString().contains(QStringLiteral("[Image attachment #1 not sent]")) &&
                  !fallbackContent.toString().contains(image.fileName),
              "#389 附件：读取失败时只给出类型和序号，隐藏本地文件名");

        // 前缀诊断：data URL 换成摘要后哈希稳定，换一张图哈希跟着变（摘要对内容敏感）。
        const QJsonObject payload = AgentProviderAdapters::buildRequest(
            plain, {withImage}, QStringLiteral("sys"), {});
        const auto snapshot = AgentProviderAdapters::snapshotPrefix(payload, 0, true);
        const auto again = AgentProviderAdapters::snapshotPrefix(payload, 0, true);
        Agent::Message otherImage = withImage;
        otherImage.inlinePayloads = {QStringLiteral("data:image/png;base64,BBBB")};
        const QJsonObject otherPayload = AgentProviderAdapters::buildRequest(
            plain, {otherImage}, QStringLiteral("sys"), {});
        const auto other = AgentProviderAdapters::snapshotPrefix(otherPayload, 0, true);
        check(snapshot.hashes == again.hashes && !snapshot.messageHashes.isEmpty() &&
                  snapshot.messageHashes != other.messageHashes,
              "#389 附件：带图的快照哈希稳定且对图片内容敏感");
    }

    // ---------- P2：回传历史中的工具名强制归一化为 wireName ----------
    {
        Agent::Message assistantCalls;
        assistantCalls.role = Agent::Role::Assistant;
        assistantCalls.toolCalls = {
            {QStringLiteral("c-1"), QStringLiteral("fs.read"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("a.toml")}}},
            {QStringLiteral("c-2"), QStringLiteral("mcp__srv__op"), QJsonObject{}}};
        Agent::Message toolMsg1;
        toolMsg1.role = Agent::Role::Tool;
        toolMsg1.toolCallId = QStringLiteral("c-1");
        toolMsg1.toolName = QStringLiteral("mods.setEnabled");
        toolMsg1.content = QStringLiteral("{\"ok\":true}");
        Agent::Message toolMsg2;
        toolMsg2.role = Agent::Role::Tool;
        toolMsg2.toolCallId = QStringLiteral("c-2");
        toolMsg2.toolName = QStringLiteral("mcp__srv__op");
        toolMsg2.content = QStringLiteral("{\"ok\":true}");
        const QJsonArray built = AgentProviderAdapters::buildMessages(
            profile, {assistantCalls, toolMsg1, toolMsg2}, QStringLiteral("sys"));
        const QJsonArray wireCalls =
            built.at(1).toObject().value(QStringLiteral("tool_calls")).toArray();
        const QString callName1 = wireCalls.at(0).toObject()
                                      .value(QStringLiteral("function")).toObject()
                                      .value(QStringLiteral("name")).toString();
        const QString callName2 = wireCalls.at(1).toObject()
                                      .value(QStringLiteral("function")).toObject()
                                      .value(QStringLiteral("name")).toString();
        const QString toolName1 = built.at(2).toObject().value(QStringLiteral("name")).toString();
        const QString toolName2 = built.at(3).toObject().value(QStringLiteral("name")).toString();
        check(callName1 == QStringLiteral("fs_read") &&
                  callName2 == QStringLiteral("mcp__srv__op") &&
                  toolName1 == QStringLiteral("mods_setEnabled") &&
                  toolName2 == QStringLiteral("mcp__srv__op"),
              "P2：buildMessages 回传历史工具名归一化为下划线 wireName",
              QStringLiteral("%1,%2,%3,%4").arg(callName1, callName2, toolName1, toolName2));
    }
}
