#include "update/UpdateRegionProbe.hpp"

#include "net/ControlGet.hpp"

#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QDebug>

#include <utility>

namespace {

constexpr int kMaxBodyBytes = 4096;

bool isCountryCode(const QString &code) {
    return code.size() == 2 && code[0].unicode() >= u'A' && code[0].unicode() <= u'Z' && code[1].unicode() >= u'A' &&
           code[1].unicode() <= u'Z';
}

}  // namespace

QString Update::parseCountryCode(const QByteArray &body) {
    const QByteArray text = body.trimmed();
    if (text.startsWith('{')) {
        const QString code = QJsonDocument::fromJson(text)
                                 .object()
                                 .value(QStringLiteral("country_code"))
                                 .toString()
                                 .trimmed()
                                 .toUpper();
        return isCountryCode(code) ? code : QString();
    }
    // Cloudflare 的 cdn-cgi/trace：每行一个 key=value。
    for (const QByteArray &line : text.split('\n')) {
        if (!line.startsWith("loc=")) continue;
        const QString code = QString::fromLatin1(line.mid(4)).trimmed().toUpper();
        return isCountryCode(code) ? code : QString();
    }
    const QString code = QString::fromLatin1(text).toUpper();
    return isCountryCode(code) ? code : QString();
}

Update::RegionProbe::RegionProbe(QObject *parent, QNetworkAccessManager *network, RegionProbeConfig config)
    : QObject(parent), m_network(network), m_config(std::move(config)) {}

void Update::RegionProbe::start(Done done) {
    if (m_haveResult) {
        if (done) done(m_china);
        return;
    }
    if (done) m_waiting.append(std::move(done));
    if (m_finished) return;
    if (m_config.endpoints.isEmpty()) {
        finish(m_config.fallbackChina, QString());
        return;
    }
    if (m_pending > 0) return;  // 已经在问，等这一轮的结果
    m_pending = int(m_config.endpoints.size());
    for (const QUrl &url : std::as_const(m_config.endpoints)) {
        QNetworkRequest request(url);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        request.setRawHeader("User-Agent", m_config.userAgent.toLatin1());
        RequestBudget::ControlGet::start(
            this, m_network, request, m_config.timeoutMs,
            [this](QNetworkReply *reply, const QString &) {
                if (m_finished) return;
                const int http = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
                const bool usable = reply && http == 200 && reply->error() == QNetworkReply::NoError;
                const QString country = usable ? parseCountryCode(reply->readAll()) : QString();
                if (!country.isEmpty()) {
                    finish(country == QLatin1String("CN"), country);
                    return;
                }
                if (--m_pending == 0) finish(m_config.fallbackChina, QString());
            },
            kMaxBodyBytes);
    }
}

void Update::RegionProbe::finish(bool china, const QString &country) {
    if (m_finished) return;
    m_finished = true;
    m_haveResult = true;
    m_china = china;
    qInfo().noquote() << "[update] 出口地区" << (country.isEmpty() ? QStringLiteral("未知") : country)  // i18n-ignore
                      << (china ? "大陆线路优先" : "GitHub 优先");                                     // i18n-ignore
    const QList<Done> waiting = std::exchange(m_waiting, {});
    for (const Done &done : waiting)
        if (done) done(china);
}
