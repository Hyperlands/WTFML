/**
 * @file BridgeMod.cpp
 * @brief WTFML Bridge 模组：清单解析与存取、jar 在盘上的位置、拼启动参数（见 .hpp）。
 */

#include "BridgeMod.hpp"

#include "util/AppPaths.hpp"
#include "util/SecretProtector.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QRegularExpression>
#include <QSaveFile>

namespace {

/// 发版件（GitHub Release）的根。清单在 `latest/download/` 下，jar 在 `download/v<版本>/` 下。
/// 换成别的宿主只动这一处；验证工程用 `setReleaseBaseOverride()` 指到本机假服务器。
constexpr char kReleaseBase[] = "https://github.com/Hyperlands/WTFML-Bridge/releases";

QString &releaseBaseOverride() {
    static QString base;
    return base;
}

QString releaseBase() {
    const QString override = releaseBaseOverride();
    return override.isEmpty() ? QString::fromLatin1(kReleaseBase) : override;
}

/// 一个路径段：非空、首字符是字母或数字，其余是字母、数字与 `._+-`。
///
/// 版本号、制品名这几样都要拼进地址和盘上的目录名，带 `/`、`\`、`..` 的一律不要 ——
/// 清单是从网络上下来的，写盘之前必须先过这一道。
bool isPathSegment(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral("^[0-9A-Za-z][0-9A-Za-z._+-]*$"));
    return !text.isEmpty() && pattern.match(text).hasMatch();
}

/// 64 位十六进制。
bool isSha256(const QString &text) {
    if (text.size() != 64) return false;
    for (const QChar c : text) {
        const ushort code = c.unicode();
        const bool hex = (code >= '0' && code <= '9') || (code >= 'a' && code <= 'f') ||
                         (code >= 'A' && code <= 'F');
        if (!hex) return false;
    }
    return true;
}

/// 清单里的键：`<加载器>-<Minecraft 版本>`。加载器那一段只收小写字母与数字。
bool isValidManifestKey(const QString &key) {
    const int dash = key.indexOf(QLatin1Char('-'));
    if (dash <= 0 || dash == key.size() - 1) return false;
    static const QRegularExpression loaderPattern(QStringLiteral("^[a-z][a-z0-9]*$"));
    return loaderPattern.match(key.left(dash)).hasMatch() && isPathSegment(key.mid(dash + 1));
}

/// 清单里的文件名要匹配 `wtfml-bridge-<键>-<模组版本>.jar`，模组版本那一段也要像个路径段。
/// 键与版本号不同的那一条（比如把 1.20.1 的 jar 记在 1.21.1 名下）就在这里被挡下。
bool nameMatchesKey(const QString &key, const QString &name) {
    const QString prefix = QStringLiteral("wtfml-bridge-") + key + QLatin1Char('-');
    if (!name.startsWith(prefix) || !name.endsWith(QLatin1String(".jar"))) return false;
    const QString modVersion = name.mid(prefix.size(), name.size() - prefix.size() - 4);
    return isPathSegment(modVersion);
}

/// 制品在 Maven 目录里的落点：`<根>/wtfml/<制品>/<哈希前 8 位>/<制品>-<哈希>.jar`。
QString mavenJarPath(const QString &artifact, const QString &hash) {
    return BridgeMod::mavenRoot() + QStringLiteral("/wtfml/") + artifact + QLatin1Char('/') + hash +
           QLatin1Char('/') + artifact + QLatin1Char('-') + hash + QStringLiteral(".jar");
}

/// 一次读出来的文件连同它的大小与 SHA-256（小写十六进制）。读不动就回 false。
bool readFileWithHash(const QString &path, QByteArray *bytes, QString *sha256) {
    const QFileInfo info(path);
    if (!info.isFile() || info.isSymLink() || info.size() > BridgeMod::kMaxJarBytes) return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    *bytes = file.read(BridgeMod::kMaxJarBytes + 1);
    if (bytes->isEmpty() || bytes->size() > BridgeMod::kMaxJarBytes ||
        !file.atEnd() || file.error() != QFileDevice::NoError) return false;
    file.close();
    if (sha256 != nullptr) {
        *sha256 = QString::fromLatin1(QCryptographicHash::hash(*bytes, QCryptographicHash::Sha256).toHex());
    }
    return true;
}

// 目录中的短哈希只用于 Maven 寻址。离线时用当前用户保存的完整校验记录核对制品。
const QByteArray kReceiptMagic = QByteArrayLiteral("WTFML-BRIDGE-1\n");
QByteArray receiptData(const QString &name, const QString &digest) {
    return QByteArrayLiteral("bridge:") + name.toUtf8() + ':' + digest.toLatin1();
}

bool matchesReceipt(const QString &path, const QString &name, const QString &digest) {
    QFile file(path + QStringLiteral(".verified"));
    if (QFileInfo(file).isSymLink() || !file.open(QIODevice::ReadOnly) || file.size() > 8192) return false;
    return SecretProtector::unprotect(file.read(8192), kReceiptMagic) == receiptData(name, digest);
}

bool saveReceipt(const QString &path, const QString &name, const QString &digest) {
    if (matchesReceipt(path, name, digest)) return true;
    if (QFileInfo(path + QStringLiteral(".verified")).isSymLink()) return false;
    const QByteArray record = SecretProtector::protect(receiptData(name, digest), kReceiptMagic);
    QSaveFile file(path + QStringLiteral(".verified"));
    return !record.isEmpty() && file.open(QIODevice::WriteOnly) &&
           file.write(record) == record.size() && file.commit();
}

/// 主类在参数表里的下标：`-cp <classpath>`（或 `-classpath`）后面那一个。JVM 参数要排在主类
/// 之前才被 JVM 当成选项。找不到 `-cp` 就退回第一个不带 `-` 的参数，再没有就放末尾。
int mainClassIndex(const QStringList &arguments) {
    for (int i = 0; i + 2 < arguments.size(); ++i) {
        if (arguments.at(i) == QLatin1String("-cp") ||
            arguments.at(i) == QLatin1String("-classpath")) {
            return i + 2;
        }
    }
    for (int i = 0; i < arguments.size(); ++i) {
        if (!arguments.at(i).startsWith(QLatin1Char('-'))) return i;
    }
    return int(arguments.size());
}

/// 给 `-Dname=值` 这一类参数接上 @p value：参数表里已有同名参数就并进最后那一条（同名参数
/// 只有最后一条生效），用 `;` 分隔；一条都没有就插在主类之前。
void appendJvmProperty(QStringList *arguments, const QString &prefix, const QString &value) {
    for (int i = arguments->size() - 1; i >= 0; --i) {
        if (!arguments->at(i).startsWith(prefix)) continue;
        QString &current = (*arguments)[i];
        if (current.size() > prefix.size()) current += QDir::listSeparator();
        current += value;
        return;
    }
    arguments->insert(mainClassIndex(*arguments), prefix + value);
}

/// 给 `--flag 值` 这一类参数接上 @p value：已有同名参数就并进最后那一条，用 `,` 分隔；
/// 一条都没有就追加在参数表末尾（游戏参数的位置）。
void appendValueFlag(QStringList *arguments, const QString &flag, const QString &value) {
    for (int i = arguments->size() - 2; i >= 0; --i) {
        if (arguments->at(i) != flag) continue;
        QString &current = (*arguments)[i + 1];
        if (!current.isEmpty()) current += QLatin1Char(',');
        current += value;
        return;
    }
    arguments->append(flag);
    arguments->append(value);
}

}  // namespace

bool BridgeMod::File::isValid() const {
    return name.endsWith(QLatin1String(".jar")) && isSha256(sha256) && size >= 1 && size <= kMaxJarBytes;
}

QString BridgeMod::jarLoader(const QString &loaderKey) {
    const QString key = loaderKey.trimmed().toLower();
    if (key == QLatin1String("fabric") || key == QLatin1String("fabric-loader")) {
        return QStringLiteral("fabric");
    }
    // Quilt 用 Fabric 的 jar（`fabric.addMods` 在 Quilt 上无效，参数名在下面分开）。
    if (key == QLatin1String("quilt") || key == QLatin1String("quilt-loader")) {
        return QStringLiteral("fabric");
    }
    if (key == QLatin1String("forge")) return QStringLiteral("forge");
    if (key == QLatin1String("neoforge")) return QStringLiteral("neoforge");
    return {};
}

QString BridgeMod::manifestKey(const QString &loaderKey, const QString &minecraftVersion) {
    const QString loader = jarLoader(loaderKey);
    const QString version = minecraftVersion.trimmed();
    if (loader.isEmpty() || !isPathSegment(version)) return {};
    return loader + QLatin1Char('-') + version;
}

QString BridgeMod::artifactName(const QString &loaderKey, const QString &minecraftVersion) {
    const QString key = manifestKey(loaderKey, minecraftVersion);
    return key.isEmpty() ? QString() : QStringLiteral("wtfml-bridge-") + key;
}

BridgeMod::Manifest BridgeMod::parseManifest(const QByteArray &payload, QString *problem) {
    // NOTE: 这里的句子只进日志（`BridgeModFetcher` 打一行，英文、不翻译）；给用户看的原因只有
    // 那边那五句短的 —— Qt 的英文原文和这些长句都不该出现在提示里。
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return Manifest();
    };
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return fail(QStringLiteral("manifest is not a JSON object"));
    }
    const QJsonObject object = document.object();
    const QJsonValue protocol = object.value(QStringLiteral("protocol"));
    if (!protocol.isDouble() || protocol.toDouble() != double(kProtocol)) {
        return fail(QStringLiteral("manifest protocol is not %1").arg(kProtocol));
    }
    Manifest manifest;
    manifest.protocol = kProtocol;
    manifest.version = object.value(QStringLiteral("version")).toString().trimmed();
    if (manifest.version.isEmpty()) {
        return fail(QStringLiteral("manifest has no version"));
    }
    if (!isPathSegment(manifest.version)) {
        return fail(QStringLiteral("invalid manifest version: %1").arg(manifest.version));
    }
    const QJsonValue files = object.value(QStringLiteral("files"));
    if (!files.isObject()) {
        return fail(QStringLiteral("manifest has no files"));
    }
    const QJsonObject entries = files.toObject();
    if (entries.isEmpty()) {
        return fail(QStringLiteral("manifest files is empty"));
    }
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const QString key = it.key();
        if (!isValidManifestKey(key)) {
            return fail(QStringLiteral("invalid manifest key: %1").arg(key));
        }
        const QJsonObject entry = it.value().toObject();
        File file;
        file.name = entry.value(QStringLiteral("name")).toString().trimmed();
        file.sha256 = entry.value(QStringLiteral("sha256")).toString().trimmed().toLower();
        const QJsonValue size = entry.value(QStringLiteral("size"));
        const double rawSize = size.toDouble(-1);
        if (!nameMatchesKey(key, file.name)) {
            return fail(QStringLiteral("file name does not match key %1: %2").arg(key, file.name));
        }
        if (!isSha256(file.sha256)) {
            return fail(QStringLiteral("sha256 is not 64 hex characters: %1").arg(key));
        }
        // JSON 数字都是双精度：带小数、越界都算不合格（一个 jar 只有几十 KB）。
        if (!size.isDouble() || rawSize != double(qint64(rawSize)) || qint64(rawSize) < 1 ||
            qint64(rawSize) > kMaxJarBytes) {
            return fail(QStringLiteral("size out of range: %1").arg(key));
        }
        file.size = qint64(rawSize);
        manifest.files.insert(key, file);
    }
    return manifest;
}

QString BridgeMod::manifestUrl() {
    return releaseBase() + QStringLiteral("/latest/download/index.json");
}

QString BridgeMod::jarUrl(const QString &modVersion, const QString &fileName) {
    const QString version = modVersion.trimmed();
    if (!isPathSegment(version) || !fileName.endsWith(QLatin1String(".jar")) ||
        !isPathSegment(QString(fileName).remove(QLatin1String(".jar")))) {
        return {};
    }
    return releaseBase() + QStringLiteral("/download/v") + version + QLatin1Char('/') + fileName;
}

void BridgeMod::setReleaseBaseOverride(const QString &base) {
    // 只给验证工程用：清单与 jar 的地址要能指到一台本机假服务器，测试才不连外网。
    releaseBaseOverride() = base.trimmed();
}

QString BridgeMod::mavenRoot() {
    return AppPaths::localDataRoot() + QStringLiteral("/bridge-mod");
}

QString BridgeMod::manifestPath() {
    return mavenRoot() + QStringLiteral("/index.json");
}

BridgeMod::Manifest BridgeMod::loadManifest(QString *problem) {
    QFile file(manifestPath());
    if (!file.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QStringLiteral("no manifest on disk: %1").arg(file.errorString());
        }
        return {};
    }
    const QByteArray payload = file.read(kMaxJarBytes + 1);
    file.close();
    const QString digest = QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
    if (payload.size() > kMaxJarBytes || !matchesReceipt(manifestPath(), QStringLiteral("index.json"), digest)) {
        if (problem) *problem = QStringLiteral("missing or invalid manifest receipt");
        return {};
    }
    return parseManifest(payload, problem);
}

bool BridgeMod::saveManifest(const QByteArray &payload, QString *problem) {
    // 先判再写：不合格的清单一个字节都不落到盘上，盘上那份旧的留着用。
    if (!parseManifest(payload, problem).isValid()) return false;
    const QString directory = mavenRoot();
    if (!QDir().mkpath(directory)) {
        if (problem != nullptr) {
            *problem = QStringLiteral("cannot create mod directory: %1")
                           .arg(QDir::toNativeSeparators(directory));
        }
        return false;
    }
    QSaveFile file(manifestPath());
    if (!file.open(QIODevice::WriteOnly)) {
        if (problem != nullptr) {
            *problem = QStringLiteral("cannot write manifest: %1").arg(file.errorString());
        }
        return false;
    }
    const QString digest = QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex());
    if (file.write(payload) != payload.size() || !file.commit() ||
        !saveReceipt(manifestPath(), QStringLiteral("index.json"), digest)) {
        if (problem != nullptr) {
            *problem = QStringLiteral("writing manifest failed: %1").arg(file.errorString());
        }
        return false;
    }
    return true;
}

bool BridgeMod::installedInMods(const QString &modsDir) {
    if (modsDir.isEmpty()) return false;
    const QDir dir(modsDir);
    if (!dir.exists()) return false;
    // `*.jar` 匹配不到禁用的那一份（盘上是 `X.jar.disabled`）—— 那正是"没启用"的意思。
    return !dir.entryList({QStringLiteral("wtfml-bridge-*.jar")}, QDir::Files).isEmpty();
}

QString BridgeMod::installedJar(const QString &artifact, const File &file) {
    if (!isPathSegment(artifact) || !file.isValid()) return {};
    const QString path = mavenJarPath(artifact, file.sha256.left(8));
    QByteArray bytes;
    QString digest;
    if (!readFileWithHash(path, &bytes, &digest)) return {};
    // 盘上那份要真的对得上：大小一致还不够，哈希也要一样（同一个哈希目录里可能躺着一份写坏的文件）。
    if (qint64(bytes.size()) != file.size || digest != file.sha256) return {};
    // 旧缓存经可信清单核对后补齐记录，供下次离线回退。写不了仍可使用本次已核验的文件。
    saveReceipt(path, artifact, digest);
    return QDir::toNativeSeparators(path);
}

QString BridgeMod::latestJar(const QString &artifact) {
    if (!isPathSegment(artifact)) return {};
    const QDir root(mavenRoot() + QStringLiteral("/wtfml/") + artifact);
    if (!root.exists()) return {};
    QString best;
    qint64 bestStamped = -1;
    for (const QFileInfo &version : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (version.isSymLink() || version.isJunction()) continue;
        const QString hash = version.fileName();
        const QString jarPath = version.absoluteFilePath() + QLatin1Char('/') + artifact +
                                QLatin1Char('-') + hash + QStringLiteral(".jar");
        if (!QFileInfo(jarPath).isFile()) continue;
        // 目录名就是当初算出来的哈希前 8 位：内容对不上的是写坏的那一份，跳过 —— 拿坏的
        // 去启动比没有模组更难查。
        QByteArray bytes;
        QString digest;
        if (!readFileWithHash(jarPath, &bytes, &digest)) continue;
        if (digest.left(8) != hash || !matchesReceipt(jarPath, artifact, digest)) continue;
        const qint64 stamped = QFileInfo(jarPath).lastModified().toMSecsSinceEpoch();
        if (stamped > bestStamped) {
            bestStamped = stamped;
            best = jarPath;
        }
    }
    return best.isEmpty() ? QString() : QDir::toNativeSeparators(best);
}

QString BridgeMod::placeJar(const QString &artifact, const QByteArray &bytes, const QString &sha256,
                            QString *problem) {
    const auto fail = [problem](const QString &message) {
        if (problem != nullptr) *problem = message;
        return QString();
    };
    if (!isPathSegment(artifact)) {
        return fail(QStringLiteral("invalid artifact name: %1").arg(artifact));
    }
    const QString normalized = sha256.trimmed().toLower();
    if (!isSha256(normalized)) {
        return fail(QStringLiteral("invalid sha256"));
    }
    if (bytes.isEmpty() || bytes.size() > kMaxJarBytes ||
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != normalized.toLatin1()) {
        return fail(QStringLiteral("invalid jar size or digest"));
    }
    const QString hash = normalized.left(8);
    const QString targetPath = mavenJarPath(artifact, hash);
    if (QFileInfo(targetPath).isSymLink()) return fail(QStringLiteral("jar is a link"));
    const auto verifiedPath = [&] {
        if (!saveReceipt(targetPath, artifact, normalized)) return fail(QStringLiteral("cannot save jar receipt"));
        return QDir::toNativeSeparators(targetPath);
    };
    // 已存在、大小一致**并且内容哈希相同**才不重写（加载器还可能正读着它）。只比大小的话，
    // 盘上那一份坏了而大小没变时会被当成"已在盘上"，每次重下、每次拿坏的去启动。
    if (QFileInfo(targetPath).exists() && QFileInfo(targetPath).size() == bytes.size()) {
        QByteArray existing;
        QString existingDigest;
        if (readFileWithHash(targetPath, &existing, &existingDigest) && existingDigest == normalized) {
            return verifiedPath();
        }
    }
    const QString directory = mavenRoot() + QStringLiteral("/wtfml/") + artifact + QLatin1Char('/') + hash;
    if (!QDir().mkpath(directory)) {
        return fail(QStringLiteral("cannot create mod directory: %1")
                        .arg(QDir::toNativeSeparators(directory)));
    }
    // 先写临时文件再改名：写一半失败不会留半份 jar 给加载器。
    QSaveFile file(targetPath);
    if (!file.open(QIODevice::WriteOnly)) {
        return fail(QStringLiteral("cannot write jar: %1").arg(file.errorString()));
    }
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        return fail(QStringLiteral("writing jar failed: %1").arg(file.errorString()));
    }
    return verifiedPath();
}

QStringList BridgeMod::applyArguments(const QStringList &arguments, const QString &loaderKey,
                                      const QString &jarPath) {
    if (jarPath.isEmpty()) return arguments;
    const QString key = loaderKey.trimmed().toLower();
    const QString path = QDir::toNativeSeparators(jarPath);
    QStringList out = arguments;
    if (key == QLatin1String("fabric") || key == QLatin1String("fabric-loader")) {
        appendJvmProperty(&out, QStringLiteral("-Dfabric.addMods="), path);
        return out;
    }
    if (key == QLatin1String("quilt") || key == QLatin1String("quilt-loader")) {
        appendJvmProperty(&out, QStringLiteral("-Dloader.addMods="), path);
        return out;
    }
    if (key != QLatin1String("forge") && key != QLatin1String("neoforge")) return arguments;
    // Forge 1.20.1 / NeoForge 1.21.1：`--fml.mavenRoots <根> --fml.mods wtfml:<名>:<哈希>`，后者
    // 里的版本号就是 Maven 目录里那一层（= 内容哈希前 8 位）。
    const QFileInfo jarInfo(path);
    const QString versionDir = jarInfo.absolutePath();            // <根>/wtfml/<名>/<版本>
    const QString version = QFileInfo(versionDir).fileName();
    const QString artifactDir = QFileInfo(versionDir).absolutePath();  // <根>/wtfml/<名>
    const QString artifact = QFileInfo(artifactDir).fileName();
    const QString root = QFileInfo(QFileInfo(artifactDir).absolutePath()).absolutePath();  // <根>
    appendValueFlag(&out, QStringLiteral("--fml.mavenRoots"), QDir::toNativeSeparators(root));
    appendValueFlag(&out, QStringLiteral("--fml.mods"),
                    QStringLiteral("wtfml:%1:%2").arg(artifact, version));
    return out;
}
