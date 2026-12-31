/**
 * @file DiagnosticRedaction.cpp
 * @brief 只在复制和导出时过滤诊断文本。保留堆栈、原始行序和换行符。
 */
#include "DiagnosticRedaction.hpp"

#include "SecretRedactor.hpp"
#include "agent/AgentDiagnosticProjection.hpp"
#include "agent/AgentRedaction.hpp"
#include <QDir>
#include <QHostAddress>
#include <QIODevice>
#include <QRegularExpression>
#include <algorithm>

namespace DiagnosticRedaction {
namespace {
using Regex = QRegularExpression;

// 独立的过滤器只处理一份快照，私钥块的状态不能串到下一份导出。
class Filter {
public:
    explicit Filter(QStringList names) : m_secrets(SecretRedactor::secrets()) {
        names.removeAll(QString());
        names.removeDuplicates();
        std::sort(names.begin(), names.end(), [](const auto &a, const auto &b) { return a.size() > b.size(); });
        // 实例 ID 经常就是 Minecraft 版本号，不能把堆栈里的版本也一起抹掉。
        static const Regex version(QStringLiteral(R"(^\d+(?:\.\d+)*$)"));
        for (const auto &name : names) {
            if (name.trimmed().isEmpty() || version.match(name).hasMatch()) continue;
            m_names.append(Regex(QStringLiteral(R"((?<![\p{L}\p{N}_])%1(?![\p{L}\p{N}_]))")
                                     .arg(Regex::escape(name)), Regex::CaseInsensitiveOption));
        }
        const QString home = QDir::homePath();
        if (home.size() > 3) {
            m_home = home;
            m_nativeHome = QDir::toNativeSeparators(home);
        }
    }

    QString line(QString s) {
        if (s.isEmpty()) return s;
        static const Regex beginKey(QStringLiteral(R"(-----BEGIN (?:[A-Z0-9 ]+ )?PRIVATE KEY-----)"));
        static const Regex endKey(QStringLiteral(R"(-----END (?:[A-Z0-9 ]+ )?PRIVATE KEY-----)"));
        if (m_inKey || s.contains(beginKey)) {
            m_inKey = !s.contains(endKey);
            return SecretRedactor::replacement();
        }
        for (const auto &secret : m_secrets) s.replace(secret, SecretRedactor::replacement());

        // 先处理整行请求头、带空格的引号值和启动参数，再扫描常见令牌形态。
        static const Regex headers(QStringLiteral(R"((?i)\b((?:proxy-)?authorization|(?:set-)?cookie)\b["']?\s*[:=]\s*.*)"));
        static const Regex field(QStringLiteral(
            R"rx((?ix)(?<![a-z0-9])(
                --(?:accessToken|username|uuid|xuid|clientId|userProperties|gameDir|assetsDir|
                     server|password|token|proxyPass|proxyUser|auth\w*)["']?\s+
              | (?:[a-z0-9_.-]{0,48}(?:token|password|passwd|secret|api[_.-]?key|session[_.-]?id)|
                   pwd|session|username|player[_.-]?name|account[_.-]?name|xuid|client[_.-]?id|
                   uuid|invite[_.-]?code|server|proxy[_.-]?user|user|gameDir|assetsDir|userProperties|
                   auth|proxyPass|hwid|machineguid|machine_id|device_?id|boardid|serial(?:number)?)
                   ["']?\s*[:=]\s*
            )(?:"(?:[^"\\]++|\\.)*+"?|'(?:[^'\\]++|\\.)*+'?|[^\s,;}\]]+))rx"));
        static const Regex userInfo(QStringLiteral(R"((?i)(\b[a-z][a-z0-9+.-]*://)[^/\s@]+@)"));
        static const Regex urlQuery(QStringLiteral(R"((?i)(\b[a-z][a-z0-9+.-]*://[^\s?#"']++)[?#][^\s"']*)"));
        static const Regex login(QStringLiteral(R"((?i)\b(Setting user:|UUID of player|Logged in as|Connecting to)\s+[^\s,]+)"));
        s.replace(headers, QStringLiteral("\\1: <redacted>"));
        s.replace(userInfo, QStringLiteral("\\1<redacted>@"));
        s.replace(urlQuery, QStringLiteral("\\1?<redacted>"));
        s.replace(field, QStringLiteral("\\1<redacted>"));
        s.replace(login, QStringLiteral("\\1 <redacted>"));
        s = AgentRedaction::redact(s).text;

        if (!m_home.isEmpty()) {
            s.replace(m_home, QStringLiteral("<home>"), Qt::CaseInsensitive);
            if (m_nativeHome != m_home) s.replace(m_nativeHome, QStringLiteral("<home>"), Qt::CaseInsensitive);
        }
        static const Regex homeDir(QStringLiteral(R"((?i)(?:[a-z]:)?[\\/]+(?:users|home|documents and settings)[\\/]+[^\\/\r\n"']+)"));
        static const Regex localDir(QStringLiteral(
            R"((?i)(?<![a-z0-9])(?:[a-z]:[\\/]|\\\\|file:///|/(?:mnt|media|run/media)/)(?:[^\\/\r\n"';,\[\]]++[\\/]++)+)"));
        static const Regex instanceDir(QStringLiteral(R"((?i)([\\/]versions[\\/])[^\\/\r\n"']+(?=[\\/]))"));
        static const Regex mail(QStringLiteral(R"((?i)[a-z0-9._%+-]{1,64}@[a-z0-9.-]+\.[a-z]{2,})"));
        static const Regex uuid(QStringLiteral(R"((?i)(?<![0-9a-f])[0-9a-f]{8}-?[0-9a-f]{4}-?[0-9a-f]{4}-?[0-9a-f]{4}-?[0-9a-f]{12}(?![0-9a-f]))"));
        static const Regex invite(QStringLiteral(R"((?i)\bU/[A-Z0-9]{4}(?:-?[A-Z0-9]{4}){3}\b)"));
        s.replace(homeDir, QStringLiteral("<home>"));
        s.replace(localDir, QStringLiteral("<path>/"));
        s.replace(instanceDir, QStringLiteral("\\1<instance>"));
        s.replace(mail, QStringLiteral("<email>"));
        s.replace(uuid, QStringLiteral("<uuid>"));
        s.replace(invite, QStringLiteral("U/****"));
        for (const auto &name : m_names) s.replace(name, SecretRedactor::replacement());

        // WSL 内核的四段版本号也能被解析为 IPv4，只在带内核后缀时排除它。
        static const Regex address(QStringLiteral(
            R"((?ix)(?<![a-z0-9_.])(?:
                [0-9a-f]{0,4}:(?=[0-9a-f]{0,4}:)[0-9a-f:.]{1,44}(?:%[a-z0-9_.-]+)?
              | (?:\d{1,3}\.){3}\d{1,3}(?!-microsoft-standard(?:-WSL2)?\b)
            )(?![a-z0-9_]|\.\d))"));
        QString out;
        qsizetype pos = 0;
        auto matches = address.globalMatch(s);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const QHostAddress ip(match.captured());
            if (ip.isNull()) continue;
            out += QStringView(s).mid(pos, match.capturedStart() - pos);
            out += ip.protocol() == QAbstractSocket::IPv6Protocol ? QStringLiteral("<ipv6>") : QStringLiteral("<ipv4>");
            pos = match.capturedEnd();
        }
        if (pos) {
            out += QStringView(s).mid(pos);
            s = std::move(out);
        }
        return AgentDiagnosticProjection::scrubIdentifiers(s);
    }

private:
    QStringList m_secrets;
    QString m_home, m_nativeHome;
    QList<Regex> m_names;
    bool m_inKey = false;
};

QString filtered(Filter &filter, QStringView input) {
    QString result;
    result.reserve(input.size());
    qsizetype start = 0;
    for (qsizetype i = 0; i < input.size(); ++i) {
        const auto c = input[i];
        if (c != QLatin1Char('\n') && c != QLatin1Char('\r')) continue;
        result += filter.line(input.mid(start, i - start).toString());
        result += c;
        start = i + 1;
    }
    if (start < input.size()) result += filter.line(input.mid(start).toString());
    return result;
}
} // namespace

QString text(const QString &input, const QStringList &names) {
    Filter filter(names);
    return filtered(filter, input);
}

bool copyLog(QIODevice &source, QIODevice &target, qint64 remaining, const QStringList &names) {
    if (remaining < 0) return false;
    Filter filter(names);
    QByteArray pending;
    // 固定导出开始时的长度；按完整行解码，避免 UTF-8 或敏感值在读取边界断开。
    while (remaining > 0) {
        const QByteArray chunk = source.read(qMin<qint64>(remaining, 65536));
        if (chunk.isEmpty()) return false;
        remaining -= chunk.size();
        pending += chunk;
        const qsizetype newline = chunk.lastIndexOf('\n');
        if (remaining > 0 && newline < 0) continue;
        const qsizetype end = remaining == 0 ? pending.size() : pending.size() - chunk.size() + newline + 1;
        const QString lines = QString::fromUtf8(pending.constData(), end);
        const QByteArray bytes = filtered(filter, lines).toUtf8();
        if (target.write(bytes) != bytes.size()) return false;
        pending.remove(0, end);
    }
    return true;
}
} // namespace DiagnosticRedaction
