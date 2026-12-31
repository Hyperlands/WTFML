/**
 * @file AgentLoaderTransaction.cpp
 * @brief 加载器改动的定向快照（见 .hpp）。
 */

#include "AgentLoaderTransaction.hpp"

#include "AgentPaths.hpp"

#include "util/AppPaths.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

namespace {

QString sha256Of(const QByteArray &bytes) {
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString recordDir(const QString &id) {
    return AgentLoaderTransaction::transactionsRoot() + QLatin1Char('/') + id;
}

QString manifestPath(const QString &id) { return recordDir(id) + QStringLiteral("/manifest.json"); }

/// 快照文件名：用相对路径的最后两段拼一个安全的 ASCII 名（`versions__<id>.json` 这类）。
QString snapshotFileName(const QString &relativeJsonPath) {
    QString name = relativeJsonPath;
    name.replace(QLatin1Char('/'), QStringLiteral("__"));
    name.replace(QLatin1Char('\\'), QStringLiteral("__"));
    // 只留安全字符：路径分隔已经换掉，剩下的冒号之类一律换成下划线。
    for (int i = 0; i < name.size(); ++i) {
        const QChar ch = name.at(i);
        const bool safe = ch.isLetterOrNumber() || ch == QLatin1Char('.') ||
                          ch == QLatin1Char('-') || ch == QLatin1Char('_');
        if (!safe) name[i] = QLatin1Char('_');
    }
    return name.isEmpty() ? QStringLiteral("snapshot.json") : name;
}

bool writeFileAtomic(const QString &path, const QByteArray &bytes, QString *problem) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderTransaction",
                                                   "写入失败：%1").arg(file.errorString());
        }
        return false;
    }
    return true;
}

}  // namespace

namespace AgentLoaderTransaction {

QString transactionsRoot() { return AgentPaths::transactionsDir(); }

QJsonObject Record::toJson() const {
    QJsonArray extras;
    for (const ExtraFile &file : extraFiles) {
        extras.append(QJsonObject{{QStringLiteral("relativePath"), file.relativePath},
                                 {QStringLiteral("oldSha256"), file.oldSha256}});
    }
    return QJsonObject{{QStringLiteral("schema"), 2},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("instanceId"), instanceId},
                       {QStringLiteral("sessionId"), sessionId},
                       {QStringLiteral("relativeJsonPath"), relativeJsonPath},
                       {QStringLiteral("oldSha256"), oldSha256},
                       {QStringLiteral("oldLoaderId"), oldLoaderId},
                       {QStringLiteral("newLoaderId"), newLoaderId},
                       {QStringLiteral("state"), state},
                       {QStringLiteral("createdAt"), createdAt.toString(Qt::ISODate)},
                       {QStringLiteral("extraFiles"), extras}};
}

Record Record::fromJson(const QJsonObject &object) {
    Record record;
    record.id = object.value(QStringLiteral("id")).toString();
    record.instanceId = object.value(QStringLiteral("instanceId")).toString();
    record.sessionId = object.value(QStringLiteral("sessionId")).toString();
    record.relativeJsonPath = object.value(QStringLiteral("relativeJsonPath")).toString();
    record.oldSha256 = object.value(QStringLiteral("oldSha256")).toString();
    record.oldLoaderId = object.value(QStringLiteral("oldLoaderId")).toString();
    record.newLoaderId = object.value(QStringLiteral("newLoaderId")).toString();
    record.state = object.value(QStringLiteral("state")).toString();
    record.createdAt = QDateTime::fromString(object.value(QStringLiteral("createdAt")).toString(),
                                             Qt::ISODate);
    // schema 1 的旧记录没有这一格：照旧只还原 json。
    for (const QJsonValue &value : object.value(QStringLiteral("extraFiles")).toArray()) {
        const QJsonObject file = value.toObject();
        ExtraFile extra;
        extra.relativePath = file.value(QStringLiteral("relativePath")).toString();
        extra.oldSha256 = file.value(QStringLiteral("oldSha256")).toString();
        if (extra.relativePath.isEmpty()) continue;
        record.extraFiles.append(extra);
    }
    return record;
}

bool prepare(const QString &instanceId, const QString &relativeJsonPath,
             const QByteArray &originalBytes, bool existed, const QString &oldLoaderId,
             const QString &newLoaderId, Record *recordOut, QString *problem,
             const QString &sessionId) {
    return prepare(instanceId, relativeJsonPath, originalBytes, existed, {}, oldLoaderId,
                   newLoaderId, recordOut, problem, sessionId);
}

bool prepare(const QString &instanceId, const QString &relativeJsonPath,
             const QByteArray &originalBytes, bool existed,
             const QList<FilePreImage> &extraFiles, const QString &oldLoaderId,
             const QString &newLoaderId, Record *recordOut, QString *problem,
             const QString &sessionId) {
    // `relativeJsonPath` 是解析后的那份版本 json（改名实例目录里可能是 `<旧名>.json`），
    // 快照、清单与 restore 都按它走，旧名字那份不会被当成替换目标。
    if (instanceId.isEmpty() || relativeJsonPath.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderTransaction", "实例或路径为空。");
        }
        return false;
    }
    Record record;
    record.id = QStringLiteral("loader-") +
                QUuid::createUuid().toString(QUuid::WithoutBraces);
    record.instanceId = instanceId;
    record.sessionId = sessionId;
    record.relativeJsonPath = relativeJsonPath;
    record.oldSha256 = existed ? sha256Of(originalBytes) : QString();
    record.oldLoaderId = oldLoaderId;
    record.newLoaderId = newLoaderId;
    record.state = QStringLiteral("prepared");
    record.createdAt = QDateTime::currentDateTimeUtc();

    const QString root = recordDir(record.id);
    if (!QDir().mkpath(root + QStringLiteral("/snapshots"))) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderTransaction",
                                                   "无法创建快照目录。");
        }
        return false;
    }
    const QString snapshot = root + QStringLiteral("/snapshots/") +
                             snapshotFileName(relativeJsonPath);
    if (existed) {
        if (!writeFileAtomic(snapshot, originalBytes, problem)) return false;
        // 快照落盘之后**回读核对**：这一步是"先存好的"这句承诺的唯一凭据。
        QFile check(snapshot);
        if (!check.open(QIODevice::ReadOnly) || sha256Of(check.readAll()) != record.oldSha256) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate(
                    "AgentLoaderTransaction", "快照回读校验不一致，已中止（未改动任何文件）。");
            }
            QDir(root).removeRecursively();
            return false;
        }
    }
    // 附加文件（meta / 客户端 jar）同一套规矩：落盘 → 回读核对，对不上就整条记录作废。
    for (const FilePreImage &file : extraFiles) {
        if (file.relativePath.isEmpty()) continue;
        ExtraFile extra;
        extra.relativePath = file.relativePath;
        extra.oldSha256 = file.existed ? sha256Of(file.bytes) : QString();
        if (file.existed) {
            const QString extraSnapshot = root + QStringLiteral("/snapshots/") +
                                          snapshotFileName(file.relativePath);
            if (!writeFileAtomic(extraSnapshot, file.bytes, problem)) {
                QDir(root).removeRecursively();
                return false;
            }
            QFile check(extraSnapshot);
            if (!check.open(QIODevice::ReadOnly) || sha256Of(check.readAll()) != extra.oldSha256) {
                if (problem != nullptr) {
                    *problem = QCoreApplication::translate(
                        "AgentLoaderTransaction",
                        "附加文件快照回读校验不一致（%1），已中止（未改动任何文件）。")
                                   .arg(file.relativePath);
                }
                QDir(root).removeRecursively();
                return false;
            }
        }
        record.extraFiles.append(extra);
    }
    const QByteArray manifest =
        QJsonDocument(record.toJson()).toJson(QJsonDocument::Indented);
    if (!writeFileAtomic(manifestPath(record.id), manifest, problem)) return false;
    if (recordOut != nullptr) *recordOut = record;
    return true;
}

Record load(const QString &recordId) {
    if (recordId.isEmpty()) return {};
    QFile file(manifestPath(recordId));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return Record::fromJson(QJsonDocument::fromJson(file.readAll()).object());
}

QJsonObject snapshotInfo(const QString &recordId) {
    const Record record = load(recordId);
    if (record.id.isEmpty()) return {};
    QJsonObject info{{QStringLiteral("recordId"), record.id},
                     {QStringLiteral("relativeJsonPath"), record.relativeJsonPath},
                     {QStringLiteral("hadOriginal"), !record.oldSha256.isEmpty()},
                     {QStringLiteral("oldLoaderId"), record.oldLoaderId},
                     {QStringLiteral("newLoaderId"), record.newLoaderId},
                     {QStringLiteral("state"), record.state}};
    QJsonArray extras;
    for (const ExtraFile &file : record.extraFiles) {
        extras.append(QJsonObject{{QStringLiteral("relativePath"), file.relativePath},
                                 {QStringLiteral("hadOriginal"), !file.oldSha256.isEmpty()}});
    }
    info.insert(QStringLiteral("extraFiles"), extras);
    return info;
}

Record latestForInstance(const QString &instanceId) {
    QDir root(transactionsRoot());
    if (!root.exists() || instanceId.isEmpty()) return {};
    const QFileInfoList dirs =
        root.entryInfoList({QStringLiteral("loader-*")}, QDir::Dirs | QDir::NoDotAndDotDot,
                           QDir::Time);
    for (const QFileInfo &dir : dirs) {
        const Record record = load(dir.fileName());
        if (record.instanceId != instanceId) continue;
        // 只认还能回滚的那两档；已经 rolled_back 的不再重复回滚。
        if (record.state == QLatin1String("prepared") ||
            record.state == QLatin1String("applied")) {
            return record;
        }
    }
    return {};
}

bool restore(const QString &recordId, bool *alreadyMatchesOut, QString *problem) {
    if (alreadyMatchesOut != nullptr) *alreadyMatchesOut = false;
    const Record record = load(recordId);
    if (record.id.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderTransaction",
                                                   "找不到该加载器记录。");
        }
        return false;
    }
    bool everythingMatched = true;
    // 把记录里的每一份文件还原成改动前的样子（json + extraFiles）。
    const auto restoreOne = [&](const QString &relativePath, const QString &oldSha,
                                QString *oneProblem) -> bool {
        const QString target = AppPaths::minecraftDir() + QLatin1Char('/') + relativePath;
        QFile current(target);
        const bool currentExists = current.open(QIODevice::ReadOnly);
        const QByteArray currentBytes = currentExists ? current.readAll() : QByteArray();
        // **读完就关**：Windows 上文件还被本进程打开时，QSaveFile 的替换 / QFile::remove
        // 都会以"拒绝访问"失败（这正是真机上第一次跑出来的形态）。
        if (currentExists) current.close();
        const QString currentSha = currentExists ? sha256Of(currentBytes) : QString();
        if (oldSha.isEmpty()) {
            // 原来没有这个文件：回滚就是把它删掉（仍然只动这一个文件）。
            if (!currentExists) return true;
            if (!QFile::remove(target)) {
                if (oneProblem != nullptr) {
                    *oneProblem = QCoreApplication::translate("AgentLoaderTransaction",
                                                              "删除改动后新建的文件失败。");
                }
                return false;
            }
            everythingMatched = false;
            return true;
        }
        if (currentSha == oldSha) return true;  // 幂等：已经是原来的内容
        const QString snapshot = recordDir(record.id) + QStringLiteral("/snapshots/") +
                                 snapshotFileName(relativePath);
        QFile file(snapshot);
        if (!file.open(QIODevice::ReadOnly)) {
            if (oneProblem != nullptr) {
                *oneProblem = QCoreApplication::translate("AgentLoaderTransaction",
                                                          "无法读取快照，已拒绝回滚。");
            }
            return false;
        }
        const QByteArray bytes = file.readAll();
        if (sha256Of(bytes) != oldSha) {
            if (oneProblem != nullptr) {
                *oneProblem = QCoreApplication::translate("AgentLoaderTransaction",
                                                          "快照哈希不匹配，已拒绝回滚。");
            }
            return false;
        }
        everythingMatched = false;
        return writeFileAtomic(target, bytes, oneProblem);
    };

    if (!restoreOne(record.relativeJsonPath, record.oldSha256, problem)) return false;
    for (const ExtraFile &file : record.extraFiles) {
        if (!restoreOne(file.relativePath, file.oldSha256, problem)) return false;
    }
    if (alreadyMatchesOut != nullptr) *alreadyMatchesOut = everythingMatched;
    return true;
}

bool setState(const QString &recordId, const QString &state, const QString &note,
              QString *problem) {
    Record record = load(recordId);
    if (record.id.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderTransaction",
                                                   "找不到该加载器记录。");
        }
        return false;
    }
    record.state = state;
    QJsonObject json = record.toJson();
    if (!note.isEmpty()) json.insert(QStringLiteral("note"), note.left(500));
    return writeFileAtomic(manifestPath(record.id),
                           QJsonDocument(json).toJson(QJsonDocument::Indented), problem);
}

}  // namespace AgentLoaderTransaction
