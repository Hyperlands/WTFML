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
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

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
/// 列模型最多翻几页、最多收多少个：翻页是为了把分页的网关列全；两道闸是防止坏端点把内存吃光。
constexpr int kMaxModelListPages = 20;
constexpr int kMaxListedModels = 5000;
/// 图片输入实测用的 2×2 像素 PNG（够小、任何网关都收），转成 data URL 直接内联。
const char *kProbeImageDataUrl =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAIAAAD91JpzAAAAEElEQVR4nGP4z8AARAwQCgAf"
    "7gP9i18U1AAAAABJRU5ErkJggg==";

int listedLimit(const QJsonValue &value, int minimum, int maximum) {
    const qint64 raw = value.toInteger();
    return raw >= minimum && raw <= maximum ? int(raw) : 0;
}

/// 模态数组里有没有图片：只认明写的条目；空数组 / 不是数组都算「没声明」。
std::optional<bool> modalitiesHaveImage(const QJsonValue &value) {
    if (!value.isArray()) return std::nullopt;
    bool sawAny = false;
    for (const QJsonValue &item : value.toArray()) {
        const QString modality = item.toString().toLower();
        if (modality.isEmpty()) continue;
        sawAny = true;
        if (modality.contains(QLatin1String("image")) || modality.contains(QLatin1String("vision"))) {
            return true;
        }
    }
    return sawAny ? std::optional<bool>(false) : std::nullopt;
}

/// 模型条目里明写的「收不收图片」。各家字段不一样，但都只认自己声明的那几个：
/// DeepSeek 的 `input_modalities`、OpenRouter 的 `architecture.input_modalities` / `architecture.modality`、
/// 网关常见的 `capabilities.vision` 与 `supports_vision`。一个字都没写就返回 `nullopt`。
std::optional<bool> declaredImageSupport(const QJsonObject &object) {
    if (const auto direct = modalitiesHaveImage(object.value(QStringLiteral("input_modalities")))) {
        return direct;
    }
    if (const auto modalities = modalitiesHaveImage(object.value(QStringLiteral("modalities")))) {
        return modalities;
    }
    const QJsonObject architecture = object.value(QStringLiteral("architecture")).toObject();
    if (const auto nested = modalitiesHaveImage(architecture.value(QStringLiteral("input_modalities")))) {
        return nested;
    }
    const QString modality = architecture.value(QStringLiteral("modality")).toString();
    if (!modality.isEmpty()) {
        // OpenRouter 的写法是 `text+image->text`：只看箭头左边（输入侧）。
        const QString input = modality.section(QLatin1String("->"), 0, 0).toLower();
        if (input.contains(QLatin1String("image"))) return true;
        if (input.contains(QLatin1String("text"))) return false;
    }
    const QJsonValue capabilities = object.value(QStringLiteral("capabilities"));
    if (capabilities.isArray()) {
        if (const auto listed = modalitiesHaveImage(capabilities)) return listed;
    } else if (capabilities.isObject()) {
        const QJsonObject caps = capabilities.toObject();
        for (const QString &key : {QStringLiteral("vision"), QStringLiteral("image_input"),
                                   QStringLiteral("images"), QStringLiteral("image")}) {
            const QJsonValue value = caps.value(key);
            if (value.isBool()) return value.toBool();
        }
    }
    for (const QString &key : {QStringLiteral("supports_vision"), QStringLiteral("supports_images"),
                               QStringLiteral("vision"), QStringLiteral("image_input"),
                               QStringLiteral("multimodal")}) {
        const QJsonValue value = object.value(key);
        if (value.isBool()) return value.toBool();
    }
    return std::nullopt;
}

/// 一页模型列表：解析出来的条目，以及下一页怎么取（没有下一页就是无效 URL）。
struct ModelPage {
    QList<Agent::ModelInfo> models;
    QUrl next;
    /// 服务端明说还有更多、但没给能跟的游标 / 链接：列表列不全，调用方要如实告诉用户。
    bool truncated = false;
};

/// 下一页地址只认同一套 scheme + host + port，且不带 userinfo / 片段：分页链接由服务端给，
/// 不能让它把请求带到别的主机上去。
int effectivePort(const QUrl &url) {
    if (url.port() > 0) return url.port();
    return url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0 ? 443 : 80;
}

bool isSameEndpoint(const QUrl &candidate, const QUrl &reference) {
    if (!candidate.isValid() || candidate.host().isEmpty()) return false;
    if (!candidate.userInfo().isEmpty() || candidate.hasFragment()) return false;
    return candidate.scheme().compare(reference.scheme(), Qt::CaseInsensitive) == 0 &&
           candidate.host().compare(reference.host(), Qt::CaseInsensitive) == 0 &&
           effectivePort(candidate) == effectivePort(reference);
}

ModelPage parseModelPage(const QByteArray &body, const QUrl &currentUrl) {
    ModelPage page;
    const QJsonDocument document = QJsonDocument::fromJson(body);
    if (document.isNull()) return page;
    QJsonArray entries;
    QJsonObject root;
    if (document.isArray()) {
        entries = document.array();
    } else if (document.isObject()) {
        root = document.object();
        // 绝大多数是 `data`；少数网关用 `models` / `items`。只取第一个是数组的那个。
        for (const QString &key : {QStringLiteral("data"), QStringLiteral("models"),
                                   QStringLiteral("items")}) {
            const QJsonValue value = root.value(key);
            if (value.isArray()) {
                entries = value.toArray();
                break;
            }
        }
    }
    for (const QJsonValue &value : std::as_const(entries)) {
        Agent::ModelInfo info;
        QJsonObject object;
        if (value.isString()) {
            info.id = value.toString();
        } else if (value.isObject()) {
            object = value.toObject();
            info.id = object.value(QStringLiteral("id")).toString();
            if (info.id.isEmpty()) info.id = object.value(QStringLiteral("model")).toString();
            info.name = object.value(QStringLiteral("name")).toString();
            if (info.name.isEmpty()) {
                info.name = object.value(QStringLiteral("display_name")).toString();
            }
            // 上下文窗口：DeepSeek 用 `context_window`，OpenRouter 用 `context_length`。
            QJsonValue window = object.value(QStringLiteral("context_window"));
            if (!window.isDouble()) window = object.value(QStringLiteral("context_length"));
            info.contextWindow = listedLimit(window, kListedContextMin, kListedContextMax);
            QJsonValue output = object.value(QStringLiteral("max_output_tokens"));
            if (!output.isDouble()) output = object.value(QStringLiteral("max_completion_tokens"));
            const int listedOutput = listedLimit(output, 1, kListedOutputMax);
            // 输出上限达到或超过上下文就当没给（保存校验要求最大输出严格小于上下文窗口）。
            info.maxOutput = info.contextWindow > 0 && listedOutput >= info.contextWindow
                                 ? 0
                                 : listedOutput;
            info.supportsImages = declaredImageSupport(object);
        }
        if (info.id.isEmpty()) continue;
        page.models.append(info);
    }
    if (root.isEmpty()) return page;

    // 分页：先认 `links.next`（完整或相对地址），再认 `has_more` + 游标。
    const QJsonValue linksNext = root.value(QStringLiteral("links")).toObject().value(QStringLiteral("next"));
    const QJsonValue plainNext = root.value(QStringLiteral("next"));
    bool refusedNext = false;  // 看到了下一页、但不能跟（换了主机）：列表没列全，要如实说。
    for (const QJsonValue &candidate : {linksNext, plainNext}) {
        if (!candidate.isString()) continue;
        const QString text = candidate.toString().trimmed();
        if (text.isEmpty()) continue;
        if (text.startsWith(QLatin1String("http"), Qt::CaseInsensitive) || text.startsWith(QLatin1Char('/'))) {
            const QUrl resolved = currentUrl.resolved(QUrl(text));
            if (isSameEndpoint(resolved, currentUrl)) {
                page.next = resolved;
                return page;
            }
            refusedNext = true;  // 跨主机的链接不跟
            continue;
        }
    }
    const bool hasMore = root.value(QStringLiteral("has_more")).toBool(false);
    if (!hasMore) {
        page.truncated = refusedNext;
        return page;
    }
    // 游标分页：参数名跟着服务端给的那个字段走（`last_id` 是 Anthropic 那一套的 `after_id`）。
    struct CursorField {
        const char *field;
        const char *param;
    };
    static const CursorField cursorFields[] = {
        {"next_cursor", "cursor"}, {"cursor", "cursor"}, {"last_id", "after_id"},
        {"after", "after"},        {"next_id", "after"}, {"next", "after"},
    };
    for (const CursorField &field : cursorFields) {
        const QJsonValue value = root.value(QLatin1String(field.field));
        if (!value.isString()) continue;
        const QString cursor = value.toString().trimmed();
        if (cursor.isEmpty() || cursor.startsWith(QLatin1String("http"), Qt::CaseInsensitive)) continue;
        QUrl url = currentUrl;
        QUrlQuery query(url.query());
        query.addQueryItem(QLatin1String(field.param), cursor);
        url.setQuery(query);
        if (isSameEndpoint(url, currentUrl)) page.next = url;
        break;
    }
    if (!page.next.isValid()) page.truncated = true;
    return page;
}

/// 请求体里有没有图片内容块（判断「这次被拒是不是因为图片」）。
bool payloadHasImageParts(const QJsonObject &payload) {
    for (const QJsonValue &message : payload.value(QStringLiteral("messages")).toArray()) {
        const QJsonValue content = message.toObject().value(QStringLiteral("content"));
        if (!content.isArray()) continue;
        for (const QJsonValue &part : content.toArray()) {
            if (part.toObject().value(QStringLiteral("type")).toString() ==
                QLatin1String("image_url")) {
                return true;
            }
        }
    }
    return false;
}

/// 错误体是不是在说「这个模型不收图片」。只认「提到图片 / 视觉 / 多模态」并且「带拒绝措辞」的那种，
/// 免得把普通的参数错误也算成模型不支持图片。
bool bodyRejectsImageInput(const QByteArray &body) {
    const QString text = QString::fromUtf8(body.left(8192)).toLower();
    if (text.isEmpty()) return false;
    static const QRegularExpression subject(
        QStringLiteral(R"((?:image|images|vision|multimodal|multi-modal|图片|图像|视觉|多模态))"));  // i18n-ignore
    static const QRegularExpression refusal(QStringLiteral(
        R"((?:not support|unsupported|does not support|doesn't support|do not support|cannot|can't|invalid|unknown|not allowed|not permitted|not enabled|不支持|不接受|不收|无法|不能|非法|无效|未启用))"));  // i18n-ignore
    return subject.match(text).hasMatch() && refusal.match(text).hasMatch();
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

void mergeToolCallName(QString *existing, const QString &incoming) {
    if (existing == nullptr || incoming.isEmpty()) return;
    if (existing->isEmpty()) {
        *existing = incoming;
    } else if (*existing == incoming) {
        // 部分兼容网关会在后续分片里重复下发完整函数名，跳过避免拼成 fs_readfs_read。
        return;
    } else if (incoming.startsWith(*existing)) {
        // 兼容累积式下发完整函数名（例如 "fs_" → "fs_read"）。
        *existing = incoming;
    } else {
        *existing += incoming;
    }
}

void appendToolArguments(Agent::ToolCall *accumulated, const QJsonValue &argsValue,
                         bool streaming) {
    if (accumulated == nullptr) return;
    static const QString key = QStringLiteral("__raw");
    if (argsValue.isObject()) {
        const QString serialized = QString::fromUtf8(
            QJsonDocument(argsValue.toObject()).toJson(QJsonDocument::Compact));
        const QString existing = accumulated->arguments.value(key).toString();
        if (streaming && existing == serialized) return;
        accumulated->arguments.insert(key, serialized);
        return;
    }
    if (argsValue.isString()) {
        const QString fragment = argsValue.toString();
        if (fragment.isEmpty()) return;
        if (!streaming) {
            accumulated->arguments.insert(key, fragment);
            return;
        }
        accumulated->arguments.insert(key, accumulated->arguments.value(key).toString() + fragment);
    }
}

int nextToolCallSlot(const QHash<int, Agent::ToolCall> &toolCalls) {
    int next = 0;
    for (auto it = toolCalls.cbegin(); it != toolCalls.cend(); ++it) {
        next = qMax(next, it.key() + 1);
    }
    return next;
}

bool hasCompleteJsonObject(const Agent::ToolCall &call) {
    const QString raw = call.arguments.value(QStringLiteral("__raw")).toString().trimmed();
    if (raw.isEmpty()) return false;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8(), &err);
    return err.error == QJsonParseError::NoError && doc.isObject();
}

/// `Retry-After` 响应头：秒数或 HTTP 日期；解析不出来返回 -1（#502-6）。429 / 503 给了退避
/// 时间就按它等，不解析就只能在本地退避表里瞎猜。
int retryAfterSeconds(const QByteArray &header) {
    QString text = QString::fromUtf8(header).trimmed();
    if (text.isEmpty()) return -1;
    bool ok = false;
    const int seconds = text.toInt(&ok);
    if (ok) return qMax(0, seconds);
    // HTTP-date：Qt 的 RFC2822 解析只认数字时区偏移（`+0000`），`GMT` / `UTC` 这类命名时区先换掉。
    static const QRegularExpression namedZone(QStringLiteral(R"(\s+(?:GMT|UTC|UT)\s*$)"),
                                             QRegularExpression::CaseInsensitiveOption);
    text.replace(namedZone, QStringLiteral(" +0000"));
    const QDateTime until = QDateTime::fromString(text, Qt::RFC2822Date);
    if (!until.isValid()) return -1;
    const qint64 delta = QDateTime::currentDateTimeUtc().secsTo(until.toUTC());
    return int(qBound<qint64>(qint64(0), delta, qint64(24 * 3600)));
}

/// 响应体里那个 `error` 是不是真的错误。`null`、空串都算没有：LiteLLM / vLLM / Go 结构体
/// 没加 omitempty 的兼容层会在正常分片里带 `"error": null`（#502-3）。
bool hasErrorBody(const QJsonObject &object) {
    const QJsonValue value = object.value(QStringLiteral("error"));
    if (value.isUndefined() || value.isNull()) return false;
    if (value.isString() && value.toString().trimmed().isEmpty()) return false;
    return true;
}

/// 错误体文本说的是额度 / 配额用完。
bool bodySaysQuota(const QString &summary) {
    return summary.contains(QLatin1String("quota"), Qt::CaseInsensitive) ||
           summary.contains(QStringLiteral("余额"), Qt::CaseInsensitive) ||  // i18n-ignore
           summary.contains(QStringLiteral("配额"), Qt::CaseInsensitive);  // i18n-ignore
}

/// 错误体文本说的是输入超了上下文：只匹配明确指输入上下文的措辞，避免把 max_tokens /
/// completion token limit 等输出上限错误误判为 ContextOverflow。
bool bodySaysOverflow(const QString &summary) {
    const QString lower = summary.toLower();
    return lower.contains(QLatin1String("context length")) ||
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
}

/// 错误体文本说的是被限流（HTTP 200 的错误体里常见）。
bool bodySaysRateLimit(const QString &summary) {
    const QString lower = summary.toLower();
    return lower.contains(QLatin1String("rate limit")) ||
           lower.contains(QLatin1String("rate_limit")) ||
           lower.contains(QLatin1String("too many requests"));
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
        profile.reasoningEffort = request.reasoningEffort;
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
    request.streamSniffed = false;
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
    const QUrl firstUrl(AgentProviderAdapters::modelsUrl(validationProfile));
    const QByteArray authName = AgentProviderAdapters::authHeaderName(validationProfile);
    const QByteArray authValue =
        AgentProviderAdapters::authHeaderValue(validationProfile, request.apiKey);
    const int timeoutSec = clampTimeout(request.timeoutSec);
    const QString id = request.requestId;

    // 列模型是一次性的：不走 m_active 那套流式状态机，拿到就解析、解析完就完事。
    // 分页的网关要把页翻完才能说「列全了」，所以这里用一个跨页的状态把它串起来。
    struct ListState {
        QList<Agent::ModelInfo> models;
        QSet<QString> seen;
        int pages = 0;
        bool truncated = false;
    };
    const auto state = std::make_shared<ListState>();
    const QPointer<OpenAiCompatibleClient> self(this);
    const auto fetchPage = std::make_shared<std::function<void(const QUrl &)>>();
    *fetchPage = [this, self, id, state, authName, authValue, timeoutSec, fetchPage](const QUrl &url) {
        if (!self || m_shuttingDown) return;
        QNetworkRequest networkRequest{url};
        networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                                    QNetworkRequest::ManualRedirectPolicy);
        networkRequest.setTransferTimeout(timeoutSec * 1000);
        networkRequest.setRawHeader("Accept", "application/json");
        // 拉模型列表/连接测试同样带 UA：这两条也常被 Cloudflare 按 UA 拦掉。
        networkRequest.setRawHeader("User-Agent", "WTFML-Agent/1");
        if (!authName.isEmpty() && !authValue.isEmpty()) {
            networkRequest.setRawHeader(authName, authValue);
        }
        QNetworkReply *reply = m_manager->get(networkRequest);
        connect(reply, &QNetworkReply::finished, this,
                [this, self, id, state, reply, url, fetchPage] {
                    const QByteArray body = reply->readAll();
                    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    reply->deleteLater();
                    if (!self || m_shuttingDown) return;
                    ++state->pages;
                    if (status < 200 || status >= 300) {
                        QString summary;
                        if (status == 0) {
                            summary = classifyNetworkError(reply).message;
                        } else if (status == 401) {
                            summary = tr("接口返回 401：密钥无效或未填写。");
                        } else if (status == 403) {
                            summary = tr("接口返回 403：密钥无权访问。");
                        } else if (status == 404) {
                            summary = tr("接口返回 404：该服务不提供模型列表。");
                        } else if (status >= 300 && status < 400) {
                            summary = tr("接口返回 %1：地址被重定向，请填写最终地址。").arg(status);
                        } else {
                            summary = tr("接口返回 %1。").arg(status);
                        }
                        emit modelsListed(id, false, {}, summary);
                        return;
                    }
                    if (body.size() > maxResponseBytes()) {
                        emit modelsListed(id, false, {}, tr("模型列表响应超过 16 MB 上限。"));
                        return;
                    }
                    const ModelPage page = parseModelPage(body, url);
                    for (const Agent::ModelInfo &info : page.models) {
                        if (state->seen.contains(info.id)) continue;
                        state->seen.insert(info.id);
                        state->models.append(info);
                    }
                    // 还有下一页就接着翻；两道闸（页数 / 条数）到了就照实标「未列全」。
                    if (page.next.isValid() && state->pages < kMaxModelListPages &&
                        state->models.size() < kMaxListedModels) {
                        (*fetchPage)(page.next);
                        return;
                    }
                    if (page.next.isValid() || page.truncated) state->truncated = true;
                    std::sort(state->models.begin(), state->models.end(),
                              [](const Agent::ModelInfo &left, const Agent::ModelInfo &right) {
                                  return left.id.compare(right.id, Qt::CaseInsensitive) < 0;
                              });
                    if (state->models.isEmpty()) {
                        emit modelsListed(id, false, {}, tr("接口未返回任何模型。"));
                        return;
                    }
                    emit modelsListed(id, true, state->models,
                                      state->truncated
                                          ? tr("已获取 %1 个模型（接口还有更多，未能全部列出）。")
                                                .arg(state->models.size())
                                          : tr("已获取 %1 个模型。").arg(state->models.size()));
                });
    };
    (*fetchPage)(firstUrl);
}

void OpenAiCompatibleClient::probeImageSupport(const Agent::ModelRequest &request) {
    if (m_shuttingDown) return;
    if (m_manager == nullptr) {
        m_manager = new QNetworkAccessManager(this);
        m_ownsManager = true;
    }
    const AgentProviderProfile wireProfile = [&request] {
        AgentProviderProfile profile;
        profile.baseUrl = request.baseUrl;
        profile.model = request.model;
        profile.authMode = request.authMode;
        return profile;
    }();
    QString problem;
    bool localOrLan = false;
    if (!AgentProviderAdapters::validateBaseUrl(request.baseUrl, &localOrLan, &problem)) {
        emit imageSupportProbed(request.requestId, false, false, problem);
        return;
    }
    if (request.model.trimmed().isEmpty()) {
        emit imageSupportProbed(request.requestId, false, false, tr("请先选择模型。"));
        return;
    }
    // 最小的一次对话：一句「回 OK」加一张 2×2 像素图，不带流式 / 温度 / 工具 / 输出上限，
    // 尽量只留「收不收图片」这一个变量 —— 这些字段各家认得不一致，带上反而会多出一堆无关的 400。
    const QJsonObject payload{
        {QStringLiteral("model"), request.model},
        {QStringLiteral("stream"), false},
        {QStringLiteral("messages"),
         QJsonArray{QJsonObject{
             {QStringLiteral("role"), QStringLiteral("user")},
             {QStringLiteral("content"),
              QJsonArray{
                  QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                              {QStringLiteral("text"), QStringLiteral("Reply with OK.")}},
                  QJsonObject{{QStringLiteral("type"), QStringLiteral("image_url")},
                              {QStringLiteral("image_url"),
                               QJsonObject{{QStringLiteral("url"),
                                            QString::fromLatin1(kProbeImageDataUrl)}}}}}}}}}};
    QNetworkRequest networkRequest{QUrl(AgentProviderAdapters::chatCompletionsUrl(wireProfile))};
    networkRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                               QNetworkRequest::ManualRedirectPolicy);
    networkRequest.setTransferTimeout(clampTimeout(request.timeoutSec) * 1000);
    networkRequest.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    networkRequest.setRawHeader("Accept", "application/json");
    networkRequest.setRawHeader("User-Agent", "WTFML-Agent/1");
    const QByteArray authName = AgentProviderAdapters::authHeaderName(wireProfile);
    const QByteArray authValue = AgentProviderAdapters::authHeaderValue(wireProfile, request.apiKey);
    if (!authName.isEmpty() && !authValue.isEmpty()) {
        networkRequest.setRawHeader(authName, authValue);
    }
    // 实测不是对话：不进 m_active、不报用量、不写会话日志。
    QNetworkReply *reply = m_manager->post(networkRequest,
                                           QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, id = request.requestId] {
        const QByteArray body = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();
        if (m_shuttingDown) return;
        if (status >= 200 && status < 300) {
            emit imageSupportProbed(id, true, true, tr("接口接受了图片输入。"));
            return;
        }
        if (status == 0) {
            emit imageSupportProbed(id, false, false, classifyNetworkError(reply).message);
            return;
        }
        if (status == 401 || status == 403) {
            emit imageSupportProbed(id, false, false, tr("接口返回 %1：密钥无效或无权访问。").arg(status));
            return;
        }
        if (status == 429) {
            emit imageSupportProbed(id, false, false, tr("接口返回 429：请求被限流。"));
            return;
        }
        if (status >= 500) {
            emit imageSupportProbed(id, false, false, tr("接口返回 %1：服务暂时不可用。").arg(status));
            return;
        }
        if (status >= 300 && status < 400) {
            emit imageSupportProbed(id, false, false,
                                    tr("接口返回 %1：地址被重定向，请填写最终地址。").arg(status));
            return;
        }
        // 4xx：只有错误体明说「不收图片」才算测出结论；其余（参数不认、模型名写错……）一律算没测出来。
        const QString summary = bodySummary(body);
        if (bodyRejectsImageInput(body)) {
            emit imageSupportProbed(id, true, false,
                                    summary.isEmpty() ? tr("接口拒绝了图片输入。") : summary);
            return;
        }
        emit imageSupportProbed(id, false, false,
                                summary.isEmpty() ? tr("接口返回 %1。").arg(status) : summary);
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
    if (request->parser != nullptr && !request->streamSniffed) {
        // 流式请求却收到 JSON 体（HTTP 200 的 application/json：非流式补全或错误体）：SSE 解析器
        // 会把没有 `data:` 前缀的行全丢掉，最后只剩一句「空响应」，真实错误与分类都没了（#502-3）。
        // 只在首个非空分片嗅探一次，避免 SSE 被拆在 `data: ` 与 `{...}` 之间时中途误切。
        const QByteArray probe = (request->buffer + chunk).trimmed();
        if (probe.isEmpty()) {
            request->buffer.append(chunk);
            return;
        }
        request->streamSniffed = true;
        const QString contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
        const bool jsonType = contentType.contains(QLatin1String("json"), Qt::CaseInsensitive) &&
                              !contentType.contains(QLatin1String("event-stream"), Qt::CaseInsensitive);
        const bool looksSse = probe.startsWith("data:") || probe.startsWith("event:") ||
                              probe.startsWith(':');
        if (!looksSse && (probe.startsWith('{') || jsonType)) {
            request->parser.reset();
            request->buffer.append(chunk);
            return;
        }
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
    if (hasErrorBody(object)) {
        failRequest(requestId, classifyErrorBody(data));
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
        const QString id = call.value(QStringLiteral("id")).toString();
        const QJsonObject function = call.value(QStringLiteral("function")).toObject();
        const QString name = function.value(QStringLiteral("name")).toString();
        int index = -1;
        if (call.value(QStringLiteral("index")).isDouble()) {
            index = call.value(QStringLiteral("index")).toInt();
        } else if (!id.isEmpty()) {
            for (auto it = request->toolCalls.cbegin(); it != request->toolCalls.cend(); ++it) {
                if (it.value().id == id) {
                    index = it.key();
                    break;
                }
            }
            if (index < 0) index = nextToolCallSlot(request->toolCalls);
        } else if (request->lastToolCallIndex >= 0) {
            const Agent::ToolCall current = request->toolCalls.value(request->lastToolCallIndex);
            const bool startsDifferentCall =
                !name.isEmpty() && !current.name.isEmpty() && current.name != name &&
                !name.startsWith(current.name) && hasCompleteJsonObject(current);
            index = startsDifferentCall ? nextToolCallSlot(request->toolCalls)
                                        : request->lastToolCallIndex;
        } else {
            index = 0;
        }
        Agent::ToolCall accumulated = request->toolCalls.value(index);
        if (!id.isEmpty()) accumulated.id = id;
        mergeToolCallName(&accumulated.name, name);
        appendToolArguments(&accumulated, function.value(QStringLiteral("arguments")),
                            /*streaming=*/true);
        request->toolCalls.insert(index, accumulated);
        request->lastToolCallIndex = index;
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
    if (hasErrorBody(object)) {
        failRequest(requestId, classifyErrorBody(body));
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
        appendToolArguments(&toolCall, function.value(QStringLiteral("arguments")),
                            /*streaming=*/false);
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
        const QString trimmed = raw.trimmed();
        if (!trimmed.isEmpty()) {
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(trimmed.toUtf8(), &parseError);
            if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                call.arguments = document.object();
            } else if (parseError.error == QJsonParseError::NoError && document.isArray()) {
                call.arguments = QJsonObject{};
                call.rawArguments = trimmed.left(500);
                call.argumentsError = QStringLiteral("Expected a JSON object for tool arguments, got an array.");
            } else if (trimmed.startsWith(QLatin1Char('"')) &&
                       trimmed.endsWith(QLatin1Char('"'))) {
                // 兼容双重 JSON 编码字符串：例如 "\"{\\\"path\\\":\\\"a\\\"}\""。
                // Qt 的 QJsonDocument::fromJson 只接受顶层 object/array，所以外包一层对象解包。
                QJsonParseError wrapperError;
                const QJsonDocument wrapper = QJsonDocument::fromJson(
                    QByteArrayLiteral("{\"v\":") + trimmed.toUtf8() + QByteArrayLiteral("}"),
                    &wrapperError);
                const QJsonValue inner = wrapper.object().value(QStringLiteral("v"));
                if (wrapperError.error == QJsonParseError::NoError && inner.isString()) {
                    QJsonParseError innerError;
                    const QJsonDocument innerDoc =
                        QJsonDocument::fromJson(inner.toString().toUtf8(), &innerError);
                    if (innerError.error == QJsonParseError::NoError && innerDoc.isObject()) {
                        call.arguments = innerDoc.object();
                    } else {
                        call.arguments = QJsonObject{};
                        call.rawArguments = trimmed.left(500);
                        call.argumentsError = innerError.error == QJsonParseError::NoError
                                                  ? QStringLiteral("Double-encoded tool arguments did not decode to a JSON object.")
                                                  : innerError.errorString();
                    }
                } else {
                    call.arguments = QJsonObject{};
                    call.rawArguments = trimmed.left(500);
                    call.argumentsError = wrapperError.error != QJsonParseError::NoError
                                              ? wrapperError.errorString()
                                              : QStringLiteral("Expected a JSON object for tool arguments.");
                }
            } else {
                call.arguments = QJsonObject{};
                call.rawArguments = trimmed.left(500);
                call.argumentsError = parseError.errorString();
            }
        }
        if (!call.name.isEmpty()) {
            if (call.id.isEmpty()) {
                call.id = QStringLiteral("call_%1_%2")
                              .arg(index)
                              .arg(QUuid::createUuid().toString(QUuid::Id128).left(8));
            }
            reply.message.toolCalls.append(call);
        }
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
        // 带图片的请求被端点按「不收图片」拒掉：先告诉上层（记住这个模型不收图片，下次别再白发），
        // 再把错误改成一眼能看懂的那句。这一条排在 `stream_options` 降级重试之前：
        // 去掉用量选项重试也还是会被拒，白白多发一次。
        if (payloadHasImageParts(request->payload) && bodyRejectsImageInput(body)) {
            Agent::Error error = classifyHttpStatus(status, body);
            error.retryable = false;
            error.message = tr("当前模型不接受图片输入：%1").arg(error.message);
            const QString profileId = request->profileId;
            const QString model = request->payload.value(QStringLiteral("model")).toString();
            failRequest(requestId, error);
            emit imageInputRejected(profileId, model);
            return;
        }
        // 端点拒了 `stream_options`：**不靠解析错误体**判断。兼容端点的拒绝方式五花八门
        // （中文报错、只回一句 `Invalid request`、FastAPI 的 422），识别不到就等于
        // 每条消息都失败。所以：只要请求带了该选项、又是 400/422，就去掉重试一次；
        // 重试成功才把「不支持」记住，重试仍失败就报重试那次的错误，什么都不记。
        // 例外：错误体已经明说输入超长（#502-6）—— 去掉用量选项重试也还是超长，白发一次超大
        // 请求，而且重试「成功」了还会把用量统计永久关掉。
        const bool streamUsageCulprit =
            request->payload.contains(QStringLiteral("stream_options")) &&
            !request->retriedWithoutStreamUsage && (status == 400 || status == 422) &&
            classifyHttpStatus(status, body).kind != Agent::ErrorKind::ContextOverflow;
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
        Agent::Error error = classifyHttpStatus(status, body);
        error.retryAfterSec = retryAfterSeconds(reply->rawHeader("Retry-After"));
        failRequest(requestId, error);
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
    if (status == 402 || bodySaysQuota(summary)) {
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
    if (bodySaysOverflow(summary)) {
        error.kind = Agent::ErrorKind::ContextOverflow;
        error.message = summary.isEmpty() ? tr("输入超出模型上下文上限。") : summary;
        return error;
    }
    error.kind = Agent::ErrorKind::Protocol;
    error.message = summary.isEmpty() ? tr("模型服务返回 HTTP %1。").arg(status) : summary;
    return error;
}

Agent::Error OpenAiCompatibleClient::classifyErrorBody(const QByteArray &body) const {
    // HTTP 200 里的错误体（流式分片里的 `error` 对象、JSON 错误响应）：按错误体文本分类，
    // 不再一律报不可重试的 Protocol（#502-3）。
    Agent::Error error;
    const QString summary = bodySummary(body);
    if (bodySaysQuota(summary)) {
        error.kind = Agent::ErrorKind::Quota;
        error.message = summary.isEmpty() ? tr("额度或配额不足。") : summary;
        return error;
    }
    if (bodySaysOverflow(summary)) {
        error.kind = Agent::ErrorKind::ContextOverflow;
        error.message = summary.isEmpty() ? tr("输入超出模型上下文上限。") : summary;
        return error;
    }
    if (bodySaysRateLimit(summary)) {
        error.kind = Agent::ErrorKind::RateLimited;
        error.message = summary.isEmpty() ? tr("请求被限流。") : summary;
        error.retryable = true;
        return error;
    }
    error.kind = Agent::ErrorKind::Protocol;
    error.message = summary.isEmpty() ? tr("模型服务返回了错误。") : summary;
    return error;
}
