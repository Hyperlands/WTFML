/**
 * @file AgentSessionStore.cpp
 * @brief 会话落盘实现（见 .hpp 的稳定点/顺序约束）。
 */

#include "AgentSessionStore.hpp"

#include "AgentLoaderInstall.hpp"
#include "AgentLoaderTransaction.hpp"
#include "AgentPaths.hpp"
#include "AgentAttachmentStore.hpp"
#include "AgentRepairState.hpp"
#include "AgentRepairTransaction.hpp"
#include "AgentSessionCrypto.hpp"
#include "AgentSessionLog.hpp"
#include "AgentWorkspaceStore.hpp"
#include "../manage/FolderManager.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QPair>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

#include <algorithm>

namespace {

QString nowStamp() {
    return QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'"));
}

QString recoveryStamp() {
    return QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddTHHmmsszzz"));
}

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

int snapshotCount() { return 3; }

/// 加密正文在盘上比明文多出 magic 前缀与 DPAPI 头（固定几百字节，不随正文增长）。
/// 8 MB 上限按**明文**判（`save()` 与 `load()` 同一口径），读盘时给这一段余量，
/// 真正的判定在解密之后 —— 按 `.enc` 的字节数判会让贴近上限的会话存得进去、载不回来。
constexpr qint64 kEncryptedBodyOverheadBytes = 64 * 1024;

bool samePath(const QString &a, const QString &b) {
    return QString::compare(QDir::cleanPath(QFileInfo(a).absoluteFilePath()),
                            QDir::cleanPath(QFileInfo(b).absoluteFilePath()),
                            Qt::CaseInsensitive) == 0;
}

bool endedWorkspaceStatus(const QString &status) {
    return status == QLatin1String("committed") || status == QLatin1String("rolled_back") ||
           status == QLatin1String("cancelled") || status == QLatin1String("failed") ||
           status == QLatin1String("done") || status == QLatin1String("cleaned");
}

bool readJsonObject(const QString &path, QJsonObject *out) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return false;
    if (out != nullptr) *out = doc.object();
    return true;
}

struct LinkedSessionIds {
    QSet<QString> txIds;
    QSet<QString> wsIds;
    QSet<QString> loaderIds;
    QSet<QString> installIds;
};

void recordTypedId(const QString &id, LinkedSessionIds *out) {
    if (id.isEmpty() || out == nullptr) return;
    if (AgentRepairTransactionStore::validId(id)) {
        out->txIds.insert(id);
    } else if (AgentWorkspaceStore::validId(id)) {
        out->wsIds.insert(id);
    } else if (id.startsWith(QLatin1String("loader-")) && !id.contains(QLatin1Char('/')) &&
               !id.contains(QLatin1Char('\\'))) {
        out->loaderIds.insert(id);
    } else if (id.startsWith(QLatin1String("install-")) && !id.contains(QLatin1Char('/')) &&
               !id.contains(QLatin1Char('\\'))) {
        out->installIds.insert(id);
    }
}

void collectLinkedIdsFromState(const QString &statePath, LinkedSessionIds *out) {
    QJsonObject object;
    if (out == nullptr || !readJsonObject(statePath, &object)) return;
    const QJsonValue tx = object.value(QStringLiteral("transaction"));
    const QString txId = tx.isObject() ? tx.toObject().value(QStringLiteral("id")).toString()
                                       : object.value(QStringLiteral("transactionId")).toString();
    if (AgentRepairTransactionStore::validId(txId)) out->txIds.insert(txId);
    for (const QJsonValue &value : object.value(QStringLiteral("writes")).toArray()) {
        const QJsonObject write = value.toObject();
        const QString wTx = write.value(QStringLiteral("transactionId")).toString();
        const QString wWs = write.value(QStringLiteral("workspaceId")).toString();
        if (AgentRepairTransactionStore::validId(wTx)) out->txIds.insert(wTx);
        if (AgentWorkspaceStore::validId(wWs)) out->wsIds.insert(wWs);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("changes")).toArray()) {
        recordTypedId(value.toObject().value(QStringLiteral("id")).toString(), out);
    }
    const QJsonObject stepOutputs =
        object.value(QStringLiteral("plan")).toObject().value(QStringLiteral("stepOutputs")).toObject();
    for (auto it = stepOutputs.constBegin(); it != stepOutputs.constEnd(); ++it) {
        const QJsonObject entry = it.value().toObject();
        recordTypedId(entry.value(QStringLiteral("transactionId")).toString(), out);
        recordTypedId(entry.value(QStringLiteral("workspaceId")).toString(), out);
        recordTypedId(entry.value(QStringLiteral("recordId")).toString(), out);
    }
}

bool removeStagingForTransaction(const QString &stagingRoot, const QString &txId,
                                 QString *problem) {
    QDir dir(stagingRoot);
    if (!dir.exists() || !AgentRepairTransactionStore::validId(txId)) return true;
    const QString prefix = txId + QLatin1Char('-');
    const QString bisectPrefix = QStringLiteral("bisect-") + txId + QLatin1Char('-');
    const QFileInfoList entries =
        dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const QFileInfo &info : entries) {
        const QString name = info.fileName();
        if (!name.startsWith(prefix) && !name.startsWith(bisectPrefix)) continue;
        if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentSessionStore",
                                                       "暂存目录删除失败：%1")
                               .arg(info.absoluteFilePath());
            }
            return false;
        }
    }
    return true;
}

bool removeTransactionArtifacts(const QString &transactionsRoot, const QString &stagingRoot,
                                const QString &txId, QString *problem) {
    if (!AgentRepairTransactionStore::validId(txId)) return true;
    const QString dirPath = transactionsRoot + QLatin1Char('/') + txId;
    if (QFileInfo::exists(dirPath) && !removeTreeWithoutFollowingLinks(dirPath)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore",
                                                   "事务附属目录删除失败：%1")
                           .arg(dirPath);
        }
        return false;
    }
    if (!removeStagingForTransaction(stagingRoot, txId, problem)) return false;
    const QString jsonPath = transactionsRoot + QLatin1Char('/') + txId + QStringLiteral(".json");
    if (QFileInfo::exists(jsonPath) && !QFile::remove(jsonPath)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore",
                                                   "事务记录删除失败：%1")
                           .arg(jsonPath);
        }
        return false;
    }
    return true;
}

bool removeWorkspaceArtifacts(const QString &workspacesRoot, const QString &wsId,
                              const QString &recordedRootPath, QString *problem) {
    if (!AgentWorkspaceStore::validId(wsId)) return true;
    if (!recordedRootPath.isEmpty() && QFileInfo::exists(recordedRootPath)) {
        const QString expectedRoot = AgentWorkspaceStore(workspacesRoot).workspaceRoot(wsId);
        if (samePath(recordedRootPath, expectedRoot) &&
            !removeTreeWithoutFollowingLinks(recordedRootPath)) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentSessionStore",
                                                       "工作区副本删除失败：%1")
                               .arg(recordedRootPath);
            }
            return false;
        }
    }
    const QString dirPath = workspacesRoot + QLatin1Char('/') + wsId;
    if (QFileInfo::exists(dirPath) && !removeTreeWithoutFollowingLinks(dirPath)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore",
                                                   "工作区日志目录删除失败：%1")
                           .arg(dirPath);
        }
        return false;
    }
    const QString jsonPath = workspacesRoot + QLatin1Char('/') + wsId + QStringLiteral(".json");
    if (QFileInfo::exists(jsonPath) && !QFile::remove(jsonPath)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore",
                                                   "工作区记录删除失败：%1")
                           .arg(jsonPath);
        }
        return false;
    }
    return true;
}

bool safeChildName(const QString &name) {
    if (name.isEmpty() || name.size() > 80 || name == QLatin1String(".") ||
        name == QLatin1String("..")) {
        return false;
    }
    for (const QChar ch : name) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char('-') && ch != QLatin1Char('_')) {
            return false;
        }
    }
    return true;
}

}  // namespace

AgentSessionStore::AgentSessionStore(const QString &root)
    : m_root(root.isEmpty() ? AgentPaths::dataDir() : QDir::cleanPath(root)) {}

void AgentSessionStore::setRoot(const QString &root) {
    m_root = root.isEmpty() ? AgentPaths::dataDir() : QDir::cleanPath(root);
}

QString AgentSessionStore::sessionsDir() const { return m_root + QStringLiteral("/sessions"); }
int AgentSessionStore::maxBodyBytes() { return 8 * 1024 * 1024; }
int AgentSessionStore::maxMessages() { return 2000; }

QString AgentSessionStore::metaPath(const QString &id) const {
    return sessionsDir() + QLatin1Char('/') + id + QStringLiteral(".meta.json");
}
QString AgentSessionStore::plainBodyPath(const QString &id) const {
    return sessionsDir() + QLatin1Char('/') + id + QStringLiteral(".json");
}
QString AgentSessionStore::encryptedBodyPath(const QString &id) const {
    return sessionsDir() + QLatin1Char('/') + id + QStringLiteral(".enc");
}
QString AgentSessionStore::bodyPath(const AgentSessionMeta &meta) const {
    return meta.encrypted ? encryptedBodyPath(meta.id) : plainBodyPath(meta.id);
}
QString AgentSessionStore::recoveryDir(const QString &id) const {
    return sessionsDir() + QStringLiteral("/.recovery/") + id;
}
QString AgentSessionStore::artifactDir(const QString &id) const {
    return m_root + QStringLiteral("/artifacts/") + id;
}
QString AgentSessionStore::attachmentDir(const QString &id) const {
    return m_root + QStringLiteral("/attachments/") + id;
}
QString AgentSessionStore::cacheDir(const QString &id) const {
    return m_root + QStringLiteral("/cache/") + id;
}
QString AgentSessionStore::transactionsDir() const {
    return m_root + QStringLiteral("/transactions");
}
QString AgentSessionStore::workspacesDir() const {
    return m_root + QStringLiteral("/workspaces");
}
QString AgentSessionStore::stagingDir() const {
    return m_root + QStringLiteral("/staging");
}
QString AgentSessionStore::logsDir() const {
    return m_root + QStringLiteral("/logs");
}

bool AgentSessionStore::writeAtomic(const QString &path, const QByteArray &bytes,
                                    QString *problem) const {
    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法创建目录：%1").arg(info.absolutePath());
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法写入：%1").arg(path);
        return false;
    }
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "写入磁盘失败：%1").arg(path);
        return false;
    }
    return true;
}

bool AgentSessionStore::readMeta(const QString &path, AgentSessionMeta *meta,
                                 QString *problem) const {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法读取元数据：%1").arg(path);
        return false;
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "元数据损坏：%1").arg(path);
        return false;
    }
    const AgentSessionMeta parsed = AgentSessionMeta::fromJson(document.object());
    if (parsed.schema > 1) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore", "会话版本过新（schema %1），当前版本不覆盖原文件。")
                           .arg(parsed.schema);
        }
        return false;
    }
    if (parsed.id.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "元数据缺少 id：%1").arg(path);
        return false;
    }
    *meta = parsed;
    return true;
}

bool AgentSessionStore::writeMeta(const AgentSessionMeta &meta, QString *problem) const {
    return writeAtomic(metaPath(meta.id),
                       QJsonDocument(meta.toJson()).toJson(QJsonDocument::Indented), problem);
}

bool AgentSessionStore::create(AgentSession *session, QString *problem) {
    if (session == nullptr) {
        return false;
    }
    AgentSession created;
    created.meta.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    created.meta.title = AgentSessionTitle::defaultTitle();
    created.meta.createdAt = QDateTime::currentDateTimeUtc();
    created.meta.updatedAt = created.meta.createdAt;
    created.meta.encrypted = false;
    created.meta.skill = QStringLiteral("general");
    if (!save(created, false, problem)) {
        return false;
    }
    *session = created;
    return true;
}

bool AgentSessionStore::save(const AgentSession &session, bool snapshot, QString *problem,
                             bool keepUpdatedAt) {
    if (session.meta.id.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话缺少 id。");
        return false;
    }
    if (session.messages.size() > maxMessages()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore", "会话超过 %1 条消息，已停止追加，可导出或新建会话。")
                           .arg(maxMessages());
        }
        return false;
    }

    QJsonArray messages;
    for (const Agent::Message &message : session.messages) {
        messages.append(message.toJson());
    }
    QJsonObject body{{QStringLiteral("schema"), 1},
                     {QStringLiteral("messages"), messages},
                     {QStringLiteral("summary"), session.summary},
                     {QStringLiteral("usage"), session.usage.toJson()},
                     {QStringLiteral("usageRequestCount"), session.usageRequestCount},
                     {QStringLiteral("pendingApproval"), session.pendingApproval}};
    if (!session.autoExecuted.isEmpty()) {
        body.insert(QStringLiteral("autoExecuted"), session.autoExecuted);
    }
    QByteArray plain = QJsonDocument(body).toJson(QJsonDocument::Indented);
    if (plain.size() > maxBodyBytes()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore", "会话正文超过 %1 MB，已停止追加，可导出或新建会话。")
                           .arg(maxBodyBytes() / (1024 * 1024));
        }
        return false;
    }

    AgentSessionMeta meta = session.meta;
    meta.messageCount = session.messages.size();
    if (!keepUpdatedAt) {
        meta.updatedAt = QDateTime::currentDateTimeUtc();
        if (!session.messages.isEmpty() && session.messages.constLast().createdAt.isValid()) {
            meta.updatedAt = std::max(meta.updatedAt, session.messages.constLast().createdAt.toUTC());
        }
    }
    if (!session.messages.isEmpty()) {
        const Agent::Message &last = session.messages.constLast();
        meta.lastTurnState = Agent::statusKey(last.status);
    }

    QByteArray finalBytes = plain;
    if (meta.encrypted) {
        finalBytes = AgentSessionCrypto::encrypt(plain);
        if (finalBytes.isEmpty()) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentSessionStore", "整会话加密失败，已保留原正文。");
            }
            return false;
        }
    }
    meta.bodySha256 = sha256Hex(finalBytes);

    // 切换存储方式要保留一对可读的正文和元数据。元数据提交前不能移除旧正文。
    const QString target = bodyPath(meta);
    const QString stale = meta.encrypted ? plainBodyPath(meta.id) : encryptedBodyPath(meta.id);
    const bool hasStale = QFileInfo::exists(stale);
    const bool newTarget = hasStale && !QFileInfo::exists(target);
    QByteArray previousMeta;
    if (hasStale) {
        QFile file(metaPath(meta.id));
        if (file.open(QIODevice::ReadOnly)) previousMeta = file.readAll();
    }
    if (!writeAtomic(target, finalBytes, problem)) return false;
    if (!writeMeta(meta, problem)) {
        if (newTarget) QFile::remove(target);
        return false;
    }
    if (hasStale && !QFile::remove(stale)) {
        if (newTarget && !previousMeta.isEmpty() && writeAtomic(metaPath(meta.id), previousMeta, nullptr))
            QFile::remove(target);
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法删除旧正文：%1").arg(stale);
        return false;
    }
    if (snapshot) {
        snapshotAfterSave(meta.id, nullptr);
    }
    return true;
}

bool AgentSessionStore::encryptHistory(const QString &id, bool clearLogs, QString *problem) const {
    const auto fail = [problem](const QString &message) {
        if (problem) *problem = message;
        return false;
    };
    const auto linked = [](const QString &path) {
        const QFileInfo info(path);
        return info.isSymLink() || info.isJunction();
    };
    const auto readBytes = [&linked](const QString &path, qint64 limit) {
        QFile file(path);
        if (linked(path) || !file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > limit)
            return QByteArray();
        const QByteArray bytes = file.read(file.size());
        return bytes.size() == file.size() && bytes.size() <= limit ? bytes : QByteArray();
    };
    const auto verifiedEncryption = [](const QByteArray &bytes) {
        const QByteArray encrypted = AgentSessionCrypto::encrypt(bytes);
        return !encrypted.isEmpty() && AgentSessionCrypto::decrypt(encrypted) == bytes
                   ? encrypted : QByteArray();
    };

    // 先核对当前正文。迁移范围只包括本会话的 .img 和快照目录，不遍历工作区或外部链接。
    AgentSessionMeta current;
    if (!safeChildName(id) || linked(sessionsDir()) || linked(metaPath(id)) ||
        !readMeta(metaPath(id), &current, nullptr) || current.id != id || !current.encrypted) {
        return fail(QCoreApplication::translate("AgentSessionStore", "请先开启当前会话的加密存储。"));
    }
    const qint64 bodyLimit = maxBodyBytes() + kEncryptedBodyOverheadBytes;
    const QByteArray body = readBytes(encryptedBodyPath(id), bodyLimit);
    if (body.isEmpty() || sha256Hex(body) != current.bodySha256 || AgentSessionCrypto::decrypt(body).isEmpty())
        return fail(QCoreApplication::translate("AgentSessionStore", "当前密文校验失败，未迁移历史数据。"));

    const QDir attachments(attachmentDir(id));
    const QDir recovery(recoveryDir(id));
    if (linked(attachments.absolutePath()) || linked(m_root + QStringLiteral("/attachments")) ||
        linked(recovery.absolutePath()) || linked(sessionsDir() + QStringLiteral("/.recovery")) ||
        (attachments.exists() && !attachments.isReadable()) || (recovery.exists() && !recovery.isReadable()))
        return fail(QCoreApplication::translate("AgentSessionStore", "无法安全读取历史目录，已停止迁移。"));

    const auto files = attachments.entryInfoList({QStringLiteral("*.img")}, QDir::Files | QDir::Hidden | QDir::System);
    for (const QFileInfo &info : files) {
        const QString path = info.absoluteFilePath();
        const QByteArray bytes = readBytes(path, AgentAttachmentStore::defaultSessionQuotaBytes() + kEncryptedBodyOverheadBytes);
        if (AgentSessionCrypto::isEncryptedBody(bytes)) {
            if (!AgentSessionCrypto::decrypt(bytes).isEmpty()) continue;
        } else if (!bytes.isEmpty()) {
            const QByteArray encrypted = verifiedEncryption(bytes);
            if (!encrypted.isEmpty() && writeAtomic(path, encrypted, nullptr)) continue;
        }
        return fail(QCoreApplication::translate("AgentSessionStore", "附件迁移未完成。已保留未转换的文件，可重试。"));
    }

    const auto snapshotFailure = [] {
        return QCoreApplication::translate("AgentSessionStore", "恢复快照迁移未完成。请检查快照后重试，未清理日志。");
    };
    const auto snapshots = recovery.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &info : snapshots) {
        const QDir dir(info.absoluteFilePath());
        const QString metaFile = dir.filePath(QStringLiteral("meta.json"));
        const QString plainFile = dir.filePath(id + QStringLiteral(".json"));
        const QString encFile = dir.filePath(id + QStringLiteral(".enc"));
        QJsonObject object;
        if (linked(info.absoluteFilePath()) || linked(metaFile) || linked(plainFile) || linked(encFile) ||
            !readJsonObject(metaFile, &object)) return fail(snapshotFailure());
        const AgentSessionMeta meta = AgentSessionMeta::fromJson(object);
        if (meta.id != id || meta.schema > 1) return fail(snapshotFailure());

        // 先生成可解密的正文，再原子切换元数据，最后才移除内容一致的旧明文。
        // 上次若中断在最后一步，重试时先比对两份内容，避免误删。
        const QByteArray bytes = readBytes(meta.encrypted ? encFile : plainFile, bodyLimit);
        if (bytes.isEmpty() || sha256Hex(bytes) != meta.bodySha256) return fail(snapshotFailure());
        if (meta.encrypted) {
            const QByteArray plain = AgentSessionCrypto::decrypt(bytes);
            if (plain.isEmpty()) return fail(snapshotFailure());
            if (!QFileInfo::exists(plainFile)) continue;
            if (readBytes(plainFile, bodyLimit) != plain) return fail(snapshotFailure());
        } else {
            // 元数据写入前中断时可能已有新文件，校验一致才可继续。
            const bool pending = QFileInfo::exists(encFile);
            const QByteArray encrypted = pending ? readBytes(encFile, bodyLimit) : verifiedEncryption(bytes);
            if (encrypted.isEmpty() || (pending && AgentSessionCrypto::decrypt(encrypted) != bytes) ||
                (!pending && !writeAtomic(encFile, encrypted, nullptr))) return fail(snapshotFailure());
            object.insert(QStringLiteral("encrypted"), true);
            object.insert(QStringLiteral("bodySha256"), sha256Hex(encrypted));
            if (!writeAtomic(metaFile, QJsonDocument(object).toJson(QJsonDocument::Indented), nullptr))
                return fail(snapshotFailure());
        }
        if (!QFile::remove(plainFile)) return fail(snapshotFailure());
    }

    if (clearLogs && !AgentSessionLog::clearFiles(logsDir(), id))
        return fail(QCoreApplication::translate("AgentSessionStore", "历史数据已加密，旧日志未能全部清除。"));
    return true;
}


bool AgentSessionStore::load(const QString &sessionId, AgentSession *session, QString *problem) {
    if (session == nullptr || sessionId.isEmpty()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话 id 为空。");
        return false;
    }
    AgentSessionMeta meta;
    if (!readMeta(metaPath(sessionId), &meta, problem)) {
        return false;
    }
    const QString path = bodyPath(meta);
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = meta.encrypted ? QCoreApplication::translate("AgentSessionStore", "无法解密：加密正文不存在或不可读。")
                                      : QCoreApplication::translate("AgentSessionStore", "无法读取会话正文：%1").arg(path);
        }
        return false;
    }
    // 读盘前的粗闸：明文正文就是文件本身；加密正文多一段固定开销，放宽到上限 + 开销。
    const qint64 storedLimit = meta.encrypted
                                   ? qint64(maxBodyBytes()) + kEncryptedBodyOverheadBytes
                                   : qint64(maxBodyBytes());
    if (file.size() > storedLimit) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话正文超过大小上限，拒绝载入。");
        return false;
    }
    QByteArray stored = file.readAll();
    file.close();

    QByteArray plain = stored;
    if (meta.encrypted) {
        plain = AgentSessionCrypto::decrypt(stored);
        if (plain.isEmpty()) {
            // 明确不回退明文：换用户/换机器/值损坏都只能报错。
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法解密该会话（账户变更、设备变更或内容损坏）。");
            return false;
        }
    }
    // 与 `save()` 同一口径：上限判的是明文大小。
    if (plain.size() > maxBodyBytes()) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话正文超过大小上限，拒绝载入。");
        return false;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(plain, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        quarantine(path, nullptr);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore", "会话正文损坏，已隔离原文件，可从恢复快照手动恢复。");
        }
        return false;
    }
    const QJsonObject root = document.object();
    const int schema = root.value(QStringLiteral("schema")).toInt(1);
    if (schema > 1) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentSessionStore", "会话版本过新（schema %1），不覆盖原文件。").arg(schema);
        }
        return false;
    }

    AgentSession loaded;
    loaded.meta = meta;
    for (const QJsonValue &value : root.value(QStringLiteral("messages")).toArray()) {
        Agent::Message message = Agent::Message::fromJson(value.toObject());
        if (message.status == Agent::MessageStatus::Streaming) {
            // 上次退出时还在流式：恢复成“已中断”，不自动重发。
            message.status = Agent::MessageStatus::Interrupted;
        }
        loaded.messages.append(message);
    }
    loaded.summary = root.value(QStringLiteral("summary")).toObject();
    loaded.usage = Agent::Usage::fromJson(root.value(QStringLiteral("usage")).toObject());
    loaded.usageRequestCount = qMax(qint64{0}, root.value(QStringLiteral("usageRequestCount")).toInteger());
    loaded.pendingApproval = root.value(QStringLiteral("pendingApproval")).toObject();
    loaded.autoExecuted = root.value(QStringLiteral("autoExecuted")).toArray();

    // 两次提交之间崩溃：正文是真相，元数据按正文重算（不删原文件）。
    const QString actualSha = sha256Hex(stored);
    if (meta.bodySha256 != actualSha || meta.messageCount != loaded.messages.size()) {
        loaded.meta.bodySha256 = actualSha;
        loaded.meta.messageCount = loaded.messages.size();
        loaded.meta.lastTurnState = loaded.messages.isEmpty()
                                        ? QStringLiteral("complete")
                                        : Agent::statusKey(loaded.messages.constLast().status);
        writeMeta(loaded.meta, nullptr);
    }
    // 流式恢复成 interrupted 之后，元数据也跟着改（只在盘上那一份需要时）。
    const QString lastState = loaded.messages.isEmpty()
                                  ? QStringLiteral("complete")
                                  : Agent::statusKey(loaded.messages.constLast().status);
    if (loaded.meta.lastTurnState != lastState) {
        loaded.meta.lastTurnState = lastState;
        writeMeta(loaded.meta, nullptr);
    }
    *session = loaded;
    return true;
}

bool AgentSessionStore::list(QList<AgentSessionMeta> *metas, QString *problem) {
    if (metas == nullptr) {
        return false;
    }
    metas->clear();
    QDir dir(sessionsDir());
    if (!dir.exists()) {
        return true;
    }
    QStringList problems;
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.meta.json")}, QDir::Files, QDir::Name);
    for (const QFileInfo &file : files) {
        AgentSessionMeta meta;
        QString error;
        if (readMeta(file.absoluteFilePath(), &meta, &error)) {
            metas->append(meta);
            continue;
        }
        problems.append(error);
        // 损坏的元数据不当作空会话，也不从列表里悄悄消失。
        AgentSessionMeta broken;
        broken.id = file.fileName().chopped(QStringLiteral(".meta.json").size());
        broken.title = QCoreApplication::translate("AgentSessionStore", "损坏，已隔离");
        broken.updatedAt = file.lastModified().toUTC();
        broken.corrupt = true;
        if (!broken.id.isEmpty()) {
            metas->append(broken);
        }
    }
    std::sort(metas->begin(), metas->end(), [](const AgentSessionMeta &a, const AgentSessionMeta &b) {
        if (a.pinned != b.pinned) return a.pinned;
        if (a.updatedAt != b.updatedAt) return a.updatedAt > b.updatedAt;
        return a.id < b.id;
    });
    if (!problems.isEmpty() && problem != nullptr) {
        *problem = problems.join(QLatin1Char('\n'));
    }
    return true;
}

bool AgentSessionStore::rename(const QString &sessionId, const QString &title, QString *problem) {
    AgentSessionMeta meta;
    if (!readMeta(metaPath(sessionId), &meta, problem)) return false;
    QString cleaned = title.simplified();
    if (cleaned.isEmpty()) cleaned = AgentSessionTitle::defaultTitle();
    meta.title = cleaned.left(80);
    meta.updatedAt = QDateTime::currentDateTimeUtc();
    return writeMeta(meta, problem);
}

bool AgentSessionStore::setPinned(const QString &sessionId, bool pinned, QString *problem) {
    AgentSessionMeta meta;
    if (!readMeta(metaPath(sessionId), &meta, problem)) return false;
    meta.pinned = pinned;
    meta.updatedAt = QDateTime::currentDateTimeUtc();
    return writeMeta(meta, problem);
}

bool AgentSessionStore::requestDeletion(const QString &sessionId, QString *problem) {
    AgentSessionMeta meta;
    if (!readMeta(metaPath(sessionId), &meta, problem)) return false;
    meta.deletionState = QStringLiteral("pending");
    return writeMeta(meta, problem);
}

bool AgentSessionStore::completeDeletion(const QString &sessionId, QString *problem,
                                         QString *stageOut) {
    AgentSessionMeta meta;
    if (!readMeta(metaPath(sessionId), &meta, problem)) return false;
    if (meta.deletionState != QLatin1String("pending") &&
        meta.deletionState != QLatin1String("deleting")) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话没有待删除标记。");
        return false;
    }

    // ① 删除状态文件前先收集旧版记录里的关联 ID，并拦截仍在提交/回滚中的事务。
    LinkedSessionIds linked;
    const QString statePath = sessionsDir() + QLatin1Char('/') + sessionId + QStringLiteral(".state.json");
    collectLinkedIdsFromState(statePath, &linked);
    const QString txRoot = transactionsDir();
    const QString wsRoot = workspacesDir();
    const QString stRoot = stagingDir();
    QList<AgentRepairTransactionRecord> txRecords;
    AgentRepairTransactionStore(txRoot).list(&txRecords, nullptr);
    for (const AgentRepairTransactionRecord &record : txRecords) {
        const bool belongs = record.sessionId == sessionId || linked.txIds.contains(record.id);
        if (!belongs) continue;
        if (record.state == QLatin1String("committing") ||
            record.state == QLatin1String("rolling_back")) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentSessionStore",
                                                       "关联事务 %1 仍在提交或回滚，暂不删除会话。")
                               .arg(record.id);
            }
            if (stageOut != nullptr) *stageOut = QStringLiteral("transactions");
            return false;
        }
    }

    meta.deletionState = QStringLiteral("deleting");
    if (!writeMeta(meta, problem)) return false;

    for (const QString &path : {plainBodyPath(sessionId), encryptedBodyPath(sessionId)}) {
        if (QFileInfo::exists(path) && !QFile::remove(path)) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "正文删除失败：%1").arg(path);
            if (stageOut != nullptr) *stageOut = QStringLiteral("body");
            return false;
        }
    }
    // 损坏隔离的正文（`<id>.json.corrupt-*` / `<id>.enc.corrupt-*`）一并删除。
    const QDir sessDir(sessionsDir());
    const QFileInfoList quarantinedBodies = sessDir.entryInfoList(
        {sessionId + QStringLiteral(".json.corrupt-*"),
         sessionId + QStringLiteral(".enc.corrupt-*")},
        QDir::Files);
    for (const QFileInfo &file : quarantinedBodies) {
        if (!QFile::remove(file.absoluteFilePath())) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentSessionStore", "正文删除失败：%1")
                               .arg(file.absoluteFilePath());
            }
            if (stageOut != nullptr) *stageOut = QStringLiteral("body");
            return false;
        }
    }
    // 档名按路径配，不靠 `endsWith` 猜：加一个目录就多一档，猜错会把别的东西报成别的档。
    const QList<QPair<QString, QString>> directories{
        {recoveryDir(sessionId), QStringLiteral("snapshots")},
        {artifactDir(sessionId), QStringLiteral("artifacts")},
        {attachmentDir(sessionId), QStringLiteral("attachments")},
        {cacheDir(sessionId), QStringLiteral("cache")}};
    for (const QPair<QString, QString> &entry : directories) {
        if (QFileInfo::exists(entry.first) && !removeTreeWithoutFollowingLinks(entry.first)) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话附属文件删除失败：%1").arg(entry.first);
            if (stageOut != nullptr) *stageOut = entry.second;
            return false;
        }
    }

    // ② 删除本会话关联的事务与暂存目录（绝不碰 `backups/files` 或 `backups/maintenance`）。
    for (const AgentRepairTransactionRecord &record : txRecords) {
        const bool belongs = record.sessionId == sessionId || linked.txIds.contains(record.id);
        if (!belongs) continue;
        if (AgentWorkspaceStore::validId(record.workspaceId)) {
            linked.wsIds.insert(record.workspaceId);
        }
        linked.txIds.remove(record.id);
        if (!removeTransactionArtifacts(txRoot, stRoot, record.id, problem)) {
            if (stageOut != nullptr) *stageOut = QStringLiteral("transactions");
            return false;
        }
    }
    for (const QString &txId : std::as_const(linked.txIds)) {
        if (!removeTransactionArtifacts(txRoot, stRoot, txId, problem)) {
            if (stageOut != nullptr) *stageOut = QStringLiteral("transactions");
            return false;
        }
    }
    const QDir txDir(txRoot);
    if (txDir.exists()) {
        const QFileInfoList loaderDirs =
            txDir.entryInfoList({QStringLiteral("loader-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &info : loaderDirs) {
            QJsonObject manifest;
            const bool hasManifest = readJsonObject(
                info.absoluteFilePath() + QStringLiteral("/manifest.json"), &manifest);
            const AgentLoaderTransaction::Record record =
                hasManifest ? AgentLoaderTransaction::Record::fromJson(manifest)
                            : AgentLoaderTransaction::Record{};
            const bool belongs = (hasManifest && record.sessionId == sessionId) ||
                                 linked.loaderIds.contains(info.fileName());
            if (!belongs) continue;
            if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
                if (problem != nullptr) {
                    *problem = QCoreApplication::translate("AgentSessionStore",
                                                           "加载器事务删除失败：%1")
                                   .arg(info.absoluteFilePath());
                }
                if (stageOut != nullptr) *stageOut = QStringLiteral("transactions");
                return false;
            }
        }
        const QDir installsDir(txRoot + QStringLiteral("/installs"));
        if (installsDir.exists()) {
            const QFileInfoList installDirs = installsDir.entryInfoList(
                {QStringLiteral("install-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo &info : installDirs) {
                QJsonObject manifest;
                const bool hasManifest = readJsonObject(
                    info.absoluteFilePath() + QStringLiteral("/manifest.json"), &manifest);
                const AgentLoaderInstall::Record record =
                    hasManifest ? AgentLoaderInstall::Record::fromJson(manifest)
                                : AgentLoaderInstall::Record{};
                const bool belongs = (hasManifest && record.sessionId == sessionId) ||
                                     linked.installIds.contains(info.fileName());
                if (!belongs) continue;
                if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
                    if (problem != nullptr) {
                        *problem = QCoreApplication::translate("AgentSessionStore",
                                                               "加载器安装记录删除失败：%1")
                                       .arg(info.absoluteFilePath());
                    }
                    if (stageOut != nullptr) *stageOut = QStringLiteral("transactions");
                    return false;
                }
            }
        }
    }

    // ③ 删除本会话关联的工作区记录、工作区日志与当前游戏目录下对应的物理副本。
    const QDir wsDir(wsRoot);
    if (wsDir.exists()) {
        const QFileInfoList wsFiles = wsDir.entryInfoList({QStringLiteral("*.json")}, QDir::Files);
        for (const QFileInfo &info : wsFiles) {
            const QString wsId = info.fileName().chopped(5);
            if (!AgentWorkspaceStore::validId(wsId)) continue;
            QJsonObject obj;
            const bool hasJson = readJsonObject(info.absoluteFilePath(), &obj);
            const AgentWorkspaceRecord record =
                hasJson ? AgentWorkspaceRecord::fromJson(obj) : AgentWorkspaceRecord{};
            const bool belongs = (hasJson && record.id == wsId && record.sessionId == sessionId) ||
                                 linked.wsIds.contains(wsId);
            if (!belongs) continue;
            linked.wsIds.remove(wsId);
            if (!removeWorkspaceArtifacts(wsRoot, wsId, record.rootPath, problem)) {
                if (stageOut != nullptr) *stageOut = QStringLiteral("workspaces");
                return false;
            }
        }
    }
    for (const QString &wsId : std::as_const(linked.wsIds)) {
        if (!removeWorkspaceArtifacts(wsRoot, wsId, QString(), problem)) {
            if (stageOut != nullptr) *stageOut = QStringLiteral("workspaces");
            return false;
        }
    }

    // ④ 按会话落盘的日志（`m_root/logs/<id>.log` 及其 `.1`；若全局日志路径不同也一并清掉）。
    QStringList logPaths;
    if (safeChildName(sessionId)) {
        const QString localLog = logsDir() + QLatin1Char('/') + sessionId + QStringLiteral(".log");
        logPaths << localLog << (localLog + QStringLiteral(".1"));
    }
    const QString globalLog = AgentSessionLog::pathFor(sessionId);
    if (!globalLog.isEmpty()) {
        if (!logPaths.contains(globalLog)) logPaths << globalLog;
        const QString rotated = globalLog + QStringLiteral(".1");
        if (!logPaths.contains(rotated)) logPaths << rotated;
    }
    for (const QString &path : std::as_const(logPaths)) {
        if (QFileInfo::exists(path) && !QFile::remove(path)) {
            if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "会话日志删除失败：%1").arg(path);
            if (stageOut != nullptr) *stageOut = QStringLiteral("log");
            return false;
        }
    }
    // 处置状态（`sessions/<id>.state.json`）跟着会话一起删（#221 第 9 项）：
    // 留着它就把这次会话的证据指纹与事务 id 留在了盘上。读坏时隔离出来的
    // `.state.json.corrupt` 一并删掉。
    QString stateProblem;
    if (!AgentRepairState::Store(m_root).remove(sessionId, &stateProblem)) {
        if (problem != nullptr) *problem = stateProblem;
        if (stageOut != nullptr) *stageOut = QStringLiteral("state");
        return false;
    }
    if (QFileInfo::exists(metaPath(sessionId)) && !QFile::remove(metaPath(sessionId))) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "元数据删除失败：%1").arg(metaPath(sessionId));
        if (stageOut != nullptr) *stageOut = QStringLiteral("metadata");
        return false;
    }
    // 所有会话都删空时顺手清掉旧版共享的 `cache/nested`。
    if (sessDir.entryList({QStringLiteral("*.meta.json")}, QDir::Files).isEmpty()) {
        const QString legacyNested = m_root + QStringLiteral("/cache/nested");
        if (QFileInfo::exists(legacyNested)) removeTreeWithoutFollowingLinks(legacyNested);
    }
    return true;
}

bool AgentSessionStore::pruneOrphanedSessionData(QStringList *problems) {
    bool ok = true;
    const auto report = [&](const QString &message) {
        ok = false;
        if (problems != nullptr) problems->append(message);
    };

    const QDir sessDir(sessionsDir());
    QSet<QString> existingSessions;
    if (sessDir.exists()) {
        const QFileInfoList metas = sessDir.entryInfoList({QStringLiteral("*.meta.json")}, QDir::Files);
        for (const QFileInfo &file : metas) {
            const QString id = file.fileName().chopped(QStringLiteral(".meta.json").size());
            if (!id.isEmpty()) existingSessions.insert(id);
        }
    }

    // 从现存会话的状态文件收集仍被引用的 ID（保护未补 sessionId 的旧会话关联数据）。
    LinkedSessionIds referenced;
    for (const QString &id : std::as_const(existingSessions)) {
        collectLinkedIdsFromState(sessionsDir() + QLatin1Char('/') + id + QStringLiteral(".state.json"),
                                  &referenced);
    }

    // 旧版无归属的共享 nested 缓存目录直接移除。
    const QString legacyNested = m_root + QStringLiteral("/cache/nested");
    if (QFileInfo::exists(legacyNested) && !removeTreeWithoutFollowingLinks(legacyNested)) {
        report(QCoreApplication::translate("AgentSessionStore", "旧缓存目录删除失败：%1")
                   .arg(legacyNested));
    }

    // 按会话 id 命名的子目录：artifacts / attachments / cache / sessions/.recovery。
    const QStringList perSessionRoots{
        m_root + QStringLiteral("/artifacts"),
        m_root + QStringLiteral("/attachments"),
        m_root + QStringLiteral("/cache"),
        sessionsDir() + QStringLiteral("/.recovery")};
    for (const QString &root : perSessionRoots) {
        const QDir dir(root);
        if (!dir.exists()) continue;
        const QFileInfoList entries =
            dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
        for (const QFileInfo &info : entries) {
            if (!safeChildName(info.fileName()) || existingSessions.contains(info.fileName())) continue;
            if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
                report(QCoreApplication::translate("AgentSessionStore", "孤立会话目录删除失败：%1")
                           .arg(info.absoluteFilePath()));
            }
        }
    }

    // 孤立的处置状态文件。
    if (sessDir.exists()) {
        const QFileInfoList states = sessDir.entryInfoList(
            {QStringLiteral("*.state.json"), QStringLiteral("*.state.json.corrupt")}, QDir::Files);
        for (const QFileInfo &info : states) {
            const QString name = info.fileName();
            const QString suffix = name.endsWith(QLatin1String(".state.json.corrupt"))
                                       ? QStringLiteral(".state.json.corrupt")
                                       : QStringLiteral(".state.json");
            const QString id = name.chopped(suffix.size());
            if (!safeChildName(id) || existingSessions.contains(id)) continue;
            if (!QFile::remove(info.absoluteFilePath())) {
                report(QCoreApplication::translate("AgentSessionStore", "孤立处置状态删除失败：%1")
                           .arg(info.absoluteFilePath()));
            }
        }
    }

    // 孤立的会话日志与轮转旧档。
    const QDir logDir(logsDir());
    if (logDir.exists()) {
        const QFileInfoList logs =
            logDir.entryInfoList({QStringLiteral("*.log"), QStringLiteral("*.log.1")}, QDir::Files);
        for (const QFileInfo &info : logs) {
            const QString name = info.fileName();
            const QString suffix =
                name.endsWith(QLatin1String(".log.1")) ? QStringLiteral(".log.1") : QStringLiteral(".log");
            const QString id = name.chopped(suffix.size());
            if (!safeChildName(id) || existingSessions.contains(id)) continue;
            if (!QFile::remove(info.absoluteFilePath())) {
                report(QCoreApplication::translate("AgentSessionStore", "孤立会话日志删除失败：%1")
                           .arg(info.absoluteFilePath()));
            }
        }
    }

    // 孤立的事务与暂存目录。
    const QString txRoot = transactionsDir();
    const QString wsRoot = workspacesDir();
    const QString stRoot = stagingDir();
    QSet<QString> orphanedWsIds;
    QSet<QString> liveTxWorkspaces;
    QList<AgentRepairTransactionRecord> txRecords;
    AgentRepairTransactionStore(txRoot).list(&txRecords, nullptr);
    for (const AgentRepairTransactionRecord &record : txRecords) {
        const bool keepActive = record.active();
        const bool keepReferenced = referenced.txIds.contains(record.id);
        const bool ownerGone = !record.sessionId.isEmpty() && !existingSessions.contains(record.sessionId);
        const bool legacyUnowned = record.sessionId.isEmpty() && existingSessions.isEmpty();
        if (!keepActive && !keepReferenced && (ownerGone || legacyUnowned)) {
            if (AgentWorkspaceStore::validId(record.workspaceId)) {
                orphanedWsIds.insert(record.workspaceId);
            }
            QString removeProblem;
            if (!removeTransactionArtifacts(txRoot, stRoot, record.id, &removeProblem)) {
                report(removeProblem);
            }
            continue;
        }
        if (AgentWorkspaceStore::validId(record.workspaceId)) {
            liveTxWorkspaces.insert(record.workspaceId);
        }
    }

    const QDir txDir(txRoot);
    if (txDir.exists()) {
        const QFileInfoList loaderDirs =
            txDir.entryInfoList({QStringLiteral("loader-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &info : loaderDirs) {
            QJsonObject manifest;
            if (!readJsonObject(info.absoluteFilePath() + QStringLiteral("/manifest.json"), &manifest)) {
                continue;
            }
            const AgentLoaderTransaction::Record record = AgentLoaderTransaction::Record::fromJson(manifest);
            const bool ownerGone = !record.sessionId.isEmpty() &&
                                   !existingSessions.contains(record.sessionId) &&
                                   !referenced.loaderIds.contains(info.fileName());
            const bool legacyUnowned = record.sessionId.isEmpty() && existingSessions.isEmpty() &&
                                       record.state != QLatin1String("prepared");
            if (!ownerGone && !legacyUnowned) continue;
            if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
                report(QCoreApplication::translate("AgentSessionStore", "孤立加载器事务删除失败：%1")
                           .arg(info.absoluteFilePath()));
            }
        }
        const QDir installsDir(txRoot + QStringLiteral("/installs"));
        if (installsDir.exists()) {
            const QFileInfoList installDirs = installsDir.entryInfoList(
                {QStringLiteral("install-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo &info : installDirs) {
                QJsonObject manifest;
                if (!readJsonObject(info.absoluteFilePath() + QStringLiteral("/manifest.json"), &manifest)) {
                    continue;
                }
                const AgentLoaderInstall::Record record = AgentLoaderInstall::Record::fromJson(manifest);
                const bool ownerGone = !record.sessionId.isEmpty() &&
                                       !existingSessions.contains(record.sessionId) &&
                                       !referenced.installIds.contains(info.fileName());
                const bool legacyUnowned = record.sessionId.isEmpty() && existingSessions.isEmpty() &&
                                           record.state != QLatin1String("installing");
                if (!ownerGone && !legacyUnowned) continue;
                if (!removeTreeWithoutFollowingLinks(info.absoluteFilePath())) {
                    report(QCoreApplication::translate("AgentSessionStore", "孤立加载器安装记录删除失败：%1")
                               .arg(info.absoluteFilePath()));
                }
            }
        }
    }

    // 孤立的工作区记录与物理副本。
    const QDir wsDir(wsRoot);
    if (wsDir.exists()) {
        const QFileInfoList wsFiles = wsDir.entryInfoList({QStringLiteral("*.json")}, QDir::Files);
        for (const QFileInfo &info : wsFiles) {
            const QString wsId = info.fileName().chopped(5);
            if (!AgentWorkspaceStore::validId(wsId)) continue;
            if (liveTxWorkspaces.contains(wsId) || referenced.wsIds.contains(wsId)) continue;
            QJsonObject obj;
            if (!readJsonObject(info.absoluteFilePath(), &obj)) continue;
            const AgentWorkspaceRecord record = AgentWorkspaceRecord::fromJson(obj);
            if (record.id != wsId) continue;
            const bool ownerGone = !record.sessionId.isEmpty() && !existingSessions.contains(record.sessionId);
            const bool legacyUnowned = record.sessionId.isEmpty() && existingSessions.isEmpty() &&
                                       endedWorkspaceStatus(record.status);
            if (!orphanedWsIds.contains(wsId) && !ownerGone && !legacyUnowned) continue;
            QString removeProblem;
            if (!removeWorkspaceArtifacts(wsRoot, wsId, record.rootPath, &removeProblem)) {
                report(removeProblem);
            }
        }
    }
    return ok;
}

bool AgentSessionStore::finalizePendingDeletions(QStringList *problems) {
    QDir dir(sessionsDir());
    if (!dir.exists()) {
        return true;
    }
    bool ok = true;
    const QFileInfoList files =
        dir.entryInfoList({QStringLiteral("*.meta.json")}, QDir::Files, QDir::Name);
    for (const QFileInfo &file : files) {
        AgentSessionMeta meta;
        if (!readMeta(file.absoluteFilePath(), &meta, nullptr)) {
            continue;
        }
        if (meta.deletionState != QLatin1String("pending") &&
            meta.deletionState != QLatin1String("deleting")) {
            continue;
        }
        QString error;
        QString stage;
        if (!completeDeletion(meta.id, &error, &stage)) {
            ok = false;
            if (problems != nullptr) {
                problems->append(QCoreApplication::translate("AgentSessionStore", "%1（%2）：%3").arg(meta.id, stage, error));
            }
        }
    }
    return ok;
}

void AgentSessionStore::snapshotAfterSave(const QString &id, QString *problem) const {
    const QString directory = recoveryDir(id) + QLatin1Char('/') + recoveryStamp();
    if (!QDir().mkpath(directory)) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "无法创建恢复快照目录。");
        return;
    }
    const QString metaSource = metaPath(id);
    if (!QFile::copy(metaSource, directory + QStringLiteral("/meta.json"))) {
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "恢复快照复制元数据失败。");
        return;
    }
    QString bodySource = plainBodyPath(id);
    if (!QFileInfo::exists(bodySource)) {
        bodySource = encryptedBodyPath(id);
    }
    if (!QFile::copy(bodySource, directory + QLatin1Char('/') + QFileInfo(bodySource).fileName())) {
        QFile::remove(directory + QStringLiteral("/meta.json"));
        QDir().rmdir(directory);
        if (problem != nullptr) *problem = QCoreApplication::translate("AgentSessionStore", "恢复快照复制正文失败。");
        return;
    }

    QDir root(recoveryDir(id));
    const QFileInfoList snapshots =
        root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (int i = 0; i < snapshots.size() - snapshotCount(); ++i) {
        QDir(snapshots.at(i).absoluteFilePath()).removeRecursively();
    }
}

void AgentSessionStore::quarantine(const QString &path, QString *problem) const {
    const QString target = path + QStringLiteral(".corrupt-") + nowStamp();
    if (!QFile::rename(path, target) && problem != nullptr) {
        *problem = QCoreApplication::translate("AgentSessionStore", "损坏文件隔离失败：%1").arg(path);
    }
}
