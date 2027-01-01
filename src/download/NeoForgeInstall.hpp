/**
 * @file NeoForgeInstall.hpp
 * @brief 从两份安装清单列出客户端离线安装的输入，处理器生成的文件留在工作区。
 */
#pragma once

#include "AssetNames.hpp"
#include "LoaderMeta.hpp"
#include "launcher/LibraryRules.hpp"

#include <QJsonArray>
#include <QMap>
#include <QUrl>

namespace NeoForgeInstall {

/// 只替换固定的 Maven releases 入口，保持文件坐标。摘要请求不允许重定向到其他主机。
inline QString cdnUrl(const QUrl &origin) {
    if (!origin.isValid() || origin.scheme() != QLatin1String("https") ||
        origin.host() != QLatin1String("maven.neoforged.net") || origin.port() != -1 ||
        !origin.userInfo().isEmpty() || origin.hasQuery() || origin.hasFragment()) return {};
    const QString path = origin.path(QUrl::FullyEncoded);
    if (!path.startsWith(QLatin1String("/releases/")) ||
        !LibraryRules::libraryRelativePathIsSafe(path.mid(10))) return {};
    return QStringLiteral("https://neoforged.forgecdn.net") + path;
}

struct Inputs {
    QMap<QString, LibraryRules::Artifact> libraries;
    LibraryRules::Artifact mappings;
    QString patched;
    bool valid = false;
};

inline bool trustedFile(const LibraryRules::Artifact &file) {
    return file.size > 0 && AssetNames::isSha1Hex(file.sha1);
}

inline QString artifactPath(const QString &coordinate) {
    if (coordinate.count(u':') < 2 || coordinate.count(u':') > 3 ||
        coordinate.count(u'@') > 1 || coordinate.endsWith(u':')) return {};
    const QString path = LibraryRules::mavenPathForName(coordinate);
    return LibraryRules::libraryRelativePathIsSafe(path) ? path : QString();
}

inline QString mappingPath(const QString &game) {
    return QStringLiteral("maven/minecraft/") + game + QStringLiteral("/client_mappings.txt");
}

inline Inputs inputs(const QJsonObject &install, const QJsonObject &launch, const QJsonObject &vanilla,
                     const QString &game, const QString &loaderId) {
    if (!LoaderMeta::isSafeVersionId(game) || install.value("minecraft").toString() != game ||
        !LoaderMeta::checkInstallerResult(launch, game, loaderId).ok() ||
        !install.value("processors").isArray()) return {};

    Inputs result;
    const QString patched = install.value("data").toObject().value("PATCHED").toObject()
                                .value("client").toString();
    if (patched.startsWith(u'[') && patched.endsWith(u']'))
        result.patched = artifactPath(patched.mid(1, patched.size() - 2));
    if (!result.patched.endsWith(QLatin1String(".jar"))) return {};

    // LegacyInstaller 按两张表准备库，含处理器 classpath，不按游戏的启动规则筛选。
    for (const auto &profile : {install, launch}) {
        if (!profile.value("libraries").isArray()) return {};
        for (const auto &item : profile.value("libraries").toArray()) {
            const auto lib = item.toObject();
            const auto raw = lib.value("downloads").toObject().value("artifact").toObject();
            if (raw.value("url").toString().isEmpty()) continue;
            const auto file = LibraryRules::artifactFor(lib);
            if (!file.valid() || !trustedFile(file) ||
                file.path != raw.value("path").toString() ||
                file.path != artifactPath(lib.value("name").toString()) ||
                file.path.compare(result.patched, Qt::CaseInsensitive) == 0 ||
                (file.url != LoaderMeta::neoForgeMavenRoot() + file.path &&
                 file.url != QStringLiteral("https://libraries.minecraft.net/") + file.path &&
                 file.url != LoaderMeta::forgeMavenRoot() + file.path)) return {};
            const QString key = file.path.toCaseFolded();
            const auto prev = result.libraries.constFind(key);
            if (prev != result.libraries.cend() &&
                (prev->path != file.path || prev->size != file.size ||
                 prev->sha1.compare(file.sha1, Qt::CaseInsensitive) != 0)) return {};
            result.libraries.insert(key, file);
        }
    }

    // DOWNLOAD_MOJMAPS 本身会联网。仅在客户端需要该处理器时提供其内置资源路径。
    for (const auto &value : install.value("processors").toArray()) {
        const auto processor = value.toObject();
        const auto sides = processor.value("sides").toArray();
        if (!sides.isEmpty() && !sides.contains(QStringLiteral("client"))) continue;
        if (!processor.value("args").toArray().contains(QStringLiteral("DOWNLOAD_MOJMAPS"))) continue;
        const auto data = vanilla.value("downloads").toObject().value("client_mappings").toObject();
        auto &file = result.mappings;
        file.sha1 = data.value("sha1").toString().toLower();
        file.size = data.value("size").toInteger();
        file.url = data.value("url").toString();
        if (!trustedFile(file) || file.url != QStringLiteral("https://piston-data.mojang.com/v1/objects/") +
                                                file.sha1 + QStringLiteral("/client.txt")) return {};
        file.path = mappingPath(game);
    }
    result.valid = !result.libraries.isEmpty();
    return result;
}

}  // namespace NeoForgeInstall
