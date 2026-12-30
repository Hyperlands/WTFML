/**
 * @file AgentPathLayoutTests.cpp
 * @brief `%LOCALAPPDATA%\WTFML` 这一层的布局：智能体数据在 `agent/`、缓存根在 `cache/`，
 *        以及旧版三层路径的一次性迁移。
 */

#include "Support.hpp"

#include "agent/AgentPaths.hpp"
#include "download/DownloadCache.hpp"
#include "tasks/TaskHistory.hpp"
#include "manage/InstanceGroupStore.hpp"
#include "util/AppPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

namespace {

void writeFile(const QString &path, const QByteArray &content) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return;
    file.write(content);
    file.close();
}

QString readFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(file.readAll());
}

}  // namespace

void runAgentPathLayoutTests() {
    QTemporaryDir fixture;
    check(fixture.isValid(), "路径布局：临时目录可用");

    const QString root = fixture.path() + QStringLiteral("/WTFML");
    AppPaths::setLocalDataRootOverride(root);
    const QString savedAgentOverride =
        QCoreApplication::instance()->property("wtfml.testAgentDataDir").toString();
    QCoreApplication::instance()->setProperty("wtfml.testAgentDataDir", QString());

    // ---------- 根目录只有一层 WTFML ----------
    const QString localRoot = AppPaths::localDataRoot();
    check(localRoot == QDir::cleanPath(root), "路径布局：本地数据根就是 <localappdata>/WTFML",
          localRoot);
    // 临时目录可能本来就在 WTFML 仓库下，因此只检查夹具内的相对路径。
    check(QDir(fixture.path()).relativeFilePath(localRoot) == QStringLiteral("WTFML"),
          "路径布局：夹具内的数据根只有一层 WTFML", localRoot);
    check(AppPaths::localCacheRoot() == localRoot + QStringLiteral("/cache"),
          "路径布局：缓存根是 <root>/cache", AppPaths::localCacheRoot());
    check(AgentPaths::dataDir() == localRoot + QStringLiteral("/agent"),
          "路径布局：智能体数据在 <root>/agent", AgentPaths::dataDir());
    check(DownloadCache::root() == localRoot + QStringLiteral("/cache/range-downloads"),
          "路径布局：断点续传缓存在 <root>/cache/range-downloads",
          DownloadCache::root());
    check(AgentPaths::sessionsDir() == localRoot + QStringLiteral("/agent/sessions"),
          "路径布局：会话目录在 agent/sessions", AgentPaths::sessionsDir());
    check(AgentPaths::maintenanceBackupDir() ==
              localRoot + QStringLiteral("/agent/backups/maintenance"),
          "路径布局：维护备份在 agent/backups/maintenance", AgentPaths::maintenanceBackupDir());
    check(AgentPaths::mcpConfigDir() == localRoot + QStringLiteral("/agent/mcp"),
          "路径布局：MCP 配置在 agent/mcp", AgentPaths::mcpConfigDir());

    QString problem;
    check(AgentPaths::ensureDataDir(&problem), "路径布局：ensureDataDir 建得出来", problem);
    check(QFileInfo(localRoot + QStringLiteral("/agent/sessions")).isDir(),
          "路径布局：sessions 目录已建好");
    check(!QFileInfo(localRoot + QStringLiteral("/WTFML")).exists(),
          "路径布局：新装时不出现第二层 WTFML");

    // ---------- 旧版三层路径的迁移 ----------
    const QString legacyAgent = root + QStringLiteral("/WTFML/WTFML/agent");
    const QString legacyCache = root + QStringLiteral("/WTFML/cache");
    writeFile(legacyAgent + QStringLiteral("/sessions/old.json"), QByteArrayLiteral("old session"));
    writeFile(legacyCache + QStringLiteral("/range-downloads/a/part-1.bin"), QByteArrayLiteral("x"));
    // 新位置先清掉（上面 ensureDataDir 建过空目录），模拟"升级后第一次启动"。
    QDir(localRoot + QStringLiteral("/agent")).removeRecursively();
    QDir(localRoot + QStringLiteral("/cache")).removeRecursively();

    check(AgentPaths::migrateLegacyDataDir(&problem), "路径布局：旧版数据会搬一次", problem);
    check(readFile(localRoot + QStringLiteral("/agent/sessions/old.json")) ==
              QStringLiteral("old session"),
          "路径布局：旧会话搬到新 agent 目录");
    check(QFileInfo::exists(localRoot + QStringLiteral("/cache/range-downloads/a/part-1.bin")),
          "路径布局：旧缓存搬到新 cache 目录");
    check(!QFileInfo(legacyAgent).exists() && !QFileInfo(legacyCache).exists(),
          "路径布局：旧位置搬空后不再留着");
    check(!QFileInfo(root + QStringLiteral("/WTFML")).exists(),
          "路径布局：迁移后连中间的 WTFML 层也清掉");
    check(!AgentPaths::migrateLegacyDataDir(&problem), "路径布局：没有旧数据时迁移什么都不做");

    // ---------- 新位置已经有东西时不动旧的 ----------
    writeFile(legacyAgent + QStringLiteral("/sessions/another.json"), QByteArrayLiteral("legacy"));
    writeFile(localRoot + QStringLiteral("/agent/sessions/keep.json"), QByteArrayLiteral("keep"));
    AgentPaths::migrateLegacyDataDir(&problem);
    check(readFile(localRoot + QStringLiteral("/agent/sessions/keep.json")) ==
              QStringLiteral("keep"),
          "路径布局：新位置已有数据时不被覆盖");
    check(QFileInfo::exists(legacyAgent + QStringLiteral("/sessions/another.json")),
          "路径布局：新位置已有数据时旧目录原样保留");

    // ---------- 测试隔离下不搬真实目录 ----------
    QCoreApplication::instance()->setProperty("wtfml.testAgentDataDir",
                                              fixture.path() + QStringLiteral("/isolated-agent"));
    check(!AgentPaths::migrateLegacyDataDir(&problem),
          "路径布局：测试隔离（testAgentDataDir）下不迁移");
    check(QFileInfo::exists(legacyAgent + QStringLiteral("/sessions/another.json")),
          "路径布局：隔离下旧目录没被动过");

    // ---------- 产品布局：WTFML / 游戏目录 / versions/.wtfml ----------
    {
        const QString oldMinecraft = AppPaths::minecraftDir();
        const QString layoutRoot = fixture.path() + QStringLiteral("/layout");
        const QString launcherDir = layoutRoot + QStringLiteral("/launcher");
        const QString gameDir = layoutRoot + QStringLiteral("/game");
        AppPaths::setLauncherDataRootOverride(launcherDir);
        AppPaths::setMinecraftDir(gameDir);
        const QString perGame = gameDir + QStringLiteral("/versions/.wtfml");
#ifdef Q_OS_LINUX
        // Linux 不能写 exe 旁边（AppImage 挂载点与 /usr/bin 只读），取 XDG 数据根。
        check(AppPaths::defaultLauncherDataDir() == localRoot,
              "产品布局：Linux 默认启动器目录在 XDG 数据根下的 WTFML",
              AppPaths::defaultLauncherDataDir());
#else
        check(AppPaths::defaultLauncherDataDir() ==
                  QCoreApplication::applicationDirPath() + QStringLiteral("/WTFML"),
              "产品布局：默认启动器目录是 exe 旁的 WTFML", AppPaths::defaultLauncherDataDir());
#endif
        check(AppPaths::launcherDataDir() == launcherDir &&
                  AppPaths::launcherLogPath() == launcherDir + QStringLiteral("/logs/wtfml.log") &&
                  AppPaths::javaDir() == launcherDir + QStringLiteral("/java") &&
                  AppPaths::skinsDir() == launcherDir + QStringLiteral("/skins") &&
                  AppPaths::taskHistoryPath() == launcherDir + QStringLiteral("/wtfml.tasks") &&
                  AppPaths::downloadRecoveryPath() ==
                      launcherDir + QStringLiteral("/wtfml.download-recovery"),
              "产品布局：日志、Java、皮肤、任务与下载恢复落在 exe 旁的 WTFML",
              AppPaths::launcherLogPath());
        check(AppPaths::launcherGameDataDir() == perGame &&
                  AppPaths::launcherCacheDir() == perGame + QStringLiteral("/cache") &&
                  AppPaths::presetsDir() == perGame + QStringLiteral("/presets") &&
                  AppPaths::backupDir() == perGame + QStringLiteral("/cache/backups") &&
                  AppPaths::asciiAliasRootDir() == perGame + QStringLiteral("/cache/ascii") &&
                  AppPaths::installerCacheDir() == perGame + QStringLiteral("/cache/installers") &&
                  AppPaths::agentWorkspacesDir() ==
                      perGame + QStringLiteral("/cache/agent-workspaces") &&
                  AppPaths::instanceGroupFilePath() == launcherDir + QStringLiteral("/wtfml.folders") &&
                  AppPaths::launchHistoryFilePath() == launcherDir + QStringLiteral("/wtfml.history") &&
                  AppPaths::updatePolicyFilePath() == launcherDir + QStringLiteral("/wtfml.updates") &&
                  AppPaths::launcherLogDir().startsWith(launcherDir) &&
                  !AppPaths::launcherLogDir().startsWith(gameDir) &&
                  !AppPaths::javaDir().startsWith(gameDir),
              "产品布局：按游戏目录的启动器数据落在 versions/.wtfml；分组收藏、最近游玩与更新账本落在 exe 旁的 WTFML",
              AppPaths::launcherGameDataDir());
        {
            const QString otherGame = layoutRoot + QStringLiteral("/game-other");
            InstanceGroupStore store;
            InstanceGroupStore::Group group;
            group.id = QStringLiteral("g-shared");
            group.name = QStringLiteral("共享分组");
            QString groupError;
            check(store.replaceGroups({group}, &groupError),
                  "产品布局：分组与收藏账本写入成功", groupError);
            AppPaths::setMinecraftDir(otherGame);
            check(AppPaths::instanceGroupFilePath() == launcherDir + QStringLiteral("/wtfml.folders") &&
                      AppPaths::launchHistoryFilePath() == launcherDir + QStringLiteral("/wtfml.history") &&
                      AppPaths::updatePolicyFilePath() == launcherDir + QStringLiteral("/wtfml.updates") &&
                      AppPaths::presetsDir() == otherGame + QStringLiteral("/versions/.wtfml/presets") &&
                      AppPaths::backupDir() == otherGame + QStringLiteral("/versions/.wtfml/cache/backups") &&
                      store.groups().size() == 1 &&
                      store.groups().first().name == QStringLiteral("共享分组") &&
                      QFileInfo::exists(launcherDir + QStringLiteral("/wtfml.folders")),
                  "产品布局：切换游戏文件夹后跨目录账本留在 WTFML，分组与收藏保持同一份",
                  AppPaths::instanceGroupFilePath());
            AppPaths::setMinecraftDir(gameDir);
        }
        check(AppPaths::localDataRoot() == localRoot &&
                  DownloadCache::root() == localRoot + QStringLiteral("/cache/range-downloads"),
              "产品布局：本地数据根与断点续传仍在 %LOCALAPPDATA%/WTFML");
        AppPaths::setLauncherDataRootOverride(QString());
        AppPaths::setMinecraftDir(oldMinecraft);
    }

    // ---------- 升级后读取旧版任务账本 ----------
    {
        const QString restoreGame = AppPaths::minecraftDir();
        AppPaths::setLauncherDataRootOverride(fixture.path() + QStringLiteral("/migrate-launcher"));
        AppPaths::setMinecraftDir(fixture.path() + QStringLiteral("/migrate-game"));
        Tasks::TaskSnapshot legacyTask;
        legacyTask.id = 7;
        legacyTask.kind = Tasks::TaskKind::Other;
        legacyTask.state = Tasks::TaskState::Succeeded;
        legacyTask.title = QStringLiteral("legacy task");
        const QString legacyPath = AppPaths::legacyTaskHistoryPath();
        const QString currentPath = AppPaths::taskHistoryPath();
        check(Tasks::save(legacyPath, {legacyTask}), "任务历史迁移：旧版账本可写");
        const QList<Tasks::TaskSnapshot> loaded = Tasks::load(currentPath);
        check(loaded.size() == 1 && loaded.first().title == QStringLiteral("legacy task") &&
                  QFileInfo::exists(currentPath),
              "任务历史迁移：升级后读到旧任务并复制到启动器目录",
              QString::number(loaded.size()));
        AppPaths::setLauncherDataRootOverride(QString());
        AppPaths::setMinecraftDir(restoreGame);
    }

    QCoreApplication::instance()->setProperty("wtfml.testAgentDataDir", savedAgentOverride);
    AppPaths::setLocalDataRootOverride(QString());
}
