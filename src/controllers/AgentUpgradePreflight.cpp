/**
 * @file AgentUpgradePreflight.cpp
 * @brief 升级预检的实现（见 .hpp）：认项目号 → 问目标版本下的发行版 → `planModInstall()` 展开闭包。
 */

#include "AgentUpgradePreflight.hpp"

#include "presets/PresetCompatibility.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QSet>

namespace AgentUpgradePreflight {

namespace {

constexpr qint64 kMaxHashBytes = 512ll * 1024 * 1024;  ///< 单文件哈希上限（与模组工具同一档）
constexpr int kRowLimit = 200;                          ///< 每个数组最多回多少行

QString tr(const char *text) {
    return QCoreApplication::translate("AgentUpgradePreflight", text);
}

/// 单文件的 SHA-1（小写十六进制）。读不动回空串。
QString sha1OfFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(1024 * 1024);
        if (chunk.isEmpty()) break;
        hash.addData(chunk);
    }
    return QString::fromLatin1(hash.result().toHex());
}

QString statusKey(Presets::ModInstallStatus status) {
    switch (status) {
    case Presets::ModInstallStatus::Download: return QStringLiteral("replace");
    case Presets::ModInstallStatus::AlreadyInstalled: return QStringLiteral("already_installed");
    case Presets::ModInstallStatus::Missing: return QStringLiteral("missing");
    case Presets::ModInstallStatus::Unknown: return QStringLiteral("unknown");
    case Presets::ModInstallStatus::Incompatible: return QStringLiteral("incompatible");
    case Presets::ModInstallStatus::AlternativeNeedsConfirm: return QStringLiteral("needs_confirm");
    case Presets::ModInstallStatus::Blocked: return QStringLiteral("blocked");
    }
    return QStringLiteral("unknown");
}

struct LocalFile {
    QString fileName;
    QString path;
    bool enabled = true;
    QString sha1;
};

struct Root {
    LocalFile file;
    QString projectId;
    QString source;
};

QJsonObject rowJson(const Presets::ModInstallRow &row, const QString &status,
                    const QString &problem) {
    QJsonObject object{{QStringLiteral("projectId"), row.reference.projectId},
                       {QStringLiteral("source"), row.reference.platform},
                       {QStringLiteral("title"), row.title},
                       {QStringLiteral("status"), status},
                       {QStringLiteral("required"), row.required},
                       {QStringLiteral("fromDependency"), row.fromDependency}};
    if (!problem.isEmpty()) object.insert(QStringLiteral("problem"), problem);
    if (!row.version.id.isEmpty()) {
        object.insert(QStringLiteral("versionId"), row.version.id);
        object.insert(QStringLiteral("versionNumber"), row.version.versionNumber);
    }
    if (!row.file.filename.isEmpty()) {
        object.insert(QStringLiteral("fileName"), row.file.filename);
        object.insert(QStringLiteral("size"), double(row.file.size));
    }
    return object;
}

}  // namespace

Result run(const Request &request, const Platform &platform) {
    Result result;
    const QString modsDir = request.modsDir.trimmed();
    if (modsDir.isEmpty() || !QDir(modsDir).exists()) {
        result.problem = tr("找不到源实例的 mods 目录，无法预检。");
        return result;
    }
    const QString gameVersion = request.gameVersion.trimmed();
    if (gameVersion.isEmpty()) {
        result.problem = tr("目标游戏版本为空，无法预检。");
        return result;
    }
    const QString loader = Presets::normalizeCompatibilityLoader(request.loader);
    QStringList notes;
    bool truncated = false;

    // ---------- 1. 清单与 SHA-1（只读）----------
    QList<LocalFile> files;
    {
        const QDir dir(modsDir);
        const QFileInfoList entries = dir.entryInfoList(
            {QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")},
            QDir::Files | QDir::NoDotAndDotDot, QDir::Name);
        QElapsedTimer clock;
        clock.start();
        for (const QFileInfo &info : entries) {
            if (files.size() >= qMax(1, request.maxFiles)) {
                truncated = true;
                break;
            }
            LocalFile file;
            file.fileName = info.fileName();
            file.path = info.absoluteFilePath();
            file.enabled = !file.fileName.endsWith(QStringLiteral(".disabled"),
                                                   Qt::CaseInsensitive);
            if (info.size() > kMaxHashBytes || clock.elapsed() > request.hashBudgetMs) {
                truncated = true;  // 超大文件 / 超预算：不算损坏，只是没哈希、认不出项目号
            } else {
                file.sha1 = sha1OfFile(file.path);
            }
            files.append(file);
        }
    }

    // ---------- 2. 认项目号：先 Modrinth，再 CurseForge 指纹 ----------
    QHash<QString, AgentModCompat::PlatformEntry> bySha1;
    QHash<QString, QString> sourceBySha1;
    QStringList sha1s;
    for (const LocalFile &file : std::as_const(files)) {
        const QString sha1 = file.sha1.trimmed().toLower();
        if (!file.enabled || sha1.isEmpty() || sha1s.contains(sha1)) continue;
        sha1s.append(sha1);
    }
    if (platform.lookupModrinth && !sha1s.isEmpty()) {
        QString problem;
        const QList<AgentModCompat::PlatformEntry> entries =
            platform.lookupModrinth(sha1s, &problem);
        for (const AgentModCompat::PlatformEntry &entry : entries) {
            const QString sha1 = entry.sha1.trimmed().toLower();
            if (sha1.isEmpty() || entry.projectId.isEmpty()) continue;
            bySha1.insert(sha1, entry);
            sourceBySha1.insert(sha1, QStringLiteral("modrinth"));
        }
        if (!problem.isEmpty()) notes.append(problem);
    }
    if (platform.lookupCurseForge) {
        QStringList pending;
        for (const LocalFile &file : std::as_const(files)) {
            const QString sha1 = file.sha1.trimmed().toLower();
            if (!file.enabled || sha1.isEmpty() || bySha1.contains(sha1)) continue;
            pending.append(file.path);
        }
        if (!pending.isEmpty()) {
            QString problem;
            const QList<AgentModCompat::PlatformEntry> entries =
                platform.lookupCurseForge(pending, &problem);
            for (const AgentModCompat::PlatformEntry &entry : entries) {
                const QString sha1 = entry.sha1.trimmed().toLower();
                if (sha1.isEmpty() || entry.projectId.isEmpty() || bySha1.contains(sha1)) continue;
                bySha1.insert(sha1, entry);
                sourceBySha1.insert(sha1, QStringLiteral("curseforge"));
            }
            if (!problem.isEmpty()) notes.append(problem);
        }
    }

    // ---------- 3. 根引用：每个认得出项目号的启用文件一条 ----------
    QList<Root> roots;
    QStringList unidentified;
    QStringList disabled;
    for (const LocalFile &file : std::as_const(files)) {
        if (!file.enabled) {
            disabled.append(file.fileName);
            continue;
        }
        const QString sha1 = file.sha1.trimmed().toLower();
        const auto it = bySha1.constFind(sha1);
        if (sha1.isEmpty() || it == bySha1.constEnd()) {
            unidentified.append(file.fileName);
            continue;
        }
        roots.append({file, it->projectId, sourceBySha1.value(sha1, QStringLiteral("modrinth"))});
    }

    QHash<QString, Presets::ModResolveInput> answers;
    QHash<QString, QStringList> filesByKey;
    const auto fetch = [&](const Presets::ModReference &reference) {
        const QString key = reference.key();
        if (key.isEmpty() || answers.contains(key)) return;
        Presets::ModResolveInput answer;
        answer.reference = reference;
        answer.queried = true;
        if (platform.versions) {
            const VersionAnswer version = platform.versions(reference.projectId, reference.platform);
            answer.versions = version.versions;
            answer.queryFailed = version.queryFailed;
            answer.queryProblem = version.problem;
        } else {
            answer.queryFailed = true;
            answer.queryProblem = tr("平台版本查询未接入。");
        }
        answers.insert(key, answer);
    };
    QList<Presets::ModResolveInput> references;
    for (const Root &root : std::as_const(roots)) {
        Presets::ModReference reference;
        reference.platform = root.source;
        reference.projectId = root.projectId;
        reference.name = root.file.fileName;  // 名字只作提示；身份是平台项目号
        reference.required = true;
        const QString key = reference.key();
        if (key.isEmpty()) {
            unidentified.append(root.file.fileName);
            continue;
        }
        filesByKey[key].append(root.file.fileName);
        if (answers.contains(key)) continue;  // 同一个项目被多个文件认领：只算一条
        fetch(reference);
        references.append(answers.value(key));
    }

    // ---------- 4. 依赖闭包：缺哪条问哪条，直到不再变大 ----------
    Presets::ModInstallPlan plan;
    bool answersTruncated = false;
    const int maxAnswers = qMax(1, request.maxAnswers);
    for (int pass = 0; pass <= maxAnswers; ++pass) {
        Presets::ModInstallRequest installRequest;
        installRequest.gameVersion = gameVersion;
        installRequest.loader = loader;
        installRequest.references = references;
        installRequest.maxDependencyDepth = qMax(1, request.maxDependencyDepth);
        for (auto it = answers.constBegin(); it != answers.constEnd(); ++it) {
            if (it->queried && !it->queryFailed) {
                installRequest.dependencyAnswers.insert(it.key(), it->versions);
            }
        }
        plan = Presets::planModInstall(installRequest);
        bool fetched = false;
        for (const Presets::ModInstallRow &row : std::as_const(plan.rows)) {
            if (row.key.isEmpty() || answers.contains(row.key)) continue;
            if (answers.size() >= maxAnswers) {
                answersTruncated = true;
                break;
            }
            fetch(row.reference);
            fetched = true;
        }
        if (!fetched) break;
    }
    if (answersTruncated) {
        truncated = true;
        notes.append(tr("依赖展开达到 %1 项上限，未继续展开。").arg(maxAnswers));
    }

    // ---------- 5. 结果 ----------
    QHash<QString, QStringList> parentsByKey;
    for (const Presets::ModInstallRow &row : std::as_const(plan.rows)) {
        const QString platform = row.key.section(QLatin1Char(':'), 0, 0);
        for (const ResourceCatalog::Dependency &dependency : row.version.dependencies) {
            if (!dependency.required() || dependency.projectId.trimmed().isEmpty()) continue;
            const QString depKey = platform + QLatin1Char(':') + dependency.projectId.trimmed();
            if (!parentsByKey[depKey].contains(row.title)) parentsByKey[depKey].append(row.title);
        }
    }
    const auto problemOf = [&](const Presets::ModInstallRow &row) {
        const auto it = answers.constFind(row.key);
        if (it != answers.constEnd() && it->queryFailed && !it->queryProblem.trimmed().isEmpty()) {
            return it->queryProblem.trimmed();
        }
        return row.problem;
    };

    QJsonArray mods;
    QJsonArray dependencies;
    QJsonArray unresolved;
    int replaceCount = 0;
    int dependencyCount = 0;
    for (const Presets::ModInstallRow &row : std::as_const(plan.rows)) {
        const QString status = statusKey(row.status);
        const QString problem = problemOf(row);
        QJsonObject object = rowJson(row, status, problem);
        if (row.fromDependency) {
            ++dependencyCount;
            object.insert(QStringLiteral("requiredBy"),
                          QJsonArray::fromStringList(parentsByKey.value(row.key)));
            if (dependencies.size() < kRowLimit) dependencies.append(object);
        } else {
            if (row.status == Presets::ModInstallStatus::Download) ++replaceCount;
            object.insert(QStringLiteral("files"),
                          QJsonArray::fromStringList(filesByKey.value(row.key)));
            if (mods.size() < kRowLimit) mods.append(object);
        }
        if (!row.isFailure()) continue;
        QJsonObject blocked = object;
        blocked.insert(QStringLiteral("kind"),
                       row.fromDependency ? QStringLiteral("dependency")
                                          : QStringLiteral("mod"));
        blocked.insert(QStringLiteral("options"),
                       QJsonArray::fromStringList(row.fromDependency
                                                      ? QStringList{QStringLiteral("drop_dependent_mod"),
                                                                    QStringLiteral("find_alternative")}
                                                      : QStringList{QStringLiteral("keep"),
                                                                    QStringLiteral("disable"),
                                                                    QStringLiteral("find_alternative")}));
        if (unresolved.size() < kRowLimit) unresolved.append(blocked);
    }
    if (plan.rows.size() > kRowLimit) truncated = true;

    const bool solvable = plan.ok;
    QJsonObject counts{{QStringLiteral("mods"), mods.size()},
                       {QStringLiteral("replace"), replaceCount},
                       {QStringLiteral("dependencies"), dependencyCount},
                       {QStringLiteral("unresolved"), unresolved.size()},
                       {QStringLiteral("unidentified"), unidentified.size()},
                       {QStringLiteral("disabled"), disabled.size()}};
    QString summary;
    if (solvable) {
        summary = tr("可解：%1 个模组在 %2 / %3 下有平台发行版，依赖闭包 %4 项全部可解。")
                      .arg(replaceCount)
                      .arg(gameVersion, loader.isEmpty() ? tr("原版") : loader)
                      .arg(dependencyCount);
    } else {
        summary = tr("不可解：%1 项在 %2 / %3 下没有可用的发行版或前置（见 unresolved）。")
                      .arg(unresolved.size())
                      .arg(gameVersion, loader.isEmpty() ? tr("原版") : loader);
    }
    if (!unidentified.isEmpty()) {
        notes.append(tr("平台未能识别 %1 个文件的项目号，升级向导将按未识别处理（保留或禁用）。")
                         .arg(unidentified.size()));
    }

    result.data = QJsonObject{
        {QStringLiteral("target"),
         QJsonObject{{QStringLiteral("gameVersion"), gameVersion},
                     {QStringLiteral("loader"), loader}}},
        {QStringLiteral("solvable"), solvable},
        {QStringLiteral("summary"), summary},
        {QStringLiteral("counts"), counts},
        {QStringLiteral("mods"), mods},
        {QStringLiteral("dependencies"), dependencies},
        {QStringLiteral("unresolved"), unresolved},
        {QStringLiteral("unidentified"), QJsonArray::fromStringList(unidentified.mid(0, kRowLimit))},
        {QStringLiteral("disabled"), QJsonArray::fromStringList(disabled.mid(0, kRowLimit))},
        {QStringLiteral("conflicts"), QJsonArray::fromStringList(plan.conflicts)},
        {QStringLiteral("notes"), QJsonArray::fromStringList(notes.mid(0, 20))},
        {QStringLiteral("truncated"), truncated},
        {QStringLiteral("readOnly"), true}};
    return result;
}

}  // namespace AgentUpgradePreflight
