/**
 * @file ServerRegistry.cpp
 * @brief `ServerRegistry` 的实现 —— 扫 `<数据目录>/servers`、读/写 `.wtfml-server` 与那两个
 * 配置文件。
 *
 * 这里**是**那一层碰盘的代码（见头文件的分工）：扫目录、读文件、写文件、建目录、删目录。
 * 配置格式由 `ServerModel` 处理。这里根据根目录文件和 JAR 清单解析实际启动入口。
 */

#include "server/ServerRegistry.hpp"
#include <QCoreApplication>
#include "server/ServerRun.hpp"
#include "server/ServerWriteGuard.hpp"

#include <QDir>
#include <QCache>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <algorithm>
#include <optional>
#include <utility>

#include "manage/FolderManager.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/AppPaths.hpp"
#include "util/DirectorySessionLock.hpp"
#include "util/ZipUtil.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/RestoreJournal.hpp"

#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_LINUX)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ServerRegistry {

static bool readEulaAt(const QString &path);
static ServerModel::Properties readPropertiesAt(const QString &path, QString *problemOut);

namespace {

bool writableServer(const QString &id, QString *problem) {
    return ServerWriteGuard::acquire(id, problem);
}

/// 相对服务端目录、`/` 分隔的一条路径（判据层认的形状，见 `ServerModel::isInstalled()`）。
QString relPath(const QString &a, const QString &b, const QString &c = QString()) {
    QString path = a + QLatin1Char('/') + b;
    if (!c.isEmpty()) {
        path += QLatin1Char('/') + c;
    }
    return path;
}

/// 根目录下的文件名（**不含**子目录）。认 flavor、判"装好了没有"都用它。
QStringList rootFileNames(const QString &dir) {
    return QDir(dir).entryList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
}

using Flavor = ServerInstall::Flavor;

QString conventionalJar(Flavor flavor) {
    switch (flavor) {
    case Flavor::Fabric: return QStringLiteral("fabric-server-launch.jar");
    case Flavor::Quilt: return QStringLiteral("quilt-server-launch.jar");
    case Flavor::Spigot:
    case Flavor::Forge:
    case Flavor::NeoForge: return {};
    default: return QStringLiteral("server.jar");
    }
}

bool isOrdinaryJar(const QFileInfo &file) {
    return file.isFile() && !file.isSymLink() && !file.isJunction() &&
        file.suffix().compare(QLatin1String("jar"), Qt::CaseInsensitive) == 0 &&
        InstanceFiles::validateFileName(file.fileName()).isEmpty();
}

bool isOrdinaryFile(const QFileInfo &file) {
    return file.isFile() && !file.isSymLink() && !file.isJunction();
}

/// 读一份有上限的小文件。**先看大小再读** —— 免得把几百 MB 的东西读进内存才发现太大。
bool readSmallFile(const QString &path, qint64 limit, QByteArray *out) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    if (file.size() > limit) {
        return false;
    }
    *out = file.read(limit + 1);
    return file.error() == QFileDevice::NoError && out->size() <= limit;
}

/// 脚本正文怎么解码：逐行按 `ServerRun::decodeOutputLine()` 那套（整行是合法 UTF-8 且含宽字符
/// 按 UTF-8 解，其余按系统代码页解）—— 手写的中文脚本在中文 Windows 上多半是 GBK，两种会
/// 出现在同一份文件里。开头那个 BOM 摘掉。
QString decodeScriptText(const QByteArray &bytes) {
    QString text;
    const QList<QByteArray> lines = bytes.split('\n');
    for (const QByteArray &line : lines) {
        QByteArray raw = line;
        if (raw.endsWith('\r')) {
            raw.chop(1);
        }
        text += ServerRun::decodeOutputLine(raw);
        text += QLatin1Char('\n');
    }
    if (text.startsWith(QStringLiteral("\uFEFF"))) {
        text.remove(0, 1);
    }
    return text;
}

std::optional<QString> readLaunchArgFile(const QString &root, const QString &relative) {
    if (relative.isEmpty()) return std::nullopt;
    const QString path = QDir(root).absoluteFilePath(relative);
    QByteArray bytes;
    if (!RestoreJournal::ordinaryPath(root, path) || !isOrdinaryFile(QFileInfo(path)) ||
        !readSmallFile(path, ServerStartScript::kMaxArgFileChars, &bytes)) return std::nullopt;
    return decodeScriptText(bytes);
}

/// 扫启动脚本那一趟里盯着的文件（脚本自己、`@参数文件`、入口文件）—— 缓存命中要靠它们没变。
struct WatchedFile {
    QString path;
    qint64 size = -1;
    qint64 modified = -1;
    qint64 changed = -1;
};

WatchedFile watchFile(const QFileInfo &info) {
    return WatchedFile{info.absoluteFilePath(), info.size(),
                       info.lastModified().toMSecsSinceEpoch(),
                       info.metadataChangeTime().toMSecsSinceEpoch()};
}

bool watchedFileUnchanged(const WatchedFile &watched) {
    const QFileInfo info(watched.path);
    if (!isOrdinaryFile(info)) {
        return false;
    }
    const WatchedFile now = watchFile(info);
    return now.size == watched.size && now.modified == watched.modified && now.changed == watched.changed;
}

/// 启动脚本那一趟扫盘的结果。
struct ScriptScan {
    QString fileName;                  ///< 采用的那一份（空 = 没采用）
    QString problem;                   ///< 根目录有 `.bat` 却没采用时的原因（空 = 没有 `.bat`）
    ServerStartScript::Parsed parsed;  ///< 采用时的解析结果（`ok`）
};

struct ScriptCacheEntry {
    ScriptScan scan;
    QList<WatchedFile> watched;
};

/**
 * @brief 扫根目录里的 `.bat`，认得出来的**恰好一份**才采用。
 *
 * 认不出的（或者认得出来的有好几份）一律不采用，只把原因记下来 —— 启动命令退回「按目录里的
 * JAR 启动」那条老路。脚本只当数据读，不执行（见 `ServerStartScript.hpp` 的文件头）。
 */
ScriptScan scanStartScripts(const QString &dirPath) {
    ScriptScan result;
    if (QFileInfo(dirPath).isSymLink() || QFileInfo(dirPath).isJunction()) {
        return result;
    }
    const QDir dir(dirPath);
    QList<QFileInfo> candidates;
    for (const QFileInfo &file : dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Name)) {
        if (!isOrdinaryFile(file)) {
            continue;
        }
        if (file.suffix().compare(QLatin1String("bat"), Qt::CaseInsensitive) != 0) {
            continue;
        }
        if (!InstanceFiles::validateFileName(file.fileName()).isEmpty()) {
            continue;
        }
        candidates.append(file);
    }
    if (candidates.isEmpty()) {
        return result;
    }

    QString signature = dirPath;
    for (const QFileInfo &file : candidates) {
        signature += QStringLiteral("\n%1|%2|%3")
                         .arg(file.fileName())
                         .arg(file.size())
                         .arg(file.lastModified().toMSecsSinceEpoch());
    }
    static thread_local QCache<QString, ScriptCacheEntry> cache(128);
    if (const auto *known = cache.object(signature)) {
        bool fresh = true;
        for (const WatchedFile &watched : known->watched) {
            if (!watchedFileUnchanged(watched)) {
                fresh = false;
                break;
            }
        }
        if (fresh) {
            return known->scan;
        }
    }

    QList<WatchedFile> watched;
    QStringList adopted;
    QStringList problems;
    ScriptScan first;
    for (const QFileInfo &file : candidates) {
        ScriptScan scan;
        scan.fileName = file.fileName();
        QByteArray bytes;
        if (!readSmallFile(file.absoluteFilePath(), ServerStartScript::kMaxTextChars, &bytes)) {
            scan.parsed.problem = QCoreApplication::translate("ServerRegistry",
                                                             "无法读取，或体积超过 %1 个字符")
                                      .arg(ServerStartScript::kMaxTextChars);
        } else {
            watched.append(watchFile(file));
            const QString root = dirPath;
            const ServerStartScript::ArgFileReader reader =
                [root, &watched](const QString &relative) -> std::optional<QString> {
                const QFileInfo info(QDir(root).filePath(relative));
                auto content = readLaunchArgFile(root, relative);
                if (content) watched.append(watchFile(info));
                return content;
            };
            scan.parsed = ServerStartScript::parse(decodeScriptText(bytes), reader);
            if (scan.parsed.ok) {
                // 入口文件（`-jar` 的那个 jar）解析层读不到内容，存在与否在这里核对。
                for (const QString &relative : scan.parsed.entryFiles) {
                    const QFileInfo info(QDir(root).filePath(relative));
                    if (!RestoreJournal::ordinaryPath(root, info.absoluteFilePath()) ||
                        !isOrdinaryFile(info)) {
                        scan.parsed.ok = false;
                        scan.parsed.problem = QCoreApplication::translate(
                            "ServerRegistry", "脚本引用的入口文件不存在：%1").arg(relative);
                        break;
                    }
                    watched.append(watchFile(info));
                }
            }
        }
        if (scan.parsed.ok) {
            adopted.append(scan.fileName);
            if (adopted.size() == 1) {
                first = scan;
            }
        } else {
            problems.append(QCoreApplication::translate("ServerRegistry", "%1（%2）")
                                .arg(scan.fileName, scan.parsed.problem));
        }
    }

    if (adopted.size() == 1) {
        result = first;
    } else if (adopted.size() > 1) {
        result.problem = QCoreApplication::translate("ServerRegistry",
                                                    "根目录有多个可识别的启动脚本（%1），请只保留一个。")
                             .arg(adopted.join(QStringLiteral("、")));  // i18n-ignore
    } else if (problems.size() == 1) {
        result.problem = QCoreApplication::translate("ServerRegistry", "启动脚本未识别：%1")
                             .arg(problems.first());
    } else {
        result.problem = QCoreApplication::translate("ServerRegistry", "启动脚本未识别：%1")
                             .arg(problems.join(QStringLiteral("；")));  // i18n-ignore
    }

    // 未被采用的脚本可能只缺一个尚未下载的入口。下次补齐后必须重新判定歧义。
    if (result.parsed.ok && candidates.size() == 1)
        cache.insert(signature, new ScriptCacheEntry{result, watched});
    return result;
}

struct JarIdentity {
    std::optional<Flavor> flavor;
    QString gameVersion;
};

QByteArray unfoldedManifest(QByteArray manifest) {
    return manifest.replace("\r\n", "\n").replace('\r', '\n').replace("\n ", "");
}

QByteArray manifestMainClass(const QByteArray &manifest) {
    QByteArray mainClass;
    for (const auto &line : manifest.split('\n')) {
        if (line.isEmpty()) break;
        if (line.left(12).compare("Main-Class: ", Qt::CaseInsensitive) != 0) continue;
        if (!mainClass.isEmpty()) return {};
        mainClass = line.mid(12).trimmed();
    }
    return mainClass;
}

JarIdentity jarIdentity(const ZipUtil::ArchiveMetadata &metadata, const QString &name) {
    const auto manifest = unfoldedManifest(metadata.entries.value(QStringLiteral("META-INF/MANIFEST.MF")));
    const auto mainClass = manifestMainClass(manifest);
    const QByteArray versions = metadata.entries.value(QStringLiteral("META-INF/versions.list"));
    JarIdentity identity;
    if (mainClass == "net.minecraft.bundler.Main" || mainClass == "net.minecraft.server.Main" ||
        mainClass == "net.minecraft.server.MinecraftServer") {
        identity.flavor = Flavor::Vanilla;
    } else if (mainClass == "io.papermc.paperclip.Main" || mainClass == "io.papermc.paperclip.Paperclip" ||
               mainClass == "com.destroystokyo.paperclip.Paperclip") {
        identity.flavor = versions.toLower().contains("/purpur-") || name.startsWith(QLatin1String("purpur-"), Qt::CaseInsensitive)
            ? Flavor::Purpur : Flavor::Paper;
    } else if (mainClass == "org.bukkit.craftbukkit.Main" || mainClass == "org.bukkit.craftbukkit.bootstrap.Main") {
        identity.flavor = Flavor::Spigot;
    } else if (mainClass == "org.quiltmc.loader.impl.launch.server.QuiltServerLauncher" ||
               mainClass == "org.quiltmc.loader.launch.server.QuiltServerLauncher") {
        identity.flavor = Flavor::Quilt;
    } else if (mainClass == "net.fabricmc.installer.ServerLauncher" ||
               mainClass == "net.fabricmc.installer.server.ServerLauncher" ||
               mainClass == "net.fabricmc.loader.impl.launch.server.FabricServerLauncher" ||
               mainClass == "net.fabricmc.loader.launch.server.FabricServerLauncher") {
        identity.flavor = manifest.contains("org/quiltmc/quilt-loader/") ||
            name.startsWith(QLatin1String("quilt-"), Qt::CaseInsensitive) ? Flavor::Quilt : Flavor::Fabric;
    }

    const auto version = QString::fromLatin1(versions.split('\n').value(0).split('\t').value(1).trimmed());
    static const QRegularExpression validVersion(QStringLiteral(R"(\A[A-Za-z0-9][A-Za-z0-9._+-]{0,63}\z)"));
    if (validVersion.match(version).hasMatch()) identity.gameVersion = version;
    return identity;
}

bool sameJarFlavor(Flavor first, Flavor second) {
    return first == second || (first == Flavor::Paper && second == Flavor::Purpur) ||
           (first == Flavor::Purpur && second == Flavor::Paper);
}

/// Fabric / Quilt 的安装器服务端 JAR 把版本写在文件名里。没有 `.wtfml-server`
/// 的目录只能从名字补游戏版本和加载器版本；Java 选择要用游戏版本来查版本清单。
void inferLaunchJarVersions(Entry *entry, const QString &fileName) {
    QString stem = QFileInfo(fileName).completeBaseName();
    const QString lower = stem.toLower();
    QString prefix;
    if (lower.startsWith(QStringLiteral("fabric-server-mc.")))
        prefix = QStringLiteral("fabric-server-mc.");
    else if (lower.startsWith(QStringLiteral("quilt-server-mc.")))
        prefix = QStringLiteral("quilt-server-mc.");
    else
        return;
    const int loaderAt = lower.indexOf(QStringLiteral("-loader."), prefix.size());
    if (loaderAt < 0) return;
    if (entry->gameVersion.isEmpty())
        entry->gameVersion = stem.mid(prefix.size(), loaderAt - prefix.size());
    const int versionStart = loaderAt + int(QStringLiteral("-loader.").size());
    const int launcherAt = lower.indexOf(QStringLiteral("-launcher."), versionStart);
    if (entry->loaderVersion.isEmpty()) {
        entry->loaderVersion = launcherAt >= 0
            ? stem.mid(versionStart, launcherAt - versionStart)
            : stem.mid(versionStart);
    }
}

void resolveLaunchJar(Entry *entry, const ServerModel::Info &info) {
    const QDir dir(entry->dirPath);
    if (QFileInfo(entry->dirPath).isSymLink() || QFileInfo(entry->dirPath).isJunction()) return;

    QList<QFileInfo> jars;
    for (const auto &file : dir.entryInfoList(QDir::Files | QDir::NoSymLinks, QDir::Name)) {
        if (isOrdinaryJar(file)) jars.append(file);
    }
    const QString conventional = conventionalJar(entry->flavor);
    const bool conventionalExists =
        !conventional.isEmpty() && isOrdinaryJar(QFileInfo(dir.filePath(conventional)));
    // 只读目录名就能确定的入口不再打开 JAR：启动列表一次要扫几十个服务端，而一个
    // server.jar 可能有几十 MB。`server.jar` 只在没有别的根 JAR 时直接认，避免把
    // 同时存在的 fabric-server-launch.jar 认错。
    if (conventionalExists &&
        (entry->flavorKnown || conventional != QStringLiteral("server.jar") || jars.size() == 1)) {
        entry->launchJar = conventional;
        inferLaunchJarVersions(entry, conventional);
        return;
    }
    // 只有一个根 JAR 且名字像服务端入口时直接认；`installer.jar` 这类只有一个也不能当入口，
    // 仍走下面的清单检查（一个文件，代价很小）。
    const auto looksLikeServerJar = [](const QString &name) {
        const QString lower = name.toLower();
        return lower == QStringLiteral("server.jar") || lower.contains(QStringLiteral("server")) ||
               lower.startsWith(QStringLiteral("spigot-")) || lower.startsWith(QStringLiteral("paper")) ||
               lower.startsWith(QStringLiteral("purpur"));
    };
    if (jars.size() == 1 && looksLikeServerJar(jars.first().fileName())) {
        entry->launchJar = jars.first().fileName();
        inferLaunchJarVersions(entry, entry->launchJar);
        return;
    }
    if (jars.isEmpty()) return;

    struct LaunchChoice {
        QString jar;
        QString problem;
        std::optional<Flavor> flavor;
        QString gameVersion;
    };
    static thread_local QCache<QString, LaunchChoice> launchChoices(128);
    QString signature = entry->dirPath + QLatin1Char('\n') +
        (info.flavorKnown ? QString::number(int(info.flavor)) : QStringLiteral("-"));
    for (const auto &file : jars) {
        signature += QStringLiteral("\n%1|%2|%3").arg(file.fileName()).arg(file.size())
                         .arg(file.lastModified().toMSecsSinceEpoch());
    }
    if (const auto *known = launchChoices.object(signature)) {
        entry->launchJar = known->jar;
        entry->launchJarProblem = known->problem;
        if (!info.flavorKnown && known->flavor) entry->flavor = *known->flavor;
        if (entry->gameVersion.isEmpty()) entry->gameVersion = known->gameVersion;
        return;
    }

    static thread_local QCache<QString, JarIdentity> cache(256);
    const auto keyFor = [](const QFileInfo &file) {
        return QStringLiteral("%1\n%2\n%3\n%4").arg(file.absoluteFilePath())
            .arg(file.size()).arg(file.lastModified().toMSecsSinceEpoch())
            .arg(file.metadataChangeTime().toMSecsSinceEpoch());
    };
    QStringList unread;
    QHash<QString, JarIdentity> identities;
    for (const auto &file : jars) {
        const QString key = keyFor(file);
        if (const auto *known = cache.object(key)) identities.insert(key, *known);
        else unread.append(file.absoluteFilePath());
    }
    const auto cannotInspect = [&] {
        entry->launchJarProblem = QCoreApplication::translate("ServerRegistry", "未能检查目录中的所有 JAR，请只在根目录保留要启动的服务端 JAR。");
    };
    if (jars.size() > 32) {
        cannotInspect();
        return;
    }
    const auto manifest = QStringLiteral("META-INF/MANIFEST.MF");
    QString batchProblem;
    QElapsedTimer timer;
    timer.start();
    const auto metadata = ZipUtil::readMetadataBatch(unread, {manifest, QStringLiteral("META-INF/versions.list")},
        &batchProblem, [&] { return timer.elapsed() >= 3000; });
    if (timer.elapsed() >= 80) {
        qInfo().noquote() << QStringLiteral("server-jar-scan %1: %2 jars in %3 ms")
            .arg(QDir::toNativeSeparators(entry->dirPath))
            .arg(unread.size()).arg(timer.elapsed());
    }
    if (!batchProblem.isEmpty() || metadata.size() != unread.size()) {
        cannotInspect();
        return;
    }
    QList<QPair<QString, JarIdentity>> candidates;
    for (const auto &file : jars) {
        const QString key = keyFor(file);
        const QFileInfo current(file.absoluteFilePath());
        if (!isOrdinaryJar(current) || key != keyFor(current)) {
            cannotInspect();
            return;
        }
        const auto known = identities.constFind(key);
        const JarIdentity identity = known == identities.cend()
            ? jarIdentity(metadata.value(file.absoluteFilePath()), file.fileName()) : known.value();
        if (known == identities.cend()) cache.insert(key, new JarIdentity(identity));
        if (identity.flavor && (!info.flavorKnown || sameJarFlavor(info.flavor, *identity.flavor)))
            candidates.append({file.fileName(), identity});
    }
    // 模组加载器会把原版 JAR 作为依赖放在同一目录，识别到唯一加载器时优先使用其入口。
    if (!info.flavorKnown && std::any_of(candidates.cbegin(), candidates.cend(), [](const auto &candidate) {
        return candidate.second.flavor == Flavor::Fabric || candidate.second.flavor == Flavor::Quilt;
    })) {
        candidates.removeIf([](const auto &candidate) { return candidate.second.flavor == Flavor::Vanilla; });
    }
    if (candidates.size() > 1) {
        QStringList names;
        for (const auto &candidate : std::as_const(candidates)) names.append(candidate.first);
        entry->launchJarProblem = QCoreApplication::translate("ServerRegistry", "发现多个可能的服务端 JAR。请只在根目录保留要启动的文件：%1").arg(names.join(QStringLiteral(", ")));
        launchChoices.insert(signature, new LaunchChoice{{}, entry->launchJarProblem, std::nullopt, {}});
    } else if (!candidates.isEmpty()) {
        const auto &[name, identity] = candidates.first();
        entry->launchJar = name;
        if (!info.flavorKnown) entry->flavor = *identity.flavor;
        if (entry->gameVersion.isEmpty()) entry->gameVersion = identity.gameVersion;
        inferLaunchJarVersions(entry, entry->launchJar);
        launchChoices.insert(signature, new LaunchChoice{entry->launchJar, {}, entry->flavor,
                                                        entry->gameVersion});
    }
}

/**
 * @brief 扫出 Forge / NeoForge 那两张 `win_args.txt` 的**相对路径**。
 *
 * 只探两个**已知的**位置（安装器自己定的，见 `ServerInstall::planFor()` 里那段），
 * **不**去 walk 整个 `libraries/`：一个装好的 Forge 服务端的 libraries 底下有几千个文件，
 * 而这张参数文件的位置从第一个版本起就没变过。
 */
QStringList forgeArgsPaths(const QString &dir) {
    QStringList found;
    const QStringList probes{
        QStringLiteral("libraries/net/minecraftforge/forge"),
        QStringLiteral("libraries/net/neoforged/neoforge"),
    };
    for (const QString &probe : probes) {
        const QString probeDir = dir + QLatin1Char('/') + probe;
        const QStringList versions =
            QDir(probeDir).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &version : versions) {
            const QString relative = relPath(probe, version, QStringLiteral("win_args.txt"));
            const QString path = QDir(dir).absoluteFilePath(relative);
            if (isOrdinaryFile(QFileInfo(path)) && RestoreJournal::ordinaryPath(dir, path))
                found.append(relative);
        }
    }
    return found;
}

QString selectForgeArgs(const QStringList &paths, const ServerModel::Info &info,
                       const ServerStartScript::Parsed &parsed) {
    if (parsed.ok) {
        for (const QString &path : paths) {
            if (path.compare(parsed.entryArgFile, Qt::CaseInsensitive) == 0) return path;
        }
        return {};
    }
    QStringList available;
    for (const QString &path : paths) {
        const bool neo = path.startsWith(QLatin1String("libraries/net/neoforged/"));
        if (info.flavorKnown && ((info.flavor == Flavor::Forge && neo) ||
                                 (info.flavor == Flavor::NeoForge && !neo))) continue;
        available.append(path);
    }
    if (!info.loaderVersion.isEmpty()) {
        for (const QString &path : std::as_const(available)) {
            const QString loader = path.section(QLatin1Char('/'), -2, -2);
            if (loader == info.loaderVersion ||
                (!info.gameVersion.isEmpty() &&
                 loader == info.gameVersion + QLatin1Char('-') + info.loaderVersion)) return path;
        }
    }
    return available.size() == 1 ? available.first() : QString();
}

bool hasLaunchEntry(const QString &path) {
    const QDir dir(path);
    if (isOrdinaryJar(QFileInfo(dir.filePath(QStringLiteral("server.jar")))) ||
        (isOrdinaryFile(QFileInfo(dir.filePath(QStringLiteral("user_jvm_args.txt")))) &&
         !forgeArgsPaths(path).isEmpty()) || scanStartScripts(path).parsed.ok) return true;
    Entry candidate;
    candidate.dirPath = path;
    resolveLaunchJar(&candidate, {});
    return !candidate.launchJar.isEmpty() || !candidate.launchJarProblem.isEmpty();
}

/// 参数文件服务端的安装标记保留原有检查。
bool hasForgeLaunchFiles(const QStringList &rootFiles, const QStringList &forgeArgs, QString *missing) {
    if (forgeArgs.isEmpty()) {
        *missing = QStringLiteral("libraries/…/win_args.txt");
        return false;
    }
    if (!rootFiles.contains(QStringLiteral("user_jvm_args.txt"))) {
        *missing = QStringLiteral("user_jvm_args.txt");
        return false;
    }
    return true;
}

/// 把一条路径里的 `/` 都当分隔符，回它是不是"严格在根底下"（删目录前那道闸用的）。
bool isStrictlyInside(const QString &rootPath, const QString &candidate) {
    const QString root = QDir::cleanPath(rootPath);
    const QString path = QDir::cleanPath(candidate);
    return path.size() > root.size() && path.startsWith(root + QLatin1Char('/'));
}

}  // namespace

// ---------------------------------------------------------------------------
// 根与列表
// ---------------------------------------------------------------------------

QString rootDir() { return AppPaths::serversDir(); }

bool ensureRoot(QString *problemOut) {
    if (!DirectorySessionLock::acquire(AppPaths::minecraftDir(), problemOut)) return false;
    const QString root = rootDir();
    if (QDir(root).exists()) {
        return true;
    }
    if (QDir().mkpath(root)) {
        return true;
    }
    if (problemOut != nullptr) {
        *problemOut = QCoreApplication::translate("ServerRegistry", "无法创建服务端目录：%1").arg(QDir::toNativeSeparators(root));
    }
    return false;
}

QStringList serverIds() {
    const QString root = rootDir();
    if (!QDir(root).exists()) {
        return QStringList();
    }
    return QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
}

bool serverExists(const QString &serverId) {
    return !serverId.isEmpty() && QDir(AppPaths::serverDir(serverId)).exists();
}

static QString workingDirectoryAt(const QString &root) {
    const QFileInfo rootInfo(root);
    if (!rootInfo.isDir() || rootInfo.isSymLink() || rootInfo.isJunction() || hasLaunchEntry(root)) return root;

    static const QSet<QString> dataDirs{
        QStringLiteral("mods"), QStringLiteral("plugins"), QStringLiteral("libraries"),
        QStringLiteral("config"), QStringLiteral("logs"), QStringLiteral("world"),
        QStringLiteral("versions"), QStringLiteral("backups"), QStringLiteral("runtime")};
    QString nested;
    const auto children = QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const QFileInfo &child : children) {
        if (child.isJunction() || dataDirs.contains(child.fileName().toLower()) ||
            !InstanceFiles::validatePathSegment(child.fileName()).isEmpty()) continue;
        const QString path = child.absoluteFilePath();
        if (!hasLaunchEntry(path)) continue;
        if (!nested.isEmpty()) return root;
        nested = path;
    }
    return nested.isEmpty() ? root : nested;
}

QString workingDirectory(const QString &serverId) {
    return workingDirectoryAt(QDir(AppPaths::serverDir(serverId)).absolutePath());
}

/// Minecraft 退出后仍会留下文件。只查首字节是否被独占，既不争锁，也不把权限错误算成占用。
static bool worldLockHeld(const QDir &directory) {
    const QString config = directory.filePath(QStringLiteral("server.properties"));
    QByteArray bytes;
    if (!isOrdinaryFile(QFileInfo(config)) || !readSmallFile(config, 256 * 1024, &bytes)) return false;
    const auto properties = ServerModel::parseProperties(QString::fromUtf8(bytes));
    const QString name = properties.value(QStringLiteral("level-name"), QStringLiteral("world"));
    if (!InstanceFiles::validatePathSegment(name).isEmpty()) return false;
    const QFileInfo world(directory.filePath(name));
    if (!world.isDir() || world.isSymLink() || world.isJunction()) return false;
    const QString path = QDir(world.filePath()).filePath(QStringLiteral("session.lock"));
    if (!isOrdinaryFile(QFileInfo(path))) return false;
#ifdef Q_OS_WIN
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    const HANDLE file = CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    DWORD count = 0;
    char byte = 0;
    const bool locked = GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !ReadFile(file, &byte, 1, &count, nullptr) && GetLastError() == ERROR_LOCK_VIOLATION;
    CloseHandle(file);
    return locked;
#elif defined(Q_OS_LINUX)
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat info{};
    struct flock range{};
    range.l_type = F_RDLCK;
    range.l_whence = SEEK_SET;
    range.l_len = 1;
    const bool locked = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1 &&
        ::fcntl(fd, F_GETLK, &range) == 0 && range.l_type == F_WRLCK;
    ::close(fd);
    return locked;
#else
    return false;
#endif
}

bool worldLockedInDirectory(const QString &serverDirectory) {
    if (!QDir::isAbsolutePath(serverDirectory)) return false;
    const QDir root(serverDirectory);
    const QFileInfo entry(root.absolutePath());
    const QFileInfo parent(entry.absolutePath());
    if (!InstanceFiles::validatePathSegment(entry.fileName()).isEmpty() ||
        !entry.isDir() || entry.isSymLink() || entry.isJunction() || parent.isSymLink() || parent.isJunction())
        return false;
    // 大多数服务端没有活锁。只在找到冲突时才按启动规则核对目录，避免定时读取 JAR 和启动脚本。
    if (worldLockHeld(root)) return workingDirectoryAt(root.absolutePath()) == root.absolutePath();
    if (isOrdinaryFile(QFileInfo(root.filePath(QStringLiteral("server.jar"))))) return false;
    const auto children = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Unsorted);
    for (const auto &child : children) {
        if (child.isJunction() || !InstanceFiles::validatePathSegment(child.fileName()).isEmpty()) continue;
        if (worldLockHeld(QDir(child.absoluteFilePath())) &&
            workingDirectoryAt(root.absolutePath()) == child.absoluteFilePath()) return true;
    }
    return false;
}

bool worldLockedExternally(const QString &serverId) {
    return InstanceFiles::validatePathSegment(serverId).isEmpty() &&
           worldLockedInDirectory(AppPaths::serverDir(serverId));
}

// ---------------------------------------------------------------------------
// 扫一行 / 扫全部
// ---------------------------------------------------------------------------

Entry describe(const QString &serverId, QString *problemOut) {
    Entry entry;
    entry.serverId = serverId;
    entry.dirPath = workingDirectory(serverId);

    if (!QDir(entry.dirPath).exists()) {
        entry.name = serverId;
        entry.note = QCoreApplication::translate("ServerRegistry", "目录已不存在");
        if (problemOut != nullptr) {
            *problemOut = entry.note;
        }
        return entry;
    }

    const QString customIcon = QDir(entry.dirPath).filePath(QStringLiteral("icon.png"));
    if (QFileInfo::exists(customIcon)) entry.iconPath = customIcon;

    QStringList notes;

    // 1) 我们记的那一份（用户挑的档、版本、Java…）。
    QString metaProblem;
    const ServerModel::Info info = readMeta(serverId, &metaProblem);
    if (!metaProblem.isEmpty()) {
        notes.append(metaProblem);
    }
    entry.name = info.name.isEmpty() ? serverId : info.name;
    entry.gameVersion = info.gameVersion;
    entry.loaderVersion = info.loaderVersion;
    entry.buildId = info.buildId;

    // 2) 盘上现在有哪些文件（认 flavor 和判"装好了没有"都用它）。
    const QStringList rootFiles = rootFileNames(entry.dirPath);
    const QStringList forgeArgs = forgeArgsPaths(entry.dirPath);
    QStringList relPaths = rootFiles;
    relPaths += forgeArgs;

    entry.flavor = info.flavorKnown ? info.flavor : ServerModel::inferFlavorFromPaths(relPaths);
    entry.flavorKnown = info.flavorKnown;

    // 2.5) 根目录里那份启动脚本（认得出来的恰好一份才采用）。
    const ScriptScan scripts = scanStartScripts(entry.dirPath);
    entry.startScript = scripts.fileName;
    entry.startScriptProblem = scripts.problem;
    entry.startScriptArgs = scripts.parsed;
    entry.forgeArgsPath = selectForgeArgs(forgeArgs, info, scripts.parsed);
    if (!info.flavorKnown && !entry.forgeArgsPath.isEmpty()) {
        entry.flavor = entry.forgeArgsPath.startsWith(QLatin1String("libraries/net/neoforged/"))
            ? Flavor::NeoForge : Flavor::Forge;
    }

    QString missing;
    if (entry.flavor == Flavor::Forge || entry.flavor == Flavor::NeoForge) {
        entry.installed = hasForgeLaunchFiles(rootFiles, forgeArgs, &missing);
        if (entry.installed && entry.forgeArgsPath.isEmpty() && !scripts.parsed.ok) {
            entry.installed = false;
            entry.launchJarProblem = QCoreApplication::translate(
                "ServerRegistry", "发现多个 Forge 或 NeoForge 启动入口。请保留对应的启动脚本或指定加载器版本。");
        }
    } else {
        resolveLaunchJar(&entry, info);
        entry.installed = !entry.launchJar.isEmpty();
        if (entry.installed && entry.flavor == Flavor::Quilt) {
            const QString defaultBaseJar = QStringLiteral("server.jar");
            QString baseJar = defaultBaseJar;
            QFile config(QDir(entry.dirPath).filePath(QStringLiteral("quilt-server-launcher.properties")));
            if (config.open(QIODevice::ReadOnly) && config.size() <= 64 * 1024) {
                const auto properties = ServerModel::parseProperties(QString::fromUtf8(config.readAll()));
                baseJar = properties.value(QStringLiteral("serverJar"), baseJar);
            }
            const bool validBaseName = InstanceFiles::validateFileName(baseJar).isEmpty();
            entry.installed = validBaseName && isOrdinaryJar(QFileInfo(QDir(entry.dirPath).filePath(baseJar))) &&
                baseJar.compare(entry.launchJar, Qt::CaseInsensitive) != 0;
            if (!entry.installed) missing = validBaseName ? baseJar : defaultBaseJar;
        }
        if (!entry.installed && missing.isEmpty()) missing = conventionalJar(entry.flavor);
        if (!entry.installed && missing.isEmpty()) missing = QStringLiteral("spigot-*.jar");
    }

    if (scripts.parsed.ok) {
        // 脚本说了算：入口文件已经在扫描里核对过，根目录里那几个候选 JAR 的歧义也由它裁决。
        entry.launchJarProblem.clear();
        entry.installed = true;
        missing.clear();
        entry.launchJar = scripts.parsed.entryJar;
    }

    if (!info.flavorKnown) {
        notes.append(QCoreApplication::translate("ServerRegistry", "此类型由目录中的文件推断得出（%1），点击确认")
                         .arg(ServerInstall::flavorName(entry.flavor)));
    }
    if (scripts.parsed.ok) {
        notes.append(QCoreApplication::translate("ServerRegistry", "启动参数取自 %1").arg(scripts.fileName));
    } else if (!scripts.problem.isEmpty()) {
        notes.append(scripts.problem);
    }
    if (!entry.launchJarProblem.isEmpty()) {
        notes.append(entry.launchJarProblem);
    } else if (!entry.installed) {
        notes.append(QCoreApplication::translate("ServerRegistry", "安装不完整：缺少 %1").arg(missing));
    }

    // 4) 那两个配置文件（都是可选的，缺了不算毛病）。
    const QDir working(entry.dirPath);
    const auto props = readPropertiesAt(working.filePath(QStringLiteral("server.properties")), nullptr);
    entry.port = ServerModel::serverPortOf(props);
    entry.eulaAccepted = readEulaAt(working.filePath(QStringLiteral("eula.txt")));

    entry.note = notes.join(QCoreApplication::translate("ServerRegistry", "；"));
    if (problemOut != nullptr) {
        *problemOut = entry.note;
    }
    return entry;
}

QList<Entry> scanAll(QString *problemOut) {
    QList<Entry> entries;
    const QStringList ids = serverIds();
    QElapsedTimer timer;
    timer.start();
    for (const QString &id : ids) {
        entries.append(describe(id, nullptr));
    }
    if (timer.elapsed() >= 80) {
        qInfo().noquote() << QStringLiteral("server-list-scan: %1 servers in %2 ms")
            .arg(entries.size()).arg(timer.elapsed());
    }
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    return entries;
}

RuntimeVersion launchRuntimeVersion(const Entry &entry) {
    RuntimeVersion runtime{entry.gameVersion};
    if (!entry.installed) return runtime;
    const QDir root(entry.dirPath);
    if (QFileInfo(entry.dirPath).isSymLink() || QFileInfo(entry.dirPath).isJunction()) return runtime;
    const QString argsPath = entry.startScriptArgs.ok ? entry.startScriptArgs.entryArgFile
                                                      : entry.forgeArgsPath;
    if (const auto content = readLaunchArgFile(entry.dirPath, argsPath); content) {
        const auto arguments = ServerStartScript::detail::argFileTokens(*content) + entry.startScriptArgs.programArgs;
        static const QRegularExpression release(QStringLiteral(R"(\A[0-9]+\.[0-9]+(?:\.[0-9]+)?\z)"));
        for (int i = 0; i < arguments.size(); ++i) {
            const QString &arg = arguments.at(i);
            const QString version = arg == QLatin1String("--fml.mcVersion") ? arguments.value(i + 1) :
                (arg.startsWith(QLatin1String("--fml.mcVersion=")) ? arg.mid(16) : QString());
            if (release.match(version).hasMatch())
                return {version, GlobalJavaSettings::javaMajorForGameVersion(version)};
        }
    }
    if (entry.launchJar.isEmpty()) return runtime;
    QStringList names{entry.launchJar};
    if (entry.flavor == Flavor::Fabric || entry.flavor == Flavor::Quilt) {
        QString baseJar = QStringLiteral("server.jar");
        const QString configName = entry.flavor == Flavor::Quilt
            ? QStringLiteral("quilt-server-launcher.properties") : QStringLiteral("fabric-server-launcher.properties");
        QFile config(root.filePath(configName));
        if (config.open(QIODevice::ReadOnly) && config.size() <= 64 * 1024)
            baseJar = ServerModel::parseProperties(QString::fromUtf8(config.readAll())).value(QStringLiteral("serverJar"), baseJar);
        if (baseJar.compare(entry.launchJar, Qt::CaseInsensitive) != 0) names.append(baseJar);
    }
    QStringList paths;
    for (const auto &name : std::as_const(names)) {
        const QString path = root.absoluteFilePath(name);
        if (ServerStartScript::detail::relativePathIsSafe(name, false) &&
            RestoreJournal::ordinaryPath(entry.dirPath, path) && isOrdinaryJar(QFileInfo(path)))
            paths.append(path);
    }
    const QString versionEntry = QStringLiteral("version.json");
    const QString versionsList = QStringLiteral("META-INF/versions.list");
    const QString manifest = QStringLiteral("META-INF/MANIFEST.MF");
    QElapsedTimer timer;
    timer.start();
    const auto metadata = ZipUtil::readMetadataBatch(paths, {versionEntry, versionsList, manifest}, nullptr, [&] {
        return timer.elapsed() >= 3000;
    });
    static const QRegularExpression validVersion(QStringLiteral(R"(\A[A-Za-z0-9][A-Za-z0-9._+-]{0,63}\z)"));
    for (const auto &path : std::as_const(paths)) {
        const auto contents = metadata.value(path).entries;
        const auto json = QJsonDocument::fromJson(contents.value(versionEntry)).object();
        QString version = json.value(QStringLiteral("id")).toString();
        const QByteArray mainClass = manifestMainClass(unfoldedManifest(contents.value(manifest)));
        // GTNH 的现代 Java 启动器包装了 1.7.10，不能套用原版 1.7.10 的 Java 8 要求。
        if (mainClass == "me.eigenraven.lwjgl3ify.rfb.entry.ServerMain" &&
            isOrdinaryJar(QFileInfo(root.filePath(QStringLiteral("minecraft_server.1.7.10.jar"))))) {
            return {QStringLiteral("1.7.10"), 9, 21};
        }
        // CatServer 1.12.2 的打包 id 带自身构建号，上游建议用 Java 8 运行。
        if (version.startsWith(QLatin1String("1.12.2-CatServer")) &&
            mainClass == "catserver.server.CatServerLaunch" &&
            (runtime.gameVersion.isEmpty() || runtime.gameVersion == QLatin1String("1.12.2"))) {
            return {QStringLiteral("1.12.2"), 8};
        }
        if (version.isEmpty()) {
            version = QString::fromUtf8(contents.value(versionsList).split('\n').value(0).split('\t').value(1).trimmed());
        }
        if (!validVersion.match(version).hasMatch()) continue;
        if (!runtime.gameVersion.isEmpty() && runtime.gameVersion != version) continue;
        runtime.gameVersion = version;
        const int major = json.value(QStringLiteral("java_version")).toInt();
        if (major >= 8 && major <= 100) {
            runtime.javaMajor = major;
            break;
        }
    }
    return runtime;
}

ServerInstall::Plan jarLaunchPlan(const Entry &entry) {
    ServerInstall::Plan plan;
    if (entry.startScriptArgs.ok) {
        // 脚本说了算：脚本自己的 JVM 参数、入口、程序参数原样接上，启动器那几项插在
        // `launchJvmArgsIndex`（脚本 JVM 参数之后、入口之前）。缺 `nogui` 补一个 —— 启动器要
        // 拿它的 stdout / stdin，没有它服务端会开自己的窗口、把 `stop` 那句话吃掉。
        const ServerStartScript::Parsed &parsed = entry.startScriptArgs;
        plan.ok = true;
        plan.flavor = entry.flavor;
        plan.launchTokens = parsed.jvmTokens + parsed.entryTokens + parsed.programArgs;
        bool noGui = false;
        for (const QString &argument : parsed.programArgs) {
            if (argument.compare(QLatin1String("nogui"), Qt::CaseInsensitive) == 0
                || argument.compare(QLatin1String("--nogui"), Qt::CaseInsensitive) == 0) {
                noGui = true;
                break;
            }
        }
        if (!noGui) {
            plan.launchTokens.append(QStringLiteral("nogui"));
        }
        plan.launchJvmArgsIndex = parsed.jvmArgsIndex();
        plan.initialHeapBytes = parsed.initialHeapBytes;
        plan.maximumHeapBytes = parsed.maximumHeapBytes;
        plan.note = QCoreApplication::translate("ServerRegistry", "启动参数取自 %1").arg(entry.startScript);
        return plan;
    }
    if (!entry.installed || entry.launchJar.isEmpty()) {
        plan.problem = entry.launchJarProblem.isEmpty() ? entry.note : entry.launchJarProblem;
        return plan;
    }
    plan.ok = true;
    plan.flavor = entry.flavor;
    const QString jar = entry.launchJar.startsWith(QLatin1Char('@'))
        ? QStringLiteral("./") + entry.launchJar : entry.launchJar;
    plan.launchTokens = QStringList{QStringLiteral("-jar"), jar, QStringLiteral("nogui")};
    if (entry.flavor == Flavor::Fabric) {
        plan.firstLaunchNeedsNetwork = true;
        plan.note = QCoreApplication::translate("ServerInstall", "下载的是启动器而非服务端：首次运行会自动下载依赖库（需要联网），之后为纯本地运行");
    }
    return plan;
}

ServerInstall::Plan forgeArgsLaunchPlan(const Entry &entry) {
    ServerInstall::Plan plan;
    if (entry.forgeArgsPath.isEmpty()) {
        plan.problem = QCoreApplication::translate("ServerRegistry", "缺少 Forge / NeoForge 的参数文件，无法生成启动命令。");
        return plan;
    }
    // 没有脚本时也按同一套顺序处理两份参数文件，尤其是入口文件中的堆设置。
    Entry launch = entry;
    launch.startScriptArgs = ServerStartScript::parse(
        QStringLiteral("java @user_jvm_args.txt \"@%1\" nogui").arg(entry.forgeArgsPath),
        [&entry](const QString &relative) { return readLaunchArgFile(entry.dirPath, relative); });
    if (!launch.startScriptArgs.ok || launch.startScriptArgs.entryArgFile != entry.forgeArgsPath) {
        plan.problem = launch.startScriptArgs.problem.isEmpty()
            ? QCoreApplication::translate("ServerRegistry", "缺少 Forge / NeoForge 的参数文件，无法生成启动命令。")
            : launch.startScriptArgs.problem;
        return plan;
    }
    plan = jarLaunchPlan(launch);
    plan.note = QCoreApplication::translate("ServerRegistry", "没有安装记录，启动参数按目录中的参数文件生成。");
    return plan;
}

// ---------------------------------------------------------------------------
// 我们记的那一份
// ---------------------------------------------------------------------------

ServerModel::Info readMeta(const QString &serverId, QString *problemOut) {
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    const QString path = AppPaths::serverMetaPath(serverId);
    QFile file(path);
    if (!file.exists()) {
        return ServerModel::Info{};  // 没有这一份不是错误（用户从外面拖进来的就是这样）
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法读取 %1").arg(ServerModel::formatTag());
        }
        return ServerModel::Info{};
    }
    // 大小上限：`wtfml.meta` 那边是 16 MiB（`InstanceMetaFile::kSizeLimit`），这里一份
    // 服务端记录只有几格，4 MiB 已经宽得离谱。超过就当"读不懂"——**不要**先 readAll 再判：
    // 那正是"把几百 MB 的东西读进内存才发现太大"的形状。
    if (file.size() > 4 * 1024 * 1024) {
        file.close();
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "%1 体积异常，不像有效记录（%2 字节），"
                                                                        "已按无法读取处理")
                              .arg(ServerModel::formatTag())
                              .arg(file.size());
        }
        return ServerModel::Info{};
    }
    const QByteArray bytes = file.readAll();
    file.close();
    bool ok = false;
    const ServerModel::Info info = ServerModel::fromJson(bytes, &ok);
    if (!ok && problemOut != nullptr) {
        // "文件在、但读不懂"这件事**必须说出来**（别当成"这个服务端什么设置都没有"）——
        // 和 `UpdatePolicy::load()` 里那句同源。
        *problemOut = QCoreApplication::translate("ServerRegistry", "无法解析服务端记录（%1）。请重新安装，或修正记录文件后重试。")
                          .arg(ServerModel::formatTag());
    }
    return info;
}

bool writeMeta(const QString &serverId, const ServerModel::Info &info, QString *problemOut) {
    if (!ServerWriteGuard::acquireFile(serverId, AppPaths::serverMetaFileName(), problemOut)) return false;
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    const QString dir = AppPaths::serverDir(serverId);
    if (!QDir().mkpath(dir)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法创建服务端目录：%1")
                              .arg(QDir::toNativeSeparators(dir));
        }
        return false;
    }
    QSaveFile file(AppPaths::serverMetaPath(serverId));
    if (!file.open(QIODevice::WriteOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法写入 %1：%2")
                              .arg(ServerModel::formatTag(), file.errorString());
        }
        return false;
    }
    // 已知字段**盖在盘上那份上面**，不是照着结构体重建整份：`ServerModel::toJson()` 只写
    // 它认识的那几格，直接写回去会把「更新的启动器写的」「用户手写的」键一起抹掉
    // （`wtfml.meta` 那边早就改成"读—合并—写"了，这里对齐）。
    // 盘上那份读不懂时不当底：那种情况下写回去本来就是一次覆盖，而调用方（例如
    // `setRestartOnCrash`）会先拒绝；这里不额外拦，免得"修一份坏记录"也写不了。
    QJsonObject merged;
    {
        const QString path = AppPaths::serverMetaPath(serverId);
        QFile existing(path);
        if (!QFileInfo(path).isSymLink() && existing.exists() && existing.open(QIODevice::ReadOnly)) {
            // 4 MiB 足够一份记录；超了就是别的东西，不拿它当底。
            const QJsonObject object =
                QJsonDocument::fromJson(existing.read(4 * 1024 * 1024)).object();
            if (!object.isEmpty()) {
                merged = object;
            }
            existing.close();
        }
    }
    // **先清后盖**：模型自己拥有的键（`ownedMetaKeys()`）先删掉，再把这次要写的盖上去。
    // 少了"先清"这一步，"恢复默认值"就永远落不了盘 —— `toJson()` 对默认值是**省略**的，
    // 只盖不删时盘上那格旧值（例如 `restartOnCrash: true`）会一直活着，回读仍是旧值。
    // 不认识的那些键不在表里，照样原样留着。
    const QJsonObject known = QJsonDocument::fromJson(ServerModel::toJson(info)).object();
    for (const QString &key : ServerModel::ownedMetaKeys()) {
        merged.remove(key);
    }
    for (auto it = known.begin(); it != known.end(); ++it) {
        merged.insert(it.key(), it.value());
    }
    const QByteArray bytes = QJsonDocument(merged).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法保存 %1：%2")
                              .arg(ServerModel::formatTag(), file.errorString());
        }
        return false;
    }
    return true;
}

bool setRestartOnCrash(const QString &serverId, bool on, QString *problemOut) {
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    // 先看"读不读得懂"：不是"文件在不在"（不在 = 从外面拖进来的，照写）。
    QString readProblem;
    ServerModel::Info info = readMeta(serverId, &readProblem);
    if (!readProblem.isEmpty()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "%1。为保留原有记录，已取消写入。")
                              .arg(readProblem);
        }
        return false;
    }
    info.restartOnCrash = on;
    return writeMeta(serverId, info, problemOut);
}

// ---------------------------------------------------------------------------
// 建 / 删
// ---------------------------------------------------------------------------

QString sanitizeId(const QString &desired) {
    QString out;
    out.reserve(desired.size());
    for (const QChar c : desired) {
        if (c.unicode() < 0x20) {
            out.append(QLatin1Char('_'));
            continue;
        }
        // Windows 文件名里不许出现的那几个 + 路径分隔符。
        // 这个集合里**一个空格都不能有** —— 写成 `"< > : …"` 那种带空格的形式，空格本身
        // 也在这个集合里，症状是"服务端的名字里每一个空格都被换成下划线"（而用户真机上
        // 的名字就有带空格的，`Server1.20.2(modded)` 旁边那种）。
        if (QStringLiteral("<>:\"/\\|?*").contains(c)) {
            out.append(QLatin1Char('_'));
            continue;
        }
        out.append(c);
    }
    out = out.trimmed();
    // 首尾的点在 Windows 上会被吃掉（`Server.` 存下去叫 `Server`），自己也别留。
    while (out.endsWith(QLatin1Char('.')) || out.endsWith(QLatin1Char(' '))) {
        out.chop(1);
    }
    while (out.startsWith(QLatin1Char('.'))) {
        out.remove(0, 1);
    }
    // 保留名（Windows 的 CON / PRN / AUX / NUL / COM1… / LPT1…）—— 一个合法的服务端名字
    // 撞上它们基本不可能，但撞上了目录建不出来，不如现在就换掉。
    static const QStringList reserved{
        QStringLiteral("CON"),  QStringLiteral("PRN"),  QStringLiteral("AUX"),
        QStringLiteral("NUL"),  QStringLiteral("COM1"), QStringLiteral("COM2"),
        QStringLiteral("COM3"), QStringLiteral("COM4"), QStringLiteral("LPT1"),
        QStringLiteral("LPT2"), QStringLiteral("LPT3"),
    };
    if (reserved.contains(out, Qt::CaseInsensitive)) {
        out.prepend(QLatin1Char('_'));
    }
    return out;
}

QString uniqueServerId(const QString &desired) {
    if (desired.isEmpty()) {
        return QString();
    }
    if (!serverExists(desired)) {
        return desired;
    }
    for (int i = 2; i < 10000; ++i) {
        const QString candidate = QStringLiteral("%1-%2").arg(desired).arg(i);
        if (!serverExists(candidate)) {
            return candidate;
        }
    }
    return desired;  // 到这儿基本不可能（一万个同名）
}

QString defaultServerName(ServerInstall::Flavor flavor, const QString &gameVersion) {
    Q_UNUSED(flavor);
    if (gameVersion.isEmpty()) {
        return QStringLiteral("Server");
    }
    return QStringLiteral("Server%1").arg(gameVersion);
}

bool createServer(const QString &serverId, const ServerModel::Info &info, QString *problemOut) {
    if (!writableServer(serverId, problemOut)) return false;
    if (serverId.isEmpty()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "请输入服务端名称");
        }
        return false;
    }
    if (!ensureRoot(problemOut)) {
        return false;
    }
    ServerModel::Info toWrite = info;
    if (toWrite.serverId.isEmpty()) {
        toWrite.serverId = serverId;
    }
    return writeMeta(serverId, toWrite, problemOut);
}

bool removeServer(const QString &serverId, QString *problemOut) {
    if (!writableServer(serverId, problemOut)) return false;
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    // 闸一：id 不能空、不能带路径分隔符（也不能是 `.` / `..`）。
    if (serverId.isEmpty() || serverId.contains(QLatin1Char('/'))
        || serverId.contains(QLatin1Char('\\')) || serverId == QLatin1String(".")
        || serverId == QLatin1String("..")) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "该名称不能删除");
        }
        return false;
    }
    const QString dir = AppPaths::serverDir(serverId);
    if (!QDir(dir).exists()) {
        return true;  // 本来就不在 = 已经达成目的
    }
    // 闸二：解出来的路径必须**严格在根目录底下**（防止 `serverId` 里塞了 `..` 之类）。
    if (!isStrictlyInside(rootDir(), dir)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "此路径不在服务端目录内，未做修改");
        }
        return false;
    }
    // 进**回收站**（用户几个月的心血，点错一次得有地方捞回来）。服务端里的世界或内容
    // 目录可能是 junction；`moveToRecycleBin()` 只摘链接本身，绝不删除链接目标。
    QString recycleProblem;
    if (!moveToRecycleBin(dir, &recycleProblem)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法删除：%1\n%2")
                              .arg(QDir::toNativeSeparators(dir), recycleProblem);
        }
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 那两个配置文件
// ---------------------------------------------------------------------------

QString eulaPath(const QString &serverId) {
    return workingDirectory(serverId) + QStringLiteral("/eula.txt");
}

QString propertiesPath(const QString &serverId) {
    return workingDirectory(serverId) + QStringLiteral("/server.properties");
}

bool readEula(const QString &serverId) {
    return readEulaAt(eulaPath(serverId));
}

static bool readEulaAt(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;  // 文件不在 / 读不了 ⇒ 还没接受
    }
    const QString text = QString::fromUtf8(file.readAll());
    file.close();
    return ServerModel::eulaAccepted(text);
}

bool acceptEula(const QString &serverId, QString *problemOut) {
    const QString dir = workingDirectory(serverId);
    const QString name = QStringLiteral("eula.txt");
    if (!ServerWriteGuard::acquireFileInDirectory(serverId, dir, name, problemOut)) return false;
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    if (!QDir(dir).exists() && !QDir().mkpath(dir)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法创建服务端目录：%1")
                              .arg(QDir::toNativeSeparators(dir));
        }
        return false;
    }
    QSaveFile file(QDir(dir).filePath(name));
    if (!file.open(QIODevice::WriteOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法写入 eula.txt：%1")
                              .arg(file.errorString());
        }
        return false;
    }
    const auto bytes = ServerModel::eulaFileText(true).toUtf8();
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        if (problemOut) *problemOut = QCoreApplication::translate("ServerRegistry", "eula.txt 写入不完整，原文件未替换。");
        return false;
    }
    if (!file.commit()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法保存 eula.txt：%1").arg(file.errorString());
        }
        return false;
    }
    return true;
}

ServerModel::Properties readProperties(const QString &serverId, QString *problemOut) {
    return readPropertiesAt(propertiesPath(serverId), problemOut);
}

static ServerModel::Properties readPropertiesAt(const QString &path, QString *problemOut) {
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    QFile file(path);
    if (!file.exists()) {
        return ServerModel::Properties{};  // 还没跑过一次 = 还没这个文件，不是错误
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法读取 server.properties：%1")
                              .arg(file.errorString());
        }
        return ServerModel::Properties{};
    }
    // 按 UTF-8 解字节只是"文件本身怎么存"，**值的转义在 parseProperties() 里还原**
    // （`\uXXXX` / `\\` / `\t` 这些，见 ServerModel.hpp 的 escapePropertyText 那段）——
    // Minecraft 服务端按 Properties 那套读，值里的非 ASCII 早就被转义成 ASCII 了。
    const QString text = QString::fromUtf8(file.readAll());
    file.close();
    return ServerModel::parseProperties(text);
}

bool writeProperties(const QString &serverId, const ServerModel::Properties &properties,
                     QString *problemOut) {
    const QString dir = workingDirectory(serverId);
    const QString name = QStringLiteral("server.properties");
    if (!ServerWriteGuard::acquireFileInDirectory(serverId, dir, name, problemOut)) return false;
    if (problemOut != nullptr) {
        problemOut->clear();
    }
    if (!QDir(dir).exists() && !QDir().mkpath(dir)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法创建服务端目录：%1")
                              .arg(QDir::toNativeSeparators(dir));
        }
        return false;
    }
    QSaveFile file(QDir(dir).filePath(name));
    if (!file.open(QIODevice::WriteOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法写入 server.properties：%1")
                              .arg(file.errorString());
        }
        return false;
    }
    // UTF-8 是**文件容器**的编码（注释行里可能有中文，那部分原样保留）；键和值里的
    // 非 ASCII 由 `Properties::toString()` 转义成 `\uXXXX`，所以真正被游戏读的那部分全是
    // ASCII —— `Properties.load(InputStream)` 那层按 ISO-8859-1 解也不会有问题（R9）。
    const auto bytes = properties.toString().toUtf8();
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        if (problemOut) *problemOut = QCoreApplication::translate("ServerRegistry", "server.properties 写入不完整，原文件未替换。");
        return false;
    }
    if (!file.commit()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerRegistry", "无法保存 server.properties：%1").arg(file.errorString());
        }
        return false;
    }
    return true;
}

}  // namespace ServerRegistry


