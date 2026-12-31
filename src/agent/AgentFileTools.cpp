/**
 * @file AgentFileTools.cpp
 * @brief 受控文件读写实现（见 .hpp 与 docs/features/AGENT.md §9.3）。
 */

#include "AgentFileTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentBackupIndex.hpp"
#include "AgentRedaction.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSaveFile>

namespace {
QString sha256(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

Agent::Error makeError(Agent::ErrorKind kind, const QString &message) {
    Agent::Error error;
    error.kind = kind;
    error.message = message;
    return error;
}

/// 根目录的几种写法：省略、`.`、`./`、`/`。都指实例根，不是路径段。
bool isRootPath(const QString &relativePath) {
    QString value = relativePath.trimmed();
    while (value.endsWith(QLatin1Char('/')) || value.endsWith(QLatin1Char('\\'))) value.chop(1);
    return value.isEmpty() || value == QStringLiteral(".");
}

/// 模型常把路径写成启动器视角的 `versions/<实例名>/…`，而这些工具的根**就是**实例目录本身：
/// 照原样拼会得到 `…/versions/<实例名>/versions/<实例名>/…`（12-02 那次 `fs.read` 就是这么
/// 撞的 not_found）。这里把这一层前缀剥掉；只认根目录自己的名字，别的 `versions/` 照旧。
QString stripInstancePrefix(const QString &root, const QString &relativePath) {
    // 根的几种写法都要找得到名字：`D:/game/versions/atm10`、`D:/game/versions/atm10/`、
    // `D:\game\versions\atm10\` 是同一个实例（#294-5）；尾斜杠不剥，`section(-1)` 会拿到空串。
    QString rootPath = QDir::fromNativeSeparators(root).trimmed();
    while (rootPath.endsWith(QLatin1Char('/'))) rootPath.chop(1);
    const QString rootName = rootPath.section(QLatin1Char('/'), -1);
    if (rootName.isEmpty()) return relativePath;
    QString value = QDir::fromNativeSeparators(relativePath).trimmed();
    while (value.startsWith(QStringLiteral("./"))) value.remove(0, 2);
    const QString prefix = QStringLiteral("versions/") + rootName;
    // 「versions」前缀必须包含完整实例名。Windows 上大小写不同但同一个目录
    // （`versions/ATM10/...` 对 root `atm10`）不剥就会拼出双层路径，报 not_found，
    // 所以那边忽略大小写；Linux 的实例名区分大小写，照原样比。
#ifdef Q_OS_WIN
    constexpr auto caseSensitivity = Qt::CaseInsensitive;
#else
    constexpr auto caseSensitivity = Qt::CaseSensitive;
#endif
    if (value.compare(prefix, caseSensitivity) != 0 &&
        !value.startsWith(prefix + QLatin1Char('/'), caseSensitivity)) {
        return relativePath;
    }
    const qsizetype cut = prefix.size();
    if (value.size() == cut) return QString();
    return value.mid(cut + 1);
}

QString lineDiff(const QString &oldText, const QString &newText) {
    if (oldText == newText) return {};
    QString diff = QStringLiteral("--- %1\n+++ %2\n")
                       .arg(QCoreApplication::translate("AgentFileTools", "当前内容"),
                            QCoreApplication::translate("AgentFileTools", "写入内容"));
    for (const QString &line : oldText.split(QLatin1Char('\n'))) diff += QStringLiteral("- ") + line + QLatin1Char('\n');
    for (const QString &line : newText.split(QLatin1Char('\n'))) diff += QStringLiteral("+ ") + line + QLatin1Char('\n');
    if (diff.size() > 20000) diff = diff.left(20000) + QCoreApplication::translate("AgentFileTools", "\n…（diff 已截断）");
    return diff;
}
}  // namespace


QString AgentFileTools::relativeToInstanceRoot(const QString &root, const QString &relativePath) {
    return stripInstancePrefix(root, relativePath);
}

bool AgentFileTools::resolveInstancePath(const QString &root, const QString &relativePath,
                                         bool expectDirectory, AgentWinPath::Info *info,
                                         QString *resolvedRelative, QString *problem,
                                         QString *errorCode) {
    // 四个工具共用这一份：以前 `fs.listNames` 与 `fs.list` 各走一条，同一个 `versions`
    // 一个回成功、一个回 not_found（#303）。
    const QString relative = stripInstancePrefix(root, relativePath);
    if (resolvedRelative != nullptr) *resolvedRelative = relative;
    if (isRootPath(relative)) {
        return AgentWinPath::resolveRoot(root, info, problem, errorCode);
    }
    return AgentWinPath::resolveExisting(root, relative, expectDirectory, info, problem,
                                         errorCode);
}

int AgentFileTools::maxReadBytes() { return 1024 * 1024; }
int AgentFileTools::maxInlineBytes() { return 256 * 1024; }
int AgentFileTools::maxListEntries() { return 2000; }

bool AgentFileTools::isConfigWhitelist(const QString &relativePath) {
    QString normalized;
    if (!AgentWinPath::normalizeRelative(relativePath, &normalized, nullptr)) return false;
    return normalized == QStringLiteral("options.txt") ||
           normalized.startsWith(QStringLiteral("config/")) ||
           normalized.startsWith(QStringLiteral("defaultconfigs/"));
}

AgentDirMetadata AgentFileTools::list(const QString &root, const QString &relativePath,
                                      QString *problem, QString *errorCode) const {
    AgentDirMetadata result;
    AgentWinPath::Info info;
    QString relative;
    if (!resolveInstancePath(root, relativePath, true, &info, &relative, problem, errorCode)) {
        return result;
    }
    result.exists = true;
    result.isDirectory = info.isDirectory;
    QDir dir(info.finalPath);
    const QFileInfoList entries = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot |
                                                    QDir::NoSymLinks,
                                                    QDir::Name);
    result.entryCount = entries.size();
    if (entries.size() > maxListEntries()) result.truncated = true;
    const int count = qMin(entries.size(), maxListEntries());
    for (int i = 0; i < count; ++i) {
        const QFileInfo &entry = entries.at(i);
        if (entry.isDir()) {
            ++result.directoryCount;
        } else {
            ++result.fileCount;
            result.totalSize += entry.size();
        }
    }
    result.summary = (result.truncated
                          ? QCoreApplication::translate("AgentFileTools", "目录：%1 个文件，%2 个子目录，合计 %3 字节（超过 2000 项，统计不完整）")
                          : QCoreApplication::translate("AgentFileTools", "目录：%1 个文件，%2 个子目录，合计 %3 字节"))
                         .arg(result.fileCount)
                         .arg(result.directoryCount)
                         .arg(result.totalSize);
    return result;
}

QList<AgentFileNameEntry> AgentFileTools::listNames(const QString &root,
                                                    const QString &relativePath, int limit,
                                                    bool *truncated, QString *problem,
                                                    QString *errorCode) const {
    QList<AgentFileNameEntry> result;
    if (truncated != nullptr) *truncated = false;
    AgentWinPath::Info info;
    QString relative;
    if (!resolveInstancePath(root, relativePath, true, &info, &relative, problem, errorCode)) {
        return result;
    }
    const int cap = qBound(1, limit, maxListEntries());
    QDir dir(info.finalPath);
    const QFileInfoList entries = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot,
                                                    QDir::Name);
    if (entries.size() > cap && truncated != nullptr) *truncated = true;
    for (int i = 0; i < qMin(entries.size(), cap); ++i) {
        const QFileInfo &entry = entries.at(i);
        AgentFileNameEntry item;
        item.name = entry.fileName();
        item.directory = entry.isDir();
        item.reparse = entry.isSymLink() || entry.isJunction();
        item.size = entry.isFile() ? entry.size() : 0;
        result.append(item);
    }
    return result;
}

AgentFileReadResult AgentFileTools::read(const QString &root, const QString &relativePath,
                                         int maxBytes, qint64 offset, int tailBytes) const {
    AgentFileReadResult result;
    AgentWinPath::Info info;
    QString problem;
    QString errorCode;
    if (!resolveInstancePath(root, relativePath, false, &info, nullptr, &problem, &errorCode)) {
        result.errorCode = errorCode;
        result.error = makeError(Agent::ErrorKind::ToolError, problem);
        return result;
    }
    if (info.isDirectory) {
        result.errorCode = QStringLiteral("invalid_arguments");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentFileTools", "目标是目录，不能按文件读取。"));
        return result;
    }
    if (offset > 0 && tailBytes > 0) {
        result.errorCode = QStringLiteral("invalid_arguments");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentFileTools", "offset 与 tailBytes 不能同时使用。"));
        return result;
    }
    QFile file(info.finalPath);
    if (!file.open(QIODevice::ReadOnly)) {
        result.errorCode = QStringLiteral("permission_denied");
        result.error = makeError(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentFileTools", "无法读取文件。"));
        return result;
    }
    const int limit = qBound(1, maxBytes <= 0 ? maxInlineBytes() : maxBytes, maxReadBytes());
    qint64 start = 0;
    if (tailBytes > 0) {
        start = qMax<qint64>(0, info.size - qint64(tailBytes));
    } else {
        start = qMax<qint64>(0, offset);
    }
    if (start < info.size && !file.seek(start)) {
        result.errorCode = QStringLiteral("permission_denied");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentFileTools", "无法定位文件读取位置。"));
        return result;
    }
    const qint64 remaining = qMax<qint64>(0, info.size - start);
    result.raw = start >= info.size ? QByteArray() : file.read(qMin<qint64>(limit, remaining));
    result.offset = start;
    result.bytesRead = result.raw.size();
    const qint64 next = start + result.raw.size();
    result.nextOffset = next < info.size ? next : -1;
    result.truncated = info.size > result.raw.size();
    result.size = info.size;
    result.sha256 = sha256(result.raw);
    result.identityToken = AgentWinPath::identityToken(info);
    if (AgentWinPath::looksBinary(result.raw)) {
        result.binary = true;
        result.errorCode = QStringLiteral("unsupported_operation");
        result.error = makeError(Agent::ErrorKind::EgressBlocked,
                                 QCoreApplication::translate("AgentFileTools", "检测到二进制内容，只能读取文件名、哈希等元数据。归档（zip / jar）请改用 fs.listArchive 列条目、fs.readArchiveEntry 读条目。"));
        return result;
    }
    const QString text = QString::fromUtf8(result.raw);
    result.redactedText = AgentRedaction::redact(text).text;
    result.ok = true;
    return result;
}

AgentWritePlan AgentFileTools::prepareWrite(const QString &root, const QString &relativePath,
                                            const QString &content,
                                            const QString &expectedSha256,
                                            const QString &identityToken) const {
    AgentWritePlan plan;
    const QString relative = stripInstancePrefix(root, relativePath);
    plan.relativePath = relative;
    plan.newContent = content;
    if (!isConfigWhitelist(relative)) {
        plan.errorCode = QStringLiteral("permission_denied");
        plan.error = makeError(Agent::ErrorKind::EgressBlocked,
                               QCoreApplication::translate("AgentFileTools", "只允许写入 config/**、defaultconfigs/** 和 options.txt。"));
        AgentApprovalPolicy::rememberPlayerReason(
            plan.error.message, QCoreApplication::translate("AgentFileTools", "只能修改配置文件，此文件不在允许范围内。"));
        return plan;
    }
    if (content.toUtf8().size() > 1024 * 1024) {
        plan.errorCode = QStringLiteral("invalid_arguments");
        plan.error = makeError(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentFileTools", "写入内容超过 1 MB。"));
        return plan;
    }
    QString normalized;
    QString problem;
    if (!AgentWinPath::normalizeRelative(relative, &normalized, &problem, &plan.errorCode)) {
        plan.error = makeError(Agent::ErrorKind::ToolError, problem);
        return plan;
    }
    AgentWinPath::Info parent;
    if (!AgentWinPath::resolveParent(root, normalized, &parent, &problem, &plan.errorCode)) {
        plan.error = makeError(Agent::ErrorKind::ToolError, problem);
        return plan;
    }
    plan.parentIdentityToken = AgentWinPath::identityToken(parent);
    AgentWinPath::Info current;
    if (!AgentWinPath::resolveExisting(root, normalized, false, &current, &problem,
                                       &plan.errorCode)) {
        if (!expectedSha256.isEmpty() || !identityToken.isEmpty()) {
            plan.errorCode = QStringLiteral("not_found");
            plan.error = makeError(Agent::ErrorKind::ToolError,
                                   QCoreApplication::translate("AgentFileTools", "目标不存在，但调用提供了 expectedSha256 或 fileIdentityToken。"));
            return plan;
        }
        plan.errorCode.clear();
        plan.creatingNew = true;
        plan.oldSize = 0;
        plan.diff = lineDiff(QString(), content);
        plan.ok = true;
        return plan;
    }
    if (current.isDirectory) {
        plan.errorCode = QStringLiteral("invalid_arguments");
        plan.error = makeError(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentFileTools", "目标是目录，不能写入。"));
        return plan;
    }
    if (expectedSha256.isEmpty() || identityToken.isEmpty()) {
        plan.errorCode = QStringLiteral("invalid_arguments");
        plan.error = makeError(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentFileTools", "覆盖已有文件必须提供 expectedSha256 和 fileIdentityToken。"));
        return plan;
    }
    if (identityToken != AgentWinPath::identityToken(current)) {
        plan.errorCode = QStringLiteral("integrity_failure");
        plan.error = makeError(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentFileTools", "文件身份已变化，请重新读取后再试。"));
        return plan;
    }
    QFile file(current.finalPath);
    if (!file.open(QIODevice::ReadOnly)) {
        plan.errorCode = QStringLiteral("permission_denied");
        plan.error = makeError(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentFileTools", "无法读取原文件。"));
        return plan;
    }
    const QByteArray oldBytes = file.readAll();
    if (sha256(oldBytes) != expectedSha256) {
        plan.errorCode = QStringLiteral("integrity_failure");
        plan.error = makeError(Agent::ErrorKind::ToolError,
                               QCoreApplication::translate("AgentFileTools", "文件内容已变化，请重新读取后再试。"));
        return plan;
    }
    plan.oldContent = QString::fromUtf8(oldBytes);
    plan.oldSize = oldBytes.size();
    plan.expectedSha256 = expectedSha256;
    plan.identityToken = identityToken;
    plan.diff = lineDiff(plan.oldContent, content);
    plan.ok = true;
    return plan;
}

AgentWriteResult AgentFileTools::commitWrite(const QString &root, const AgentWritePlan &plan,
                                             const QString &sourceSessionId,
                                             const QString &instanceId,
                                             const QString &sessionTitle, bool backup) const {
    AgentWriteResult result;
    if (!plan.ok) {
        result.error = plan.error;
        result.errorCode = plan.errorCode;
        return result;
    }
    QString normalized;
    QString problem;
    if (!AgentWinPath::normalizeRelative(plan.relativePath, &normalized, &problem,
                                         &result.errorCode)) {
        result.error = makeError(Agent::ErrorKind::ToolError, problem);
        return result;
    }
    AgentWinPath::Info parent;
    if (!AgentWinPath::resolveParent(root, normalized, &parent, &problem) ||
        AgentWinPath::identityToken(parent) != plan.parentIdentityToken) {
        result.errorCode = QStringLiteral("integrity_failure");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentFileTools", "父目录身份已变化，已拒绝提交。"));
        return result;
    }
    AgentWinPath::Info current;
    QString existingErrorCode;
    const bool exists = AgentWinPath::resolveExisting(root, normalized, false, &current, &problem,
                                                       &existingErrorCode);
    if (plan.creatingNew) {
        if (exists || existingErrorCode != QStringLiteral("not_found")) {
            result.errorCode = QStringLiteral("integrity_failure");
            result.error = makeError(Agent::ErrorKind::ToolError,
                                     QCoreApplication::translate("AgentFileTools", "待新建的文件在提交前已存在，已拒绝覆盖。"));
            return result;
        }
        // 新建的文件没有原文件可备，但要记进一份备份的 `added`：还原那份备份时把它删掉，
        // 才算回到这次写入之前。`addedHashes` 记的是马上要写进去的那份内容的 sha1 ——
        // 还原只删内容没变的，玩家后来又改过的留着。
        if (m_backupBeforeWrite && backup) {
            QString backupProblem;
            const QHash<QString, QString> addedHashes{
                {normalized, BackupFiles::sha1Of(plan.newContent.toUtf8())}};
            if (!AgentBackups::write(QString(AgentBackups::kTriggerWrite), instanceId,
                                     sourceSessionId, sessionTitle, QString(), {},
                                     &result.backupId, &result.backupDir, &backupProblem,
                                     {normalized}, {}, QString(), addedHashes)) {
                result.errorCode = QStringLiteral("unknown");
                result.error = makeError(Agent::ErrorKind::ToolError,
                                         AgentApprovalPolicy::rememberSystemTextReason(QCoreApplication::translate("AgentFileTools", "写入前备份失败：%1").arg(backupProblem)));
                return result;
            }
        }
    } else {
        if (!exists || current.isDirectory) {
            result.errorCode = QStringLiteral("not_found");
            result.error = makeError(Agent::ErrorKind::ToolError,
                                     QCoreApplication::translate("AgentFileTools", "目标在提交前消失或被替换。"));
            return result;
        }
        if (AgentWinPath::identityToken(current) != plan.identityToken) {
            result.errorCode = QStringLiteral("integrity_failure");
            result.error = makeError(Agent::ErrorKind::ToolError,
                                     QCoreApplication::translate("AgentFileTools", "目标在提交前被替换或修改，已拒绝写入。"));
            return result;
        }
        QFile oldFile(current.finalPath);
        if (!oldFile.open(QIODevice::ReadOnly)) {
            result.errorCode = QStringLiteral("permission_denied");
            result.error = makeError(Agent::ErrorKind::ToolError, QCoreApplication::translate("AgentFileTools", "无法读取目标。"));
            return result;
        }
        const QByteArray oldBytes = oldFile.readAll();
        if (sha256(oldBytes) != plan.expectedSha256) {
            result.errorCode = QStringLiteral("integrity_failure");
            result.error = makeError(Agent::ErrorKind::ToolError,
                                     QCoreApplication::translate("AgentFileTools", "目标内容在提交前已变化，已拒绝写入。"));
            return result;
        }
        result.bytesBefore = oldBytes.size();
        if (m_backupBeforeWrite && backup) {
            QString backupProblem;
            if (!AgentBackups::write(QString(AgentBackups::kTriggerWrite), instanceId,
                                     sourceSessionId, sessionTitle, QString(),
                                     {{normalized, oldBytes}}, &result.backupId,
                                     &result.backupDir, &backupProblem)) {
                result.errorCode = QStringLiteral("unknown");
                result.error = makeError(Agent::ErrorKind::ToolError,
                                         QCoreApplication::translate("AgentFileTools", "写入前备份失败：%1").arg(backupProblem));
                return result;
            }
        }
    }

    const QString finalPath = QDir::cleanPath(root + QLatin1Char('/') + normalized);
    QSaveFile file(finalPath);
    const QByteArray bytes = plan.newContent.toUtf8();
    if (!file.open(QIODevice::WriteOnly)) {
        result.errorCode = QStringLiteral("permission_denied");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 AgentApprovalPolicy::rememberSystemTextReason(QCoreApplication::translate("AgentFileTools", "无法创建临时文件：%1").arg(file.errorString())));
        return result;
    }
    if (file.write(bytes) != bytes.size()) {
        result.errorCode = QStringLiteral("unknown");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 AgentApprovalPolicy::rememberSystemTextReason(QCoreApplication::translate("AgentFileTools", "写入临时文件失败：%1").arg(file.errorString())));
        file.cancelWriting();
        return result;
    }
    if (!file.commit()) {
        result.errorCode = QStringLiteral("unknown");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 AgentApprovalPolicy::rememberSystemTextReason(
                                     QCoreApplication::translate("AgentFileTools", "无法提交写入：%1。原文件和备份均已保留。")
                                     .arg(file.errorString())));
        return result;
    }
    AgentWinPath::Info after;
    QString verifyProblem;
    if (!AgentWinPath::resolveExisting(root, normalized, false, &after, &verifyProblem)) {
        result.errorCode = QStringLiteral("unknown");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 AgentApprovalPolicy::rememberSystemTextReason(QCoreApplication::translate("AgentFileTools", "写入后无法回读：%1").arg(verifyProblem)));
        return result;
    }
    QFile verify(finalPath);
    if (!verify.open(QIODevice::ReadOnly) || verify.readAll() != bytes) {
        result.errorCode = QStringLiteral("integrity_failure");
        result.error = makeError(Agent::ErrorKind::ToolError,
                                 QCoreApplication::translate("AgentFileTools", "写入后内容校验失败，备份已保留。"));
        return result;
    }
    result.ok = true;
    result.sha256 = sha256(bytes);
    result.identityToken = AgentWinPath::identityToken(after);
    result.bytesAfter = bytes.size();
    result.unchanged = !plan.creatingNew && bytes == plan.oldContent.toUtf8();
    return result;
}
