/**
 * @file CompanionMods.hpp
 * @brief 给普通实例创建另一端时，按实际 JAR 声明和文件指纹筛选模组。
 *
 * 扫描只读源目录；只有明确不支持目标端才默认跳过。未知项和互相矛盾的声明交由用户确认。
 * @note scan() 包含批量归档读取和平台查询，必须在工作线程调用。
 */
#pragma once

#include "manage/InstanceIconLookup.hpp"
#include "operations/ModDeclarations.hpp"
#include "util/ZipUtil.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QList>
#include <QStringList>

namespace CompanionMods {

enum class Decision { Include, Exclude, Review };

struct Entry {
    QString fileName;
    QString reason;
    Decision decision = Decision::Review;
    QString sha1;  ///< 复制前校验源文件仍和预览时一致。
};

namespace Detail {

inline QString localEnvironment(const ModDeclarations::Mod &mod, ModDeclarations::Loader target) {
    using ModDeclarations::Loader;
    QString fallback;
    for (const auto &decl : mod.declarations) {
        if (decl.loader == target) return decl.environment;
        if (target == Loader::Quilt && decl.loader == Loader::Fabric) fallback = decl.environment;
    }
    return fallback;
}

struct Evidence {
    bool supports = false;
    bool rejects = false;

    void addLocal(const QString &env, bool server) {
        if (env == QStringLiteral("*")) supports = true;
        if (env == QStringLiteral("client") || env == QStringLiteral("server")) {
            const bool agrees = server == (env == QStringLiteral("server"));
            supports |= agrees;
            rejects |= !agrees;
        }
    }

    void addPlatform(const InstanceIconLookup::Found &identity, bool server) {
        const auto &hit = identity.hit;
        const QString side = (server ? hit.serverSide : hit.clientSide).trimmed().toLower();
        supports |= side == QStringLiteral("required") || side == QStringLiteral("optional");
        rejects |= side == QStringLiteral("unsupported");
        const QString env = identity.currentVersion.environment.trimmed().toLower();
        if (env == QStringLiteral("client_only") || env == QStringLiteral("server_only")) {
            const bool agrees = server == (env == QStringLiteral("server_only"));
            supports |= agrees;
            rejects |= !agrees;
        } else if (env == QStringLiteral("client_and_server") || env == QStringLiteral("client_or_server") ||
                   env == QStringLiteral("client_or_server_prefers_both")) {
            supports = true;
        } else if (hit.source == ResourceCatalog::Source::CurseForge) {
            // CurseForge 的单个端标签只说明该端可用，不能反推另一端不支持。
            supports |= env == (server ? QStringLiteral("server") : QStringLiteral("client"));
        }
    }

    void decide(Entry &entry, bool server) const {
        if (supports && rejects) {
            entry.reason = QCoreApplication::translate("CompanionMods", "运行端声明互相矛盾，请确认。");
        } else if (rejects) {
            entry.decision = Decision::Exclude;
            entry.reason = server ? QCoreApplication::translate("CompanionMods", "声明不支持服务端。")
                                  : QCoreApplication::translate("CompanionMods", "声明不支持客户端。");
        } else if (supports) {
            entry.decision = Decision::Include;
            entry.reason = server ? QCoreApplication::translate("CompanionMods", "声明支持服务端。")
                                  : QCoreApplication::translate("CompanionMods", "声明支持客户端。");
        } else {
            entry.reason = QCoreApplication::translate("CompanionMods", "未找到明确的运行端声明，请确认。");
        }
    }
};

}  // namespace Detail

inline QList<Entry> scan(const QString &sourceModsDir, const QString &loader, bool targetIsServer,
                         InstanceIconLookup::Options options = {}) {
    const QFileInfo root(sourceModsDir);
    if (sourceModsDir.isEmpty() || !root.isDir() || root.isSymLink() || root.isJunction()) return {};
    const QDir dir(root.absoluteFilePath());
    QList<Entry> result;
    QStringList paths;
    for (const auto &file : dir.entryInfoList({QStringLiteral("*.jar")}, QDir::Files | QDir::NoSymLinks,
                                              QDir::Name | QDir::IgnoreCase)) {
        if (file.isJunction() || file.isSymLink()) continue;
        Entry entry;
        entry.fileName = file.fileName();
        QFile input(file.absoluteFilePath());
        QCryptographicHash hash(QCryptographicHash::Sha1);
        if (input.open(QIODevice::ReadOnly) && hash.addData(&input) && input.error() == QFile::NoError) {
            entry.sha1 = QString::fromLatin1(hash.result().toHex());
            paths.append(file.absoluteFilePath());
        } else {
            entry.reason = QCoreApplication::translate("CompanionMods", "读取模组文件失败，请检查文件。");
        }
        result.append(entry);
    }
    if (paths.isEmpty()) return result;

    const auto target = ModDeclarations::loaderFromKey(loader);
    const auto metadata = ZipUtil::readMetadataBatch(paths, ModDeclarations::metadataEntries());
    options.requireSideMetadata = true;
    const auto lookup = InstanceIconLookup::lookup(paths, options);
    QMultiHash<QString, InstanceIconLookup::Found> byPath;
    for (const auto &found : lookup.found) byPath.insert(found.path, found);
    for (auto &entry : result) {
        if (entry.sha1.isEmpty()) continue;
        const QString path = dir.absoluteFilePath(entry.fileName);
        Detail::Evidence evidence;
        const auto record = metadata.constFind(path);
        if (record != metadata.cend() && record->problem.isEmpty()) {
            ModDeclarations::Mod mod;
            ModDeclarations::parse(entry.fileName, record->entries, record->entryProblems, &mod,
                                   targetIsServer ? ModDeclarations::RuntimeSide::Server
                                                  : ModDeclarations::RuntimeSide::Client);
            evidence.addLocal(Detail::localEnvironment(mod, target), targetIsServer);
        }
        // 旧缓存按大小和修改时间命中；即使二者完全相同也要核对实际内容。
        for (const auto &found : byPath.values(path)) {
            if (found.sha1.compare(entry.sha1, Qt::CaseInsensitive) == 0)
                evidence.addPlatform(found, targetIsServer);
        }
        evidence.decide(entry, targetIsServer);
    }
    return result;
}

}  // namespace CompanionMods
