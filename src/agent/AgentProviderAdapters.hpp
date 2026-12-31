/**
 * @file AgentProviderAdapters.hpp
 * @brief OpenAI-compatible 基础兼容子集的**枚举化适配**：URL 校验、认证头、请求字段。
 *
 * 这里不联网、不读配置；给 profile + 消息，产出请求 JSON。所有适配项只允许枚举值，
 * 不接受任意 header/URL 模板/脚本（docs/features/AGENT.md §5.1、D6）。
 */

#pragma once

#include "AgentSettings.hpp"
#include "AgentTypes.hpp"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentProviderAdapters {

/// https，或本机与局域网地址上的 http；拒绝 userinfo、片段、查询串。
/// 本机或局域网 / 云端由主机名或 IP 段推断，不再由用户另设开关。
bool validateBaseUrl(const QString &baseUrl, bool *isLocalOrLan = nullptr, QString *problem = nullptr);
bool validateProfile(const AgentProviderProfile &profile, QString *problem = nullptr);

/// 密钥跟随配置和接口根地址。主机名忽略大小写，路径区分大小写。
QString modelSecretId(const AgentProviderProfile &profile);
bool sameEndpoint(const QString &left, const QString &right);

QString chatCompletionsUrl(const AgentProviderProfile &profile);
QString modelsUrl(const AgentProviderProfile &profile);

QByteArray authHeaderName(const AgentProviderProfile &profile);
QByteArray authHeaderValue(const AgentProviderProfile &profile, const QString &apiKey);

/// 把内部消息翻成 OpenAI chat/completions 的 `messages`。
QJsonArray buildMessages(const AgentProviderProfile &profile, const QList<Agent::Message> &messages,
                         const QString &systemPrompt);

/// 完整的请求体。流式请求默认通过 stream_options.include_usage 请求用量。
QJsonObject buildRequest(const AgentProviderProfile &profile, const QList<Agent::Message> &messages,
                         const QString &systemPrompt, const QJsonArray &tools = {});

struct PrefixSnapshot {
    QJsonObject hashes;
    QStringList messageHashes;
    qsizetype historyCount = 0;
};

/// 从实际发送的 JSON 摘取区块哈希，保留消息与工具的顺序。
PrefixSnapshot snapshotPrefix(const QJsonObject &payload, qsizetype commonPromptLength,
                              bool hasSystemPrompt);
/// 识别旧前缀中的首处差异，尾部追加不报差异。
QJsonObject comparePrefix(const PrefixSnapshot &before, const PrefixSnapshot &after);

}  // namespace AgentProviderAdapters
