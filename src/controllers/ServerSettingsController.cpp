#include "controllers/ServerSettingsController.hpp"
#include <QCoreApplication>

#include "controllers/ServerWorkspaceController.hpp"
#include "manage/BackupFiles.hpp"
#include "manage/WorldFiles.hpp"
#include "server/ServerPropertiesForm.hpp"
#include "server/ServerRegistry.hpp"
#include "server/ServerWriteGuard.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QCryptographicHash>

namespace {
const QString pendingWorldMarker = QStringLiteral("wtfml.pending-world");

bool worldInUse(const QString &serverId, QString *problem) {
    if (!ServerRegistry::worldLockedExternally(serverId)) return false;
    if (problem) *problem = QCoreApplication::translate("MainWindow", "此服务端由外部程序运行，请先在原控制台停服。");
    return true;
}

bool hasSplitWorldLayout(ServerInstall::Flavor flavor) {
    using Flavor = ServerInstall::Flavor;
    return flavor == Flavor::Paper || flavor == Flavor::Purpur || flavor == Flavor::Spigot;
}
}

QString ServerSettingsController::readRaw(const QString &serverId) const {
    QFile file(ServerRegistry::propertiesPath(serverId));
    if (!QFileInfo::exists(file.fileName())) { m_propertySnapshots[serverId] = QByteArray("absent"); return {}; }
    if (!file.open(QIODevice::ReadOnly) || file.size() > 4 * 1024 * 1024) {
        m_propertySnapshots.remove(serverId); return {};
    }
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError) { m_propertySnapshots.remove(serverId); return {}; }
    m_propertySnapshots[serverId] = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    return QString::fromUtf8(bytes);
}

ServerSettingsController::Values ServerSettingsController::valuesFromRaw(
    const QString &raw) const {
    const auto properties = ServerModel::parseProperties(raw);
    return ServerPropertiesForm::valuesOf(properties, ServerPropertiesForm::fieldsFor(properties));
}

QString ServerSettingsController::mergeIntoRaw(const QString &raw,
                                                const Values &edits, const QString &gameVersion) const {
    ServerModel::Properties properties = ServerModel::parseProperties(raw);
    ServerPropertiesForm::applyEdits(properties, edits, gameVersion);
    return properties.toString();
}

ServerSettingsController::SaveResult ServerSettingsController::save(
    const QString &serverId, const QString &raw, const Values &edits) const {
    SaveResult result;
    if (worldInUse(serverId, &result.problem)) return result;
    QFile current(ServerRegistry::propertiesPath(serverId));
    const bool absent = m_propertySnapshots.value(serverId) == QByteArray("absent") && !QFileInfo::exists(current.fileName());
    if (!m_propertySnapshots.contains(serverId) || (!absent && (!current.open(QIODevice::ReadOnly) || current.size() > 4 * 1024 * 1024))) {
        result.problem = QCoreApplication::translate("ServerSettingsController", "无法确认原属性文件，请重新加载后再保存；未覆盖。"); return result;
    }
    const auto currentBytes = absent ? QByteArray() : current.readAll();
    if (!absent && (current.error() != QFileDevice::NoError || QCryptographicHash::hash(currentBytes, QCryptographicHash::Sha256) != m_propertySnapshots.value(serverId))) {
        result.problem = QCoreApplication::translate("ServerSettingsController", "server.properties 已被服务端或其它程序修改，请重新加载后再编辑；未覆盖。"); return result;
    }
    current.close();
    ServerModel::Properties properties = ServerModel::parseProperties(raw);
    Values accepted;
    for (const QPair<QString, QString> &edit : edits) {
        const ServerPropertiesForm::Field *field = ServerPropertiesForm::fieldFor(edit.first);
        if (field == nullptr) {
            if (properties.contains(edit.first)) accepted.append(edit);
            continue;
        }
        QString normalized;
        QString problem;
        if (!ServerPropertiesForm::accepts(*field, edit.second, &normalized, &problem)) {
            result.rejected.append(QCoreApplication::translate("ServerSettingsController", "•「%1」：%2").arg(field->label, problem));
            continue;
        }
        accepted.append(qMakePair(edit.first, normalized));
    }
    if (!result.rejected.isEmpty()) {
        return result;
    }
    const auto entry = ServerRegistry::describe(serverId);
    result.changed = ServerPropertiesForm::applyEdits(properties, accepted, entry.gameVersion);
    if (!ServerRegistry::writeProperties(serverId, properties, &result.problem)) {
        return result;
    }
    result.serverName = entry.name.isEmpty() ? serverId : entry.name;
    result.ok = true;
    m_propertySnapshots[serverId] = QCryptographicHash::hash(properties.toString().toUtf8(), QCryptographicHash::Sha256);
    return result;
}

ServerSettingsController::Values ServerSettingsController::fallbackEdits(
    const ServerModel::Properties &properties, const QString &gameVersion) const {
    Values edits;
    for (const ServerPropertiesForm::ValueProblem &problem
         : ServerPropertiesForm::problemsIn(properties, gameVersion)) {
        edits.append(qMakePair(problem.key, problem.fallback));
    }
    return edits;
}

QString ServerSettingsController::worldName(const QString &serverId) const {
    const ServerModel::Properties properties = ServerRegistry::readProperties(serverId);
    const QString name = ServerPropertiesForm::worldDirName(properties);
    if (!name.isEmpty()) {
        return name;
    }
    const ServerPropertiesForm::Field *field =
        ServerPropertiesForm::fieldFor(QStringLiteral("level-name"));
    return field != nullptr && !properties.contains(field->key) ? field->fallback : QString();
}

QString ServerSettingsController::worldDir(const QString &serverId) const {
    const QString name = worldName(serverId);
    return name.isEmpty() ? QString()
                          : QDir(ServerRegistry::describe(serverId).dirPath).filePath(name);
}

QStringList ServerSettingsController::worlds(const QString &serverId) const {
    const auto *field = ServerPropertiesForm::fieldFor(QStringLiteral("level-name"));
    if (!field) return {};
    const auto entry = ServerRegistry::describe(serverId);
    if (entry.dirPath.isEmpty()) return {};
    const QDir root(entry.dirPath);
    QStringList result;
    for (const QFileInfo &folder : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        if (folder.isSymLink() || folder.isJunction() ||
            !ServerPropertiesForm::accepts(*field, folder.fileName(), nullptr, nullptr)) continue;
        const QFileInfo level(QDir(folder.absoluteFilePath()).filePath(QStringLiteral("level.dat")));
        const QFileInfo pending(QDir(folder.absoluteFilePath()).filePath(pendingWorldMarker));
        if ((level.isFile() && !level.isSymLink()) || (pending.isFile() && !pending.isSymLink())) {
            result.append(folder.fileName());
        }
    }
    // 旧版 Bukkit 系服务端可能把主世界的维度放在两个同级目录中。
    if (hasSplitWorldLayout(entry.flavor)) {
        const auto discovered = result;
        for (const QString &name : discovered) {
            for (const QString &suffix : {QStringLiteral("_nether"), QStringLiteral("_the_end")}) {
                if (name.endsWith(suffix) && discovered.contains(name.chopped(suffix.size())))
                    result.removeAll(name);
            }
        }
    }
    return result;
}

QString ServerSettingsController::worldDestinationProblem(const QString &serverId,
                                                             const QString &name) const {
    QString problem = WorldFiles::nameProblem(name);
    if (!problem.isEmpty() || !ServerWriteGuard::acquire(serverId, &problem) ||
        worldInUse(serverId, &problem)) return problem;
    const auto entry = ServerRegistry::describe(serverId);
    const QDir root(entry.dirPath);
    if (entry.dirPath.isEmpty() || !root.exists()) {
        return QCoreApplication::translate("ServerSettingsPage", "服务端目录不可用。");
    }
    QStringList destinations{name};
    if (hasSplitWorldLayout(entry.flavor)) {
        for (const QString &suffix : {QStringLiteral("_nether"), QStringLiteral("_the_end")}) {
            destinations.append(name + suffix);
            if (name.endsWith(suffix, Qt::CaseInsensitive)) destinations.append(name.chopped(suffix.size()));
        }
    }
    for (const QString &destination : destinations) {
        const QFileInfo item(root.filePath(destination));
        if (item.exists() || item.isSymLink() || item.isJunction()) {
            return QCoreApplication::translate("ServerSettingsPage", "世界目录或维度目录已存在：%1。")
                .arg(destination);
        }
    }
    return {};
}

bool ServerSettingsController::createWorld(const QString &serverId, const QString &name,
                                           QString *problem) const {
    *problem = worldDestinationProblem(serverId, name);
    if (!problem->isEmpty()) return false;
    const QDir root(ServerRegistry::describe(serverId).dirPath);
    QTemporaryDir stage(root.filePath(QStringLiteral(".wtfml-new-world-XXXXXX")));
    if (!stage.isValid()) {
        *problem = stage.errorString();
        return false;
    }
    const QString candidate = QDir(stage.path()).filePath(QStringLiteral("world"));
    if (QDir().mkdir(candidate)) {
        QFile marker(QDir(candidate).filePath(pendingWorldMarker));
        if (marker.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            marker.close();
            if (QDir().rename(candidate, root.filePath(name))) return true;
        }
    }
    *problem = QCoreApplication::translate("ServerSettingsPage", "无法创建世界目录。");
    return false;
}

bool ServerSettingsController::hasSplitDimensions(const QString &serverId, const QString &world) const {
    if (world.isEmpty()) return false;
    const auto entry = ServerRegistry::describe(serverId);
    if (!hasSplitWorldLayout(entry.flavor)) return false;
    const QDir dir(entry.dirPath);
    return QFileInfo(dir.filePath(world + QStringLiteral("_nether"))).isDir() ||
           QFileInfo(dir.filePath(world + QStringLiteral("_the_end"))).isDir();
}

QString ServerSettingsController::backupLabel(const QString &serverId) const {
    const QString name = worldName(serverId);
    return name.isEmpty() ? QString() : serverId + QLatin1Char('-') + name;
}

int ServerSettingsController::worldBackupCount(const QString &serverId) const {
    const QString label = backupLabel(serverId);
    if (label.isEmpty()) {
        return 0;
    }
    const QString prefix = BackupFiles::backupFilePrefix(label);
    int count = 0;
    for (const QFileInfo &info : QDir(BackupFiles::backupDir(BackupFiles::Kind::World))
                                     .entryInfoList({QStringLiteral("*.zip")}, QDir::Files)) {
        count += BackupFiles::matchesBackupPrefix(info.fileName(), prefix) ? 1 : 0;
    }
    return count;
}

qint64 ServerSettingsController::directoryBytes(const QString &dirPath) {
    const QFileInfo root(dirPath);
    if (dirPath.isEmpty() || !root.isDir() || root.isSymLink() || root.isJunction()) {
        return 0;
    }
    qint64 total = 0;
    QDirIterator it(dirPath, QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

ServerCheck::Facts ServerSettingsController::checkFacts(
    const QString &serverId, ServerPortCheck::State portState, QString *deferredWorldDir) const {
    ServerCheck::Facts facts;
    if (deferredWorldDir) deferredWorldDir->clear();
    if (serverId.isEmpty()) {
        return facts;
    }
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    facts.installed = entry.installed;
    facts.installedNote = entry.installed ? QString() : entry.note;
    facts.jarSelectionRequired = !entry.launchJarProblem.isEmpty();
    const ServerModel::Info info = ServerRegistry::readMeta(serverId);
    facts.metaKnown = !info.isEmpty();
    QString launchProblem;
    const ServerInstall::Plan plan = ServerWorkspaceController::launchPlan(serverId,
                                                                           &launchProblem);
    facts.launchable = plan.ok;
    facts.launchProblem = launchProblem;
    facts.eulaAccepted = ServerRegistry::readEula(serverId);
    const ServerRun::ServerProcess *process =
        m_workspace == nullptr ? nullptr : m_workspace->process(serverId);
    facts.running = (process && process->isRunning()) ||
                    (m_workspace && m_workspace->isExternalRunning(serverId));
    const ServerModel::Properties properties = ServerRegistry::readProperties(serverId);
    facts.port = ServerModel::serverPortOf(properties);
    facts.portState = facts.port > 0 && !facts.running ? portState
                                                       : ServerPortCheck::State::Unknown;
    facts.worldName = worldName(serverId);
    const QString dir = worldDir(serverId);
    facts.worldExists = !dir.isEmpty() && QFileInfo(dir).isDir();
    if (facts.worldExists) {
        if (deferredWorldDir) *deferredWorldDir = dir;
        else facts.worldBytes = directoryBytes(dir);
    }
    facts.modCount = ServerWorkspaceController::countEnabledMods(entry.dirPath);
    facts.worldBackupCount = worldBackupCount(serverId);
    facts.valueProblems = ServerPropertiesForm::problemsIn(properties, entry.gameVersion);
    facts.duplicateKeys = ServerPropertiesForm::duplicateKeys(properties);
    facts.unknownKeys = ServerPropertiesForm::unknownKeys(properties);
    return facts;
}

QString ServerSettingsController::playersPath(const QString &serverId,
                                              ServerPlayers::List list) const {
    const ServerRegistry::Entry entry = ServerRegistry::describe(serverId);
    if (entry.dirPath.isEmpty()) return QString();
    return entry.dirPath + QLatin1Char('/') + ServerPlayers::fileName(list);
}

ServerPlayers::Content ServerSettingsController::readPlayers(const QString &serverId,
                                                             ServerPlayers::List list) const {
    const QString path = playersPath(serverId, list);
    if (path.isEmpty()) {
        ServerPlayers::Content content;
        content.ok = false;
        content.problem = QCoreApplication::translate("ServerSettingsController", "未找到此服务端的目录。");
        return content;
    }
    QFile file(path);
    if (!file.exists()) {
        // 文件不在 = 空名单（服务端还没跑过、或者从来没加过）。不是错误。
        return ServerPlayers::Content();
    }
    if (!file.open(QIODevice::ReadOnly)) {
        ServerPlayers::Content content;
        content.ok = false;
        content.problem = QCoreApplication::translate("ServerSettingsController", "无法打开 %1：%2")
                              .arg(ServerPlayers::fileName(list), file.errorString());
        return content;
    }
    return ServerPlayers::parse(list, file.readAll());
}

bool ServerSettingsController::writePlayers(const QString &serverId, ServerPlayers::List list,
                                            const QList<ServerPlayers::Entry> &entries,
                                            QString *problemOut) const {
    if (!ServerWriteGuard::acquireFile(serverId, ServerPlayers::fileName(list), problemOut) ||
        worldInUse(serverId, problemOut)) return false;
    const QString path = playersPath(serverId, list);
    if (path.isEmpty()) {
        if (problemOut != nullptr) *problemOut = QCoreApplication::translate("ServerSettingsController", "未找到此服务端的目录。");
        return false;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerSettingsController", "无法写入 %1：%2")
                              .arg(ServerPlayers::fileName(list), file.errorString());
        }
        return false;
    }
    const auto bytes = ServerPlayers::serialize(list, entries);
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        if (problemOut) *problemOut = QCoreApplication::translate("ServerSettingsController", "玩家名单写入不完整，原文件未替换。");
        return false;
    }
    if (!file.commit()) {
        if (problemOut != nullptr) {
            *problemOut = QCoreApplication::translate("ServerSettingsController", "无法写入 %1：%2")
                              .arg(ServerPlayers::fileName(list), file.errorString());
        }
        return false;
    }
    return true;
}
