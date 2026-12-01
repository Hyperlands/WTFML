/**
 * @file AgentProviderAdapters.cpp
 * @brief 请求构造与 URL 校验（见 .hpp）。
 */

#include "AgentProviderAdapters.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QUrl>

namespace AgentProviderAdapters {
namespace {

bool isLoopbackHost(const QString &host) {
    const QString lower = host.toLower();
    return lower == QLatin1String("127.0.0.1") || lower == QLatin1String("localhost") ||
           lower == QLatin1String("::1") || lower == QLatin1String("[::1]");
}

QString withoutTrailingSlash(QString url) {
    while (url.endsWith(QLatin1Char('/'))) {
        url.chop(1);
    }
    return url;
}

}  // namespace

bool validateBaseUrl(const QString &baseUrl, bool *isLoopback, QString *problem) {
    if (isLoopback != nullptr) *isLoopback = false;
    const auto reject = [problem](const QString &text) {
        if (problem != nullptr) *problem = text;
        return false;
    };
    if (baseUrl.trimmed().isEmpty()) {
        return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址不能为空。"));
    }
    QUrl url(baseUrl.trimmed(), QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty()) {
        return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址格式无效。"));
    }
    if (!url.userInfo().isEmpty()) {
        return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址不能包含用户名或密码。"));
    }
    if (url.hasFragment()) {
        return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址不能包含 # 片段。"));
    }
    if (!url.query().isEmpty()) {
        return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址不能包含查询参数。"));
    }
    const bool loopback = isLoopbackHost(url.host());
    if (isLoopback != nullptr) *isLoopback = loopback;
    if (url.scheme() == QLatin1String("https")) {
        return true;
    }
    if (url.scheme() == QLatin1String("http")) {
        if (!loopback) {
            return reject(QCoreApplication::translate("AgentProviderAdapters", "远程服务必须使用 https://，http:// 仅允许本机回环地址。"));
        }
        return true;
    }
    return reject(QCoreApplication::translate("AgentProviderAdapters", "接口地址仅支持 https://；本机回环地址也可使用 http://。"));
}

bool validateProfile(const AgentProviderProfile &profile, QString *problem) {
    if (!profile.validateEnumFields(problem)) {
        return false;
    }
    bool loopback = false;
    if (!validateBaseUrl(profile.baseUrl, &loopback, problem)) {
        return false;
    }
    if (profile.authMode == QLatin1String("none") && !loopback) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentProviderAdapters", "无认证模式仅限本机回环服务。");
        }
        return false;
    }
    if (profile.model.trimmed().isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentProviderAdapters", "请选择模型，或手动填写模型 ID。");
        return false;
    }
    return true;
}

QString chatCompletionsUrl(const AgentProviderProfile &profile) {
    return withoutTrailingSlash(profile.baseUrl.trimmed()) + QStringLiteral("/chat/completions");
}

QString modelsUrl(const AgentProviderProfile &profile) {
    return withoutTrailingSlash(profile.baseUrl.trimmed()) + QStringLiteral("/models");
}

QByteArray authHeaderName(const AgentProviderProfile &profile) {
    if (profile.authMode == QLatin1String("api-key-header")) return QByteArrayLiteral("api-key");
    if (profile.authMode == QLatin1String("none")) return {};
    return QByteArrayLiteral("Authorization");
}

QByteArray authHeaderValue(const AgentProviderProfile &profile, const QString &apiKey) {
    // 没有密钥就不带认证头：发一个空的「Bearer 」会被不少网关当成坏密钥直接回 401。
    if (profile.authMode == QLatin1String("none") || apiKey.isEmpty()) return {};
    if (profile.authMode == QLatin1String("api-key-header")) return apiKey.toUtf8();
    return QByteArrayLiteral("Bearer ") + apiKey.toUtf8();
}

QJsonArray buildMessages(const AgentProviderProfile &profile, const QList<Agent::Message> &messages,
                         const QString &systemPrompt) {
    QJsonArray result;
    if (!systemPrompt.trimmed().isEmpty()) {
        result.append(QJsonObject{{QStringLiteral("role"), profile.systemRole},
                                  {QStringLiteral("content"), systemPrompt}});
    }
    for (const Agent::Message &message : messages) {
        switch (message.role) {
        case Agent::Role::System:
            break;  // 本地 system 说明不发给模型
        case Agent::Role::User: {
            QString content = message.content;
            if (!message.modelContext.isEmpty()) {
                content += QStringLiteral("\n\n") + message.modelContext;
            }
            result.append(QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                      {QStringLiteral("content"), content}});
            break;
        }
        case Agent::Role::Assistant: {
            QJsonObject object{{QStringLiteral("role"), QStringLiteral("assistant")},
                               {QStringLiteral("content"), message.content}};
            if (profile.reasoningEcho == QLatin1String("send-back") &&
                !message.reasoning.isEmpty()) {
                object.insert(QStringLiteral("reasoning_content"), message.reasoning);
            }
            if (!message.toolCalls.isEmpty()) {
                QJsonArray calls;
                for (const Agent::ToolCall &call : message.toolCalls) {
                    calls.append(QJsonObject{
                        {QStringLiteral("id"), call.id},
                        {QStringLiteral("type"), QStringLiteral("function")},
                        {QStringLiteral("function"),
                         QJsonObject{{QStringLiteral("name"), call.name},
                                     {QStringLiteral("arguments"),
                                      QString::fromUtf8(
                                          QJsonDocument(call.arguments).toJson(QJsonDocument::Compact))}}}});
                }
                object.insert(QStringLiteral("tool_calls"), calls);
                if (message.content.isEmpty()) object.remove(QStringLiteral("content"));
            }
            result.append(object);
            break;
        }
        case Agent::Role::Tool:
            result.append(QJsonObject{{QStringLiteral("role"), QStringLiteral("tool")},
                                      {QStringLiteral("tool_call_id"), message.toolCallId},
                                      {QStringLiteral("name"), message.toolName},
                                      {QStringLiteral("content"), message.content}});
            break;
        }
    }
    return result;
}

QJsonObject buildRequest(const AgentProviderProfile &profile, const QList<Agent::Message> &messages,
                         const QString &systemPrompt, const QJsonArray &tools) {
    QJsonObject payload{
        {QStringLiteral("model"), profile.model},
        {QStringLiteral("messages"), buildMessages(profile, messages, systemPrompt)},
        {QStringLiteral("stream"), profile.stream},
        {profile.maxTokensField, profile.maxOutput},
    };
    // 端点拒绝过这个选项就不再发：否则每次启动都要先撞一次 400 才能继续。
    if (profile.stream && !profile.streamUsageUnsupported) {
        payload.insert(QStringLiteral("stream_options"),
                       QJsonObject{{QStringLiteral("include_usage"), true}});
    }
    if (profile.sendTemperature) {
        payload.insert(QStringLiteral("temperature"), profile.temperature);
    }
    // 思考强度：空串 = 不发（模型不支持时界面那边就不给这个选项）。
    if (!profile.reasoningEffort.isEmpty() && profile.reasoningEffort != QLatin1String("off")) {
        payload.insert(QStringLiteral("reasoning_effort"), profile.reasoningEffort);
    }
    if (!tools.isEmpty()) {
        payload.insert(QStringLiteral("tools"), tools);
        if (profile.sendToolChoice) {
            payload.insert(QStringLiteral("tool_choice"), QStringLiteral("auto"));
        }
    }
    return payload;
}

PrefixSnapshot snapshotPrefix(const QJsonObject &payload, qsizetype commonPromptLength,
                              bool hasSystemPrompt) {
    const auto hash = [](const QJsonArray &array) {
        return QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(array).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    };
    const QJsonArray messages = payload.value(QStringLiteral("messages")).toArray();
    QJsonArray system;
    QJsonArray skill;
    qsizetype start = 0;
    if (hasSystemPrompt && !messages.isEmpty()) {
        QJsonObject first = messages.first().toObject();
        const QString role = first.value(QStringLiteral("role")).toString();
        if (role == QLatin1String("system") || role == QLatin1String("developer")) {
            const QString content = first.value(QStringLiteral("content")).toString();
            const qsizetype split = commonPromptLength > 0 ? qMin(commonPromptLength, content.size()) : content.size();
            first.insert(QStringLiteral("content"), content.left(split));
            system.append(first);
            if (split < content.size()) skill.append(content.mid(split));
            start = 1;
        }
    }
    qsizetype dynamicStart = messages.size();
    for (qsizetype i = start; i < messages.size(); ++i) {
        if (messages.at(i).toObject().value(QStringLiteral("role")) == QLatin1String("user")) {
            dynamicStart = i;
        }
    }
    QJsonArray history;
    QJsonArray dynamic;
    PrefixSnapshot result;
    result.historyCount = dynamicStart - start;
    for (qsizetype i = start; i < messages.size(); ++i) {
        const auto message = messages.at(i);
        (i < dynamicStart ? history : dynamic).append(message);
        result.messageHashes.append(hash(QJsonArray{message}));
    }
    result.hashes = {
        {QStringLiteral("system"), hash(system)},
        {QStringLiteral("skill"), hash(skill)},
        {QStringLiteral("tools"), hash(payload.value(QStringLiteral("tools")).toArray())},
        {QStringLiteral("history"), hash(history)},
        {QStringLiteral("dynamic"), hash(dynamic)},
    };
    return result;
}

QJsonObject comparePrefix(const PrefixSnapshot &before, const PrefixSnapshot &after) {
    QString block;
    qsizetype index = -1;
    if (!before.hashes.isEmpty()) {
        for (const auto key : {QLatin1String("system"), QLatin1String("skill"), QLatin1String("tools")}) {
            if (before.hashes.value(key) == after.hashes.value(key)) continue;
            block = key;
            break;
        }
        if (block.isEmpty()) {
            for (qsizetype i = 0; i < before.messageHashes.size(); ++i) {
                if (i < after.messageHashes.size() && before.messageHashes.at(i) == after.messageHashes.at(i)) continue;
                const bool history = i < before.historyCount || i < after.historyCount;
                block = history ? QStringLiteral("history") : QStringLiteral("dynamic");
                index = history ? i : i - after.historyCount;
                break;
            }
        }
    }
    return QJsonObject{{QStringLiteral("hashes"), after.hashes},
                       {QStringLiteral("firstChangedBlock"), block},
                       {QStringLiteral("firstChangedIndex"), qint64(index)}};
}

}  // namespace AgentProviderAdapters
