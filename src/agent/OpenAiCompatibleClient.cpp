/**
 * @file OpenAiCompatibleClient.cpp
 * @brief `/chat/completions` 的流式/非流式解析与错误分类（见 .hpp 的边界）。
 */

#include "OpenAiCompatibleClient.hpp"

#include "AgentProviderAdapters.hpp"
#include "AgentRedaction.hpp"
#include "AgentSessionLog.hpp"
#include "AgentSseParser.hpp"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QUuid>
#include <QUrl>

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

namespace {

/// `/models` 里声明的上限照收，但只收像样的整数：这两个数直接决定本机算出来的输入预算。
/// 声明范围与设置页控件对齐（上下文 1024..10M、输出 1..1M），超出的字段按未声明处理。
constexpr int kListedContextMin = 1024;
constexpr int kListedContextMax = 10000000;
constexpr int kListedOutputMax = 1000000;

int listedLimit(const QJsonValue &value, int minimum, int maximum) {
    const qint64 raw = value.toInteger();
    return raw >= minimum && raw <= maximum ? int(raw) : 0;
}

int clampTimeout(int seconds) { return qBound(5, seconds, 600); }

qint64 tokenCount(const QJsonValue &value) { return qMax<qint64>(-1, value.toInteger(-1)); }

qint64 addTokenCounts(qint64 left, qint64 right) {
    if (left < 0 || right < 0 || left > std::numeric_limits<qint64>::max() - right) return -1;
    return left + right;
}

void collectReportedUsage(QJsonObject &reported, const QJsonObject &response) {
    const QJsonObject usage = response.value(QStringLiteral("usage")).toObject();
    // 流式用量可能分几条发送，缺字段或 null 不覆盖已经收到的计数。
    static const QStringList keys{
        QStringLiteral("prompt_tokens"), QStringLiteral("completion_tokens"),
        QStringLiteral("prompt_cache_hit_tokens"), QStringLiteral("prompt_cache_miss_tokens"),
        QStringLiteral("input_tokens"), QStringLiteral("output_tokens"),
        QStringLiteral("cache_read_input_tokens"), QStringLiteral("cache_creation_input_tokens"),
    };
    for (const QString &key : keys) {
        const QJsonValue value = usage.value(key);
        if (tokenCount(value) >= 0) reported.insert(key, value);
    }
    const QString cached = QStringLiteral("cached_tokens");
    const QJsonValue gateway = usage.value(cached);
    const QJsonValue topLevel = response.value(cached);
    if (tokenCount(gateway) >= 0) reported.insert(cached, gateway);
    else if (tokenCount(topLevel) >= 0) reported.insert(cached, topLevel);

    const QString details = QStringLiteral("prompt_tokens_details");
    const QJsonValue nested = usage.value(details).toObject().value(cached);
    if (tokenCount(nested) >= 0) reported.insert(details, QJsonObject{{cached, nested}});
}

Agent::Usage usageFromResponse(const QJsonObject &object) {
    const auto count = [&object](const QString &key) { return tokenCount(object.value(key)); };
    Agent::Usage usage;
    usage.promptTokens = count(QStringLiteral("prompt_tokens"));
    usage.completionTokens = count(QStringLiteral("completion_tokens"));
    if (usage.completionTokens < 0) usage.completionTokens = count(QStringLiteral("output_tokens"));
    const qint64 cacheRead = count(QStringLiteral("cache_read_input_tokens"));
    const qint64 cacheCreation = count(QStringLiteral("cache_creation_input_tokens"));
    const qint64 deepSeekHit = count(QStringLiteral("prompt_cache_hit_tokens"));
    const qint64 deepSeekMiss = count(QStringLiteral("prompt_cache_miss_tokens"));
    usage.cachedPromptTokens = tokenCount(object.value(QStringLiteral("prompt_tokens_details"))
                                              .toObject().value(QStringLiteral("cached_tokens")));
    if (usage.cachedPromptTokens < 0) usage.cachedPromptTokens = deepSeekHit;
    if (usage.cachedPromptTokens < 0) usage.cachedPromptTokens = count(QStringLiteral("cached_tokens"));
    if (usage.cachedPromptTokens < 0) usage.cachedPromptTokens = cacheRead;
    usage.cacheMissTokens = deepSeekMiss;

    if (usage.promptTokens < 0) usage.promptTokens = addTokenCounts(deepSeekHit, deepSeekMiss);
    if (usage.promptTokens < 0) {
        // Anthropic 的 input_tokens 排除缓存读取和写入。写入和普通输入均未命中。
        const qint64 input = count(QStringLiteral("input_tokens"));
        if (cacheRead >= 0 || cacheCreation >= 0) {
            const qint64 uncached = addTokenCounts(input, cacheCreation);
            usage.promptTokens = addTokenCounts(uncached, cacheRead);
            if (usage.cacheMissTokens < 0) usage.cacheMissTokens = uncached;
        } else {
            usage.promptTokens = input;
        }
    }
    if (usage.cacheMissTokens < 0 && usage.cachedPromptTokens >= 0 &&
        usage.promptTokens >= usage.cachedPromptTokens) {
        usage.cacheMissTokens = usage.promptTokens - usage.cachedPromptTokens;
    }
    return usage;
}

QString hashArray(const QJsonArray &values) {
    const QByteArray json = QJsonDocument(values).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(json, QCryptographicHash::Sha256).toHex());
}

Agent::RequestUsage describePayload(const QJsonObject &payload, const QString &requestId,
                                    const QString &apiKey, const QString &purpose) {
    const QJsonArray messages = payload.value(QStringLiteral("messages")).toArray();
    QJsonArray systemMessages;
    for (const QJsonValue &value : messages) {
        const QString role = value.toObject().value(QStringLiteral("role")).toString();
        if (role == QLatin1String("system") || role == QLatin1String("developer")) {
            systemMessages.append(value);
        }
    }

    QJsonArray toolNames;
    QList<QPair<QString, QJsonValue>> tools;
    for (const QJsonValue &value : payload.value(QStringLiteral("tools")).toArray()) {
        const QString name = value.toObject().value(QStringLiteral("function")).toObject()
                                 .value(QStringLiteral("name")).toString();
        toolNames.append(name);
        tools.emplaceBack(name, value);
    }
    std::sort(tools.begin(), tools.end(), [](const auto &left, const auto &right) {
        if (left.first != right.first) return left.first < right.first;
        // 同名工具也要有稳定顺序。
        return QJsonDocument(left.second.toObject()).toJson(QJsonDocument::Compact) <
               QJsonDocument(right.second.toObject()).toJson(QJsonDocument::Compact);
    });
    QJsonArray schemas;
    for (const auto &tool : tools) schemas.append(tool.second);

    QString model = payload.value(QStringLiteral("model")).toString();
    if (!apiKey.isEmpty() && model.contains(apiKey)) {
        QString marker = AgentRedaction::replacement();
        if (marker.contains(apiKey)) marker = QStringLiteral("***");
        model.replace(apiKey, marker);
        if (model.contains(apiKey)) model.clear();
    }
    Agent::RequestUsage record;
    record.requestId = requestId;
    record.model = model;
    record.purpose = purpose;
    record.systemPromptHash = hashArray(systemMessages);
    record.toolsSchemaHash = hashArray(schemas);
    record.toolsOrderHash = hashArray(toolNames);
    record.messageCount = messages.size();
    record.durationMs = -1;
    return record;
}

enum class StreamUsageRejection { None, Endpoint, Model };

StreamUsageRejection streamUsageRejection(const QByteArray &body) {
    const QJsonDocument document = QJsonDocument::fromJson(body);
    const QJsonObject root = document.object();
    const QJsonValue errorValue = root.value(QStringLiteral("error"));
    const QJsonObject error = errorValue.isObject() ? errorValue.toObject() : root;
    QString message = error.value(QStringLiteral("message")).toString(errorValue.toString());
    const QByteArray plain = document.isNull() && body.size() <= 8192 ? body.trimmed() : QByteArray();
    if (!plain.isEmpty() && !plain.contains('\n') && !plain.startsWith("data:") &&
        !plain.startsWith("event:") && !plain.startsWith(':') &&
        !plain.startsWith('{') && !plain.startsWith('[')) {
        message = QString::fromUtf8(plain);
    }

    static const QRegularExpression parameter(QStringLiteral(
        R"(^\s*(?:stream_options(?:\.include_usage|\[['"]?include_usage['"]?\])?|include_usage)\s*$)"));
    static const QRegularExpression unsupportedCode(QStringLiteral(
        R"((?:^|_)(?:unsupported|unknown|unrecognized|unexpected|not_supported)(?:_|$)|^extra_forbidden$)"));
    const QString param = error.value(QStringLiteral("param")).toString(
        error.value(QStringLiteral("parameter")).toString());
    const QString code = error.value(QStringLiteral("code")).toString();
    const QString type = error.value(QStringLiteral("type")).toString();
    bool rejected = parameter.match(param).hasMatch() &&
                    (unsupportedCode.match(code).hasMatch() || unsupportedCode.match(type).hasMatch());

    static const QString option = QStringLiteral(
        R"((?:stream_options(?:\.include_usage|\[['"]?include_usage['"]?\])?|include_usage)(?![.\w\[]))");
    static const QRegularExpression rejectionBeforeOption(
        QStringLiteral(R"regex(\b(?:(?:unknown|unrecognized|unexpected|unsupported|invalid)\s+)regex"
                       R"regex((?:(?:request\s+)?(?:argument|parameter|field|option|name)\s*(?:supplied)?\s*)?:?\s*|)regex"
                       R"regex((?:does not support|do not support|doesn't support|cannot use)\s+(?:the\s+)?)[`'"]?)regex") + option,
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression rejectionAfterOption(
        QStringLiteral(R"(\b)") + option +
            QStringLiteral(R"regex([`'"]?\s+(?:(?:is|are|was)\s+)?(?:unsupported|)regex"
                           R"regex(not (?:supported|allowed|permitted|recognized|accepted)|unknown|unrecognized|unexpected)\b)regex"),
        QRegularExpression::CaseInsensitiveOption);
    rejected = rejected || ((param.isEmpty() || parameter.match(param).hasMatch()) &&
                            (rejectionBeforeOption.match(message).hasMatch() ||
                             rejectionAfterOption.match(message).hasMatch()));
    const QJsonArray details = root.value(QStringLiteral("detail")).toArray();
    if (!details.isEmpty()) {
        rejected = std::all_of(details.begin(), details.end(), [&](const QJsonValue &value) {
            const QJsonObject detail = value.toObject();
            const QJsonArray location = detail.value(QStringLiteral("loc")).toArray();
            return !location.isEmpty() && parameter.match(location.last().toString()).hasMatch() &&
                   unsupportedCode.match(detail.value(QStringLiteral("type")).toString()).hasMatch();
        });
    }
    if (!rejected) return StreamUsageRejection::None;

    static const QRegularExpression model(QStringLiteral(R"(\bmodels?\b)"),
                                          QRegularExpression::CaseInsensitiveOption);
    return model.match(message).hasMatch() || code == QLatin1String("unsupported_model")
               ? StreamUsageRejection::Model
               : StreamUsageRejection::Endpoint;
}

QString bodySummary(const QByteArray &body) {
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(body.left(8192), &error);
    if (error.error == QJsonParseError::NoError && document.isObject()) {
        const QJsonObject object = document.object();
        const QJsonValue errorValue = object.value(QStringLiteral("error"));
        if (errorValue.isObject()) {
            const QJsonObject errorObject = errorValue.toObject();
            QString text = errorObject.value(QStringLiteral("message")).toString();
            if (text.isEmpty()) text = errorObject.value(QStringLiteral("code")).toString();
            if (!text.isEmpty()) return AgentRedaction::redact(text.left(300)).text;
        }
        const QString message = object.value(QStringLiteral("message")).toString();
        if (!message.isEmpty()) return AgentRedaction::redact(message.left(300)).text;
    }
    return AgentRedaction::redact(QString::fromUtf8(body.left(300))).text;
}

}  // namespace

OpenAiCompatibleClient::OpenAiCompatibleClient(QObject *parent)
    : AgentModelClient(parent), m_manager(new QNetworkAccessManager(this)), m_ownsManager(true) {}

OpenAiCompatibleClient::~OpenAiCompatibleClient() {
    m_shuttingDown = true;
    const auto keys = m_active.keys();
    for (const QString &key : keys) cleanup(key);
}

int OpenAiCompatibleClient::maxResponseBytes() { return 16 * 1024 * 1024; }
int OpenAiCompatibleClient::maxSseLineBytes() { return AgentSseParser::maxLineBytes(); }

void OpenAiCompatibleClient::setNetworkAccessManagerForTest(QNetworkAccessManager *manager) {
    if (manager == nullptr || manager == m_manager) return;
    if (m_ownsManager && m_manager != nullptr) m_manager->deleteLater();
    m_manager = manager;
    m_ownsManager = false;
}

void OpenAiCompatibleClient::start(const Agent::ModelRequest &request) {
    begin(request, false);
}

void OpenAiCompatibleClient::testConnection(const Agent::ModelRequest &request) {
    begin(request, true);
}

void OpenAiCompatibleClient::listModels(const Agent::ModelRequest &request) {
    beginModelList(request);
}

void OpenAiCompatibleClient::begin(const Agent::ModelRequest &request, bool connectionTest) {
    if (m_shuttingDown || m_active.contains(request.requestId) ||
        m_finishing.contains(request.requestId)) return;
    if (m_manager == nullptr) {
        m_manager = new QNetworkAccessManager(this);
        m_ownsManager = true;
    }
    const AgentProviderProfile wireProfile = [&request] {
        AgentProviderProfile profile;
        profile.baseUrl = request.baseUrl;
        profile.model = request.model;
        profile.authMode = request.authMode;
        profile.stream = request.stream;
        profile.contextWindow = request.contextWindow;
        profile.maxOutput = request.maxOutput;
        profile.temperature = request.temperature;
        profile.maxTokensField = request.maxTokensField;
        profile.systemRole = request.systemRole;
        profile.reasoningEcho = request.reasoningEcho;
        profile.sendTemperature = request.sendTemperature;
        profile.sendToolChoice = request.sendToolChoice;
        profile.streamUsageUnsupported = request.streamUsageUnsupported;
        return profile;
    }();
    QString problem;
    bool localOrLan = false;
    if (!AgentProviderAdapters::validateBaseUrl(request.baseUrl, &localOrLan, &problem) ||
        (!connectionTest &&
         !AgentProviderAdapters::validateProfile(wireProfile, &problem))) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::NoConfiguration;
        error.message = problem;
        emit failed(request.requestId, error);
        return;
    }
    if (request.apiKey.isEmpty() && request.authMode != QLatin1String("none")) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::NoConfiguration;
        error.message = tr("无可用 API Key，需先在设置中配置。");
        emit failed(request.requestId, error);
        return;
    }

    const QString urlText = connectionTest ? AgentProviderAdapters::modelsUrl(wireProfile)
                                            : AgentProviderAdapters::chatCompletionsUrl(wireProfile);
    QNetworkRequest networkRequest{QUrl(urlText)};
    networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                               QNetworkRequest::ManualRedirectPolicy);
    networkRequest.setTransferTimeout(clampTimeout(request.timeoutSec) * 1000);
    networkRequest.setRawHeader("Accept", connectionTest ? "application/json"
                                                          : (request.stream
                                                                 ? "text/event-stream"
                                                                 : "application/json"));
    const QByteArray authName = AgentProviderAdapters::authHeaderName(wireProfile);
    const QByteArray authValue = AgentProviderAdapters::authHeaderValue(wireProfile, request.apiKey);
    if (!authName.isEmpty() && !authValue.isEmpty()) {
        networkRequest.setRawHeader(authName, authValue);
    }
    // 自带 User-Agent：有的服务方前置 Cloudflare 按 UA 拦空值/Qt 默认值，不能指望默认行为。
    // 与 `QtAgentWebTransport` 的网页抓取用同一个标识。
    networkRequest.setRawHeader("User-Agent", "WTFML-Agent/1");

    const auto state = std::make_shared<ActiveRequest>();
    state->isConnectionTest = connectionTest;
    if (!connectionTest) {
        state->sessionId = request.sessionId;
        state->profileId = request.profileId;
        if (request.stream) state->parser = std::make_unique<AgentSseParser>();
        networkRequest.setHeader(QNetworkRequest::ContentTypeHeader,
                                 QStringLiteral("application/json"));
        state->payload = AgentProviderAdapters::buildRequest(
            wireProfile, request.messages, request.systemPrompt, request.tools);
        const auto rejections = m_streamUsageRejections.constFind({request.profileId,
                                                                  networkRequest.url()});
        if (rejections != m_streamUsageRejections.cend() &&
            (rejections->contains(QString()) || rejections->contains(request.model))) {
            state->payload.remove(QStringLiteral("stream_options"));
        }
        state->record = describePayload(state->payload, request.requestId, request.apiKey,
                                        request.purpose);
        if (!request.sessionId.isEmpty() &&
            request.purpose != QLatin1String("compaction") &&
            qEnvironmentVariableIntValue("WTFML_AGENT_PREFIX_DIAGNOSTICS") == 1) {
            const QString authFingerprint = QString::fromLatin1(QCryptographicHash::hash(
                request.apiKey.toUtf8(), QCryptographicHash::Sha256).toHex());
            const QStringList key{request.sessionId, request.profileId, request.baseUrl,
                                  request.model, request.authMode, authFingerprint};
            if (m_prefixKey != key) m_lastPrefix = {};
            m_prefixKey = key;
            auto snapshot = AgentProviderAdapters::snapshotPrefix(
                state->payload, request.commonPromptLength, !request.systemPrompt.trimmed().isEmpty());
            const auto diff = AgentProviderAdapters::comparePrefix(m_lastPrefix, snapshot);
            m_lastPrefix = std::move(snapshot);
            AgentSessionLog::append(request.sessionId, QStringLiteral("prefix-diff"),
                QString::fromUtf8(QJsonDocument(diff).toJson(QJsonDocument::Compact)));
        }
    }
    state->networkRequest = networkRequest;
    m_active.insert(request.requestId, state);
    sendAttempt(request.requestId, *state);
}

void OpenAiCompatibleClient::sendAttempt(const QString &requestId, ActiveRequest &request) {
    const QByteArray body = request.isConnectionTest ? QByteArray()
                           : QJsonDocument(request.payload).toJson(QJsonDocument::Compact);
    request.timer.start();
    QNetworkReply *reply = request.isConnectionTest ? m_manager->get(request.networkRequest)
                                                   : m_manager->post(request.networkRequest, body);
    request.reply = reply;
    const QPointer<QNetworkReply> watchedReply(reply);
    connect(reply, &QNetworkReply::readyRead, this, [this, requestId, watchedReply] {
        if (watchedReply) feedReply(requestId, watchedReply);
    });
    connect(reply, &QNetworkReply::finished, this, [this, requestId, watchedReply] {
        if (watchedReply) finishReply(requestId, watchedReply);
    });
    if (reply->isFinished()) finishReply(requestId, reply);
}

void OpenAiCompatibleClient::beginModelList(const Agent::ModelRequest &request) {
    if (m_shuttingDown) return;
    if (m_manager == nullptr) {
        m_manager = new QNetworkAccessManager(this);
        m_ownsManager = true;
    }
    const AgentProviderProfile validationProfile = [&request] {
        AgentProviderProfile profile;
        profile.baseUrl = request.baseUrl;
        profile.model = request.model;
        profile.authMode = request.authMode;
        return profile;
    }();
    QString problem;
    bool localOrLan = false;
    if (!AgentProviderAdapters::validateBaseUrl(request.baseUrl, &localOrLan, &problem)) {
        emit modelsListed(request.requestId, false, {}, problem);
        return;
    }
    // 没有密钥也照发（只是不带认证头）：不少本机网关的 /models 不校验密钥；
    // 需要密钥的服务会回 401，下面按状态码写清原因。
    QNetworkRequest networkRequest{QUrl(AgentProviderAdapters::modelsUrl(validationProfile))};
    networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                               QNetworkRequest::ManualRedirectPolicy);
    networkRequest.setTransferTimeout(clampTimeout(request.timeoutSec) * 1000);
    networkRequest.setRawHeader("Accept", "application/json");
    // 拉模型列表/连接测试同样带 UA：这两条也常被 Cloudflare 按 UA 拦掉。
    networkRequest.setRawHeader("User-Agent", "WTFML-Agent/1");
    const QByteArray authName = AgentProviderAdapters::authHeaderName(validationProfile);
    const QByteArray authValue =
        AgentProviderAdapters::authHeaderValue(validationProfile, request.apiKey);
    if (!authName.isEmpty() && !authValue.isEmpty()) {
        networkRequest.setRawHeader(authName, authValue);
    }
    QNetworkReply *reply = m_manager->get(networkRequest);
    // 列模型是一次性的：不走 m_active 那套流式状态机，拿到就解析、解析完就完事。
    connect(reply, &QNetworkReply::finished, this, [this, reply, id = request.requestId] {
        const QByteArray body = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();
        if (status < 200 || status >= 300) {
            QString summary;
            if (status == 0) summary = classifyNetworkError(reply).message;
            else if (status == 401) summary = tr("接口返回 401：密钥无效或未填写。");
            else if (status == 403) summary = tr("接口返回 403：密钥无权访问。");
            else if (status == 404) summary = tr("接口返回 404：该服务不提供模型列表。");
            else if (status >= 300 && status < 400)
                summary = tr("接口返回 %1：地址被重定向，请填写最终地址。").arg(status);
            else summary = tr("接口返回 %1。").arg(status);
            emit modelsListed(id, false, {}, summary);
            return;
        }
        const QJsonDocument document = QJsonDocument::fromJson(body);
        QList<Agent::ModelInfo> models;
        for (const QJsonValue &value : document.object().value(QStringLiteral("data")).toArray()) {
            const QJsonObject object = value.toObject();
            const QString modelId = object.value(QStringLiteral("id")).toString();
            if (modelId.isEmpty()) continue;
            const bool known = std::any_of(models.cbegin(), models.cend(),
                                           [&modelId](const Agent::ModelInfo &entry) {
                                               return entry.id == modelId;
                                           });
            if (known) continue;
            Agent::ModelInfo info;
            info.id = modelId;
            // DeepSeek 的 `/models` 带 `context_window` 与 `max_output_tokens`；输出上限达到或超过
            // 上下文就当没给（保存校验要求最大输出严格小于上下文窗口）。
            info.contextWindow = listedLimit(object.value(QStringLiteral("context_window")),
                                             kListedContextMin, kListedContextMax);
            const int output = listedLimit(object.value(QStringLiteral("max_output_tokens")), 1,
                                           kListedOutputMax);
            info.maxOutput = info.contextWindow > 0 && output >= info.contextWindow ? 0 : output;
            models.append(info);
        }
        std::sort(models.begin(), models.end(), [](const Agent::ModelInfo &left, const Agent::ModelInfo &right) {
            return left.id.compare(right.id, Qt::CaseInsensitive) < 0;
        });
        if (models.isEmpty()) {
            emit modelsListed(id, false, {}, tr("接口未返回任何模型。"));
            return;
        }
        emit modelsListed(id, true, models, tr("已获取 %1 个模型。").arg(models.size()));
    });
}

void OpenAiCompatibleClient::feedReply(const QString &requestId, QNetworkReply *reply) {
    const auto request = m_active.value(requestId);
    if (!request || request->reply != reply) return;
    QByteArray chunk = reply->bytesAvailable() > 0 ? reply->readAll() : QByteArray();
    request->totalBytes += chunk.size();
    if (request->totalBytes > maxResponseBytes()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型响应超过 16 MB 上限，已中止。");
        failRequest(requestId, error);
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (request->parser == nullptr || status < 200 || status >= 300) {
        request->buffer.append(chunk);
        return;
    }
    if (!request->buffer.isEmpty()) {
        request->buffer.append(chunk);
        chunk = std::exchange(request->buffer, {});
    }
    if (chunk.isEmpty()) return;
    const QList<AgentSseParser::Event> events = request->parser->feed(chunk);
    for (const AgentSseParser::Event &event : events) {
        if (event.kind == AgentSseParser::Event::Kind::Data) {
            processStreamJson(requestId, request.get(), event.data);
            if (request->reply != reply) return;
        } else if (event.kind == AgentSseParser::Event::Kind::Done) {
            request->streamDone = true;
            return;
        } else if (event.kind == AgentSseParser::Event::Kind::Error) {
            Agent::Error error;
            error.kind = Agent::ErrorKind::Protocol;
            error.message = event.error;
            failRequest(requestId, error);
            return;
        }
    }
}

void OpenAiCompatibleClient::collectResponseModel(ActiveRequest *active,
                                                  const QJsonObject &response) const {
    if (active == nullptr) return;
    const QString model = response.value(QStringLiteral("model")).toString().trimmed();
    // 只在有值且没变过时写：流式响应会在每条 data 里重复同一个 model，
    // 不同厂商偶尔在末尾的用量块里省略它，空值不能把已经拿到的那个抹掉。
    if (!model.isEmpty()) active->record.responseModel = model.left(256);
}

void OpenAiCompatibleClient::processStreamJson(const QString &requestId, ActiveRequest *request,
                                               const QByteArray &data) {
    if (data.trimmed().isEmpty()) return;
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型返回了无法解析的流式数据。");
        failRequest(requestId, error);
        return;
    }
    const QJsonObject object = document.object();
    collectReportedUsage(request->reportedUsage, object);
    collectResponseModel(request, object);
    if (object.contains(QStringLiteral("error"))) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = bodySummary(data);
        failRequest(requestId, error);
        return;
    }
    const QJsonArray choices = object.value(QStringLiteral("choices")).toArray();
    if (choices.isEmpty()) return;
    const QJsonObject choice = choices.at(0).toObject();
    const QString finish = choice.value(QStringLiteral("finish_reason")).toString();
    if (!finish.isEmpty()) request->finishReason = finish;
    const QJsonObject delta = choice.value(QStringLiteral("delta")).toObject();
    const QNetworkReply *reply = request->reply;
    const QString text = delta.value(QStringLiteral("content")).toString();
    if (!text.isEmpty()) {
        // 取证：第一段正文到手的时间，以及一共收到几段。HUD 的「怎么不是逐字」就靠这两个值判断
        // 是链路没流式，还是网关攒包（`textDeltas == 1`）。
        if (request->record.firstTextMs < 0) request->record.firstTextMs = request->timer.elapsed();
        ++request->record.textDeltas;
        request->text += text;
        emit textDelta(requestId, text);
        if (request->reply != reply) return;
    }
    QString reasoning = delta.value(QStringLiteral("reasoning_content")).toString();
    if (reasoning.isEmpty()) reasoning = delta.value(QStringLiteral("reasoning")).toString();
    if (!reasoning.isEmpty()) {
        request->reasoning += reasoning;
        emit reasoningDelta(requestId, reasoning);
        if (request->reply != reply) return;
    }
    for (const QJsonValue &value : delta.value(QStringLiteral("tool_calls")).toArray()) {
        const QJsonObject call = value.toObject();
        const int index = call.value(QStringLiteral("index")).toInt(request->toolCalls.size());
        Agent::ToolCall accumulated = request->toolCalls.value(index);
        const QString id = call.value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) accumulated.id = id;
        const QJsonObject function = call.value(QStringLiteral("function")).toObject();
        const QString name = function.value(QStringLiteral("name")).toString();
        if (!name.isEmpty()) accumulated.name += name;  // 分片可能把函数名拆开
        const QString arguments = function.value(QStringLiteral("arguments")).toString();
        if (!arguments.isEmpty()) {
            static const QString key = QStringLiteral("__raw");
            const QString raw = accumulated.arguments.value(key).toString() + arguments;
            accumulated.arguments.insert(key, raw);
        }
        request->toolCalls.insert(index, accumulated);
    }
}

void OpenAiCompatibleClient::processNonStreamBody(const QString &requestId, ActiveRequest *request,
                                                  const QByteArray &body) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型返回了无法解析的 JSON。");
        failRequest(requestId, error);
        return;
    }
    const QJsonObject object = document.object();
    collectReportedUsage(request->reportedUsage, object);
    collectResponseModel(request, object);
    if (object.contains(QStringLiteral("error"))) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = bodySummary(body);
        failRequest(requestId, error);
        return;
    }
    const QJsonArray choices = object.value(QStringLiteral("choices")).toArray();
    if (choices.isEmpty()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型响应缺少 choices。");
        failRequest(requestId, error);
        return;
    }
    const QJsonObject choice = choices.at(0).toObject();
    const QJsonObject message = choice.value(QStringLiteral("message")).toObject();
    request->text = message.value(QStringLiteral("content")).toString();
    request->reasoning = message.value(QStringLiteral("reasoning_content")).toString();
    if (request->reasoning.isEmpty()) {
        request->reasoning = message.value(QStringLiteral("reasoning")).toString();
    }
    int index = 0;
    for (const QJsonValue &value : message.value(QStringLiteral("tool_calls")).toArray()) {
        const QJsonObject call = value.toObject();
        Agent::ToolCall toolCall;
        toolCall.id = call.value(QStringLiteral("id")).toString();
        const QJsonObject function = call.value(QStringLiteral("function")).toObject();
        toolCall.name = function.value(QStringLiteral("name")).toString();
        toolCall.arguments.insert(QStringLiteral("__raw"),
                                  function.value(QStringLiteral("arguments")).toString());
        request->toolCalls.insert(index++, toolCall);
    }
    request->finishReason = choice.value(QStringLiteral("finish_reason")).toString();
}

Agent::ModelReply OpenAiCompatibleClient::replyFromActive(const ActiveRequest &request) const {
    Agent::ModelReply reply;
    reply.message.role = Agent::Role::Assistant;
    reply.message.content = request.text;
    reply.message.reasoning = request.reasoning;
    reply.message.status = Agent::MessageStatus::Complete;
    reply.usage = usageFromResponse(request.reportedUsage);
    reply.usage.estimated = !reply.usage.isValid();
    reply.finishReason = request.finishReason;
    reply.streamed = request.parser != nullptr;
    QList<int> indexes = request.toolCalls.keys();
    std::sort(indexes.begin(), indexes.end());
    for (const int index : indexes) {
        Agent::ToolCall call = request.toolCalls.value(index);
        const QString raw = call.arguments.value(QStringLiteral("__raw")).toString();
        call.arguments.remove(QStringLiteral("__raw"));
        if (!raw.isEmpty()) {
            const QJsonDocument document = QJsonDocument::fromJson(raw.toUtf8());
            if (document.isObject()) call.arguments = document.object();
        }
        if (!call.name.isEmpty()) reply.message.toolCalls.append(call);
    }
    return reply;
}

void OpenAiCompatibleClient::finishReply(const QString &requestId, QNetworkReply *reply) {
    const auto request = m_active.value(requestId);
    if (!request || request->reply != reply) return;
    feedReply(requestId, reply);
    if (request->reply != reply) return;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QByteArray body = request->buffer;

    if (request->isConnectionTest) {
        const qint64 elapsed = request->timer.elapsed();
        const bool ok = status >= 200 && status < 300;
        QString summary;
        if (ok) {
            summary = tr("连接成功（HTTP %1，耗时 %2 ms）。").arg(status).arg(elapsed);
        } else if (status == 404) {
            summary = tr("服务端不支持模型列表（HTTP 404）；无法通过列表验证，但配置格式有效。");
        } else if (status == 401 || status == 403) {
            summary = tr("认证失败（HTTP %1），需检查 API Key。").arg(status);
        } else if (status == 0) {
            summary = classifyNetworkError(reply).message;
        } else {
            summary = tr("连接失败（HTTP %1）。").arg(status);
        }
        if (cleanup(requestId)) emit connectionTested(requestId, ok, status, summary);
        return;
    }
    if (status >= 300) {
        collectReportedUsage(request->reportedUsage, QJsonDocument::fromJson(body).object());
        // 端点拒了 `stream_options`：**不靠解析错误体**判断。兼容端点的拒绝方式五花八门
        // （中文报错、只回一句 `Invalid request`、FastAPI 的 422），识别不到就等于
        // 每条消息都失败。所以：只要请求带了该选项、又是 400/422，就去掉重试一次；
        // 重试成功才把「不支持」记住，重试仍失败就报重试那次的错误，什么都不记。
        const bool streamUsageCulprit = request->payload.contains(QStringLiteral("stream_options")) &&
                                        !request->retriedWithoutStreamUsage &&
                                        (status == 400 || status == 422);
        if (streamUsageCulprit) {
            // 能解析时按范围记（模型级 / 端点级）；解析不出按端点级处理。
            const StreamUsageRejection parsed = streamUsageRejection(body);
            request->pendingStreamUsageModel =
                parsed == StreamUsageRejection::Model
                    ? request->payload.value(QStringLiteral("model")).toString()
                    : QString();
            request->retriedWithoutStreamUsage = true;
            const QPointer<OpenAiCompatibleClient> self(this);
            retireAttempt(*request);
            if (!self || m_active.value(requestId) != request) return;

            // 只有 400/422 的错误体走到这里，SSE 解析器尚未收到流式数据。
            request->payload.remove(QStringLiteral("stream_options"));
            request->record.requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            request->reportedUsage = {};
            request->buffer.clear();
            request->totalBytes = 0;
            sendAttempt(requestId, *request);
            return;
        }
        failRequest(requestId, classifyHttpStatus(status, body));
        return;
    }
    if (request->parser != nullptr && status >= 200 && status < 300 && !request->streamDone) {
        const QList<AgentSseParser::Event> tail = request->parser->finish();
        for (const AgentSseParser::Event &event : tail) {
            if (event.kind == AgentSseParser::Event::Kind::Data) {
                processStreamJson(requestId, request.get(), event.data);
                if (request->reply != reply) return;
            } else if (event.kind == AgentSseParser::Event::Kind::Done) {
                request->streamDone = true;
                break;
            } else if (event.kind == AgentSseParser::Event::Kind::Error) {
                Agent::Error error;
                error.kind = Agent::ErrorKind::Protocol;
                error.message = event.error;
                failRequest(requestId, error);
                return;
            }
        }
    }
    if (reply->error() != QNetworkReply::NoError && !request->streamDone) {
        collectReportedUsage(request->reportedUsage, QJsonDocument::fromJson(body).object());
        Agent::Error error = classifyNetworkError(reply);
        const Agent::Usage usage = usageFromResponse(request->reportedUsage);
        const bool reportedPositiveUsage = usage.promptTokens > 0 || usage.completionTokens > 0 ||
                                           usage.cachedPromptTokens > 0 || usage.cacheMissTokens > 0 ||
            tokenCount(request->reportedUsage.value(QStringLiteral("input_tokens"))) > 0 ||
            tokenCount(request->reportedUsage.value(QStringLiteral("cache_creation_input_tokens"))) > 0;
        if (!request->text.isEmpty() || !request->reasoning.isEmpty() || !request->toolCalls.isEmpty()) {
            error.kind = Agent::ErrorKind::Network;
            error.message = tr("流已开始后中断，已保留收到的部分内容。");
            error.retryable = false;
        }
        if (reportedPositiveUsage) error.retryable = false;
        failRequest(requestId, error);
        return;
    }
    if (request->parser == nullptr) {
        processNonStreamBody(requestId, request.get(), body);
        if (request->reply != reply) return;
    }
    if (request->text.isEmpty() && request->toolCalls.isEmpty() &&
        request->finishReason.isEmpty()) {
        Agent::Error error;
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型返回了空响应。");
        failRequest(requestId, error);
        return;
    }
    // 去掉 `stream_options` 之后这次成功了：说明确实是端点不认这个选项。
    // 记进内存表（本次运行不再撞），并通过信号让上层写进配置（重启后也不再撞）。
    if (request->retriedWithoutStreamUsage && !request->pendingStreamUsageModelLocked) {
        m_streamUsageRejections[{request->profileId, request->networkRequest.url()}].insert(
            request->pendingStreamUsageModel);
        request->pendingStreamUsageModelLocked = true;
        const QString profileId = request->profileId;
        // 先取出结果再 cleanup（cleanup 之后 request 就没了）；cleanup 返回 false 表示已被取消，不再发信号。
        const Agent::ModelReply result = replyFromActive(*request);
        if (cleanup(requestId)) {
            emit streamUsageUnsupported(profileId);
            emit finished(requestId, result);
        }
        return;
    }
    const Agent::ModelReply result = replyFromActive(*request);
    if (cleanup(requestId)) emit finished(requestId, result);
}

void OpenAiCompatibleClient::cancel(const QString &requestId) {
    Agent::Error error;
    error.kind = Agent::ErrorKind::Cancelled;
    error.message = tr("已停止生成。");
    failRequest(requestId, error);
}

void OpenAiCompatibleClient::failRequest(QString requestId, const Agent::Error &error) {
    if (cleanup(requestId)) emit failed(requestId, error);
}

void OpenAiCompatibleClient::retireAttempt(ActiveRequest &request) {
    QNetworkReply *reply = std::exchange(request.reply, nullptr);
    if (reply == nullptr) return;
    const QPointer<OpenAiCompatibleClient> self(this);
    const bool connectionTest = request.isConnectionTest;
    const QString sessionId = request.sessionId;
    Agent::RequestUsage record = request.record;
    record.durationMs = request.timer.elapsed();
    record.usage = usageFromResponse(request.reportedUsage);
    // abort() 可以同步发 finished，先断开此回复的回调。
    disconnect(reply, nullptr, this, nullptr);
    reply->deleteLater();
    if (!reply->isFinished()) reply->abort();
    if (self && !connectionTest) emit requestUsageRecorded(sessionId, record);
}

bool OpenAiCompatibleClient::cleanup(const QString &requestId) {
    const auto request = m_active.take(requestId);
    if (!request) return false;
    // 用量回调结束前保留 ID，避免同名新请求先于旧请求的终止信号启动。
    m_finishing.insert(requestId);
    const QPointer<OpenAiCompatibleClient> self(this);
    retireAttempt(*request);
    if (!self) return false;
    m_finishing.remove(requestId);
    return true;
}

Agent::Error OpenAiCompatibleClient::classifyNetworkError(QNetworkReply *reply) const {
    Agent::Error error;
    error.kind = Agent::ErrorKind::Network;
    switch (reply->error()) {
    case QNetworkReply::OperationCanceledError:
        error.kind = Agent::ErrorKind::Cancelled;
        error.message = tr("已停止生成。");
        break;
    case QNetworkReply::TimeoutError:
        error.message = tr("请求超时。");
        error.retryable = true;
        break;
    case QNetworkReply::SslHandshakeFailedError:
        error.message = tr("TLS 证书握手失败；不会忽略证书错误。");
        break;
    case QNetworkReply::HostNotFoundError:
        error.message = tr("无法解析模型服务主机（DNS 失败）。");
        error.retryable = true;
        break;
    case QNetworkReply::ConnectionRefusedError:
        error.message = tr("模型服务拒绝连接。");
        error.retryable = true;
        break;
    case QNetworkReply::RemoteHostClosedError:
        error.message = tr("模型服务提前关闭连接。");
        error.retryable = true;
        break;
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
        error.message = tr("网络暂时不可用。");
        error.retryable = true;
        break;
    default:
        error.message = tr("网络请求失败（%1）。").arg(reply->errorString());
        break;
    }
    return error;
}

Agent::Error OpenAiCompatibleClient::classifyHttpStatus(int status, const QByteArray &body) const {
    Agent::Error error;
    error.httpStatus = status;
    if (status == 401 || status == 403) {
        error.kind = Agent::ErrorKind::Unauthorized;
        error.message = tr("认证失败（HTTP %1），需检查 API Key 或权限。").arg(status);
        return error;
    }
    if (status == 429) {
        error.kind = Agent::ErrorKind::RateLimited;
        error.message = tr("请求被限流（HTTP 429）。");
        error.retryable = true;
        return error;
    }
    const QString summary = bodySummary(body);
    if (status == 402 || summary.contains(QLatin1String("quota"), Qt::CaseInsensitive) ||
        summary.contains(QStringLiteral("余额"), Qt::CaseInsensitive) ||  // i18n-ignore
        summary.contains(QStringLiteral("配额"), Qt::CaseInsensitive)) {  // i18n-ignore
        error.kind = Agent::ErrorKind::Quota;
        error.message = summary.isEmpty() ? tr("额度或配额不足。") : summary;
        return error;
    }
    if (status >= 500) {
        error.kind = Agent::ErrorKind::Network;
        error.message = tr("模型服务暂时不可用（HTTP %1）。").arg(status);
        error.retryable = true;
        return error;
    }
    if (status >= 300 && status < 400) {
        error.kind = Agent::ErrorKind::Protocol;
        error.message = tr("模型服务返回了重定向（HTTP %1）；本客户端不跟随重定向。").arg(status);
        return error;
    }
    // 上下文超长：只匹配明确指输入上下文的措辞，避免把 max_tokens / completion token limit
    // 等输出上限错误误判为 ContextOverflow。
    const QString lower = summary.toLower();
    const bool overflow =
        lower.contains(QLatin1String("context length")) ||
        lower.contains(QLatin1String("context window")) ||
        lower.contains(QLatin1String("context size")) ||
        lower.contains(QLatin1String("context_length_exceeded")) ||
        lower.contains(QLatin1String("maximum context")) ||
        lower.contains(QLatin1String("prompt is too long")) ||
        lower.contains(QLatin1String("input is too long")) ||
        lower.contains(QLatin1String("input token count exceeds")) ||
        lower.contains(QLatin1String("exceeds the available context")) ||
        lower.contains(QLatin1String("reduce the length of the messages")) ||
        lower.contains(QLatin1String("reduce the length of the input")) ||
        (summary.contains(QStringLiteral("上下文")) &&  // i18n-ignore
         (summary.contains(QStringLiteral("超出")) ||  // i18n-ignore
          summary.contains(QStringLiteral("超长")) ||  // i18n-ignore
          summary.contains(QStringLiteral("过长"))));  // i18n-ignore
    if (overflow) {
        error.kind = Agent::ErrorKind::ContextOverflow;
        error.message = summary.isEmpty() ? tr("输入超出模型上下文上限。") : summary;
        return error;
    }
    error.kind = Agent::ErrorKind::Protocol;
    error.message = summary.isEmpty() ? tr("模型服务返回 HTTP %1。").arg(status) : summary;
    return error;
}
