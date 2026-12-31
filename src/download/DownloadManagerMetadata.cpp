/**
 * @file DownloadManagerMetadata.cpp
 * @brief 元数据这一层：版本清单 / version.json / 资源索引读成内存结构，再变成一串作业。
 *
 * 这里**不碰网络**：报告 "该下什么东西"（库、资源对象、客户端 jar），具体的请求、
 * 重试、限速留给 `DownloadManager.cpp`。搬出去之后，"读清单"与"发请求"各是一个翻译单元，
 * 解析坏掉时不用在一堆回复状态里找。
 */

#include "DownloadManager.hpp"
#include "../util/RegionPolicy.hpp"

#include "AssetNames.hpp"
#include "../launcher/LibraryRules.hpp"
#include "../util/AppPaths.hpp"
#include "../util/DownloadDiagnostics.hpp"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QSaveFile>

namespace {

bool usableVersionManifest(const QJsonDocument &json) {
    if (!json.isObject()) return false;
    const QJsonArray versions = json.object().value(QStringLiteral("versions")).toArray();
    if (versions.isEmpty()) return false;
    for (const QJsonValue &value : versions) {
        const QJsonObject entry = value.toObject();
        const QUrl url(entry.value(QStringLiteral("url")).toString());
        if (entry.value(QStringLiteral("id")).toString().isEmpty() ||
            entry.value(QStringLiteral("type")).toString().isEmpty() || !url.isValid() ||
            url.host().isEmpty() || (url.scheme() != QStringLiteral("http") &&
                                     url.scheme() != QStringLiteral("https"))) {
            return false;
        }
    }
    return true;
}

}

void DownloadManager::parseVersionManifest(const QJsonDocument &json) {
    availableVersions.clear();
    QJsonObject obj = json.object();
    QJsonArray versions = obj["versions"].toArray();
    for (const QJsonValue &value : versions) {
        QJsonObject vObj = value.toObject();
        MinecraftVersion version;
        version.id = vObj["id"].toString();
        version.type = vObj["type"].toString();
        version.url = vObj["url"].toString();
        if (RegionPolicy::blocksMirror(version.url)) continue;
        version.time = vObj["time"].toString();
        version.releaseTime = vObj["releaseTime"].toString();
        availableVersions.append(version);
    }
}

bool DownloadManager::loadVersionManifestCache() {
    QFile file(AppPaths::versionManifestCachePath());
    if (!file.open(QIODevice::ReadOnly) || file.size() > 8 * 1024 * 1024) return false;
    QJsonParseError error;
    const QJsonDocument json = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !usableVersionManifest(json)) return false;
    parseVersionManifest(json);
    return !availableVersions.isEmpty();
}

void DownloadManager::saveVersionManifestCache(const QJsonDocument &json) const {
    if (!m_versionManifestUrlOverride.isEmpty()) return;
    if (!usableVersionManifest(json)) return;
    const QString path = AppPaths::versionManifestCachePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return;
    const QByteArray bytes = json.toJson(QJsonDocument::Compact);
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        qWarning() << "Failed to save version manifest cache:" << path;
    }
}

void DownloadManager::parseVersionJson(const QJsonDocument &json) {
    currentVersionJson = json.object();
}

QList<Library> DownloadManager::extractLibraries(const QJsonObject &versionJson) {
    QList<Library> libraries;
    QJsonArray libs = versionJson["libraries"].toArray();
    for (const QJsonValue &value : libs) {
        QJsonObject libObj = value.toObject();

        if (!LibraryRules::libraryAllowed(libObj)) {
            continue;
        }

        // NOTE: 1.12.2 里有 2 个库完全没有 artifact（只有 classifiers），
        // 不能拿空 url 和 "dir/" 这样的空 path 去发起下载，否则会产生幽灵请求。
        //
        // 解析（含 maven 风格的库）在 LibraryRules::artifactFor() —— 启动时拼 classpath
        // 用的是同一个函数，两处的语义不会各自漂移。
        //
        // NOTE: 这里用 valid()（要**有下载地址**）是对的，和 classpath 那边的 hasPath() 不是
        // 一回事：OptiFine 那两个库没有地址、盘上本来就有，它们不该出现在下载列表里
        // —— 拿 hasPath() 当判据会造出两条 url 为空的幽灵请求。
        const LibraryRules::Artifact artifact = LibraryRules::artifactFor(libObj);
        if (artifact.valid()) {
            Library lib;
            lib.name = libObj["name"].toString();
            lib.url = artifact.url;
            lib.sha1 = artifact.sha1;
            lib.size = artifact.size;
            lib.path = artifact.path;
            libraries.append(lib);
        }

        // 旧格式（1.18.2 及以下）的 natives：classifier 是独立 jar，需要下载后解压。
        // 1.19+ 没有 natives 字段（classifier 写在 name 里走 artifact 分支），
        // 这里直接返回空。
        const LibraryRules::NativeClassifier classifier = LibraryRules::nativeClassifier(libObj);
        if (classifier.valid()) {
            Library native;
            native.name = libObj["name"].toString() + QLatin1Char(':') +
                          QStringLiteral("natives");
            native.url = classifier.url;
            native.sha1 = classifier.sha1;
            native.path = classifier.path;
            native.isNative = true;
            native.extractExclude = classifier.excludes;
            libraries.append(native);
        }
    }
    return libraries;
}

AssetIndex DownloadManager::extractAssetIndex(const QJsonObject &versionJson) {
    AssetIndex index;
    QJsonObject assetIndex = versionJson["assetIndex"].toObject();
    index.id = assetIndex["id"].toString();
    index.sha1 = assetIndex["sha1"].toString();
    index.size = assetIndex["size"].toVariant().toLongLong();
    index.url = assetIndex["url"].toString();
    index.totalSize = assetIndex["totalSize"].toVariant().toLongLong();
    return index;
}

void DownloadManager::downloadLibraries(const QList<Library> &libraries, const QString &basePath) {
    for (const Library &lib : libraries) {
        const QString destPath = basePath + "/" + lib.path;
        if (lib.path.isEmpty()) {
            continue;
        }
        QDir().mkpath(QFileInfo(destPath).absolutePath());
        // 空 url 交给 downloadFile 记一笔失败：这种库缺了游戏必然起不来，
        // 静默跳过会让"下载完成"变成谎话。
        // 这里经 endpoint() 过一道把地址落到当前下载源上（换算规则只写一份）。
        // 第三个参数是那条**官方**地址：镜像上取不回来时按它再试一次。Forge 那几个
        // maven 也认得了（见 mirrorUrl()），认不出来的才会原样返回。
        downloadFile(endpoint(lib.url), destPath, lib.sha1, lib.size, VerifyMode::SizeAndSha1,
                     lib.url);
    }
}

QJsonObject DownloadManager::parseAssetIndex(const QByteArray &bytes, QString *problemOut) {
    QJsonParseError error;
    const auto json = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError) {
        if (problemOut) *problemOut = QStringLiteral("Asset index is not valid JSON: %1").arg(error.errorString());
        return {};
    }

    auto objects = json.object().value(QStringLiteral("objects")).toObject();
    for (auto it = objects.begin(); it != objects.end();) {
        const auto hash = it.value().toObject().value(QStringLiteral("hash")).toString();
        if (AssetNames::isSha1Hex(hash)) {
            ++it;
        } else {
            qWarning() << "Invalid hash for asset" << it.key() << ":" << hash;
            it = objects.erase(it);
        }
    }
    if (objects.isEmpty() && problemOut) *problemOut = QStringLiteral("Asset index contains no usable objects");
    return objects;
}

void DownloadManager::scheduleAssetObjects(const QJsonObject &objects) {
    const QString objectsPath = AppPaths::assetsDir() + QStringLiteral("/objects");
    for (const auto &asset : objects) {
        const auto hash = asset.toObject().value(QStringLiteral("hash")).toString();
        QString subfolder = hash.left(2);
        QString assetPath = objectsPath + "/" + subfolder + "/" + hash;

        // 官方地址先拼出来：它既是"换成镜像之前的那条地址"，也是镜像取不回来时的备用
        // 地址（这 5000 多个对象里总会有一小撮落在慢节点上，见 m_officialFallbacks）。
        // 换算规则只写一份，就在 mirrorUrl() 里 —— 两边的路径形状不一样（镜像多了
        // /assets 前缀）。
        const QString officialAssetUrl =
            QStringLiteral("https://resources.download.minecraft.net/") + subfolder +
            QStringLiteral("/") + hash;
        const QString assetUrl = endpoint(officialAssetUrl);
        QDir().mkpath(QFileInfo(assetPath).absolutePath());
        // 文件名就是 SHA1，所以只看存在性和已知大小：assets 目录已经 3 GB 出头，
        // 每次点下载都把 5000 多个对象重新哈希一遍会让界面卡死好几秒。
        const qint64 expectedSize = asset.toObject().value(QStringLiteral("size")).toInteger(-1);
        scheduleFile(assetUrl, assetPath, hash, expectedSize, VerifyMode::ExistsOnly, officialAssetUrl);
    }
}

void DownloadManager::downloadClientJar(const QString &versionId, const QString &url,
                                        const QString &destinationPath, const QString &expectedSha1,
                                        qint64 expectedSize) {
    const QString effectiveUrl = mirrorPreferred() ? mirrorClientJarUrl(versionId) : url;
    // 第三个参数是官方那条地址（镜像那条是**按版本号拼**出来的，形状完全不一样，
    // 没法由它反推回去）。几十 MB 的 jar 要是取到一半超时，退一步比整批重来划算。
    const QString alternate = !RegionPolicy::restricted() && !m_useMirror && !expectedSha1.isEmpty()
                                  ? mirrorClientJarUrl(versionId) : url;
    downloadFile(effectiveUrl, destinationPath, expectedSha1, expectedSize,
                 VerifyMode::SizeAndSha1, alternate);
}
