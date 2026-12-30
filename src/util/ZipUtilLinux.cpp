/**
 * @file ZipUtilLinux.cpp
 * @brief Linux ZIP/JAR and gzip backend using libzip and zlib.
 */
#include "ZipUtil.hpp"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zip.h>
#include <zlib.h>

namespace ZipUtil {
namespace {
using Cancelled = std::function<bool()>;
using Archive = std::unique_ptr<zip_t, decltype(&zip_discard)>;
constexpr qint64 MiB = 1024 * 1024;
constexpr qint64 kMaxEntryBytes = 2048 * MiB;
constexpr auto kMaxEntries = 250000;

bool fail(QString *error, const QString &reason) {
    if (error) *error = reason;
    return false;
}

bool failWrite(QString *error, const QString &text, ExtractFailure *failure, int code) {
    if (failure && (code == ENOSPC || code == EDQUOT)) *failure = ExtractFailure::NoSpace;
    return fail(error, text);
}

QString fileError() { return QString::fromLocal8Bit(std::strerror(errno)); }
QString zipError(zip_t *archive) { return QString::fromUtf8(zip_strerror(archive)); }

Archive openZip(const QString &path, int flags = ZIP_RDONLY, int *code = nullptr) {
    return Archive(zip_open(QFile::encodeName(path).constData(), flags, code), zip_discard);
}

EntryStatus openFailure(int code, QString *error) {
    if (code == ZIP_ER_NOENT || code == ZIP_ER_NOZIP || code == ZIP_ER_INCONS || code == ZIP_ER_EOF) {
        return EntryStatus::NotAnArchive;
    }
    zip_error_t detail;
    zip_error_init_with_code(&detail, code);
    fail(error, QString::fromUtf8(zip_error_strerror(&detail)));
    zip_error_fini(&detail);
    return EntryStatus::Failed;
}

bool safeName(const QString &path) {
    if (path.isEmpty() || path.contains(QLatin1Char(':')) || path.contains(QChar::Null)) return false;
    for (const auto part : QStringView(path).split(QLatin1Char('/'))) {
        if (part.isEmpty() || part.endsWith(QLatin1Char('.')) || part.endsWith(QLatin1Char(' '))) return false;
    }
    return true;
}

bool regular(zip_t *zip, zip_uint64_t index) {
    zip_uint8_t os = 0;
    zip_uint32_t attributes = 0;
    if (zip_file_get_external_attributes(zip, index, 0, &os, &attributes) != 0) return false;
    const auto type = (attributes >> 16) & S_IFMT;
    return os != ZIP_OPSYS_UNIX || type == 0 || type == S_IFREG;
}

bool transfer(zip_t *zip, const zip_stat_t &entry, QIODevice &output, qint64 limit,
              QString *error, const Cancelled &cancelled = {}, ExtractFailure *failure = nullptr) {
    if (limit > 0 && entry.size > zip_uint64_t(limit)) {
        return fail(error, QCoreApplication::translate("ZipUtil", "条目超过读取上限：%1").arg(QString::fromUtf8(entry.name)));
    }
    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> input(zip_fopen_index(zip, entry.index, 0), zip_fclose);
    if (!input) return fail(error, zipError(zip));
    QByteArray buffer(64 * 1024, Qt::Uninitialized);
    zip_uint64_t written = 0;
    for (;;) {
        if (cancelled && cancelled()) return fail(error, QCoreApplication::translate("ZipUtil", "解压已取消或超时。"));
        const auto size = zip_fread(input.get(), buffer.data(), zip_uint64_t(buffer.size()));
        if (size < 0) return fail(error, QString::fromUtf8(zip_file_strerror(input.get())));
        if (!size && written == entry.size) return true;
        written += zip_uint64_t(size);
        if (!size || written > entry.size || (limit > 0 && written > zip_uint64_t(limit))) {
            return fail(error, QCoreApplication::translate("ZipUtil", "条目解压后的大小与声明不符。"));
        }
        errno = 0;
        if (output.write(buffer.constData(), size) != size) {
            const int code = errno;
            return failWrite(error, output.errorString(), failure, code);
        }
    }
}

bool findEntry(zip_t *zip, const QString &name, zip_stat_t &entry, bool insensitive = false) {
    const auto key = name.toUtf8();
    return zip_stat(zip, key.constData(), 0, &entry) == 0 ||
        (insensitive && zip_stat(zip, key.constData(), ZIP_FL_NOCASE, &entry) == 0);
}

QByteArray smallEntry(zip_t *zip, const QString &name, qint64 limit, QString *error = nullptr) {
    zip_stat_t entry{};
    if (!findEntry(zip, name, entry) || !regular(zip, entry.index)) return {};
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    return transfer(zip, entry, buffer, limit, error) ? buffer.data() : QByteArray();
}

void addIconPaths(const QJsonValue &value, QStringList &paths) {
    if (value.isString()) {
        paths.append(value.toString());
        return;
    }
    const auto map = value.toObject();
    auto sizes = map.keys();
    std::stable_sort(sizes.begin(), sizes.end(), [](const QString &a, const QString &b) { return a.toInt() > b.toInt(); });
    for (const auto &size : sizes) if (map.value(size).isString()) paths.append(map.value(size).toString());
}

QByteArray readIcon(zip_t *zip) {
    QStringList paths;
    const auto fabric = QJsonDocument::fromJson(smallEntry(zip, QStringLiteral("fabric.mod.json"), MiB)).object();
    addIconPaths(fabric.value(QStringLiteral("icon")), paths);
    const auto quilt = QJsonDocument::fromJson(smallEntry(zip, QStringLiteral("quilt.mod.json"), MiB)).object();
    addIconPaths(quilt.value(QStringLiteral("quilt_loader")).toObject()
                     .value(QStringLiteral("metadata")).toObject().value(QStringLiteral("icon")), paths);
    const auto legacy = QJsonDocument::fromJson(smallEntry(zip, QStringLiteral("mcmod.info"), MiB));
    const auto mods = legacy.isArray() ? legacy.array() : legacy.object().value(QStringLiteral("modList")).toArray();
    for (const auto &mod : mods) addIconPaths(mod.toObject().value(QStringLiteral("logoFile")), paths);
    addIconPaths(legacy.object().value(QStringLiteral("logoFile")), paths);
    static const QRegularExpression logo(QStringLiteral(R"((?m)^\s*logoFile\s*=\s*["']([^"']+)["'])"));
    for (const auto &meta : {QStringLiteral("META-INF/neoforge.mods.toml"), QStringLiteral("META-INF/mods.toml")}) {
        for (const auto &match : logo.globalMatch(QString::fromUtf8(smallEntry(zip, meta, MiB)))) {
            paths.append(match.captured(1));
        }
    }
    paths << QStringLiteral("pack.png") << QStringLiteral("icon.png") << QStringLiteral("logo.png");
    for (auto &path : paths) {
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        while (path.startsWith(QLatin1Char('/'))) path.remove(0, 1);
        if (!safeName(path)) continue;
        const auto bytes = smallEntry(zip, path, MiB);
        if (!bytes.isEmpty()) return bytes;
    }
    return {};
}

QByteArray readLanguageFiles(zip_t *zip, zip_int64_t count, const Cancelled &stop) {
    static const QRegularExpression pattern(QStringLiteral(R"(^assets/[A-Za-z0-9_.-]+/lang/(en_us|zh_cn)\.(json|lang)$)"),
                                             QRegularExpression::CaseInsensitiveOption);
    QJsonObject entries;
    qint64 total = 0;
    for (zip_int64_t i = 0; i < count && entries.size() < 32 && !stop(); ++i) {
        const auto name = QString::fromUtf8(zip_get_name(zip, i, 0));
        if (!pattern.match(name).hasMatch()) continue;
        const auto payload = smallEntry(zip, name, qMin<qint64>(512 * 1024, MiB - total));
        if (payload.isEmpty()) continue;
        total += payload.size();
        entries.insert(name, QString::fromUtf8(payload));
        if (total >= MiB) break;
    }
    const auto result = QJsonDocument(entries).toJson(QJsonDocument::Compact);
    return result.size() <= MiB ? result : QByteArray();
}

bool writeAt(zip_t *zip, const zip_stat_t &entry, int root, const QString &path, QString *error,
             qint64 limit, const Cancelled &cancelled, ExtractFailure *failure) {
    int parent = ::dup(root);
    const auto closeParent = qScopeGuard([&] { if (parent >= 0) ::close(parent); });
    const auto components = path.split(QLatin1Char('/'));
    for (qsizetype i = 0; i + 1 < components.size() && parent >= 0; ++i) {
        const auto name = QFile::encodeName(components.at(i));
        if (::mkdirat(parent, name.constData(), 0755) < 0 && errno != EEXIST) {
            const int code = errno;
            return failWrite(error, fileError(), failure, code);
        }
        const int next = ::openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int savedError = errno;
        ::close(parent);
        parent = next;
        errno = savedError;
    }
    if (parent < 0) return fail(error, fileError());
    // 跟随打开的目录描述符逐级写入，归档不能通过符号链接把落点移动到目录外。
    QTemporaryFile temporary(QStringLiteral("/proc/self/fd/%1/.wtfml-unzip-XXXXXX").arg(parent));
    errno = 0;
    if (!temporary.open()) {
        const int code = errno;
        return failWrite(error, temporary.errorString(), failure, code);
    }
    if (!transfer(zip, entry, temporary, limit, error, cancelled, failure)) return false;
    errno = 0;
    if (!temporary.flush()) {
        const int code = errno;
        return failWrite(error, temporary.errorString(), failure, code);
    }
    const auto source = QFile::encodeName(QFileInfo(temporary.fileName()).fileName());
    const auto destination = QFile::encodeName(components.last());
    if (::renameat(parent, source.constData(), parent, destination.constData()) != 0) {
        const int code = errno;
        return failWrite(error, fileError(), failure, code);
    }
    temporary.setAutoRemove(false);
    return true;
}

QString limitViolation(const zip_stat_t &entry, const QString &name, qint64 remaining,
                       const ExtractLimits &limits) {
    if (entry.size > zip_uint64_t(qMax<qint64>(0, limits.maxEntryBytes))) {
        return QCoreApplication::translate("ZipUtil", "「%1」解压后超过 %2 上限，已停止解压。")
            .arg(name, QCoreApplication::translate("ZipUtil", "%1 字节").arg(limits.maxEntryBytes));
    }
    if (entry.size > MiB && double(entry.size) / qMax<zip_uint64_t>(1, entry.comp_size) > limits.maxRatio) {
        return QCoreApplication::translate("ZipUtil", "「%1」的压缩比超过 %2，已停止解压。")
            .arg(name, QString::number(limits.maxRatio, 'f', 0));
    }
    if (entry.size > zip_uint64_t(remaining)) {
        return QCoreApplication::translate("ZipUtil", "压缩包解压后的总大小超过 %1 上限，已停止解压。")
            .arg(QCoreApplication::translate("ZipUtil", "%1 字节").arg(limits.maxTotalBytes));
    }
    return {};
}

bool extract(const QStringList &archives, const QString &target, const QStringList &roots,
             bool subtrees, const ExtractOptions &options, int *extracted, QString *error,
             ExtractFailure *failure = nullptr) {
    if (failure) *failure = ExtractFailure::Other;
    if (error) error->clear();
    if (extracted) *extracted = 0;
    if (archives.isEmpty() || roots.isEmpty() || target.isEmpty() || !QDir().mkpath(target)) {
        return fail(error, QCoreApplication::translate("ZipUtil", "无法准备解压目录：%1").arg(target));
    }
    const int root = ::open(QFile::encodeName(target).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0) return fail(error, fileError());
    const auto closeRoot = qScopeGuard([root] { ::close(root); });
    QElapsedTimer timer;
    timer.start();
    const auto cancelled = [&] {
        return (options.cancelled && options.cancelled()) ||
               (options.timeoutMs > 0 && timer.hasExpired(options.timeoutMs));
    };
    const auto &limits = options.limits;
    const auto &excludes = options.excludePrefixes;
    qint64 remaining = qMax<qint64>(0, limits.maxTotalBytes);
    int files = 0;
    int done = 0;
    for (const auto &path : archives) {
        if (cancelled()) return fail(error, QCoreApplication::translate("ZipUtil", "解压已取消或超时。"));
        const auto zip = openZip(path);
        const auto count = zip ? zip_get_num_entries(zip.get(), 0) : -1;
        if (count < 0 || count > kMaxEntries) {
            return fail(error, QCoreApplication::translate("ZipUtil", "无法读取压缩包：%1").arg(path));
        }
        for (const auto &prefix : roots) {
            for (zip_int64_t i = 0; i < count; ++i) {
                if (cancelled()) return fail(error, QCoreApplication::translate("ZipUtil", "解压已取消或超时。"));
                zip_stat_t entry{};
                if (zip_stat_index(zip.get(), i, 0, &entry) != 0) return fail(error, zipError(zip.get()));
                const auto name = QString::fromUtf8(entry.name).replace(QLatin1Char('\\'), QLatin1Char('/'));
                if (!name.startsWith(prefix, Qt::CaseInsensitive)) continue;
                const auto relative = name.mid(prefix.size());
                if (!safeName(relative) || !regular(zip.get(), i)) continue;
                const bool skip = std::any_of(excludes.cbegin(), excludes.cend(), [&](const QString &value) {
                    if (value.isEmpty()) return false;
                    if (!subtrees) return relative.startsWith(value.endsWith(QLatin1Char('/')) ? value : value + QLatin1Char('/'));
                    return relative.compare(value, Qt::CaseInsensitive) == 0 ||
                        (value.endsWith(QLatin1Char('/')) && relative.startsWith(value, Qt::CaseInsensitive));
                });
                if (skip) continue;
                if (!options.trustedSource) {
                    const auto violation = limitViolation(entry, name, remaining, limits);
                    if (!violation.isEmpty()) {
                        if (failure) *failure = ExtractFailure::Limit;
                        return fail(error, violation);
                    }
                }
                if (!writeAt(zip.get(), entry, root, relative, error,
                             options.trustedSource ? 0 : limits.maxEntryBytes, cancelled, failure)) return false;
                if (!options.trustedSource) remaining -= qint64(entry.size);
                ++files;
            }
        }
        if (options.progress) options.progress(++done, int(archives.size()));
    }
    if (extracted) *extracted = files;
    if (failure) *failure = ExtractFailure::None;
    return true;
}

bool openOutput(QSaveFile &file, QString *error) {
    const QFileInfo info(file.fileName());
    if (info.isSymLink() || !QDir().mkpath(info.absolutePath()) || !file.open(QIODevice::WriteOnly)) {
        return fail(error, QCoreApplication::translate("ZipUtil", "无法写入文件：%1").arg(file.fileName()));
    }
    return true;
}
} // namespace

EntryStatus listEntries(const QString &path, QStringList *out, QString *error, const QString &) {
    if (out) out->clear();
    if (error) error->clear();
    int code = 0;
    const auto zip = openZip(path, ZIP_RDONLY, &code);
    if (!zip) return openFailure(code, error);
    const auto count = zip_get_num_entries(zip.get(), 0);
    if (count < 0 || count > kMaxEntries) {
        fail(error, QCoreApplication::translate("ZipUtil", "压缩包的条目数超过上限。"));
        return EntryStatus::Failed;
    }
    QStringList result;
    for (zip_int64_t i = 0; i < count; ++i) {
        const char *name = zip_get_name(zip.get(), i, 0);
        if (!name) {
            fail(error, zipError(zip.get()));
            return EntryStatus::Failed;
        }
        result.append(QString::fromUtf8(name));
    }
    if (out) *out = std::move(result);
    return EntryStatus::Ok;
}

EntryStatus listEntryInfos(const QString &path, QList<EntryInfo> *out, QString *error,
                           const QString &what, int maxEntries) {
    if (out) out->clear();
    if (error) error->clear();
    int code = 0;
    const auto zip = openZip(path, ZIP_RDONLY, &code);
    if (!zip) return openFailure(code, error);
    const auto count = zip_get_num_entries(zip.get(), 0);
    if (count < 0) {
        fail(error, zipError(zip.get()));
        return EntryStatus::Failed;
    }
    if (maxEntries > 0 && count > maxEntries) {
        fail(error, QCoreApplication::translate("ZipUtil", "%1：条目数超过 %2 上限，未列出条目。")
                        .arg(what).arg(maxEntries));
        return EntryStatus::Failed;
    }
    QList<EntryInfo> entries;
    for (zip_int64_t i = 0; i < count; ++i) {
        zip_stat_t entry{};
        if (zip_stat_index(zip.get(), i, 0, &entry) != 0) {
            fail(error, zipError(zip.get()));
            return EntryStatus::Failed;
        }
        const auto name = QString::fromUtf8(entry.name);
        if (!std::in_range<qint64>(entry.size) || !std::in_range<qint64>(entry.comp_size)) {
            fail(error, QCoreApplication::translate("ZipUtil", "条目超过读取上限：%1").arg(name));
            return EntryStatus::Failed;
        }
        entries.append({name, qint64(entry.size), qint64(entry.comp_size), name.endsWith(QLatin1Char('/'))});
    }
    if (out) *out = std::move(entries);
    return EntryStatus::Ok;
}

EntryStatus readEntry(const QString &path, const QString &name, QByteArray *out, QString *error, const QString &what) {
    return readEntry(path, name, out, error, what, 16 * MiB);
}

EntryStatus readEntry(const QString &path, const QString &name, QByteArray *out, QString *error,
                      const QString &, qint64 limit) {
    if (out) out->clear();
    if (error) error->clear();
    int code = 0;
    const auto zip = openZip(path, ZIP_RDONLY, &code);
    if (!zip) return openFailure(code, error);
    zip_stat_t entry{};
    if (!findEntry(zip.get(), name, entry, true)) return EntryStatus::NotFound;
    if (!regular(zip.get(), entry.index)) return EntryStatus::NotFound;
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    if (!transfer(zip.get(), entry, buffer, limit, error)) return EntryStatus::Failed;
    if (out) *out = buffer.data();
    return EntryStatus::Ok;
}

EntryStatus extractEntryToFile(const QString &path, const QString &name, const QString &target,
                               QString *error, const QString &) {
    if (error) error->clear();
    int code = 0;
    const auto zip = openZip(path, ZIP_RDONLY, &code);
    if (!zip) return openFailure(code, error);
    zip_stat_t entry{};
    if (!findEntry(zip.get(), name, entry, true) || !regular(zip.get(), entry.index)) {
        return EntryStatus::NotFound;
    }
    QSaveFile file(target);
    if (!openOutput(file, error) || !transfer(zip.get(), entry, file, 0, error)) return EntryStatus::Failed;
    if (file.commit()) return EntryStatus::Ok;
    fail(error, file.errorString());
    return EntryStatus::Failed;
}

QHash<QString, ArchiveMetadata> readMetadataBatch(const QStringList &paths, const QStringList &names,
                                                  QString *error, const Cancelled &cancelled) {
    if (error) error->clear();
    QHash<QString, ArchiveMetadata> result;
    if (paths.size() > 10000 || names.size() > 16) {
        fail(error, QCoreApplication::translate("ZipUtil", "元数据批次过大，未读取。"));
        return result;
    }
    QElapsedTimer clock;
    clock.start();
    const auto stop = [&] { return clock.hasExpired(55000) || (cancelled && cancelled()); };
    qint64 left = 16 * MiB;
    for (const auto &path : paths) {
        if (stop()) break;
        auto &row = result[path];
        const auto zip = openZip(path);
        const auto count = zip ? zip_get_num_entries(zip.get(), 0) : -1;
        if (count < 0 || count > kMaxEntries) {
            row.problem = QCoreApplication::translate("ZipUtil", "无法读取压缩包：%1").arg(QFileInfo(path).fileName());
            continue;
        }
        for (const auto &name : names) {
            if (stop() || left == 0) break;
            QString problem;
            QByteArray bytes;
            if (name == QLatin1String("@wtfml-icon")) bytes = readIcon(zip.get());
            else if (name == QLatin1String("@wtfml-lang")) bytes = readLanguageFiles(zip.get(), count, stop);
            else bytes = smallEntry(zip.get(), name, qMin(MiB, left), &problem);
            if (!problem.isEmpty()) row.entryProblems.insert(name, problem);
            if (!bytes.isNull() && bytes.size() <= left) {
                row.entries.insert(name, bytes);
                left -= bytes.size();
            }
        }
    }
    return result;
}

namespace {

/// 归档里的声明 JSON：先 `fabric.mod.json` 再 `quilt.mod.json`，单条不超过 1 MiB。
QJsonObject readDeclarationJson(zip_t *zip) {
    for (const QString &name : {QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json")}) {
        const QByteArray bytes = smallEntry(zip, name, 1048576);
        if (bytes.isEmpty()) continue;
        QJsonParseError parse{};
        const QJsonDocument document = QJsonDocument::fromJson(bytes, &parse);
        if (parse.error == QJsonParseError::NoError && document.isObject()) return document.object();
    }
    return {};
}

/// 声明里列的嵌套 JAR：`jars[].file`，Quilt 的 `quilt_loader.jars[].file`。
QStringList declaredNestedJars(const QJsonObject &json) {
    QJsonValue jars = json.value(QStringLiteral("jars"));
    if (!jars.isArray()) {
        jars = json.value(QStringLiteral("quilt_loader")).toObject().value(QStringLiteral("jars"));
    }
    QStringList names;
    for (const QJsonValue &value : jars.toArray()) {
        const QString file = value.toObject().value(QStringLiteral("file")).toString();
        if (!file.isEmpty()) names.append(file);
    }
    return names;
}

QJsonObject dependencyMap(const QJsonValue &value) {
    if (value.isObject()) return value.toObject();
    QJsonObject map;
    for (const auto &item : value.toArray()) {
        const auto entry = item.toObject();
        const auto id = entry.value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            map.insert(id, entry.contains(QStringLiteral("versions")) ? entry.value(QStringLiteral("versions"))
                                                           : QJsonValue(QStringLiteral("*")));
        }
    }
    return map;
}

QString rangeText(const QJsonValue &value) {
    if (value.isString()) return value.toString().trimmed();
    QStringList parts;
    for (const auto &item : value.toArray()) {
        const auto range = item.toString().trimmed();
        if (!range.isEmpty()) parts.append(range);
    }
    return parts.join(QStringLiteral(" || "));
}

/// 把一份声明里的 id / provides / 版本号收进结果（去重，保持读到的顺序）。
void collectDeclaration(const QJsonObject &json, NestedModIds *row) {
    const QJsonObject quilt = json.value(QStringLiteral("quilt_loader")).toObject();
    const QString id = (quilt.isEmpty() ? json.value(QStringLiteral("id")).toString()
                                        : quilt.value(QStringLiteral("id")).toString())
                           .trimmed();
    const QString version = (quilt.isEmpty() ? json.value(QStringLiteral("version")).toString()
                                             : quilt.value(QStringLiteral("version")).toString())
                                .trimmed();
    if (!id.isEmpty()) {
        if (!row->ids.contains(id)) row->ids.append(id);
        if (!version.isEmpty()) row->versions.insert(id, version);
        static const QSet<QString> loaders{
            QStringLiteral("fabricloader"), QStringLiteral("fabric-loader"), QStringLiteral("fabric"),
            QStringLiteral("quilt_loader"), QStringLiteral("quilt-loader"), QStringLiteral("quilt"),
            QStringLiteral("forge"), QStringLiteral("neoforge"), QStringLiteral("java")};
        const auto &source = quilt.isEmpty() ? json : quilt;
        NestedModDeclaration declaration;
        declaration.id = id;
        declaration.version = version;
        const auto depends = dependencyMap(source.value(QStringLiteral("depends")));
        for (auto it = depends.constBegin(); it != depends.constEnd(); ++it) {
            const auto key = it.key().trimmed().toLower();
            if (key == QLatin1String("minecraft")) {
                declaration.game = it.value();
            } else if (!key.isEmpty() && !loaders.contains(key)) {
                declaration.depends.insert(key, rangeText(it.value()));
            }
        }
        const auto breaks = dependencyMap(source.value(QStringLiteral("breaks")));
        for (auto it = breaks.constBegin(); it != breaks.constEnd(); ++it) {
            const auto key = it.key().trimmed().toLower();
            if (!key.isEmpty()) declaration.breaks.insert(key, rangeText(it.value()));
        }
        row->declarations.append(std::move(declaration));
    }
    QJsonValue provides = json.value(QStringLiteral("provides"));
    if (provides.isUndefined()) provides = quilt.value(QStringLiteral("provides"));
    const auto addProvided = [row](const QJsonValue &value) {
        const QString provided = value.toString().trimmed();
        if (!provided.isEmpty() && !row->providedIds.contains(provided)) row->providedIds.append(provided);
    };
    if (provides.isArray()) {
        for (const QJsonValue &value : provides.toArray()) addProvided(value);
    } else if (provides.isString()) {
        addProvided(provides);
    }
}

/// 从内存打开一层嵌套归档（libzip 的 memory source，不落盘）。
Archive openMemoryArchive(const QByteArray &bytes, zip_error_t *error) {
    zip_source_t *source = zip_source_buffer_create(bytes.constData(), zip_uint64_t(bytes.size()), 0, error);
    if (source == nullptr) return Archive{nullptr, zip_discard};
    zip_t *archive = zip_open_from_source(source, ZIP_RDONLY, error);
    if (archive == nullptr) {
        zip_source_free(source);
        return Archive{nullptr, zip_discard};
    }
    return Archive(archive, zip_discard);
}

/// 读一个嵌套条目的全部字节（有上限，超过就不读）。
QByteArray readNestedEntry(zip_t *zip, const QString &name, qint64 limit,
                           const Cancelled &cancelled = {}) {
    zip_stat_t entry{};
    if (!findEntry(zip, name, entry) || !regular(zip, entry.index)) return {};
    if (entry.size > zip_uint64_t(limit)) return {};
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    if (!transfer(zip, entry, buffer, limit, nullptr, cancelled)) return {};
    return buffer.data();
}

QStringList jarJarPaths(zip_t *zip, const Cancelled &cancelled) {
    const auto metadata = QJsonDocument::fromJson(readNestedEntry(
        zip, QStringLiteral("META-INF/jarjar/metadata.json"), MiB, cancelled)).object();
    QStringList paths;
    for (const auto &jar : metadata.value(QStringLiteral("jars")).toArray()) {
        const auto name = jar.toObject().value(QStringLiteral("path")).toString();
        if (!name.isEmpty()) paths.append(name);
    }
    return paths;
}

void collectTomlIds(zip_t *zip, NestedModIds *row, const Cancelled &cancelled) {
    static const QRegularExpression blocks(
        QStringLiteral(R"((?ms)^[ \t]*\[\[mods\]\][ \t]*(.*?)(?=^[ \t]*\[\[|\z))"));
    static const QRegularExpression idField(QStringLiteral(R"((?m)^\s*modId\s*=\s*["']([^"']+)["'])"));
    static const QRegularExpression versionField(
        QStringLiteral(R"((?m)^\s*version\s*=\s*["']([^"']*)["'])"));
    for (const auto &name : {QStringLiteral("META-INF/neoforge.mods.toml"), QStringLiteral("META-INF/mods.toml")}) {
        const QString text = QString::fromUtf8(readNestedEntry(zip, name, MiB, cancelled));
        auto matches = blocks.globalMatch(text);
        while (matches.hasNext() && !cancelled()) {
            const auto block = matches.next().captured(1);
            const auto id = idField.match(block).captured(1).trimmed();
            if (id.isEmpty()) continue;
            if (!row->ids.contains(id)) row->ids.append(id);
            const auto version = versionField.match(block).captured(1).trimmed();
            if (!version.isEmpty()) row->versions.insert(id, version);
        }
    }
}

}  // namespace

QHash<QString, NestedModIds> readNestedModIdsBatch(const QStringList &archives, int maxJars,
                                                  qint64 maxEntryBytes, QString *problem,
                                                  const Cancelled &cancelled) {
    QHash<QString, NestedModIds> result;
    if (problem != nullptr) problem->clear();
    if (archives.isEmpty()) return result;
    if (archives.size() > 10000 || maxJars <= 0 || maxEntryBytes <= 0) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("ZipUtil", "嵌套声明批次过大，未读取。");
        }
        return result;
    }
    QElapsedTimer watch;
    watch.start();
    for (const QString &path : archives) {
        if (cancelled && cancelled()) break;
        NestedModIds row;
        const auto stopped = [&] { return (cancelled && cancelled()) || watch.hasExpired(55000); };
        int code = 0;
        Archive zip = openZip(path, ZIP_RDONLY, &code);
        if (!zip) {
            // 和上游（.NET 抛出的异常文本）一样，这里只放一句诊断原文，不进翻译目录。
            zip_error_t detail;
            zip_error_init_with_code(&detail, code);
            row.problem = QString::fromUtf8(zip_error_strerror(&detail));
            zip_error_fini(&detail);
            result.insert(path, row);
            continue;
        }
        int read = 0;
        int nextArchiveId = 0;
        QSet<QString> seen;
        // 深度 1 → 2：外层声明的嵌套 JAR，以及嵌套自己再声明的。用显式递归（和上游
        // 「同步递归、不开队列」那一条同因：嵌套归档析构后再读会读不到）。
        std::function<void(zip_t *, int, const QString &, int)> walk;
        walk = [&](zip_t *parent, int parentId, const QString &entryName, int depth) {
            if (depth > 2 || row.truncated || (cancelled && cancelled())) return;
            if (read >= maxJars) {
                row.truncated = true;
                return;
            }
            if (watch.elapsed() > 55000) {
                row.truncated = true;
                row.problem = QCoreApplication::translate("ZipUtil", "未读完：本轮读取预算已用完");
                return;
            }
            // 去重按父归档分开：两个子 JAR 各自带 META-INF/jars/library.jar
            // 是两份不同的库，不能把第二个当成同一个路径跳过。
            const QString seenKey = QStringLiteral("%1|%2|%3").arg(parentId).arg(depth).arg(entryName);
            if (seen.contains(seenKey)) return;
            const QByteArray bytes = readNestedEntry(parent, entryName, maxEntryBytes, stopped);
            if (bytes.isEmpty()) return;
            seen.insert(seenKey);
            zip_error_t error;
            zip_error_init(&error);
            Archive nested = openMemoryArchive(bytes, &error);
            zip_error_fini(&error);
            if (!nested) return;
            const int nestedId = ++nextArchiveId;
            ++read;
            const QJsonObject json = readDeclarationJson(nested.get());
            collectDeclaration(json, &row);
            collectTomlIds(nested.get(), &row, stopped);
            if (depth < 2) {
                const auto nestedPaths = declaredNestedJars(json) + jarJarPaths(nested.get(), stopped);
                for (const QString &deeper : nestedPaths) {
                    walk(nested.get(), nestedId, deeper, depth + 1);
                    if (row.truncated) break;
                }
            }
        };
        const QJsonObject outerJson = readDeclarationJson(zip.get());
        const auto nestedPaths = declaredNestedJars(outerJson) + jarJarPaths(zip.get(), stopped);
        for (const QString &name : nestedPaths) {
            walk(zip.get(), 0, name, 1);
            if (row.truncated) break;
        }
        if (!row.ids.isEmpty() || !row.providedIds.isEmpty() || !row.problem.isEmpty() ||
            row.truncated) {
            result.insert(path, row);
        }
    }
    return result;
}

QHash<QString, QList<NestedArchiveMetadata>> readNestedMetadataBatch(
    const QStringList &archives, const QStringList &entryNames, int maxJars, qint64 maxEntryBytes,
    QString *problem, const Cancelled &cancelled) {
    QHash<QString, QList<NestedArchiveMetadata>> result;
    if (problem) problem->clear();
    if (archives.isEmpty() || entryNames.isEmpty()) return result;
    if (archives.size() > 10000 || entryNames.size() > 16 || maxJars <= 0 || maxEntryBytes <= 0) {
        fail(problem, QCoreApplication::translate("ZipUtil", "嵌套声明批次过大，未读取。"));
        return result;
    }
    QElapsedTimer timer;
    timer.start();
    const auto stopped = [&] { return (cancelled && cancelled()) || timer.hasExpired(55000); };
    qint64 remaining = 32 * MiB;
    for (const auto &path : archives) {
        if (stopped() || remaining <= 0) break;
        const auto outer = openZip(path);
        if (!outer) continue;
        const auto count = zip_get_num_entries(outer.get(), 0);
        if (count < 0 || count > kMaxEntries) continue;
        QStringList candidates;
        for (const auto &name : {QStringLiteral("fabric.mod.json"), QStringLiteral("quilt.mod.json")}) {
            candidates += declaredNestedJars(QJsonDocument::fromJson(
                readNestedEntry(outer.get(), name, MiB, stopped)).object());
        }
        candidates += jarJarPaths(outer.get(), stopped);
        for (zip_int64_t i = 0; i < count && !stopped(); ++i) {
            const auto name = QString::fromUtf8(zip_get_name(outer.get(), i, 0));
            if (name.startsWith(QLatin1String("META-INF/jars/"), Qt::CaseInsensitive) &&
                name.endsWith(QLatin1String(".jar"), Qt::CaseInsensitive)) candidates.append(name);
        }
        candidates.removeDuplicates();
        QList<NestedArchiveMetadata> rows;
        int read = 0;
        for (const auto &name : candidates) {
            if (stopped() || read == maxJars || remaining <= 0) break;
            const auto bytes = readNestedEntry(outer.get(), name, maxEntryBytes, stopped);
            if (bytes.isEmpty()) continue;
            zip_error_t detail;
            zip_error_init(&detail);
            const auto nested = openMemoryArchive(bytes, &detail);
            zip_error_fini(&detail);
            if (!nested) continue;
            ++read;
            NestedArchiveMetadata row;
            row.entryName = name;
            for (const auto &wanted : entryNames) {
                if (stopped() || remaining <= 0) break;
                const auto entry = readNestedEntry(nested.get(), wanted, qMin(MiB, remaining), stopped);
                if (!entry.isEmpty() && !row.entries.contains(wanted)) {
                    remaining -= entry.size();
                    row.entries.insert(wanted, entry);
                }
            }
            if (!row.entries.isEmpty()) rows.append(std::move(row));
        }
        if (!rows.isEmpty()) result.insert(path, std::move(rows));
    }
    if (timer.hasExpired(55000) || remaining <= 0) {
        fail(problem, QCoreApplication::translate("ZipUtil", "未读完：本轮读取预算已用完"));
    }
    return result;
}

QHash<QString, QByteArray> readIconsBatch(const QStringList &paths, const Cancelled &cancelled) {
    QHash<QString, QByteArray> icons;
    const QString field = QStringLiteral("@wtfml-icon");
    const auto rows = readMetadataBatch(paths, {field}, nullptr, cancelled);
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        const auto bytes = it->entries.value(field);
        if (!bytes.isEmpty()) icons.insert(it.key(), bytes);
    }
    return icons;
}

bool extractArchives(const QStringList &paths, const QString &target, const QStringList &excludes,
                     QString *error, const std::function<void(int, int)> &progress) {
    ExtractOptions options;
    options.excludePrefixes = excludes;
    options.progress = progress;
    return extractArchivesWithOptions(paths, target, options, error);
}

bool extractArchivesWithOptions(const QStringList &paths, const QString &target,
                                const ExtractOptions &options, QString *error, ExtractFailure *failure) {
    return extract(paths, target, {QString()}, false, options, nullptr, error, failure);
}

bool extractSubtrees(const QStringList &paths, const QString &target, const QStringList &roots,
                     int *extracted, QString *error, const Cancelled &cancelled, const QStringList &excludes) {
    QStringList prefixes;
    if (roots.contains(QString())) prefixes.append(QString());
    else for (const auto &root : roots) {
        prefixes.append(root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/'));
    }
    ExtractOptions options;
    options.excludePrefixes = excludes;
    options.cancelled = cancelled;
    return extract(paths, target, prefixes, true, options, extracted, error);
}

bool createZip(const QString &target, const QList<ZipSource> &entries, QString *error,
                const Cancelled &cancelled) {
    if (error) error->clear();
    const QFileInfo file(target);
    if (target.trimmed().isEmpty() || file.exists() || file.isSymLink()) {
        return fail(error, QCoreApplication::translate("ZipUtil", "目标文件无效或已经存在：%1").arg(target));
    }
    if (!QDir().mkpath(file.absolutePath())) return fail(error, file.absolutePath());
    QTemporaryDir tmp(QDir(file.absolutePath()).filePath(QStringLiteral(".wtfml-zip-XXXXXX")));
    if (!tmp.isValid()) return fail(error, tmp.errorString());
    const auto staged = tmp.filePath(QStringLiteral("output.zip"));
    auto zip = openZip(staged, ZIP_CREATE | ZIP_EXCL);
    if (!zip) return fail(error, QCoreApplication::translate("ZipUtil", "无法创建压缩包。"));
#ifdef ZIP_AFL_CREATE_OR_KEEP_FILE_FOR_EMPTY_ARCHIVE
    zip_set_archive_flag(zip.get(), ZIP_AFL_CREATE_OR_KEEP_FILE_FOR_EMPTY_ARCHIVE, 1);
#else
    if (entries.isEmpty()) {
        QSaveFile empty(staged);
        const auto marker = QByteArray::fromHex("504b0506") + QByteArray(18, '\0');
        if (!openOutput(empty, error) || empty.write(marker) != marker.size() || !empty.commit()) {
            return fail(error, empty.errorString());
        }
        if (::link(QFile::encodeName(staged).constData(), QFile::encodeName(target).constData()) != 0) {
            return fail(error, fileError());
        }
        return true;
    }
#endif
    auto stop = cancelled;
    if (stop) {
        zip_register_cancel_callback_with_state(zip.get(), [](zip_t *, void *data) -> int {
            return (*static_cast<Cancelled *>(data))() ? 1 : 0;
        }, nullptr, &stop);
    }
    for (const auto &entry : entries) {
        if (cancelled && cancelled()) return fail(error, QCoreApplication::translate("ZipUtil", "打包已取消或超时。"));
        if (!safeName(entry.entryName) || entry.entryName.contains(QLatin1Char('\\')) ||
            !QFileInfo(entry.sourcePath).isFile()) {
            return fail(error, QCoreApplication::translate("ZipUtil", "无法打包条目：%1").arg(entry.entryName));
        }
        auto *source = zip_source_file(zip.get(), QFile::encodeName(entry.sourcePath).constData(), 0, 0);
        if (!source) return fail(error, zipError(zip.get()));
        if (zip_file_add(zip.get(), entry.entryName.toUtf8().constData(), source, ZIP_FL_ENC_UTF_8) < 0) {
            zip_source_free(source);
            return fail(error, zipError(zip.get()));
        }
    }
    if (zip_close(zip.get()) != 0) return fail(error, zipError(zip.get()));
    zip.release();
    if (cancelled && cancelled()) return fail(error, QCoreApplication::translate("ZipUtil", "打包已取消或超时。"));
    if (::link(QFile::encodeName(staged).constData(), QFile::encodeName(target).constData()) != 0) {
        return fail(error, fileError());
    }
    return true;
}

static bool gzipCopy(const QString &source, const QString &target, QString *error, bool compress,
                     qint64 limit = 0) {
    if (error) error->clear();
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly)) return fail(error, input.errorString());
    if (!compress && input.read(2) != QByteArray::fromHex("1f8b")) {
        return fail(error, QCoreApplication::translate("ZipUtil", "源文件不是 gzip。"));
    }
    if (!compress && !input.seek(0)) return fail(error, input.errorString());
    QSaveFile output(target);
    if (!openOutput(output, error)) return false;
    const int fd = ::dup(compress ? output.handle() : input.handle());
    if (fd < 0) return fail(error, fileError());
    if (!compress && ::lseek(fd, 0, SEEK_SET) < 0) {
        const auto reason = fileError();
        ::close(fd);
        return fail(error, reason);
    }
    gzFile gzip = gzdopen(fd, compress ? "wb" : "rb");
    if (!gzip) {
        ::close(fd);
        return fail(error, QCoreApplication::translate("ZipUtil", "无法打开 gzip。"));
    }
    const auto closeGzip = qScopeGuard([&] { if (gzip) gzclose(gzip); });
    QByteArray buffer(64 * 1024, Qt::Uninitialized);
    qint64 total = 0;
    for (;;) {
        const qint64 size = compress ? input.read(buffer.data(), buffer.size())
                                     : gzread(gzip, buffer.data(), unsigned(buffer.size()));
        if (size < 0) return fail(error, compress ? input.errorString() : QString::fromLocal8Bit(gzerror(gzip, nullptr)));
        if (size == 0) break;
        if (compress) {
            if (gzwrite(gzip, buffer.constData(), unsigned(size)) != size) {
                return fail(error, QString::fromLocal8Bit(gzerror(gzip, nullptr)));
            }
        } else {
            total += size;
            if (limit > 0 && total > limit) {
                return fail(error, QCoreApplication::translate("ZipUtil", "gzip 解压大小超过上限。"));
            }
            if (output.write(buffer.constData(), size) != size) return fail(error, output.errorString());
        }
    }
    const int status = gzclose(gzip);
    gzip = nullptr;
    if (status != Z_OK) return fail(error, QCoreApplication::translate("ZipUtil", "gzip 文件损坏或写入失败。"));
    return output.commit() || fail(error, output.errorString());
}

bool gunzipTo(const QString &source, const QString &target, QString *error, qint64 maximumBytes) {
    // maximumBytes 为 0 表示调用方没设上限，沿用这里原来的安全上限。
    return gzipCopy(source, target, error, false,
                    maximumBytes > 0 ? maximumBytes : kMaxEntryBytes);
}

bool gzipFrom(const QString &source, const QString &target, QString *error) {
    return gzipCopy(source, target, error, true);
}
} // namespace ZipUtil
