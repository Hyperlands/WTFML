/**
 * @file AgentLogIndex.cpp
 * @brief 行索引、流式搜索与范围读取（见 .hpp）。
 */

#include "AgentLogIndex.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QVector>

#include <algorithm>

namespace {

constexpr int kMaxMatches = 200;
constexpr int kMaxLines = 500;
constexpr int kMaxChars = 256 * 1024;
constexpr int kChunkBytes = 512 * 1024;
/// 单行超过这个长度就不再等换行：日志里偶尔有一行把整个 NBT 打出来。
constexpr int kMaxLineBytes = 512 * 1024;
constexpr int kMaxStoredLineChars = 4000;
constexpr int kMaxQueryLength = 400;
constexpr int kIndexEntries = 4;
constexpr int kMaxIndexLines = 4000000;
constexpr qint64 kMaxIndexBytes = 1024ll * 1024 * 1024;

struct CacheEntry {
    qint64 size = -1;
    qint64 modifiedMs = 0;
    QVector<qint64> offsets;   ///< 每行起始字节
    bool complete = true;
    quint64 lastUsed = 0;
};

QMutex &cacheMutex() {
    static QMutex mutex;
    return mutex;
}

QHash<QString, CacheEntry> &cache() {
    static QHash<QString, CacheEntry> entries;
    return entries;
}

quint64 &clockValue() {
    static quint64 value = 0;
    return value;
}

QString tr(const char *text) {
    return QCoreApplication::translate("AgentLogIndex", text);
}

QString lineText(const QByteArray &raw) {
    QByteArray bytes = raw;
    if (bytes.endsWith('\r')) bytes.chop(1);
    QString text = QString::fromUtf8(bytes);
    if (text.size() > kMaxStoredLineChars) text = text.left(kMaxStoredLineChars);
    return text;
}

/// 建索引：只记每行起始偏移，不保内容。
bool buildIndex(const QString &path, const QFileInfo &info, CacheEntry *entry, QString *problem) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLogIndex", "无法读取日志。");
        }
        return false;
    }
    entry->offsets.clear();
    entry->offsets.append(0);
    qint64 position = 0;
    while (true) {
        const QByteArray chunk = file.read(kChunkBytes);
        if (chunk.isEmpty()) break;
        const qint64 chunkStart = position;
        position += chunk.size();
        int newline = -1;
        while ((newline = chunk.indexOf('\n', newline + 1)) >= 0) {
            entry->offsets.append(chunkStart + newline + 1);
            if (entry->offsets.size() > kMaxIndexLines) break;
        }
        if (entry->offsets.size() > kMaxIndexLines) break;
        if (position > kMaxIndexBytes) break;
    }
    // 丢掉文件末尾的偏移，空文件也计为零行。
    if (entry->offsets.constLast() >= info.size()) entry->offsets.removeLast();
    if (file.error() != QFileDevice::NoError) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLogIndex", "无法读取日志。");
        }
        return false;
    }
    entry->complete = position >= info.size() && entry->offsets.size() <= kMaxIndexLines;
    entry->size = info.size();
    entry->modifiedMs = info.lastModified().toMSecsSinceEpoch();
    entry->lastUsed = ++clockValue();
    return true;
}

/// 拿到当前文件的索引；缓存按大小 + 修改时间失效。
bool ensureIndex(const QString &path, CacheEntry *out, QString *problem) {
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLogIndex", "日志文件不存在。");
        }
        return false;
    }
    const qint64 size = info.size();
    const qint64 modifiedMs = info.lastModified().toMSecsSinceEpoch();
    {
        QMutexLocker locker(&cacheMutex());
        auto it = cache().find(path);
        if (it != cache().end() && it->size == size && it->modifiedMs == modifiedMs) {
            it->lastUsed = ++clockValue();
            *out = it.value();
            return true;
        }
    }
    CacheEntry entry;
    if (!buildIndex(path, info, &entry, problem)) return false;
    QMutexLocker locker(&cacheMutex());
    if (cache().size() >= kIndexEntries && !cache().contains(path)) {
        QString oldestKey;
        quint64 oldest = ~quint64(0);
        for (auto it = cache().constBegin(); it != cache().constEnd(); ++it) {
            if (it->lastUsed < oldest) {
                oldest = it->lastUsed;
                oldestKey = it.key();
            }
        }
        cache().remove(oldestKey);
    }
    cache().insert(path, entry);
    *out = entry;
    return true;
}

}  // namespace

namespace AgentLogIndex {

int maxMatchesLimit() { return kMaxMatches; }
int maxLinesLimit() { return kMaxLines; }
int maxCharsLimit() { return kMaxChars; }

void clearCache() {
    QMutexLocker locker(&cacheMutex());
    cache().clear();
}

bool search(const QString &path, const SearchOptions &options, SearchResult *result,
            QString *problem) {
    if (problem != nullptr) problem->clear();
    if (result == nullptr) return false;
    *result = SearchResult{};
    const QString query = options.query.trimmed();
    if (query.isEmpty()) {
        if (problem != nullptr) *problem = tr("搜索词不能为空。");
        return false;
    }
    if (query.size() > kMaxQueryLength) {
        if (problem != nullptr) *problem = tr("搜索词超过 %1 个字符。").arg(kMaxQueryLength);
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = tr("无法读取日志。");
        return false;
    }
    const int before = qBound(0, options.before, 10);
    const int after = qBound(0, options.after, 10);
    const int maxMatches = qBound(1, options.maxMatches, kMaxMatches);
    const int maxChars = qBound(1000, options.maxChars, kMaxChars);
    const qint64 budgetMs = qBound<qint64>(qint64(500), options.budgetMs, qint64(15000));

    // 纯 ASCII 的搜索词直接在 UTF-8 字节上找，省掉每一行的 QString 解码
    // （100 MB / 160 万行的日志里这一步占大头，见 docs/dev/PERFORMANCE.md）。
    bool asciiQuery = true;
    for (const QChar character : query) {
        if (character.unicode() > 127) asciiQuery = false;
    }
    const QByteArray queryBytes = query.toUtf8();
    const QByteArray lowerQueryBytes = queryBytes.toLower();

    struct Pending {
        int matchIndex = 0;
        int remaining = 0;
    };
    QList<Pending> pending;
    QList<QPair<int, QByteArray>> previousRaw;
    int lineNumber = 0;
    int chars = 0;
    bool stopCollecting = false;   ///< 命中条数或字符预算已满：只数总数，不再收内容
    bool budgetExceeded = false;
    QElapsedTimer timer;
    timer.start();

    auto store = [&](const QByteArray &raw) {
        ++lineNumber;
        if (options.countOnly) {
            // 只计数：不解码上下文、不收正文（`logs.search countOnly`）。
            const bool hit = asciiQuery ? raw.toLower().contains(lowerQueryBytes)
                                        : lineText(raw).contains(query, Qt::CaseInsensitive);
            if (hit) ++result->totalMatches;
            return;
        }
        QString decoded;
        bool decodedReady = false;
        const auto decode = [&]() -> QString {
            if (!decodedReady) {
                decoded = lineText(raw);
                decodedReady = true;
            }
            return decoded;
        };
        // 先把上一条命中还欠的“后面几行”补上，再判断当前行自己是不是一条新命中。
        if (!pending.isEmpty()) {
            const QString text = decode();
            for (Pending &item : pending) {
                if (item.remaining <= 0) continue;
                if (item.matchIndex < 0 || item.matchIndex >= result->matches.size()) continue;
                result->matches[item.matchIndex].context.append(Line{lineNumber, text});
                chars += text.size();
                item.remaining -= 1;
            }
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                                         [](const Pending &item) { return item.remaining <= 0; }),
                          pending.end());
        }
        const bool hit = asciiQuery
                             ? raw.toLower().contains(lowerQueryBytes)
                             : decode().contains(query, Qt::CaseInsensitive);
        if (hit) {
            ++result->totalMatches;
            if (!stopCollecting && result->matches.size() < maxMatches) {
                Match match;
                match.line = lineNumber;
                match.text = decode();
                for (const auto &item : previousRaw) {
                    const QString text = lineText(item.second);
                    match.context.append(Line{item.first, text});
                    chars += text.size();
                }
                chars += match.text.size();
                result->matches.append(match);
                if (after > 0) pending.append(Pending{int(result->matches.size()) - 1, after});
                if (result->matches.size() >= maxMatches) {
                    stopCollecting = true;
                    result->truncated = true;
                }
            } else {
                stopCollecting = true;
                result->truncated = true;
            }
        }
        if (chars > maxChars) {
            stopCollecting = true;
            result->truncated = true;
        }
        if (before > 0) {
            // 上下文行也只在真要输出时才解码：这里先留原始字节。
            previousRaw.append({lineNumber, raw});
            while (previousRaw.size() > before) previousRaw.removeFirst();
        } else if (!previousRaw.isEmpty()) {
            previousRaw.clear();
        }
    };

    QByteArray buffer;
    bool skippingLongLine = false;
    while (true) {
        if (timer.elapsed() > budgetMs) {
            budgetExceeded = true;
            result->truncated = true;
            break;
        }
        const QByteArray chunk = file.read(kChunkBytes);
        if (chunk.isEmpty()) break;
        result->bytes += chunk.size();
        if (skippingLongLine) {
            const int newline = chunk.indexOf('\n');
            if (newline < 0) continue;
            skippingLongLine = false;
            buffer = chunk.mid(newline + 1);
        } else {
            buffer.append(chunk);
        }
        int start = 0;
        while (true) {
            const int newline = buffer.indexOf('\n', start);
            if (newline < 0) break;
            store(buffer.mid(start, newline - start));
            start = newline + 1;
        }
        buffer.remove(0, start);
        if (buffer.size() > kMaxLineBytes) {
            // 超长的一行：按一行处理一次，剩下的等到下一个换行再继续，行号才不会漂。
            store(buffer.left(kMaxLineBytes));
            buffer.clear();
            skippingLongLine = true;
        }
    }
    if (!buffer.isEmpty() && !budgetExceeded && !skippingLongLine) store(buffer);
    result->scannedLines = lineNumber;
    result->budgetExceeded = budgetExceeded;
    return true;
}

bool readRange(const QString &path, int startLine, int lineCount, int maxChars, LineRange *range,
               QString *problem) {
    if (problem != nullptr) problem->clear();
    if (range == nullptr) return false;
    *range = LineRange{};
    if (startLine < 1) {
        if (problem != nullptr) *problem = tr("startLine 从 1 开始。");
        return false;
    }
    const int count = qBound(1, lineCount, kMaxLines);
    const int charBudget = qBound(1, maxChars, kMaxChars);
    CacheEntry entry;
    if (!ensureIndex(path, &entry, problem)) return false;
    const int total = entry.offsets.size();
    range->totalLines = total;
    range->indexComplete = entry.complete;
    if (startLine > total) {
        range->truncated = true;
        range->stop = LineRange::Stop::EndOfFile;
        return true;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = tr("无法读取日志。");
        return false;
    }
    const int lastRequestedLine = startLine + count - 1;
    const int lastLine = qMin(lastRequestedLine, total);
    range->truncated = lastLine < lastRequestedLine;
    int chars = 0;
    bool charBudgetHit = false;   ///< 字符预算放不下而提前结束
    bool hitEndOfFile = false;    ///< 文件比索引预期的短，读到空行就停
    for (int line = startLine; line <= lastLine; ++line) {
        const qint64 offset = entry.offsets.at(line - 1);
        // 读到长行前缀后，用索引跳过该行剩余字节。
        if (file.pos() != offset && !file.seek(offset)) {
            if (problem != nullptr) *problem = tr("日志定位失败。");
            return false;
        }
        const int remaining = charBudget - chars;
        // 多读一个字符判断是否超预算，再给 CRLF 留空间。
        const qint64 maxBytes = (qMin(remaining, kMaxStoredLineChars) + 1) * 4 + 3;
        QByteArray raw = file.readLine(maxBytes);
        if (raw.isEmpty()) {
            if (file.error() != QFileDevice::NoError) {
                if (problem != nullptr) *problem = tr("无法读取日志。");
                return false;
            }
            range->truncated = true;
            hitEndOfFile = true;
            break;
        }
        const bool hadNewline = raw.endsWith('\n');
        if (hadNewline) raw.chop(1);
        if (raw.endsWith('\r')) raw.chop(1);
        const QString fullText = QString::fromUtf8(raw);
        const bool exceededStored =
            (!hadNewline && !file.atEnd()) || fullText.size() > kMaxStoredLineChars;
        QString text = fullText.size() > kMaxStoredLineChars
                           ? fullText.left(kMaxStoredLineChars)
                           : fullText;
        bool budgetTruncated = false;
        if (text.size() > remaining) {
            range->truncated = true;
            charBudgetHit = true;
            // 后续行留给下一页；当前这一行只返回预算内的前缀。
            if (!range->lines.isEmpty()) break;
            // 预算连一个字符都放不下（或首字符是代理对的一半）：不返回空行，
            // 让续页从本行重新开始 —— 否则这一行会被永远跳过。
            if (remaining <= 0) {
                range->truncatedLine = true;
                break;
            }
            int length = remaining;
            if (length < text.size() && text.at(length - 1).isHighSurrogate()) --length;
            if (length <= 0) {
                range->truncatedLine = true;
                break;
            }
            text.truncate(length);
            range->truncatedLine = true;
            budgetTruncated = true;
        } else if (exceededStored) {
            range->truncated = true;
            range->truncatedLine = true;
        }
        chars += text.size();
        range->lines.append(Line{line, text});
        if (budgetTruncated) break;
    }
    range->firstLine = startLine;
    range->lastLine = range->lines.isEmpty() ? startLine - 1 : range->lines.constLast().number;
    // 续页起点：已返回至少一行（含首行被截断的情况）时前进到下一行，避免超长行原地打转；
    // 仅当预算放不下任何字符（如 maxChars=1 遇代理对）时才停在本行。
    const int resume = range->lines.isEmpty() ? startLine : range->lastLine + 1;
    range->nextStartLine = resume <= total ? resume : 0;
    // 停在哪：字符预算先说（它才是提前结束的原因），其次是文件末尾，最后才是读满请求行数。
    if (charBudgetHit) {
        range->stop = LineRange::Stop::CharBudget;
    } else if (hitEndOfFile || range->lastLine >= total) {
        range->stop = LineRange::Stop::EndOfFile;
    } else {
        range->stop = LineRange::Stop::LineCount;
    }
    return true;
}

}  // namespace AgentLogIndex
