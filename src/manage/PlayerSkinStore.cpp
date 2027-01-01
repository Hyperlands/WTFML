/**
 * @file PlayerSkinStore.cpp
 * @brief 实现免鉴权的档案请求与内容寻址的贴图缓存。
 * @note 协议形状、缓存策略与"为什么不弹窗"都写在 .hpp 里，这里只实现。
 */

#include "PlayerSkinStore.hpp"
#include <QCoreApplication>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkProxyFactory>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>
#include <QtAlgorithms>
#include <QtConcurrent/QtConcurrentRun>
#include <utility>

#include "../util/AppPaths.hpp"
#include "../net/ControlGet.hpp"
#include "../auth/SkinApi.hpp"

namespace {

/// 免鉴权的档案端点。uuid 直接跟在后面（去掉横线的 32 位十六进制，见 uuidKey()）。
constexpr char kProfileEndpoint[] =
    "https://sessionserver.mojang.com/session/minecraft/profile/";

/// 这一个请求的超时。比 DownloadManager 的 30 s 短是有意的：那 30 s 是给几十兆的
/// jar/资源包的，而这是一张几 KB 的贴图和一份几 KB 的档案、而且是**可选**的外观请求
/// —— 真连不上就早点放弃、退回默认外观，不该拖着什么。
/// NOTE: 这两发走 ControlGet，所以这个数是**排队 + 传输**一起的预算，不是纯传输超时。
constexpr int kTransferTimeoutMs = 10000;
constexpr int kPublicRetryDelayMs = 5000;
// 皮肤和披风各自最多尝试三次，含排队和退避共用十秒截止。
constexpr int kTextureAttempts = 3;

/// 档案缓存文件的格式版本。将来格式变了就 +1，而**不认识的版本一律当读不懂** ——
/// 读侧返回 false 的效果是"退回默认外观 + 后台重新取一份"，比按错的格式解出一堆
/// 空字段要安全得多（和 wtfml.folders / wtfml.meta 同一条规矩）。
constexpr int kCacheVersion = 1;

/// 官方贴图那个 host。档案里解出来的地址**必须**指着它才去取（理由见 textureRequestUrl）。
constexpr char kTextureHost[] = "textures.minecraft.net";

/// 验证工程的地址覆盖（见 setEndpointOverrides）。空 = 官方地址。
QString g_profileBaseOverride;
QString g_textureBaseOverride;

QString withTrailingSlash(QString base) {
    if (!base.isEmpty() && !base.endsWith(QLatin1Char('/'))) base += QLatin1Char('/');
    return base;
}

/// 缓存文件里的键名。写成常量是为了和读侧共用同一个出处，不会一边改了另一边没跟。
const QString kVersionField = QStringLiteral("version");
const QString kSkinField = QStringLiteral("skin");
const QString kCapeField = QStringLiteral("cape");
const QString kVariantField = QStringLiteral("variant");

/// sessionserver 信封里的字段。
const QString kPropertiesField = QStringLiteral("properties");
const QString kNameField = QStringLiteral("name");
const QString kValueField = QStringLiteral("value");
/// 解出来那份档案里的字段。
const QString kTexturesField = QStringLiteral("textures");
const QString kSkinObjectField = QStringLiteral("SKIN");
const QString kCapeObjectField = QStringLiteral("CAPE");
const QString kUrlField = QStringLiteral("url");
const QString kMetadataField = QStringLiteral("metadata");
const QString kModelField = QStringLiteral("model");

}  // namespace

PlayerSkinStore::PlayerSkinStore(QObject *parent)
    : QObject(parent), m_network(new QNetworkAccessManager(this)), m_skinApi(new SkinApi(this)),
      m_skinsDir(AppPaths::skinsDir()) {
    m_publicRetry.setSingleShot(true);
    m_publicRetry.setTimerType(Qt::PreciseTimer);
    connect(&m_publicRetry, &QTimer::timeout, this, [this] {
        if (m_skinsDir == AppPaths::skinsDir()) requestPublicProfile(false);
    });
    connect(m_skinApi, &SkinApi::ownedCapesFinished, this,
            [this](const QString &key, const QString &error) {
                if (!isCurrentAccount(key)) return;
                // 登录、续期或账号页拿到的较新档案应当覆盖在途公开查询。
                m_publicRetry.stop();
                delete std::exchange(m_publicJob, nullptr);
                if (!error.isEmpty() || !applyAccountProfile()) requestPublicProfile(true);
            });
}

PlayerSkinProfile PlayerSkinStore::parseProfileJson(const QByteArray &body, QString *errorOut) {
    // 每条失败路径都要写 errorOut，所以包一层（别指望调用方去区分返回的空档案是
    // "没有披风"还是"整份档案没解出来"）。
    const auto fail = [errorOut](const QString &reason) {
        if (errorOut != nullptr) {
            *errorOut = reason;
        }
        return PlayerSkinProfile();
    };

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "档案不是有效的 JSON：%1").arg(parseError.errorString()));
    }

    // properties 是个数组，里面按 name 找 "textures" 那一条。**不假定它在第 0 位**：
    // 这个数组本来就是"属性"的通用容器（官方现在只放这一条，但不是协议保证）。
    QString encoded;
    const QJsonArray properties = document.object().value(kPropertiesField).toArray();
    for (const QJsonValue &value : properties) {
        const QJsonObject entry = value.toObject();
        if (entry.value(kNameField).toString() == QLatin1String("textures")) {
            encoded = entry.value(kValueField).toString();
            break;
        }
    }
    if (encoded.isEmpty()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "玩家档案缺少 textures 字段，未获取皮肤。"));
    }

    // 里面那层 base64 解出来才是真档案。
    // NOTE: 带上 AbortOnBase64DecodingErrors —— 默认那个选项**会跳过非法字符**，
    // 于是一段被截断的 base64 也能"成功"解出半截 JSON，报出来的错会指向
    // "JSON 解不动"而不是"base64 就是坏的"，白查一轮。
    const auto decoded = QByteArray::fromBase64Encoding(
        encoded.toLatin1(), QByteArray::Base64Encoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "textures 字段不是有效的 Base64 数据"));
    }

    const QJsonDocument inner = QJsonDocument::fromJson(decoded.decoded, &parseError);
    if (parseError.error != QJsonParseError::NoError || !inner.isObject()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "textures 解码后不是有效的 JSON：%1")
                        .arg(parseError.errorString()));
    }

    const QJsonObject textures = inner.object().value(kTexturesField).toObject();
    const QJsonObject skin = textures.value(kSkinObjectField).toObject();

    PlayerSkinProfile profile;
    profile.skinUrl = skin.value(kUrlField).toString();
    profile.capeUrl = textures.value(kCapeObjectField).toObject().value(kUrlField).toString();
    // metadata.model 只有纤细模型才有这个字段 —— **认不出来的一律当经典**，和
    // SkinModel::isSlimVariant() 同一条规矩（宁可画粗一点，也不要因为一个没见过的
    // 字符串把手臂画瘦）。
    profile.variant =
        skin.value(kMetadataField).toObject().value(kModelField).toString() == QLatin1String("slim")
            ? QStringLiteral("slim")
            : QStringLiteral("classic");

    if (profile.skinUrl.isEmpty()) {
        // 有档案但没皮肤地址：每个账号都有皮肤（没设过就是默认那套），所以这一定是
        // 协议变了。当成"解不出来"，别把一份没有皮肤的档案发出去。
        return fail(QCoreApplication::translate("PlayerSkinStore", "档案中无 SKIN.url"));
    }
    return profile;
}

PlayerSkinStore::ProfileFetchOutcome PlayerSkinStore::classifyProfileResponse(
    int httpStatus, const QByteArray &body, PlayerSkinProfile *parsed, QString *errorOut) {
    // 204 在这套协议里有两层意思：这个人查不到（已注销/打错的 uuid），以及**限流**。
    // 两者都不该被当成"错误"弹给用户看 —— 调用方那边的表现是"沿用上次的外观"。
    if (httpStatus == 204) {
        return ProfileFetchOutcome::NoSuchPlayer;
    }
    // 429 是**明说**的限流（HTTP 语义就是"请求太频繁"）。它不能跟着下面那条"别的状态码
    // 一律失败"走，否则限流一次就变成日志里一句"取档案失败（HTTP 429）"，而且那句话
    // 还会**每次刷新都再添一行**。204 那条路的降级方式对，差别只在"要不要退避"：
    // 204 含糊，429 说的是"你问得太勤"，所以要退避。
    if (httpStatus == 429) {
        return ProfileFetchOutcome::Throttled;
    }
    if (httpStatus != 200) {
        return ProfileFetchOutcome::Failed;
    }
    // 200 也可能是软的（代理返回一张网页、body 被截断），所以**必须**能解出皮肤才算 Ok。
    const auto profile = parseProfileJson(body, errorOut);
    if (profile.isEmpty()) return ProfileFetchOutcome::Failed;
    if (parsed) *parsed = profile;
    return ProfileFetchOutcome::Ok;
}

QString PlayerSkinStore::cachePathForUrl(const QString &url) {
    // 文件名就是 URL 的 sha1：贴图 URL 里那一段本来就是内容哈希，所以"同一个 URL"
    // 和"同一张图"是等价的 —— 这个缓存因此**永不失效**，不必存时间戳、也不必校验。
    const QByteArray digest = QCryptographicHash::hash(url.toUtf8(), QCryptographicHash::Sha1);
    return AppPaths::skinsDir() + QLatin1Char('/') + QString::fromLatin1(digest.toHex()) +
           QStringLiteral(".png");
}

QUrl PlayerSkinStore::textureRequestUrl(const QString &url) {
    const QUrl raw(url);
    // 只认官方那个 host。协议光看 scheme 是不够的 —— `https://<别人家>/x.png` 一样是
    // https，而地址是**外面**（我们解出来的档案）给的。host 不认得就当"这个地址不能取"。
    const QString expectedHost = g_textureBaseOverride.isEmpty()
                                     ? QLatin1String(kTextureHost)
                                     : QUrl(g_textureBaseOverride).host();
    if (!raw.isValid() || expectedHost.isEmpty() || raw.host() != expectedHost) {
        return QUrl();
    }
    const QString scheme = raw.scheme().toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) {
        return QUrl();
    }
    if (!g_textureBaseOverride.isEmpty()) {
        const QUrl base(g_textureBaseOverride);
        const auto port = [](const QUrl &url) {
            return url.port(url.scheme() == QLatin1String("https") ? 443 : 80);
        };
        // 本地夹具可能只提供 HTTP；不能强制升级成不存在的 TLS 服务。
        // 同时限定完整来源，避免仅比较 host 却放行其他端口。
        if (raw.scheme() != base.scheme() || port(raw) != port(base)) return {};
        return raw;
    }

    // NOTE: **官方档案里的贴图地址就是 http:// 的**（skin 和 cape 两条都是，
    // 存下来的 profile-*.json 里白纸黑字）。
    // 所以"不是 https 就拒"那条规矩的后果不是"挡掉被改过的档案"，而是**每一份真
    // 档案都被挡掉**：右栏永远画着默认外观、那句话永远说"取不到 <名字> 的皮肤"，
    // 而缓存目录里只躺着一份 profile-*.json、一张 .png 都没有。
    // 同一个内容寻址的地址，https 拿到的字节和 http 一模一样，所以这里升级掉它。
    QUrl target = raw;
    target.setScheme(QStringLiteral("https"));
    return target;
}

void PlayerSkinStore::setEndpointOverrides(const QString &profileBase,
                                           const QString &textureBase) {
    g_profileBaseOverride = profileBase.trimmed();
    g_textureBaseOverride = textureBase.trimmed();
}

QString PlayerSkinStore::textureUrlForHash(const QString &hash) {
    // hash 的形态就是官方那一串：64 位十六进制，**小写**（官方一律小写）。判据和 uuidKey()
    // 同一套（逐字符看、不是正则）：外面来的东西只放行认得出的形态。
    if (hash.size() != 64) {
        return QString();
    }
    for (const QChar ch : hash) {
        const bool isHex = (ch >= QLatin1Char('0') && ch <= QLatin1Char('9')) ||
                           (ch >= QLatin1Char('a') && ch <= QLatin1Char('f'));
        if (!isHex) {
            return QString();
        }
    }
    if (!g_textureBaseOverride.isEmpty())
        return withTrailingSlash(g_textureBaseOverride) + QStringLiteral("texture/") + hash;
    return QStringLiteral("https://") + QLatin1String(kTextureHost) +
           QStringLiteral("/texture/") + hash;
}

QString PlayerSkinStore::uuidKey(const QString &uuid) {
    QString key;
    key.reserve(32);
    for (const QChar ch : uuid) {
        if (ch == QLatin1Char('-')) {
            continue;
        }
        const bool isHex = (ch >= QLatin1Char('0') && ch <= QLatin1Char('9')) ||
                           (ch >= QLatin1Char('a') && ch <= QLatin1Char('f')) ||
                           (ch >= QLatin1Char('A') && ch <= QLatin1Char('F'));
        if (!isHex) {
            return QString();
        }
        key.append(ch.toLower());
    }
    return key.size() == 32 ? key : QString();
}

QString PlayerSkinStore::cachedProfilePath(const QString &uuid) {
    const QString key = uuidKey(uuid);
    if (key.isEmpty()) {
        // 认不出来就返回空串，**不**拼一个野路径出来：拼出来的那个名字会被当成
        // "某某人的档案"，而它其实谁都不是。
        return QString();
    }
    return AppPaths::skinsDir() + QLatin1Char('/') + QStringLiteral("profile-") + key +
           QStringLiteral(".json");
}

bool PlayerSkinStore::loadCachedProfile(const QString &uuid, PlayerSkinProfile *out) {
    const QString path = cachedProfilePath(uuid);
    if (path.isEmpty()) {
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        // 常态：第一次用这个账号。不是异常，也别打日志。
        return false;
    }
    const auto size = file.size();
    if (size <= 0 || size > RequestBudget::kDefaultBodyLimit) return false;
    const QJsonDocument document = QJsonDocument::fromJson(file.read(size));
    if (!document.isObject()) {
        return false;
    }
    const QJsonObject root = document.object();
    if (root.value(kVersionField).toInt() != kCacheVersion) {
        return false;
    }

    PlayerSkinProfile profile;
    profile.skinUrl = root.value(kSkinField).toString();
    profile.capeUrl = root.value(kCapeField).toString();
    profile.variant = root.value(kVariantField).toString();
    if (profile.skinUrl.isEmpty()) {
        return false;
    }
    // 手改文件会干的事：把 variant 写成一个没见过的词。当经典处理（同 parseProfileJson）。
    if (profile.variant != QLatin1String("slim")) {
        profile.variant = QStringLiteral("classic");
    }

    if (out != nullptr) {
        // 只在成功这一条路上写 out：失败时不动调用方手上那份（别用一个空值把它盖掉）。
        *out = profile;
    }
    return true;
}

bool PlayerSkinStore::saveProfile(const QString &uuid, const PlayerSkinProfile &profile,
                                  QString *errorOut) {
    const auto fail = [errorOut](const QString &reason) {
        if (errorOut != nullptr) {
            *errorOut = reason;
        }
        return false;
    };

    const QString path = cachedProfilePath(uuid);
    if (path.isEmpty()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "无法识别玩家 UUID，未缓存玩家档案"));
    }
    if (profile.isEmpty()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "档案中无皮肤，未保存"));
    }

    if (!QDir().mkpath(AppPaths::skinsDir())) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "无法创建目录 %1。")
                        .arg(QDir::toNativeSeparators(AppPaths::skinsDir())));
    }

    QJsonObject root;
    root.insert(kVersionField, kCacheVersion);
    root.insert(kSkinField, profile.skinUrl);
    root.insert(kCapeField, profile.capeUrl);
    root.insert(kVariantField, profile.variant);

    // QSaveFile：先写同目录的临时文件、commit() 时才改名覆盖。这份档案坏掉的后果是
    // "以后每次开窗都先画一遍默认外观再跳成真的"（能自愈，但很难看），而且它是每次
    // 刷新都要重写一遍的常写文件 —— 中断留下的半截 JSON 正是最容易撞上的那种坏。
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "无法写入 %1。").arg(QDir::toNativeSeparators(path)));
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        return fail(QCoreApplication::translate("PlayerSkinStore", "写入 %1 失败。").arg(QDir::toNativeSeparators(path)));
    }
    return true;
}

bool PlayerSkinStore::looksLikeSkinPng(const QByteArray &bytes) {
    // PNG 的定长开头：8 字节签名，接着 4 字节块长度 + "IHDR"，再往后 4+4 字节就是宽和高
    // （都是大端）。所以只读前 24 个字节就够判断"是不是一张 64 宽的皮肤图"。
    static const char kPngSignature[] = "\x89PNG\r\n\x1a\n";
    if (bytes.size() < 24 || bytes.left(8) != QByteArray(kPngSignature, 8)) {
        return false;
    }
    if (bytes.mid(12, 4) != QByteArrayLiteral("IHDR")) {
        return false;
    }
    const auto bigEndianInt = [&bytes](int offset) {
        return (static_cast<quint32>(static_cast<unsigned char>(bytes[offset])) << 24) |
               (static_cast<quint32>(static_cast<unsigned char>(bytes[offset + 1])) << 16) |
               (static_cast<quint32>(static_cast<unsigned char>(bytes[offset + 2])) << 8) |
               static_cast<quint32>(static_cast<unsigned char>(bytes[offset + 3]));
    };
    // 宽必须 64（皮肤贴图就是这么定的）；高 64 = 新格式、32 = 老格式
    // （见 SkinModel::completeLegacySkin()）。
    return bigEndianInt(16) == 64 && (bigEndianInt(20) == 64 || bigEndianInt(20) == 32);
}

bool PlayerSkinStore::withinThrottleBackoff(const QDateTime &throttledUntil,
                                            const QDateTime &now) {
    // 没被限流过的默认值是**无效**时间 —— 这条判据让"从没限流过"和"限流窗口已经过去"
    // 落在同一个分支上，不必再加一个布尔量去记"有没有被限流过"。
    if (!throttledUntil.isValid()) {
        return false;
    }
    return now < throttledUntil;
}

QUrl PlayerSkinStore::profileRequestUrl(const QString &key) {
    return QUrl((g_profileBaseOverride.isEmpty()
                     ? QLatin1String(kProfileEndpoint)
                     : withTrailingSlash(g_profileBaseOverride)) + key);
}

bool PlayerSkinStore::applyAccountProfile() {
    const auto *capes = m_skinApi->cachedCapes(m_accountKey, /*freshOnly=*/true);
    if (!capes) return false;
    const SkinSummary skin = m_skinApi->cachedSkin(m_accountKey);
    if (!textureRequestUrl(skin.url).isValid()) return false;
    QString capeUrl;
    for (const auto &cape : *capes) {
        if (!cape.active) continue;
        if (!textureRequestUrl(cape.url).isValid()) return false;
        capeUrl = cape.url;
        break;
    }
    emit profileReady(m_accountKey, {skin.url, capeUrl, skin.variant});
    return true;
}

bool PlayerSkinStore::selectAccount(const QString &uuid) {
    const QString key = uuidKey(uuid);
    const QString root = AppPaths::skinsDir();
    if (m_accountKey == key && m_skinsDir == root) return false;

    // 切到 B 时允许 A 的披风列表写回 A 的内存缓存。切回 A 或同号换目录时，
    // 取消仍在路上的旧 A 请求，避免它被新一轮当作自己的响应。
    if (m_skinsDir != root) m_skinApi->clearCapeCache();
    m_accountKey = key;
    m_skinsDir = root;
    cancelProfileRefresh();
    qDeleteAll(m_textureJobs);
    m_textureJobs.clear();
    return true;
}

bool PlayerSkinStore::isCurrentAccount(const QString &key) const {
    return !key.isEmpty() && key == m_accountKey && m_skinsDir == AppPaths::skinsDir();
}

void PlayerSkinStore::cancelProfileRefresh() {
    m_publicRetry.stop();
    delete std::exchange(m_publicJob, nullptr);
    m_skinApi->cancelCapeRequest(m_accountKey);
}

bool PlayerSkinStore::fetching(const QString &skinUrl) const {
    return m_publicJob || m_skinApi->capeRequestPending(m_accountKey) ||
           (!skinUrl.isEmpty() && m_textureJobs.contains(cachePathForUrl(skinUrl)));
}

void PlayerSkinStore::refreshForUuid(const QString &uuid, const QString &accessToken, bool reuseFresh) {
    selectAccount(uuid);
    if (m_accountKey.isEmpty() || m_skinApi->capeRequestPending(m_accountKey)) return;
    if (reuseFresh && m_skinApi->cachedCapes(m_accountKey, /*freshOnly=*/true)) {
        if (!applyAccountProfile() && !m_publicJob && !m_publicRetry.isActive()) requestPublicProfile(true);
        return;
    }
    if (!accessToken.isEmpty()) {
        // 手动刷新令牌成功后，先前发出的公开查询不能再覆盖账号档案。
        cancelProfileRefresh();
        m_skinApi->requestOwnedCapes(m_accountKey, accessToken);
    } else if (!m_publicJob && !m_publicRetry.isActive()) {
        requestPublicProfile(true);
    }
}

void PlayerSkinStore::requestPublicProfile(bool mayRetry) {
    const QString key = m_accountKey;
    const auto now = QDateTime::currentDateTimeUtc();
    if (withinThrottleBackoff(m_throttledUntil, now)) {
        if (mayRetry) m_publicRetry.start(int(now.msecsTo(m_throttledUntil)));
        emit profileUnavailable();
        return;
    }

    QNetworkRequest request(profileRequestUrl(key));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    m_publicJob = RequestBudget::ControlGet::start(
        this, m_network, request, kTransferTimeoutMs,
        [this, key, mayRetry](QNetworkReply *reply, const QString &jobError) {
            m_publicJob = nullptr;
            if (!isCurrentAccount(key)) return;
            if (!reply) {
                if (mayRetry) m_publicRetry.start(kPublicRetryDelayMs);
                emit failed(QCoreApplication::translate("PlayerSkinStore", "获取档案失败：%1").arg(jobError));
                return;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray body = reply->readAll();
            PlayerSkinProfile profile;
            QString error;
            const auto outcome = classifyProfileResponse(status, body, &profile, &error);
            if (outcome == ProfileFetchOutcome::NoSuchPlayer || outcome == ProfileFetchOutcome::Throttled) {
                if (outcome == ProfileFetchOutcome::Throttled) {
                    m_throttledUntil = QDateTime::currentDateTimeUtc().addMSecs(kThrottleBackoffMs);
                    qWarning().noquote()
                        << QCoreApplication::translate("PlayerSkinStore", "官方已限流（429），一分钟后重试，期间沿用上次的外观");
                } else {
                    qWarning().noquote()
                        << QCoreApplication::translate("PlayerSkinStore", "官方未查到此玩家的档案（204），沿用上次的外观");
                }
                if (mayRetry) m_publicRetry.start(kThrottleBackoffMs);
                emit profileUnavailable();
                return;
            }
            if (reply->error() != QNetworkReply::NoError || status != 200) {
                if (mayRetry && (HttpClient::transientReply(reply) ||
                                 reply->property(RequestBudget::kDeadlineExpiredProperty).toBool())) {
                    m_publicRetry.start(kPublicRetryDelayMs);
                }
                emit failed(QCoreApplication::translate("PlayerSkinStore", "获取档案失败（HTTP %1）：%2")
                                .arg(status).arg(reply->errorString()));
                return;
            }
            if (outcome == ProfileFetchOutcome::Failed) {
                emit failed(error);
                return;
            }
            const QString id = QJsonDocument::fromJson(body).object().value(QStringLiteral("id")).toString();
            if (uuidKey(id) != key || !textureRequestUrl(profile.skinUrl).isValid() ||
                (!profile.capeUrl.isEmpty() && !textureRequestUrl(profile.capeUrl).isValid())) {
                emit profileUnavailable();
                return;
            }
            emit profileReady(key, profile);
        });
}

void PlayerSkinStore::setAllowDirectTextures(bool enabled) {
    m_allowDirectTextures = enabled;
    // 关闭时，已经进入 Control 队列但尚未发出的最后一次请求也应跟随应用代理。
    if (m_directTextures) {
        m_directTextures->setProxy(QNetworkProxy(enabled ? QNetworkProxy::NoProxy : QNetworkProxy::DefaultProxy));
    }
}

bool PlayerSkinStore::isPublicTexture(const QUrl &target) {
    // 严格匹配完整地址，排除用户信息、查询串、片段、额外路径、非标准端口。
    if (!target.isValid() || target.hasQuery() || target.hasFragment() || !target.userInfo().isEmpty()) return false;
    const QString hash = target.path().section(QLatin1Char('/'), -1);
    const QString expected = textureUrlForHash(hash);
    if (expected.isEmpty() || target != QUrl(expected)) return false;
    if (g_textureBaseOverride.isEmpty()) return true;
    // 假服务器只允许回环地址。正式程序不加载测试覆盖。
    return target.host() == QStringLiteral("127.0.0.1") || target.host() == QStringLiteral("::1");
}

namespace {
bool isWebProxy(QNetworkProxy::ProxyType type) {
    return type == QNetworkProxy::HttpProxy || type == QNetworkProxy::Socks5Proxy;
}

// PAC 自动探测可能阻塞数百毫秒。后台只查询应用代理，管理器始终留在原线程。
void checkTextureProxy(QObject *job, QNetworkProxy::ProxyType type, const QUrl &target,
                       QDeadlineTimer deadline, const std::function<void(bool)> &resume) {
    if (type != QNetworkProxy::DefaultProxy) {
        resume(isWebProxy(type));
        return;
    }
    auto *watcher = new QFutureWatcher<bool>(job);
    // 系统 PAC 查询无法中止。到期时让原任务结算超时，晚回来的结果不能再派发或影响同图的新请求。
    auto *timeout = new QTimer(watcher);
    timeout->setSingleShot(true);
    timeout->setTimerType(Qt::PreciseTimer);
    QObject::connect(timeout, &QTimer::timeout, job, [resume] { resume(false); });
    QObject::connect(watcher, &QFutureWatcher<bool>::finished, job, [watcher, timeout, resume] {
        if (!timeout->isActive()) return;
        timeout->stop();
        resume(watcher->result());
    });
    timeout->start(int(deadline.remainingTime()));
    watcher->setFuture(QtConcurrent::run([target] {
        const auto routes = QNetworkProxyFactory::proxyForQuery(QNetworkProxyQuery(target));
        return !routes.isEmpty() && isWebProxy(routes.first().type());
    }));
}

} // namespace

bool PlayerSkinStore::retryableTextureFailure(int networkError, int status) {
    if (networkError == QNetworkReply::NoError || networkError == QNetworkReply::OperationCanceledError ||
        networkError == QNetworkReply::SslHandshakeFailedError ||
        networkError == QNetworkReply::ProxyAuthenticationRequiredError ||
        networkError == QNetworkReply::AuthenticationRequiredError) return false;
    if (status >= 300 && status < 500) return false;
    return HttpClient::transientError(networkError, status) ||
           networkError == QNetworkReply::ProxyConnectionRefusedError ||
           networkError == QNetworkReply::ProxyNotFoundError;
}

bool PlayerSkinStore::usableTexture(const QByteArray &bytes) const {
    return looksLikeSkinPng(bytes) && (!m_textureValidator || m_textureValidator(bytes));
}

void PlayerSkinStore::fetchTexture(const QString &url) {
    if (url.isEmpty()) {
        // "这个人没有披风"是常态（多数账号都没有），不是错误，什么都不做。
        return;
    }

    const QString cached = cachePathForUrl(url);
    // 命中缓存**同步**发信号，一个请求都不发（贴图 URL 就是内容哈希，本地有就等于
    // 已经拿到了）。调用方因此可以指望"这条路是即时的"：开窗那一瞬间把上次的外观
    // 零延迟地画出来，靠的就是它。
    if (m_textureJobs.contains(cached)) return;
    QFile existing(cached);
    if (existing.open(QIODevice::ReadOnly)) {
        const auto size = existing.size();
        if (size > 0 && size <= RequestBudget::kDefaultBodyLimit && usableTexture(existing.read(size))) {
            existing.close();
            emit textureReady(url, cached);
            return;
        }
    }

    // 地址来自**外面**（我们解出来的档案），所以取之前过一遍 textureRequestUrl()：
    // 它认官方那个 host，并把 http 升级成 https（**官方档案里的地址就是 http 的**，
    // 那一段是 真机上一张 .png 都没下下来才发现的）。
    // （贴图不走 BMCLAPI 镜像：那个镜像只镜像 launchermeta/libraries/resources 那三个
    // host，贴图不在其中，拼出来的地址是假的。）
    const QUrl target = textureRequestUrl(url);
    if (!target.isValid()) {
        emit failed(QCoreApplication::translate("PlayerSkinStore", "贴图地址不可用：%1").arg(url));
        return;
    }

    m_textureJobs.insert(cached, new QObject(this));
    requestTexture(url, cached, target, QDeadlineTimer(kTransferTimeoutMs), 1,
                   m_allowDirectTextures && isPublicTexture(target));
}

void PlayerSkinStore::requestTexture(const QString &url, const QString &cached, const QUrl &target,
                                     QDeadlineTimer deadline, int attempt, bool allowFallback) {
    QObject *job = m_textureJobs.value(cached);
    if (!job) return;
    if (cached != cachePathForUrl(url)) {
        m_textureJobs.remove(cached);
        job->deleteLater();
        return;
    }

    // 只有前两次都遇到临时故障，才在最后一次派发前询问代理。正常开窗不额外查询 PAC。
    auto *network = m_network;
    QNetworkRequest request(target);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    if (allowFallback && attempt == kTextureAttempts && m_allowDirectTextures && isPublicTexture(target)) {
        if (!m_directTextures) {
            m_directTextures = new QNetworkAccessManager(this);
            m_directTextures->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
        }
        network = m_directTextures;
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    }

    const int remaining = int(deadline.remainingTime());
    if (remaining <= 0) {
        finishTexture(url, cached, nullptr, QCoreApplication::translate("RequestBudget::ControlGet", "等待网络请求超时。"));
        return;
    }
    // 常规下载完全沿用 ControlGet 的重试。允许换路的贴图按同一截止逐次派发。
    RequestBudget::ControlGet::start(
        job, network, request, remaining,
        [this, job, url, cached, target, deadline, attempt, allowFallback](QNetworkReply *reply,
                                                                        const QString &jobError) {
            if (allowFallback && attempt < kTextureAttempts && reply && jobError.isEmpty()) {
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const bool maySwitch = retryableTextureFailure(reply->error(), status);
                // HTTP 408 或握手中途断开仍按原线路重试，整次下载不再换路。
                const bool retryOriginal = (status == 408 || reply->error() == QNetworkReply::SslHandshakeFailedError)
                    && reply->error() != QNetworkReply::OperationCanceledError && HttpClient::transientReply(reply);
                const int delay = HttpClient::retryDelayMs(attempt - 1, reply->rawHeader("Retry-After"));
                if ((maySwitch || retryOriginal) && delay >= 0 && deadline.remainingTime() > delay + 100) {
                    QTimer::singleShot(delay, job, [this, job, url, cached, target, deadline, attempt, maySwitch] {
                        const auto resume = [this, url, cached, target, deadline, attempt](bool eligible) {
                            requestTexture(url, cached, target, deadline, attempt + 1, eligible);
                        };
                        const bool eligible = maySwitch && m_allowDirectTextures && !deadline.hasExpired();
                        if (eligible && attempt + 1 == kTextureAttempts)
                            checkTextureProxy(job, m_network->proxy().type(), target, deadline, resume);
                        else
                            resume(eligible);
                    });
                    return;
                }
            }
            finishTexture(url, cached, reply, jobError);
        }, RequestBudget::kDefaultBodyLimit, allowFallback ? 1 : kTextureAttempts - attempt + 1);
}

void PlayerSkinStore::finishTexture(const QString &url, const QString &cached, QNetworkReply *reply,
                                    const QString &jobError) {
    if (auto *job = m_textureJobs.take(cached)) job->deleteLater();
    if (cached != cachePathForUrl(url)) return;
    if (reply == nullptr) {
        // 同上：没发出去/被掐/包装层先没，都是"这次没成"。
        emit failed(QCoreApplication::translate("PlayerSkinStore", "下载贴图失败：%1").arg(jobError));
        return;
    }
    const QByteArray bytes = reply->readAll();
    const QString networkError = reply->errorString();
    const bool ok = reply->error() == QNetworkReply::NoError &&
                    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;

    if (!ok) {
        emit failed(QCoreApplication::translate("PlayerSkinStore", "下载贴图失败：%1").arg(networkError));
        return;
    }
    if (!usableTexture(bytes)) {
        // **不落盘**。往里写一张垃圾图，下次开窗会把它当"命中缓存"用，而缓存是
        // 永不失效的 —— 那张图会一直错下去，而且再也不会有人去重下它。
        emit failed(
            QCoreApplication::translate("PlayerSkinStore", "贴图不是宽 64 "
                                                           "的皮肤 PNG（%1 字节）").arg(bytes.size()));
        return;
    }

    if (!QDir().mkpath(AppPaths::skinsDir())) {
        emit failed(QCoreApplication::translate("PlayerSkinStore", "无法创建目录 %1。")
                        .arg(QDir::toNativeSeparators(AppPaths::skinsDir())));
        return;
    }
    QSaveFile file(cached);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()
        || !file.commit()) {
        // 落盘失败（磁盘满、权限）时**也当失败**：这张图只在内存里，而调用方要的是
        // 一个能读的路径。说清楚比"发一个读不到的路径"强。
        emit failed(
            QCoreApplication::translate("PlayerSkinStore", "无法保存贴图：%1").arg(QDir::toNativeSeparators(cached)));
        return;
    }
    emit textureReady(url, cached);
}
