/**
 * @file CompanionCopy.cpp
 * @brief 只搬用户勾选的内容，先在同盘临时目录完成校验，安装成功后再发布。
 */

#include "operations/CompanionCopy.hpp"
#include "manage/InstanceFiles.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QUuid>
#include <utility>

namespace CompanionCopy {
namespace {

bool link(const QFileInfo &info) {
    return info.isSymLink() || info.isJunction();
}

bool directory(const QFileInfo &info) {
    return info.isDir() && info.isReadable() && !link(info);
}

bool safeChild(const QString &root, const QString &relative) {
    if (relative.isEmpty() || QDir::isAbsolutePath(relative)) return false;
    for (const auto &part : relative.split(QLatin1Char('/'))) {
        if (part.isEmpty() || !InstanceFiles::validatePathSegment(part).isEmpty()) return false;
    }
    return directory(QFileInfo(root)) && !InstanceFiles::pathHasLinkComponent(root, relative);
}

bool isWorld(const QString &root, const QString &relative) {
    if (!relative.contains(QLatin1Char('/'))) {
        static const QSet<QString> reserved{
            QStringLiteral("config"), QStringLiteral("defaultconfigs"), QStringLiteral("mods"),
            QStringLiteral("libraries"), QStringLiteral("logs"), QStringLiteral("plugins"),
            QStringLiteral("backups"), QStringLiteral("versions"), QStringLiteral("runtime")};
        if (reserved.contains(relative.toLower())) return false;
    }
    const auto level = relative + QStringLiteral("/level.dat");
    return safeChild(root, level) && QFileInfo(QDir(root).filePath(level)).isFile();
}

// 只接受常见文本配置。排除包含凭据或敏感设置的整份文件，保留其原始格式。
bool safeConfig(const QString &name, const QByteArray &data) {
    static const QRegularExpression extension(
        QStringLiteral(R"(\.(?:json5?|toml|properties|cfg|conf|ya?ml|ini|txt|snbt|xml)$)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression sensitive(
        QStringLiteral(R"(account|auth|token|credential|password|passwd|secret|private.?key|api.?key|webhook|session|cookie|rcon|whitelist|ops\.json|banned-|usercache|access.?key|bearer\s|https?://[^\s/]+@)"),
        QRegularExpression::CaseInsensitiveOption);
    return extension.match(name).hasMatch() && !data.contains('\0') &&
           !sensitive.match(name).hasMatch() && !sensitive.match(QString::fromUtf8(data)).hasMatch();
}

constexpr qint64 maxConfigBytes = 4 * 1024 * 1024;

struct Copier {
    const Preview &preview;
    Prepared &result;
    const std::atomic_bool &cancelled;

    bool failed(const QString &relative) {
        result.problem = QCoreApplication::translate("CompanionCopy", "「%1」不可读取、包含链接或在复制时发生变化。请关闭游戏或服务端后重试。").arg(relative);
        return false;
    }

    bool copy(const QString &relative, const QString &dest, bool config, const QByteArray &expected = {}) {
        if (cancelled.load()) return false;
        if (relative.count(QLatin1Char('/')) > 64 || !safeChild(preview.root, relative) || !safeChild(result.stage->path(), dest)) return failed(relative);
        const QString source = QDir(preview.root).filePath(relative);
        const QString target = result.stage->filePath(dest);
        const QFileInfo before(source);
        const auto modified = before.lastModified();
        const auto size = before.size();
        if (!before.isReadable() || link(before)) return failed(relative);
        if (before.isDir()) {
            if (!expected.isEmpty() || !QDir().mkpath(target)) return failed(relative);
            const auto files = QDir(source).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot |
                                                         QDir::Hidden | QDir::System, QDir::Name);
            for (const auto &file : files) {
                if (cancelled.load()) return false;
                if (link(file) || (!file.isDir() && !file.isFile())) return failed(relative);
                const auto name = file.fileName();
                static const QSet<QString> excluded{
                    QStringLiteral("session.lock"), QStringLiteral("level.dat_old"), QStringLiteral("ops.json"),
                    QStringLiteral("whitelist.json"), QStringLiteral("banned-ips.json"), QStringLiteral("banned-players.json"),
                    QStringLiteral("usercache.json"), QStringLiteral("server.properties"), QStringLiteral("eula.txt"),
                    QStringLiteral("launcher_accounts.json"), QStringLiteral("launcher_profiles.json")};
                if (excluded.contains(name.toLower())) continue;
                const auto child = QLatin1Char('/') + name;
                const bool filter = config || (file.isDir() &&
                    name.compare(QStringLiteral("serverconfig"), Qt::CaseInsensitive) == 0);
                if (!copy(relative + child, dest + child, filter)) return false;
            }
        } else {
            if (!before.isFile()) return failed(relative);
            QFile input(source);
            if (!input.open(QIODevice::ReadOnly)) return failed(relative);
            const auto text = config && size <= maxConfigBytes ? input.peek(maxConfigBytes) : QByteArray();
            if (config && (size > maxConfigBytes || text.size() != size || !safeConfig(relative, text))) {
                ++result.skippedConfigs;
                return true;
            }
            if (!QDir().mkpath(QFileInfo(target).absolutePath())) return failed(dest);
            QFile output(target);
            if (!output.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return failed(dest);
            QCryptographicHash hash(QCryptographicHash::Sha1);
            QByteArray buffer(256 * 1024, Qt::Uninitialized);
            qint64 count = 0;
            if (config) {
                if (output.write(text) != text.size()) return failed(relative);
                count = text.size();
            }
            while (!config && !input.atEnd()) {
                if (cancelled.load()) return false;
                const auto n = input.read(buffer.data(), buffer.size());
                if (n <= 0 || output.write(buffer.constData(), n) != n) return failed(relative);
                if (!expected.isEmpty()) hash.addData(QByteArrayView(buffer.constData(), n));
                count += n;
            }
            if (!output.flush() || count != size ||
                (!expected.isEmpty() && hash.result().toHex() != expected)) return failed(relative);
        }
        const QFileInfo after(source);
        if (link(after) || after.lastModified() != modified || (before.isFile() && size != after.size()))
            return failed(relative);
        return true;
    }
};
} // namespace

Preview inspect(const QString &source, const QString &loader, bool targetIsServer,
                const std::atomic_bool &cancelled, const InstanceIconLookup::Options &options) {
    Preview preview;
    preview.targetIsServer = targetIsServer;
    const QFileInfo root(source);
    if (!directory(root) || link(QFileInfo(root.absolutePath()))) {
        preview.problem = QCoreApplication::translate("CompanionCopy", "原实例目录不可用或指向链接。");
        return preview;
    }
    preview.root = root.canonicalFilePath();
    const QDir base(preview.root);
    const auto mods = base.filePath(QStringLiteral("mods"));
    if (link(QFileInfo(mods))) {
        preview.problem = QCoreApplication::translate("CompanionCopy", "模组目录指向链接，无法安全复制。");
        return preview;
    }
    if (loader != QStringLiteral("vanilla")) {
        if (QFileInfo::exists(mods) && !directory(QFileInfo(mods))) {
            preview.problem = QCoreApplication::translate("CompanionCopy", "模组目录不可读，请检查访问权限。");
            return preview;
        }
        preview.mods = CompanionMods::scan(mods, loader, targetIsServer, options);
        for (const auto &mod : std::as_const(preview.mods)) {
            if (cancelled.load()) return preview;
            if (mod.decision == CompanionMods::Decision::Exclude) continue;
            const auto relative = QStringLiteral("mods/") + mod.fileName;
            if (!InstanceFiles::validateFileName(mod.fileName).isEmpty() || !safeChild(preview.root, relative))
                continue;
            const auto digest = mod.sha1.trimmed().toLower().toLatin1();
            if (digest.size() == 40) preview.checksums.insert(mod.fileName, digest);
        }
    }
    for (const auto &dir : {QStringLiteral("config"), QStringLiteral("defaultconfigs")}) {
        if (directory(QFileInfo(base.filePath(dir)))) preview.hasConfig = true;
    }
    const auto prefix = targetIsServer ? QStringLiteral("saves/") : QString();
    const QDir saves(base.filePath(prefix));
    if (directory(QFileInfo(saves.path()))) {
        const auto names = saves.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
        for (const auto &name : names) {
            if (cancelled.load()) break;
            if (isWorld(preview.root, prefix + name)) preview.worlds.append(name);
        }
    }
    return preview;
}

Prepared prepare(const Preview &preview, const Selection &selection, const QString &gameRoot,
                 const std::atomic_bool &cancelled) {
    Prepared result;
    if (cancelled.load()) {
        result.problem = QCoreApplication::translate("CompanionCopy", "已取消创建副本。");
        return result;
    }
    if (!preview.problem.isEmpty() || !directory(QFileInfo(preview.root)) ||
        !InstanceFiles::pathIsSameOrInside(gameRoot, preview.root) ||
        InstanceFiles::pathHasLinkComponent(gameRoot, QDir(gameRoot).relativeFilePath(preview.root))) {
        result.problem = QCoreApplication::translate("CompanionCopy", "原实例目录已变化，请重新选择。");
        return result;
    }
    result.stage = std::make_shared<QTemporaryDir>(QDir(gameRoot).filePath(QStringLiteral(".wtfml-pair-XXXXXX")));
    if (!result.stage->isValid()) {
        result.problem = QCoreApplication::translate("CompanionCopy", "无法在游戏目录中创建临时目录。");
        return result;
    }
    Copier copier{preview, result, cancelled};
    for (const auto &mod : selection.mods) {
        const auto digest = preview.checksums.value(mod);
        if (digest.isEmpty() || !mod.endsWith(QStringLiteral(".jar"), Qt::CaseInsensitive) ||
            !InstanceFiles::validateFileName(mod).isEmpty()) {
            copier.failed(mod);
            return result;
        }
        const auto path = QStringLiteral("mods/") + mod;
        if (!copier.copy(path, path, false, digest)) break;
    }
    if (result.problem.isEmpty() && selection.config) {
        for (const auto &dir : {QStringLiteral("config"), QStringLiteral("defaultconfigs")}) {
            if (QFileInfo::exists(QDir(preview.root).filePath(dir)) && !copier.copy(dir, dir, true)) break;
        }
    }
    if (result.problem.isEmpty() && !selection.world.isEmpty()) {
        const auto saves = QStringLiteral("saves/") + selection.world;
        const auto source = preview.targetIsServer ? saves : selection.world;
        if (!preview.worlds.contains(selection.world) || !isWorld(preview.root, source))
            copier.failed(selection.world);
        else
            copier.copy(source, preview.targetIsServer ? QStringLiteral("world") : saves, false);
    }
    if (cancelled.load()) result.problem = QCoreApplication::translate("CompanionCopy", "已取消创建副本。");
    return result;
}

bool Reservation::ownsTarget() const {
    if (marker.isEmpty() || !directory(QFileInfo(target)) ||
        link(QFileInfo(QFileInfo(target).absolutePath()))) return false;
    const QFileInfo flag(QDir(target).filePath(marker));
    return flag.isFile() && !link(flag) && flag.size() == 0 && QFileInfo(target).canonicalFilePath() == target;
}

QString Reservation::reserve(const QString &path) {
    const QFileInfo destination(path);
    const QDir parent(destination.absolutePath());
    if (!marker.isEmpty() || !destination.isAbsolute() ||
        !InstanceFiles::validateDirName(destination.fileName()).isEmpty() || link(QFileInfo(parent.path())) ||
        !QDir().mkpath(parent.path()) || !parent.mkdir(destination.fileName()))
        return QCoreApplication::translate("CompanionCopy", "副本名称已被占用，或无法创建目标目录。请换一个名称。");
    target = QFileInfo(path).canonicalFilePath();
    marker = QStringLiteral(".wtfml-pair-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QFile flag(QDir(target).filePath(marker));
    if (target.isEmpty() || !flag.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        parent.rmdir(destination.fileName());
        return QCoreApplication::translate("CompanionCopy", "无法标记新建目录，已取消创建副本。");
    }
    return {};
}

bool Reservation::rememberServerMeta() {
    const auto name = AppPaths::serverMetaFileName();
    if (!ownsTarget() || !safeChild(target, name)) return false;
    QFile meta(QDir(target).filePath(name));
    if (!meta.open(QIODevice::ReadOnly) || meta.size() <= 0 || meta.size() > 4 * 1024 * 1024) return false;
    initialServerMeta = meta.readAll();
    return !initialServerMeta.isEmpty() && meta.error() == QFile::NoError;
}

bool Reservation::pristine() const {
    if (!ownsTarget()) return false;
    const QDir dir(target);
    const auto names = dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    if (initialServerMeta.isEmpty()) return names.size() == 1 && names.contains(marker);
    const auto name = AppPaths::serverMetaFileName();
    if (names.size() != 2 || !names.contains(name) || !names.contains(marker) || !safeChild(target, name)) return false;
    QFile meta(dir.filePath(name));
    return meta.open(QIODevice::ReadOnly) && meta.size() == initialServerMeta.size() &&
           meta.readAll() == initialServerMeta;
}

void Reservation::release() const {
    if (!ownsTarget()) return;
    if (!initialServerMeta.isEmpty() && pristine())
        QFile::remove(QDir(target).filePath(AppPaths::serverMetaFileName()));
    QFile::remove(QDir(target).filePath(marker));
    QDir().rmdir(target); // 仅清理仍为空的目录，安装器留下的内容交由用户修复。
}

QString Reservation::publish(const Prepared &prepared) const {
    if (!prepared.problem.isEmpty()) return prepared.problem;
    if (!ownsTarget() || !prepared.stage || !prepared.stage->isValid()) return QCoreApplication::translate("CompanionCopy", "目标已变化，未写入副本内容。");
    const QDir stage(prepared.stage->path());
    const QDir destination(target);
    const auto names = stage.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    static const QSet<QString> allowed{
        QStringLiteral("mods"), QStringLiteral("config"), QStringLiteral("defaultconfigs"),
        QStringLiteral("world"), QStringLiteral("saves")};
    for (const auto &name : names) {
        if (!allowed.contains(name) || !directory(QFileInfo(stage.filePath(name))))
            return QCoreApplication::translate("CompanionCopy", "临时目录已变化，未写入副本内容。");
        const QFileInfo existing(destination.filePath(name));
        if (link(existing) || (existing.exists() &&
            (!directory(existing) || !QDir(existing.absoluteFilePath()).isEmpty())))
            return QCoreApplication::translate("CompanionCopy", "目标目录「%1」已有内容，未覆盖任何文件。").arg(name);
    }
    QStringList moved;
    for (const auto &name : names) {
        const auto to = destination.filePath(name);
        if (!ownsTarget() || link(QFileInfo(to)) ||
            (QFileInfo::exists(to) && !destination.rmdir(name)) ||
            !QDir().rename(stage.filePath(name), to)) {
            for (const auto &previous : std::as_const(moved))
                if (ownsTarget()) QDir().rename(destination.filePath(previous), stage.filePath(previous));
            return QCoreApplication::translate("CompanionCopy", "无法将「%1」放入新副本。原实例未改动。").arg(name);
        }
        moved.append(name);
    }
    return {};
}
} // namespace CompanionCopy
