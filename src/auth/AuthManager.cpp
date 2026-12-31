/**
 * @file AuthManager.cpp
 * @brief 执行微软 OAuth 登录、换出 Minecraft 令牌并存储登录信息。
 * @note 登录走 OAuth 2.0 设备代码流程（RFC 8628）：申请代码 → 用户到验证页输代码 →
 * 轮询令牌；之后是 Xbox/XSTS/Minecraft 令牌链、存取与刷新。
 *
 * 这个文件里的网络请求**除轮询之外**都是**同步**的（QEventLoop + 超时），因为调用方是界面上
 * 的一次点击或者一次启动：那两条路本来就等着一个结果，异步化只会让调用点多出一堆状态机。
 * 内嵌事件循环期间界面仍然会重画（Qt 在处理事件），所以"正在登录…"是看得见的。
 *
 * 轮询是唯一必须异步的那一段：它等的是**用户在别的窗口里输代码**，可能几十秒；这段时间
 * 不能拿同步循环占着（那会把两个方向都堵死：界面不重画，网络答复也进不来）。所以它走
 * QTimer + QNetworkAccessManager 的信号，节奏按 RFC 8628 的 interval / slow_down 来。
 */

#include "AuthManager.hpp"

#include "AccountStore.hpp"    // 刷新成功后把新凭据写回列表
#include "TokenStore.hpp"      // 凭据落盘的字节格式（唯一出处）
#include "../net/HttpClient.hpp"       // 同步 HTTP（唯一出处）
#include "../net/RequestBudget.hpp"    // 轮询那一发也占一拍「控制」额度

#include <QCoreApplication>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QScopedValueRollback>
#include <QSettings>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <limits>  // tokenSecondsLeft() 那个夹取（int 的上界）
#include "util/SecretRedactor.hpp"
#include "util/RegionPolicy.hpp"

namespace {
// 正版登录只使用构建时明确配置的项目应用 ID；未配置时在本地提示，禁止发起授权。
#ifdef WTFML_CLIENT_ID
static constexpr const char kClientId[] = WTFML_CLIENT_ID;
#else
static constexpr const char kClientId[] = "";
#endif

// NOTE: 两份凭据落在哪些键上、以及那串字节怎么保护，都**不在这里** ——
// 见 TokenStore.hpp（多账号列表里的副本必须和活动槽是同一套格式，所以它只有一个
// 出处）。这一层要知道的只有"键名从 TokenStore 取"。
static constexpr const char kOAuthDeviceCodeUrl[] =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/devicecode";
static constexpr const char kOAuthTokenUrl[] =
    "https://login.microsoftonline.com/consumers/oauth2/v2.0/token";
static constexpr const char kXboxLiveAuthUrl[] = "https://user.auth.xboxlive.com/user/authenticate";
static constexpr const char kXstsAuthUrl[] = "https://xsts.auth.xboxlive.com/xsts/authorize";
static constexpr const char kMinecraftLoginUrl[] =
    "https://api.minecraftservices.com/authentication/login_with_xbox";
static constexpr const char kMinecraftProfileUrl[] =
    "https://api.minecraftservices.com/minecraft/profile";
static constexpr const char kOAuthScope[] = "XboxLive.signin offline_access";
// RFC 8628 的节奏：服务端没给 interval 就按 5 秒轮询，slow_down 之后每次加 5 秒。
// 两处都能被测试覆盖成毫秒级（见 EndpointOverrides），产品路径只读服务端给的那个值。
static constexpr int kDefaultPollIntervalSecs = 5;
static constexpr int kSlowDownStepMs = 5000;
// 连续几次网络错误就放弃：3 次以内退避重试，第 4 次仍失败就发 loginFailed()
// （见 retryDeviceCodePoll()）。
static constexpr int kMaxPollRetries = 3;
static constexpr int kDeviceResponseLimit = 256 * 1024;
// 登录链每一发最多发几次。瞬时失败（单点超时、连接被掐）不该让整趟刷新失败：
// 每一发各自 15 秒（HttpClient::sendWithRetries），真连不上时最坏 45 秒后照样失败。
static constexpr int kAuthRequestAttempts = 3;
// NOTE: 值和 LauncherManager 的 kDefaultPlayerName 一致。那边用它兜底（调用方没给名字时），
// 这里是没有账户时的"名字"。两处都写死同一个字面量是因为它们各有各的来路，
// 谁都不该 include 对方 —— 改的时候一起改。
static constexpr const char kDefaultPlayerName[] = "Player";

AuthManager::EndpointOverrides g_endpointOverrides;

QString effectiveClientId() {
    return g_endpointOverrides.clientId.trimmed().isEmpty()
               ? QString::fromLatin1(kClientId)
               : g_endpointOverrides.clientId.trimmed();
}

QString effectiveOAuthTokenUrl() {
    return g_endpointOverrides.oauthTokenUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kOAuthTokenUrl)
               : g_endpointOverrides.oauthTokenUrl.trimmed();
}

QString effectiveOAuthDeviceCodeUrl() {
    return g_endpointOverrides.oauthDeviceCodeUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kOAuthDeviceCodeUrl)
               : g_endpointOverrides.oauthDeviceCodeUrl.trimmed();
}

/// 第一次轮询等多久。服务端给了 `interval`（秒）就照它来；测试可以压成毫秒。
int effectivePollIntervalMs(int serverIntervalSecs) {
    if (g_endpointOverrides.deviceCodePollIntervalMs > 0) {
        return g_endpointOverrides.deviceCodePollIntervalMs;
    }
    return qMax(1, serverIntervalSecs) * 1000;
}

/// `slow_down` 之后间隔加多少（RFC 8628 的 5 秒；测试可以压成毫秒）。
int slowDownStepMs() {
    return g_endpointOverrides.deviceCodeSlowDownStepMs > 0
               ? g_endpointOverrides.deviceCodeSlowDownStepMs
               : kSlowDownStepMs;
}

QString effectiveXboxLiveAuthUrl() {
    return g_endpointOverrides.xboxLiveAuthUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kXboxLiveAuthUrl)
               : g_endpointOverrides.xboxLiveAuthUrl.trimmed();
}

QString effectiveXstsAuthUrl() {
    return g_endpointOverrides.xstsAuthUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kXstsAuthUrl)
               : g_endpointOverrides.xstsAuthUrl.trimmed();
}

QString effectiveMinecraftLoginUrl() {
    return g_endpointOverrides.minecraftLoginUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kMinecraftLoginUrl)
               : g_endpointOverrides.minecraftLoginUrl.trimmed();
}

QString effectiveMinecraftProfileUrl() {
    return g_endpointOverrides.minecraftProfileUrl.trimmed().isEmpty()
               ? QString::fromLatin1(kMinecraftProfileUrl)
               : g_endpointOverrides.minecraftProfileUrl.trimmed();
}

/// NOTE: 这里只剩个**名字**：真正的结构在 HttpClient.hpp（那条同步请求的规矩、含"超时了
/// 要 abort、abort 之后别读正文"那一串）只有一份，登录链和皮肤接口共用。留这行别名
/// 是为了让下面那几十处调用点一个都不用动 —— 搬家的改动越小越不容易搬出 bug。
using HttpResult = HttpClient::Reply;

// 档案只能确认玩家身份。用同一 Minecraft 会话向档案服务同源查询 Java 版权益。
// 非大陆登录额外发一次请求，查询失败不阻止在线登录，也不授予新的离线资格。
std::optional<bool> checkJavaEntitlement(QNetworkAccessManager *manager, const QString &mcToken) {
    if (!RegionPolicy::restricted()) return std::nullopt;
    const QUrl url = QUrl(effectiveMinecraftProfileUrl()).resolved(
        QUrl(QStringLiteral("/entitlements/mcstore")));
    const auto reply = HttpClient::send(manager, url, HttpClient::Verb::Get, {}, {},
                                        mcToken.toUtf8(), 5000);
    const auto items = reply.json.value(QStringLiteral("items"));
    if (!reply.ok() || reply.status != 200 || reply.json.contains(QStringLiteral("error")) ||
        !items.isArray()) return std::nullopt;
    // 整份列表都能识别时才更新资格。空列表明确表示无权益，损坏的条目则保留上次结果。
    bool ownsJava = false;
    for (const auto &item : items.toArray()) {
        const QString name = item.toObject().value(QStringLiteral("name")).toString();
        if (name.isEmpty() || name != name.trimmed()) return std::nullopt;
        if (name == QLatin1String("game_minecraft") || name == QLatin1String("product_minecraft")) {
            ownsJava = true;
        }
    }
    return ownsJava;
}

/// 发一个 JSON 请求并同步等结果（登录链用的都是 GET/POST，所以这里就这一个开关）。
/// @param post true 发 POST（body 就是请求体），false 发 GET。
/// @param contentType 空则不加 Content-Type 头（GET 不需要）。
/// @param bearer 非空则加 Authorization: Bearer 头。
HttpResult sendJson(QNetworkAccessManager *manager, const QUrl &url, bool post,
                    const QByteArray &body, const QByteArray &contentType,
                    const QByteArray &bearer, int bodyLimit = HttpClient::kDefaultMaxBodyBytes) {
    // 超时用 HttpClient 那一份（kDefaultTimeoutMs，也是 15 秒），**不在这里再写一个常量**：
    // 写一份自己的值和它一样、名字不一样的常量，"15 秒"在仓库里就有两个出处 ——
    // 哪天有人只改了一处，登录链和皮肤接口的超时就会悄悄不一样，而这是
    // 只有网络慢的时候才看得出来、看出来了也未必查得到的那种差别。
    SecretRedactor::remember(QString::fromUtf8(bearer));
    auto result = HttpClient::sendWithRetries(
        manager, url, post ? HttpClient::Verb::Post : HttpClient::Verb::Get, body, contentType,
        bearer, HttpClient::kDefaultTimeoutMs, kAuthRequestAttempts, {}, bodyLimit);
    // Register newly issued Microsoft/Xbox/Minecraft tokens before any later error/log path.
    SecretRedactor::rememberCredentialFields(result.json);
    return result;
}

/// 失败时那句"…失败：<为什么>"。有网络层的错就说网络层的，否则说 HTTP 状态码。
QString httpFailureText(const HttpResult &result, const QString &what, const QUrl &url) {
    if (!result.networkError.isEmpty()) {
        // Qt 那句英文原文只进日志；端给用户的是「卡在哪台机器、接下来查什么」
        // （见 HttpClient::networkFailureText）。
        const QString tag = QStringLiteral("网络层失败：");  // i18n-ignore
        qWarning().noquote() << what << tag << SecretRedactor::redact(result.networkError);
        return HttpClient::networkFailureText(result, url, what);
    }

    // 429：限流。**必须**在下面那条通用分支之前拦下 —— 通用分支认的正是正文里那个
    // `error` 字段（Minecraft 服务 429 时它就是 "TOO_MANY_REQUESTS"），端给用户等于
    // 说了句他照做不了的话。文案只有一个出处，皮肤披风那条路说的是同一句。
    if (result.status == HttpClient::kStatusTooManyRequests) {
        return HttpClient::throttledText(what);
    }

    // 有些端点把原因写在正文里（Minecraft 服务是 errorMessage，Xbox 是 Message）。
    // 只认这几个字段、不把正文原样丢出去：正文里还有 traceId / path / 令牌之类的东西。
    // NOTE: 这一句是"HTTP 403"和"HTTP 403：Invalid app registration"的区别 —— 后者才是
    // 用户能拿去查、能照着做的那句话（真机上折在 login_with_xbox 时就是它）。
    for (const char *key : {"errorMessage", "Message", "error"}) {
        const QString detail = result.json.value(QString::fromLatin1(key)).toString();
        if (!detail.isEmpty()) {
            return QObject::tr("%1（HTTP %2）：%3").arg(what).arg(result.status).arg(SecretRedactor::redact(detail));
        }
    }
    return QObject::tr("%1（HTTP %2）。").arg(what).arg(result.status);
}

/// OAuth 令牌端点的失败正文长这样：{"error": "...", "error_description": "..."}。
/// 优先报 description —— invalid_grant 这种错误码对用户没有意义，描述里那句
/// "the user or administrator has not consented" 才有。**不**把正文原样丢出去：
/// 里面还有 trace id 之类的东西。
/// 正文怎么翻在 AuthManager::oauthErrorText() 里（纯函数，验证工程钉得住）；这里只管
/// 从响应正文里把两个字段取出来，以及"这压根不是 OAuth 的失败正文"那条分支。
QString oauthFailureText(const HttpResult &result, const QString &what, const QUrl &url) {
    const QString code = result.json.value("error").toString();
    if (code.isEmpty()) {
        return httpFailureText(result, what, url);
    }
    return AuthManager::oauthErrorText(code,
                                      SecretRedactor::redact(result.json.value("error_description").toString()), what);
}

/// XBL/XSTS 的 DisplayClaims.xui[0].uhs —— 账户在 Xbox 那边的标识（user hash）。
/// XSTS 的响应里也会带一遍，所以 XSTS 那步拿它覆盖 XBL 那步的值。
QString firstUserHash(const QJsonObject &json) {
    const QJsonArray xui = json.value("DisplayClaims").toObject().value("xui").toArray();
    return xui.isEmpty() ? QString() : xui.first().toObject().value("uhs").toString();
}
}  // namespace

AuthManager::AuthManager(QObject *parent)
    : QObject(parent),
      // NOTE: 默认玩家名**不是界面文案，别翻译** —— 它就是启动游戏时 --username 的
      // 值（离线与正版两条分支都取它），也是"还没登录"时的占位名字。
      // 登录成功之后会被档案里的真名替掉，见 applyMinecraftTokenData()。
      m_playerName(QString::fromLatin1(kDefaultPlayerName)),
      m_networkManager(new QNetworkAccessManager(this)) {
    // 开窗时把上次登录的账户读回来：底栏一上来就显示上次那个名字，而不是占位的 "Player"。
    // 这一句**不碰网络**（loadMinecraftTokenData() 只读一遍 QSettings、再解一层
    // DPAPI，见 TokenStore），
    // 所以放构造函数里是安全的 —— 要换令牌得走 loadSavedToken()，那会发请求。
    reloadStoredAccount();
}

// 写给玩家：账号页「添加账号」菜单里「微软账号」置灰时悬停的就是它，刷新正版账号失败时也弹它。
QString AuthManager::loginConfigurationError() {
    // 设备代码流程只需要一个客户端 ID：不要回调地址、不要 PKCE、不要本机监听。
    // 所以"配置有误"这一档只剩"没有客户端 ID"。
    // 问的是**最终会用到的那个**（effectiveClientId，测试把它指到假服务端时也算配好了）：
    // 判据和真正发请求那一句取同一个值，不会出现"说配好了、发出去的是空 ID"。
    if (effectiveClientId().trimmed().isEmpty()) {
        if (!AccountStore::offlineRestriction().isEmpty()) {
            return tr("此版本未配置微软登录，请使用支持微软登录的版本验证账号。");
        }
        return tr("此版本未配置微软登录。已保存的账号仍会保留，可使用离线账号进入游戏。");
    }
    return {};
}

bool AuthManager::loginMicrosoft() {
    if (m_finishingLogin) {
        // 令牌已经到手、正在走 Xbox/Minecraft 那条**同步**链。这时候再从中间插一轮登录进来，
        // 两趟的请求会叠在一起，而"谁最后写的盘"说不清 —— 旧代码靠回调处理函数的同一个
        // 判据挡这件事，回调没了之后这条链就是唯一的阻塞段。
        return false;
    }
    if (m_loginInFlight) {
        // 登录中再点一次 = 重开一轮。旧的一轮**当场作废**：它的 device_code 被丢掉，
        // 轮询一个请求都不会再发出去，也不发任何信号（它要等的那组代码已经不该再用了）。
        cancelLogin();
    }

    const QString configError = loginConfigurationError();
    if (!configError.isEmpty()) {
        emit loginFailed(configError);
        return false;
    }

    ++m_loginGeneration;
    const quint64 generation = m_loginGeneration;
    m_loginInFlight = true;
    // 新的一趟开始了，上一趟留下的"覆盖过微软槽"这一笔不许跟过来（见 finishLoginFailure()）。
    m_microsoftTokenOverwritten = false;
    m_consecutivePollFailures = 0;

    // 先发忙态：申请代码本身也是一次网络请求，界面在这几百毫秒里要有反应。
    emit loginStarted();

    QUrlQuery body;
    body.addQueryItem(QStringLiteral("client_id"), effectiveClientId());
    body.addQueryItem(QStringLiteral("scope"), QString::fromLatin1(kOAuthScope));

    const HttpResult result =
        sendJson(m_networkManager, QUrl(effectiveOAuthDeviceCodeUrl()), true,
                 body.query(QUrl::FullyEncoded).toUtf8(), "application/x-www-form-urlencoded",
                 QByteArray(), kDeviceResponseLimit);
    // 上面这一发是**同步**的（sendJson 里是内嵌事件循环），等它的这段时间里这一轮可能
    // 已经作废：用户点了取消，或者又点了一次登录（新一轮）。
    // NOTE: 这里**不调 resetLoginAttempt()** —— 被新一轮替换时，那几个成员已经是新那一轮的
    // 了，清掉等于把新一轮的代码也扔了。也不发任何信号：作废的那一轮不该再说一句话
    // （取消那条路的承诺见 cancelLogin()）。
    if (generation != m_loginGeneration) {
        return false;
    }
    if (!result.ok()) {
        const QString failure = result.bodyTooLarge
            ? tr("微软登录响应过大，已停止登录。")
            : oauthFailureText(result, tr("获取微软登录代码失败"), QUrl(effectiveOAuthDeviceCodeUrl()));
        resetLoginAttempt();
        emit loginFailed(failure);
        return false;
    }

    const QString deviceCode = result.json.value(QStringLiteral("device_code")).toString();
    const QString userCode = result.json.value(QStringLiteral("user_code")).toString();
    const QUrl verificationUri(result.json.value(QStringLiteral("verification_uri")).toString());
    const int expiresInSecs = result.json.value(QStringLiteral("expires_in")).toInt(0);
    const int serverIntervalSecs =
        result.json.value(QStringLiteral("interval")).toInt(kDefaultPollIntervalSecs);
    if (deviceCode.isEmpty() || userCode.isEmpty() || verificationUri.isEmpty() ||
        !verificationUri.isValid() || expiresInSecs <= 0) {
        resetLoginAttempt();
        emit loginFailed(tr("微软登录服务未返回登录代码。"));
        return false;
    }

    // device_code 是密钥材料（拿着它就能把令牌换走）：登记进脱敏表、只在内存里活着，
    // 取消或收尾时立刻清掉。
    SecretRedactor::remember(deviceCode);
    m_deviceCode = deviceCode;
    m_deviceCodeDeadlineMs =
        QDateTime::currentMSecsSinceEpoch() + static_cast<qint64>(expiresInSecs) * 1000;
    m_pollIntervalMs = effectivePollIntervalMs(serverIntervalSecs);

    // 接收方在这一句里把代码摆给用户（复制到剪贴板、打开验证页）。
    // NOTE: 那一头**可能当场取消**（浏览器打不开就是那条路，见 MainWindow::onDeviceCodeReady）：
    // 所以这里回来之后要再认一次这一轮还在不在，别往下排轮询。
    emit deviceCodeReady(userCode, verificationUri, expiresInSecs);
    if (!m_loginInFlight || m_deviceCode.isEmpty()) {
        return false;
    }
    schedulePoll(m_pollIntervalMs);
    return true;
}

void AuthManager::cancelLogin() {
    // 轮询作废：已经在路上的那一发答复回来时按这个号认出来、一句话都不说
    // （abort 之后它仍可能已经排进事件队列，见 handlePollReply()）。
    ++m_loginGeneration;
    resetLoginAttempt();
}

bool AuthManager::loginInFlight() const { return m_loginInFlight; }

void AuthManager::resetLoginAttempt() {
    stopPolling();
    m_deviceCode.clear();
    m_deviceCodeDeadlineMs = 0;
    m_consecutivePollFailures = 0;
    m_loginInFlight = false;
}

void AuthManager::stopPolling() {
    if (m_pollTimer != nullptr) {
        m_pollTimer->stop();
    }
    if (m_pollReply != nullptr) {
        // 先断开再 abort：abort 会让这一发当场 finished，别让它跑进处理函数里发信号。
        QObject::disconnect(m_pollReply, nullptr, this, nullptr);
        m_pollReply->abort();
        m_pollReply->deleteLater();
        m_pollReply = nullptr;
    }
}

void AuthManager::schedulePoll(int delayMs) {
    if (m_pollTimer == nullptr) {
        m_pollTimer = new QTimer(this);
        m_pollTimer->setSingleShot(true);
        connect(m_pollTimer, &QTimer::timeout, this, &AuthManager::pollDeviceToken);
    }
    m_pollTimer->start(qMax(0, delayMs));
}

void AuthManager::pollDeviceToken() {
    if (!m_loginInFlight || m_deviceCode.isEmpty()) {
        return;
    }
    // 本地判到期：服务端那个 expired_token 有时要等下一发才回，用户对着一组已经过期的
    // 代码继续输是被吊着。到点就不再发请求。
    if (QDateTime::currentMSecsSinceEpoch() >= m_deviceCodeDeadlineMs) {
        finishLoginFailure(tr("登录代码已过期，请重新登录。"));
        return;
    }

    // 轮询也占一拍「控制」额度（见 RequestBudget）：占不到就等一小会儿再来，
    // 这不计入失败次数 —— 那只是本机的调度，不是微软那边没答。
    auto lease = RequestBudget::tryAcquire(RequestBudget::Lane::Control);
    if (!lease) {
        schedulePoll(qMin(m_pollIntervalMs, 500));
        return;
    }

    QUrlQuery body;
    body.addQueryItem(QStringLiteral("grant_type"),
                      QStringLiteral("urn:ietf:params:oauth:grant-type:device_code"));
    body.addQueryItem(QStringLiteral("client_id"), effectiveClientId());
    body.addQueryItem(QStringLiteral("device_code"), m_deviceCode);

    QNetworkRequest request{QUrl(effectiveOAuthTokenUrl())};
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::SameOriginRedirectPolicy);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/x-www-form-urlencoded"));
    request.setRawHeader("Accept", "application/json");
    // 和同步那条路同一个超时（唯一出处见 HttpClient）：超时会让这一发 abort，
    // 从那之后的错误走"网络错误重试"那一支。
    request.setTransferTimeout(HttpClient::kDefaultTimeoutMs);

    QNetworkReply *reply = m_networkManager->post(request, body.query(QUrl::FullyEncoded).toUtf8());
    RequestBudget::attach(reply, lease);
    m_pollReply = reply;
    // 轮询等到 finished 才取正文，多收一字节区分「恰好到上限」和超限。
    reply->setReadBufferSize(kDeviceResponseLimit + 1);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > kDeviceResponseLimit && !reply->isFinished()) {
            reply->setProperty("wtfmlPollTooLarge", true);
            reply->abort();
        }
    });
    const quint64 generation = m_loginGeneration;
    connect(reply, &QNetworkReply::finished, this, [this, generation, reply] {
        if (m_pollReply == reply) {
            m_pollReply = nullptr;
        }
        handlePollReply(reply, generation);
        reply->deleteLater();
    });
}

void AuthManager::handlePollReply(QNetworkReply *reply, quint64 generation) {
    // 这一轮已经作废（取消 / 换了新的一轮）：答复里说什么都不算，也不发信号。
    if (generation != m_loginGeneration || !m_loginInFlight) {
        return;
    }

    if (reply->property("wtfmlPollTooLarge").toBool() ||
        reply->bytesAvailable() > kDeviceResponseLimit) {
        finishLoginFailure(tr("微软登录响应过大，已停止登录。"));
        return;
    }
    const QByteArray payload = reply->read(kDeviceResponseLimit);
    const QJsonObject json = QJsonDocument::fromJson(payload).object();
    // 先登记凭据，后面的日志和错误分支才不至于把它原样带出去。
    SecretRedactor::rememberCredentialFields(json);

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QNetworkReply::NetworkError networkError = reply->error();

    // "因安全原因拦截"和"账号被封"这两句微软写在 error_description（有的还在 message）里，
    // 没有固定错误码可认，所以认的是这两段原文。
    const QString bodyText = QString::fromUtf8(payload);
    if (bodyText.contains(QStringLiteral("Account security interrupt"), Qt::CaseInsensitive)) {
        finishLoginFailure(tr("该账号因安全原因无法登录，请前往微软账户页面查看详情。"));
        return;
    }
    if (bodyText.contains(QStringLiteral("service abuse"), Qt::CaseInsensitive)) {
        finishLoginFailure(tr("该账号已被微软封禁，无法登录。"));
        return;
    }

    const QString oauthCode = json.value(QStringLiteral("error")).toString();
    if (!oauthCode.isEmpty()) {
        // 仅正常等待授权时重置退避。未知错误需要累计，否则服务端一直报错也不会停止重试。
        const QString code = oauthCode.trimmed().toLower();
        if (code == QLatin1String("authorization_pending")) {
            m_consecutivePollFailures = 0;
            schedulePoll(m_pollIntervalMs);
            return;
        }
        if (code == QLatin1String("slow_down")) {
            m_consecutivePollFailures = 0;
            // RFC 8628 §3.5：把间隔加上去再继续 —— 不是失败，手里那组代码照旧有效。
            m_pollIntervalMs += slowDownStepMs();
            schedulePoll(m_pollIntervalMs);
            return;
        }
        if (code == QLatin1String("authorization_declined")) {
            finishLoginFailure(tr("已拒绝授权，登录已取消。"));
            return;
        }
        if (code == QLatin1String("expired_token") ||
            code == QLatin1String("bad_verification_code")) {
            finishLoginFailure(tr("登录代码已过期，请重新登录。"));
            return;
        }
        // 认不出来的错误码：按"未知错误"走退避重试，把服务端那句描述当原因。
        const QString description =
            SecretRedactor::redact(json.value(QStringLiteral("error_description")).toString());
        retryDeviceCodePoll(description.isEmpty() ? oauthCode : description);
        return;
    }

    if (status >= 200 && status < 300 &&
        !json.value(QStringLiteral("access_token")).toString().isEmpty()) {
        finishLoginWithToken(json, generation);
        return;
    }

    // 剩下的是网络错误和"答了但看不懂"（没有 error 字段、也没有令牌）那一档。
    const QString reason =
        networkError != QNetworkReply::NoError
            ? SecretRedactor::redact(reply->errorString())
            : (status > 0 ? tr("HTTP %1").arg(status) : tr("响应无法识别。"));
    retryDeviceCodePoll(reason);
}

void AuthManager::retryDeviceCodePoll(const QString &reason) {
    ++m_consecutivePollFailures;
    if (m_consecutivePollFailures > kMaxPollRetries) {
        finishLoginFailure(tr("无法连接微软登录服务：%1").arg(reason));
        return;
    }
    // 退避：第一次失败先等一个间隔，之后每次翻倍（上限 30 秒）。测试把间隔压到毫秒时，
    // 这条退避跟着一起缩，用例不用真的等几秒。
    // NOTE: 用 qint64 算：interval 是服务端给的，一个离谱的大值左移两次会溢出成负数
    // （负的等待时间等于立刻重发，那一发必然又被挡）。
    const qint64 backoff = qint64(m_pollIntervalMs) << (m_consecutivePollFailures - 1);
    schedulePoll(static_cast<int>(qMin<qint64>(backoff, 30000)));
}

void AuthManager::finishLoginWithToken(const QJsonObject &tokenData, quint64 generation) {
    // 轮询到此为止：下面那条链是同步的（一条条发请求），定时器再响一次就会在链中间
    // 重新开始一轮轮询。
    stopPolling();

#ifdef Q_OS_LINUX
    const QString microsoftToken = tokenData.value(QStringLiteral("access_token")).toString();
    if (microsoftToken.isEmpty() || tokenData.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
        finishLoginFailure(tr("微软登录服务未返回完整的令牌。"));
        return;
    }
    QString failure;
    PendingLogin pending;
    bool saved = false;
    {
        QScopedValueRollback guard(m_finishingLogin, true);
        if (runMinecraftChain(microsoftToken, &failure, {}, nullptr, &pending) &&
            generation == m_loginGeneration) {
            saved = AccountStore::saveMicrosoftLogin(tokenData, pending.minecraft, &failure);
            if (!saved) failure = tr("微软授权已完成，但无法保存本次登录凭据。%1").arg(failure);
        }
    }
    if (generation != m_loginGeneration) return;
    if (!saved) {
        finishLoginFailure(failure);
        return;
    }
    if (!applyMinecraftTokenData(pending.minecraft)) {
        finishLoginFailure(tr("Minecraft 登录服务未返回令牌。"));
        return;
    }
    m_usedExistingToken = false;
    const bool wasMarked = m_needsRelogin;
    m_needsRelogin = false;
    m_lastRefreshFailureKind = RefreshFailureKind::None;
    emit playerProfileFetched(m_uuid, pending.profileBody);
    if (wasMarked) emit needsReloginChanged();
#else
    QString microsoftToken;
    QString failure;
    if (!adoptMicrosoftToken(tokenData, &microsoftToken, &failure)) {
        finishLoginFailure(failure);
        return;
    }

    // 前半段成功、后半段失败时盘上会留着微软那份令牌（换到它就落盘了，见
    // adoptMicrosoftToken()），**但 Minecraft 令牌和玩家名一个都不写** —— 那份微软令牌
    // 单独用不了，它是"下次续期用的凭据"，不是"已登录"。
    bool chained = false;
    {
        // 链走的时候挡一下"从外面再开一轮登录"（见 loginMicrosoft() 开头那个判据）。
        QScopedValueRollback guard(m_finishingLogin, true);
        chained = runMinecraftChain(microsoftToken, &failure);
    }
    if (generation != m_loginGeneration) {
        // 链在走的时候这一轮被取消了（取消那个条件是在内嵌事件循环里排进来的，所以链
        // 跑完了才知道）。链上已经发出去的请求收不回来，可**盘不能停在半路**：
        // adoptMicrosoftToken() 已经把微软槽换成新账号的、minecraft 槽清空，链又把
        // minecraft 槽写上了 —— 而这次登录一个信号都没发。照 finishLoginFailure() 那一套
        // 把它退回"没登录"：两个槽都清掉（上一个账号的凭据在列表里，切回来一键的事），
        // 内存跟着盘走。**一个信号都不发** —— 取消之后不许再冒出一句成功或失败。
        TokenStore::clear(TokenStore::microsoftKey());
        TokenStore::clear(TokenStore::minecraftKey());
        m_microsoftTokenOverwritten = false;
        resetLoginAttempt();
        if (!AccountStore::isOffline(AccountStore::activeUuid())) {
            reloadStoredAccount();
        }
        return;
    }
    if (!chained) {
        finishLoginFailure(failure);
        return;
    }

#endif
    resetLoginAttempt();
    qInfo().noquote() << "登录成功：" << m_playerName;
    emit loginSucceeded(m_playerName);
}

void AuthManager::finishLoginFailure(const QString &failureMessage) {
    // 这一趟开头的 adoptMicrosoftToken() 已经把盘上那份 Minecraft 凭据清掉了
    // （那是有意的一步，为的是不让"旧账号的 uuid 配新账号的刷新令牌"
    // 这种错配留在盘上）。可 **m_uuid / m_playerName / m_accessToken 是另一份**，
    // 谁都没去动它 —— 于是盘上写着"没登录"、内存里还登着上一个账号：
    // · 底栏左下照旧显示上一个账号，而点启动时那句判据（offlineIdentity()，
    // 读的是盘）走的是"在线"那一支；
    // · 接着 loadSavedToken() 会拿 microsoft 槽里那份**新账号**的刷新令牌换出
    // 新账号来 —— 一次"失败"的登录，点一下启动就悄悄成了另一个人的登录。
    // reloadStoredAccount() 正是"内存跟着盘走"的唯一出处（切账号那条路用的是它），
    // 盘上那份刚被清空 ⇒ 它会退回未登录。
    //
    // NOTE: 当前账号是**离线账号**时不能走那一句：盘上那份凭据本来就没被动过
    // （离线账号没有凭据），而 reloadStoredAccount() 会把 m_playerName 抹成
    // 占位值 "Player"，底栏那句"离线登录"照旧说着 —— 名字和身份当场对不上，
    // 启动参数里 --username 也会变成 Player。那种情况什么都不用做。
    //
    // 另一处同样要堵：**盘上那份微软令牌也得清掉**，否则整件事根本没防住。
    //
    // 上面那两个"点一下启动就悄悄成了另一个人的登录"里，作祟的不是内存那份身份，
    // 而是**盘上的微软槽** —— 而 loadSavedToken() 读的正是盘：
    // · 这一趟 adoptMicrosoftToken() 已经把微软槽覆盖成**新账号 B** 的
    // 刷新令牌了（清掉 minecraft 槽，紧接着写微软槽）；
    // · runMinecraftChain() 失败 ⇒ minecraft 槽是空的，而微软槽里躺着 B 的凭据
    // （上面那句"盘上留着微软那份、好把链重放一遍"说的就是它）；
    // · 于是 reloadStoredAccount() 把**内存**退回"未登录"之后，用户点一下启动：
    // loadSavedToken() → minecraft 槽是空的 ⇒ 走 refreshMinecraftToken() ⇒
    // **从微软槽读出 B 的刷新令牌**，换出 B 的 Minecraft 令牌起游戏，收尾那句
    // captureActive() 还会把 B 补进账号列表 —— 一次报过"登录失败"的登录，
    // 一步就悄悄成了另一个人的登录，屏幕上全程没有任何提示。
    // ⇒ 既然这次失败**换过人**（m_microsoftTokenOverwritten），微软槽就得跟 minecraft
    // 槽一样清干净：盘上只剩"没登录"这一种状态，和内存、和界面上那句"登录失败"
    // 三边对齐。不清的话，清掉 minecraft 槽这道闸只拦住了"两个槽错配"，
    // "指针说是 A、槽里是 B"这个错配只是往上挪了一层。
    //
    // NOTE: **只在换过人时清**（就是上面那一位存在的理由）。refreshMinecraftToken()
    // 那条路（续期，不是登录）也会覆盖微软槽，但它覆盖的是**同一个账号**的
    // 令牌，清掉等于把一份好好的凭据扔了 —— 那条路也不走这里（它失败只是把
    // errorMessage 交回调用方）。
    // NOTE: 代价是**"把链重放一遍"这个方便没了**（B 那份刷新令牌被清掉，用户得重新登录
    // 一次）。这是有意的取舍：那个"方便"的实质就是**本次启动时按一份
    // 谁也认不出来的凭据换身份**，而"不静默改用户的东西"是这个启动器的硬规矩
    // （不静默换 Java、不静默改内存都是同一条）。真要重放，日志里那次失败的
    // 原因照旧写着。
    // NOTE: 上一个账号（A）的凭据**不会因此丢** —— 这一趟开头的 captureActive()
    // 已经先把它收进账号列表了（见 adoptMicrosoftToken() 那道闸），切回来一键的事。
    // 这一句**不看在用的是哪种账号**（离线也一样要清）：离线时候选不上启动那条路
    // 只是因为 offlineIdentity() 拦着不许读凭据，可盘上那份凭据是**真的**躺着的 ——
    // 哪天用户加了个在线账号再用一次「刷新档案」之类读盘的地方，它照样会被翻出来。
    // 换了人又没换到底的凭据，一个字节都不该留。
    if (m_microsoftTokenOverwritten) {
        TokenStore::clear(TokenStore::microsoftKey());
        m_microsoftTokenOverwritten = false;
        qWarning().noquote()
            << QCoreApplication::translate("AuthManager", "账号切换未完成。已清除本次登录获取的微软令牌，请重新登录。");
    }
    const QString activeAfterFailure = AccountStore::activeUuid();
    if (!AccountStore::isOffline(activeAfterFailure)) {
        reloadStoredAccount();
    }
    resetLoginAttempt();
    qWarning().noquote() << "登录失败：" << failureMessage;
    emit loginFailed(failureMessage);
}

QString AuthManager::loadSavedToken(QString *errorMessage) {
    // 刷新失败时的两条路：盘上那份还能用就**沿用它**（不降级成离线），否则按失败交回。
    // 原因照样写进 errorMessage，调用方拿得到；usedExistingToken() 让界面能补一句提示。
    const auto reuseOrFail = [this, errorMessage](const QString &failure) {
        if (errorMessage != nullptr) {
            *errorMessage = failure;
        }
        if (!canReuseStoredSession()) {
            return QString();
        }
        m_usedExistingToken = true;
        const QString tag = QStringLiteral("刷新失败，沿用现有登录：");  // i18n-ignore
        qWarning().noquote() << tag << failure;
        return m_accessToken;
    };

#ifdef Q_OS_LINUX
    if (!AccountStore::onlineSlotSelected()) {
        if (errorMessage != nullptr) {
            *errorMessage = tr("未找到完整的登录信息，请重新登录。");
        }
        return {};
    }
#endif
    // 统一按 6 小时窗口：盘上令牌剩余有效期 >= 6 小时才直接用，不足 6 小时或已过期就刷新。
    // 先 reloadStoredAccount() 确保内存与盘上一致（即使后面刷新失败，本地档案与现有令牌仍保留）。
    reloadStoredAccount();
    // 第三方账号不按"离到期还剩多久"判：Yggdrasil 没有可信的本地到期时刻，而且每次启动都要
    // 重验一遍服务器元数据，不能只相信登录那一刻的结果。一次启动多两发小请求。
    if (m_accountKind == AccountKind::Authlib) {
        QString failure;
        if (!refreshAuthlibSession(&failure)) {
            return reuseOrFail(failure);
        }
        return m_accessToken;
    }
    if (m_tokenExpiry.isValid() && tokenSecondsLeft() >= tokenRefreshWindowSecs) {
        m_lastRefreshFailureKind = RefreshFailureKind::None;
        return m_accessToken;
    }

    QString failure;
    if (!refreshMinecraftToken(&failure)) {
        return reuseOrFail(failure);
    }
    return m_accessToken;
}

/// 刷新失败时能不能沿用盘上那份会话。
///
/// 只有**网络类**失败才谈得上沿用：凭据失效（ReloginRequired）意味着盘上那份已经不能用了。
/// 微软账号看令牌还剩多少秒（还剩就用，过期了就没得用）；第三方账号没有可信的到期时刻，
/// 看的是 agent 那一发参数在不在 —— 刷新失败时它会按盘上那份 jar 装回来
/// （见 refreshAuthlibSession()），不在就说明这台机器上根本没有可用的 agent。
bool AuthManager::canReuseStoredSession() const {
    if (m_lastRefreshFailureKind != RefreshFailureKind::Network || m_accessToken.isEmpty()) {
        return false;
    }
    if (m_accountKind == AccountKind::Authlib) {
        return !m_authlibAgentArgs.isEmpty();
    }
    return tokenSecondsLeft() > 0;
}

AuthManager::RefreshFailureKind AuthManager::classifyRefreshFailure(
    int status, const QString &networkError, const QString &oauthError) {
    if (!networkError.isEmpty() || status <= 0) {
        return RefreshFailureKind::Network;
    }
    if (status == HttpClient::kStatusTooManyRequests || status >= 500) {
        return RefreshFailureKind::Network;
    }
    const QString code = oauthError.trimmed().toLower();
    if (code == QLatin1String("temporarily_unavailable") ||
        code == QLatin1String("server_error")) {
        return RefreshFailureKind::Network;
    }
    if (code == QLatin1String("invalid_grant") ||
        code == QLatin1String("interaction_required") ||
        code == QLatin1String("login_required") ||
        code == QLatin1String("consent_required") ||
        code == QLatin1String("unauthorized_client") ||
        code == QLatin1String("invalid_client")) {
        return RefreshFailureKind::ReloginRequired;
    }
    if (status == 401) {
        return RefreshFailureKind::ReloginRequired;
    }
    return RefreshFailureKind::Other;
}

void AuthManager::setEndpointOverridesForTest(const EndpointOverrides &overrides) {
    g_endpointOverrides = overrides;
}

int AuthManager::tokenSecondsLeft() const {
    // m_tokenExpiry 只在 applyMinecraftTokenData() 认下盘上那份凭据时才被写上（而且已经
    // 减掉那 30 秒余量）。认不下来 = 没有可用的到期时刻 = -1（"该换一张了"，见头里那段）。
    if (!m_tokenExpiry.isValid()) {
        return -1;
    }
    // **夹到 int 里再返回**：secsTo() 是 qint64，而盘上那个 expires_at 是别人给的字节 ——
    // 一个离谱的远期时刻（几百年的那种）会让这个转换溢出成负数，于是"剩得远远够用"
    // 会被读成"已经不剩了"，调用方就会去换一张根本不需要换的令牌（溢出之后取到的是
    // 负值）。负数那一头也夹到 0："已经过期"和"剩 0 秒"对调用方
    // 是同一件事，而 -1 这个哨兵只留给"根本没有可用时刻"那一档。
    const qint64 left = QDateTime::currentDateTimeUtc().secsTo(m_tokenExpiry);
    const qint64 cap = std::numeric_limits<int>::max();
    return static_cast<int>(qBound(qint64(0), left, cap));
}

bool AuthManager::refreshMinecraftToken(QString *errorMessage) {
    const auto fail = [errorMessage](const QString &message) {
        if (errorMessage != nullptr) {
            *errorMessage = message;
        }
        return false;
    };

    m_lastRefreshFailureKind = RefreshFailureKind::None;
    // 第三方账号走自己那条链（validate → refresh），不碰微软的 refresh_token。
    if (m_accountKind == AccountKind::Authlib) {
        QString failure;
        if (!refreshAuthlibSession(&failure)) {
            return fail(failure);
        }
        return true;
    }
    const QString refreshToken = loadMicrosoftTokenData().value("refresh_token").toString();
    SecretRedactor::remember(refreshToken);
    const QString refreshUuid = AccountStore::activeUuid();
    if (refreshToken.isEmpty()) {
        m_lastRefreshFailureKind = RefreshFailureKind::ReloginRequired;
        const QString targetUuid = !refreshUuid.isEmpty() ? refreshUuid : m_uuid;
        if (!targetUuid.isEmpty() && !AccountStore::isOffline(targetUuid)) {
            m_needsRelogin = true;
            persistNeedsRelogin(targetUuid, true);
        }
        return fail(tr("未找到完整的登录信息，请重新登录。"));
    }

    QString microsoftToken;
    QString failure;
    RefreshFailureKind failureKind = RefreshFailureKind::Other;
    const bool refreshed = requestMicrosoftTokenRefresh(refreshToken, &microsoftToken, &failure,
                                                        refreshUuid, &failureKind);
    const bool chained =
        refreshed && runMinecraftChain(microsoftToken, &failure, refreshUuid, &failureKind);
    if (refreshed && !chained) {
        // 微软那一份已经换新（refresh_token 可能跟着轮换），链却没走完：把新的收进账号列表。
        // 不收的话列表里留着的是**旧的那张**，切走再切回时它会复活 —— 而微软已经把它作废了，
        // 下一次刷新就是 invalid_grant，账号被永久标成「需要重新登录」。
        if (refreshUuid.isEmpty() || AccountStore::activeUuid() == refreshUuid) {
            QString captureError;
            if (!AccountStore::captureActive(&captureError)) {
                qWarning().noquote() << "刷新失败，没能把新的微软令牌写回账号列表：" << captureError;  // i18n-ignore
            }
        }
    }
    if (!chained) {
        m_lastRefreshFailureKind = failureKind;
        if (failureKind == RefreshFailureKind::ReloginRequired) {
            const QString targetUuid = !refreshUuid.isEmpty() ? refreshUuid : m_uuid;
            m_needsRelogin = true;
            if (!targetUuid.isEmpty() && !AccountStore::isOffline(targetUuid)) {
                persistNeedsRelogin(targetUuid, true);
            }
        }
        // 走到这儿的原因多数是网络或者账户本身的问题，写一行给命令行看
        // （用户那边由调用方弹窗，见 loadSavedToken() 的 errorMessage）。
        qWarning().noquote() << "刷新登录失败：" << failure;
        return fail(failure);
    }

    m_lastRefreshFailureKind = RefreshFailureKind::None;
    m_needsRelogin = false;

    // 刷新出来的新令牌**要写回列表里那份副本**。
    // 列表里那份是"切回这个账号"时的唯一来路（见 AccountStore 文件头那种两栏结构）；
    // 不写回的话，活动槽里的 refresh_token 每隔几天就刷新一轮，列表里那份却停在登录
    // 那一天。切走再切回来
    // 把那份旧的写回活动槽，轻的是一次白刷新（微软那边已经轮换作废了），重的就只能重新登录。上面两个 store*TokenData() 已经把新令牌放进活动槽了，这里搬的就是新的。
    //
    // NOTE: 收不进列表**不算这次刷新失败**：活动槽里那份是好的、游戏照常能启动，
    // 为一件"备份没更新"的事拦住启动不值得（原因写一行日志）。
    // 收之前再认一次人（见上面 refreshUuid 那段）。切换过的话活动槽已经不是
    // 这一趟刷的那个人了，这时 captureActive() 收进去的会是新旧混着的一对 —— 不收。
    if (refreshUuid.isEmpty() || AccountStore::activeUuid() == refreshUuid) {
        QString captureError;
        if (!AccountStore::captureActive(&captureError)) {
            qWarning().noquote() << "刷新成功，但没能把凭据写回账号列表：" << captureError;
        }
    } else {
        qWarning().noquote() << "刷新途中账号被切走了，这一趟不写回账号列表。";
    }
    return true;
}

void AuthManager::reloadStoredAccount() {
#ifdef Q_OS_LINUX
    const QString active = AccountStore::activeUuid();
    if (!AccountStore::onlineSlotSelected() || AccountStore::isOffline(active)) {
        setOfflinePlayer(AccountStore::nameOf(active));
        return;
    }
#endif
    m_lastRefreshFailureKind = RefreshFailureKind::None;
    m_usedExistingToken = false;
    // 换账号之后 agent 那一发要重新准备（它跟着旧账号的 apiRoot）；下一次拿令牌时重算。
    m_authlibAgentArgs.clear();
    // applyMinecraftTokenData() 认不下来（凭据缺字段）时**什么都不改** —— 那是"没读到"
    // 而不是"读到一份空的"，所以上一个人的名字得自己清掉，否则底栏会继续显示一个
    // 已经没有凭据的账号。
    if (!applyMinecraftTokenData(loadMinecraftTokenData())) {
        m_accessToken.clear();
        m_tokenExpiry = QDateTime();
        m_uuid.clear();
        m_playerName = QString::fromLatin1(kDefaultPlayerName);
        m_accountKind = AccountKind::None;
        m_authlibServerName.clear();
        m_authlibServerUrl.clear();
        m_needsRelogin = false;
    } else {
        m_needsRelogin = AccountStore::needsRelogin(m_uuid);
    }
}

QString AuthManager::playerName() const { return m_playerName; }

void AuthManager::setOfflinePlayer(const QString &name) {
    m_accessToken.clear();
    m_tokenExpiry = QDateTime();
    m_uuid.clear();
    m_playerName = name.isEmpty() ? QString::fromLatin1(kDefaultPlayerName) : name;
    // 离线身份没有在线那一半，也没有第三方那一半。
    m_accountKind = AccountKind::Offline;
    m_authlibServerName.clear();
    m_authlibServerUrl.clear();
    m_authlibAgentArgs.clear();
    m_lastRefreshFailureKind = RefreshFailureKind::None;
    m_usedExistingToken = false;
    m_needsRelogin = false;
}

bool AuthManager::loggedIn() const { return !m_uuid.isEmpty(); }

QString AuthManager::playerUuid() const { return dashedUuid(m_uuid); }

QString AuthManager::dashedUuid(const QString &raw) {
    QString hex = raw;
    hex.remove(QLatin1Char('-'));
    if (hex.size() != 32) {
        return QString();
    }

    QString out;
    out.reserve(36);
    for (int i = 0; i < hex.size(); ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) {
            out.append(QLatin1Char('-'));
        }
        out.append(hex.at(i));
    }
    return out;
}

QString AuthManager::oauthErrorText(const QString &code, const QString &description,
                                    const QString &what) {
    // 微软的描述尾巴是 "Trace ID: … Correlation ID: … Timestamp: …"：对用户没有意义，
    // 也和这个文件里别处的规矩一致（httpFailureText 只认几个字段、不把正文原样丢出去）。
    QString detail = description;
    const int traceAt = detail.indexOf(QStringLiteral("Trace ID:"));
    if (traceAt > 0) {
        detail = detail.left(traceAt).trimmed();
    }

    // 见头文件那条 NOTE：这张 refresh_token 属于**另一个应用**，换不出来是必然的，
    // 重试没有意义。说清"只能重新登录"，别让用户去查网络或者账号。
    if (description.contains(QStringLiteral("AADSTS70000"), Qt::CaseInsensitive)) {
        return tr("%1：登录凭据由另一个应用签发（AADSTS70000）。\n请重新登录以获取当前应用的凭据。")
            .arg(what);
    }

    if (!code.isEmpty()) {
        return tr("%1：%2").arg(what, detail.isEmpty() ? code : detail);
    }
    return QString();
}

QString AuthManager::xstsErrorMessage(qint64 xerr) {
    // 这些码来自 XSTS 的 401 响应正文（{"Identity":"0","XErr":2148916233,...}）。
    // 2148916233 是最常见的那个，而且它跟"买没买 Minecraft"完全无关 —— 很多人会以为
    // 自己游戏白买了，所以那句话要说清楚"去 xbox.com 登一次"这条路。
    // NOTE: 参数是 qint64：这些码超过 int 的范围（2148916233 > 2^31-1）。
    switch (xerr) {
        case 2148916227LL:
            return tr("此微软账号已被 Xbox Live 封禁，请更换账号。");
        case 2148916233LL:
            return tr("此微软账号尚未创建 Xbox 档案。\n请使用同一账号在 xbox.com 创建档案，再重新登录。");
        case 2148916235LL:
            return tr("Xbox Live 在此微软账号所属的国家或地区不可用。\n请更换账号，或检查微软账号的地区设置。");
        case 2148916236LL:
        case 2148916237LL:
            return tr("此账号需要验证年龄。请在 Xbox 官网完成成人验证后重新登录。");
        case 2148916238LL:
            return tr("此账号需要监护人授权。请由监护人将其加入 Microsoft 家庭组后重新登录。");
        default:
            return tr("XSTS 授权失败（错误码 %1）。").arg(xerr);
    }
}

QString AuthManager::appRegistrationHint(const QString &bodyMessage) {
    // login_with_xbox 的这条 403 很容易被当成"令牌不对、再登一次"，而它其实是**应用本身**
    // 的问题：同一个账户、同一张 XSTS 令牌，换一个被批准的应用 ID 立刻就能过。所以这句
    // 要写清三件事：账号没问题、卡在哪、下一步去哪做什么。
    if (!bodyMessage.contains(QStringLiteral("Invalid app registration"), Qt::CaseInsensitive)) {
        return QString();
    }

    return tr("该 Azure 应用尚未获准访问 Minecraft 登录服务。\n请由应用管理员在 https://aka.ms/mce-reviewappid 提交应用程序（客户端）ID。获批后可使用同一账号重新登录。");
}

#ifndef Q_OS_LINUX
bool AuthManager::adoptMicrosoftToken(const QJsonObject &tokenData, QString *accessToken,
                                      QString *errorMessage) {
    // 先保存旧会话。先前的 Minecraft 令牌和新微软令牌不得同时出现在活动槽。
    const QString currentUuid = AccountStore::activeUuid();
    if (!currentUuid.isEmpty() && !AccountStore::isOffline(currentUuid) &&
        (AuthlibClient::isAuthlibPayload(loadMinecraftTokenData()) ||
         !loadMicrosoftTokenData().value(QStringLiteral("refresh_token")).toString().isEmpty()) &&
        !AccountStore::captureActive(errorMessage)) {
        return false;
    }
    if (tokenData.value(QStringLiteral("access_token")).toString().isEmpty() ||
        tokenData.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
        *errorMessage = tr("微软登录服务未返回令牌。");
        return false;
    }
    if (!TokenStore::writeAccountState(tokenData, {}, currentUuid, errorMessage)) return false;
    // 从这一句起，盘上的微软槽已经是**新账号**的了。这一趟后面还有
    // runMinecraftChain() 那半截（XSTS + 换 Minecraft 令牌 + 拉档案），它会失败
    // （超时 / 429 / 那道 403 都算）。失败收尾时必须记得"这里换过人" —— 见
    // finishLoginFailure() 里失败那一支的 NOTE。
    m_microsoftTokenOverwritten = true;

    *accessToken = tokenData.value("access_token").toString();
    if (accessToken->isEmpty()) {
        *errorMessage = tr("微软登录服务未返回令牌。");
        return false;
    }
    return true;
}
#endif

bool AuthManager::requestMicrosoftTokenRefresh(const QString &refreshToken, QString *accessToken,
                                               QString *errorMessage,
                                               const QString &expectedActiveUuid,
                                               RefreshFailureKind *failureKind) {
    const QString clientId = effectiveClientId();
    if (clientId.isEmpty()) {
        if (errorMessage) *errorMessage = loginConfigurationError();
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    SecretRedactor::remember(refreshToken);
    if (refreshToken.isEmpty()) {
        *errorMessage = tr("登录凭据无法续期，请重新登录。");
        if (failureKind) *failureKind = RefreshFailureKind::ReloginRequired;
        return false;
    }

    QUrlQuery body;
    body.addQueryItem(QStringLiteral("client_id"), clientId);
    body.addQueryItem(QStringLiteral("refresh_token"), refreshToken);
    body.addQueryItem(QStringLiteral("grant_type"), QStringLiteral("refresh_token"));
    body.addQueryItem(QStringLiteral("scope"), kOAuthScope);

    const HttpResult result =
        sendJson(m_networkManager, QUrl(effectiveOAuthTokenUrl()), true,
                 body.query(QUrl::FullyEncoded).toUtf8(), "application/x-www-form-urlencoded",
                 QByteArray());
    if (!result.ok()) {
        *errorMessage =
            oauthFailureText(result, tr("刷新微软令牌失败"), QUrl(effectiveOAuthTokenUrl()));
        if (failureKind) {
            *failureKind = classifyRefreshFailure(
                result.status, result.networkError,
                result.json.value(QStringLiteral("error")).toString());
        }
        return false;
    }

    QJsonObject tokenData = result.json;
    // 刷新时微软**通常会**轮换 refresh_token，但没带新的那种情况也得撑住：不带就把原来
    // 那张留着。丢了它，下次过期就只能让用户重新登录一遍。
    if (tokenData.value("refresh_token").toString().isEmpty()) {
        tokenData.insert(QStringLiteral("refresh_token"), refreshToken);
    }
    if (!expectedActiveUuid.isEmpty() && AccountStore::activeUuid() != expectedActiveUuid) {
        *errorMessage = tr("刷新期间切换了账号，已取消刷新，原有登录信息已保留。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    if (!storeMicrosoftTokenData(tokenData)) {
        *errorMessage = tr("无法写入启动器设置，登录信息未保存。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }

    *accessToken = tokenData.value("access_token").toString();
    if (accessToken->isEmpty()) {
        *errorMessage = tr("微软登录服务未返回令牌。");
        if (failureKind) *failureKind = RefreshFailureKind::Network;
        return false;
    }
    return true;
}

bool AuthManager::runMinecraftChain(const QString &microsoftAccessToken, QString *errorMessage,
                                    const QString &expectedActiveUuid,
                                    RefreshFailureKind *failureKind, PendingLogin *fetched) {
    QString xblToken;
    QString userHash;
    if (!requestXboxLiveToken(microsoftAccessToken, &xblToken, &userHash, errorMessage,
                              failureKind)) {
        return false;
    }

    QString xstsToken;
    // XSTS 的响应里也会带一遍 uhs，以它为准（XBL 那步的 uhs 是同一个账户，但 XSTS 是
    // 真正授权给 Minecraft 的那一步，用它给的更稳妥）
    if (!requestXstsToken(xblToken, &xstsToken, &userHash, errorMessage, failureKind)) {
        return false;
    }

    QString mcToken;
    int expiresIn = 0;
    if (!requestMinecraftToken(userHash, xstsToken, &mcToken, &expiresIn, errorMessage,
                               failureKind)) {
        return false;
    }

    QString name;
    QString uuid;
    QByteArray profileBody;
    if (!fetchPlayerProfile(mcToken, &name, &uuid, errorMessage, failureKind, &profileBody)) {
        return false;
    }
    const auto ownsJava = checkJavaEntitlement(m_networkManager, mcToken);

    if (!expectedActiveUuid.isEmpty() && AccountStore::activeUuid() != expectedActiveUuid) {
        *errorMessage = tr("刷新期间切换了账号，已取消刷新，原有登录信息已保留。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    if (mcToken.isEmpty()) {
        *errorMessage = tr("Minecraft 登录服务未返回令牌。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    if (fetched) {
        // Linux 新登录由 saveMicrosoftLogin 在解锁后校验身份并备份仍无法解密的旧凭据。
        fetched->minecraft = QJsonObject{
            {QStringLiteral("access_token"), mcToken},
            {QStringLiteral("expires_at"), QDateTime::currentDateTimeUtc().addSecs(expiresIn).toString(Qt::ISODate)},
            {QStringLiteral("name"), name},
            {QStringLiteral("uuid"), uuid}
        };
        if (ownsJava.has_value()) fetched->minecraft.insert(AccountStore::javaEntitlementField, *ownsJava);
        fetched->profileBody = profileBody;
        return true;
    }
    if (!AccountStore::acceptsIdentity(uuid, {}, errorMessage)) {
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    if (!storeMinecraftTokenData(mcToken, expiresIn, name, uuid, ownsJava)) {
        *errorMessage = tr("无法写入启动器设置，登录信息未保存。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    // 登录和续期共用这一条链：档案响应里那份 `capes[]` 就是披风列表，直接交给下面接的
    // 缓存去落盘（不多发一笔请求）。身份核对过才发，换过账号的结果只归它自己那份文件。
    emit playerProfileFetched(uuid, profileBody);
    return true;
}

bool AuthManager::requestXboxLiveToken(const QString &microsoftAccessToken, QString *xblToken,
                                       QString *userHash, QString *errorMessage,
                                       RefreshFailureKind *failureKind) {
    QJsonObject properties;
    properties.insert(QStringLiteral("AuthMethod"), QStringLiteral("RPS"));
    properties.insert(QStringLiteral("SiteName"), QStringLiteral("user.auth.xboxlive.com"));
    // "d=" 前缀是 XBL 的写法：RpsTicket 可以是微软令牌，也可以是别处拿来的一张票据，
    // d= 指明这是前者（微软令牌）。
    properties.insert(QStringLiteral("RpsTicket"),
                      QStringLiteral("d=") + microsoftAccessToken);

    QJsonObject body;
    body.insert(QStringLiteral("Properties"), properties);
    body.insert(QStringLiteral("RelyingParty"), QStringLiteral("http://auth.xboxlive.com"));
    body.insert(QStringLiteral("TokenType"), QStringLiteral("JWT"));

    const HttpResult result =
        sendJson(m_networkManager, QUrl(effectiveXboxLiveAuthUrl()), true,
                 QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json",
                 QByteArray());

    if (!result.ok()) {
        *errorMessage =
            httpFailureText(result, tr("Xbox Live 认证失败"), QUrl(effectiveXboxLiveAuthUrl()));
        if (failureKind) {
            *failureKind = classifyRefreshFailure(result.status, result.networkError);
        }
        return false;
    }

    *xblToken = result.json.value(QStringLiteral("Token")).toString();
    *userHash = firstUserHash(result.json);
    if (xblToken->isEmpty() || userHash->isEmpty()) {
        *errorMessage = tr("Xbox Live 未返回认证令牌。");
        if (failureKind) *failureKind = RefreshFailureKind::Network;
        return false;
    }
    return true;
}

bool AuthManager::requestXstsToken(const QString &xblToken, QString *xstsToken, QString *userHash,
                                   QString *errorMessage, RefreshFailureKind *failureKind) {
    QJsonObject properties;
    properties.insert(QStringLiteral("SandboxId"), QStringLiteral("RETAIL"));
    properties.insert(QStringLiteral("UserTokens"), QJsonArray{xblToken});

    QJsonObject body;
    body.insert(QStringLiteral("Properties"), properties);
    body.insert(QStringLiteral("RelyingParty"), QStringLiteral("rp://api.minecraftservices.com/"));
    body.insert(QStringLiteral("TokenType"), QStringLiteral("JWT"));

    const HttpResult result =
        sendJson(m_networkManager, QUrl(effectiveXstsAuthUrl()), true,
                 QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json",
                 QByteArray());

    if (!result.ok()) {
        // 这一步的失败**几乎全是账户本身的问题**（没注册过 Xbox 账户、地区不支持、
        // 未成年……），所以正文里那个 XErr 才是要给用户看的东西
        const qint64 xerr =
            result.json.value(QStringLiteral("XErr")).toVariant().toLongLong();
        *errorMessage = xerr != 0 ? xstsErrorMessage(xerr)
                                  : httpFailureText(result, tr("XSTS 授权失败"),
                                                    QUrl(effectiveXstsAuthUrl()));
        if (failureKind) {
            *failureKind = xerr != 0 ? RefreshFailureKind::Other
                                     : classifyRefreshFailure(result.status, result.networkError);
        }
        return false;
    }

    *xstsToken = result.json.value(QStringLiteral("Token")).toString();
    const QString hash = firstUserHash(result.json);
    if (!hash.isEmpty()) {
        *userHash = hash;
    }
    if (xstsToken->isEmpty() || userHash->isEmpty()) {
        *errorMessage = tr("Xbox 未返回 XSTS 授权令牌。");
        if (failureKind) *failureKind = RefreshFailureKind::Network;
        return false;
    }
    return true;
}

bool AuthManager::requestMinecraftToken(const QString &userHash, const QString &xstsToken,
                                        QString *mcToken, int *expiresIn, QString *errorMessage,
                                        RefreshFailureKind *failureKind) {
    QJsonObject body;
    // 固定写法：XBL3.0 x=<user hash>;<XSTS 令牌>
    body.insert(QStringLiteral("identityToken"),
                QStringLiteral("XBL3.0 x=%1;%2").arg(userHash, xstsToken));

    const HttpResult result =
        sendJson(m_networkManager, QUrl(effectiveMinecraftLoginUrl()), true,
                 QJsonDocument(body).toJson(QJsonDocument::Compact), "application/json",
                 QByteArray());

    if (!result.ok()) {
        // 这一步的 403 有一种很具体的原因（应用没被 Mojang 批准），单独认出来说明白，
        // 别只回一句"HTTP 403"。
        const QString hint =
            appRegistrationHint(result.json.value(QStringLiteral("errorMessage")).toString());
        *errorMessage = hint.isEmpty() ? httpFailureText(result, tr("登录 Minecraft 服务失败"),
                                                        QUrl(effectiveMinecraftLoginUrl()))
                                       : hint;
        if (failureKind) {
            *failureKind = !hint.isEmpty()
                               ? RefreshFailureKind::Other
                               : classifyRefreshFailure(result.status, result.networkError);
        }
        return false;
    }

    *mcToken = result.json.value(QStringLiteral("access_token")).toString();
    *expiresIn = result.json.value(QStringLiteral("expires_in")).toInt(0);
    if (mcToken->isEmpty()) {
        *errorMessage = tr("Minecraft 登录服务未返回令牌。");
        if (failureKind) *failureKind = RefreshFailureKind::Network;
        return false;
    }
    return true;
}

bool AuthManager::fetchPlayerProfile(const QString &mcToken, QString *name, QString *uuid,
                                     QString *errorMessage, RefreshFailureKind *failureKind,
                                     QByteArray *profileBody) {
    const HttpResult result = sendJson(m_networkManager, QUrl(effectiveMinecraftProfileUrl()), false,
                                       QByteArray(), QByteArray(), mcToken.toUtf8());

    // 404 在这一步的意思很具体：令牌是好的，但这个账户没买过 Minecraft（或者买游戏的是
    // 另一个账户）。这条要单独说 —— 否则用户看到的是"登录失败"，会以为是密码或者网络问题。
    if (result.status == 404) {
        *errorMessage = tr("此微软账号无 Minecraft 游戏档案。\n请使用已购买游戏且已创建档案的账号登录。");
        if (failureKind) *failureKind = RefreshFailureKind::Other;
        return false;
    }
    if (!result.ok()) {
        *errorMessage = httpFailureText(result, tr("读取游戏档案失败"),
                                        QUrl(effectiveMinecraftProfileUrl()));
        if (failureKind) {
            *failureKind = classifyRefreshFailure(result.status, result.networkError);
        }
        return false;
    }

    *name = result.json.value(QStringLiteral("name")).toString();
    *uuid = result.json.value(QStringLiteral("id")).toString();
    if (name->isEmpty() || uuid->isEmpty()) {
        *errorMessage = tr("Minecraft 游戏档案缺少玩家名称。");
        if (failureKind) *failureKind = RefreshFailureKind::Network;
        return false;
    }
    if (profileBody != nullptr) {
        *profileBody = result.raw;
    }
    return true;
}

bool AuthManager::storeMicrosoftTokenData(const QJsonObject &tokenData) {
    // 微软那份要留的是 refresh_token（换新令牌全靠它）和 access_token（换 XBL 令牌用）。
    // 少任何一个，这份数据下次都用不了 —— 不如不写，免得盘上躺着一份坏凭据。
    if (tokenData.value(QStringLiteral("access_token")).toString().isEmpty() ||
        tokenData.value(QStringLiteral("refresh_token")).toString().isEmpty()) {
        qWarning() << "微软令牌响应里缺少 access_token 或 refresh_token，不落盘";
        return false;
    }

    QString failure;
    if (!TokenStore::writeJson(TokenStore::microsoftKey(), tokenData, &failure)) {
        qWarning().noquote() << "微软令牌写盘失败：" << failure;
        return false;
    }
    return true;
}

bool AuthManager::storeMinecraftTokenData(const QString &mcToken, int expiresIn,
                                          const QString &name, const QString &uuid,
                                          std::optional<bool> ownsJava) {
    QJsonObject tokenData;
    if (ownsJava.has_value()) tokenData.insert(AccountStore::javaEntitlementField, *ownsJava);
    tokenData.insert(QStringLiteral("access_token"), mcToken);
    // 盘上存**到期时刻**而不是 expires_in：下次开窗要判"还能不能用"，存秒数还得自己
    // 记住是什么时候存的。
    tokenData.insert(QStringLiteral("expires_at"),
                     QDateTime::currentDateTimeUtc().addSecs(expiresIn).toString(Qt::ISODate));
    tokenData.insert(QStringLiteral("name"), name);
    tokenData.insert(QStringLiteral("uuid"), uuid);

    if (mcToken.isEmpty() || name.isEmpty() || uuid.isEmpty()) return false;
#ifdef Q_OS_LINUX
    // 新登录走 saveMicrosoftLogin。刷新时若已切去离线账号，不能覆盖暂存凭据或抢回选择。
    if (!AccountStore::onlineSlotSelected()) return false;
#endif
    QString failure;
    if (!TokenStore::writeJson(TokenStore::minecraftKey(), tokenData, &failure)) {
        qWarning().noquote() << "Minecraft 令牌写盘失败：" << failure;
        return false;
    }
    if (!applyMinecraftTokenData(tokenData)) return false;
    m_needsRelogin = false;
    m_lastRefreshFailureKind = RefreshFailureKind::None;
    m_usedExistingToken = false;
    persistNeedsRelogin(uuid, false);
    return true;
}

void AuthManager::persistNeedsRelogin(const QString &uuid, bool required) {
    const bool before = AccountStore::needsRelogin(uuid);
    AccountStore::setNeedsRelogin(uuid, required);
    if (AccountStore::needsRelogin(uuid) != before) {
        emit needsReloginChanged();
    }
}

QJsonObject AuthManager::loadMicrosoftTokenData() const {
#ifdef Q_OS_LINUX
    if (!AccountStore::onlineSlotSelected()) return {};
#endif
    return TokenStore::readJson(TokenStore::microsoftKey());
}

QJsonObject AuthManager::loadMinecraftTokenData() const {
#ifdef Q_OS_LINUX
    if (!AccountStore::onlineSlotSelected()) return {};
    return TokenStore::readJsonChecked(TokenStore::minecraftKey(), nullptr, false);
#else
    return TokenStore::readJson(TokenStore::minecraftKey());
#endif
}

bool AuthManager::applyMinecraftTokenData(const QJsonObject &tokenData) {
    const QString accessToken = tokenData.value(QStringLiteral("access_token")).toString();
    const QString name = tokenData.value(QStringLiteral("name")).toString();
    const QString uuid = tokenData.value(QStringLiteral("uuid")).toString();
    if (accessToken.isEmpty() || name.isEmpty() || uuid.isEmpty()) {
        return false;
    }

    const QDateTime expiry =
        QDateTime::fromString(tokenData.value(QStringLiteral("expires_at")).toString(),
                              Qt::ISODate);
    // 提前 30 秒算过期：正好在过期那一刻发出去启动，游戏那边会拿到一张已经失效的令牌
    m_tokenExpiry = expiry.isValid() ? expiry.addSecs(-30) : QDateTime();
    SecretRedactor::remember(accessToken);
    m_accessToken = accessToken;
    m_playerName = name;
    m_uuid = uuid;
    // 账号种类由这份凭据自己决定：`kind: authlib` 是第三方，其余是微软。
    // 界面、启动参数（`-javaagent:`）和"能调哪些微软接口"三处都按它分流。
    const bool authlib = AuthlibClient::isAuthlibPayload(tokenData);
    m_accountKind = authlib ? AccountKind::Authlib : AccountKind::Microsoft;
    m_authlibServerName = authlib ? tokenData.value(QStringLiteral("server_name")).toString() : QString();
    m_authlibServerUrl = authlib ? tokenData.value(QStringLiteral("api_root")).toString() : QString();
    if (!authlib) {
        m_authlibAgentArgs.clear();
    }
    return true;
}


// ============================ 第三方认证账号 ============================
//
// 和微软那条链分开：第三方账号的凭据属于用户填的那台认证服务器（Yggdrasil），
// 换令牌靠 payload 里的 `client_token` + `api_root`，跟微软 / Xbox / Minecraft 那几步无关。
    // 服务器元数据在 AuthlibClient 里判，这里只按结果分流。

bool AuthManager::loginAuthlib(const QString &serverInput, const QString &username,
                               const QString &password, QString *errorMessage) {
    const auto fail = [errorMessage](const QString &message) {
        if (errorMessage != nullptr) {
            *errorMessage = message;
        }
        return false;
    };

    m_lastRefreshFailureKind = RefreshFailureKind::None;
    AuthlibClient::Failure failure = AuthlibClient::Failure::None;
    QString error;

    AuthlibServer server;
    if (!AuthlibClient::resolveServer(m_networkManager, serverInput, &server, &error, &failure,
                                      AuthlibClient::Resolution::Confirmed)) {
        m_lastRefreshFailureKind = failure == AuthlibClient::Failure::Network
                                       ? RefreshFailureKind::Network
                                       : RefreshFailureKind::Other;
        return fail(error);
    }

    AuthlibSession session;
    if (!AuthlibClient::login(m_networkManager, server, username, password, &session, &error,
                              &failure)) {
        // 密码错、没建角色、被服务器挡下都属于"这次登录没成"，不是"需要重新登录"。
        m_lastRefreshFailureKind = failure == AuthlibClient::Failure::Network
                                       ? RefreshFailureKind::Network
                                       : RefreshFailureKind::Other;
        return fail(error);
    }
    SecretRedactor::remember(session.accessToken);

    if (!AccountStore::addAuthlib(AuthlibClient::payload(server, session), &error)) {
        // 登录成功但存不下：把这枚刚发出来的令牌在服务器上撤掉，不留一枚没人用的。
        AuthlibClient::invalidate(m_networkManager, server, session);
        return fail(error);
    }

    reloadStoredAccount();
    m_needsRelogin = false;
    persistNeedsRelogin(session.uuid, false);
    qInfo().noquote() << "第三方认证登录成功：" << server.serverName << session.name;  // i18n-ignore
    return true;
}

bool AuthManager::refreshAuthlibSession(QString *errorMessage) {
    const auto fail = [errorMessage](const QString &message) {
        if (errorMessage != nullptr) {
            *errorMessage = message;
        }
        return false;
    };
    const auto markRelogin = [this](const QString &uuid) {
        m_needsRelogin = true;
        if (!uuid.isEmpty()) {
            persistNeedsRelogin(uuid, true);
        }
    };

    m_lastRefreshFailureKind = RefreshFailureKind::None;

    QJsonObject payload = loadMinecraftTokenData();
    m_authlibAgentArgs.clear();
    AuthlibSession session;
    AuthlibServer stored;
    if (!AuthlibClient::sessionFromPayload(payload, &session) ||
        !AuthlibClient::serverFromPayload(payload, &stored)) {
        m_lastRefreshFailureKind = RefreshFailureKind::ReloginRequired;
        markRelogin(AccountStore::activeUuid());
        return fail(tr("第三方账号的登录信息不完整，请重新登录。"));
    }

    // 网络类失败时把 agent 参数按**盘上那份 jar** 装回来（不联网，见 AuthlibClient::localAgentJar()）。
    // loadSavedToken() 开头会清空它，失败路径不装回来的话第三方账号就没有「沿用现有凭据」
    // 这条退路 —— 游戏起来也没有 -javaagent，等于白起。
    const auto keepAgentForReuse = [this, &stored] {
        if (m_lastRefreshFailureKind != RefreshFailureKind::Network) {
            return;
        }
        const QString jar = AuthlibClient::localAgentJar();
        if (!jar.isEmpty()) {
            m_authlibAgentArgs = QStringList{AuthlibClient::agentArgument(jar, stored.apiRoot)};
        }
    };

    // 1) 每次都重验一遍服务器。元数据可能变化，不能只相信登录那一刻的结果。
    AuthlibServer server;
    AuthlibClient::Failure kind = AuthlibClient::Failure::None;
    QString error;
    if (!AuthlibClient::resolveServer(m_networkManager, stored.apiRoot.toString(), &server, &error,
                                      &kind, AuthlibClient::Resolution::Confirmed)) {
        m_lastRefreshFailureKind = kind == AuthlibClient::Failure::Network
                                       ? RefreshFailureKind::Network
                                       : RefreshFailureKind::Other;
        keepAgentForReuse();
        return fail(error);
    }
    m_authlibServerName = server.serverName;
    m_authlibServerUrl = server.apiRoot.toString();

    // 2) 令牌还能用就用（validate 204）；403 才去换一张。
    bool valid = false;
    if (!AuthlibClient::validate(m_networkManager, server, session, &valid, &error, &kind)) {
        m_lastRefreshFailureKind = kind == AuthlibClient::Failure::Network
                                       ? RefreshFailureKind::Network
                                       : RefreshFailureKind::Other;
        keepAgentForReuse();
        return fail(error);
    }
    if (!valid) {
        AuthlibSession next;
        AuthlibClient::Failure refreshFailure = AuthlibClient::Failure::None;
        if (!AuthlibClient::refresh(m_networkManager, server, session, &next, &error, &refreshFailure)) {
            if (refreshFailure == AuthlibClient::Failure::Network) {
                m_lastRefreshFailureKind = RefreshFailureKind::Network;
                // validate 已明确拒绝这份凭据，续期断网也不能再沿用。
            } else {
                m_lastRefreshFailureKind = RefreshFailureKind::ReloginRequired;
                markRelogin(session.uuid);
            }
            return fail(error);
        }
        if (loadMinecraftTokenData() != payload) {
            m_lastRefreshFailureKind = RefreshFailureKind::Other;
            return fail(tr("刷新期间切换了账号，已取消刷新，原有登录信息已保留。"));
        }
        session = next;
        SecretRedactor::remember(session.accessToken);
        payload = AuthlibClient::payload(server, session);
        if (!AccountStore::addAuthlib(payload, &error)) {
            m_lastRefreshFailureKind = RefreshFailureKind::Other;
            return fail(tr("新令牌未能写入本地（%1）。").arg(error));
        }
    }

    // 3) agent：启动那一步要用，在这里准备好。下不下来就停在启动之前，别起一半再报。
    AuthlibClient::Failure agentFailure = AuthlibClient::Failure::None;
    if (!prepareAuthlibAgent(server, &error, &agentFailure)) {
        // 下载不下来是网络类（可重试、可用现有凭据），不是「去登录」那一句能解决的。
        m_lastRefreshFailureKind = agentFailure == AuthlibClient::Failure::Network
                                       ? RefreshFailureKind::Network
                                       : RefreshFailureKind::Other;
        keepAgentForReuse();
        return fail(error);
    }

    if (loadMinecraftTokenData() != payload) {
        m_authlibAgentArgs.clear();
        m_lastRefreshFailureKind = RefreshFailureKind::Other;
        return fail(tr("刷新期间切换了账号，已取消刷新，原有登录信息已保留。"));
    }
    if (!applyMinecraftTokenData(payload)) {
        m_lastRefreshFailureKind = RefreshFailureKind::ReloginRequired;
        markRelogin(session.uuid);
        return fail(tr("第三方账号的登录信息不完整，请重新登录。"));
    }
    m_needsRelogin = false;
    persistNeedsRelogin(session.uuid, false);
    m_lastRefreshFailureKind = RefreshFailureKind::None;
    return true;
}

bool AuthManager::resolveAuthlibServer(const QString &serverInput, AuthlibServer *out,
                                      QString *errorMessage, AuthlibClient::Failure *failure) {
    return AuthlibClient::resolveServer(m_networkManager, serverInput, out, errorMessage, failure);
}

bool AuthManager::prepareAuthlibAgent(const AuthlibServer &server, QString *errorMessage,
                                      AuthlibClient::Failure *failure) {
    const QString jar = AuthlibClient::ensureAgentJar(m_networkManager, errorMessage, failure);
    if (jar.isEmpty()) {
        m_authlibAgentArgs.clear();
        return false;
    }
    m_authlibAgentArgs = QStringList{AuthlibClient::agentArgument(jar, server.apiRoot)};
    return true;
}
