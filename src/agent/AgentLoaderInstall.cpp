/**
 * @file AgentLoaderInstall.cpp
 * @brief 加载器安装的定向记录（见 .hpp）。
 */

#include "AgentLoaderInstall.hpp"

#include "AgentPaths.hpp"

#include "launcher/LibraryRules.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/InstanceMetaFile.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

namespace {

QString recordDir(const QString &id) {
    return AgentLoaderInstall::installsRoot() + QLatin1Char('/') + id;
}

QString manifestPath(const QString &id) {
    return recordDir(id) + QStringLiteral("/manifest.json");
}

bool writeFileAtomic(const QString &path, const QByteArray &bytes, QString *problem) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall", "写入失败：%1")
                           .arg(file.errorString());
        }
        return false;
    }
    return true;
}

/// 库在 `libraries/` 下的相对路径：只认 json 里**写明**的那两处
/// （`downloads.artifact.path` 与顶层 `path`），不拿 maven 坐标去推。
///
/// 不推的理由：坐标推出来的路径对 natives 容器（`org.lwjgl:lwjgl:3.3.3:natives-windows`）
/// 会指向一个本机可能根本不存在的 classifier 包，拿它当“缺库”会把一次装好的安装判成失败，
/// 接着还会把目录当半成品清掉。
QString declaredLibraryPath(const QJsonObject &library) {
    const QString artifactPath = library.value(QStringLiteral("downloads"))
                                     .toObject()
                                     .value(QStringLiteral("artifact"))
                                     .toObject()
                                     .value(QStringLiteral("path"))
                                     .toString();
    if (!artifactPath.isEmpty()) {
        return LibraryRules::libraryRelativePathIsSafe(artifactPath) ? artifactPath : QString();
    }
    const QString declared = library.value(QStringLiteral("path")).toString();
    if (!declared.isEmpty()) {
        return LibraryRules::libraryRelativePathIsSafe(declared) ? declared : QString();
    }
    return QString();
}

/// 加载器种类对应的 maven artifact 名（空 = 不按坐标认）。
QString loaderArtifactFor(const QString &kind) {
    const QString key = kind.trimmed().toLower();
    if (key.contains(QLatin1String("neoforge"))) return QStringLiteral("neoforge");
    if (key.contains(QLatin1String("quilt"))) return QStringLiteral("quilt-loader");
    if (key.contains(QLatin1String("forge"))) return QStringLiteral("forge");
    if (key.contains(QLatin1String("fabric"))) return QStringLiteral("fabric-loader");
    return QString();
}

/// `libraries` 里有没有声明这个加载器的那个坐标（`group:artifact:version`）。
bool declaresLoaderCoordinate(const QJsonArray &libraries, const QString &kind,
                              const QString &version) {
    const QString artifact = loaderArtifactFor(kind);
    if (artifact.isEmpty()) return false;
    const QString wanted = version.trimmed();
    for (const QJsonValue &value : libraries) {
        const QString name = value.toObject().value(QStringLiteral("name")).toString();
        const QStringList parts = name.split(QLatin1Char(':'), Qt::SkipEmptyParts);
        if (parts.size() < 3 || parts.at(1).compare(artifact, Qt::CaseInsensitive) != 0) continue;
        if (wanted.isEmpty() || parts.at(2) == wanted) return true;
    }
    return false;
}

}  // namespace

namespace AgentLoaderInstall {

QString installsRoot() { return AgentPaths::transactionsDir() + QStringLiteral("/installs"); }

QJsonObject Record::toJson() const {
    return QJsonObject{{QStringLiteral("schema"), 1},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("instanceId"), instanceId},
                       {QStringLiteral("sessionId"), sessionId},
                       {QStringLiteral("loaderKind"), loaderKind},
                       {QStringLiteral("loaderVersion"), loaderVersion},
                       {QStringLiteral("minecraftVersion"), minecraftVersion},
                       {QStringLiteral("targetVersionId"), targetVersionId},
                       {QStringLiteral("stagingDir"), stagingDir},
                       {QStringLiteral("files"), files},
                       {QStringLiteral("state"), state},
                       {QStringLiteral("note"), note},
                       {QStringLiteral("createdAt"), createdAt.toString(Qt::ISODate)}};
}

Record Record::fromJson(const QJsonObject &object) {
    Record record;
    record.id = object.value(QStringLiteral("id")).toString();
    record.instanceId = object.value(QStringLiteral("instanceId")).toString();
    record.sessionId = object.value(QStringLiteral("sessionId")).toString();
    record.loaderKind = object.value(QStringLiteral("loaderKind")).toString();
    record.loaderVersion = object.value(QStringLiteral("loaderVersion")).toString();
    record.minecraftVersion = object.value(QStringLiteral("minecraftVersion")).toString();
    record.targetVersionId = object.value(QStringLiteral("targetVersionId")).toString();
    record.stagingDir = object.value(QStringLiteral("stagingDir")).toString();
    record.files = object.value(QStringLiteral("files")).toArray();
    record.state = object.value(QStringLiteral("state")).toString();
    record.note = object.value(QStringLiteral("note")).toString();
    record.createdAt =
        QDateTime::fromString(object.value(QStringLiteral("createdAt")).toString(), Qt::ISODate);
    return record;
}

bool prepare(const QString &instanceId, const QString &loaderKind, const QString &loaderVersion,
             const QString &minecraftVersion, const QString &targetVersionId,
             const QStringList &plannedFiles, Record *recordOut, QString *problem,
             const QString &sessionId) {
    if (loaderKind.trimmed().isEmpty() || loaderVersion.trimmed().isEmpty() ||
        minecraftVersion.trimmed().isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall",
                                                   "加载器种类、版本或 Minecraft 版本为空。");
        }
        return false;
    }
    Record record;
    record.id = QStringLiteral("install-") +
                QUuid::createUuid().toString(QUuid::WithoutBraces);
    record.instanceId = instanceId;
    record.sessionId = sessionId;
    record.loaderKind = loaderKind.trimmed().toLower();
    record.loaderVersion = loaderVersion.trimmed();
    record.minecraftVersion = minecraftVersion.trimmed();
    record.targetVersionId = targetVersionId;
    record.state = QStringLiteral("prepared");
    record.createdAt = QDateTime::currentDateTimeUtc();
    for (const QString &relative : plannedFiles) {
        if (relative.trimmed().isEmpty()) continue;
        // 相对路径只记形状，不记绝对路径：这份记录会被测试与报告读。
        record.files.append(QJsonObject{{QStringLiteral("path"), relative.trimmed()}});
    }
    if (!QDir().mkpath(recordDir(record.id))) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall", "无法创建安装记录目录。");
        }
        return false;
    }
    const QByteArray manifest =
        QJsonDocument(record.toJson()).toJson(QJsonDocument::Indented);
    if (!writeFileAtomic(manifestPath(record.id), manifest, problem)) return false;
    // 回读核对：记录落稳之后才允许开始下载。
    QFile check(manifestPath(record.id));
    if (!check.open(QIODevice::ReadOnly) ||
        QJsonDocument::fromJson(check.readAll()).object().value(QStringLiteral("id")).toString() !=
            record.id) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall",
                                                   "安装记录回读失败，已中止（未开始下载）。");
        }
        QDir(recordDir(record.id)).removeRecursively();
        return false;
    }
    if (recordOut != nullptr) *recordOut = record;
    return true;
}

Record load(const QString &recordId) {
    if (recordId.isEmpty()) return {};
    QFile file(manifestPath(recordId));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return Record::fromJson(QJsonDocument::fromJson(file.readAll()).object());
}

bool writeRecord(const Record &record, QString *problem) {
    return writeFileAtomic(manifestPath(record.id),
                           QJsonDocument(record.toJson()).toJson(QJsonDocument::Indented), problem);
}

bool setStaging(const QString &recordId, const QString &stagingDir, QString *problem) {
    Record record = load(recordId);
    if (record.id.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall", "找不到这条安装记录。");
        }
        return false;
    }
    record.stagingDir = stagingDir;
    record.state = QStringLiteral("installing");
    return writeRecord(record, problem);
}

bool setState(const QString &recordId, const QString &state, const QString &note,
              QString *problem) {
    Record record = load(recordId);
    if (record.id.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLoaderInstall", "找不到这条安装记录。");
        }
        return false;
    }
    record.state = state;
    record.note = note.left(500);
    return writeRecord(record, problem);
}

bool verifyInstalled(const Record &record, QString *problem, bool *flatJsonOut) {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return false;
    };
    if (flatJsonOut != nullptr) *flatJsonOut = false;
    const QString id = record.targetVersionId;
    if (id.isEmpty()) {
        return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                "缺少已安装版本的 ID，无法核对。"));
    }
    const QString dir = AppPaths::versionDir(id);
    if (!QFileInfo(dir).isDir()) return fail(QCoreApplication::translate(
                                         "AgentLoaderInstall", "版本目录不存在：%1").arg(id));
    const QString jsonPath = AppPaths::versionJsonPath(id);
    QFile file(jsonPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                "版本 json 不存在：%1").arg(id));
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                "版本 json 无法解析：%1").arg(id));
    }
    const QJsonObject object = document.object();
    const QString jsonId = object.value(QStringLiteral("id")).toString();
    if (!jsonId.isEmpty() && jsonId != id) {
        return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                "版本 JSON 中的 ID（%1）与目录名（%2）不一致。")
                        .arg(jsonId, id));
    }
    // 两种合法形态：`inheritsFrom` 在 = 继承型薄壳 json；不在 = **扁平自包含目录**
    // （WTFML 自己的安装器装出来的就是这一种：自带客户端 JAR、完整 libraries 与 mainClass）。
    // 以前把后者一律判成“坏了”，于是装完就报 integrity_failure、并把装好的目录当半成品清掉。
    const bool flat = object.value(QStringLiteral("inheritsFrom")).toString().isEmpty();
    if (flatJsonOut != nullptr) *flatJsonOut = flat;
    const QJsonArray libraries = object.value(QStringLiteral("libraries")).toArray();
    if (flat) {
        if (object.value(QStringLiteral("mainClass")).toString().trimmed().isEmpty()) {
            return fail(QCoreApplication::translate(
                "AgentLoaderInstall",
                "扁平版本目录 %1 的 json 没有 mainClass：装出来的不是能启动的完整版本。")
                .arg(id));
        }
        if (libraries.isEmpty()) {
            return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                    "扁平版本目录 %1 的 json 没有 libraries。")
                            .arg(id));
        }
        const QString clientVersion = object.value(QStringLiteral("clientVersion")).toString().trimmed();
        if (clientVersion.isEmpty()) {
            return fail(QCoreApplication::translate(
                "AgentLoaderInstall", "扁平版本目录 %1 的 json 没有 clientVersion。").arg(id));
        }
        const QString wantedGame = record.minecraftVersion.trimmed();
        if (!wantedGame.isEmpty() && clientVersion != wantedGame) {
            return fail(QCoreApplication::translate(
                            "AgentLoaderInstall",
                            "扁平版本目录 %1 的 clientVersion 是 %2，与要装的 Minecraft %3 不一致。")
                            .arg(id, clientVersion, wantedGame));
        }
        const QFileInfo clientJar(AppPaths::versionJarPath(id));
        if (!clientJar.isFile() || clientJar.size() <= 0) {
            return fail(QCoreApplication::translate(
                            "AgentLoaderInstall", "扁平版本目录 %1 里没有客户端 JAR（%2）。")
                            .arg(id, clientJar.fileName()));
        }
        // 加载器本身要在 libraries 里：否则这份目录根本不是“装了加载器”的那一个。
        const QString kind = record.loaderKind.trimmed();
        const QString loaderVersion = record.loaderVersion.trimmed();
        bool loaderDeclared = declaresLoaderCoordinate(libraries, kind, loaderVersion);
        if (!loaderDeclared && !kind.isEmpty()) {
            // Forge / NeoForge 的坐标带前缀（`1.20.1-47.4.10`），对不上时以安装器自己写的
            // `wtfml.meta` 为准 —— 那两格才是“这个目录装的是哪个加载器”的权威记录。
            const QJsonObject metaObject = InstanceMetaFile::read(AppPaths::versionMetaPath(id));
            const QString metaName = metaObject.value(QStringLiteral("loaderName")).toString();
            const QString metaVersion = metaObject.value(QStringLiteral("loaderVersion")).toString();
            loaderDeclared = !metaName.isEmpty() &&
                             metaName.compare(kind, Qt::CaseInsensitive) == 0 &&
                             (loaderVersion.isEmpty() ||
                              metaVersion.compare(loaderVersion, Qt::CaseInsensitive) == 0);
        }
        if (!loaderDeclared) {
            const QString kindLabel = kind.isEmpty()
                                          ? QCoreApplication::translate("AgentLoaderInstall", "加载器")
                                          : kind;
            return fail(QCoreApplication::translate(
                            "AgentLoaderInstall",
                            "扁平版本目录 %1 的 libraries 里找不到 %2 %3 的坐标。")
                            .arg(id, kindLabel, loaderVersion));
        }
    }
    // 库文件：json 里声明了路径的那些，落地目录里必须有一份。缺哪个就点名，
    // 让下一次定向恢复知道该补什么。`rules` 不允许当前平台的库（别的系统的）不查。
    QStringList missing;
    for (const QJsonValue &value : libraries) {
        const QJsonObject library = value.toObject();
        if (!LibraryRules::libraryAllowed(library)) continue;
        const QString relative = declaredLibraryPath(library);
        if (relative.isEmpty()) continue;
        if (!QFileInfo::exists(AppPaths::libraryDir() + QLatin1Char('/') + relative)) {
            missing.append(relative);
            if (missing.size() >= 8) break;
        }
    }
    if (!missing.isEmpty()) {
        return fail(QCoreApplication::translate("AgentLoaderInstall",
                                                "缺少 %1 个库文件：%2")
                        .arg(missing.size())
                        .arg(missing.join(QStringLiteral(", "))));
    }
    return true;
}

Record latestForTarget(const QString &targetVersionId) {
    QDir root(installsRoot());
    if (!root.exists() || targetVersionId.isEmpty()) return {};
    const QFileInfoList dirs = root.entryInfoList({QStringLiteral("install-*")},
                                                  QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time);
    for (const QFileInfo &dir : dirs) {
        const Record record = load(dir.fileName());
        if (record.targetVersionId != targetVersionId) continue;
        if (record.state == QLatin1String("prepared") ||
            record.state == QLatin1String("installing") ||
            record.state == QLatin1String("failed")) {
            return record;
        }
    }
    return {};
}

QJsonObject info(const QString &recordId) {
    const Record record = load(recordId);
    if (record.id.isEmpty()) return {};
    return QJsonObject{{QStringLiteral("recordId"), record.id},
                       {QStringLiteral("loaderKind"), record.loaderKind},
                       {QStringLiteral("loaderVersion"), record.loaderVersion},
                       {QStringLiteral("minecraftVersion"), record.minecraftVersion},
                       {QStringLiteral("targetVersionId"), record.targetVersionId},
                       {QStringLiteral("state"), record.state},
                       {QStringLiteral("fileCount"), int(record.files.size())}};
}

bool detectLoader(const QJsonObject &versionJson, QString *kindOut, QString *versionOut) {
    // artifact 段 → 种类键。顺序无所谓：四个名字互不为前缀，精确比。
    static const QList<QPair<QString, QString>> known{
        {QStringLiteral("fabric-loader"), QStringLiteral("fabric")},
        {QStringLiteral("quilt-loader"), QStringLiteral("quilt")},
        {QStringLiteral("neoforge"), QStringLiteral("neoforge")},
        {QStringLiteral("forge"), QStringLiteral("forge")}};
    for (const QJsonValue &value : versionJson.value(QStringLiteral("libraries")).toArray()) {
        const QString name = value.toObject().value(QStringLiteral("name")).toString();
        const QStringList parts = name.split(QLatin1Char(':'), Qt::SkipEmptyParts);
        if (parts.size() < 3) continue;
        for (const auto &entry : known) {
            if (parts.at(1).compare(entry.first, Qt::CaseInsensitive) != 0) continue;
            if (kindOut != nullptr) *kindOut = entry.second;
            if (versionOut != nullptr) *versionOut = parts.at(2);
            return true;
        }
    }
    return false;
}

bool discardHalfInstalled(const QString &targetVersionId, QString *removedOut) {
    if (targetVersionId.isEmpty() ||
        !InstanceFiles::validatePathSegment(targetVersionId).isEmpty()) {
        return false;  // 不合法的一个路径段：不是目录名，不当成“自己建的”。
    }
    const QString dir = AppPaths::versionDir(targetVersionId);
    const QFileInfo directory(dir);
    if (!directory.isDir() || directory.isSymLink() || directory.isJunction()) return false;
    const QFileInfo metadata(AppPaths::versionJsonPath(targetVersionId));
    if (!metadata.isFile() || metadata.isSymLink()) return false;
    QFile json(metadata.filePath());
    if (!json.open(QIODevice::ReadOnly)) return false;
    const QJsonObject object = QJsonDocument::fromJson(json.readAll()).object();
    json.close();
    // 身份只看 json 的 `id`：扁平目录（没有 `inheritsFrom`）正是本程序安装器装出来的形状，
    // 以前因为这一格把它拒了，于是装坏的目录清不掉、下一次安装撞到残缺目录。
    if (object.value(QStringLiteral("id")).toString() != targetVersionId) return false;
    // 但**玩家已经在用的实例目录一律不碰**：有下面任何一个子目录就说明它不是刚装出来的
    // 加载器目录（调用方只保证“安装前目录不存在”，这一条再挡一道自己人误判）。
    for (const QString &marker : {QStringLiteral("mods"), QStringLiteral("saves"),
                                  QStringLiteral("config"), QStringLiteral("logs"),
                                  QStringLiteral("crash-reports")}) {
        if (QFileInfo::exists(dir + QLatin1Char('/') + marker)) return false;
    }
    if (!QDir(dir).removeRecursively()) return false;
    if (removedOut != nullptr) *removedOut = targetVersionId;
    return true;
}

}  // namespace AgentLoaderInstall
