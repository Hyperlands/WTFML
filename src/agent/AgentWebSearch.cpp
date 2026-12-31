/**
 * @file AgentWebSearch.cpp
 * @brief 各家搜索服务接口表（见 .hpp）。
 *
 * 加一家的规矩：
 * - 在文件末尾的 `buildTable()` 里加一行（元数据 + 四个函数指针 + 搜索词长度上限）；
 * - 该家自己的函数写在前面，能复用匿名命名空间的公共实现；
 * - 请求里只放搜索词、网址和目标（goal），不带位置、语言、用户标识；
 * - 解析只信 http/https 网址，日期统一成 yyyy-MM-dd，失败一律落到 Unavailable / BadKey / Limited。
 *
 * 请求与返回字段的依据是 `任务书/智能体联网搜索-来源实测.md` 第十节与
 * `.tongxi/_websearch/docs/providers/` 里的官方文档原文。实际调用过的只有免密钥的 Exa 与 Parallel，
 * 带密钥的各家只按文档示例验过解析。
 */

#include "AgentWebSearch.hpp"

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLocale>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr int kResultsPerSearch = 5;
constexpr int kMultiQueryResults = 10;
constexpr int kDetailLimit = 200;
constexpr int kExaMaxCharacters = 8000;
constexpr int kExaObjectiveLimit = 4096;
constexpr int kFirecrawlHighlightLimit = 1200;
constexpr int kReadTextLimit = 8000;

using HeaderList = QList<QPair<QByteArray, QByteArray>>;

// ---------------------------------------------------------------------------
// 小工具：请求、文本、日期、网址
// ---------------------------------------------------------------------------

QString keyString(const QString &key) { return key.trimmed(); }

void appendHeader(HeaderList *headers, const QByteArray &name, const QByteArray &value) {
    headers->append({name, value});
}

HeaderList bearerAuth(const QString &key) {
    HeaderList headers;
    const QString token = keyString(key);
    if (!token.isEmpty()) {
        appendHeader(&headers, QByteArrayLiteral("Authorization"),
                     QByteArrayLiteral("Bearer ") + token.toUtf8());
    }
    return headers;
}

HeaderList headerAuth(const QByteArray &name, const QString &key) {
    HeaderList headers;
    const QString token = keyString(key);
    if (!token.isEmpty()) appendHeader(&headers, name, token.toUtf8());
    return headers;
}

HeaderList mcpHeaders() {
    HeaderList headers;
    appendHeader(&headers, QByteArrayLiteral("Content-Type"), QByteArrayLiteral("application/json"));
    appendHeader(&headers, QByteArrayLiteral("Accept"),
                 QByteArrayLiteral("application/json, text/event-stream"));
    return headers;
}

AgentWebSearch::Request jsonPost(const QUrl &url, HeaderList headers, const QJsonObject &body,
                                 const QByteArray &accept = QByteArray()) {
    AgentWebSearch::Request request;
    request.method = QByteArrayLiteral("POST");
    request.url = url;
    appendHeader(&headers, QByteArrayLiteral("Content-Type"), QByteArrayLiteral("application/json"));
    if (!accept.isEmpty()) appendHeader(&headers, QByteArrayLiteral("Accept"), accept);
    request.headers = headers;
    request.body = QJsonDocument(body).toJson(QJsonDocument::Compact);
    return request;
}

AgentWebSearch::Request jsonPost(const QString &url, HeaderList headers, const QJsonObject &body,
                                 const QByteArray &accept = QByteArray()) {
    return jsonPost(QUrl(url), headers, body, accept);
}

QString truncateText(const QString &text, int limit) {
    const QString trimmed = text.trimmed();
    if (limit > 0 && trimmed.size() > limit) return trimmed.left(limit);
    return trimmed;
}

QString firstQuery(const QStringList &queries, int limit) {
    if (queries.isEmpty()) return QString();
    return truncateText(queries.constFirst(), limit);
}

QJsonArray queryArray(const QStringList &queries, int limit) {
    QJsonArray array;
    QStringList seen;
    for (const QString &query : queries) {
        const QString text = truncateText(query, limit);
        if (text.isEmpty() || seen.contains(text)) continue;
        seen.append(text);
        array.append(text);
    }
    if (array.isEmpty()) {
        const QString text = truncateText(queries.isEmpty() ? QString() : queries.constFirst(), limit);
        array.append(text);
    }
    return array;
}

QJsonArray stringArray(const QStringList &values, int limit = 0) {
    QJsonArray array;
    for (const QString &value : values) {
        const QString text = truncateText(value, limit);
        if (!text.isEmpty()) array.append(text);
    }
    return array;
}

QString firstUrl(const QStringList &urls) {
    return urls.isEmpty() ? QString() : urls.constFirst().trimmed();
}

QString cleanDetail(const QString &raw) {
    QString text = raw;
    static const QRegularExpression headerSecret(
        QStringLiteral("(?i)(authorization|x-api-key|x-subscription-token|api[-_ ]?key)\\s*[:=]\\s*\\S+"));
    text.replace(headerSecret, QStringLiteral("\\1 [redacted]"));
    static const QRegularExpression bearer(QStringLiteral("(?i)bearer\\s+\\S+"));
    text.replace(bearer, QStringLiteral("Bearer [redacted]"));
    static const QRegularExpression tokenLike(QStringLiteral("\\b(?:sk|fc)-[A-Za-z0-9._-]{8,}"));
    text.replace(tokenLike, QStringLiteral("[redacted]"));
    static const QRegularExpression longToken(QStringLiteral("\\b[A-Za-z0-9_-]{16,}\\b"));
    text.replace(longToken, QStringLiteral("[redacted]"));
    static const QRegularExpression whitespace(QStringLiteral("[\\r\\n\\t]+"));
    text.replace(whitespace, QStringLiteral(" "));
    text = text.simplified();
    if (text.size() > kDetailLimit) text = text.left(kDetailLimit);
    return text;
}

QString scalarText(const QJsonValue &value) {
    if (value.isString()) return value.toString().trimmed();
    if (value.isDouble()) {
        const double number = value.toDouble();
        if (!std::isfinite(number)) return QString();
        if (number == static_cast<double>(static_cast<qint64>(number))) {
            return QString::number(static_cast<qint64>(number));
        }
        return QString::number(number);
    }
    return QString();
}

QString valueString(const QJsonObject &object, const char *key) {
    return object.value(QLatin1String(key)).toString().trimmed();
}

QString valueScalar(const QJsonObject &object, const char *key) {
    return scalarText(object.value(QLatin1String(key)));
}

bool parseJsonObject(const QByteArray &body, QJsonObject *out) {
    QByteArray bytes = body;
    if (bytes.startsWith("\xEF\xBB\xBF")) bytes.remove(0, 3);
    if (bytes.trimmed().isEmpty()) return false;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) return false;
    if (out) *out = document.object();
    return true;
}

bool parseJsonArray(const QByteArray &body, QJsonArray *out) {
    QByteArray bytes = body;
    if (bytes.startsWith("\xEF\xBB\xBF")) bytes.remove(0, 3);
    if (bytes.trimmed().isEmpty()) return false;
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isArray()) return false;
    if (out) *out = document.array();
    return true;
}

QString messageFromValue(const QJsonValue &value) {
    if (value.isString()) {
        const QString text = value.toString().trimmed();
        return text;
    }
    if (value.isDouble()) return scalarText(value);
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        static const char *const keys[] = {"message", "msg", "error", "detail", "Message",
                                           "errorMessage", "error_msg", "error_description"};
        for (const char *key : keys) {
            const QJsonValue inner = object.value(QLatin1String(key));
            if (inner.isUndefined() || inner.isNull()) continue;
            const QString text = messageFromValue(inner);
            if (!text.isEmpty()) return text;
        }
        static const char *const codeKeys[] = {"code", "Code", "error_code", "errorCode",
                                               "status", "type"};
        for (const char *key : codeKeys) {
            const QString text = scalarText(object.value(QLatin1String(key)));
            if (!text.isEmpty()) return text;
        }
        return QString();
    }
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            const QString text = messageFromValue(item);
            if (!text.isEmpty()) return text;
        }
    }
    return QString();
}

QString jsonErrorString(const QJsonObject &object) {
    static const char *const keys[] = {"error",   "errorMessage", "error_msg",   "ErrorMessage",
                                       "message", "msg",          "detail",      "error_description",
                                       "error_information", "errorCode"};
    for (const char *key : keys) {
        const QJsonValue value = object.value(QLatin1String(key));
        if (value.isUndefined() || value.isNull()) continue;
        const QString text = messageFromValue(value);
        if (!text.isEmpty()) return text;
    }
    if (object.contains(QStringLiteral("ResponseMetadata"))) {
        const QJsonObject metadata = object.value(QStringLiteral("ResponseMetadata")).toObject();
        if (metadata.contains(QStringLiteral("Error"))) {
            const QString text = messageFromValue(metadata.value(QStringLiteral("Error")));
            if (!text.isEmpty()) return text;
        }
    }
    return QString();
}

QString extractFailureDetail(const QByteArray &body) {
    QJsonObject object;
    if (parseJsonObject(body, &object)) {
        const QString detail = jsonErrorString(object);
        if (!detail.isEmpty()) return cleanDetail(detail);
        return QString();
    }
    QJsonArray array;
    if (parseJsonArray(body, &array)) {
        for (const QJsonValue &item : array) {
            const QString detail = messageFromValue(item);
            if (!detail.isEmpty()) return cleanDetail(detail);
        }
        return QString();
    }
    return cleanDetail(QString::fromUtf8(body.left(4096)));
}

const QSet<QString> &limitedCodeSet() {
    static const QSet<QString> codes = {
        QStringLiteral("402"), QStringLiteral("429"), QStringLiteral("429002"),
        QStringLiteral("429007"), QStringLiteral("10406"), QStringLiteral("10408"),
        QStringLiteral("10412"), QStringLiteral("700429"), QStringLiteral("1701"),
        QStringLiteral("quota_limited"), QStringLiteral("rate_limited"),
        QStringLiteral("retrieval.throttling.user"),
        QStringLiteral("retrieval.testuserexceeded"),
        QStringLiteral("retrieval.arrears"),
        QStringLiteral("retrieval.testuserperiodexpired"),
    };
    return codes;
}

const QSet<QString> &badKeyCodeSet() {
    static const QSet<QString> codes = {
        QStringLiteral("401"), QStringLiteral("403"), QStringLiteral("401002"),
        QStringLiteral("403001"), QStringLiteral("700901"), QStringLiteral("700902"),
        QStringLiteral("10403"), QStringLiteral("invalid_api_key"),
        QStringLiteral("invalid_top_token"), QStringLiteral("retrieval.notauthorised"),
        QStringLiteral("invalidaccesskeyid.notfound"),
    };
    return codes;
}

AgentWebSearch::Status classifyBusinessError(const QString &code, const QString &message,
                                             bool withKey) {
    const QString codeLower = code.trimmed().toLower();
    const QString messageLower = message.toLower();
    const bool quotaMessage =
        messageLower.contains(QStringLiteral("quota")) ||
        messageLower.contains(QStringLiteral("exhaust")) ||
        messageLower.contains(QStringLiteral("rate limit")) ||
        messageLower.contains(QStringLiteral("rate_limit")) ||
        messageLower.contains(QStringLiteral("too many requests")) ||
        messageLower.contains(QStringLiteral("throttl")) ||
        messageLower.contains(QStringLiteral("balance")) ||
        messageLower.contains(QStringLiteral("credit")) ||
        messageLower.contains(QStringLiteral("arrears")) ||
        messageLower.contains(QStringLiteral("insufficient")) ||
        messageLower.contains(QStringLiteral("enough money")) ||
        messageLower.contains(QStringLiteral("limit exceeded"));
    if (limitedCodeSet().contains(codeLower) || quotaMessage) return AgentWebSearch::Status::Limited;

    const bool badKeyMessage =
        messageLower.contains(QStringLiteral("invalid api key")) ||
        messageLower.contains(QStringLiteral("invalid_api_key")) ||
        messageLower.contains(QStringLiteral("api key is missing")) ||
        messageLower.contains(QStringLiteral("incorrect api key")) ||
        messageLower.contains(QStringLiteral("invalid key")) ||
        messageLower.contains(QStringLiteral("unauthorized")) ||
        messageLower.contains(QStringLiteral("authentication"));
    if (badKeyCodeSet().contains(codeLower) || badKeyMessage) {
        return withKey ? AgentWebSearch::Status::BadKey : AgentWebSearch::Status::Unavailable;
    }
    if (codeLower.startsWith(QStringLiteral("429")) ||
        codeLower.startsWith(QStringLiteral("402"))) {
        return AgentWebSearch::Status::Limited;
    }
    if (codeLower.startsWith(QStringLiteral("401")) ||
        codeLower.startsWith(QStringLiteral("403"))) {
        return withKey ? AgentWebSearch::Status::BadKey : AgentWebSearch::Status::Unavailable;
    }
    return AgentWebSearch::Status::Unavailable;
}

AgentWebSearch::Status statusForHttp(int httpStatus, bool withKey) {
    if (httpStatus == 401 || httpStatus == 403) {
        return withKey ? AgentWebSearch::Status::BadKey : AgentWebSearch::Status::Unavailable;
    }
    if (httpStatus == 402 || httpStatus == 429) return AgentWebSearch::Status::Limited;
    return AgentWebSearch::Status::Unavailable;
}

bool httpFailure(int httpStatus, bool withKey, const QByteArray &body,
                 AgentWebSearch::Status *status, QString *detail) {
    if (httpStatus >= 200 && httpStatus < 300) return false;
    if (status) *status = statusForHttp(httpStatus, withKey);
    if (detail) *detail = extractFailureDetail(body);
    return true;
}

AgentWebSearch::SearchReply searchFailure(AgentWebSearch::Status status,
                                          const QString &detail = QString()) {
    AgentWebSearch::SearchReply reply;
    reply.status = status;
    reply.detail = cleanDetail(detail);
    return reply;
}

AgentWebSearch::SearchReply searchOk(QList<AgentWebSearch::Hit> hits) {
    AgentWebSearch::SearchReply reply;
    reply.status = AgentWebSearch::Status::Ok;
    reply.hits = std::move(hits);
    return reply;
}

AgentWebSearch::ReadReply readFailure(AgentWebSearch::Status status,
                                      const QString &detail = QString()) {
    AgentWebSearch::ReadReply reply;
    reply.status = status;
    reply.detail = cleanDetail(detail);
    return reply;
}

AgentWebSearch::ReadReply readOk(QList<AgentWebSearch::Page> pages) {
    AgentWebSearch::ReadReply reply;
    reply.status = AgentWebSearch::Status::Ok;
    reply.pages = std::move(pages);
    return reply;
}

QString cleanValue(const QString &raw) {
    const QString text = raw.trimmed();
    if (text.compare(QStringLiteral("N/A"), Qt::CaseInsensitive) == 0 ||
        text.compare(QStringLiteral("null"), Qt::CaseInsensitive) == 0) {
        return QString();
    }
    return text;
}

QString normalizeHttpUrl(const QString &raw, QString *hostOut = nullptr) {
    const QString text = raw.trimmed();
    if (text.isEmpty()) return QString();
    QUrl url(text, QUrl::StrictMode);
    if (!url.isValid()) url = QUrl(text, QUrl::TolerantMode);
    if (!url.isValid()) return QString();
    const QString scheme = url.scheme().toLower();
    if (scheme != QStringLiteral("http") && scheme != QStringLiteral("https")) return QString();
    const QString host = url.host().toLower();
    if (host.isEmpty()) return QString();
    if (hostOut) *hostOut = host;
    return text;
}

QString siteFromHost(QString host) {
    host = host.trimmed().toLower();
    while (host.endsWith(QLatin1Char('.'))) host.chop(1);
    if (host.startsWith(QStringLiteral("www."))) host = host.mid(4);
    return host;
}

QString normalizeDateText(const QString &raw) {
    const QString text = raw.trimmed();
    if (text.isEmpty() || text.compare(QStringLiteral("N/A"), Qt::CaseInsensitive) == 0 ||
        text.compare(QStringLiteral("null"), Qt::CaseInsensitive) == 0) {
        return QString();
    }
    static const QRegularExpression isoPrefix(
        QStringLiteral("^(\\d{4})-(\\d{1,2})-(\\d{1,2})(?:[T\\s]|$)"));
    const QRegularExpressionMatch match = isoPrefix.match(text);
    if (match.hasMatch()) {
        const QDate date(match.captured(1).toInt(), match.captured(2).toInt(),
                         match.captured(3).toInt());
        return date.isValid() ? date.toString(QStringLiteral("yyyy-MM-dd")) : QString();
    }
    QDateTime dateTime = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (!dateTime.isValid()) dateTime = QDateTime::fromString(text, Qt::ISODate);
    if (dateTime.isValid()) return dateTime.date().toString(QStringLiteral("yyyy-MM-dd"));
    dateTime = QDateTime::fromString(text, Qt::RFC2822Date);
    if (dateTime.isValid()) return dateTime.date().toString(QStringLiteral("yyyy-MM-dd"));

    static const QRegularExpression rfc1123(
        QStringLiteral("(\\d{1,2})\\s+([A-Za-z]{3})\\s+(\\d{4})"));
    const QRegularExpressionMatch rfcMatch = rfc1123.match(text);
    if (rfcMatch.hasMatch()) {
        const QDate date = QLocale::c().toDate(
            rfcMatch.captured(1) + QLatin1Char(' ') + rfcMatch.captured(2) + QLatin1Char(' ') +
                rfcMatch.captured(3),
            QStringLiteral("d MMM yyyy"));
        if (date.isValid()) return date.toString(QStringLiteral("yyyy-MM-dd"));
    }
    static const QStringList formats = {QStringLiteral("MMM d, yyyy"), QStringLiteral("MMM d yyyy"),
                                        QStringLiteral("d MMM yyyy"),
                                        QStringLiteral("MMMM d, yyyy")};
    for (const QString &format : formats) {
        const QDate date = QLocale::c().toDate(text, format);
        if (date.isValid()) return date.toString(QStringLiteral("yyyy-MM-dd"));
    }
    return QString();
}

QString normalizeDateValue(const QJsonValue &value) {
    if (value.isString()) return normalizeDateText(value.toString());
    if (value.isDouble()) {
        const double number = value.toDouble();
        if (!std::isfinite(number) || number <= 0) return QString();
        qint64 seconds = static_cast<qint64>(number);
        if (seconds > 100000000000LL) seconds /= 1000;
        const QDateTime dateTime = QDateTime::fromSecsSinceEpoch(seconds, QTimeZone::utc());
        return dateTime.isValid() ? dateTime.date().toString(QStringLiteral("yyyy-MM-dd"))
                                  : QString();
    }
    return QString();
}

QString joinStrings(const QJsonValue &value, const QString &separator = QStringLiteral("\n\n")) {
    QStringList parts;
    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            if (!item.isString()) continue;
            const QString text = cleanValue(item.toString());
            if (!text.isEmpty()) parts.append(text);
        }
    } else if (value.isString()) {
        const QString text = cleanValue(value.toString());
        if (!text.isEmpty()) parts.append(text);
    }
    return parts.join(separator);
}

bool appendHit(QList<AgentWebSearch::Hit> *hits, const QString &title, const QString &urlRaw,
               const QString &text, const QJsonValue &dateValue, const QString &siteName,
               qsizetype limit) {
    if (hits->size() >= limit) return false;
    QString host;
    const QString url = normalizeHttpUrl(urlRaw, &host);
    if (url.isEmpty()) return false;
    AgentWebSearch::Hit hit;
    hit.title = cleanValue(title);
    hit.url = url;
    hit.text = cleanValue(text);
    hit.date = normalizeDateValue(dateValue);
    QString site = cleanValue(siteName);
    if (site.isEmpty()) site = siteFromHost(host);
    hit.site = site;
    hits->append(hit);
    return true;
}

bool appendPage(QList<AgentWebSearch::Page> *pages, const QString &urlRaw, const QString &title,
                const QString &text, const QString &dateRaw, bool truncated = false) {
    const QString textValue = cleanValue(text);
    if (textValue.isEmpty()) return false;
    QString url;
    if (!urlRaw.trimmed().isEmpty()) {
        url = normalizeHttpUrl(urlRaw);
        if (url.isEmpty()) return false;
    }
    AgentWebSearch::Page page;
    page.url = url;
    page.title = cleanValue(title);
    page.text = textValue;
    page.date = normalizeDateText(dateRaw);
    page.truncated = truncated;
    pages->append(page);
    return true;
}

QJsonObject mcpToolsCall(const QString &toolName, const QJsonObject &arguments) {
    return QJsonObject{
        {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
        {QStringLiteral("id"), 1},
        {QStringLiteral("method"), QStringLiteral("tools/call")},
        {QStringLiteral("params"),
         QJsonObject{{QStringLiteral("name"), toolName},
                     {QStringLiteral("arguments"), arguments}}},
    };
}

/// 从 MCP 响应（SSE 或整段 JSON）里取 result.content 的第一段 text。
/// 返回 false 表示连一个可用的 result 都没有；isError 为 true 时 textOut 是服务写的原因。
bool extractMcpText(const QByteArray &body, QString *textOut, bool *isError, QString *errorDetail,
                    bool withKey, AgentWebSearch::Status *statusOut, bool *hasResult) {
    if (textOut) textOut->clear();
    if (isError) *isError = false;
    if (errorDetail) errorDetail->clear();
    if (statusOut) *statusOut = AgentWebSearch::Status::Unavailable;
    if (hasResult) *hasResult = false;

    QJsonObject envelope;
    if (parseJsonObject(body, &envelope)) {
        // 整段就是 JSON：可能是 {"result":...} 或 {"jsonrpc":...,"result":...}，也可能是 JSON-RPC error。
        if (!envelope.contains(QStringLiteral("result")) &&
            !envelope.contains(QStringLiteral("error"))) {
            return false;
        }
    } else {
        // SSE：逐行收 data: 内容，遇到空行把这一条事件拼起来解析。
        const QList<QByteArray> rawLines = body.split('\n');
        QByteArray eventData;
        auto tryEvent = [&](const QByteArray &data, QJsonObject *chosen) -> bool {
            if (data.trimmed().isEmpty()) return false;
            QJsonObject object;
            if (!parseJsonObject(data, &object)) return false;
            if (!object.contains(QStringLiteral("result")) &&
                !object.contains(QStringLiteral("error"))) {
                return false;
            }
            *chosen = object;
            return true;
        };
        QJsonObject chosen;
        bool found = false;
        for (QByteArray line : rawLines) {
            if (line.endsWith('\r')) line.chop(1);
            const QByteArray trimmed = line.trimmed();
            if (trimmed.startsWith("data:")) {
                QByteArray payload = trimmed.mid(5);
                if (payload.startsWith(' ')) payload.remove(0, 1);
                if (!eventData.isEmpty()) eventData.append('\n');
                eventData.append(payload);
                continue;
            }
            if (trimmed.isEmpty()) {
                if (tryEvent(eventData, &chosen)) found = true;
                eventData.clear();
            }
        }
        if (!found && tryEvent(eventData, &chosen)) found = true;
        if (!found) return false;
        envelope = chosen;
    }

    if (hasResult && envelope.contains(QStringLiteral("result"))) *hasResult = true;
    if (envelope.contains(QStringLiteral("error"))) {
        const QString detail = messageFromValue(envelope.value(QStringLiteral("error")));
        if (errorDetail) *errorDetail = detail;
        if (statusOut) *statusOut = AgentWebSearch::Status::Unavailable;
        return false;
    }
    const QJsonObject result = envelope.value(QStringLiteral("result")).toObject();
    QString contentText;
    for (const QJsonValue &item : result.value(QStringLiteral("content")).toArray()) {
        const QJsonObject content = item.toObject();
        if (content.value(QStringLiteral("type")).toString() == QStringLiteral("text") ||
            contentText.isEmpty()) {
            const QString text = content.value(QStringLiteral("text")).toString();
            if (!text.isEmpty()) {
                contentText = text;
                break;
            }
        }
    }
    if (result.value(QStringLiteral("isError")).toBool()) {
        if (isError) *isError = true;
        if (textOut) *textOut = contentText;
        if (errorDetail) *errorDetail = contentText;
        if (statusOut) {
            *statusOut = classifyBusinessError(QString(), contentText, withKey);
        }
        return true;
    }
    if (contentText.isEmpty()) return false;
    if (textOut) *textOut = contentText;
    return true;
}

/// Exa 的 MCP 文本是 "Title:/URL:/Published:/Highlights:" 或 "# 标题\nURL:..." 的人读格式。
/// 正文自己也可能有 `---` 分隔线，所以只有当分隔线后紧跟着下一条的开头
/// （搜索是 `Title:` 后跟 `URL:`，读网页是 `# 标题` 后跟 `URL:`）时才切新块。
struct ExaBlock {
    QString title;
    QString url;
    QString published;
    QString body;
};

bool exaBlockStartsAfter(const QStringList &lines, qsizetype separatorIndex) {
    qsizetype index = separatorIndex + 1;
    while (index < lines.size() && lines.at(index).trimmed().isEmpty()) ++index;
    if (index >= lines.size()) return false;
    const QString head = lines.at(index).trimmed();
    if (!head.startsWith(QStringLiteral("Title:")) &&
        !head.startsWith(QStringLiteral("# "))) {
        return false;
    }
    qsizetype next = index + 1;
    while (next < lines.size() && lines.at(next).trimmed().isEmpty()) ++next;
    return next < lines.size() && lines.at(next).trimmed().startsWith(QStringLiteral("URL:"));
}

ExaBlock parseExaBlock(const QStringList &lines) {
    ExaBlock block;
    QStringList bodyLines;
    bool inBody = false;
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (!inBody) {
            if (trimmed.startsWith(QStringLiteral("Title:"))) {
                block.title = trimmed.mid(6).trimmed();
                continue;
            }
            if (trimmed.startsWith(QStringLiteral("URL:"))) {
                block.url = trimmed.mid(4).trimmed();
                continue;
            }
            if (trimmed.startsWith(QStringLiteral("Published:"))) {
                block.published = trimmed.mid(10).trimmed();
                continue;
            }
            if (trimmed.startsWith(QStringLiteral("Author:"))) continue;
            if (trimmed.startsWith(QStringLiteral("# ")) && block.title.isEmpty()) {
                block.title = trimmed.mid(2).trimmed();
                continue;
            }
            if (trimmed == QStringLiteral("Highlights:") ||
                trimmed == QStringLiteral("Content:") || trimmed == QStringLiteral("Text:")) {
                inBody = true;
                continue;
            }
            if (trimmed.isEmpty()) {
                if (!block.url.isEmpty() || !block.title.isEmpty()) inBody = true;
                continue;
            }
            inBody = true;
        }
        bodyLines.append(line);
    }
    block.body = bodyLines.join(QLatin1Char('\n')).trimmed();
    return block;
}

QList<ExaBlock> splitExaBlocks(const QString &text) {
    QList<ExaBlock> blocks;
    const QStringList lines = text.split(QLatin1Char('\n'));
    QStringList current;
    auto flush = [&]() {
        if (current.isEmpty()) return;
        const ExaBlock block = parseExaBlock(current);
        if (!block.url.isEmpty() || !block.title.isEmpty() || !block.body.isEmpty()) {
            blocks.append(block);
        }
        current.clear();
    };
    for (qsizetype i = 0; i < lines.size(); ++i) {
        if (lines.at(i).trimmed() == QStringLiteral("---") && exaBlockStartsAfter(lines, i)) {
            flush();
            continue;
        }
        // 一次读多个网页时页与页之间没有分隔线，直接就是下一页的「# 标题」加「URL:」。
        if (lines.at(i).startsWith(QStringLiteral("# ")) && i + 1 < lines.size() &&
            lines.at(i + 1).startsWith(QStringLiteral("URL: http"))) {
            flush();
        }
        current.append(lines.at(i));
    }
    flush();
    return blocks;
}

QList<AgentWebSearch::Hit> hitsFromExaBlocks(const QString &text) {
    QList<AgentWebSearch::Hit> hits;
    for (const ExaBlock &block : splitExaBlocks(text)) {
        if (hits.size() >= kResultsPerSearch) break;
        QJsonValue dateValue;
        if (!block.published.isEmpty()) dateValue = QJsonValue(block.published);
        appendHit(&hits, block.title, block.url, block.body, dateValue, QString(),
                  kResultsPerSearch);
    }
    return hits;
}

QList<AgentWebSearch::Page> pagesFromExaBlocks(const QString &text, bool truncated) {
    QList<AgentWebSearch::Page> pages;
    for (const ExaBlock &block : splitExaBlocks(text)) {
        if (normalizeHttpUrl(block.url).isEmpty()) continue;
        const bool marker =
            block.body.contains(QStringLiteral("Call web_fetch_exa with this URL and offset=")) ||
            block.body.contains(QStringLiteral("Showing characters"));
        appendPage(&pages, block.url, block.title, block.body, block.published,
                   truncated || marker);
    }
    return pages;
}

bool explicitErrorDetail(const QJsonObject &object, QString *detail) {
    if (object.contains(QStringLiteral("success")) &&
        object.value(QStringLiteral("success")).isBool() &&
        !object.value(QStringLiteral("success")).toBool()) {
        if (detail) *detail = jsonErrorString(object);
        return true;
    }
    for (const char *key : {"error", "errorMessage", "error_msg", "ErrorMessage", "errorCode",
                            "detail"}) {
        const QJsonValue value = object.value(QLatin1String(key));
        if (value.isUndefined() || value.isNull()) continue;
        if (value.isString() && value.toString().trimmed().isEmpty()) continue;
        if (value.isObject() && value.toObject().isEmpty()) continue;
        if (value.isArray() && value.toArray().isEmpty()) continue;
        if (detail) *detail = jsonErrorString(object);
        return true;
    }
    if (object.contains(QStringLiteral("ResponseMetadata"))) {
        const QJsonObject metadata = object.value(QStringLiteral("ResponseMetadata")).toObject();
        const QJsonValue error = metadata.value(QStringLiteral("Error"));
        if (error.isObject() && !error.toObject().isEmpty()) {
            if (detail) *detail = messageFromValue(error);
            return true;
        }
    }
    return false;
}

QString errorCodeFromObject(const QJsonObject &object) {
    if (object.contains(QStringLiteral("ResponseMetadata"))) {
        const QJsonObject metadata = object.value(QStringLiteral("ResponseMetadata")).toObject();
        const QJsonObject error = metadata.value(QStringLiteral("Error")).toObject();
        QString code = valueScalar(error, "CodeN");
        if (code.isEmpty()) code = valueScalar(error, "Code");
        if (!code.isEmpty()) return code;
    }
    for (const char *key : {"code", "errorCode", "status"}) {
        const QString code = valueScalar(object, key);
        if (!code.isEmpty()) return code;
    }
    const QJsonObject error = object.value(QStringLiteral("error")).toObject();
    if (!error.isEmpty()) {
        for (const char *key : {"code", "Code", "type", "status"}) {
            const QString code = scalarText(error.value(QLatin1String(key)));
            if (!code.isEmpty()) return code;
        }
    }
    return QString();
}

// ---------------------------------------------------------------------------
// Exa
// ---------------------------------------------------------------------------

// 没有结果不算故障，按 exa-mcp-server 公开源码的原文判断：
// https://github.com/exa-labs/exa-mcp-server/blob/main/src/tools/webSearch.ts （3.7.0）
// `if (!response || !response.results || response.results.length === 0)` 时返回
// `No search results found. Please try a different query.`，不是 isError。
// 读网页“没有内容”的原文在 src/tools/webFetch.ts：
// `No content found for the provided URL(s).`（handler 里）与 `No content found.`（formatCrawlResults）。
const QString kExaNoResults =
    QStringLiteral("No search results found. Please try a different query.");
const QString kExaNoContent = QStringLiteral("No content found for the provided URL(s).");
const QString kExaNoContentShort = QStringLiteral("No content found.");

QString exaObjective(const QStringList &queries, const QString &goal) {
    const QString trimmedGoal = truncateText(goal, kExaObjectiveLimit);
    if (!trimmedGoal.isEmpty()) return trimmedGoal;
    return truncateText(firstQuery(queries, 0), kExaObjectiveLimit);
}

AgentWebSearch::Request searchRequestExa(const QStringList &queries, const QString &goal,
                                         const QString &key, const QUrl &) {
    const QString token = keyString(key);
    const QString query = firstQuery(queries, 0);
    if (token.isEmpty()) {
        const QJsonObject arguments{
            {QStringLiteral("query"), query},
            {QStringLiteral("numResults"), kResultsPerSearch},
            {QStringLiteral("objective"), exaObjective(queries, goal)},
        };
        return jsonPost(QStringLiteral("https://mcp.exa.ai/mcp?tools=web_search_exa,web_fetch_exa"),
                        mcpHeaders(), mcpToolsCall(QStringLiteral("web_search_exa"), arguments));
    }
    const QString trimmedGoal = truncateText(goal, kExaObjectiveLimit);
    QJsonValue highlights = QJsonValue(true);
    if (!trimmedGoal.isEmpty()) {
        highlights = QJsonObject{{QStringLiteral("query"), trimmedGoal}};
    }
    const QJsonObject body{
        {QStringLiteral("query"), query},
        {QStringLiteral("numResults"), kResultsPerSearch},
        {QStringLiteral("contents"), QJsonObject{{QStringLiteral("highlights"), highlights}}},
    };
    return jsonPost(QStringLiteral("https://api.exa.ai/search"),
                    headerAuth(QByteArrayLiteral("x-api-key"), token), body);
}

AgentWebSearch::SearchReply parseSearchExa(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    if (!withKey) {
        QString text;
        bool isError = false;
        bool hasResult = false;
        if (!extractMcpText(body, &text, &isError, &detail, withKey, &status, &hasResult)) {
            return searchFailure(status, detail);
        }
        if (isError) return searchFailure(status, text);
        // 先解析：网页正文里也可能出现「没有结果」这句话。
        QList<AgentWebSearch::Hit> hits = hitsFromExaBlocks(text);
        if (hits.isEmpty() && !text.contains(kExaNoResults)) {
            return searchFailure(AgentWebSearch::Status::Unavailable, text);
        }
        return searchOk(std::move(hits));
    }

    QJsonObject object;
    if (!parseJsonObject(body, &object)) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = joinStrings(item.value(QStringLiteral("highlights")));
        if (text.isEmpty()) text = cleanValue(valueString(item, "summary"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "text"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("publishedDate")), QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestExa(const QStringList &urls, const QString &goal,
                                       const QString &key) {
    const QString token = keyString(key);
    const QJsonArray urlArray = stringArray(urls);
    if (token.isEmpty()) {
        QJsonObject arguments{
            {QStringLiteral("urls"), urlArray},
            {QStringLiteral("maxCharacters"), kExaMaxCharacters},
        };
        const QString trimmedGoal = truncateText(goal, kExaObjectiveLimit);
        if (!trimmedGoal.isEmpty()) arguments.insert(QStringLiteral("query"), trimmedGoal);
        return jsonPost(QStringLiteral("https://mcp.exa.ai/mcp?tools=web_search_exa,web_fetch_exa"),
                        mcpHeaders(), mcpToolsCall(QStringLiteral("web_fetch_exa"), arguments));
    }
    QJsonObject body{{QStringLiteral("urls"), urlArray}};
    const QString trimmedGoal = truncateText(goal, kExaObjectiveLimit);
    if (!trimmedGoal.isEmpty()) {
        body.insert(QStringLiteral("highlights"),
                    QJsonObject{{QStringLiteral("query"), trimmedGoal},
                                {QStringLiteral("maxCharacters"), kExaMaxCharacters}});
    } else {
        body.insert(QStringLiteral("text"),
                    QJsonObject{{QStringLiteral("maxCharacters"), kExaMaxCharacters}});
    }
    return jsonPost(QStringLiteral("https://api.exa.ai/contents"),
                    headerAuth(QByteArrayLiteral("x-api-key"), token), body);
}

AgentWebSearch::ReadReply parseReadExa(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    if (!withKey) {
        QString text;
        bool isError = false;
        bool hasResult = false;
        if (!extractMcpText(body, &text, &isError, &detail, withKey, &status, &hasResult)) {
            return readFailure(status, detail);
        }
        if (isError) return readFailure(status, text);
        QList<AgentWebSearch::Page> pages = pagesFromExaBlocks(text, false);
        if (pages.isEmpty() && !text.contains(kExaNoContent) && text.trimmed() != kExaNoContentShort) {
            return readFailure(AgentWebSearch::Status::Unavailable, text);
        }
        return readOk(std::move(pages));
    }

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        const QJsonObject item = value.toObject();
        const QString url = valueString(item, "url");
        if (normalizeHttpUrl(url).isEmpty()) continue;
        QString text = joinStrings(item.value(QStringLiteral("highlights")));
        if (text.isEmpty()) text = cleanValue(valueString(item, "text"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "summary"));
        const bool truncated = text.size() >= kExaMaxCharacters;
        appendPage(&pages, url, valueString(item, "title"), text,
                   valueString(item, "publishedDate"), truncated);
    }
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// Parallel
// ---------------------------------------------------------------------------

QString parallelObjective(const QStringList &queries, const QString &goal, int limit) {
    const QString trimmedGoal = truncateText(goal, limit);
    if (!trimmedGoal.isEmpty()) return trimmedGoal;
    const QString query = firstQuery(queries, 0);
    const QString text = QStringLiteral("Answer the user's question accurately with current web "
                                        "sources: %1")
                             .arg(query);
    return limit > 0 ? truncateText(text, limit) : text.trimmed();
}

AgentWebSearch::Request searchRequestParallel(const QStringList &queries, const QString &goal,
                                              const QString &key, const QUrl &) {
    const QString token = keyString(key);
    const QJsonArray searchQueries = queryArray(queries, 0);
    if (token.isEmpty()) {
        const QJsonObject arguments{
            {QStringLiteral("objective"), parallelObjective(queries, goal, 0)},
            {QStringLiteral("search_queries"), searchQueries},
        };
        return jsonPost(QStringLiteral("https://mcp.parallel.ai/mcp"), mcpHeaders(),
                        mcpToolsCall(QStringLiteral("web_search"), arguments));
    }
    const int queryCount = std::max(1, static_cast<int>(searchQueries.size()));
    const int maxResults = std::min(kMultiQueryResults, kResultsPerSearch * queryCount);
    QJsonObject body{
        {QStringLiteral("search_queries"), searchQueries},
        {QStringLiteral("advanced_settings"),
         QJsonObject{{QStringLiteral("max_results"), maxResults}}},
    };
    const QString trimmedGoal = truncateText(goal, 0);
    if (!trimmedGoal.isEmpty()) body.insert(QStringLiteral("objective"), trimmedGoal);
    return jsonPost(QStringLiteral("https://api.parallel.ai/v1/search"),
                    headerAuth(QByteArrayLiteral("x-api-key"), token), body);
}

AgentWebSearch::SearchReply parseParallelResultsObject(const QJsonObject &object, bool withKey) {
    QString detail;
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kMultiQueryResults) break;
        const QJsonObject item = value.toObject();
        QString text = joinStrings(item.value(QStringLiteral("excerpts")));
        if (text.isEmpty()) text = cleanValue(valueString(item, "full_content"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("publish_date")), QString(), kMultiQueryResults);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::SearchReply parseSearchParallel(bool withKey, int httpStatus,
                                                const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    if (!withKey) {
        QString text;
        bool isError = false;
        bool hasResult = false;
        if (!extractMcpText(body, &text, &isError, &detail, withKey, &status, &hasResult)) {
            return searchFailure(status, detail);
        }
        if (isError) return searchFailure(classifyBusinessError(QString(), text, withKey), text);
        QJsonObject object;
        if (!parseJsonObject(text.toUtf8(), &object)) {
            return searchFailure(AgentWebSearch::Status::Unavailable, text);
        }
        return parseParallelResultsObject(object, withKey);
    }
    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    return parseParallelResultsObject(object, withKey);
}

AgentWebSearch::Request readRequestParallel(const QStringList &urls, const QString &goal,
                                            const QString &key) {
    const QString token = keyString(key);
    const QJsonArray urlArray = stringArray(urls);
    if (token.isEmpty()) {
        QJsonObject arguments{{QStringLiteral("urls"), urlArray}};
        const QString objective = truncateText(goal, 200);
        if (!objective.isEmpty()) arguments.insert(QStringLiteral("objective"), objective);
        return jsonPost(QStringLiteral("https://mcp.parallel.ai/mcp"), mcpHeaders(),
                        mcpToolsCall(QStringLiteral("web_fetch"), arguments));
    }
    QJsonObject body{{QStringLiteral("urls"), urlArray}};
    const QString objective = truncateText(goal, 200);
    if (!objective.isEmpty()) body.insert(QStringLiteral("objective"), objective);
    return jsonPost(QStringLiteral("https://api.parallel.ai/v1/extract"),
                    headerAuth(QByteArrayLiteral("x-api-key"), token), body);
}

AgentWebSearch::ReadReply parseParallelReadObject(const QJsonObject &object, bool withKey) {
    QString detail;
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        const QJsonObject item = value.toObject();
        const QString url = valueString(item, "url");
        if (normalizeHttpUrl(url).isEmpty()) continue;
        QString text = joinStrings(item.value(QStringLiteral("excerpts")));
        if (text.isEmpty()) text = cleanValue(valueString(item, "full_content"));
        appendPage(&pages, url, valueString(item, "title"), text,
                   valueString(item, "publish_date"), false);
    }
    if (pages.isEmpty()) {
        const QJsonArray errors = object.value(QStringLiteral("errors")).toArray();
        if (!errors.isEmpty()) {
            QString errorText;
            for (const QJsonValue &value : errors) {
                const QJsonObject error = value.toObject();
                errorText = cleanValue(valueString(error, "content"));
                if (errorText.isEmpty()) errorText = cleanValue(valueString(error, "error_type"));
                if (!errorText.isEmpty()) break;
            }
            return readFailure(AgentWebSearch::Status::Unavailable, errorText);
        }
        if (object.value(QStringLiteral("results")).toArray().isEmpty()) {
            return readOk({});
        }
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    return readOk(std::move(pages));
}

AgentWebSearch::ReadReply parseReadParallel(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    if (!withKey) {
        QString text;
        bool isError = false;
        bool hasResult = false;
        if (!extractMcpText(body, &text, &isError, &detail, withKey, &status, &hasResult)) {
            return readFailure(status, detail);
        }
        if (isError) return readFailure(classifyBusinessError(QString(), text, withKey), text);
        QJsonObject object;
        if (!parseJsonObject(text.toUtf8(), &object)) {
            return readFailure(AgentWebSearch::Status::Unavailable, text);
        }
        return parseParallelReadObject(object, withKey);
    }
    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    return parseParallelReadObject(object, withKey);
}

// ---------------------------------------------------------------------------
// Firecrawl
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestFirecrawl(const QStringList &queries, const QString &,
                                               const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 500)},
        {QStringLiteral("limit"), kResultsPerSearch},
        {QStringLiteral("highlights"),
         QJsonObject{{QStringLiteral("maxCharacters"), kFirecrawlHighlightLimit}}},
    };
    return jsonPost(QStringLiteral("https://api.firecrawl.dev/v2/search"), bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchFirecrawl(bool withKey, int httpStatus,
                                                 const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    const QJsonObject data = object.value(QStringLiteral("data")).toObject();
    if (data.isEmpty() || !data.value(QStringLiteral("web")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : data.value(QStringLiteral("web")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "description"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "markdown"));
        QJsonValue dateValue;
        if (!item.value(QStringLiteral("date")).isUndefined()) {
            dateValue = item.value(QStringLiteral("date"));
        }
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text, dateValue,
                  QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestFirecrawl(const QStringList &urls, const QString &,
                                            const QString &key) {
    const QJsonObject body{
        {QStringLiteral("url"), firstUrl(urls)},
        {QStringLiteral("formats"), QJsonArray{QStringLiteral("markdown")}},
    };
    return jsonPost(QStringLiteral("https://api.firecrawl.dev/v2/scrape"), bearerAuth(key), body);
}

AgentWebSearch::ReadReply parseReadFirecrawl(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    const QJsonObject data = object.value(QStringLiteral("data")).toObject();
    if (data.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    QString text = cleanValue(valueString(data, "markdown"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "summary"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "text"));
    const QJsonObject metadata = data.value(QStringLiteral("metadata")).toObject();
    QString title = valueString(metadata, "title");
    if (title.isEmpty()) title = valueString(data, "title");
    QString url = valueString(metadata, "sourceURL");
    if (url.isEmpty()) url = valueString(metadata, "url");
    if (url.isEmpty()) url = valueString(data, "url");
    if (!url.isEmpty() && normalizeHttpUrl(url).isEmpty()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QString date = valueString(metadata, "publishedTime");
    if (date.isEmpty()) date = valueString(metadata, "publishedDate");
    if (date.isEmpty()) date = valueString(data, "publishedTime");
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, url, title, text, date, text.size() >= kReadTextLimit);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// Tavily
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestTavily(const QStringList &queries, const QString &,
                                            const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 0)},
        {QStringLiteral("max_results"), kResultsPerSearch},
        {QStringLiteral("include_raw_content"), true},
        {QStringLiteral("include_published_date"), true},
    };
    return jsonPost(QStringLiteral("https://api.tavily.com/search"), bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchTavily(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "raw_content"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("published_date")), QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestTavily(const QStringList &urls, const QString &goal,
                                          const QString &key) {
    QJsonObject body{
        {QStringLiteral("urls"), stringArray(urls)},
        {QStringLiteral("include_published_date"), true},
    };
    const QString trimmedGoal = truncateText(goal, 0);
    if (!trimmedGoal.isEmpty()) {
        body.insert(QStringLiteral("query"), trimmedGoal);
        body.insert(QStringLiteral("chunks_per_source"), 3);
    }
    return jsonPost(QStringLiteral("https://api.tavily.com/extract"), bearerAuth(key), body);
}

AgentWebSearch::ReadReply parseReadTavily(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "raw_content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "content"));
        appendPage(&pages, valueString(item, "url"), valueString(item, "title"), text,
                   valueString(item, "published_date"), false);
    }
    if (pages.isEmpty()) {
        const QJsonArray failed = object.value(QStringLiteral("failed_results")).toArray();
        if (!failed.isEmpty()) {
            const QJsonObject first = failed.at(0).toObject();
            QString errorText = valueString(first, "error");
            if (errorText.isEmpty()) errorText = valueString(first, "url");
            return readFailure(AgentWebSearch::Status::Unavailable, errorText);
        }
        if (object.value(QStringLiteral("results")).toArray().isEmpty()) return readOk({});
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// Brave
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestBrave(const QStringList &queries, const QString &,
                                           const QString &key, const QUrl &) {
    QUrl url(QStringLiteral("https://api.search.brave.com/res/v1/web/search"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("q"), firstQuery(queries, 600));
    query.addQueryItem(QStringLiteral("count"), QString::number(kResultsPerSearch));
    query.addQueryItem(QStringLiteral("extra_snippets"), QStringLiteral("true"));
    query.addQueryItem(QStringLiteral("text_decorations"), QStringLiteral("false"));
    url.setQuery(query);
    AgentWebSearch::Request request;
    request.method = QByteArrayLiteral("GET");
    request.url = url;
    request.headers = headerAuth(QByteArrayLiteral("X-Subscription-Token"), key);
    return request;
}

AgentWebSearch::SearchReply parseSearchBrave(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    const QJsonObject web = object.value(QStringLiteral("web")).toObject();
    if (web.isEmpty() || !web.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : web.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QStringList parts;
        const QString description = cleanValue(valueString(item, "description"));
        if (!description.isEmpty()) parts.append(description);
        const QString extra = joinStrings(item.value(QStringLiteral("extra_snippets")),
                                          QStringLiteral("\n\n"));
        if (!extra.isEmpty()) parts.append(extra);
        QString site;
        const QJsonValue profile = item.value(QStringLiteral("profile"));
        if (profile.isObject()) site = valueString(profile.toObject(), "name");
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"),
                  parts.join(QStringLiteral("\n\n")), item.value(QStringLiteral("page_age")), site, kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

// ---------------------------------------------------------------------------
// Serper
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestSerper(const QStringList &queries, const QString &,
                                            const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("q"), firstQuery(queries, 0)},
        {QStringLiteral("num"), kResultsPerSearch},
    };
    return jsonPost(QStringLiteral("https://google.serper.dev/search"),
                    headerAuth(QByteArrayLiteral("X-API-KEY"), key), body);
}

AgentWebSearch::SearchReply parseSearchSerper(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("organic")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("organic")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        appendHit(&hits, valueString(item, "title"), valueString(item, "link"),
                  valueString(item, "snippet"), item.value(QStringLiteral("date")), QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestSerper(const QStringList &urls, const QString &,
                                          const QString &key) {
    const QJsonObject body{{QStringLiteral("url"), firstUrl(urls)}};
    return jsonPost(QStringLiteral("https://scrape.serper.dev"),
                    headerAuth(QByteArrayLiteral("X-API-KEY"), key), body);
}

AgentWebSearch::ReadReply parseReadSerper(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    const QJsonObject data = object.value(QStringLiteral("data")).isObject()
                                 ? object.value(QStringLiteral("data")).toObject()
                                 : object;
    QString text = cleanValue(valueString(data, "markdown"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "text"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "content"));
    const QJsonObject metadata = data.value(QStringLiteral("metadata")).toObject();
    QString title = valueString(data, "title");
    if (title.isEmpty()) title = valueString(metadata, "title");
    QString url = valueString(data, "url");
    if (url.isEmpty()) url = valueString(metadata, "sourceURL");
    if (url.isEmpty()) url = valueString(metadata, "url");
    if (!url.isEmpty() && normalizeHttpUrl(url).isEmpty()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QString date = valueString(data, "publishedTime");
    if (date.isEmpty()) date = valueString(data, "date");
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, url, title, text, date, text.size() >= kReadTextLimit);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// Jina
// ---------------------------------------------------------------------------

bool jinaEnvelopeError(const QJsonObject &object, bool withKey,
                       AgentWebSearch::Status *statusOut, QString *detailOut) {
    const QString codeText = valueScalar(object, "code");
    const QString statusText = valueScalar(object, "status");
    bool codeOk = codeText.isEmpty() || codeText == QStringLiteral("200") ||
                  codeText == QStringLiteral("0");
    bool statusOk = statusText.isEmpty() || statusText == QStringLiteral("20000") ||
                    statusText == QStringLiteral("0");
    if (codeOk && statusOk) return false;
    QString detail = jsonErrorString(object);
    if (detail.isEmpty()) detail = cleanDetail(QString::fromUtf8(object.value(QStringLiteral("message")).toString().toUtf8()));
    if (statusOut) {
        *statusOut = classifyBusinessError(codeText.isEmpty() ? statusText : codeText, detail,
                                           withKey);
    }
    if (detailOut) *detailOut = detail;
    return true;
}

AgentWebSearch::Request searchRequestJina(const QStringList &queries, const QString &,
                                          const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("q"), firstQuery(queries, 0)},
        {QStringLiteral("num"), kResultsPerSearch},
    };
    return jsonPost(QStringLiteral("https://s.jina.ai/search"), bearerAuth(key), body,
                    QByteArrayLiteral("application/json"));
}

AgentWebSearch::SearchReply parseSearchJina(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (jinaEnvelopeError(object, withKey, &status, &detail)) return searchFailure(status, detail);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("data")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("data")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "text"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "description"));
        QString link = valueString(item, "url");
        if (link.isEmpty()) link = valueString(item, "finalUrl");
        appendHit(&hits, valueString(item, "title"), link, text,
                  item.value(QStringLiteral("publishedTime")), QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestJina(const QStringList &urls, const QString &,
                                        const QString &key) {
    const QJsonObject body{{QStringLiteral("url"), firstUrl(urls)}};
    return jsonPost(QStringLiteral("https://r.jina.ai/"), bearerAuth(key), body,
                    QByteArrayLiteral("application/json"));
}

AgentWebSearch::ReadReply parseReadJina(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (jinaEnvelopeError(object, withKey, &status, &detail)) return readFailure(status, detail);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    const QJsonValue dataValue = object.value(QStringLiteral("data"));
    if (!dataValue.isObject()) return readFailure(AgentWebSearch::Status::Unavailable);
    const QJsonObject data = dataValue.toObject();
    QString text = cleanValue(valueString(data, "content"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "text"));
    QString link = valueString(data, "url");
    if (link.isEmpty()) link = valueString(data, "finalUrl");
    if (!link.isEmpty() && normalizeHttpUrl(link).isEmpty()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, link, valueString(data, "title"), text, valueString(data, "publishedTime"),
               false);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// 博查
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestBocha(const QStringList &queries, const QString &,
                                           const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 0)},
        {QStringLiteral("count"), kResultsPerSearch},
        {QStringLiteral("summary"), true},
    };
    return jsonPost(QStringLiteral("https://api.bocha.cn/v1/web-search"), bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchBocha(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    const QString codeText = valueScalar(object, "code");
    if (!codeText.isEmpty() && codeText != QStringLiteral("200") &&
        codeText != QStringLiteral("0")) {
        const QString errorDetail = jsonErrorString(object);
        return searchFailure(classifyBusinessError(codeText, errorDetail, withKey), errorDetail);
    }
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    const QJsonObject data = object.value(QStringLiteral("data")).toObject();
    const QJsonObject webPages = data.value(QStringLiteral("webPages")).toObject();
    if (!webPages.value(QStringLiteral("value")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : webPages.value(QStringLiteral("value")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "summary"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "snippet"));
        appendHit(&hits, valueString(item, "name"), valueString(item, "url"), text,
                  item.value(QStringLiteral("datePublished")), valueString(item, "siteName"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

// ---------------------------------------------------------------------------
// 智谱
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestZhipu(const QStringList &queries, const QString &,
                                           const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("search_query"), firstQuery(queries, 70)},
        {QStringLiteral("search_engine"), QStringLiteral("search_std")},
        {QStringLiteral("search_intent"), false},
        {QStringLiteral("count"), kResultsPerSearch},
        {QStringLiteral("content_size"), QStringLiteral("high")},
    };
    return jsonPost(QStringLiteral("https://open.bigmodel.cn/api/paas/v4/web_search"),
                    bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchZhipu(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("search_result")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("search_result")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        appendHit(&hits, valueString(item, "title"), valueString(item, "link"),
                  valueString(item, "content"), item.value(QStringLiteral("publish_date")),
                  valueString(item, "media"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

// ---------------------------------------------------------------------------
// 百度千帆
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestQianfan(const QStringList &queries, const QString &,
                                             const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("messages"),
         QJsonArray{QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                {QStringLiteral("content"), firstQuery(queries, 72)}}}},
        {QStringLiteral("search_source"), QStringLiteral("baidu_search_v2")},
        {QStringLiteral("resource_type_filter"),
         QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("web")},
                                {QStringLiteral("top_k"), kResultsPerSearch}}}},
        {QStringLiteral("chunks_per_doc"), 3},
    };
    return jsonPost(QStringLiteral("https://qianfan.baidubce.com/v2/ai_search/web_search"),
                    bearerAuth(key), body);
}

bool qianfanBusinessError(const QJsonObject &object, bool withKey,
                          AgentWebSearch::Status *statusOut, QString *detailOut) {
    const QString codeText = valueScalar(object, "code");
    const bool codeError = !codeText.isEmpty() && codeText != QStringLiteral("0") &&
                           codeText != QStringLiteral("200");
    if (!codeError) return false;
    QString detail = jsonErrorString(object);
    if (statusOut) *statusOut = classifyBusinessError(codeText, detail, withKey);
    if (detailOut) *detailOut = detail;
    return true;
}

AgentWebSearch::SearchReply parseSearchQianfan(bool withKey, int httpStatus,
                                               const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (qianfanBusinessError(object, withKey, &status, &detail)) return searchFailure(status, detail);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("references")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("references")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "snippet"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("date")), valueString(item, "website"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestQianfan(const QStringList &urls, const QString &goal,
                                           const QString &key) {
    QJsonObject body{
        {QStringLiteral("urls"), QJsonArray{firstUrl(urls)}},
        {QStringLiteral("content"),
         QJsonObject{{QStringLiteral("format"), QStringLiteral("text")},
                     {QStringLiteral("max_characters"), QString::number(kReadTextLimit)}}},
    };
    const QString trimmedGoal = truncateText(goal, 0);
    if (!trimmedGoal.isEmpty()) {
        body.insert(QStringLiteral("highlights"),
                    QJsonObject{{QStringLiteral("query"), trimmedGoal},
                                {QStringLiteral("max_characters"), kReadTextLimit}});
    }
    return jsonPost(QStringLiteral("https://qianfan.baidubce.com/v2/ai_search/web_fetch"),
                    bearerAuth(key), body);
}

AgentWebSearch::ReadReply parseReadQianfan(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (qianfanBusinessError(object, withKey, &status, &detail)) return readFailure(status, detail);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        const QJsonObject item = value.toObject();
        QString text = joinStrings(item.value(QStringLiteral("highlights")));
        if (text.isEmpty()) text = cleanValue(valueString(item, "content"));
        appendPage(&pages, valueString(item, "url"), valueString(item, "title"), text,
                   valueString(item, "published_date"), false);
    }
    if (pages.isEmpty()) {
        const QJsonArray failed = object.value(QStringLiteral("failed_results")).toArray();
        if (!failed.isEmpty()) {
            const QJsonObject first = failed.at(0).toObject();
            QString errorText = valueString(first, "error");
            if (errorText.isEmpty()) errorText = valueString(first, "url");
            return readFailure(AgentWebSearch::Status::Unavailable, errorText);
        }
        if (object.value(QStringLiteral("results")).toArray().isEmpty()) return readOk({});
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// 阿里云 IQS
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestAliyun(const QStringList &queries, const QString &,
                                            const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 500)},
        {QStringLiteral("engineType"), QStringLiteral("CNAuto")},
        {QStringLiteral("contents"), QJsonObject{{QStringLiteral("mainText"), true},
                                                 {QStringLiteral("markdownText"), false},
                                                 {QStringLiteral("summary"), false}}},
        {QStringLiteral("advancedParams"),
         QJsonObject{{QStringLiteral("numResults"), kResultsPerSearch}}},
    };
    return jsonPost(QStringLiteral("https://cloud-iqs.aliyuncs.com/search/unified"), bearerAuth(key),
                    body);
}

bool aliyunBusinessError(const QJsonObject &object, bool withKey,
                         AgentWebSearch::Status *statusOut, QString *detailOut) {
    const QString code = valueString(object, "errorCode");
    const QString message = valueString(object, "errorMessage");
    if (code.isEmpty() && message.isEmpty()) return false;
    if (statusOut) *statusOut = classifyBusinessError(code, message, withKey);
    if (detailOut) *detailOut = message;
    return true;
}

AgentWebSearch::SearchReply parseSearchAliyun(bool withKey, int httpStatus,
                                              const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (aliyunBusinessError(object, withKey, &status, &detail)) return searchFailure(status, detail);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("pageItems")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("pageItems")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "mainText"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "markdownText"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "snippet"));
        QJsonValue dateValue = item.value(QStringLiteral("publishedTime"));
        if (dateValue.isUndefined() || dateValue.isNull()) {
            dateValue = item.value(QStringLiteral("publishedDate"));
        }
        appendHit(&hits, valueString(item, "title"), valueString(item, "link"), text, dateValue,
                  valueString(item, "hostname"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestAliyun(const QStringList &urls, const QString &,
                                          const QString &key) {
    const QJsonObject body{
        {QStringLiteral("url"), firstUrl(urls)},
        {QStringLiteral("formats"), QJsonArray{QStringLiteral("markdown")}},
    };
    return jsonPost(QStringLiteral("https://cloud-iqs.aliyuncs.com/readpage/basic"), bearerAuth(key),
                    body);
}

AgentWebSearch::ReadReply parseReadAliyun(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (aliyunBusinessError(object, withKey, &status, &detail)) return readFailure(status, detail);
    const QJsonObject data = object.value(QStringLiteral("data")).toObject();
    if (data.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    const int statusCode = data.value(QStringLiteral("statusCode")).toInt(200);
    if (statusCode >= 400) {
        return readFailure(AgentWebSearch::Status::Unavailable,
                           valueString(data, "errorMessage"));
    }
    QString text = cleanValue(valueString(data, "markdown"));
    if (text.isEmpty()) text = cleanValue(valueString(data, "text"));
    QString url = valueString(data, "url");
    if (url.isEmpty()) url = valueString(data, "finalUrl");
    if (!url.isEmpty() && normalizeHttpUrl(url).isEmpty()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QString date = valueString(data, "publishedTime");
    if (date.isEmpty()) date = valueString(data, "publishTime");
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, url, valueString(data, "title"), text, date, false);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// 腾讯云 TokenHub
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestTencent(const QStringList &queries, const QString &,
                                             const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 128)},
        {QStringLiteral("count"), kResultsPerSearch},
        {QStringLiteral("need_content"), true},
    };
    return jsonPost(QStringLiteral("https://tokenhub.tencentmaas.com/v1/tools/search"),
                    bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchTencent(bool withKey, int httpStatus,
                                               const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "summary"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "snippet"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("date")), valueString(item, "site_name"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestTencent(const QStringList &urls, const QString &,
                                           const QString &key) {
    const QJsonObject body{{QStringLiteral("url"), firstUrl(urls)}};
    return jsonPost(QStringLiteral("https://tokenhub.tencentmaas.com/v1/tools/fetch"),
                    bearerAuth(key), body);
}

AgentWebSearch::ReadReply parseReadTencent(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("content")).isString()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, QString(), valueString(object, "title"), valueString(object, "content"),
               QString(), false);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// 火山引擎
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestVolcengine(const QStringList &queries, const QString &,
                                                const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("Query"), firstQuery(queries, 100)},
        {QStringLiteral("SearchType"), QStringLiteral("web")},
        {QStringLiteral("Count"), kResultsPerSearch},
        {QStringLiteral("Filter"), QJsonObject{{QStringLiteral("NeedContent"), true}}},
        {QStringLiteral("ContentFormats"), QStringLiteral("markdown")},
    };
    return jsonPost(QStringLiteral("https://open.feedcoopapi.com/search_api/web_search"),
                    bearerAuth(key), body);
}

AgentWebSearch::SearchReply parseSearchVolcengine(bool withKey, int httpStatus,
                                                  const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    const QJsonObject result = object.value(QStringLiteral("Result")).toObject();
    if (result.isEmpty() || !result.value(QStringLiteral("WebResults")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : result.value(QStringLiteral("WebResults")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "Summary"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "Content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "Snippet"));
        appendHit(&hits, valueString(item, "Title"), valueString(item, "Url"), text,
                  item.value(QStringLiteral("PublishTime")), valueString(item, "SiteName"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestVolcengine(const QStringList &urls, const QString &,
                                              const QString &key) {
    const QJsonObject body{{QStringLiteral("Url"), firstUrl(urls)}};
    return jsonPost(QStringLiteral("https://open.feedcoopapi.com/search_api/fetch"),
                    bearerAuth(key), body);
}

AgentWebSearch::ReadReply parseReadVolcengine(bool withKey, int httpStatus,
                                              const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    const QJsonObject result = object.value(QStringLiteral("Result")).toObject();
    const QJsonObject data = result.value(QStringLiteral("Data")).toObject();
    if (data.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    const int statusCode = data.value(QStringLiteral("StatusCode")).toInt(200);
    if (statusCode >= 400) return readFailure(AgentWebSearch::Status::Unavailable);
    QString url = valueString(data, "RedirectedUrl");
    if (url.isEmpty()) url = valueString(data, "Url");
    if (!url.isEmpty() && normalizeHttpUrl(url).isEmpty()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    const QString dateText = normalizeDateValue(data.value(QStringLiteral("PublishTime")));
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, url, valueString(data, "Title"), valueString(data, "ContentText"), dateText,
               false);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// DeepSeek
// ---------------------------------------------------------------------------

AgentWebSearch::Request searchRequestDeepseek(const QStringList &queries, const QString &,
                                              const QString &key, const QUrl &) {
    const QJsonObject body{
        {QStringLiteral("query"), firstQuery(queries, 10000)},
        {QStringLiteral("count"), kResultsPerSearch},
        {QStringLiteral("need_content"), true},
    };
    return jsonPost(QStringLiteral("https://api.deepseek.com/v1/tools/search"), bearerAuth(key),
                    body);
}

AgentWebSearch::SearchReply parseSearchDeepseek(bool withKey, int httpStatus,
                                                const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        QString text = cleanValue(valueString(item, "summary"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "content"));
        if (text.isEmpty()) text = cleanValue(valueString(item, "snippet"));
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"), text,
                  item.value(QStringLiteral("date")), valueString(item, "site_name"), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

AgentWebSearch::Request readRequestDeepseek(const QStringList &urls, const QString &,
                                            const QString &key) {
    const QJsonObject body{{QStringLiteral("url"), firstUrl(urls)}};
    return jsonPost(QStringLiteral("https://api.deepseek.com/v1/tools/fetch"), bearerAuth(key),
                    body);
}

AgentWebSearch::ReadReply parseReadDeepseek(bool withKey, int httpStatus, const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return readFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return readFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return readFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                           detail);
    }
    if (!object.value(QStringLiteral("content")).isString()) {
        return readFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Page> pages;
    appendPage(&pages, QString(), valueString(object, "title"), valueString(object, "content"),
               QString(), false);
    if (pages.isEmpty()) return readFailure(AgentWebSearch::Status::Unavailable);
    return readOk(std::move(pages));
}

// ---------------------------------------------------------------------------
// SearXNG（自建）
// ---------------------------------------------------------------------------

QUrl searxngSearchUrl(const QUrl &endpoint, const QString &query) {
    if (!endpoint.isValid() || endpoint.scheme().isEmpty() || endpoint.host().isEmpty()) {
        return QUrl();
    }
    QUrl url = endpoint;
    QString path = url.path();
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    if (!path.endsWith(QStringLiteral("/search"))) path += QStringLiteral("/search");
    url.setPath(path);
    QUrlQuery params;
    params.addQueryItem(QStringLiteral("q"), query);
    params.addQueryItem(QStringLiteral("format"), QStringLiteral("json"));
    url.setQuery(params);
    url.setFragment(QString());
    return url;
}

AgentWebSearch::Request searchRequestSearxng(const QStringList &queries, const QString &,
                                             const QString &, const QUrl &endpoint) {
    AgentWebSearch::Request request;
    request.method = QByteArrayLiteral("GET");
    request.url = searxngSearchUrl(endpoint, firstQuery(queries, 0));
    appendHeader(&request.headers, QByteArrayLiteral("Accept"), QByteArrayLiteral("application/json"));
    return request;
}

AgentWebSearch::SearchReply parseSearchSearxng(bool withKey, int httpStatus,
                                               const QByteArray &body) {
    AgentWebSearch::Status status;
    QString detail;
    if (httpFailure(httpStatus, withKey, body, &status, &detail)) return searchFailure(status, detail);

    QJsonObject object;
    if (!parseJsonObject(body, &object)) return searchFailure(AgentWebSearch::Status::Unavailable);
    if (explicitErrorDetail(object, &detail)) {
        return searchFailure(classifyBusinessError(errorCodeFromObject(object), detail, withKey),
                             detail);
    }
    if (!object.value(QStringLiteral("results")).isArray()) {
        return searchFailure(AgentWebSearch::Status::Unavailable);
    }
    QList<AgentWebSearch::Hit> hits;
    for (const QJsonValue &value : object.value(QStringLiteral("results")).toArray()) {
        if (hits.size() >= kResultsPerSearch) break;
        const QJsonObject item = value.toObject();
        appendHit(&hits, valueString(item, "title"), valueString(item, "url"),
                  valueString(item, "content"), item.value(QStringLiteral("publishedDate")),
                  QString(), kResultsPerSearch);
    }
    return searchOk(std::move(hits));
}

// ---------------------------------------------------------------------------
// 表：加一家只加这里一行
// ---------------------------------------------------------------------------

struct TableRow {
    AgentWebSearch::Provider info;
    AgentWebSearch::Request (*searchRequest)(const QStringList &, const QString &, const QString &,
                                             const QUrl &) = nullptr;
    AgentWebSearch::SearchReply (*parseSearch)(bool, int, const QByteArray &) = nullptr;
    AgentWebSearch::Request (*readRequest)(const QStringList &, const QString &,
                                           const QString &) = nullptr;
    AgentWebSearch::ReadReply (*parseRead)(bool, int, const QByteArray &) = nullptr;
};

QList<TableRow> buildTable() {
    using AgentWebSearch::KeyMode;
    using AgentWebSearch::Provider;
    QList<TableRow> table;

    auto row = [&table](Provider info, auto searchReq, auto parseSearch, auto readReq,
                        auto parseRead) {
        TableRow entry;
        entry.info = std::move(info);
        entry.searchRequest = searchReq;
        entry.parseSearch = parseSearch;
        entry.readRequest = readReq;
        entry.parseRead = parseRead;
        table.append(entry);
    };

    {
        Provider p;
        p.id = QStringLiteral("exa");
        p.name = QStringLiteral("Exa");
        p.keyMode = KeyMode::Optional;
        p.keyUrl = QStringLiteral("https://dashboard.exa.ai/api-keys");
        p.canRead = true;
        p.multiQuery = false;
        p.multiRead = true;
        row(std::move(p), &searchRequestExa, &parseSearchExa, &readRequestExa, &parseReadExa);
    }
    {
        Provider p;
        p.id = QStringLiteral("parallel");
        p.name = QStringLiteral("Parallel");
        p.keyMode = KeyMode::Optional;
        p.keyUrl = QStringLiteral("https://platform.parallel.ai");
        p.canRead = true;
        p.multiQuery = true;
        p.multiRead = true;
        p.unreadableHosts = QStringList{QStringLiteral("mcmod.cn")};
        row(std::move(p), &searchRequestParallel, &parseSearchParallel, &readRequestParallel,
            &parseReadParallel);
    }
    {
        Provider p;
        p.id = QStringLiteral("firecrawl");
        p.name = QStringLiteral("Firecrawl");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://www.firecrawl.dev/app/api-keys");
        p.canRead = true;
        row(std::move(p), &searchRequestFirecrawl, &parseSearchFirecrawl, &readRequestFirecrawl,
            &parseReadFirecrawl);
    }
    {
        Provider p;
        p.id = QStringLiteral("tavily");
        p.name = QStringLiteral("Tavily");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://app.tavily.com");
        p.canRead = true;
        p.multiRead = true;
        row(std::move(p), &searchRequestTavily, &parseSearchTavily, &readRequestTavily,
            &parseReadTavily);
    }
    {
        Provider p;
        p.id = QStringLiteral("brave");
        p.name = QStringLiteral("Brave");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://api-dashboard.search.brave.com/app/keys");
        p.canRead = false;
        row(std::move(p), &searchRequestBrave, &parseSearchBrave, nullptr, nullptr);
    }
    {
        Provider p;
        p.id = QStringLiteral("serper");
        p.name = QStringLiteral("Serper");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://serper.dev/signup");
        p.canRead = true;
        row(std::move(p), &searchRequestSerper, &parseSearchSerper, &readRequestSerper,
            &parseReadSerper);
    }
    {
        Provider p;
        p.id = QStringLiteral("jina");
        p.name = QStringLiteral("Jina");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://jina.ai/api-key/");
        p.canRead = true;
        row(std::move(p), &searchRequestJina, &parseSearchJina, &readRequestJina, &parseReadJina);
    }
    {
        Provider p;
        p.id = QStringLiteral("bocha");
        p.name = QCoreApplication::translate("AgentWebSearch", "博查");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://open.bochaai.com/api-keys");
        p.canRead = false;
        row(std::move(p), &searchRequestBocha, &parseSearchBocha, nullptr, nullptr);
    }
    {
        Provider p;
        p.id = QStringLiteral("zhipu");
        p.name = QCoreApplication::translate("AgentWebSearch", "智谱");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://bigmodel.cn/usercenter/proj-mgmt/apikeys");
        p.canRead = false;
        row(std::move(p), &searchRequestZhipu, &parseSearchZhipu, nullptr, nullptr);
    }
    {
        Provider p;
        p.id = QStringLiteral("qianfan");
        p.name = QCoreApplication::translate("AgentWebSearch", "百度千帆");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://console.bce.baidu.com/iam/#/iam/apikey/list");
        p.canRead = true;
        row(std::move(p), &searchRequestQianfan, &parseSearchQianfan, &readRequestQianfan,
            &parseReadQianfan);
    }
    {
        Provider p;
        p.id = QStringLiteral("aliyun");
        p.name = QCoreApplication::translate("AgentWebSearch", "阿里云 IQS");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://aisearch.aliyun.com/api-keys");
        p.canRead = true;
        row(std::move(p), &searchRequestAliyun, &parseSearchAliyun, &readRequestAliyun,
            &parseReadAliyun);
    }
    {
        Provider p;
        p.id = QStringLiteral("tencent");
        p.name = QCoreApplication::translate("AgentWebSearch", "腾讯云 TokenHub");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://console.cloud.tencent.com/tokenhub/text");
        p.canRead = true;
        row(std::move(p), &searchRequestTencent, &parseSearchTencent, &readRequestTencent,
            &parseReadTencent);
    }
    {
        Provider p;
        p.id = QStringLiteral("volcengine");
        p.name = QCoreApplication::translate("AgentWebSearch", "火山引擎");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://console.volcengine.com/search-infinity/api-key?tab=post_paid");
        p.canRead = true;
        row(std::move(p), &searchRequestVolcengine, &parseSearchVolcengine, &readRequestVolcengine,
            &parseReadVolcengine);
    }
    {
        Provider p;
        p.id = QStringLiteral("deepseek");
        p.name = QStringLiteral("DeepSeek");
        p.keyMode = KeyMode::Required;
        p.keyUrl = QStringLiteral("https://platform.deepseek.com/");
        p.canRead = true;
        row(std::move(p), &searchRequestDeepseek, &parseSearchDeepseek, &readRequestDeepseek,
            &parseReadDeepseek);
    }
    {
        Provider p;
        p.id = QStringLiteral("searxng");
        p.name = QStringLiteral("SearXNG");
        p.keyMode = KeyMode::None;
        p.keyUrl = QString();
        p.canRead = false;
        row(std::move(p), &searchRequestSearxng, &parseSearchSearxng, nullptr, nullptr);
    }
    return table;
}

const QList<TableRow> &table() {
    static const QList<TableRow> rows = buildTable();
    return rows;
}

const TableRow *findRow(const QString &id) {
    for (const TableRow &row : table()) {
        if (row.info.id == id) return &row;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// merge 的辅助：网址归一、转载包含度、注册域
// ---------------------------------------------------------------------------

QString canonicalUrlKey(const QString &raw) {
    const QString text = raw.trimmed();
    if (text.isEmpty()) return QString();
    QString host;
    if (normalizeHttpUrl(text, &host).isEmpty()) return QString();
    const QUrl url(text, QUrl::TolerantMode);
    QString normalizedHost = host;
    while (normalizedHost.endsWith(QLatin1Char('.'))) normalizedHost.chop(1);
    if (normalizedHost.startsWith(QStringLiteral("www."))) normalizedHost = normalizedHost.mid(4);

    QString path = url.path(QUrl::FullyEncoded);
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);

    QUrlQuery query(url);
    QUrlQuery filtered;
    for (const auto &item : query.queryItems(QUrl::FullyDecoded)) {
        const QString key = item.first;
        if (key.toLower().startsWith(QStringLiteral("utm_"))) continue;
        filtered.addQueryItem(key, item.second);
    }
    const QString queryText = filtered.toString(QUrl::FullyEncoded);

    QString key = url.scheme().toLower() + QStringLiteral("://") + normalizedHost;
    if (url.port() != -1) key += QLatin1Char(':') + QString::number(url.port());
    key += path;
    if (!queryText.isEmpty()) key += QLatin1Char('?') + queryText;
    return key;
}

QSet<QString> characterGrams(const QString &text) {
    QSet<QString> grams;
    constexpr int kGram = 10;
    if (text.size() < kGram) return grams;
    for (qsizetype i = 0; i + kGram <= text.size(); ++i) {
        grams.insert(text.mid(i, kGram));
    }
    return grams;
}

bool looksLikeRepost(const QString &first, const QString &second) {
    const QString a = first.trimmed();
    const QString b = second.trimmed();
    if (a.size() < 80 || b.size() < 80) return false;
    const QSet<QString> gramsA = characterGrams(a);
    const QSet<QString> gramsB = characterGrams(b);
    if (gramsA.isEmpty() || gramsB.isEmpty()) return false;
    const QSet<QString> &small = gramsA.size() <= gramsB.size() ? gramsA : gramsB;
    const QSet<QString> &large = gramsA.size() <= gramsB.size() ? gramsB : gramsA;
    int contained = 0;
    for (const QString &gram : small) {
        if (large.contains(gram)) ++contained;
    }
    return static_cast<double>(contained) / static_cast<double>(small.size()) >= 0.6 - 1e-9;
}

QString registeredDomain(const QString &hostRaw) {
    QString host = hostRaw.trimmed().toLower();
    while (host.endsWith(QLatin1Char('.'))) host.chop(1);
    if (host.startsWith(QStringLiteral("www."))) host = host.mid(4);
    if (host.isEmpty()) return QString();
    if (host.contains(QLatin1Char(':'))) {  // IPv6 字面量
        return host;
    }
    static const QRegularExpression ipv4(
        QStringLiteral("^\\d{1,3}(?:\\.\\d{1,3}){3}$"));
    if (ipv4.match(host).hasMatch()) return host;
    const QStringList parts = host.split(QLatin1Char('.'));
    if (parts.size() <= 2) return host;
    static const QSet<QString> twoLevelSuffixes = {
        QStringLiteral("com.cn"), QStringLiteral("net.cn"), QStringLiteral("org.cn"),
        QStringLiteral("gov.cn"), QStringLiteral("edu.cn"), QStringLiteral("ac.cn"),
        QStringLiteral("com.hk"), QStringLiteral("com.tw"), QStringLiteral("org.tw"),
        QStringLiteral("co.uk"), QStringLiteral("org.uk"), QStringLiteral("ac.uk"),
        QStringLiteral("gov.uk"), QStringLiteral("co.jp"), QStringLiteral("ne.jp"),
        QStringLiteral("or.jp"), QStringLiteral("ac.jp"), QStringLiteral("go.jp"),
        QStringLiteral("com.au"), QStringLiteral("net.au"), QStringLiteral("org.au"),
        QStringLiteral("co.kr"), QStringLiteral("or.kr"), QStringLiteral("com.br"),
        QStringLiteral("com.mx"), QStringLiteral("com.sg"), QStringLiteral("com.my"),
        QStringLiteral("co.in"), QStringLiteral("co.nz"), QStringLiteral("co.za"),
        QStringLiteral("com.tr"), QStringLiteral("com.pl"), QStringLiteral("com.ru"),
    };
    const QString suffix = parts.mid(parts.size() - 2).join(QLatin1Char('.'));
    if (twoLevelSuffixes.contains(suffix) && parts.size() >= 3) {
        return parts.mid(parts.size() - 3).join(QLatin1Char('.'));
    }
    return suffix;
}

QString kindForUrl(const QString &url) {
    QString host;
    if (normalizeHttpUrl(url, &host).isEmpty()) return QString();
    while (host.endsWith(QLatin1Char('.'))) host.chop(1);
    auto matches = [&host](const QString &domain) {
        return host == domain || host.endsWith(QLatin1Char('.') + domain);
    };
    static const QStringList official = {
        QStringLiteral("minecraft.net"),    QStringLiteral("mojang.com"),
        QStringLiteral("fabricmc.net"),     QStringLiteral("neoforged.net"),
        QStringLiteral("minecraftforge.net"), QStringLiteral("quiltmc.org"),
        QStringLiteral("optifine.net"),
    };
    for (const QString &domain : official) {
        if (matches(domain)) return QStringLiteral("official");
    }
    static const QStringList project = {
        QStringLiteral("modrinth.com"),
        QStringLiteral("curseforge.com"),
        QStringLiteral("github.com"),
    };
    for (const QString &domain : project) {
        if (matches(domain)) return QStringLiteral("project");
    }
    return QString();
}

}  // namespace

namespace AgentWebSearch {

QList<Provider> providers() {
    QList<Provider> list;
    for (const TableRow &row : table()) list.append(row.info);
    return list;
}

Provider find(const QString &id) {
    const TableRow *row = findRow(id);
    return row ? row->info : Provider{};
}

QStringList defaultServices() { return {QStringLiteral("exa"), QStringLiteral("parallel")}; }

Request searchRequest(const QString &id, const QStringList &queries, const QString &goal,
                      const QString &key, const QUrl &endpoint) {
    const TableRow *row = findRow(id);
    if (!row || !row->searchRequest) return {};
    return row->searchRequest(queries, goal, key, endpoint);
}

SearchReply parseSearch(const QString &id, bool withKey, int httpStatus, const QByteArray &body) {
    const TableRow *row = findRow(id);
    if (!row || !row->parseSearch) return searchFailure(Status::Unavailable);
    return row->parseSearch(withKey, httpStatus, body);
}

Request readRequest(const QString &id, const QStringList &urls, const QString &goal,
                    const QString &key) {
    const TableRow *row = findRow(id);
    if (!row || !row->readRequest || !row->info.canRead) return {};
    return row->readRequest(urls, goal, key);
}

ReadReply parseRead(const QString &id, bool withKey, int httpStatus, const QByteArray &body) {
    const TableRow *row = findRow(id);
    if (!row || !row->parseRead) return readFailure(Status::Unavailable);
    return row->parseRead(withKey, httpStatus, body);
}

Merged merge(const QList<QList<Hit>> &perQuery) {
    Merged merged;
    QSet<QString> seenUrls;

    qsizetype maxCount = 0;
    for (const QList<Hit> &list : perQuery) maxCount = std::max(maxCount, list.size());

    // 各搜索词轮流取，按网址去重（同一次只留先出现的）。
    QList<Hit> candidates;
    for (qsizetype round = 0; round < maxCount; ++round) {
        for (const QList<Hit> &list : perQuery) {
            if (round >= list.size()) continue;
            const Hit &hit = list.at(round);
            const QString key = canonicalUrlKey(hit.url);
            if (key.isEmpty() || seenUrls.contains(key)) continue;
            seenUrls.insert(key);
            candidates.append(hit);
        }
    }

    for (const Hit &hit : candidates) {
        bool mergedIntoEarlier = false;
        for (Merged::Item &item : merged.items) {
            if (!looksLikeRepost(item.hit.text, hit.text)) continue;
            const QString url = hit.url.trimmed();
            if (!url.isEmpty() && !item.alsoAt.contains(url)) item.alsoAt.append(url);
            mergedIntoEarlier = true;
            break;
        }
        if (mergedIntoEarlier) continue;
        Merged::Item item;
        item.hit = hit;
        item.kind = kindForUrl(hit.url);
        merged.items.append(item);
    }

    QSet<QString> domains;
    for (const Merged::Item &item : merged.items) {
        QString host;
        if (normalizeHttpUrl(item.hit.url, &host).isEmpty()) continue;
        const QString domain = registeredDomain(host);
        if (!domain.isEmpty()) domains.insert(domain);
    }
    merged.independentSites = domains.size();
    return merged;
}

}  // namespace AgentWebSearch
