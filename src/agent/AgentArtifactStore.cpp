/**
 * @file AgentArtifactStore.cpp
 * @brief artifact 落盘/读取（见 .hpp 的模型可见性边界）。
 */

#include "AgentArtifactStore.hpp"

#include "AgentPaths.hpp"
#include "AgentRedaction.hpp"
#include "util/SecretProtector.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>

namespace {
const QByteArray &artifactMagic() {
    static const QByteArray magic("WTFML-AGENT-ARTIFACT-1\n");
    return magic;
}
constexpr qint64 kDefaultSessionQuotaBytes = 64 * 1024 * 1024;
/// `artifact.search` 单次结果的默认字符预算（约 8 KB）：再多的命中段给 nextOffset 续读。
constexpr int kDefaultSearchMaxChars = 8000;

QString sha256(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
}  // namespace

AgentArtifactStore::AgentArtifactStore(const QString &root)
    : m_root(root.isEmpty() ? AgentPaths::artifactsRootDir() : QDir::cleanPath(root)) {}

void AgentArtifactStore::setRoot(const QString &root) {
    m_root = root.isEmpty() ? AgentPaths::artifactsRootDir() : QDir::cleanPath(root);
}

qint64 AgentArtifactStore::defaultSessionQuotaBytes() { return kDefaultSessionQuotaBytes; }

int AgentArtifactStore::defaultSearchMaxChars() { return kDefaultSearchMaxChars; }

qint64 AgentArtifactStore::sessionBytes(const QString &sessionId) const {
    const QDir dir(sessionDir(sessionId));
    if (!dir.exists()) return 0;
    qint64 total = 0;
    const QFileInfoList files = dir.entryInfoList({QStringLiteral("*.enc")}, QDir::Files);
    for (const QFileInfo &info : files) total += std::max<qint64>(0, info.size());
    return total;
}

QString AgentArtifactStore::sessionDir(const QString &sessionId) const {
    return m_root + QStringLiteral("/") + sessionId;
}

bool AgentArtifactStore::putModelReadable(const QString &sessionId, const QString &content,
                                          QString *artifactId, QString *problem) {
    return put(sessionId, content, true, artifactId, problem);
}

bool AgentArtifactStore::putLocalRaw(const QString &sessionId, const QString &content,
                                     QString *artifactId, QString *problem) {
    return put(sessionId, content, false, artifactId, problem);
}

bool AgentArtifactStore::put(const QString &sessionId, const QString &content, bool modelReadable,
                             QString *artifactId, QString *problem) {
    if (sessionId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 缺少会话 ID。");
        return false;
    }
    const QString id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QString storedContent = modelReadable ? AgentRedaction::redact(content).text : content;
    const QByteArray plain = storedContent.toUtf8();
    const QByteArray encrypted = SecretProtector::protect(plain, artifactMagic());
    if (encrypted.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 加密失败，未写入磁盘。");
        return false;
    }
    if (m_sessionQuotaBytes > 0 &&
        sessionBytes(sessionId) + encrypted.size() > m_sessionQuotaBytes) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentArtifactStore", "本会话的 artifact 已达上限（%1 MB），不再写入新内容。")
                           .arg(double(m_sessionQuotaBytes) / (1024.0 * 1024.0), 0, 'f', 1);
        }
        return false;
    }
    const QString dir = sessionDir(sessionId);
    if (!QDir().mkpath(dir)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "无法创建 artifact 目录。");
        return false;
    }
    const QString dataPath = dir + QStringLiteral("/") + id + QStringLiteral(".enc");
    const QString metaPath = dir + QStringLiteral("/") + id + QStringLiteral(".meta.json");
    {
        QSaveFile file(dataPath);
        if (!file.open(QIODevice::WriteOnly) || file.write(encrypted) != encrypted.size() ||
            !file.commit()) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 写入失败。");
            return false;
        }
    }
    const QJsonObject meta{
        {QStringLiteral("schema"), 1},
        {QStringLiteral("id"), id},
        {QStringLiteral("modelReadable"), modelReadable},
        {QStringLiteral("size"), plain.size()},
        {QStringLiteral("sha256"), sha256(plain)},
        {QStringLiteral("createdAt"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    QSaveFile file(metaPath);
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(QJsonDocument(meta).toJson(QJsonDocument::Indented)) < 0 || !file.commit()) {
        QFile::remove(dataPath);
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 元数据写入失败。");
        return false;
    }
    if (artifactId != nullptr) *artifactId = id;
    return true;
}

bool AgentArtifactStore::readModel(const QString &sessionId, const QString &artifactId, int offset,
                                   int length, QString *content, QString *problem, int *nextOffset) {
    QString plain;
    if (!readEncrypted(sessionId, artifactId, true, &plain, problem)) return false;
    if (offset < 0 || length <= 0 || offset >= plain.size()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 读取范围无效。");
        return false;
    }
    const QString slice = plain.mid(offset, qMin(length, 1024 * 1024));
    if (nextOffset != nullptr) {
        const qsizetype end = offset + slice.size();
        *nextOffset = end < plain.size() ? int(end) : -1;
    }
    // 每次读取都重新过脱敏；之前审批过不豁免。
    const AgentRedaction::Result redacted = AgentRedaction::redact(slice);
    if (content != nullptr) *content = redacted.text;
    return true;
}

bool AgentArtifactStore::searchModel(const QString &sessionId, const QString &artifactId,
                                     const QString &query, int maxMatches, int contextLines,
                                     bool caseSensitive, QJsonArray *matches, int *totalLines,
                                     int *totalChars, QString *problem, int maxChars,
                                     bool *truncated, int *nextOffset, int startOffset) {
    const QString needle = query.trimmed();
    if (needle.isEmpty() || needle.size() > 200) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 检索关键词无效。");
        }
        return false;
    }
    if (startOffset < 0) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 检索偏移无效。");
        }
        return false;
    }
    QString plain;
    if (!readEncrypted(sessionId, artifactId, true, &plain, problem)) return false;
    const int cappedMatches = qBound(1, maxMatches, 50);
    const int cappedContext = qBound(0, contextLines, 10);
    const Qt::CaseSensitivity sensitivity =
        caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;

    QStringList lines;
    QList<int> lineOffsets;
    int pos = 0;
    while (pos <= plain.size()) {
        lineOffsets.append(pos);
        const int nl = plain.indexOf(QLatin1Char('\n'), pos);
        if (nl < 0) {
            lines.append(plain.mid(pos));
            break;
        }
        QString line = plain.mid(pos, nl - pos);
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        lines.append(line);
        pos = nl + 1;
        if (pos == plain.size()) break;
    }
    if (totalLines != nullptr) *totalLines = int(lines.size());
    if (totalChars != nullptr) *totalChars = int(plain.size());
    if (startOffset >= plain.size()) {
        if (truncated != nullptr) *truncated = false;
        if (nextOffset != nullptr) *nextOffset = -1;
        if (matches != nullptr) *matches = QJsonArray{};
        return true;
    }

    // 命中行可能是一整行 JSON（几百 KB）：只回命中处前后一小段，并给出命中的绝对偏移，
    // 模型要接着读就拿 matchOffset 去 artifact.read，不再靠行首那 500 个字符猜。
    constexpr int kSnippetRadius = 200;
    const auto window = [&needle, kSnippetRadius](const QString &text, int at) {
        const int start = qMax(0, at - kSnippetRadius);
        const int length = qMin(int(text.size()) - start, int(needle.size()) + 2 * kSnippetRadius);
        QString out = text.mid(start, length);
        if (start > 0) out.prepend(QChar(0x2026));
        if (start + length < text.size()) out.append(QChar(0x2026));
        return out;
    };

    // ① 收命中：同一行支持多处命中（跳过已落入前一条右侧片段半径内的重复片段），
    //    最多 cappedMatches 条；再多就记精确的绝对字符偏移供续搜。
    struct Hit {
        int line = 0;
        int at = 0;
    };
    QList<Hit> hits;
    int resumeOffset = -1;
    bool reachedLimit = false;
    for (int i = 0; i < lines.size() && !reachedLimit; ++i) {
        const int lineStart = lineOffsets.at(i);
        const QString &line = lines.at(i);
        if (lineStart + line.size() <= startOffset) continue;
        int searchFrom = qMax(0, startOffset - lineStart);
        int lastRecordedAt = -1;
        while (true) {
            const int at = line.indexOf(needle, searchFrom, sensitivity);
            if (at < 0) break;
            searchFrom = at + int(needle.size());
            if (lastRecordedAt >= 0 && at <= lastRecordedAt + kSnippetRadius) continue;
            if (hits.size() >= cappedMatches) {
                resumeOffset = lineStart + at;
                reachedLimit = true;
                break;
            }
            hits.append(Hit{i, at});
            lastRecordedAt = at;
        }
    }

    // ② 相邻不同行命中的上下文窗口重叠就并成一段；同一超长行上相距较远的多处命中各自成段。
    struct Segment {
        int firstHitIndex = 0;
        int lastHitIndex = 0;
        int start = 0;
        int end = 0;
    };
    QList<Segment> segments;
    for (int h = 0; h < hits.size(); ++h) {
        const Hit &hit = hits.at(h);
        const int start = qMax(0, hit.line - cappedContext);
        const int end = qMin(int(lines.size()) - 1, hit.line + cappedContext);
        if (!segments.isEmpty() && hit.line != hits.at(segments.last().lastHitIndex).line &&
            start <= segments.last().end) {
            Segment &last = segments.last();
            last.lastHitIndex = h;
            last.end = qMax(last.end, end);
            continue;
        }
        segments.append(Segment{h, h, start, end});
    }

    // ③ 按字符预算发：至少发一段，剩下的给 nextOffset（精确到下一条未发出命中的字符偏移）续搜。
    const int budget = maxChars > 0 ? maxChars : kDefaultSearchMaxChars;
    QJsonArray out;
    int used = 0;
    bool cut = false;
    int cutOffset = -1;
    for (const Segment &segment : segments) {
        const Hit &firstHit = hits.at(segment.firstHitIndex);
        QJsonArray hitLines;
        int lastLineNumber = -1;
        for (int h = segment.firstHitIndex; h <= segment.lastHitIndex; ++h) {
            const int lineNumber = hits.at(h).line + 1;
            if (lineNumber != lastLineNumber) {
                hitLines.append(lineNumber);
                lastLineNumber = lineNumber;
            }
        }
        QStringList snippet;
        for (int j = segment.start; j <= segment.end; ++j) {
            int at = firstHit.at;
            for (int h = segment.firstHitIndex; h <= segment.lastHitIndex; ++h) {
                if (hits.at(h).line == j) {
                    at = hits.at(h).at;
                    break;
                }
            }
            snippet.append(QStringLiteral("%1: %2")
                               .arg(j + 1)
                               .arg(window(lines.at(j), qMin(at, int(lines.at(j).size())))));
        }
        const QJsonObject object{
            {QStringLiteral("line"), firstHit.line + 1},
            {QStringLiteral("offset"), lineOffsets.at(segment.start)},
            {QStringLiteral("matchOffset"), lineOffsets.at(firstHit.line) + firstHit.at},
            {QStringLiteral("text"),
             AgentRedaction::redact(window(lines.at(firstHit.line), firstHit.at)).text},
            {QStringLiteral("context"),
             AgentRedaction::redact(snippet.join(QLatin1Char('\n'))).text},
            {QStringLiteral("lines"), QJsonArray{segment.start + 1, segment.end + 1}},
            {QStringLiteral("hitLines"), hitLines},
            {QStringLiteral("hits"), hitLines.size()}};
        const int cost = int(QJsonDocument(object).toJson(QJsonDocument::Compact).size());
        if (!out.isEmpty() && used + cost > budget) {
            cut = true;
            cutOffset = lineOffsets.at(firstHit.line) + firstHit.at;
            break;
        }
        out.append(object);
        used += cost;
    }
    if (truncated != nullptr) *truncated = cut || resumeOffset >= 0;
    if (nextOffset != nullptr) *nextOffset = cutOffset >= 0 ? cutOffset : resumeOffset;
    if (matches != nullptr) *matches = out;
    return true;
}

bool AgentArtifactStore::readLocalRaw(const QString &sessionId, const QString &artifactId,
                                      QString *content, QString *problem) {
    QString plain;
    if (!readEncrypted(sessionId, artifactId, false, &plain, problem)) return false;
    if (content != nullptr) *content = plain;
    return true;
}

bool AgentArtifactStore::readEncrypted(const QString &sessionId, const QString &artifactId,
                                       bool requireModelReadable, QString *content,
                                       QString *problem) {
    const QString dir = sessionDir(sessionId);
    QFile metaFile(dir + QStringLiteral("/") + artifactId + QStringLiteral(".meta.json"));
    if (!metaFile.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 不存在或不可读。");
        return false;
    }
    const QJsonObject meta = QJsonDocument::fromJson(metaFile.readAll()).object();
    if (requireModelReadable && !meta.value(QStringLiteral("modelReadable")).toBool(false)) {
        // 不区分“不存在”和“本地原始存档”：不泄露存在性。
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 不存在或不可读。");
        return false;
    }
    QFile data(dir + QStringLiteral("/") + artifactId + QStringLiteral(".enc"));
    if (!data.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 不存在或不可读。");
        return false;
    }
    const QByteArray plain = SecretProtector::unprotect(data.readAll(), artifactMagic());
    if (plain.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentArtifactStore", "artifact 无法解密：可能已更换 Windows 账户或设备，或内容已损坏。");
        return false;
    }
    if (content != nullptr) *content = QString::fromUtf8(plain);
    return true;
}

bool AgentArtifactStore::removeSession(const QString &sessionId) {
    QDir dir(sessionDir(sessionId));
    return !dir.exists() || dir.removeRecursively();
}
