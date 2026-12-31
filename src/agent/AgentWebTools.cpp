/**
 * @file AgentWebTools.cpp
 * @brief 联网工具的审批、换家、本机直抓与结果换算（见 .hpp）。
 */

#include "AgentWebTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentRedaction.hpp"
#include "AgentSecretStore.hpp"
#include "AgentSettings.hpp"
#include "AgentWebGet.hpp"
#include "AgentWebPictures.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QUuid>

#include <algorithm>

namespace {

constexpr int kSearchTimeoutMs = 10000;
constexpr int kCooldownSeconds = 600;
constexpr int kMaxItems = 10;
constexpr int kMaxItemChars = 1200;
constexpr int kMaxPageChars = 8000;
constexpr int kMaxPagesChars = 24000;
constexpr int kMaxPicturesPerPage = 16;
constexpr int kMaxPicturesPerCall = 40;
constexpr int kMaxPictureChars = 300;
constexpr int kPictureBudgetMs = 5000;
const char kDirectAccept[] =
    "text/html,application/xhtml+xml,text/plain,application/json;q=0.8,*/*;q=0.1";

QJsonObject stringField(int maxLength, const QString &description = QString()) {
    QJsonObject field{{QStringLiteral("type"), QStringLiteral("string")},
                      {QStringLiteral("maxLength"), maxLength}};
    if (!description.isEmpty()) field.insert(QStringLiteral("description"), description);
    return field;
}

QJsonObject listField(int maxItems, int maxLength, const QString &description) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("array")},
                       {QStringLiteral("minItems"), 1},
                       {QStringLiteral("maxItems"), maxItems},
                       {QStringLiteral("items"), stringField(maxLength)},
                       {QStringLiteral("description"), description}};
}

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

AgentToolResult errorResult(Agent::ErrorKind kind, const QString &message,
                            const QJsonObject &data = {}) {
    AgentToolResult result;
    result.status = kind == Agent::ErrorKind::EgressBlocked ? AgentToolResult::Status::Blocked
                                                            : AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    result.data = data;
    return result;
}

/// 改了设置就能好的失败：不封口，玩家改完之后同一个调用还能再来。
AgentToolResult settingsProblem(const QString &message) {
    return errorResult(Agent::ErrorKind::ToolError, message,
                       {{QStringLiteral("errorCode"), QStringLiteral("missing_required_context")}});
}

/// 「审批请求已失效」只有一句：两个审批入口（逐次 / 本会话）共用，别写第二份。
AgentToolResult approvalExpired() {
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentWebTools", "审批请求已失效。"));
}

/// 直接比较用的写法：发出去的就是这个编码后的形式，路径里的 `..` 不归一，免得两个不同的请求算成同一个。
QString urlKey(QUrl url) {
    url.setFragment(QString());
    if (url.path().isEmpty()) url.setPath(QStringLiteral("/"));
    return url.toString(QUrl::FullyEncoded);
}

/// 「自动审批」档下没出现过的网址：不问玩家也不读，记成这一个网址读取失败。
AgentToolResult unseenProblem() {
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate(
                           "AgentWebTools", "此网址不是搜索结果，也未在对话中出现，未读取。"));
}

bool onHost(const QUrl &url, const QStringList &hosts) {
    const QString host = url.host().toLower();
    return std::any_of(hosts.cbegin(), hosts.cend(), [&host](const QString &entry) {
        return host == entry || host.endsWith(QLatin1Char('.') + entry);
    });
}

/// 搜索服务回的网址常有小出入（http/https、www、末尾斜杠），对号入座时不计较这些。
QString looseKey(const QString &text) {
    QUrl url(text);
    QString host = url.host().toLower();
    if (host.startsWith(QLatin1String("www."))) host.remove(0, 4);
    QString path = url.path(QUrl::FullyEncoded);
    while (path.endsWith(QLatin1Char('/'))) path.chop(1);
    return host + path + QLatin1Char('?') + url.query(QUrl::FullyEncoded);
}

QString statusText(const QString &service, AgentWebSearch::Status status) {
    const QString name = AgentWebSearch::find(service).name;
    switch (status) {
    case AgentWebSearch::Status::BadKey:
        return QCoreApplication::translate("AgentWebTools", "%1 的密钥无效，请在设置中检查。").arg(name);
    case AgentWebSearch::Status::Limited:
        return QCoreApplication::translate("AgentWebTools", "%1 的额度已用尽或请求过于频繁。").arg(name);
    default:
        return QCoreApplication::translate("AgentWebTools", "%1 暂时无法访问。").arg(name);
    }
}

QString cooldownKey(const QString &service, bool search) {
    return service + (search ? QStringLiteral("/search") : QStringLiteral("/read"));
}

QString clip(const QString &text, int maxChars, bool *truncated) {
    const QString clean = AgentRedaction::redact(text).text.trimmed();
    if (clean.size() <= maxChars) return clean;
    *truncated = true;
    return clean.left(maxChars);
}

/// 空字段不发，省 token。
void put(QJsonObject *object, const QString &key, const QString &value) {
    if (!value.isEmpty()) object->insert(key, value);
}

}  // namespace

AgentWebTools::AgentWebTools(AgentWebTransport *transport, ContextProvider provider,
                             QObject *parent, AgentWebPictures *pictures)
    : QObject(parent),
      m_transport(transport),
      m_pictures(pictures),
      m_provider(std::move(provider)) {}

void AgentWebTools::setTransport(AgentWebTransport *transport) {
    m_transport = transport;
}

QList<AgentToolSpec> AgentWebTools::specs() {
    QList<AgentToolSpec> list;
    list.append(AgentToolSpec{
        QStringLiteral("web.search"), QCoreApplication::translate("AgentWebTools", "联网搜索"),
        QStringLiteral("Search the web. Each item carries the relevant passages, site, date, kind "
                       "(official / project) and reposts (alsoAt); independentSites counts unrelated "
                       "sources. One call is often enough to answer."),
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("queries"), QStringLiteral("goal")},
                     {{QStringLiteral("queries"),
                       // 一次最多 3 个：实测 Exa 免费额度下同时发 4 个，每次都有被拒的。
                       listField(3, 400,
                                 QStringLiteral("Different wordings or languages of the same "
                                                "question, searched in parallel."))},
                      {QStringLiteral("goal"),
                       stringField(400, QStringLiteral("One sentence: what you need to find out."))}})});
    list.append(AgentToolSpec{
        QStringLiteral("web.fetch"), QCoreApplication::translate("AgentWebTools", "读取网页"),
        QStringLiteral("Read web pages as text. Use URLs from search results, pages you have read, "
                       "or the player; any other URL may be refused, so search for the page first."),
        AgentRisk::NetworkRead,
        objectSchema({QStringLiteral("urls")},
                     {{QStringLiteral("urls"),
                       listField(5, 2048, QStringLiteral("Public http/https pages, read in parallel."))},
                      {QStringLiteral("goal"),
                       stringField(400, QStringLiteral("What to look for; returns only the matching "
                                                       "passages where supported."))},
                      {QStringLiteral("images"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Also list the pictures on each page. Only for "
                                                   "in-game answers.")}}}})});
    return list;
}

bool AgentWebTools::isWebTool(const QString &internalName) {
    return internalName == QStringLiteral("web.search") ||
           internalName == QStringLiteral("web.fetch");
}

QJsonArray AgentWebTools::schemas() const {
    QJsonArray array;
    for (const AgentToolSpec &spec : specs()) {
        array.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(spec.name)},
                         {QStringLiteral("description"), spec.description},
                         {QStringLiteral("parameters"), spec.schema}}}});
    }
    return array;
}

bool AgentWebTools::handles(const QString &internalName) const { return isWebTool(internalName); }

bool AgentWebTools::urlSeen(const QUrl &url, const QList<Agent::Message> &history) {
    const QString wanted = urlKey(url);
    const bool bare = !url.hasQuery();
    const auto matches = [&wanted, bare](const QString &text) {
        QUrl seen(text);
        if (urlKey(seen) == wanted) return true;
        if (!bare) return false;
        seen.setQuery(QString());
        return urlKey(seen) == wanted;
    };
    // 整段取出网址再比，不做子串查找：否则网页写一条长网址，它的每个前缀都算出现过。
    const auto inText = [&matches](const QString &text) {
        static const QRegularExpression pattern(
            QStringLiteral("https?://[^\\s<>\"'`|\\\\\\[\\]，。；：！？、（）《》「」【】“”‘’]+"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression nonAscii(QStringLiteral("[^\\x21-\\x7e]"));
        for (auto it = pattern.globalMatch(text); it.hasNext();) {
            QString token = it.next().captured();
            const qsizetype cut = token.indexOf(nonAscii);
            if (cut > 0 && matches(token.left(cut))) return true;  // 网址后面直接跟着中文
            // 句末标点与 Markdown 的收尾括号：逐个剥掉再比。
            while (!token.isEmpty()) {
                if (matches(token)) return true;
                if (!QStringLiteral(".,;:!?)}*_~").contains(token.back())) break;
                token.chop(1);
            }
        }
        return false;
    };
    for (const Agent::Message &message : history) {
        if (message.role == Agent::Role::User) {
            if (inText(message.content)) return true;
            continue;
        }
        if (message.role != Agent::Role::Tool ||
            !isWebTool(AgentToolRegistry::internalName(message.toolName))) {
            continue;
        }
        const QJsonObject body = QJsonDocument::fromJson(message.content.toUtf8()).object();
        if (!body.value(QStringLiteral("ok")).toBool()) continue;
        const QJsonObject data = body.value(QStringLiteral("data")).toObject();
        // 只看这几个字段：`failed[]` 里的网址是模型自己给的，不算出现过。
        for (const char *list : {"items", "pages"}) {
            for (const QJsonValue &value : data.value(QLatin1String(list)).toArray()) {
                const QJsonObject row = value.toObject();
                if (matches(row.value(QStringLiteral("url")).toString()) ||
                    inText(row.value(QStringLiteral("title")).toString()) ||
                    inText(row.value(QStringLiteral("text")).toString())) {
                    return true;
                }
                for (const QJsonValue &also : row.value(QStringLiteral("alsoAt")).toArray()) {
                    if (matches(also.toString())) return true;
                }
            }
        }
        // 整份结果落成 artifact 时，会话记录里只剩指针和关键字段。
        const QJsonObject keyFields = data.value(QStringLiteral("keyFields")).toObject();
        for (const char *key : {"items[].url", "pages[].url"}) {
            for (const QJsonValue &value : keyFields.value(QLatin1String(key)).toArray()) {
                if (matches(value.toString())) return true;
            }
        }
    }
    return false;
}

bool AgentWebTools::coolingDown(const QString &service, bool search) const {
    const QDateTime failed = m_failedAt.value(cooldownKey(service, search));
    return failed.isValid() && failed.secsTo(QDateTime::currentDateTimeUtc()) < kCooldownSeconds;
}

QStringList AgentWebTools::serviceChain(bool search, bool automatic, QString *problem) const {
    if (automatic) {
        QStringList chain;
        for (const QString &id : AgentWebSearch::automaticOrder()) {
            if (search || AgentWebSearch::find(id).canRead) chain.append(id);
        }
        // 刚失败过的排到最后，不直接去掉：两家都失败过时仍要能再试。
        std::stable_partition(chain.begin(), chain.end(),
                              [this, search](const QString &id) { return !coolingDown(id, search); });
        return chain;
    }
    const AgentWebSearch::Provider provider = AgentWebSearch::find(AgentSettings::webSearchProvider());
    if (!search && !provider.canRead) return {};
    if (provider.keyMode == AgentWebSearch::KeyMode::Required &&
        !AgentSecretStore::hasSecret(AgentSettings::webSearchSecretId(provider.id))) {
        if (search) {
            *problem = tr("尚未填写 %1 的密钥，请在设置中填写或更换搜索服务。").arg(provider.name);
        }
        return {};
    }
    if (provider.keyMode == AgentWebSearch::KeyMode::None) {
        const AgentWebPolicy::UrlCheck check =
            AgentWebPolicy::validateUrl(QUrl(AgentSettings::webSearchEndpoint()));
        if (!check.ok) {
            *problem = tr("SearXNG 地址不可用：%1").arg(check.problem);
            return {};
        }
    }
    return {provider.id};
}

AgentToolResult AgentWebTools::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec toolSpec = AgentToolRegistry::find(internal);
    QString problem;
    if (!AgentToolRegistry::validateArguments(toolSpec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    if (m_transport == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError, tr("联网组件未接入。"));
    }
    Flight flight;
    flight.call = call;
    if (m_provider != nullptr) flight.context = m_provider(&problem);
    flight.search = internal == QStringLiteral("web.search");
    // 设置里存着不认识的服务（手改过，或来自更新的版本）时按「自动」算。
    flight.automatic = AgentWebSearch::find(AgentSettings::webSearchProvider()).id.isEmpty();
    // 搜索词和目的都要发给第三方：先遮凭据，审批卡上显示的就是实际发出的内容。
    flight.goal =
        AgentRedaction::redact(call.arguments.value(QStringLiteral("goal")).toString().trimmed()).text;
    flight.images = !flight.search && m_pictures != nullptr &&
                    call.arguments.value(QStringLiteral("images")).toBool();

    bool unseen = false;
    if (flight.search) {
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("queries")).toArray()) {
            const QString query = AgentRedaction::redact(value.toString().trimmed()).text;
            if (!query.isEmpty() && !flight.inputs.contains(query)) flight.inputs.append(query);
        }
        if (flight.inputs.isEmpty()) {
            return errorResult(Agent::ErrorKind::ToolError, tr("搜索词不能为空。"));
        }
        for (int i = 0; i < flight.inputs.size(); ++i) flight.todo.append(i);
    } else {
        const QList<Agent::Message> history = m_history ? m_history() : QList<Agent::Message>{};
        // 「自动审批」档：没出现过的网址不问玩家也不读（防网页里的文字骗模型把信息拼进网址带出去），
        // 记成这一个网址读取失败，同批其余的照常在下面发出去。
        const bool silentUnseen = flight.context.permissionMode == AgentPermissionMode::Auto &&
                                  !flight.context.strictEgress;
        for (const QJsonValue &value : call.arguments.value(QStringLiteral("urls")).toArray()) {
            QUrl url(value.toString().trimmed());
            url.setFragment(QString());
            const QString text = url.toString(QUrl::FullyEncoded);
            if (flight.inputs.contains(text)) continue;
            flight.inputs.append(text);
            const int index = int(flight.inputs.size()) - 1;
            const AgentToolResult refused = AgentWebGet::pageProblem(url);
            if (!refused.error.isEmpty()) {
                flight.problems.insert(index, refused);
                continue;
            }
            if (urlSeen(url, history)) {
                flight.todo.append(index);
            } else if (silentUnseen) {
                flight.problems.insert(index, unseenProblem());
            } else {
                flight.todo.append(index);
                unseen = true;
            }
        }
        if (flight.todo.isEmpty()) return fetchResult(flight);
    }
    problem.clear();
    flight.services = serviceChain(flight.search, flight.automatic, &problem);
    if (!problem.isEmpty()) return settingsProblem(problem);

    AgentApprovalPolicy::Context policyContext;
    policyContext.sessionId = flight.context.sessionId;
    policyContext.instanceId = flight.context.instanceId;
    policyContext.strictEgress = flight.context.strictEgress;
    policyContext.permissionMode = flight.context.permissionMode;
    policyContext.webSessionAllowed = m_sessions.contains(flight.context.sessionId);
    policyContext.webUrlUnseen = unseen;
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(call, policyContext);
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason);
    }
    if (verdict.action == AgentApprovalPolicy::Action::Allow) return start(flight);

    QStringList names;
    for (const QString &id : std::as_const(flight.services)) names.append(AgentWebSearch::find(id).name);
    const QString services = names.join(QStringLiteral("、"));
    QStringList targets;
    for (const int index : std::as_const(flight.todo)) targets.append(flight.inputs.at(index));
    QString sentTo;
    if (flight.search) {
        sentTo = tr("搜索词将发送至 %1。").arg(services);
    } else if (names.isEmpty()) {
        sentTo = tr("由本机直接访问网页。");
    } else if (flight.images) {
        sentTo = tr("网址将发送至 %1，并由本机直接访问以获取图片。").arg(services);
    } else {
        sentTo = tr("网址将发送至 %1；读取失败时由本机直接访问。").arg(services);
    }
    QString preview = targets.join(QLatin1Char('\n'));
    if (!flight.goal.isEmpty()) preview += QLatin1Char('\n') + tr("目的：%1").arg(flight.goal);
    // 搜索词与网址逐行列在预览里，这一句只写数目。
    const QString summary = flight.search ? tr("搜索 %1 个关键词").arg(targets.size())
                                          : tr("读取 %1 个网页").arg(targets.size());
    QJsonObject request = AgentApprovalPolicy::request(
        call.name, toolSpec.displayName,
        flight.search ? services : QUrl(targets.constFirst()).host(), summary, preview, QString(), QString(),
        QJsonObject{{QStringLiteral("kind"), QStringLiteral("web")},
                    {QStringLiteral("decision"), QStringLiteral("confirm")},
                    {QStringLiteral("reason"), sentTo}},
        flight.context.strictEgress);
    if (unseen) {
        // 只对这一次有效：不给会话放行，不并进同批的卡，切到自动审批也不替玩家点。
        request.insert(QStringLiteral("webUrlUnseen"), true);
        request.insert(QStringLiteral("sessionAllowAvailable"), false);
        request.insert(QStringLiteral("batchMergeable"), false);
    }
    flight.sessionScoped = verdict.sessionAllowAvailable;
    const QString approvalId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_approvals.insert(approvalId, flight);
    request.insert(QStringLiteral("approvalId"), approvalId);
    AgentToolResult result;
    result.status = AgentToolResult::Status::ApprovalRequired;
    result.summary = summary;
    result.approval = request;
    AgentApprovalPolicy::annotateApprovalReason(verdict, &result);
    return result;
}

AgentToolResult AgentWebTools::resolveApproval(const QString &approvalId, bool approved) {
    if (!m_approvals.contains(approvalId)) return approvalExpired();
    const Flight flight = m_approvals.take(approvalId);
    if (approved) return start(flight);
    return errorResult(Agent::ErrorKind::ApprovalDenied, tr("用户拒绝了此次联网请求。"),
                       {{QStringLiteral("denied"), true}});
}

AgentToolResult AgentWebTools::resolveSessionApproval(const QString &approvalId) {
    if (!m_approvals.contains(approvalId)) return approvalExpired();
    const Flight flight = m_approvals.take(approvalId);
    if (flight.sessionScoped && !flight.context.sessionId.isEmpty()) {
        m_sessions.insert(flight.context.sessionId);
    }
    return start(flight);
}

AgentToolResult AgentWebTools::start(const Flight &flight) {
    const QString requestId = QStringLiteral("web-%1").arg(m_counter++);
    m_running.insert(requestId, flight);
    Flight &running = m_running[requestId];
    if (running.images) {
        const QList<int> indices = running.todo;
        running.picturesPending = int(indices.size());
        QTimer::singleShot(kPictureBudgetMs, this, [this, requestId] {
            if (!m_running.contains(requestId)) return;
            Flight &flight = m_running[requestId];
            if (flight.picturesPending <= 0) return;
            // 域名解析或传输卡住也按到时处理：正文照样交，这一页不再等图。
            flight.picturesPending = 0;
            maybeFinish(requestId);
        });
        for (const int index : indices) fetchPicture(requestId, index);
    }
    nextService(requestId);
    AgentToolResult result;
    result.status = AgentToolResult::Status::Pending;
    result.summary = flight.search ? tr("正在搜索…") : tr("正在读取网页…");
    return result;
}

void AgentWebTools::nextService(const QString &requestId) {
    // 传输层可能当场回调并收尾这一发，下面不持有 `m_running` 里的引用跨过 `send()`。
    while (!m_running.value(requestId).todo.isEmpty() &&
           !m_running.value(requestId).services.isEmpty()) {
        Flight &flight = m_running[requestId];
        const QString service = flight.services.takeFirst();
        const AgentWebSearch::Provider provider = AgentWebSearch::find(service);
        QList<int> usable;
        for (const int index : std::as_const(flight.todo)) {
            // 带令牌的网址不交给第三方，留给本机直抓。
            const QString &input = flight.inputs.at(index);
            if (flight.search || (!onHost(QUrl(input), provider.unreadableHosts) &&
                                  !AgentRedaction::containsCredentials(input))) {
                usable.append(index);
            }
        }
        if (usable.isEmpty()) continue;
        QList<QList<int>> batches;
        if (flight.search ? provider.multiQuery : provider.multiRead) {
            batches.append(usable);
        } else {
            for (const int index : std::as_const(usable)) batches.append(QList<int>{index});
        }
        const QString key =
            flight.automatic ? QString()
                             : AgentSecretStore::read(AgentSettings::webSearchSecretId(service)).secret;
        QList<AgentHttpRequest> requests;
        for (const QList<int> &batch : std::as_const(batches)) {
            QStringList inputs;
            for (const int index : batch) inputs.append(flight.inputs.at(index));
            const AgentWebSearch::Request built =
                flight.search ? AgentWebSearch::searchRequest(service, inputs, flight.goal, key,
                                                              QUrl(AgentSettings::webSearchEndpoint()))
                              : AgentWebSearch::readRequest(service, inputs, flight.goal, key);
            AgentHttpRequest request;
            request.method = built.method;
            request.url = built.url;
            request.headers = built.headers;
            request.body = built.body;
            request.timeoutMs = flight.search ? kSearchTimeoutMs : AgentWebPolicy::kTimeoutMs;
            // 本机与局域网的地址（自建 SearXNG）由代理规则自己排除。
            request.followProxy = true;
            requests.append(request);
        }
        flight.outstanding = int(requests.size());
        for (int i = 0; i < requests.size(); ++i) {
            const QList<int> batch = batches.at(i);
            m_transport->send(requests.at(i),
                              [this, requestId, service, batch](const AgentHttpResponse &response) {
                                  onServiceReply(requestId, service, batch, response);
                              });
        }
        return;
    }
    const Flight flight = m_running.value(requestId);
    if (flight.search || flight.todo.isEmpty()) {
        textSideDone(requestId);
        return;
    }
    m_running[requestId].outstanding = int(flight.todo.size());
    for (const int index : flight.todo) fetchDirect(requestId, index, QUrl(flight.inputs.at(index)));
}

void AgentWebTools::onServiceReply(const QString &requestId, const QString &service,
                                   const QList<int> &batch, const AgentHttpResponse &response) {
    if (!m_running.contains(requestId)) return;
    Flight &flight = m_running[requestId];
    const QString key =
        flight.automatic ? QString()
                         : AgentSecretStore::read(AgentSettings::webSearchSecretId(service)).secret;
    AgentWebSearch::Status status = AgentWebSearch::Status::Unavailable;
    QString detail = response.error;
    // 收到一半断开（超时）时状态码可能已经是 200，内容不完整，不拿去解析。
    const bool complete = response.ok || response.status >= 400;
    if (complete && flight.search) {
        const AgentWebSearch::SearchReply reply =
            AgentWebSearch::parseSearch(service, !key.isEmpty(), response.status, response.body);
        status = reply.status;
        detail = reply.detail;
        if (status == AgentWebSearch::Status::Ok) {
            for (const int index : batch) {
                flight.answered.insert(index);
                // 服务正常但没查到：留在待办里，有下一家就接着试。
                if (!reply.hits.isEmpty()) flight.todo.removeOne(index);
            }
            if (!reply.hits.isEmpty()) flight.hits.append(reply.hits);
        }
    } else if (complete) {
        const AgentWebSearch::ReadReply reply =
            AgentWebSearch::parseRead(service, !key.isEmpty(), response.status, response.body);
        status = reply.status;
        detail = reply.detail;
        for (const AgentWebSearch::Page &page : reply.pages) {
            if (page.text.trimmed().isEmpty() || AgentWebGet::isWithheldSite(QUrl(page.url))) continue;
            for (const int index : batch) {
                const bool same = looseKey(page.url) == looseKey(flight.inputs.at(index));
                // 只要了一页时，回来的就是它（网址可能因跳转变了样）。
                if (!flight.todo.contains(index) || (!same && batch.size() > 1)) continue;
                flight.pages.insert(index, page);
                if (page.url.isEmpty()) flight.pages[index].url = flight.inputs.at(index);
                flight.todo.removeOne(index);
                break;
            }
        }
    }
    if (status == AgentWebSearch::Status::Ok) {
        m_failedAt.remove(cooldownKey(service, flight.search));
    } else {
        // 读网页时「服务正常、这一页读不了」不算这家坏了，免得一个坏网址连累后面的读取。
        const bool pageOnly = !flight.search && status == AgentWebSearch::Status::Unavailable &&
                              response.ok && response.status < 300;
        if (flight.automatic && !pageOnly) {
            m_failedAt.insert(cooldownKey(service, flight.search), QDateTime::currentDateTimeUtc());
        }
        const QString text = statusText(service, status);
        // 有的服务会在报错里把密钥原样念一遍。
        if (!key.isEmpty()) detail.replace(key, AgentRedaction::replacement());
        const QString reason = AgentRedaction::redact(detail.simplified()).text.left(200);
        AgentToolResult failure = status == AgentWebSearch::Status::BadKey
                                      ? settingsProblem(text)
                                      : errorResult(Agent::ErrorKind::Network, text);
        // 对方给的原因多半是英文：只给模型和「原始数据」，卡片上只写上面那句。
        put(&failure.data, QStringLiteral("detail"), reason);
        for (const int index : batch) flight.problems.insert(index, failure);
    }
    if (--flight.outstanding == 0) nextService(requestId);
}

void AgentWebTools::fetchDirect(const QString &requestId, int index, const QUrl &url) {
    const QPointer<AgentWebTools> self(this);
    const auto wanted = [self, requestId] {
        return !self.isNull() && self->m_running.contains(requestId);
    };
    agentWebGet(m_transport, url, QByteArray(kDirectAccept), AgentWebPolicy::kTimeoutMs, wanted,
                [self, requestId, index](const AgentToolResult &problem, const QUrl &finalUrl,
                                         const AgentHttpResponse &response) {
                    if (self.isNull() || !self->m_running.contains(requestId)) return;
                    const auto fail = [self, requestId, index](Agent::ErrorKind kind,
                                                               const QString &message) {
                        if (self.isNull()) return;
                        self->directDone(requestId, index, {}, errorResult(kind, message));
                    };
                    if (!problem.error.isEmpty()) {
                        self->directDone(requestId, index, {}, problem);
                        return;
                    }
                    if (!AgentWebPolicy::contentTypeAllowed(response.contentType)) {
                        fail(Agent::ErrorKind::EgressBlocked,
                             tr("拒绝解析此 Content-Type：%1").arg(response.contentType));
                        return;
                    }
                    AgentWebSearch::Page page;
                    page.url = finalUrl.toString(QUrl::FullyEncoded);
                    page.text = AgentWebPolicy::decodeText(response.body, response.contentType);
                    page.truncated = response.truncated;
                    if (response.contentType.contains(QLatin1String("html"), Qt::CaseInsensitive)) {
                        static const QRegularExpression title(
                            QStringLiteral("<title[^>]*>(.*?)</title>"),
                            QRegularExpression::CaseInsensitiveOption |
                                QRegularExpression::DotMatchesEverythingOption);
                        page.title =
                            AgentWebPolicy::htmlToText(title.match(page.text).captured(1)).simplified();
                        page.text = AgentWebPolicy::htmlToText(page.text);
                    }
                    self->directDone(requestId, index, page);
                });
}

void AgentWebTools::fetchPicture(const QString &requestId, int index) {
    if (!m_running.contains(requestId) || m_pictures == nullptr) return;
    const QUrl url(m_running.value(requestId).inputs.at(index));
    const QPointer<AgentWebTools> self(this);
    const auto wanted = [self, requestId] {
        return !self.isNull() && self->m_running.contains(requestId);
    };
    QElapsedTimer clock;
    clock.start();
    m_pictures->fetchHtml(
        url, kPictureBudgetMs, wanted,
        [self, requestId, index, clock, wanted](const QString &html, const QUrl &finalUrl) {
            if (self.isNull() || !self->m_running.contains(requestId)) return;
            if (html.isEmpty()) {
                self->pictureReady(requestId, index, {});
                return;
            }
            const QUrl page = finalUrl.isValid()
                                  ? finalUrl
                                  : QUrl(self->m_running.value(requestId).inputs.at(index));
            const QStringList ids = self->m_pictures->list(html, page, kMaxPicturesPerPage);
            if (ids.isEmpty()) {
                self->pictureReady(requestId, index, {});
                return;
            }
            const int remaining = int(kPictureBudgetMs - clock.elapsed());
            if (remaining <= 0) {
                self->pictureReady(requestId, index, {});
                return;
            }
            const QString firstId = ids.constFirst().left(6);
            self->m_pictures->probe(
                firstId, remaining, wanted,
                [self, requestId, index, ids](bool ok) {
                    if (self.isNull() || !self->m_running.contains(requestId)) return;
                    self->pictureReady(requestId, index, ok ? ids : QStringList{});
                });
        });
}

void AgentWebTools::pictureReady(const QString &requestId, int index, const QStringList &ids) {
    if (!m_running.contains(requestId)) return;
    Flight &flight = m_running[requestId];
    if (!ids.isEmpty()) flight.pictures.insert(index, ids);
    if (flight.picturesPending > 0) --flight.picturesPending;
    if (flight.picturesPending <= 0) maybeFinish(requestId);
}

void AgentWebTools::directDone(const QString &requestId, int index, const AgentWebSearch::Page &page,
                               const AgentToolResult &problem) {
    if (!m_running.contains(requestId)) return;
    Flight &flight = m_running[requestId];
    if (problem.error.isEmpty()) {
        flight.pages.insert(index, page);
    } else {
        flight.problems.insert(index, problem);
    }
    if (--flight.outstanding == 0) textSideDone(requestId);
}

void AgentWebTools::textSideDone(const QString &requestId) {
    if (!m_running.contains(requestId)) return;
    m_running[requestId].textDone = true;
    maybeFinish(requestId);
}

void AgentWebTools::maybeFinish(const QString &requestId) {
    if (!m_running.contains(requestId)) return;
    const Flight &flight = m_running.value(requestId);
    if (!flight.textDone || flight.picturesPending > 0) return;
    finish(requestId);
}

AgentToolResult AgentWebTools::searchResult(const Flight &flight) const {
    if (flight.answered.isEmpty()) {
        AgentToolResult failure = flight.problems.value(flight.todo.value(0));
        if (flight.automatic) {
            failure.summary = tr("联网搜索暂时不可用，请稍后重试或在设置中更换搜索服务。");
            failure.error.message = failure.summary;
        }
        return failure;
    }
    const AgentWebSearch::Merged merged = AgentWebSearch::merge(flight.hits);
    QJsonArray items;
    bool truncated = merged.items.size() > kMaxItems;
    for (const AgentWebSearch::Merged::Item &item : merged.items.mid(0, kMaxItems)) {
        bool cut = false;
        QJsonObject row{{QStringLiteral("url"), item.hit.url}};
        put(&row, QStringLiteral("title"), clip(item.hit.title, 300, &cut));
        put(&row, QStringLiteral("site"), item.hit.site);
        put(&row, QStringLiteral("date"), item.hit.date);
        put(&row, QStringLiteral("kind"), item.kind);
        if (!item.alsoAt.isEmpty()) {
            row.insert(QStringLiteral("alsoAt"), QJsonArray::fromStringList(item.alsoAt));
        }
        row.insert(QStringLiteral("text"), clip(item.hit.text, kMaxItemChars, &cut));
        if (cut) row.insert(QStringLiteral("truncated"), true);
        items.append(row);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = items.isEmpty() ? tr("没有找到相关网页。")
                                     : tr("找到 %1 个网页，来自 %2 个独立站点。")
                                           .arg(items.size())
                                           .arg(merged.independentSites);
    result.data = QJsonObject{{QStringLiteral("items"), items},
                              {QStringLiteral("independentSites"), merged.independentSites},
                              {QStringLiteral("untrusted"), true}};
    if (truncated) result.data.insert(QStringLiteral("truncated"), true);
    // 不回显搜索词：否则模型把信息拼成网址搜一次，这个网址就成了「出现过」的。
    const qsizetype unanswered = flight.inputs.size() - flight.answered.size();
    if (unanswered > 0) result.data.insert(QStringLiteral("failedQueries"), unanswered);
    return result;
}

AgentToolResult AgentWebTools::fetchResult(const Flight &flight) const {
    QJsonArray failed;
    for (auto it = flight.problems.cbegin(); it != flight.problems.cend(); ++it) {
        if (flight.pages.contains(it.key())) continue;
        failed.append(QJsonObject{{QStringLiteral("url"), flight.inputs.at(it.key())},
                                  {QStringLiteral("reason"), it.value().summary}});
    }
    if (flight.pages.isEmpty()) {
        AgentToolResult failure = flight.problems.first();
        if (failed.size() > 1) failure.data.insert(QStringLiteral("failed"), failed);
        return failure;
    }
    QJsonArray pages;
    int left = int(flight.pages.size());
    int room = kMaxPagesChars;
    int pictureRoom = kMaxPicturesPerCall;
    for (auto pageIt = flight.pages.cbegin(); pageIt != flight.pages.cend(); ++pageIt) {
        const AgentWebSearch::Page &page = pageIt.value();
        bool cut = page.truncated;
        QJsonObject row{{QStringLiteral("url"), page.url}};
        put(&row, QStringLiteral("title"), clip(page.title, 300, &cut));
        put(&row, QStringLiteral("date"), page.date);
        // 前面的短页省下的额度留给后面的长页。
        const QString text = clip(page.text, qMin(kMaxPageChars, room / left--), &cut);
        room -= int(text.size());
        row.insert(QStringLiteral("text"), text);
        if (cut) row.insert(QStringLiteral("truncated"), true);
        if (flight.images && pictureRoom > 0) {
            const QStringList entries = flight.pictures.value(pageIt.key());
            QJsonArray images;
            for (const QString &entry : entries) {
                if (pictureRoom <= 0) break;
                bool imageCut = false;
                images.append(clip(entry, kMaxPictureChars, &imageCut));
                --pictureRoom;
            }
            if (!images.isEmpty()) row.insert(QStringLiteral("images"), images);
        }
        pages.append(row);
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    result.summary = failed.isEmpty()
                         ? tr("读取了 %1 个网页。").arg(pages.size())
                         : tr("读取了 %1 个网页，%2 个读取失败。").arg(pages.size()).arg(failed.size());
    result.data = QJsonObject{{QStringLiteral("pages"), pages}, {QStringLiteral("untrusted"), true}};
    if (!failed.isEmpty()) result.data.insert(QStringLiteral("failed"), failed);
    return result;
}

void AgentWebTools::finish(const QString &requestId) {
    if (!m_running.contains(requestId)) return;
    const Flight flight = m_running.take(requestId);
    if (m_sink) m_sink(flight.call, flight.search ? searchResult(flight) : fetchResult(flight));
}

void AgentWebTools::cancelPending() {
    m_approvals.clear();
    // 先清表再掐请求：掐断会当场触发回调，查不到登记就直接丢掉。
    const QHash<QString, Flight> cancelled = std::exchange(m_running, {});
    if (m_transport != nullptr && !cancelled.isEmpty()) m_transport->abortAll();
    for (const Flight &flight : cancelled) {
        if (m_sink) {
            m_sink(flight.call, errorResult(Agent::ErrorKind::Cancelled, tr("已取消本次联网请求。")));
        }
    }
}
