/**
 * @file AgentLauncherToolsLoader.cpp
 * @brief `AgentLauncherTools` 的加载器查询、安装、切换与回滚（见 .hpp）。
 *
 * 查询只认宿主给出的版本与状态；安装是独立的版本目录；切换只改实例 json 的
 * `inheritsFrom`，先存可校验快照；回滚只恢复那一份 json，共享目录一律保留。
 */

#include "AgentLauncherTools.hpp"

#include "AgentApprovalPolicy.hpp"
#include "AgentDiagnosticProjection.hpp"
#include "AgentLauncherToolsInternals.hpp"
#include "AgentLoaderInstall.hpp"
#include "AgentLoaderTransaction.hpp"

#include "manage/InstanceMetaFile.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStringList>

using namespace AgentLauncherToolsInternals;

namespace {

AgentApprovalPolicy::Context policyContext(const AgentToolContext &context, bool strictEgress) {
    AgentApprovalPolicy::Context policy;
    policy.sessionId = context.sessionId;
    policy.instanceId = context.instanceId;
    policy.strictEgress = strictEgress;
    policy.permissionMode = context.permissionMode;
    policy.checkPreconditions = false;
    return policy;
}

/// 核心键：扁平替换时整份从目标加载器目录接管，源实例里同名的一律不保留。
///
/// 不保留的理由是 `VersionInheritance::mergeLibraries()` 的「子赢」规则：只往扁平 json 里
/// 写一个 `inheritsFrom`，实例自己那份旧 `libraries` 会把父目录的新坐标盖回去，
/// 结果是切完加载器版本号没变。
const QStringList &coreJsonKeys() {
    static const QStringList keys{QStringLiteral("id"),
                                  QStringLiteral("inheritsFrom"),
                                  QStringLiteral("jar"),
                                  QStringLiteral("libraries"),
                                  QStringLiteral("mainClass"),
                                  QStringLiteral("arguments"),
                                  QStringLiteral("downloads"),
                                  QStringLiteral("assetIndex"),
                                  QStringLiteral("assets"),
                                  QStringLiteral("clientVersion"),
                                  QStringLiteral("javaVersion"),
                                  QStringLiteral("logging"),
                                  QStringLiteral("minimumLauncherVersion"),
                                  QStringLiteral("releaseTime"),
                                  QStringLiteral("time"),
                                  QStringLiteral("complianceLevel"),
                                  QStringLiteral("type")};
    return keys;
}

QString sha1OfFilePath(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    QCryptographicHash hash(QCryptographicHash::Sha1);
    if (!hash.addData(&file)) return QString();
    return QString::fromLatin1(hash.result().toHex());
}

/// 原子拷贝（`QSaveFile`）：中途失败不会留半份 jar 在盘上。
bool copyFileAtomic(const QString &source, const QString &target, QString *problem) {
    QFile in(source);
    if (!in.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools", "读不了 %1：%2")
                           .arg(QFileInfo(source).fileName(), in.errorString());
        }
        return false;
    }
    QDir().mkpath(QFileInfo(target).absolutePath());
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools", "写不了 %1：%2")
                           .arg(QFileInfo(target).fileName(), out.errorString());
        }
        return false;
    }
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    while (!in.atEnd()) {
        const qint64 read = in.read(buffer.data(), buffer.size());
        if (read < 0) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentLauncherTools", "读 %1 失败。")
                               .arg(QFileInfo(source).fileName());
            }
            return false;
        }
        if (read == 0) break;
        if (out.write(buffer.constData(), read) != read) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentLauncherTools", "写 %1 失败。")
                               .arg(QFileInfo(target).fileName());
            }
            return false;
        }
    }
    if (!out.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools", "写 %1 失败：%2")
                           .arg(QFileInfo(target).fileName(), out.errorString());
        }
        return false;
    }
    return true;
}

/// 种类键 → `wtfml.meta` 里 `loaderName` 那一格的写法（与 `VersionManager::loaderDisplayName()` 一致）。
QString loaderDisplayNameFor(const QString &kind) {
    const QString key = kind.trimmed().toLower();
    if (key.contains(QLatin1String("neoforge"))) return QStringLiteral("NeoForge");
    if (key.contains(QLatin1String("quilt"))) return QStringLiteral("Quilt");
    if (key.contains(QLatin1String("forge"))) return QStringLiteral("Forge");
    if (key.contains(QLatin1String("fabric"))) return QStringLiteral("Fabric");
    return QString();
}

}  // namespace

AgentToolResult AgentLauncherTools::handleLoaderListVersions(const Agent::ToolCall &call,
                                                               const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString loader = call.arguments.value(QStringLiteral("loader")).toString();
    const QString minecraftVersion =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString();
    QStringList versions;
    QList<bool> stable;
    QString problem;
    if (!m_host->loaderVersions(context.instanceId, loader, minecraftVersion, &versions, &stable,
                                &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    QJsonArray array;
    for (int i = 0; i < versions.size(); ++i) {
        array.append(QJsonObject{{QStringLiteral("version"), versions.at(i)},
                                 {QStringLiteral("stable"), stable.value(i, false)}});
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.listVersions"),
                QStringLiteral("%1 loader version(s)").arg(versions.size()));
    const QString newest = versions.isEmpty() ? QString() : versions.constFirst();
    const QJsonObject data{{QStringLiteral("count"), int(versions.size())},
                           {QStringLiteral("newest"), newest},
                           {QStringLiteral("versions"), array},
                           {QStringLiteral("evidence"), evidenceJson(evidence)}};
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "加载器版本列表"),
                       QCoreApplication::translate("AgentLauncherTools",
                                                   "共 %1 个可用加载器版本，最新为 %2")
                           .arg(versions.size())
                           .arg(newest),
                       newest, data);
}

AgentToolResult AgentLauncherTools::handleLoaderInspect(const Agent::ToolCall &call,
                                                        const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    // 实例那一栏先摆出来：模型问"这个实例到底是什么版本、什么加载器"时，一个接口答完，
    // 不必再去拼 instance.context 与别的工具。版本来源与冲突一起给，缺的时候不静默。
    QJsonObject data;
    AgentDiagnosticProjection::InstanceFacts facts;
    QString problem;
    if (!m_host->instanceFacts(context.instanceId, &facts, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    data = facts.toJson();
    if (data.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "实例不存在，或无法读取其版本信息。"),
                           QStringLiteral("not_found"));
    }
    // 显式传版本时用它查；没传就用实例自己的（它能解析出来才有得查）。
    const QString explicitGame =
        call.arguments.value(QStringLiteral("minecraftVersion")).toString().trimmed();
    const QString targetGame = explicitGame.isEmpty()
                                   ? data.value(QStringLiteral("minecraftVersion")).toString()
                                   : explicitGame;
    data.insert(QStringLiteral("queriedMinecraftVersion"), targetGame);
    data.insert(QStringLiteral("minecraftVersionExplicit"), !explicitGame.isEmpty());
    // 能不能装看**真实**条件：会话只读、宿主没接上、这个版本不在可用列表里，三者任一成立就是装不了。
    // 以前这里写死 `canInstall=false` 与「本会话只读」，模型于是永远不去调 loader.install。
    const bool sessionWritable = !context.readOnly && m_host != nullptr;

    // 版本认不出来或来源互相矛盾：报明确原因，不拿猜的版本去查列表（那会得到
    // 「这个版本没有可用版本」的假结论，模型接着就会去猜版本号）。
    if (targetGame.isEmpty() || data.contains(QStringLiteral("versionConflicts"))) {
        data.insert(QStringLiteral("available"), false);
        data.insert(QStringLiteral("canInstall"), false);
        if (!sessionWritable) {
            data.insert(QStringLiteral("requiredCapability"), QStringLiteral("loader.install"));
        }
        data.insert(QStringLiteral("note"),
                    data.contains(QStringLiteral("versionConflicts"))
                        ? QStringLiteral("实例的 Minecraft 版本来源互相矛盾，停止比对加载器版本。")  // i18n-ignore
                        : QStringLiteral("认不出这个实例的 Minecraft 版本，无法比对加载器版本。")  // i18n-ignore
        );
        return deliverRead(
            context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
            QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
            QCoreApplication::translate("AgentLauncherTools", "加载器升级检查"),
            data.value(QStringLiteral("note")).toString(), targetGame, data);
    }

    QStringList versions;
    QList<bool> stable;
    if (!m_host->loaderVersions(context.instanceId, QString(), explicitGame, &versions, &stable,
                                &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString wanted = call.arguments.value(QStringLiteral("targetVersion")).toString().trimmed();
    const QString target = wanted.isEmpty() ? (versions.isEmpty() ? QString() : versions.constFirst())
                                            : wanted;
    const bool available = versions.contains(target);
    // 版本号比较只用来回答"是不是比现在新"，判据是索引位置（列表新到旧），不做字符串大小比较。
    const QString currentLoaderVersion =
        data.value(QStringLiteral("loader")).toObject().value(QStringLiteral("version")).toString().trimmed();
    const int targetIndex = versions.indexOf(target);
    const int currentIndex =
        currentLoaderVersion.isEmpty() ? -1 : versions.indexOf(currentLoaderVersion);
    // 两个都认得出来才比；当前版本不在列表里（比列表最旧的那条还旧、或列表不完整）时
    // 如实说比不了，不拿字符串大小去猜。
    const bool newerKnown = targetIndex >= 0 && currentIndex >= 0;
    data.insert(QStringLiteral("targetVersion"), target);
    data.insert(QStringLiteral("available"), available);
    data.insert(QStringLiteral("candidateCount"), int(versions.size()));
    data.insert(QStringLiteral("currentLoaderVersion"), currentLoaderVersion);
    data.insert(QStringLiteral("isNewer"), newerKnown && targetIndex < currentIndex);
    data.insert(QStringLiteral("isNewerKnown"), newerKnown);
    // 能不能装看**真实**条件：会话只读、宿主没接上、这个版本不在可用列表里，三者任一成立就是装不了。
    // 以前这里写死 `canInstall=false` 与「本会话只读」，模型于是永远不去调 loader.install。
    const bool canInstall = sessionWritable && available;
    data.insert(QStringLiteral("canInstall"), canInstall);
    if (!sessionWritable) {
        data.insert(QStringLiteral("requiredCapability"), QStringLiteral("loader.install"));
    }
    QString note;
    if (!sessionWritable) {
        note = QStringLiteral("本会话只读：能查、能比，装/回滚要走启动器自己的安装流程。");  // i18n-ignore
    } else if (!available) {
        note = QStringLiteral("加载器 %1 不在可用列表里，装不了；先用 loader.listVersions 确认版本号。")  // i18n-ignore
                   .arg(target);
    } else {
        note = QStringLiteral("可以装：依次调 loader.install(loaderVersion=\"%1\") 装成独立版本目录，"  // i18n-ignore
                              "再调 loader.attach(loaderId=…) 切到当前实例，最后用 loader.verify 核对；"  // i18n-ignore
                              "切换前会先存快照，可用 loader.rollback 还原。")  // i18n-ignore
                   .arg(target);
    }
    data.insert(QStringLiteral("note"), note);
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.inspect"),
                QStringLiteral("target %1 available=%2")
                    .arg(target)
                    .arg(available ? QStringLiteral("yes") : QStringLiteral("no")));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    return deliverRead(context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
                       QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
                       QCoreApplication::translate("AgentLauncherTools", "加载器升级检查"),
                       available
                           ? QCoreApplication::translate("AgentLauncherTools",
                                                         "加载器 %1 在可用列表中，可以安装")
                                 .arg(target)
                           : QCoreApplication::translate("AgentLauncherTools",
                                                         "加载器 %1 不在可用列表中")
                                 .arg(target),
                       target, data);
}

AgentToolResult AgentLauncherTools::handleLoaderInstall(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString version =
        call.arguments.value(QStringLiteral("loaderVersion")).toString().trimmed();
    if (version.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "要装哪个加载器版本？先用 loader.listVersions 查。"),
                           QStringLiteral("invalid_arguments"));
    }
    QString loaderKind = call.arguments.value(QStringLiteral("loader")).toString().trimmed();
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (loaderKind.isEmpty()) loaderKind = status.value(QStringLiteral("loaderType")).toString();
    const QString minecraftVersion = status.value(QStringLiteral("minecraftVersion")).toString();
    if (minecraftVersion.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate(
                               "AgentLauncherTools",
                               "无法识别此实例的 Minecraft 版本，不能安装加载器。"),
                           QStringLiteral("missing_required_context"));
    }
    // 先确认这个版本真的在可用列表里：装一个不存在的版本只会得到一句安装器报错。
    QStringList versions;
    QList<bool> stable;
    if (!m_host->loaderVersions(context.instanceId, loaderKind, minecraftVersion, &versions,
                                &stable, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    if (!versions.contains(version)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "%1 不在 %2（Minecraft %3）的可用版本列表中。")
                               .arg(version, loaderKind, minecraftVersion),
                           QStringLiteral("invalid_arguments"));
    }

    Pending pending;
    pending.kind = Pending::Kind::LoaderInstall;
    pending.call = call;
    pending.context = context;
    pending.loaderKind = loaderKind;
    pending.loaderVersion = version;
    pending.minecraftVersion = minecraftVersion;
    pending.egress = writeEgress();
    const QString summary = QCoreApplication::translate(
                                "AgentLauncherTools",
                                "安装 %1 %2（Minecraft %3）：新的独立版本目录，不动现有实例")
                                .arg(loaderKind, version, minecraftVersion);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "安装加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "会写入 versions/ 与共享 libraries/；旧加载器目录保留。"
                                    "Auto-safe 不覆盖这一类操作。"),
        QString(),
        QCoreApplication::translate("AgentLauncherTools", "安装失败不会改动任何实例配置。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleLoaderAttach(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString loaderId = call.arguments.value(QStringLiteral("loaderId")).toString().trimmed();
    if (loaderId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "缺少 loaderId。"),
                           QStringLiteral("invalid_arguments"));
    }
    // 目标目录必须在：没有那份 json 的 id 切过去就是"实例点不动"。
    if (!QFileInfo::exists(AppPaths::versionJsonPath(loaderId))) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "加载器目录 %1 里没有版本 json，"
                                                       "先用 loader.install 装好。")
                               .arg(loaderId),
                           QStringLiteral("not_found"));
    }
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString current = status.value(QStringLiteral("loaderId")).toString();
    if (current == loaderId) {
        AgentToolResult result;
        result.status = AgentToolResult::Status::Ok;
        result.summary = QCoreApplication::translate("AgentLauncherTools",
                                                     "实例已经挂在这个加载器上，无需切换。");
        result.data = QJsonObject{{QStringLiteral("loaderId"), loaderId},
                                  {QStringLiteral("changed"), false}};
        return result;
    }
    // 扁平实例没有 `inheritsFrom` 可比（那一格永远是空的），所以幂等判据换成
    // “当前加载器类型 + 版本”与目标目录里那个完全一致：一致就不重写整份核心。
    const QString currentType = status.value(QStringLiteral("loaderType")).toString().trimmed();
    const QString currentVersion = status.value(QStringLiteral("loaderVersion")).toString().trimmed();
    if (current.isEmpty() && !currentType.isEmpty() && !currentVersion.isEmpty()) {
        QFile targetFile(AppPaths::versionJsonPath(loaderId));
        QString targetKind;
        QString targetVersion;
        if (targetFile.open(QIODevice::ReadOnly)) {
            AgentLoaderInstall::detectLoader(QJsonDocument::fromJson(targetFile.readAll()).object(),
                                             &targetKind, &targetVersion);
            targetFile.close();
        }
        if (!targetVersion.isEmpty() &&
            targetVersion.compare(currentVersion, Qt::CaseInsensitive) == 0 &&
            (targetKind.isEmpty() || currentType.contains(targetKind, Qt::CaseInsensitive))) {
            AgentToolResult result;
            result.status = AgentToolResult::Status::Ok;
            result.summary = QCoreApplication::translate(
                "AgentLauncherTools", "实例已经是 %1 %2，无需切换。")
                                 .arg(currentType, currentVersion);
            result.data = QJsonObject{{QStringLiteral("loaderId"), loaderId},
                                      {QStringLiteral("loaderType"), currentType},
                                      {QStringLiteral("loaderVersion"), currentVersion},
                                      {QStringLiteral("changed"), false}};
            return result;
        }
    }
    Pending pending;
    pending.kind = Pending::Kind::LoaderAttach;
    pending.call = call;
    pending.context = context;
    pending.loaderId = loaderId;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "把实例切到加载器 %1（现在挂在 %2 上）")
            .arg(loaderId,
                 current.isEmpty() ? (currentType.isEmpty()
                                          ? QCoreApplication::translate("AgentLauncherTools", "原版")
                                          : QCoreApplication::translate("AgentLauncherTools",
                                                                        "%1 %2")
                                                .arg(currentType, currentVersion))
                                   : current);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "切换实例加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "扁平实例会原子替换整份版本 json（libraries / mainClass / 参数）"
                                    "并同步 wtfml.meta，继承型实例只改 inheritsFrom；改之前先存"
                                    "可校验快照，旧加载器目录与 libraries 都保留。"),
        QString(),
        QCoreApplication::translate("AgentLauncherTools", "快照存好并校验通过之后才会动文件。"),
        pending.egress);
}

AgentToolResult AgentLauncherTools::handleLoaderVerify(const Agent::ToolCall &call,
                                                       const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    QJsonObject status;
    QString problem;
    if (!m_host->loaderStatus(context.instanceId, &status, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem, QStringLiteral("not_found"));
    }
    const QString expect =
        call.arguments.value(QStringLiteral("expectLoaderVersion")).toString().trimmed();
    QJsonObject data = status;
    const QString loaderId = status.value(QStringLiteral("loaderId")).toString();
    const QString loaderType = status.value(QStringLiteral("loaderType")).toString();
    const bool jsonExists = status.value(QStringLiteral("jsonExists")).toBool();
    // 宿主给 `layout` 就用它；老宿主（测试夹具）没这一格时按字段现推：
    // 挂了外部目录 = inherited；没有 `inheritsFrom` 但认得出加载器 = **flat**（扁平自包含目录）。
    QString layout = status.value(QStringLiteral("layout")).toString();
    if (layout.isEmpty()) {
        layout = !loaderId.isEmpty() ? QStringLiteral("inherited")
                 : (!loaderType.isEmpty() && jsonExists) ? QStringLiteral("flat")
                                                         : QStringLiteral("vanilla");
        data.insert(QStringLiteral("layout"), layout);
    }
    const bool flat = layout == QStringLiteral("flat");
    // 扁平实例没有“外部加载器目录”可查：json 在、加载器认得出来就是可用。
    // 以前只看 `loaderDirExists`，于是扁平实例一律被报成「没有可用的加载器目录」。
    const bool reachable = flat ? (jsonExists && !loaderType.isEmpty())
                                : status.value(QStringLiteral("loaderDirExists")).toBool();
    data.insert(QStringLiteral("loaderAvailable"), reachable);
    if (!expect.isEmpty()) {
        const QString actual = status.value(QStringLiteral("loaderVersion")).toString();
        data.insert(QStringLiteral("expectLoaderVersion"), expect);
        data.insert(QStringLiteral("matches"),
                    !actual.isEmpty() && actual.compare(expect, Qt::CaseInsensitive) == 0);
        if (actual.isEmpty()) {
            data.insert(QStringLiteral("note"),
                        QCoreApplication::translate("AgentLauncherTools",
                                                    "读不到加载器版本（版本 json 的 libraries 里"
                                                    "没有可认的加载器坐标），只能按目录名核对。"));
        }
    }
    QList<AgentDiagnosticProjection::Evidence> evidence;
    addEvidence(&evidence, QStringLiteral("tool"), QStringLiteral("loader.verify"),
                QStringLiteral("loaderId=%1 layout=%2")
                    .arg(loaderId, layout));
    data.insert(QStringLiteral("evidence"), evidenceJson(evidence));
    const QString summary =
        reachable ? (flat ? QCoreApplication::translate("AgentLauncherTools",
                                                        "实例自带加载器（扁平目录）：%1 %2")
                                .arg(loaderType, status.value(QStringLiteral("loaderVersion")).toString())
                          : QCoreApplication::translate("AgentLauncherTools", "加载器目录在：%1")
                                .arg(loaderId))
                  : QCoreApplication::translate("AgentLauncherTools",
                                                "实例没有可用的加载器目录（原版或目录丢失）");
    return deliverRead(
        context, call, AgentEgressPolicy::Kind::InstanceMetadata, QString(),
        QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact)),
        QCoreApplication::translate("AgentLauncherTools", "加载器状态"), summary, loaderId, data);
}

AgentToolResult AgentLauncherTools::handleLoaderRollback(const Agent::ToolCall &call,
                                                         const AgentToolContext &context) {
    if (context.instanceId.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools", "会话尚未锁定实例。"),
                           QStringLiteral("missing_required_context"));
    }
    const QString wanted = call.arguments.value(QStringLiteral("recordId")).toString().trimmed();
    const AgentLoaderTransaction::Record record =
        wanted.isEmpty() ? AgentLoaderTransaction::latestForInstance(context.instanceId)
                         : AgentLoaderTransaction::load(wanted);
    if (record.id.isEmpty() || record.instanceId != context.instanceId) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentLauncherTools",
                                                       "这个实例没有可回滚的加载器改动。"),
                           QStringLiteral("not_found"));
    }
    Pending pending;
    pending.kind = Pending::Kind::LoaderRollback;
    pending.call = call;
    pending.context = context;
    pending.recordId = record.id;
    pending.loaderId = record.newLoaderId;
    pending.egress = writeEgress();
    const QString summary =
        QCoreApplication::translate("AgentLauncherTools", "把实例 json 恢复成切换之前（%1 → %2）")
            .arg(record.newLoaderId,
                 record.oldLoaderId.isEmpty()
                     ? QCoreApplication::translate("AgentLauncherTools", "原版")
                     : record.oldLoaderId);
    const AgentApprovalPolicy::Verdict verdict = AgentApprovalPolicy::decide(
        call, policyContext(context, context.strictEgress || m_strictEgress));
    if (verdict.action == AgentApprovalPolicy::Action::Block) {
        return errorResult(Agent::ErrorKind::ToolError, verdict.reason, QStringLiteral("unsupported_operation"));
    }
    return approvalRequired(
        pending, QCoreApplication::translate("AgentLauncherTools", "回滚加载器"), summary,
        QCoreApplication::translate("AgentLauncherTools",
                                    "只恢复记录里那几份文件（版本 json、wtfml.meta、客户端 jar）；"
                                    "新装的加载器目录、libraries、存档与模组都不动。"),
        QString(), QString(), pending.egress);
}

bool AgentLauncherTools::attachLoaderToInstance(const Pending &pending,
                                                AgentToolResult *result, QString *problem) {
    const QString instanceId = pending.context.instanceId;
    const QString relative = QStringLiteral("versions/%1/%1.json").arg(instanceId);
    const QString path = AppPaths::minecraftDir() + QLatin1Char('/') + relative;
    const QString relativeMeta =
        QStringLiteral("versions/%1/%2").arg(instanceId, AppPaths::versionMetaFileName());
    const QString metaPath = AppPaths::versionMetaPath(instanceId);
    QFile file(path);
    const bool existed = file.open(QIODevice::ReadOnly);
    const QByteArray original = existed ? file.readAll() : QByteArray();
    if (existed) file.close();
    const QJsonObject sourceJson =
        existed ? QJsonDocument::fromJson(original).object() : QJsonObject{};
    const QString oldLoaderId = sourceJson.value(QStringLiteral("inheritsFrom")).toString();

    // 目标加载器目录那份 json 是新核心的来源：读不到就不动任何东西。
    QFile targetFile(AppPaths::versionJsonPath(pending.loaderId));
    if (!targetFile.open(QIODevice::ReadOnly)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools",
                                                   "读不了加载器目录 %1 的版本 json。")
                           .arg(pending.loaderId);
        }
        return false;
    }
    const QByteArray targetBytes = targetFile.readAll();
    targetFile.close();
    QJsonParseError parseError;
    const QJsonDocument targetDocument = QJsonDocument::fromJson(targetBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !targetDocument.isObject()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherTools",
                                                   "加载器目录 %1 的版本 json 解析失败。")
                           .arg(pending.loaderId);
        }
        return false;
    }
    const QJsonObject targetJson = targetDocument.object();

    // 目标是扁平自包含目录才走「整份换扁平核心」；目标本身是继承型目录时绝不能剥掉它的
    // `inheritsFrom`（否则会丢掉整个原版库链）。如果源是扁平、目标是继承型，则把源里的旧
    // 核心字段清空，写成干净的薄壳 json 指向目标，避免 `VersionInheritance::mergeLibraries()`
    // 的「子赢」规则把旧加载器坐标盖回去。
    const bool targetIsFlat = targetJson.value(QStringLiteral("inheritsFrom")).toString().isEmpty();
    const bool sourceIsFlat = sourceJson.value(QStringLiteral("inheritsFrom")).toString().isEmpty();
    const bool useFlatReplace = targetIsFlat;

    // 只切加载器、不换游戏版本：目标目录的 `clientVersion` 与实例当前的 Minecraft 版本
    // 不一致时拒绝（那等于把实例整个升级到另一个版本，不是这个工具该做的事）。
    const QString targetClientVersion =
        targetJson.value(QStringLiteral("clientVersion")).toString().trimmed();
    QJsonObject status;
    QString statusProblem;
    const bool haveStatus = m_host != nullptr &&
                            m_host->loaderStatus(instanceId, &status, &statusProblem);
    const QString currentGame = haveStatus ? status.value(QStringLiteral("minecraftVersion")).toString().trimmed()
                                           : QString();
    if (useFlatReplace && !targetClientVersion.isEmpty() && !currentGame.isEmpty() &&
        targetClientVersion != currentGame) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                           "AgentLauncherTools",
                           "加载器目录 %1 是给 Minecraft %2 装的，实例现在是 %3；"
                           "loader.attach 只切加载器，不换游戏版本。")
                           .arg(pending.loaderId, targetClientVersion, currentGame);
        }
        return false;
    }

    // ① 先存快照并回读核对：这一步失败就一行都不改。
    //    扁平替换要动三份文件（json / wtfml.meta / 客户端 jar），全部存 pre-image，
    //    否则 loader.rollback 还原不回去（原来没有 jar 时也要记 existed=false，回滚时删掉新建的 jar）。
    QFile metaFile(metaPath);
    const bool metaExisted = metaFile.open(QIODevice::ReadOnly);
    const QByteArray metaBytes = metaExisted ? metaFile.readAll() : QByteArray();
    if (metaExisted) metaFile.close();

    const QString instanceJar = AppPaths::versionJarPath(instanceId);
    const QString targetJar = AppPaths::versionJarPath(pending.loaderId);
    const bool jarExists = QFileInfo::exists(instanceJar);
    bool needJarReplace = false;
    if (useFlatReplace && QFileInfo::exists(targetJar)) {
        // 同一个 Minecraft 版本时两份客户端 jar 字节相同：哈希一致就什么都不做。
        const bool same = jarExists && QFileInfo(instanceJar).size() == QFileInfo(targetJar).size() &&
                          sha1OfFilePath(instanceJar) == sha1OfFilePath(targetJar);
        needJarReplace = !same;
    }
    QList<AgentLoaderTransaction::FilePreImage> extras;
    AgentLoaderTransaction::FilePreImage metaImage;
    metaImage.relativePath = relativeMeta;
    metaImage.bytes = metaBytes;
    metaImage.existed = metaExisted;
    extras.append(metaImage);
    if (needJarReplace) {
        AgentLoaderTransaction::FilePreImage jarImage;
        jarImage.relativePath = QStringLiteral("versions/%1/%1.jar").arg(instanceId);
        jarImage.existed = jarExists;
        if (jarExists) {
            QFile jarFile(instanceJar);
            if (!jarFile.open(QIODevice::ReadOnly)) {
                if (problem != nullptr) {
                    *problem = QCoreApplication::translate("AgentLauncherTools",
                                                           "读不了原客户端 jar：%1")
                                   .arg(jarFile.errorString());
                }
                return false;
            }
            jarImage.bytes = jarFile.readAll();
            jarFile.close();
        }
        extras.append(jarImage);
    }
    AgentLoaderTransaction::Record record;
    QString prepareProblem;
    if (!AgentLoaderTransaction::prepare(instanceId, relative, original, existed, extras,
                                         oldLoaderId, pending.loaderId, &record,
                                         &prepareProblem)) {
        if (problem != nullptr) *problem = prepareProblem;
        return false;
    }
    // 快照落稳之后，任何一步失败都拿它整份还原：不让实例停在「json 换了、meta 没换」那种半切状态。
    const auto rollback = [&](const QString &reason) {
        AgentLoaderTransaction::restore(record.id, nullptr, nullptr);
        AgentLoaderTransaction::setState(record.id, QStringLiteral("failed"), reason, nullptr);
        if (problem != nullptr) *problem = reason;
        return false;
    };

    const auto preserveCustomFields = [&](QJsonObject *dst) {
        // 源实例里**非核心**的自定义扩展字段留着（别的启动器 / 用户手写的那几格）。
        for (auto it = sourceJson.constBegin(); it != sourceJson.constEnd(); ++it) {
            if (coreJsonKeys().contains(it.key())) continue;
            if (!dst->contains(it.key())) dst->insert(it.key(), it.value());
        }
        // `arguments.default-user-jvm` 是用户 / PCL 写的默认 JVM 参数，不是加载器的东西：
        // 源里有就照旧用源的，不拿加载器目录那份默认的盖掉用户的设置。
        const QJsonObject sourceArgs = sourceJson.value(QStringLiteral("arguments")).toObject();
        if (sourceArgs.contains(QStringLiteral("default-user-jvm"))) {
            QJsonObject nextArgs = dst->value(QStringLiteral("arguments")).toObject();
            nextArgs.insert(QStringLiteral("default-user-jvm"),
                            sourceArgs.value(QStringLiteral("default-user-jvm")));
            dst->insert(QStringLiteral("arguments"), nextArgs);
        }
    };

    QJsonObject next;
    if (useFlatReplace) {
        // 以目标加载器目录那份 json 为新底座：libraries / mainClass / arguments / downloads /
        // clientVersion / javaVersion / assetIndex 整份接管，旧加载器坐标一个不剩。
        next = targetJson;
        next.insert(QStringLiteral("id"), instanceId);
        next.remove(QStringLiteral("inheritsFrom"));
        next.remove(QStringLiteral("jar"));
        if (!next.contains(QStringLiteral("type"))) {
            next.insert(QStringLiteral("type"), QStringLiteral("release"));
        }
        preserveCustomFields(&next);
    } else if (sourceIsFlat) {
        // 源是扁平、目标是继承型：清掉源里整套旧核心键，写成干净的薄壳 json 继承目标，
        // 避免旧 libraries 靠「子赢」规则盖住目标加载器。
        next.insert(QStringLiteral("id"), instanceId);
        next.insert(QStringLiteral("inheritsFrom"), pending.loaderId);
        const QString type = targetJson.value(QStringLiteral("type")).toString();
        next.insert(QStringLiteral("type"), type.isEmpty() ? QStringLiteral("release") : type);
        preserveCustomFields(&next);
    } else {
        // 两边都是继承型薄壳 json：只改 id / inheritsFrom，其余原样保留。
        next = sourceJson;
        next.insert(QStringLiteral("id"), instanceId);
        next.insert(QStringLiteral("inheritsFrom"), pending.loaderId);
        if (!next.contains(QStringLiteral("type"))) {
            next.insert(QStringLiteral("type"), QStringLiteral("release"));
        }
    }

    // ② 原子写：客户端 jar → 版本 json → wtfml.meta。
    if (needJarReplace) {
        QString copyProblem;
        if (!copyFileAtomic(targetJar, instanceJar, &copyProblem)) {
            return rollback(copyProblem);
        }
    }
    QDir().mkpath(AppPaths::versionDir(instanceId));
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly) ||
        out.write(QJsonDocument(next).toJson(QJsonDocument::Indented)) < 0 || !out.commit()) {
        return rollback(QCoreApplication::translate("AgentLauncherTools",
                                                    "写实例 json 失败：%1")
                            .arg(out.errorString()));
    }
    if (useFlatReplace || sourceIsFlat) {
        // meta 的加载器三格跟着换；`instanceId`（UUID）与用户手写的其它字段原样保留
        // （mergeWrite 是读-合并-写）。目标目录的 meta 没写那两格时从 json 的 libraries 里认。
        const QJsonObject targetMeta = InstanceMetaFile::read(AppPaths::versionMetaPath(pending.loaderId));
        QString kind;
        QString loaderVersion;
        AgentLoaderInstall::detectLoader(targetJson, &kind, &loaderVersion);
        QString loaderName = targetMeta.value(QStringLiteral("loaderName")).toString().trimmed();
        if (loaderName.isEmpty()) loaderName = loaderDisplayNameFor(kind);
        const QString metaLoaderVersion = targetMeta.value(QStringLiteral("loaderVersion")).toString().trimmed();
        if (!metaLoaderVersion.isEmpty()) loaderVersion = metaLoaderVersion;
        QJsonObject fields;
        if (!loaderName.isEmpty()) fields.insert(QStringLiteral("loaderName"), loaderName);
        if (!loaderVersion.isEmpty()) fields.insert(QStringLiteral("loaderVersion"), loaderVersion);
        const QString realVersion = targetClientVersion.isEmpty() ? currentGame : targetClientVersion;
        if (!realVersion.isEmpty()) fields.insert(QStringLiteral("realVersion"), realVersion);
        if (!fields.isEmpty()) {
            QString metaProblem;
            if (!InstanceMetaFile::mergeWrite(metaPath, fields, &metaProblem)) {
                return rollback(QCoreApplication::translate(
                                    "AgentLauncherTools", "写实例 wtfml.meta 失败：%1")
                                    .arg(metaProblem));
            }
        }
    }
    AgentLoaderTransaction::setState(record.id, QStringLiteral("applied"), QString(), nullptr);
    // ③ 回读核对。
    QFile check(path);
    const QJsonObject written =
        check.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(check.readAll()).object()
                                        : QJsonObject{};
    if (useFlatReplace) {
        QString writtenKind;
        QString writtenVersion;
        const bool detected = AgentLoaderInstall::detectLoader(written, &writtenKind, &writtenVersion);
        const bool idOk = written.value(QStringLiteral("id")).toString() == instanceId;
        const bool noInherits = written.value(QStringLiteral("inheritsFrom")).toString().isEmpty();
        if (!idOk || !noInherits || !detected) {
            return rollback(QCoreApplication::translate(
                                "AgentLauncherTools",
                                "写入后回读不一致（id=%1，认出的加载器=%2 %3），已还原；记录 %4")
                                .arg(written.value(QStringLiteral("id")).toString(), writtenKind,
                                     writtenVersion, record.id));
        }
    } else if (written.value(QStringLiteral("inheritsFrom")).toString() != pending.loaderId) {
        return rollback(QCoreApplication::translate("AgentLauncherTools",
                                                    "写入后回读不一致（%1），已还原；记录 %2")
                            .arg(written.value(QStringLiteral("inheritsFrom")).toString(), record.id));
    }
    // 盘上那一份换了：宿主的 json / meta 缓存要丢掉，否则界面与启动参数还按旧 json 算。
    if (m_host != nullptr) m_host->invalidateVersionCache(instanceId);
    if (result != nullptr) {
        result->status = AgentToolResult::Status::Ok;
        result->summary = QCoreApplication::translate("AgentLauncherTools",
                                                      "已切到加载器 %1（快照 %2）")
                              .arg(pending.loaderId, record.id);
        result->data = QJsonObject{
            {QStringLiteral("loaderId"), pending.loaderId},
            {QStringLiteral("previousLoaderId"), oldLoaderId},
            {QStringLiteral("recordId"), record.id},
            {QStringLiteral("changed"), true},
            {QStringLiteral("layout"), useFlatReplace ? QStringLiteral("flat")
                                                      : QStringLiteral("inherited")},
            {QStringLiteral("clientJarReplaced"), needJarReplace},
            {QStringLiteral("metaUpdated"), useFlatReplace || sourceIsFlat}};
    }
    return true;
}
