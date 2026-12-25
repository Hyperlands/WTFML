/**
 * @file AgentUpgradePreflightTests.cpp
 * @brief 升级预检（`upgrade.preflight`，#467）：只读算出目标版本下每个模组的替换发行版与依赖闭包。
 *
 * 平台那一侧全部走 `AgentUpgradePreflight::Platform` 这张函数表喂假答复：不联网、不写盘。
 * 判据是「和执行同一套 `Presets::planModInstall()`」—— 缺发行版、缺前置、前置查询失败
 * 三种失败各自落到哪一行、报哪句话。
 */

#include "Support.hpp"

#include "controllers/AgentUpgradePreflight.hpp"
#include "download/ResourceCatalog.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

void writeFile(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
}

QString sha1Of(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

ResourceCatalog::Dependency requiredDependency(const QString &projectId) {
    ResourceCatalog::Dependency dependency;
    dependency.projectId = projectId;
    dependency.type = QStringLiteral("required");
    return dependency;
}

ResourceCatalog::VersionEntry release(const QString &id, const QString &number,
                                      const QString &game, const QString &loader,
                                      const QList<ResourceCatalog::Dependency> &dependencies = {}) {
    ResourceCatalog::VersionEntry entry;
    entry.id = id;
    entry.versionNumber = number;
    entry.versionType = QStringLiteral("release");
    entry.gameVersions = QStringList{game};
    entry.loaders = QStringList{loader};
    ResourceCatalog::FileEntry file;
    file.url = QStringLiteral("https://cdn.invalid/") + id + QStringLiteral(".jar");
    file.filename = id + QStringLiteral(".jar");
    file.size = 1234;
    file.sha1 = QString(40, QLatin1Char('a'));
    file.primary = true;
    entry.files = {file};
    entry.dependencies = dependencies;
    entry.dependencyMetadataKnown = true;
    return entry;
}

AgentModCompat::PlatformEntry platformHit(const QString &sha1, const QString &projectId) {
    AgentModCompat::PlatformEntry entry;
    entry.sha1 = sha1;
    entry.projectId = projectId;
    entry.versionId = projectId + QStringLiteral("-old");
    entry.versionNumber = QStringLiteral("1.0.0");
    return entry;
}

QJsonObject findRow(const QJsonArray &rows, const QString &projectId) {
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        if (row.value(QStringLiteral("projectId")).toString() == projectId) return row;
    }
    return {};
}

QStringList filesIn(const QString &dir) {
    QStringList names;
    const QDir handle(dir);
    for (const QFileInfo &info : handle.entryInfoList(QDir::Files | QDir::NoDotAndDotDot, QDir::Name)) {
        names.append(info.fileName());
    }
    return names;
}

}  // namespace

void runAgentUpgradePreflightTests() {
    // ---------- 可解：两个模组都有目标发行版，其中一个带必需前置 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        const QByteArray alphaBytes = QByteArrayLiteral("alpha-jar-bytes");
        const QByteArray betaBytes = QByteArrayLiteral("beta-jar-bytes");
        writeFile(mods + QStringLiteral("/alpha.jar"), alphaBytes);
        writeFile(mods + QStringLiteral("/beta.jar"), betaBytes);
        const QStringList before = filesIn(mods);

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("26.2");
        request.loader = QStringLiteral("fabric");
        AgentUpgradePreflight::Platform platform;
        QStringList asked;
        platform.lookupModrinth = [&](const QStringList &sha1s, QString *problem) {
            if (problem != nullptr) problem->clear();
            QList<AgentModCompat::PlatformEntry> entries;
            if (sha1s.contains(sha1Of(alphaBytes))) entries.append(platformHit(sha1Of(alphaBytes), QStringLiteral("proj-alpha")));
            if (sha1s.contains(sha1Of(betaBytes))) entries.append(platformHit(sha1Of(betaBytes), QStringLiteral("proj-beta")));
            return entries;
        };
        platform.versions = [&](const QString &projectId, const QString &source) {
            asked.append(source + QLatin1Char(':') + projectId);
            AgentUpgradePreflight::VersionAnswer answer;
            if (projectId == QStringLiteral("proj-alpha")) {
                answer.versions = {release(QStringLiteral("alpha-262"), QStringLiteral("2.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"),
                                           {requiredDependency(QStringLiteral("proj-lib"))})};
            } else if (projectId == QStringLiteral("proj-lib")) {
                answer.versions = {release(QStringLiteral("lib-262"), QStringLiteral("1.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"))};
            } else if (projectId == QStringLiteral("proj-beta")) {
                answer.versions = {release(QStringLiteral("beta-262"), QStringLiteral("3.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"))};
            }
            return answer;
        };
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        check(result.problem.isEmpty(), "升级预检：可解那一趟没有失败", result.problem);
        const QJsonObject data = result.data;
        check(data.value(QStringLiteral("solvable")).toBool(), "升级预检：全部可解时 solvable 为真",
              data.value(QStringLiteral("summary")).toString());
        const QJsonArray rows = data.value(QStringLiteral("mods")).toArray();
        const QJsonArray dependencies = data.value(QStringLiteral("dependencies")).toArray();
        check(rows.size() == 2 &&
                  findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("status")).toString() ==
                      QStringLiteral("replace") &&
                  findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("versionId")).toString() ==
                      QStringLiteral("alpha-262") &&
                  findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("files")).toArray() ==
                      QJsonArray{QStringLiteral("alpha.jar")} &&
                  findRow(rows, QStringLiteral("proj-beta")).value(QStringLiteral("status")).toString() ==
                      QStringLiteral("replace"),
              "升级预检：每个模组一行，带替换发行版与本地文件名",
              QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact)));
        check(dependencies.size() == 1 &&
                  findRow(dependencies, QStringLiteral("proj-lib")).value(QStringLiteral("status")).toString() ==
                      QStringLiteral("replace") &&
                  findRow(dependencies, QStringLiteral("proj-lib")).value(QStringLiteral("requiredBy")).toArray() ==
                      QJsonArray{QStringLiteral("alpha.jar")},
              "升级预检：必需前置展开进闭包并写明谁要它",
              QString::fromUtf8(QJsonDocument(dependencies).toJson(QJsonDocument::Compact)));
        check(data.value(QStringLiteral("unresolved")).toArray().isEmpty() &&
                  data.value(QStringLiteral("counts")).toObject().value(QStringLiteral("replace")).toInt() == 2 &&
                  data.value(QStringLiteral("counts")).toObject().value(QStringLiteral("dependencies")).toInt() == 1,
              "升级预检：可解时没有未解决项");
        check(asked.contains(QStringLiteral("modrinth:proj-lib")),
              "升级预检：缺的前置按同一来源补问一次", asked.join(QLatin1Char(',')));
        check(filesIn(mods) == before, "升级预检：只读 —— mods 目录一个文件都没多");
        check(data.value(QStringLiteral("target")).toObject().value(QStringLiteral("gameVersion")).toString() ==
                  QStringLiteral("26.2") &&
                  data.value(QStringLiteral("readOnly")).toBool(),
              "升级预检：回显目标版本并标明只读");
    }

    // ---------- 不可解：前置在目标版本下没有发行版 / 查询失败 / 模组自己没有发行版 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：不可解那一趟的临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        const QByteArray alphaBytes = QByteArrayLiteral("alpha-jar-bytes");
        const QByteArray betaBytes = QByteArrayLiteral("beta-jar-bytes");
        const QByteArray gammaBytes = QByteArrayLiteral("gamma-jar-bytes");
        const QByteArray deltaBytes = QByteArrayLiteral("delta-jar-bytes");
        writeFile(mods + QStringLiteral("/alpha.jar"), alphaBytes);
        writeFile(mods + QStringLiteral("/beta.jar"), betaBytes);
        writeFile(mods + QStringLiteral("/gamma.jar"), gammaBytes);
        writeFile(mods + QStringLiteral("/delta.jar.disabled"), deltaBytes);

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("26.2");
        request.loader = QStringLiteral("fabric");
        AgentUpgradePreflight::Platform platform;
        platform.lookupModrinth = [&](const QStringList &, QString *problem) {
            if (problem != nullptr) problem->clear();
            return QList<AgentModCompat::PlatformEntry>{
                platformHit(sha1Of(alphaBytes), QStringLiteral("proj-alpha")),
                platformHit(sha1Of(betaBytes), QStringLiteral("proj-beta")),
                platformHit(sha1Of(gammaBytes), QStringLiteral("proj-gamma"))};
        };
        platform.versions = [&](const QString &projectId, const QString &) {
            AgentUpgradePreflight::VersionAnswer answer;
            if (projectId == QStringLiteral("proj-alpha")) {
                answer.versions = {release(QStringLiteral("alpha-262"), QStringLiteral("2.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"),
                                           {requiredDependency(QStringLiteral("proj-gone"))})};
            } else if (projectId == QStringLiteral("proj-beta")) {
                // 平台明确说没有（不是查询失败）。
            } else if (projectId == QStringLiteral("proj-gamma")) {
                answer.versions = {release(QStringLiteral("gamma-262"), QStringLiteral("1.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"),
                                           {requiredDependency(QStringLiteral("proj-flaky"))})};
            } else if (projectId == QStringLiteral("proj-flaky")) {
                answer.queryFailed = true;
                answer.problem = QStringLiteral("平台超时");
            }
            return answer;
        };
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        check(result.problem.isEmpty(), "升级预检：不可解那一趟也出了结果", result.problem);
        const QJsonObject data = result.data;
        check(!data.value(QStringLiteral("solvable")).toBool(), "升级预检：有未解决项时 solvable 为假",
              data.value(QStringLiteral("summary")).toString());
        const QJsonArray unresolved = data.value(QStringLiteral("unresolved")).toArray();
        const QJsonObject gone = findRow(unresolved, QStringLiteral("proj-gone"));
        const QJsonObject flaky = findRow(unresolved, QStringLiteral("proj-flaky"));
        const QJsonObject beta = findRow(unresolved, QStringLiteral("proj-beta"));
        check(gone.value(QStringLiteral("kind")).toString() == QStringLiteral("dependency") &&
                  gone.value(QStringLiteral("status")).toString() == QStringLiteral("missing") &&
                  gone.value(QStringLiteral("options")).toArray().contains(QStringLiteral("drop_dependent_mod")),
              "★★★★ 升级预检：缺的前置点名、说明原因并给可选方案（#467 验收）",
              QString::fromUtf8(QJsonDocument(gone).toJson(QJsonDocument::Compact)));
        check(flaky.value(QStringLiteral("kind")).toString() == QStringLiteral("dependency") &&
                  flaky.value(QStringLiteral("status")).toString() == QStringLiteral("unknown") &&
                  flaky.value(QStringLiteral("problem")).toString() == QStringLiteral("平台超时"),
              "升级预检：前置查询失败照实回平台那句话，不当成「没有发行版」",
              QString::fromUtf8(QJsonDocument(flaky).toJson(QJsonDocument::Compact)));
        check(beta.value(QStringLiteral("kind")).toString() == QStringLiteral("mod") &&
                  beta.value(QStringLiteral("status")).toString() == QStringLiteral("missing") &&
                  beta.value(QStringLiteral("options")).toArray().contains(QStringLiteral("keep")) &&
                  beta.value(QStringLiteral("options")).toArray().contains(QStringLiteral("disable")),
              "升级预检：模组自己没有目标发行版时给保留 / 禁用 / 换替代三条路",
              QString::fromUtf8(QJsonDocument(beta).toJson(QJsonDocument::Compact)));
        const QJsonArray rows = data.value(QStringLiteral("mods")).toArray();
        check(findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("status")).toString() ==
                  QStringLiteral("unknown") &&
                  findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("problem")).toString().contains(
                      QStringLiteral("proj-gone")),
              "升级预检：前置没解决时父模组那一行也写清是谁卡住",
              findRow(rows, QStringLiteral("proj-alpha")).value(QStringLiteral("problem")).toString());
        check(data.value(QStringLiteral("unidentified")).toArray().isEmpty() &&
                  data.value(QStringLiteral("disabled")).toArray() ==
                      QJsonArray{QStringLiteral("delta.jar.disabled")},
              "升级预检：停用文件单独列出、不参与计划");
    }

    // ---------- 未识别与 CurseForge 指纹回退 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：回退那一趟的临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        const QByteArray cfBytes = QByteArrayLiteral("curseforge-only-bytes");
        const QByteArray unknownBytes = QByteArrayLiteral("unknown-bytes");
        writeFile(mods + QStringLiteral("/cf-only.jar"), cfBytes);
        writeFile(mods + QStringLiteral("/unknown.jar"), unknownBytes);

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("1.21.1");
        request.loader = QStringLiteral("neoforge");
        AgentUpgradePreflight::Platform platform;
        platform.lookupModrinth = [](const QStringList &, QString *problem) {
            if (problem != nullptr) *problem = QStringLiteral("Modrinth 反查回了 HTTP 503。");
            return QList<AgentModCompat::PlatformEntry>{};
        };
        QStringList fingerprintPaths;
        platform.lookupCurseForge = [&](const QStringList &paths, QString *problem) {
            if (problem != nullptr) problem->clear();
            fingerprintPaths = paths;
            return QList<AgentModCompat::PlatformEntry>{
                platformHit(sha1Of(cfBytes), QStringLiteral("1380105"))};
        };
        QStringList askedSources;
        platform.versions = [&](const QString &projectId, const QString &source) {
            askedSources.append(source);
            AgentUpgradePreflight::VersionAnswer answer;
            if (projectId == QStringLiteral("1380105")) {
                answer.versions = {release(QStringLiteral("cf-211"), QStringLiteral("7.2.9"),
                                           QStringLiteral("1.21.1"), QStringLiteral("neoforge"))};
            }
            return answer;
        };
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        check(result.problem.isEmpty(), "升级预检：回退那一趟出了结果", result.problem);
        const QJsonObject data = result.data;
        const QJsonArray rows = data.value(QStringLiteral("mods")).toArray();
        check(rows.size() == 1 &&
                  findRow(rows, QStringLiteral("1380105")).value(QStringLiteral("source")).toString() ==
                      QStringLiteral("curseforge") &&
                  findRow(rows, QStringLiteral("1380105")).value(QStringLiteral("status")).toString() ==
                      QStringLiteral("replace") &&
                  askedSources == QStringList{QStringLiteral("curseforge")} &&
                  fingerprintPaths.size() == 2,
              "升级预检：Modrinth 没认出时按 CurseForge 指纹认项目号，并按那一侧问发行版",
              QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact)));
        check(data.value(QStringLiteral("unidentified")).toArray() ==
                  QJsonArray{QStringLiteral("unknown.jar")},
              "升级预检：两家都没认出的文件单独列出",
              QString::fromUtf8(QJsonDocument(data.value(QStringLiteral("unidentified")).toArray())
                                    .toJson(QJsonDocument::Compact)));
        bool sawPlatformProblem = false;
        for (const QJsonValue &note : data.value(QStringLiteral("notes")).toArray()) {
            if (note.toString().contains(QStringLiteral("503"))) sawPlatformProblem = true;
        }
        check(sawPlatformProblem, "升级预检：平台那一趟的问题进 notes，不吞掉");
    }

    // ---------- 入参不成立 ----------
    {
        AgentUpgradePreflight::Request request;
        request.gameVersion = QStringLiteral("26.2");
        const AgentUpgradePreflight::Platform platform;
        const AgentUpgradePreflight::Result missingDir =
            AgentUpgradePreflight::run(request, platform);
        check(!missingDir.problem.isEmpty(), "升级预检：mods 目录不存在时如实失败",
              missingDir.problem);
        QTemporaryDir temp;
        if (temp.isValid()) {
            AgentUpgradePreflight::Request noVersion;
            noVersion.modsDir = temp.path();
            const AgentUpgradePreflight::Result empty =
                AgentUpgradePreflight::run(noVersion, platform);
            check(!empty.problem.isEmpty(), "升级预检：目标版本为空时如实失败", empty.problem);
        }
    }
}
