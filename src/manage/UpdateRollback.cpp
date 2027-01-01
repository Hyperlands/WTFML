/**
 * @file UpdateRollback.cpp
 * @brief 实现更新前的那个轻量回滚点（形状与取舍见 .hpp）。
 */

#include "manage/UpdateRollback.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <limits>
#include <utility>

#include "manage/FolderManager.hpp"
#include "manage/InstanceMetaFile.hpp"
#include "manage/RestoreJournal.hpp"
#include "util/AppPaths.hpp"
#include "util/FileRename.hpp"
#include "util/WriteDirectoryGuard.hpp"

namespace UpdateRollback {

namespace {

constexpr int kVersion = 1;

const QString kVersionField = QStringLiteral("version");
const QString kInstanceField = QStringLiteral("instance");
const QString kCreatedField = QStringLiteral("createdAt");
const QString kEntriesField = QStringLiteral("entries");
const QString kPathField = QStringLiteral("path");
const QString kExistedField = QStringLiteral("existed");
const QString kSizeField = QStringLiteral("size");
const QString kSha1Field = QStringLiteral("sha1");

/// Windows 上刚删掉的目录可能还处在待删除状态（杀毒 / 索引还捏着里面某个句柄），
/// 紧接着同名改回原处会偶发失败。短重试几次，总共不超过一秒；失败时调用方仍按
/// 原逻辑报错并保留两份目录。
bool renameWithRetry(const QString &from, const QString &to) {
    constexpr int kAttempts = 20;
    constexpr unsigned long kDelayMs = 50;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (QDir().rename(from, to)) return true;
        if (attempt + 1 < kAttempts) QThread::msleep(kDelayMs);
    }
    return false;
}

/// 一份文件的 sha1（小写十六进制）。读不动时回空串 —— **调用方必须把空串当失败**。
///
/// NOTE: 和 `BackupFiles.cpp` 里那个同名的小函数是同一段代码（那一边也是"本地一份"）。
/// 两份**同一个算法**（整文件流式）是这里唯一的硬要求：份数不是问题，算法分叉才是。
QString sha1OfFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    QCryptographicHash hash(QCryptographicHash::Sha1);
    if (!hash.addData(&file) || file.error() != QFile::NoError) {
        return QString();
    }
    return QString::fromLatin1(hash.result().toHex());
}

/// 实例 id 能不能当目录名用（Windows 不认 `\/:*?"<>|` 和控制字符）。和
/// `BackupFiles.cpp` 里那个 `safeLabel()` 同一套字。
QString safeSegment(const QString &raw) {
    QString out;
    out.reserve(raw.size());
    for (const QChar ch : raw) {
        const bool bad = ch == QLatin1Char('/') || ch == QLatin1Char('\\') || ch == QLatin1Char(':')
                         || ch == QLatin1Char('*') || ch == QLatin1Char('?') || ch == QLatin1Char('"')
                         || ch == QLatin1Char('<') || ch == QLatin1Char('>') || ch == QLatin1Char('|')
                         || ch < QChar(0x20);
        out.append(bad ? QLatin1Char('-') : ch);
    }
    out = out.trimmed();
    while (!out.isEmpty() && (out.endsWith(QLatin1Char('.')) || out.endsWith(QLatin1Char(' ')))) {
        out.chop(1);
    }
    if (out.isEmpty()) {
        out = QStringLiteral("instance");
    }
    if (out.size() > 60) {
        out = out.left(60);
    }
    // 末尾再挂一段**原来的 id 的哈希**：清洗是**多对一**的（`a/b` 和 `a\b` 都变成 `a-b`），
    // 而两个实例共用一份回滚点的后果是"还原的时候把 A 的旧文件写进 B 里"。哈希那一段让
    // 清洗之后仍然**一一对应**，代价是目录名里多八个字符。
    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(raw.toUtf8());
    return out + QLatin1Char('-') + QString::fromLatin1(hash.result().toHex().left(8));
}

QString filesDirOf(const QString &snapshotDirPath) {
    return snapshotDirPath + QStringLiteral("/files");
}

// 分组、改名和复制已共用 wtfml.meta 的稳定标识。目录名只用于兼容早期清单。
QString ownerOf(const QString &instanceId) {
    const auto path = AppPaths::versionMetaPath(instanceId);
    if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), path)) return {};
    return InstanceMetaFile::read(path).value(QStringLiteral("instanceId")).toString();
}

QString pointDir(const QString &id, const QString &owner) {
    if (owner.isEmpty()) return rootDir() + QLatin1Char('/') + safeSegment(id);
    // 不把用户可编辑的元数据直接用作路径。改名时整个历史链保持原位。
    const auto key = QCryptographicHash::hash(owner.toUtf8(), QCryptographicHash::Sha256).toHex();
    return rootDir() + QStringLiteral("/by-id/") + QString::fromLatin1(key);
}

bool belongsTo(const Snapshot &point, const QString &id) {
    if (point.ownerId != ownerOf(id)) return false;
    if (!point.ownerId.isEmpty()) {
        // 手工复制可能带走元数据。旧名仍持有同一标识时不能视作改名。
        return point.instanceId == id || ownerOf(point.instanceId) != point.ownerId;
    }
    if (point.instanceId != id) return false;
    const auto born = QFileInfo(AppPaths::versionDir(id)).birthTime();
    return !born.isValid() || (point.createdAt.isValid() && born <= point.createdAt);
}

/// 这个相对路径能不能用（**不是**问"它在不在"，是问"它会不会跑到实例目录外面去"）。
/// 空、绝对路径、`..`、反斜杠、盘符一律不行 —— 这些路径是我们自己走目录走出来的，
/// 真出现一个，那是上面那一层算错了。
bool isSafeRelativePath(const QString &path) {
    if (path.isEmpty() || path.startsWith(QLatin1Char('/')) || path.endsWith(QLatin1Char('/'))) {
        return false;
    }
    if (path.contains(QLatin1Char('\\')) || path.contains(QLatin1Char(':'))) {
        return false;
    }
    const QStringList parts = path.split(QLatin1Char('/'));
    for (const QString &part : parts) {
        if (part.isEmpty() || part == QStringLiteral("..") || part == QStringLiteral(".")) {
            return false;
        }
    }
    return true;
}

bool matchesAddedFile(const Entry &entry, const QString &path) {
    const auto &expected = entry.sha1.isEmpty() ? entry.afterSha1 : entry.sha1;
    return !expected.isEmpty() && (entry.afterSha1.isEmpty() || entry.afterSha1 == expected)
        && QFileInfo(path).isFile() && sha1OfFile(path) == expected;
}

bool matchesBackup(const Snapshot &snapshot, const Entry &entry) {
    const auto source = QDir(filesDirOf(snapshot.dir)).filePath(entry.relativePath);
    return RestoreJournal::ordinaryPath(snapshot.dir, source) && QFileInfo(source).isFile() &&
           QFileInfo(source).size() == entry.size && !entry.sha1.isEmpty() && sha1OfFile(source) == entry.sha1;
}

bool saveManifest(const Snapshot &snapshot) {
    QSaveFile manifest(QDir(snapshot.dir).filePath(manifestName()));
    const QByteArray bytes = manifestToJson(snapshot);
    return manifest.open(QIODevice::WriteOnly) && manifest.write(bytes) == bytes.size() && manifest.commit();
}

// 只有本批原件已移出、新版仍在暂存目录，才把缺失的目标认作发布中断。
// 发布时按清单顺序将原件改名为「序号.original」，新版沿用原文件名。
QString interruptedOriginal(const Snapshot &point, qsizetype index, const QString &instanceDir) {
    static const QRegularExpression stagePattern(QStringLiteral("\\A\\.wtfml-mod-update-[A-Za-z0-9]{6}\\z"));
    if (!stagePattern.match(point.stagingName).hasMatch()) return {};
    const auto &entry = point.entries.at(index);
    const QString target = QDir(instanceDir).filePath(entry.relativePath);
    const QDir stage(QDir(instanceDir).filePath(point.stagingName));
    const auto original = stage.filePath(QString::number(index) + QStringLiteral(".original"));
    const auto update = stage.filePath(QFileInfo(target).fileName());
    if (entry.afterSha1.isEmpty() || QFileInfo::exists(target + QStringLiteral(".disabled")) ||
        !RestoreJournal::ordinaryPath(instanceDir, original) || !RestoreJournal::ordinaryPath(instanceDir, update) ||
        !QFileInfo(original).isFile() || !QFileInfo(update).isFile() ||
        sha1OfFile(original) != entry.sha1 || sha1OfFile(update) != entry.afterSha1) return {};
    return original;
}

}  // namespace

QString rootDir() { return AppPaths::updateRollbackDir(); }

QString snapshotDir(const QString &instanceId) {
    return pointDir(instanceId, ownerOf(instanceId));
}

QString manifestName() { return QStringLiteral("wtfml-rollback.json"); }

QString formatTag() { return QStringLiteral("wtfml-update-rollback"); }

QByteArray manifestToJson(const Snapshot &snapshot) {
    QJsonObject root;
    root.insert(QStringLiteral("format"), formatTag());
    root.insert(kVersionField, kVersion);
    root.insert(kInstanceField, snapshot.instanceId);
    if (!snapshot.ownerId.isEmpty()) root.insert(QStringLiteral("ownerId"), snapshot.ownerId);
    root.insert(kCreatedField, snapshot.createdAt.toString(Qt::ISODateWithMs));
    if (snapshot.taskId) root.insert(QStringLiteral("task"), QString::number(snapshot.taskId));
    if (!snapshot.previousKey.isEmpty()) root.insert(QStringLiteral("previous"), snapshot.previousKey);
    if (!snapshot.stagingName.isEmpty()) root.insert(QStringLiteral("staging"), snapshot.stagingName);
    QJsonArray entries;
    for (const Entry &entry : snapshot.entries) {
        QJsonObject one;
        one.insert(kPathField, entry.relativePath);
        one.insert(kExistedField, entry.existed);
        if (!entry.afterSha1.isEmpty()) one.insert(QStringLiteral("afterSha1"), entry.afterSha1);
        if (entry.existed || !entry.sha1.isEmpty()) {
            one.insert(kSizeField, double(entry.size));
            one.insert(kSha1Field, entry.sha1);
        }
        entries.append(one);
    }
    root.insert(kEntriesField, entries);
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

Snapshot manifestFromJson(const QByteArray &bytes, bool *ok) {
    if (ok != nullptr) {
        *ok = false;
    }
    Snapshot snapshot;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return snapshot;
    }
    const QJsonObject root = document.object();
    if (root.value(QStringLiteral("format")).toString() != formatTag()
        || root.value(kVersionField).toInt(-1) != kVersion) {
        return snapshot;  // 不是我们写的那种（不认识就一句话都不信）
    }
    snapshot.instanceId = root.value(kInstanceField).toString();
    snapshot.ownerId = root.value(QStringLiteral("ownerId")).toString();
    if (root.contains(QStringLiteral("ownerId")) && snapshot.ownerId.isEmpty()) return {};
    snapshot.taskId = root.value(QStringLiteral("task")).toString().toULongLong();
    snapshot.stagingName = root.value(QStringLiteral("staging")).toString();
    const auto key = root.value(QStringLiteral("previous")).toString();
    if (!QUuid(key).isNull() && QUuid(key).toString(QUuid::WithoutBraces) == key) snapshot.previousKey = key;
    snapshot.createdAt = QDateTime::fromString(root.value(kCreatedField).toString(), Qt::ISODate);
    const QJsonArray entries = root.value(kEntriesField).toArray();
    qint64 total = 0;
    for (const QJsonValue &value : entries) {
        const QJsonObject one = value.toObject();
        Entry entry;
        entry.relativePath = one.value(kPathField).toString();
        // 缺少这一位不能推断为「原来不存在」，误判会让撤销把现有文件删除。
        if (!one.value(kExistedField).isBool()) return Snapshot{};
        entry.existed = one.value(kExistedField).toBool();
        entry.size = one.value(kSizeField).toInteger(0);
        if (entry.size < 0 || entry.size > std::numeric_limits<qint64>::max() - total) return {};
        total += entry.size;
        entry.sha1 = one.value(kSha1Field).toString();
        entry.afterSha1 = one.value(QStringLiteral("afterSha1")).toString();
        if (!isSafeRelativePath(entry.relativePath)) {
            return Snapshot{};  // 有一条不能用 = 整份不能用（见 .hpp 那段）
        }
        snapshot.entries.append(entry);
    }
    if (snapshot.instanceId.isEmpty() || snapshot.entries.isEmpty()) {
        return Snapshot{};
    }
    if (ok != nullptr) {
        *ok = true;
    }
    return snapshot;
}

Snapshot create(const QString &instanceDir, const QString &instanceId,
                const QStringList &relativePaths, QString *problemOut, bool keepPrevious,
                const QHash<QString, QString> &addedHashes,
                const QHash<QString, QString> &afterHashes, quint64 taskId, const QString &stagingName,
                const QString &expectedOwner) {
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    Snapshot snapshot;
    if (instanceId.isEmpty()) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("未指定要创建回滚点的实例。");
        }
        return snapshot;
    }
    if (!QFileInfo(instanceDir).isDir()) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("未找到实例目录：%1")
                              .arg(QDir::toNativeSeparators(instanceDir));
        }
        return snapshot;
    }
    QString lockProblem;
    if (!WriteDirectoryGuard::acquire(instanceDir, &lockProblem)) {
        if (problemOut != nullptr) *problemOut = lockProblem;
        return snapshot;
    }
    // 去重（同一条路径来两次 = 抄两遍、清单里两条），并挡掉不合法的。
    QStringList wanted;
    for (const QString &path : relativePaths) {
        if (!isSafeRelativePath(path) || !RestoreJournal::ordinaryPath(instanceDir, QDir(instanceDir).filePath(path))) {
            if (problemOut != nullptr) {
                *problemOut = QObject::tr("文件「%1」不在实例目录内，操作已取消。").arg(path);
            }
            return Snapshot{};
        }
        if (!wanted.contains(path)) {
            wanted.append(path);
        }
    }
    if (wanted.isEmpty()) {
        // 没有要碰的文件 = 这一趟没有回滚点这回事（调用方不该走到这儿，但别把空目录留下）。
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("本次无需改动文件。");
        }
        return snapshot;
    }

    const QString owner = ownerOf(instanceId);
    if (!expectedOwner.isEmpty() && (owner != expectedOwner ||
        QDir(instanceDir) != QDir(AppPaths::versionDir(instanceId)))) {
        if (problemOut) *problemOut = QObject::tr("此回滚点不可用（清单不完整或实例目录不存在）。");
        return {};
    }
    const QString dir = pointDir(instanceId, owner);
    // 旧的改名成 `<dir>.previous` 先留着，**不能先清掉上一趟那一份**：清完再抄新的，
    // 抄新的失败（盘满、文件被占着）时旧的回滚点已经没了；抄成了但调用方那一批被拒
    // （下载器正忙 / 另一套安装状态机占着 / 接口给的文件名不能用），调用方 discard() 一撤，
    // 旧的同样没了 —— 两次都是"一个字节都没动，用户却失去了『撤销上一次更新』"。
    // 摆新的失败 → 改名回来；这一批被拒（discard）→ 改名回来；只有这一批真开起来了，
    // 调用方才 commit() 把它归档。
    const QString previous = dir + QStringLiteral(".previous");
    if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), instanceDir) ||
        !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), dir) ||
        !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), previous)) {
        if (problemOut) *problemOut = QObject::tr("此回滚点不可用（清单不完整或实例目录不存在）。");
        return Snapshot{};
    }
    if (!owner.isEmpty() && QFileInfo::exists(QDir(dir).filePath(manifestName())) &&
        !read(instanceId).isValid()) {
        if (problemOut) *problemOut = QObject::tr("此回滚点不可用（清单不完整或实例目录不存在）。");
        return {};
    }
    // 两份都完整说明中断时可能已经替换过文件，不能用旧点覆盖最新点。
    if (keepPrevious && QFileInfo::exists(previous) &&
        QFileInfo::exists(dir + QLatin1Char('/') + manifestName()) && !commit(instanceId)) {
        if (problemOut) *problemOut = QObject::tr("无法恢复中断前的回滚点，未创建新快照。");
        return {};
    }
    // 新清单尚未写完，恢复旧点。
    if (keepPrevious && QFileInfo::exists(previous)) {
        QFile retained(previous + QLatin1Char('/') + manifestName());
        bool valid = false;
        Snapshot retainedSnapshot;
        if (RestoreJournal::ordinaryPath(previous, retained.fileName()) &&
            retained.open(QIODevice::ReadOnly) && retained.size() <= 16 * 1024 * 1024)
            retainedSnapshot = manifestFromJson(retained.readAll(), &valid);
        retained.close();
        if (!valid || !belongsTo(retainedSnapshot, instanceId)) {
            if (problemOut) *problemOut = QObject::tr("中断前的回滚清单损坏，已保留两份目录供检查。");
            return Snapshot{};
        }
        if ((QFileInfo::exists(dir) && !removeTreeWithoutFollowingLinks(dir))
            || !renameWithRetry(previous, dir)) {
            if (problemOut) *problemOut = QObject::tr("无法恢复中断前的回滚点，未创建新快照。");
            return Snapshot{};
        }
    }
    const auto restorePrevious = [&] {
        removeTreeWithoutFollowingLinks(dir);  // 这一趟抄的半份不要
        if (keepPrevious && QFileInfo::exists(previous) && !renameWithRetry(previous, dir)
            && problemOut != nullptr) {
            // 半份已清掉、旧回滚点却没能搬回来：两份都还在盘上，必须说清楚旧的在哪儿，
            // 否则用户只看到"没创建新快照"，下一次更新又会把 `.previous` 清掉。
            problemOut->append(QObject::tr(" 上一次的回滚点仍位于 %1，但未能恢复到原位置。")
                                   .arg(QDir::toNativeSeparators(previous)));
        }
    };
    if (keepPrevious) {
        if (QFileInfo::exists(previous) && !removeTreeWithoutFollowingLinks(previous)) {
            if (problemOut != nullptr) {
                *problemOut = QObject::tr("无法清除上一次遗留的旧回滚点（%1），可能正被其他程序占用。")
                                  .arg(QDir::toNativeSeparators(previous));
            }
            return Snapshot{};
        }
        if (QFileInfo::exists(dir) && !renameWithRetry(dir, previous)) {
            if (problemOut != nullptr) {
                *problemOut = QObject::tr("无法暂存上一次的回滚点（%1）。")
                                  .arg(QDir::toNativeSeparators(dir));
            }
            return Snapshot{};
        }
    }
    // **先清掉上一趟那一份**（见 .hpp 里"为什么只留最新那一份"那段）。清不动就当场
    // 停：留着上一趟的东西混进这一趟，还原的时候会把上一次的文件写回来。
    if (QFileInfo::exists(dir) && !removeTreeWithoutFollowingLinks(dir)) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("无法清除上一次的回滚点（%1），可能正被其他程序占用。")
                              .arg(QDir::toNativeSeparators(dir));
        }
        restorePrevious();
        return Snapshot{};
    }
    if (!QDir().mkpath(filesDirOf(dir))) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("无法创建回滚点目录（%1）。").arg(QDir::toNativeSeparators(dir));
        }
        restorePrevious();
        return Snapshot{};
    }

    snapshot.instanceId = instanceId;
    snapshot.ownerId = owner;
    snapshot.createdAt = QDateTime::currentDateTime();
    snapshot.taskId = taskId;
    snapshot.stagingName = stagingName;
    if (keepPrevious && QFileInfo::exists(previous))
        snapshot.previousKey = QUuid::createUuid().toString(QUuid::WithoutBraces);
    snapshot.dir = dir;

    for (const QString &relative : wanted) {
        const QString source = instanceDir + QLatin1Char('/') + relative;
        Entry entry;
        entry.relativePath = relative;
        entry.afterSha1 = afterHashes.value(relative).toLower();
        const QFileInfo info(source);
        if (addedHashes.contains(relative)) {
            if (info.exists() || info.isSymLink() || info.isJunction()) {
                if (problemOut) *problemOut = QObject::tr("文件「%1」已变化，请刷新后重试。").arg(relative);
                restorePrevious();
                return Snapshot{};
            }
            entry.sha1 = addedHashes.value(relative).toLower();
        }
        if (info.isFile()) {
            const QString target = filesDirOf(dir) + QLatin1Char('/') + relative;
            if (!QDir().mkpath(QFileInfo(target).absolutePath())) {
                if (problemOut != nullptr) {
                    *problemOut = QObject::tr("无法创建回滚点的子目录（%1）。")
                                      .arg(QDir::toNativeSeparators(QFileInfo(target).absolutePath()));
                }
                restorePrevious();
                return Snapshot{};
            }
            if (!QFile::copy(source, target)) {
                if (problemOut != nullptr) {
                    *problemOut = QObject::tr("无法复制「%1」。请检查文件占用和磁盘空间。")
                                      .arg(QDir::toNativeSeparators(source));
                }
                restorePrevious();
                return Snapshot{};
            }
            entry.existed = true;
            // ★ 大小和 sha1 都量**抄下来的那一份**（target），不是源文件（R16）。清单里记的
            // 是"回滚点里躺着的那份字节"，还原时对的就是它 —— 记成源文件的摘要，等于让
            // 一次抄坏的副本也能通过清单，到真要退回来的时候才发现不对。
            const QFileInfo copyInfo(target);
            entry.size = copyInfo.size();
            entry.sha1 = sha1OfFile(target);
            // 抄下来这一份自己读不动 = 这一份回滚点靠不住（"能退回来"这句话要能兑现）。
            if (entry.sha1.isEmpty() || entry.size != info.size()) {
                if (problemOut != nullptr) {
                    *problemOut = QObject::tr("回滚点中的「%1」无法读取或不完整，无法回滚。")
                                      .arg(QDir::toNativeSeparators(target));
                }
                restorePrevious();
                return Snapshot{};
            }
        } else {
            // 现在盘上没有它 —— 更新多半会**添**上它，退回来就是把它删掉（见 .hpp 那段）。
            entry.existed = false;
        }
        snapshot.entries.append(entry);
    }

    // 清单最后写（**它在了才算这一份真的成了**：读的时候没有清单就当没有这一份）。
    //
    // 用 QSaveFile（先写同目录临时文件、commit 时原子改名），**不能直接 QFile 写**：
    // 进程在写清单途中被杀掉时，直接写会留下一个截断的清单 —— `read()` 解析失败就
    // 当作"没有这一份"，而 `read()` 里那条"主清单不在就退到 `.previous`"的兜底又要求
    // **主清单整个不存在**，于是那一趟之前的回滚点明明还在、用户却看不到（"撤销上一次
    // 更新"凭空消失）。QSaveFile 中途被杀时盘上只有临时文件，主清单不存在，兜底照旧成立。
    if (!saveManifest(snapshot)) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("回滚点的清单写入不完整（%1）。")
                              .arg(QDir::toNativeSeparators(QDir(dir).filePath(manifestName())));
        }
        restorePrevious();
        return Snapshot{};
    }
    return snapshot;
}

static Snapshot readAt(const QString &instanceId, const QString &dir, bool *ok = nullptr,
                       QString *problemOut = nullptr, QByteArray *manifestBytes = nullptr) {
    if (ok != nullptr) {
        *ok = false;
    }
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    QFile manifest(dir + QLatin1Char('/') + manifestName());
    if (!manifest.exists()) {
        return Snapshot{};  // 没有那一份 —— **不是错误**，从来没更新过就是这样
    }
    if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), manifest.fileName()) ||
        manifest.size() > 16 * 1024 * 1024 || !manifest.open(QIODevice::ReadOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("无法读取回滚清单：%1").arg(manifest.errorString());
        }
        return Snapshot{};
    }
    const QByteArray bytes = manifest.readAll();
    manifest.close();
    bool parsed = false;
    Snapshot snapshot = manifestFromJson(bytes, &parsed);
    if (!parsed || !belongsTo(snapshot, instanceId)) {
        if (problemOut != nullptr) {
            *problemOut = QObject::tr("回滚点的清单无法解析（%1），不能用于还原。")
                              .arg(QDir::toNativeSeparators(manifest.fileName()));
        }
        return Snapshot{};
    }
    snapshot.instanceId = instanceId;
    snapshot.dir = dir;
    if (manifestBytes) *manifestBytes = bytes;
    if (ok != nullptr) {
        *ok = true;
    }
    return snapshot;
}

Snapshot read(const QString &instanceId, bool *ok, QString *problemOut) {
    QString dir = snapshotDir(instanceId);
    // 中断时仍能读到上一份完整的清单。
    if (!QFileInfo::exists(dir + QLatin1Char('/') + manifestName())
        && QFileInfo::exists(dir + QStringLiteral(".previous/") + manifestName()))
        dir += QStringLiteral(".previous");
    return readAt(instanceId, dir, ok, problemOut);
}

static QString archiveDir(const QString &id) {
    return snapshotDir(id) + QStringLiteral(".history");
}

// 清单只引用直接前驱。断档时绝不跨过缺失的一代，也不枚举或删除不属于这条链的目录。
static Snapshot predecessor(const Snapshot &point) {
    if (point.previousKey.isEmpty()) return {};
    return readAt(point.instanceId, QDir(archiveDir(point.instanceId)).filePath(point.previousKey));
}

static QList<Snapshot> chain(const QString &id, int limit) {
    const auto latest = read(id);
    if (!latest.isValid()) return {};
    QList<Snapshot> result{latest};
    const auto previous = snapshotDir(id) + QStringLiteral(".previous");
    if (latest.dir != previous && QFileInfo::exists(previous)) {
        const auto point = readAt(id, previous);
        if (!point.isValid()) return result;
        result.append(point);
    }
    QSet<QString> visited;
    while (result.size() < limit && !visited.contains(result.back().dir)) {
        visited.insert(result.back().dir);
        const auto point = predecessor(result.back());
        if (!point.isValid() || visited.contains(point.dir)) break;
        result.append(point);
    }
    return result;
}

QList<Snapshot> history(const QString &id) { return chain(id, kMaxPoints); }

bool discard(const QString &instanceId) {
    if (!WriteDirectoryGuard::acquire(AppPaths::minecraftDir())) return false;
    const QString dir = snapshotDir(instanceId);
    const QString previous = dir + QStringLiteral(".previous");
    if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), dir) ||
        !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), previous)) return false;
    if (QFileInfo::exists(previous)) {
        if (QFileInfo::exists(dir) && !removeTreeWithoutFollowingLinks(dir)) {
            return false;
        }
        return renameWithRetry(previous, dir);
    }
    if (!QFileInfo::exists(dir)) {
        return true;
    }
    return removeTreeWithoutFollowingLinks(dir);
}

// 旧版清理失败会留下两份完整清单。只接续旧版写出的结构，不把损坏的 previous 当成缺省。
static bool verifiedLegacyPoint(const Snapshot &point, const QByteArray &bytes) {
    const auto root = QJsonDocument::fromJson(bytes).object();
    // readAt 已确认 format、version、instance、entries，旧版另外只写 createdAt。
    if (!point.createdAt.isValid() || root.size() != 5) return false;
    const auto entries = root.value(kEntriesField).toArray();
    QSet<QString> seen;
    for (qsizetype i = 0; i < point.entries.size(); ++i) {
        const auto &entry = point.entries.at(i);
        const auto object = entries.at(i).toObject();
        if (seen.contains(entry.relativePath)) return false;
        seen.insert(entry.relativePath);
        // 除 path 和 existed 外，只有原件带 size 和 sha1。
        if (entry.existed) {
            if (object.size() != 4 || object.value(kSizeField).toInteger(-1) != entry.size ||
                !matchesBackup(point, entry)) return false;
        } else if (object.size() != 2) return false;
    }
    return true;
}

bool commit(const QString &instanceId) {
    if (!WriteDirectoryGuard::acquire(AppPaths::minecraftDir())) return false;
    const auto dir = snapshotDir(instanceId);
    QByteArray latestBytes;
    auto latest = readAt(instanceId, dir, nullptr, nullptr, &latestBytes);
    const auto previous = dir + QStringLiteral(".previous");
    if (!latest.isValid() || !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), previous)) return false;
    if (QFileInfo::exists(previous)) {
        QByteArray previousBytes;
        const auto retained = readAt(instanceId, previous, nullptr, nullptr, &previousBytes);
        if (!retained.isValid()) return false;
        if (latest.previousKey.isEmpty()) {
            if (!verifiedLegacyPoint(latest, latestBytes) || !verifiedLegacyPoint(retained, previousBytes))
                return false;
            // 先原子记录关联，再搬目录。两步之间中断时，重试沿用已写入的归档名。
            latest.previousKey = QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (!saveManifest(latest)) return false;
        }
        const QDir folder(archiveDir(instanceId));
        const auto path = folder.filePath(latest.previousKey);
        if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), path) ||
            !folder.mkpath(QStringLiteral(".")) || !renameWithRetry(previous, path))
            return false;
    }
    const auto points = chain(instanceId, kMaxPoints + 1);
    qint64 remaining = kMaxBytes - latest.totalBytes();
    qsizetype keep = 1;
    while (keep < points.size() && keep < kMaxPoints && points.at(keep).totalBytes() <= remaining)
        remaining -= points.at(keep++).totalBytes();
    // 从最早的一份开始淘汰，删除失败就停止，避免历史中间断层。
    for (qsizetype i = points.size(); i > keep; --i) {
        const auto &path = points.at(i - 1).dir;
        if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), path) ||
            !removeTreeWithoutFollowingLinks(path)) return false;
    }
    return true;
}

bool consume(const Snapshot &snapshot) {
    const auto id = snapshot.instanceId;
    if (!WriteDirectoryGuard::acquire(AppPaths::minecraftDir())) return false;
    const auto current = read(id);
    if (!current.isValid() || current.dir != snapshot.dir || manifestToJson(current) != manifestToJson(snapshot))
        return false;
    const auto previous = snapshotDir(id) + QStringLiteral(".previous");
    if (!RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), previous)) return false;
    if (snapshot.dir == previous && !discard(id)) return false;
    if (!QFileInfo::exists(previous)) {
        const auto older = predecessor(current);
        if (older.isValid() && !renameWithRetry(older.dir, previous)) return false;
    } else if (!readAt(id, previous).isValid()) return false;
    return discard(id);
}

RestoreResult restore(const Snapshot &snapshot, const QString &instanceDir) {
    RestoreResult result;
    QString lockProblem;
    if (!WriteDirectoryGuard::acquire(instanceDir, &lockProblem)) {
        result.failed = 1;
        result.problems.append(lockProblem);
        return result;
    }
    const QString expected = snapshotDir(snapshot.instanceId);
    if (!snapshot.isValid() || !QFileInfo(instanceDir).isDir() ||
        !belongsTo(snapshot, snapshot.instanceId) ||
        QDir(instanceDir) != QDir(AppPaths::versionDir(snapshot.instanceId)) ||
        (snapshot.dir != expected && snapshot.dir != expected + QStringLiteral(".previous")) ||
        !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), snapshot.dir) ||
        !RestoreJournal::ordinaryPath(AppPaths::minecraftDir(), instanceDir)) {
        result.failed = 1;
        result.problems.append(QObject::tr("此回滚点不可用（清单不完整或实例目录不存在）。"));
        return result;
    }
    // 改动任何文件前先核对整批备份和目标。允许重试上次已经成功恢复的条目。
    QHash<QString, qsizetype> interrupted;
    for (qsizetype index = 0; index < snapshot.entries.size(); ++index) {
        const Entry &entry = snapshot.entries.at(index);
        const auto target = QDir(instanceDir).filePath(entry.relativePath);
        const bool safe = isSafeRelativePath(entry.relativePath) && RestoreJournal::ordinaryPath(instanceDir, target);
        if (entry.existed) {
            if (!safe || !matchesBackup(snapshot, entry)) {
                ++result.failed;
                result.problems.append(QObject::tr("回滚点中的「%1」无法读取或不完整，无法回滚。").arg(entry.relativePath));
                continue;
            }
        }
        if (!entry.existed) {
            if (safe && (!QFileInfo::exists(target) || matchesAddedFile(entry, target))) continue;
        } else if (entry.afterSha1.isEmpty()) {
            continue; // 旧格式只有原件摘要，沿用预览时提示的覆盖行为。
        } else if (!QFileInfo::exists(target)) {
            if (!interruptedOriginal(snapshot, index, instanceDir).isEmpty()) {
                interrupted.insert(entry.relativePath, index);
                continue;
            }
        } else if (QFileInfo(target).isFile()) {
            const auto hash = sha1OfFile(target);
            if (hash == entry.afterSha1 || hash == entry.sha1) continue;
        }
        ++result.failed;
        result.problems.append(QObject::tr("文件「%1」已变化，请刷新后重试。").arg(entry.relativePath));
    }
    if (!result.ok()) return result;
    const auto note = [&result](const QString &text) {
        if (!result.problems.contains(text)) {
            result.problems.append(text);
        }
    };

    auto entries = snapshot.entries;
    std::stable_partition(entries.begin(), entries.end(), [](const Entry &e) { return e.existed; });
    for (const Entry &entry : std::as_const(entries)) {
        const QString target = instanceDir + QLatin1Char('/') + entry.relativePath;
        if (!isSafeRelativePath(entry.relativePath) || !RestoreJournal::ordinaryPath(instanceDir, target)) {
            ++result.failed;
            note(QObject::tr("文件「%1」不在实例目录内，操作已取消。").arg(entry.relativePath));
            continue;
        }
        if (!entry.existed) {
            if (!result.ok()) break; // 主文件还未还原完成时，不能抢先删除它需要的前置。
            // 更新**添**上去的那一份：退回去就是让它消失。
            if (QFileInfo::exists(target)) {
                if (!matchesAddedFile(entry, target)) {
                    ++result.failed;
                    note(QObject::tr("文件「%1」已变化，请刷新后重试。").arg(entry.relativePath));
                    continue;
                }
                if (QFile::remove(target)) {
                    ++result.removed;
                } else {
                    ++result.failed;
                    note(QObject::tr("无法删除「%1」。请检查文件是否被占用。").arg(entry.relativePath));
                }
            }
            continue;
        }
        const auto pending = interrupted.constFind(entry.relativePath);
        if (pending != interrupted.cend()) {
            // 复核暂存文件，若有外部程序抢先补回目标，独占改名会保留它。
            const auto original = interruptedOriginal(snapshot, pending.value(), instanceDir);
            if (original.isEmpty() || !FileRename::moveNoReplace(original, target) ||
                sha1OfFile(target) != entry.sha1) {
                ++result.failed;
                note(QObject::tr("无法替换「%1」。").arg(entry.relativePath));
                continue;
            }
            ++result.restored;
            result.restoredSha1.insert(entry.relativePath, entry.sha1);
            continue;
        }
        const QString source = filesDirOf(snapshot.dir) + QLatin1Char('/') + entry.relativePath;
        if (!QFileInfo(source).isFile() || !RestoreJournal::ordinaryPath(snapshot.dir, source)) {
            ++result.failed;
            note(QObject::tr("回滚点中缺少「%1」。").arg(entry.relativePath));
            continue;
        }
        if (!QDir().mkpath(QFileInfo(target).absolutePath())) {
            ++result.failed;
            note(QObject::tr("无法创建「%1」的目录。").arg(entry.relativePath));
            continue;
        }
        // QSaveFile 在目标旁写临时文件并原子替换。不能先删 target 再 rename：后一动作失败
        // 时，用户当前文件和回滚文件会同时丢失。
        QFile in(source);
        QSaveFile out(target);
        if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly)) {
            ++result.failed;
            note(QObject::tr("无法备份「%1」。").arg(entry.relativePath));
            continue;
        }
        bool copied = true;
        QCryptographicHash digest(QCryptographicHash::Sha1);
        QByteArray buffer(256 * 1024, Qt::Uninitialized);
        while (!in.atEnd()) {
            const qint64 got = in.read(buffer.data(), buffer.size());
            if (got <= 0 || out.write(buffer.constData(), got) != got) {
                copied = false;
                break;
            }
            digest.addData(QByteArrayView(buffer.constData(), got));
        }
        // 先核对写入临时文件的内容，损坏的回滚副本不能覆盖目前还可用的模组。
        if (!copied || in.error() != QFile::NoError || out.pos() != entry.size ||
            QString::fromLatin1(digest.result().toHex()) != entry.sha1 ||
            !RestoreJournal::ordinaryPath(instanceDir, target)) {
            ++result.failed;
            note(QObject::tr("无法替换「%1」。").arg(entry.relativePath));
            continue;
        }
        if (!entry.afterSha1.isEmpty()) {
            const auto live = sha1OfFile(target);
            if (live != entry.afterSha1 && live != entry.sha1) {
                ++result.failed;
                note(QObject::tr("文件「%1」已变化，请刷新后重试。").arg(entry.relativePath));
                continue;
            }
        }
        if (!out.commit()) {
            ++result.failed;
            note(QObject::tr("无法替换「%1」。").arg(entry.relativePath));
            continue;
        }
        // 放回去的**对不对**：照清单里记的那个 sha1 对一遍（文件在那儿 ≠ 文件是对的）。
        if (!entry.sha1.isEmpty() && sha1OfFile(target) != entry.sha1) {
            ++result.failed;
            note(QObject::tr("恢复后的「%1」与备份记录不一致。").arg(entry.relativePath));
            continue;
        }
        ++result.restored;
        result.restoredSha1.insert(entry.relativePath, entry.sha1);
    }
    return result;
}

}  // namespace UpdateRollback
