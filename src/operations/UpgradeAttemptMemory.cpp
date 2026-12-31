/**
 * @file UpgradeAttemptMemory.cpp
 * @brief 见头文件：升级失败结论的读写（限量、原子写、读不懂不覆盖）。
 */
#include "UpgradeAttemptMemory.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace UpgradeAttemptMemory {
namespace {

constexpr qint64 kMaxFileBytes = 1 * 1024 * 1024;

QJsonObject toJson(const Entry &entry) {
    QJsonObject out;
    out.insert(QStringLiteral("fingerprint"), entry.fingerprint);
    out.insert(QStringLiteral("instanceId"), entry.instanceId);
    out.insert(QStringLiteral("game"), entry.game);
    out.insert(QStringLiteral("loader"), entry.loader);
    out.insert(QStringLiteral("loaderVersion"), entry.loaderVersion);
    out.insert(QStringLiteral("problem"), entry.problem);
    if (!entry.reportId.isEmpty()) out.insert(QStringLiteral("reportId"), entry.reportId);
    out.insert(QStringLiteral("at"), entry.at);
    return out;
}

Entry fromJson(const QJsonObject &object) {
    Entry entry;
    entry.fingerprint = object.value(QStringLiteral("fingerprint")).toString();
    entry.instanceId = object.value(QStringLiteral("instanceId")).toString();
    entry.game = object.value(QStringLiteral("game")).toString();
    entry.loader = object.value(QStringLiteral("loader")).toString();
    entry.loaderVersion = object.value(QStringLiteral("loaderVersion")).toString();
    entry.problem = object.value(QStringLiteral("problem")).toString();
    entry.reportId = object.value(QStringLiteral("reportId")).toString();
    entry.at = object.value(QStringLiteral("at")).toString();
    return entry;
}

/// 读回整份文件。`raw` 非空时带上盘上那份的其它键（写回时原样留着）。
QList<Entry> readAll(const QString &dataRoot, QJsonObject *raw, QString *problem) {
    if (problem != nullptr) problem->clear();
    QFile file(path(dataRoot));
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "无法读取上次失败的记录：%1")
                           .arg(file.errorString());
        }
        return {};
    }
    if (file.size() > kMaxFileBytes) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "上次失败的记录文件过大，无法解析。");
        }
        return {};
    }
    const QByteArray bytes = file.readAll();
    file.close();
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    if (!document.isObject()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "上次失败的记录无法解析（不是 JSON 对象）。");
        }
        return {};
    }
    if (raw != nullptr) *raw = document.object();
    QList<Entry> out;
    for (const QJsonValue &value : document.object().value(QStringLiteral("entries")).toArray()) {
        if (value.isObject()) out.append(fromJson(value.toObject()));
    }
    return out;
}

bool writeAll(const QString &dataRoot, const QJsonObject &raw, const QList<Entry> &entries,
              QString *problem) {
    QJsonArray array;
    for (const Entry &entry : entries) array.append(toJson(entry));
    QJsonObject root = raw;
    root.insert(QStringLiteral("schema"), root.value(QStringLiteral("schema")).toInt(1));
    root.insert(QStringLiteral("entries"), array);
    const QFileInfo info(path(dataRoot));
    if (!info.absoluteDir().exists() && !QDir().mkpath(info.absolutePath())) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "无法创建记录目录：%1")
                           .arg(QDir::toNativeSeparators(info.absolutePath()));
        }
        return false;
    }
    QSaveFile file(path(dataRoot));
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "无法保存上次失败的记录：%1")
                           .arg(file.errorString());
        }
        return false;
    }
    return true;
}

}  // namespace

QString path(const QString &dataRoot) {
    return QDir(dataRoot).filePath(QStringLiteral("cache/upgrade-attempts.json"));
}

QList<Entry> read(const QString &dataRoot, QString *problem) {
    return readAll(dataRoot, nullptr, problem);
}

bool remember(const QString &dataRoot, const Entry &entry, QString *problem) {
    if (problem != nullptr) problem->clear();
    if (entry.fingerprint.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "方案指纹为空，未记录本次失败。");
        }
        return false;
    }
    QJsonObject raw;
    QString readProblem;
    QList<Entry> entries = readAll(dataRoot, &raw, &readProblem);
    if (!readProblem.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("UpgradeAttemptMemory",
                                                   "本次失败未记录。原因：%1")
                           .arg(readProblem);
        }
        return false;
    }
    // 同一指纹只留最新的一条：它是「上一次」的结论，旧的那些只会让人以为是不同的方案。
    for (int i = entries.size() - 1; i >= 0; --i) {
        if (entries.at(i).fingerprint == entry.fingerprint) entries.removeAt(i);
    }
    entries.prepend(entry);
    while (entries.size() > kMaxEntries) entries.removeLast();
    return writeAll(dataRoot, raw, entries, problem);
}

bool find(const QString &dataRoot, const QString &fingerprint, Entry *out, QString *problem) {
    QString readProblem;
    const QList<Entry> entries = readAll(dataRoot, nullptr, &readProblem);
    if (problem != nullptr) *problem = readProblem;
    if (!readProblem.isEmpty() || fingerprint.isEmpty()) return false;
    for (const Entry &entry : entries) {
        if (entry.fingerprint != fingerprint) continue;
        if (out != nullptr) *out = entry;
        return true;
    }
    return false;
}

bool forget(const QString &dataRoot, const QString &fingerprint, QString *problem) {
    if (problem != nullptr) problem->clear();
    if (fingerprint.isEmpty()) return true;
    QJsonObject raw;
    QString readProblem;
    QList<Entry> entries = readAll(dataRoot, &raw, &readProblem);
    if (!readProblem.isEmpty()) {
        if (problem != nullptr) *problem = readProblem;
        return false;
    }
    bool removed = false;
    for (int i = entries.size() - 1; i >= 0; --i) {
        if (entries.at(i).fingerprint != fingerprint) continue;
        entries.removeAt(i);
        removed = true;
    }
    if (!removed) return true;  // 盘上本来就没有这一条：没什么可清的。
    return writeAll(dataRoot, raw, entries, problem);
}

}  // namespace UpgradeAttemptMemory
