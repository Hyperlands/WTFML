/**
 * @file VersionIntegrity.cpp
 * @brief 「诊断」那套判据的实现（只报不装，见头文件里那几段说明）。
 */

#include "VersionIntegrity.hpp"
#include <QCoreApplication>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStringList>

#include "../util/AppPaths.hpp"
#include "InstanceFiles.hpp"
#include "download/AssetNames.hpp"

namespace VersionIntegrity {

QString groupName(Group group) {
    switch (group) {
    case Group::ClientJar:
        return QCoreApplication::translate("VersionIntegrity", "客户端");
    case Group::Libraries:
        return QCoreApplication::translate("VersionIntegrity", "库");
    case Group::AssetIndex:
        return QCoreApplication::translate("VersionIntegrity", "资源索引");
    case Group::AssetObjects:
        return QCoreApplication::translate("VersionIntegrity", "资源对象");
    }
    return QCoreApplication::translate("VersionIntegrity", "其它");
}

QList<Group> allGroups() {
    // 顺序 = plan() 列清单的顺序 = 报告里该出现的顺序。**唯一出处**。
    return {Group::ClientJar, Group::Libraries, Group::AssetIndex, Group::AssetObjects};
}

int groupIndex(Group group) {
    return static_cast<int>(allGroups().indexOf(group));
}

QString Verdict::detail() const {
    // 每一个分支都要有一句人话：这一段直接被界面拿去显示（或者被验证工程拿去断言），
    // 落回"未知错误"就白体检了。
    switch (status) {
    case Status::Ok:
        return QCoreApplication::translate("VersionIntegrity", "完好");
    case Status::Missing:
        return QCoreApplication::translate("VersionIntegrity", "缺少文件");
    case Status::Empty:
        return QCoreApplication::translate("VersionIntegrity", "0 字节（下载中断留下的）");
    case Status::WrongSize:
        return QCoreApplication::translate("VersionIntegrity", "大小 %1 字节，应为 %2").arg(actualSize).arg(expectedSize);
    case Status::WrongSha1:
        return QCoreApplication::translate("VersionIntegrity", "SHA-1 校验失败");
    case Status::Unreadable:
        return QCoreApplication::translate("VersionIntegrity", "文件无法打开或读取失败");
    }
    return QCoreApplication::translate("VersionIntegrity", "未知");
}

int Report::missing() const {
    int count = 0;
    for (const Verdict &v : problems) {
        if (v.status == Status::Missing || v.status == Status::Empty) {
            ++count;
        }
    }
    return count;
}

int Report::corrupt() const {
    // 数"缺"和"坏"这两档的办法**只有这两处**（missing() / corrupt()）。别在界面那边按
    // status 再数一遍 —— 那样以后往 Status 里加一档时，只有一个地方记得改。
    return problems.size() - missing();
}

QStringList Report::problemPaths() const {
    // 只把 path 摘出来给补全用（见头文件）。**不做去重**：problems 里同一个路径不会出现两次
    // （plan() 一段一段地列，每个文件只列一条），去重那一层留给真正在乎的人
    // （DownloadManager::fileAlreadyValid() 就是按 contains 问的，重不重复都不影响它）。
    QStringList paths;
    paths.reserve(problems.size());
    for (const Verdict &v : problems) {
        paths.append(v.path);
    }
    return paths;
}

QString Report::summary() const {
    if (!error.isEmpty()) {
        return error;
    }
    QString text;
    if (problems.isEmpty()) {
        text = QCoreApplication::translate("VersionIntegrity", "%1 个文件都完好").arg(checked);
    } else {
        text = QCoreApplication::translate("VersionIntegrity", "%1 个文件里 %2 个要修：缺 %3 个、坏 %4 个")
                   .arg(checked)
                   .arg(problems.size())
                   .arg(missing())
                   .arg(corrupt());
    }
    if (!profile.ok) {
        text += QCoreApplication::translate("VersionIntegrity",
                                            "；加载器 profile 缺 %1 项声明、%2 个文件")
                    .arg(profile.declarationMissing())
                    .arg(profile.fileMissing());
    }
    if (truncated) {
        // 超时截断：后面那几档一个都没比，不能把「没发现」说成「核对过」。
        text += QCoreApplication::translate("VersionIntegrity",
                                            "；超过时间预算，只核对了前 %1 个文件")
                    .arg(checked);
    }
    return text;
}

int ProfileReport::declarationMissing() const {
    int count = 0;
    for (const ProfileIssue &issue : issues) {
        if (issue.kind == QStringLiteral("declaration_missing")) ++count;
    }
    return count;
}

int ProfileReport::fileMissing() const {
    int count = 0;
    for (const ProfileIssue &issue : issues) {
        if (issue.kind == QStringLiteral("file_missing")) ++count;
    }
    return count;
}

QJsonObject ProfileReport::toJson() const {
    QJsonArray array;
    for (const ProfileIssue &issue : issues) {
        array.append(QJsonObject{{QStringLiteral("kind"), issue.kind},
                                 {QStringLiteral("coordinate"), issue.coordinate},
                                 {QStringLiteral("relativePath"), issue.relativePath}});
    }
    return QJsonObject{{QStringLiteral("ok"), ok},
                       {QStringLiteral("unknown"), unknown},
                       {QStringLiteral("issues"), array}};
}

// ---------- 按组数（见头文件那段 NOTE：只数 problems）----------

int Report::missingIn(Group group) const {
    int count = 0;
    for (const Verdict &v : problems) {
        if (v.group == group && (v.status == Status::Missing || v.status == Status::Empty)) {
            ++count;
        }
    }
    return count;
}

int Report::corruptIn(Group group) const {
    // 和 corrupt() 一样：**别在别处按 status 再数一遍**。这里挑出这一组的条数，再减去其中
    // 算"缺"的那部分 —— "缺"的判据只有 missingIn() 一处。
    int count = 0;
    for (const Verdict &v : problems) {
        if (v.group == group) {
            ++count;
        }
    }
    return count - missingIn(group);
}

int Report::problemsIn(Group group) const {
    return missingIn(group) + corruptIn(group);
}

QList<Verdict> Report::problemsInGroup(Group group) const {
    QList<Verdict> out;
    for (const Verdict &v : problems) {
        if (v.group == group) {
            out.append(v);
        }
    }
    return out;
}

namespace {

bool safeLibraryRelativePath(const QString &raw) {
    const QString path = raw.trimmed();
    if (path.isEmpty()) return false;
    if (path.startsWith(QLatin1Char('/')) || path.startsWith(QLatin1Char('\\'))) return false;
    if (path.size() >= 2 && path.at(0).isLetter() && path.at(1) == QLatin1Char(':')) return false;
    const QStringList parts = path.split(QRegularExpression(QStringLiteral("[/\\\\]")),
                                         Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        if (part == QStringLiteral("..") || part == QStringLiteral(".")) return false;
    }
    return !parts.isEmpty();
}

QString mavenPathForCoordinate(const QString &coordinate) {
    const QStringList parts = coordinate.split(QLatin1Char(':'), Qt::SkipEmptyParts);
    if (parts.size() < 3) return {};
    QString group = parts.at(0);
    group.replace(QLatin1Char('.'), QLatin1Char('/'));
    const QString artifact = parts.at(1);
    const QString version = parts.at(2);
    const QString classifier = parts.size() > 3 ? parts.at(3) : QString();
    QString file = artifact + QLatin1Char('-') + version;
    if (!classifier.isEmpty()) file += QLatin1Char('-') + classifier;
    file += QStringLiteral(".jar");
    return group + QLatin1Char('/') + artifact + QLatin1Char('/') + version + QLatin1Char('/') + file;
}

QString argumentValue(const QJsonValue &value, const QString &flag) {
    if (value.isArray()) {
        const QJsonArray array = value.toArray();
        for (int i = 0; i < array.size(); ++i) {
            const QJsonValue item = array.at(i);
            if (item.isString() && item.toString().trimmed() == flag && i + 1 < array.size()) {
                const QJsonValue next = array.at(i + 1);
                if (next.isString() && !next.toString().trimmed().isEmpty()) {
                    return next.toString().trimmed();
                }
                if (next.isObject()) {
                    const QString nested = argumentValue(next, flag);
                    if (!nested.isEmpty()) return nested;
                }
            }
            const QString nested = argumentValue(item, flag);
            if (!nested.isEmpty()) return nested;
        }
    } else if (value.isObject()) {
        const QJsonObject object = value.toObject();
        if (object.contains(QStringLiteral("value"))) {
            const QString nested = argumentValue(object.value(QStringLiteral("value")), flag);
            if (!nested.isEmpty()) return nested;
        }
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (it.key() == QStringLiteral("value")) continue;
            const QString nested = argumentValue(it.value(), flag);
            if (!nested.isEmpty()) return nested;
        }
    }
    return {};
}

struct ProfileLoader {
    QString kind;
    QString version;
};

ProfileLoader profileLoaderOf(const QJsonObject &json) {
    ProfileLoader found;
    for (const QJsonValue &value : json.value(QStringLiteral("libraries")).toArray()) {
        const QString name = value.toObject().value(QStringLiteral("name")).toString();
        const QStringList parts = name.split(QLatin1Char(':'), Qt::SkipEmptyParts);
        if (parts.size() < 3) continue;
        const QString group = parts.at(0).toLower();
        const QString artifact = parts.at(1).toLower();
        if (artifact == QStringLiteral("neoforge") && group.contains(QStringLiteral("neoforged"))) {
            return {QStringLiteral("neoforge"), parts.at(2)};
        }
        if (artifact == QStringLiteral("forge") && group.contains(QStringLiteral("minecraftforge")) &&
            found.kind.isEmpty()) {
            found = {QStringLiteral("forge"), parts.at(2)};
        }
    }
    return found;
}

/// 资源对象那一档的判据（见头文件）：只看在不在、字节数对不对，**不哈希**。
/// @param objects 索引 json 里那份 objects 表（`{"<逻辑名>": {"hash": …, "size": …}}`）。
void appendAssetObjects(QList<ExpectedFile> &files, const QJsonObject &objects) {
    files.reserve(files.size() + objects.size());
    for (auto it = objects.constBegin(); it != objects.constEnd(); ++it) {
        const QJsonObject object = it.value().toObject();
        const QString hash = object.value(QStringLiteral("hash")).toString();
        // 与下载器使用同一套哈希校验，体检只列出可以补全的资源对象。
        if (!AssetNames::isSha1Hex(hash)) {
            continue;
        }
        // 落点和装配侧同一条规矩：objects/<hash 前两位>/<hash>。文件名就是 sha1，所以
        // 没有"名字对不上"这一档 —— label 用逻辑名，人认得出是哪个资源。
        files.append({QCoreApplication::translate("VersionIntegrity", "资源对象 %1").arg(it.key()),
                      AppPaths::assetsDir() + QStringLiteral("/objects/") + hash.left(2)
                          + QLatin1Char('/') + hash,
                      // 判据里**故意**不带 sha1：见头文件里"资源对象不做哈希"那一段。
                      // 文件路径本身就是那个 sha1，再哈希一遍等于把同一件事算两遍，
                      // 而且是这 3000 个文件里最贵的那一步。
                      QString(), object.value(QStringLiteral("size")).toVariant().toLongLong(),
                      Group::AssetObjects});
    }
}

}  // namespace

ProfileReport checkLoaderProfile(const QJsonObject &runtimeVersionJson,
                                 const QString &versionId, const QString &versionDir,
                                 const QString &librariesDir) {
    Q_UNUSED(versionId);
    Q_UNUSED(versionDir);
    ProfileReport report;
    if (runtimeVersionJson.isEmpty()) {
        report.unknown = true;
        return report;
    }
    const ProfileLoader loader = profileLoaderOf(runtimeVersionJson);
    if (loader.kind.isEmpty()) {
        report.unknown = true;
        return report;
    }
    const QString clientVersion =
        runtimeVersionJson.value(QStringLiteral("clientVersion")).toString().trimmed();
    if (clientVersion.isEmpty() || loader.version.trimmed().isEmpty()) {
        report.unknown = true;
        return report;
    }

    QString loaderVersion = loader.version.trimmed();
    const QString prefix = clientVersion + QLatin1Char('-');
    if (loaderVersion.startsWith(prefix, Qt::CaseInsensitive)) {
        loaderVersion = loaderVersion.mid(prefix.size());
    }
    QString mcpVersion = argumentValue(runtimeVersionJson, QStringLiteral("--fml.mcpVersion"));
    if (mcpVersion.isEmpty() && loader.kind == QStringLiteral("forge") &&
        clientVersion == QStringLiteral("1.20.1")) {
        // 1.20.1 Forge profile 的已知 MCP 坐标（案例里的 47.x 都同名）。
        mcpVersion = QStringLiteral("20230612.114412");
    }
    if (mcpVersion.isEmpty()) {
        report.unknown = true;
        return report;
    }
    QString clientCoordinateVersion = mcpVersion;
    if (!clientCoordinateVersion.startsWith(clientVersion + QLatin1Char('-'), Qt::CaseInsensitive)) {
        clientCoordinateVersion = clientVersion + QLatin1Char('-') + clientCoordinateVersion;
    }

    QStringList required;
    required.append(QStringLiteral("net.minecraft:client:%1:srg").arg(clientCoordinateVersion));
    required.append(QStringLiteral("net.minecraft:client:%1:extra").arg(clientCoordinateVersion));
    if (loader.kind == QStringLiteral("forge")) {
        const QString fullVersion = clientVersion + QLatin1Char('-') + loaderVersion;
        required.append(QStringLiteral("net.minecraftforge:forge:%1:client").arg(fullVersion));
    } else {
        required.append(QStringLiteral("net.neoforged:neoforge:%1:client").arg(loaderVersion));
    }

    QHash<QString, QJsonObject> declared;
    for (const QJsonValue &value : runtimeVersionJson.value(QStringLiteral("libraries")).toArray()) {
        const QJsonObject library = value.toObject();
        const QString name = library.value(QStringLiteral("name")).toString().trimmed();
        if (!name.isEmpty()) declared.insert(name.toLower(), library);
    }
    for (const QString &coordinate : required) {
        const auto it = declared.constFind(coordinate.toLower());
        const QString fallbackPath = mavenPathForCoordinate(coordinate);
        if (it == declared.constEnd()) {
            report.issues.append({QStringLiteral("declaration_missing"), coordinate, fallbackPath});
            continue;
        }
        if (librariesDir.trimmed().isEmpty()) continue;
        const QJsonObject library = it.value();
        QString relativePath = library.value(QStringLiteral("downloads"))
                                   .toObject()
                                   .value(QStringLiteral("artifact"))
                                   .toObject()
                                   .value(QStringLiteral("path"))
                                   .toString();
        if (relativePath.trimmed().isEmpty()) {
            relativePath = library.value(QStringLiteral("path")).toString();
        }
        if (!safeLibraryRelativePath(relativePath)) relativePath = fallbackPath;
        if (safeLibraryRelativePath(relativePath)) {
            relativePath.replace(QLatin1Char('\\'), QLatin1Char('/'));
        }
        const QString fullPath = QDir(librariesDir).filePath(relativePath);
        const QFileInfo info(fullPath);
        if (!info.isFile() || info.size() <= 0) {
            report.issues.append({QStringLiteral("file_missing"), coordinate, relativePath});
        }
    }
    report.ok = report.issues.isEmpty();
    return report;
}

QList<ExpectedFile> plan(const QJsonObject &mergedJson, const QString &versionId,
                         const QList<Library> &libraries, const AssetIndex &assetIndex) {
    QList<ExpectedFile> files;

    // ① 客户端 jar。地址和哈希来自 downloads.client，**落点**由 InstanceFiles 说了算 ——
    // 装出来的加载器版本自己没有 jar（继承父版本那一份），jarPath() 会指到主人那边去。
    // 这里和 registerVersionFiles() 一样判"有 client 这个对象"，不判 url 空不空：
    // url 空只说明这一份下不下来，而"盘上有没有那个文件"照样是个说得出口的问题。
    const QJsonObject client =
        mergedJson.value(QStringLiteral("downloads")).toObject().value(QStringLiteral("client"))
            .toObject();
    if (!client.isEmpty()) {
        files.append({QCoreApplication::translate("VersionIntegrity", "客户端 jar"),
                      InstanceFiles::jarPath(versionId),
                      client.value(QStringLiteral("sha1")).toString(),
                      client.value(QStringLiteral("size")).toVariant().toLongLong(),
                      Group::ClientJar});
    }

    // ② 库。**全体实例共用** <数据目录>/libraries 那一份（见 registerVersionFiles 里那段
    // NOTE）。path 空的跳过 —— downloadLibraries() 也是这么跳的，那种库装配时落不了盘。
    for (const Library &lib : libraries) {
        if (lib.path.isEmpty()) {
            continue;
        }
        files.append({lib.name, AppPaths::libraryDir() + QLatin1Char('/') + lib.path, lib.sha1,
                      lib.size, Group::Libraries});
    }

    const QString assetsRoot = AppPaths::assetsDir();
    const QString indexId = AssetNames::localIndexId(assetsRoot, assetIndex.id, assetIndex.sha1, assetIndex.size);
    const QString indexPath = indexId.isEmpty() ? QString() : AssetNames::indexPath(assetsRoot, indexId);
    if (!assetIndex.id.isEmpty() && !assetIndex.url.isEmpty()) {
        files.append({QCoreApplication::translate("VersionIntegrity", "资源索引 %1").arg(assetIndex.id),
                      indexPath, assetIndex.sha1.toLower(), assetIndex.size, Group::AssetIndex});
    }

    // 索引校验失败时，只报告索引本身。等补全后再查这份索引实际需要的资源。
    if (!indexPath.isEmpty()) {
        const auto bytes = AssetNames::readIndex(indexPath);
        if (AssetNames::matchesIndex(bytes, assetIndex.sha1, assetIndex.size)) {
            const auto doc = QJsonDocument::fromJson(bytes);
            appendAssetObjects(files, doc.object().value(QStringLiteral("objects")).toObject());
        }
    }

    return files;
}

Verdict check(const ExpectedFile &file) {
    Verdict verdict;
    verdict.label = file.label;
    verdict.path = file.path;
    verdict.expectedSize = file.size;
    // 分组一路带过来（plan() 在列清单那一刻就知道）：界面按组摊结果时就靠它，
    // 不用回头去认 label 字符串（见头文件 Group 那段 NOTE）。
    verdict.group = file.group;

    const QFileInfo info(file.path);
    if (!info.exists() || !info.isFile()) {
        verdict.status = Status::Missing;
        return verdict;
    }
    verdict.actualSize = info.size();
    // "0 字节永远不算数"：和 DownloadManager::fileAlreadyValid() 里那条同一个规矩、同一个
    // 理由 —— 一个被中断的下载留下的空文件，看字节数是看不出毛病的。这一条要在比字节数
    // **之前**，否则 expectedSize 恰好是 0（判据里没有这一档）的时候就漏掉了。
    if (verdict.actualSize == 0) {
        verdict.status = Status::Empty;
        return verdict;
    }
    // size <= 0 = 判据里没有字节数这一档（资源对象之外，装配侧也会给 -1）。
    if (file.size > 0 && verdict.actualSize != file.size) {
        verdict.status = Status::WrongSize;
        return verdict;
    }
    if (!file.sha1.isEmpty()) {
        const QString actual = DownloadManager::calculateFileSha1(file.path);
        if (actual.isEmpty()) {
            // 读不出来（文件被独占、读到一半出错）：**不能**当成"内容对不上" —— 那两句话
            // 给用户的下一步不一样（一个是关掉游戏再试，一个是重下）。
            verdict.status = Status::Unreadable;
            return verdict;
        }
        if (actual != file.sha1) {
            verdict.status = Status::WrongSha1;
            return verdict;
        }
    }
    return verdict;  // status 保持 Ok
}

QString plainReport(const Report &report, const QString &instanceName) {
    // 行尾统一用 \n（不走 QTextStream 的本地行尾）：这一份是往剪贴板/GitHub issue 里贴的，
    // 在两台机器之间传的时候别掺进 \r 去。
    QStringList lines;
    lines << QCoreApplication::translate("VersionIntegrity", "实例「%1」完整性检查").arg(instanceName);
    // summary() 自己会把 error 原样回出来，所以这一行就把"没跑起来"说清楚了。
    lines << report.summary();
    if (!report.error.isEmpty()) {
        return lines.join(QLatin1Char('\n'));
    }
    for (Group group : allGroups()) {
        const QList<Verdict> problems = report.problemsInGroup(group);
        lines << QCoreApplication::translate("VersionIntegrity", "%1（%2 个要修）").arg(groupName(group)).arg(problems.size());
        for (const Verdict &v : problems) {
            lines << QCoreApplication::translate("VersionIntegrity", "  %1：%2").arg(v.label, v.detail());
            lines << QStringLiteral("    %1").arg(v.path);
        }
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace VersionIntegrity
