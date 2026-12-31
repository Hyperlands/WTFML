#include "net/LauncherProxyFactory.hpp"

#include "net/LocalHost.hpp"

#include <QCoreApplication>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QThreadPool>
#include <QWaitCondition>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace {

constexpr int kDetectionWaitMs = 300;

QNetworkProxy proxyOf(const DownloadProxy::Endpoint &endpoint) {
    return QNetworkProxy(endpoint.socks5 ? QNetworkProxy::Socks5Proxy : QNetworkProxy::HttpProxy,
                         endpoint.host, quint16(endpoint.port));
}

struct SystemSettings {
    QString servers;
    QString bypass;
    bool hasScript = false;   ///< 填了 PAC 地址
    bool autoDetect = false;  ///< 「自动检测设置」（Windows 默认开着）
};

/// 只读一次系统设置，不联网。
SystemSettings readSystemSettings() {
    SystemSettings settings;
#ifdef Q_OS_WIN
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&config)) return settings;
    settings.servers = QString::fromWCharArray(config.lpszProxy);
    settings.bypass = QString::fromWCharArray(config.lpszProxyBypass);
    settings.hasScript = config.lpszAutoConfigUrl != nullptr && *config.lpszAutoConfigUrl != L'\0';
    settings.autoDetect = config.fAutoDetect;
    for (LPWSTR text : {config.lpszProxy, config.lpszProxyBypass, config.lpszAutoConfigUrl}) {
        if (text != nullptr) GlobalFree(text);
    }
#endif
    return settings;
}

/// 填了固定代理、又没有 PAC 的不必检测：检测多半没有应答，结果还是用这个固定代理。
bool needsDetection(const SystemSettings &settings) {
    return settings.hasScript || (settings.autoDetect && settings.servers.isEmpty());
}

SystemProxy::BoundedLookup &detection() {
    // 随进程活着：线程池挂在 QCoreApplication 上，退出时由它等最后一次查询收尾。
    static auto *lookup = new SystemProxy::BoundedLookup(
        [](const QUrl &url) {
            return QNetworkProxyFactory::systemProxyForQuery(QNetworkProxyQuery(url));
        },
        kDetectionWaitMs);
    return *lookup;
}

QList<QNetworkProxy> systemProxies(const QUrl &url) {
    const SystemSettings settings = readSystemSettings();
    if (needsDetection(settings)) {
        if (const auto detected = detection()(url)) return *detected;
    }
    return SystemProxy::fromText(settings.servers, settings.bypass, url);
}

}  // namespace

LauncherProxyFactory::LauncherProxyFactory(DownloadProxy::Mode mode, const QString &manualText,
                                           Lookup system) {
    if (mode == DownloadProxy::Mode::Direct) return;
    DownloadProxy::Endpoint endpoint;
    if (mode == DownloadProxy::Mode::Manual && DownloadProxy::parseManual(manualText, &endpoint)) {
        m_fixed = proxyOf(endpoint);
        return;
    }
    m_system = std::move(system);
    if (m_system) return;
    m_system = systemProxies;
    // 开窗后很快就有请求：先在后台查起来。这个网址只拿去问「该走哪个代理」，不会被访问。
    // 查询线程也趁这时在主线程建好：以后可能由下载线程先问到。
    SystemProxy::BoundedLookup &lookup = detection();
    if (needsDetection(readSystemSettings())) {
        lookup.warmUp(QUrl(QStringLiteral("https://launchermeta.mojang.com")));
    }
}

QList<QNetworkProxy> LauncherProxyFactory::queryProxy(const QNetworkProxyQuery &query) {
    const QUrl url = query.url();
    if (query.queryType() == QNetworkProxyQuery::UrlRequest && !LocalHost::isLocal(url.host())) {
        if (!m_system) return {m_fixed};
        const QList<QNetworkProxy> proxies = m_system(url);
        if (!proxies.isEmpty()) return proxies;
    }
    return {QNetworkProxy(QNetworkProxy::NoProxy)};
}

namespace SystemProxy {

QList<QNetworkProxy> fromText(const QString &servers, const QString &bypass, const QUrl &url) {
    static const QRegularExpression separators(QStringLiteral("[;\\s]+"));
    for (const QString &entry : bypass.split(separators, Qt::SkipEmptyParts)) {
        if (QRegularExpression::fromWildcard(entry, Qt::CaseInsensitive).match(url.host()).hasMatch()) {
            return {};
        }
    }
    QList<QNetworkProxy> generic;
    QList<QNetworkProxy> socks;
    for (const QString &entry : servers.split(separators, Qt::SkipEmptyParts)) {
        const qsizetype equals = entry.indexOf(QLatin1Char('='));
        const QString tag = entry.left(qMax<qsizetype>(0, equals)).toLower();
        const QString address = entry.mid(equals + 1);
        DownloadProxy::Endpoint endpoint;
        if (!DownloadProxy::parseManual(address, &endpoint) &&
            !DownloadProxy::parseManual(address + QStringLiteral(":8080"), &endpoint)) {  // 没写端口时的系统默认值
            continue;
        }
        if (tag == QLatin1String("socks")) endpoint.socks5 = true;
        if (tag == url.scheme()) return {proxyOf(endpoint)};
        if (tag.isEmpty()) generic = {proxyOf(endpoint)};
        if (tag == QLatin1String("socks")) socks = {proxyOf(endpoint)};
    }
    return generic.isEmpty() ? socks : generic;
}

struct BoundedLookup::Job {
    QMutex mutex;
    QWaitCondition ready;
    bool done = false;
    QList<QNetworkProxy> result;
};

BoundedLookup::BoundedLookup(LauncherProxyFactory::Lookup slow, int waitMs)
    : m_slow(std::move(slow)), m_waitMs(waitMs), m_thread(new QThreadPool(QCoreApplication::instance())) {
    m_thread->setMaxThreadCount(1);
    m_thread->setExpiryTimeout(-1);
}

void BoundedLookup::warmUp(const QUrl &url) {
    QMutexLocker locker(&m_mutex);
    if (finished(0)) start(url);
}

void BoundedLookup::start(const QUrl &url) {
    m_job = std::make_shared<Job>();
    m_deadline = QDeadlineTimer(m_waitMs);
    m_thread->start([job = m_job, slow = m_slow, url] {
        const QList<QNetworkProxy> result = slow(url);
        QMutexLocker locker(&job->mutex);
        job->result = result;
        job->done = true;
        job->ready.wakeAll();
    });
}

bool BoundedLookup::finished(qint64 maxWaitMs) const {
    if (m_job == nullptr) return true;
    QMutexLocker locker(&m_job->mutex);
    const QDeadlineTimer deadline(maxWaitMs);
    while (!m_job->done && m_job->ready.wait(&m_job->mutex, deadline)) {
    }
    return m_job->done;
}

std::optional<QList<QNetworkProxy>> BoundedLookup::operator()(const QUrl &url) {
    QMutexLocker locker(&m_mutex);
    if (!finished(m_deadline.remainingTime())) return std::nullopt;
    start(url);
    if (!finished(m_waitMs)) return std::nullopt;
    return m_job->result;
}

}  // namespace SystemProxy
