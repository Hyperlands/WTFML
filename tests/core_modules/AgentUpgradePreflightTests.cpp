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
#include <QThread>

#include <atomic>
#include <memory>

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

    // ---------- 原版目标：跳过全部平台查询 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：原版测试临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        writeFile(mods + QStringLiteral("/alpha.jar"), QByteArrayLiteral("alpha-bytes"));
        writeFile(mods + QStringLiteral("/off.jar.disabled"), QByteArrayLiteral("off-bytes"));

        int platformCalls = 0;
        AgentUpgradePreflight::Platform platform;
        platform.lookupModrinth = [&](const QStringList &, QString *) {
            ++platformCalls;
            return QList<AgentModCompat::PlatformEntry>{};
        };
        platform.lookupCurseForge = [&](const QStringList &, QString *) {
            ++platformCalls;
            return QList<AgentModCompat::PlatformEntry>{};
        };
        platform.versions = [&](const QString &, const QString &) {
            ++platformCalls;
            return AgentUpgradePreflight::VersionAnswer{};
        };

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("26.4");
        request.loader = QStringLiteral("vanilla");
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        check(result.problem.isEmpty() && platformCalls == 0,
              "升级预检：原版目标不调任何平台回调", QString::number(platformCalls));
        const QJsonArray unresolved = result.data.value(QStringLiteral("unresolved")).toArray();
        check(!result.data.value(QStringLiteral("solvable")).toBool() &&
                  unresolved.size() == 1 &&
                  unresolved.first().toObject().value(QStringLiteral("status")).toString() ==
                      QStringLiteral("incompatible") &&
                  unresolved.first().toObject().value(QStringLiteral("options")).toArray().contains(
                      QStringLiteral("pick_loader_target")) &&
                  result.data.value(QStringLiteral("disabled")).toArray() ==
                      QJsonArray{QStringLiteral("off.jar.disabled")},
              "升级预检：原版目标下已启用模组全部标 incompatible 并提示 pick_loader_target",
              QString::fromUtf8(QJsonDocument(unresolved).toJson(QJsonDocument::Compact)));

        QTemporaryDir emptyTemp;
        if (emptyTemp.isValid()) {
            const QString emptyMods = emptyTemp.filePath(QStringLiteral("mods"));
            QDir().mkpath(emptyMods);
            writeFile(emptyMods + QStringLiteral("/off.jar.disabled"), QByteArrayLiteral("off"));
            AgentUpgradePreflight::Request emptyReq;
            emptyReq.modsDir = emptyMods;
            emptyReq.gameVersion = QStringLiteral("26.4");
            emptyReq.loader.clear();
            const AgentUpgradePreflight::Result emptyResult =
                AgentUpgradePreflight::run(emptyReq, platform);
            check(emptyResult.problem.isEmpty() && platformCalls == 0 &&
                      emptyResult.data.value(QStringLiteral("solvable")).toBool() &&
                      emptyResult.data.value(QStringLiteral("unresolved")).toArray().isEmpty(),
                  "升级预检：原版目标且无启用模组时直接 solvable 且零平台查询");
        }
    }

    // ---------- 取消与有界并发 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：并发测试临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        QHash<QString, QString> shaByProj;
        for (int i = 0; i < 4; ++i) {
            const QByteArray bytes = QStringLiteral("mod-bytes-%1").arg(i).toUtf8();
            writeFile(mods + QStringLiteral("/mod-%1.jar").arg(i), bytes);
            shaByProj.insert(QStringLiteral("proj-%1").arg(i), sha1Of(bytes));
        }

        // 预先取消：不调用版本查询并及时返回取消错误。
        {
            auto cancelFlag = std::make_shared<std::atomic<bool>>(true);
            std::atomic<int> versionCalls{0};
            AgentUpgradePreflight::Platform platform;
            platform.lookupModrinth = [&](const QStringList &, QString *) {
                QList<AgentModCompat::PlatformEntry> entries;
                for (auto it = shaByProj.constBegin(); it != shaByProj.constEnd(); ++it) {
                    entries.append(platformHit(it.value(), it.key()));
                }
                return entries;
            };
            platform.versions = [&](const QString &, const QString &) {
                ++versionCalls;
                return AgentUpgradePreflight::VersionAnswer{};
            };
            AgentUpgradePreflight::Request request;
            request.modsDir = mods;
            request.gameVersion = QStringLiteral("26.2");
            request.loader = QStringLiteral("fabric");
            request.cancelled = cancelFlag;
            const AgentUpgradePreflight::Result cancelled =
                AgentUpgradePreflight::run(request, platform);
            check(!cancelled.problem.isEmpty() && versionCalls.load() == 0,
                  "升级预检：取消标记置位后立即失败且跳过后续查询", cancelled.problem);
        }

        // 4 路并发查询：全部根模组准确解析。
        {
            std::atomic<int> versionCalls{0};
            std::atomic<int> active{0};
            std::atomic<int> peak{0};
            AgentUpgradePreflight::Platform platform;
            platform.lookupModrinth = [&](const QStringList &, QString *) {
                QList<AgentModCompat::PlatformEntry> entries;
                for (auto it = shaByProj.constBegin(); it != shaByProj.constEnd(); ++it) {
                    entries.append(platformHit(it.value(), it.key()));
                }
                return entries;
            };
            platform.versions = [&](const QString &projectId, const QString &) {
                const int now = ++active;
                int prev = peak.load();
                while (now > prev && !peak.compare_exchange_weak(prev, now)) {
                }
                QThread::msleep(25);
                ++versionCalls;
                --active;
                AgentUpgradePreflight::VersionAnswer answer;
                answer.versions = {release(projectId + QStringLiteral("-262"),
                                           QStringLiteral("1.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"))};
                return answer;
            };
            AgentUpgradePreflight::Request request;
            request.modsDir = mods;
            request.gameVersion = QStringLiteral("26.2");
            request.loader = QStringLiteral("fabric");
            request.maxConcurrency = 4;
            const AgentUpgradePreflight::Result result =
                AgentUpgradePreflight::run(request, platform);
            check(result.problem.isEmpty() &&
                      result.data.value(QStringLiteral("solvable")).toBool() &&
                      versionCalls.load() == 4 &&
                      result.data.value(QStringLiteral("mods")).toArray().size() == 4,
                  "升级预检：maxConcurrency=4 时全部根模组并发解析成功",
                  QStringLiteral("calls=%1 peak=%2").arg(versionCalls.load()).arg(peak.load()));
        }
    }

    // ---------- 平台前置检查不依赖文件名排序（AgentModCompat::applyPlatform）----------
    {
        AgentModCompat::InstalledFile alpha;
        alpha.fileName = QStringLiteral("Alpha.jar");
        alpha.enabled = true;
        alpha.sha1 = QStringLiteral("1111111111111111111111111111111111111111");
        alpha.declaration.modId = QStringLiteral("alpha");
        AgentModCompat::InstalledFile fabricApi;
        fabricApi.fileName = QStringLiteral("fabric-api.jar");
        fabricApi.enabled = true;
        fabricApi.sha1 = QStringLiteral("2222222222222222222222222222222222222222");
        fabricApi.declaration.modId = QStringLiteral("fabric-api");
        AgentModCompat::PlatformEntry alphaEntry;
        alphaEntry.sha1 = alpha.sha1;
        alphaEntry.projectId = QStringLiteral("proj-alpha");
        alphaEntry.requiredProjectIds = QStringList{QStringLiteral("proj-fabric-api")};
        AgentModCompat::PlatformEntry fabricEntry;
        fabricEntry.sha1 = fabricApi.sha1;
        fabricEntry.projectId = QStringLiteral("proj-fabric-api");
        AgentModCompat::Target target;
        target.gameVersion = QStringLiteral("26.2");
        target.loader = QStringLiteral("fabric");
        AgentModCompat::Analysis analysis;
        AgentModCompat::applyPlatform(&analysis, {alpha, fabricApi}, {alphaEntry, fabricEntry},
                                      target, true);
        bool sawMissingDependency = false;
        for (const AgentModCompat::Issue &issue : analysis.issues) {
            if (issue.type == QStringLiteral("missing_dependency")) {
                sawMissingDependency = true;
            }
        }
        check(!sawMissingDependency,
              "平台结果：排在前面依赖后排模组（Alpha -> fabric-api）不误报缺前置");
    }

    // ---------- 精确前置锁：被锁的那一行写明锁到哪一版、谁锁的 ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：精确前置锁测试临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        const QByteArray parentBytes = QByteArrayLiteral("parent-jar-bytes");
        writeFile(mods + QStringLiteral("/parent.jar"), parentBytes);

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("26.2");
        request.loader = QStringLiteral("fabric");
        AgentUpgradePreflight::Platform platform;
        platform.lookupModrinth = [&](const QStringList &sha1s, QString *problem) {
            if (problem != nullptr) problem->clear();
            QList<AgentModCompat::PlatformEntry> entries;
            if (sha1s.contains(sha1Of(parentBytes))) {
                entries.append(platformHit(sha1Of(parentBytes), QStringLiteral("proj-parent")));
            }
            return entries;
        };
        platform.versions = [&](const QString &projectId, const QString &) {
            AgentUpgradePreflight::VersionAnswer answer;
            if (projectId == QStringLiteral("proj-parent")) {
                ResourceCatalog::Dependency pin = requiredDependency(QStringLiteral("proj-sodium"));
                pin.versionId = QStringLiteral("sodium-092");
                answer.versions = {release(QStringLiteral("parent-262"), QStringLiteral("2.0.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"), {pin})};
            } else if (projectId == QStringLiteral("proj-sodium")) {
                // 新的在前：计划按锁改选旧的那一版。
                answer.versions = {release(QStringLiteral("sodium-094"), QStringLiteral("0.9.4"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric")),
                                   release(QStringLiteral("sodium-092"), QStringLiteral("0.9.2"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"))};
            }
            return answer;
        };
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        const QJsonObject data = result.data;
        check(result.problem.isEmpty() && data.value(QStringLiteral("solvable")).toBool(),
              "升级预检：精确前置锁那一趟可解", data.value(QStringLiteral("summary")).toString());
        const QJsonObject sodium = findRow(data.value(QStringLiteral("dependencies")).toArray(),
                                           QStringLiteral("proj-sodium"));
        check(sodium.value(QStringLiteral("versionId")).toString() == QStringLiteral("sodium-092") &&
                  sodium.value(QStringLiteral("pinnedVersionId")).toString() ==
                      QStringLiteral("sodium-092") &&
                  sodium.value(QStringLiteral("pinnedBy")).toArray().size() == 1 &&
                  sodium.value(QStringLiteral("pinnedBy")).toArray().first().toString().contains(
                      QStringLiteral("proj-parent")),
              "升级预检：被精确前置锁改选的那一行写明锁到哪一版、谁锁的",
              QString::fromUtf8(QJsonDocument(sodium).toJson(QJsonDocument::Compact)));
        bool sawPinNote = false;
        for (const QJsonValue &note : data.value(QStringLiteral("notes")).toArray()) {
            if (note.toString().contains(QStringLiteral("proj-parent"))) sawPinNote = true;
        }
        check(sawPinNote, "升级预检：精确前置锁在 notes 里点名到锁的来源");
    }

    // ---------- 父模组排在被锁主模组前面 + 跨平台去重行透出 details ----------
    {
        QTemporaryDir temp;
        check(temp.isValid(), "升级预检：去重与排序测试临时目录可建");
        if (!temp.isValid()) return;
        const QString mods = temp.filePath(QStringLiteral("mods"));
        const QByteArray bopBytes = QByteArrayLiteral("bop-bytes");
        const QByteArray irisBytes = QByteArrayLiteral("iris-bytes");
        const QByteArray sodiumBytes = QByteArrayLiteral("sodium-bytes");
        const QByteArray terraBytes = QByteArrayLiteral("terra-bytes");
        writeFile(mods + QStringLiteral("/BiomesOPlenty.jar"), bopBytes);
        writeFile(mods + QStringLiteral("/iris.jar"), irisBytes);
        writeFile(mods + QStringLiteral("/sodium.jar"), sodiumBytes);
        writeFile(mods + QStringLiteral("/TerraBlender.jar"), terraBytes);

        AgentUpgradePreflight::Request request;
        request.modsDir = mods;
        request.gameVersion = QStringLiteral("26.2");
        request.loader = QStringLiteral("fabric");
        AgentUpgradePreflight::Platform platform;
        platform.lookupModrinth = [&](const QStringList &sha1s, QString *problem) {
            if (problem != nullptr) problem->clear();
            QList<AgentModCompat::PlatformEntry> entries;
            if (sha1s.contains(sha1Of(irisBytes))) {
                entries.append(platformHit(sha1Of(irisBytes), QStringLiteral("YL57xq9U")));
            }
            if (sha1s.contains(sha1Of(sodiumBytes))) {
                entries.append(platformHit(sha1Of(sodiumBytes), QStringLiteral("AANobbMI")));
            }
            if (sha1s.contains(sha1Of(terraBytes))) {
                entries.append(platformHit(sha1Of(terraBytes), QStringLiteral("kkmrDlKT")));
            }
            return entries;
        };
        platform.lookupCurseForge = [&](const QStringList &, QString *problem) {
            if (problem != nullptr) problem->clear();
            return QList<AgentModCompat::PlatformEntry>{
                platformHit(sha1Of(bopBytes), QStringLiteral("220318"))};
        };
        platform.versions = [&](const QString &projectId, const QString &source) {
            AgentUpgradePreflight::VersionAnswer answer;
            if (source == QStringLiteral("curseforge") && projectId == QStringLiteral("220318")) {
                answer.versions = {release(QStringLiteral("bop-262"), QStringLiteral("26.2.0"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"),
                                           {requiredDependency(QStringLiteral("565956"))})};
            } else if (source == QStringLiteral("curseforge") && projectId == QStringLiteral("565956")) {
                ResourceCatalog::VersionEntry cfTerra = release(
                    QStringLiteral("terra-cf-262"), QStringLiteral("26.2.0.0.2"),
                    QStringLiteral("26.2"), QStringLiteral("fabric"));
                cfTerra.files[0].filename = QStringLiteral("TerraBlender-fabric-26.2-26.2.0.0.2.jar");
                cfTerra.files[0].sha1 = QString(40, QLatin1Char('3'));
                answer.versions = {cfTerra};
            } else if (projectId == QStringLiteral("kkmrDlKT")) {
                ResourceCatalog::VersionEntry mrTerra = release(
                    QStringLiteral("terra-mr-262"), QStringLiteral("26.2.0.0.2"),
                    QStringLiteral("26.2"), QStringLiteral("fabric"));
                mrTerra.files[0].filename = QStringLiteral("TerraBlender-fabric-26.2-26.2.0.0.2.jar");
                mrTerra.files[0].sha1 = QString(40, QLatin1Char('2'));
                answer.versions = {mrTerra};
            } else if (projectId == QStringLiteral("YL57xq9U")) {
                ResourceCatalog::Dependency pin = requiredDependency(QStringLiteral("AANobbMI"));
                pin.versionId = QStringLiteral("xJZxADzI");
                answer.versions = {release(QStringLiteral("gxZWWnKH"), QStringLiteral("1.11.4"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"), {pin})};
            } else if (projectId == QStringLiteral("AANobbMI")) {
                answer.versions = {release(QStringLiteral("ptevCkYt"), QStringLiteral("0.9.4"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric")),
                                   release(QStringLiteral("xJZxADzI"), QStringLiteral("0.9.2"),
                                           QStringLiteral("26.2"), QStringLiteral("fabric"))};
            }
            return answer;
        };
        const AgentUpgradePreflight::Result result = AgentUpgradePreflight::run(request, platform);
        const QJsonObject data = result.data;
        const QJsonObject sodium = findRow(data.value(QStringLiteral("mods")).toArray(),
                                           QStringLiteral("AANobbMI"));
        check(result.problem.isEmpty() && data.value(QStringLiteral("solvable")).toBool() &&
                  sodium.value(QStringLiteral("versionId")).toString() == QStringLiteral("xJZxADzI") &&
                  sodium.value(QStringLiteral("pinnedVersionId")).toString() ==
                      QStringLiteral("xJZxADzI") &&
                  !sodium.value(QStringLiteral("fromDependency")).toBool(),
              "升级预检：iris.jar 排在 sodium.jar 前时 Sodium 仍留在 mods[] 且保留精确锁来源",
              QString::fromUtf8(QJsonDocument(sodium).toJson(QJsonDocument::Compact)));
        const QJsonObject cfTerra = findRow(data.value(QStringLiteral("dependencies")).toArray(),
                                            QStringLiteral("565956"));
        check(cfTerra.value(QStringLiteral("status")).toString() ==
                      QStringLiteral("already_installed") &&
                  !cfTerra.value(QStringLiteral("details")).toArray().isEmpty(),
              "升级预检：跨平台去重行透出 details 说明已合并跳过",
              QString::fromUtf8(QJsonDocument(cfTerra).toJson(QJsonDocument::Compact)));
    }
}
