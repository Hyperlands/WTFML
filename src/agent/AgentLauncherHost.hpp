/**
 * @file AgentLauncherHost.hpp
 * @brief 启动器能力的接入口：智能体工具不自己重写业务判据，只调这一层。
 *
 * 实现放在 `src/controllers/`（那里才认识 VersionManager / MainWindow），核心层只认这张
 * 纯虚表，于是 `verify_agent` 能用假宿主逐格验工具行为。所有实现都不接受模型传入的实例
 * id —— 实例由会话锁定提供（D8）。
 *
 * 约束：实现必须同步返回、不得弹嵌套事件循环。重扫（完整性体检）要给时间上限并在超过时
 * 回部分结果，别在 UI 线程上无界读盘。
 */

#pragma once

#include "AgentBackupIndex.hpp"
#include "AgentDiagnosticProjection.hpp"

#include "../util/SystemMemory.hpp"

#include <QDateTime>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QString>

#include <functional>
#include <QStringList>

struct AgentHostModEntry {
    QString fileName;   ///< 相对 `mods/` 的文件名（不含路径）
    bool enabled = true;
    qint64 bytes = 0;
    /// 本机绝对路径，只在本地读盘用（声明解析、算 SHA-1）；不进模型输出。
    QString path;
};

/// classpath 上的一条（`instance.classpath` 用）。判据与真正发出去的命令行同源
/// （`LauncherManager::classpathEntries()`），这里只把结果搬过来。
struct AgentHostClasspathEntry {
    /// 相对游戏根的路径（`/` 分隔），**不含盘符与用户名** —— 这一条要进模型输出。
    QString relativePath;
    /// `clientJar` / `library` / `siblingJar`。
    QString kind;
    /// 给人看的名字：库的 maven 坐标，或 jar 的文件名。
    QString label;
    /// 盘上到底在不在。
    bool exists = false;
};

struct AgentHostCrashReport {
    QString fileName;      ///< `crash-reports/` 下的文件名
    /// 本机绝对路径，**只在本地读盘用**；不要进模型输出（给出的是 fileName 与 label）。
    QString path;
    QString label;         ///< 来自哪个目录（`versions/<id>/crash-reports` 等）
    QDateTime modifiedAt;
    qint64 bytes = 0;
    QString headText;      ///< 开头一段（已脱敏、已去本机路径），可为空
};

/// 一份可被按行索引的日志（`logs.search` / `logs.readRange` 用它）。
struct AgentHostLogSource {
    QString key;      ///< instance / shared / launcher
    QString label;    ///< 相对标签，不含盘符
    QString path;     ///< 本机绝对路径，只在本地流式读盘时用
    qint64 bytes = 0;
    QDateTime modifiedAt;
};

struct AgentHostBackupRef {
    QString backupId;
    QString owner;          ///< agent / launcher / user / shared
    QString source;
    QString label;
    QString sourceSessionId;
    QString instanceId;     ///< 备份来自哪个实例；恢复只准写回会话锁定的那一个
    QDateTime createdAt;
    qint64 bytes = 0;
    bool restorable = true;
};

/// 「备份前先算一遍」：审批卡要显示范围、大小、保存位置（§9.4 `backup.create`）。
struct AgentHostBackupPlan {
    QString scope;
    QStringList relativePaths;
    qint64 bytes = 0;
    QString saveLocation;
};

struct AgentHostSettings {
    QJsonObject values;        ///< 白名单键的当前值（不含路径类字段）
    QStringList writableKeys;  ///< 允许 `settings.set` 写的键
};

// ---------- 资源搜索与安装（#283 D2-3）----------

/// `resources.search` 的一条结果。不含下载地址。
struct AgentHostResourceHit {
    QString source;      ///< modrinth / curseforge
    QString projectId;
    QString title;
    QString summary;
    qint64 downloads = 0;
    /// 客户端/服务端端归属（Modrinth 响应带；没有时留空，工具输出省略）。
    QString clientSide;
    QString serverSide;
    /// 只有模组填：`installed` 取自 D1 的已装模组清单；`known` 为假表示认不出，调用方省略这一格。
    bool installedKnown = false;
    bool installed = false;
};

struct AgentHostResourceSearchRequest {
    QString kind;    ///< mod / resourcepack / shader
    QString query;
    QString source;  ///< 空 = modrinth
    int limit = 5;
};

struct AgentHostResourceSearchResult {
    bool ok = false;
    QList<AgentHostResourceHit> hits;
    QString errorCode;
    QString error;
};

struct AgentHostResourceInstallRequest {
    QString kind;    ///< mod / resourcepack / shader
    QString projectId;
    QString source;  ///< 空 = modrinth
    QString versionId;
    bool installDependencies = true;
};

/// 预览交回的一行前置（名称 + 版本号）。
struct AgentHostResourceDependency {
    QString title;
    QString versionNumber;
};

/// `previewResourceInstall` 的结果。审批卡只读这一份；`token` 换回宿主里的 plan。
struct AgentHostResourcePreviewResult {
    bool ok = false;
    QString token;
    QString title;
    QString versionNumber;
    QString kind;
    QString source;
    QList<AgentHostResourceDependency> dependencies;
    qint64 totalSize = 0;
    int skippedFileCount = 0;
    QString errorCode;
    QString error;
    /// `dependency_unverified` 时无法确认的前置与降级建议。
    QStringList unverified;
    QString suggestion;
    /// `already_installed` 时盘上那一份的文件名。
    QString installedFile;
};

/// `installResource` 的结果。`files` / `skippedFiles` 相对实例目录。
struct AgentHostResourceInstallResult {
    bool ok = false;
    bool cancelled = false;
    QString errorCode;
    QString error;
    QString title;
    QString versionNumber;
    QString backupId;
    /// 撤销备份没写成的原因（文件已经装好，不回滚）。
    QString backupError;
    QStringList files;
    QList<AgentHostResourceDependency> dependencies;
    QStringList skippedFiles;
    /// 安装完成时实例正在运行：结果行末尾要提示重新启动游戏。
    bool needsRestart = false;
};

class AgentLauncherHost {
public:
    virtual ~AgentLauncherHost() = default;

    // ---------- 实例事实 ----------
    virtual bool instanceList(QList<AgentDiagnosticProjection::InstanceFacts> *items,
                              QString *problem) = 0;
    virtual bool instanceFacts(const QString &instanceId,
                               AgentDiagnosticProjection::InstanceFacts *facts,
                               QString *problem) = 0;
    virtual bool startupDiagnosis(const QString &instanceId, StartupDiagnosis::Report *report,
                                  QString *problem) = 0;

    // ---------- 崩溃与日志 ----------
    virtual bool crashFacts(const QString &instanceId, GameExitDiagnosis::Facts *facts,
                            QStringList *hints, QString *problem) = 0;
    /// `logs/latest.log` 末尾；`relativeSource` 回一个不含绝对路径的来源标签。
    virtual bool logTail(const QString &instanceId, int lines, QString *text,
                         QString *relativeSource, QString *problem) = 0;
    /// 可搜索/可按行读取的日志候选（实例 → 数据根 → 启动器），带本机路径供本地索引。
    virtual bool logSources(const QString &instanceId, QList<AgentHostLogSource> *items,
                            QString *problem) = 0;
    virtual bool crashReports(const QString &instanceId, QList<AgentHostCrashReport> *items,
                              QString *problem) = 0;
    /// `mods/` 目录的本机路径（mixin 配置归属扫描用）；目录不存在时回 false。
    virtual bool modsDirectory(const QString &instanceId, QString *path, QString *problem) = 0;

    // ---------- 完整性 / 模组 ----------
    virtual bool integrity(const QString &instanceId, VersionIntegrity::Report *report,
                           QString *problem) = 0;
    /// 这一份版本会放进 classpath 的条目，以及每一条在不在盘上（只读）。
    /// 默认不实现：测试夹具与评测宿主不用为它改代码，工具那一侧会按"宿主不支持"报错。
    virtual bool classpathEntries(const QString &instanceId,
                                  QList<AgentHostClasspathEntry> *items, QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(items);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "当前宿主不支持读取类路径。");
        }
        return false;
    }
    virtual bool mods(const QString &instanceId, QList<AgentHostModEntry> *items,
                      QString *problem) = 0;
    /// 只改扩展名（`.jar` ↔ `.jar.disabled`），可原路改回；`previous` 回到原文件名。
    /// @param noopOut 可选：文件已经是目标状态（什么都没动）时置 true，调用方据此区分
    ///        “做成了”与“本来就是这样”，不再把重复启用/禁用当错误。
    virtual bool setModEnabled(const QString &instanceId, const QString &fileName, bool enabled,
                               QString *previous, QString *problem, bool *noopOut = nullptr) = 0;
    /// 宿主可在文件短暂占用时延迟改名。每次重试前用 current 确认会话和审批仍有效。
    using ModToggleDone = std::function<void(bool ok, const QString &previous, const QString &problem, bool noop)>;
    virtual void setModEnabledAsync(const QString &instanceId, const QString &fileName, bool enabled,
                                    const std::function<bool()> &current, const ModToggleDone &done) {
        QString previous, problem;
        bool noop = false;
        const bool ok = current() && setModEnabled(instanceId, fileName, enabled, &previous, &problem, &noop);
        done(ok, previous, problem, noop);
    }

    // ---------- 设置 / Java ----------
    virtual bool settings(AgentHostSettings *settings, QString *problem) = 0;
    virtual bool applySetting(const QString &key, const QJsonValue &value, QJsonObject *applied,
                              QString *problem) = 0;
    virtual bool javaVersions(QList<int> *majors, QString *problem) = 0;
    /// `java.list` 的逐项详情：`[{major, available, autoSelected}]`。默认按 majors 拼一份。
    virtual bool javaListDetails(QJsonArray *details, QString *problem) {
        if (details == nullptr) return false;
        *details = QJsonArray{};
        QList<int> majors;
        if (!javaVersions(&majors, problem)) return false;
        for (int major : majors) {
            details->append(QJsonObject{{QStringLiteral("major"), major},
                                        {QStringLiteral("available"), true},
                                        {QStringLiteral("autoSelected"), false}});
        }
        return true;
    }
    /// `java.select({major})`：只接受本机已发现的主版本，成功后写入设置。
    virtual bool selectJava(int major, QString *problem) {
        Q_UNUSED(major);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "当前宿主不支持选择 Java。");
        }
        return false;
    }
    /// 本机系统内存（`memory.suggest` 用）。默认实现就是 `SystemMemory::read()`；评测夹具覆盖它
    /// 给固定值，否则同一份用例换一台机器就换一个建议值。读到 0 也算读到了，按真实值回。
    virtual SystemMemory::Usage systemMemory() const { return SystemMemory::read(); }

    // ---------- 备份 ----------
    virtual bool backups(QList<AgentHostBackupRef> *items, QString *problem) = 0;
    virtual bool planBackup(const QString &instanceId, const QStringList &scopes,
                            AgentHostBackupPlan *plan, QString *problem) = 0;
    /// @param skipped 读不到、没进备份的文件（相对路径）；以前是静默跳过。
    virtual bool createBackup(const QString &sessionId, const QString &instanceId,
                              const AgentHostBackupPlan &plan, QString *backupId,
                              QString *problem, QStringList *skipped = nullptr) = 0;
    /// @param skippedSettings 修复备份里「修复后被改过、未还原」的设置键。
    /// @param keptModified 安装/修复后被改过或无法确认、因此留着没删的新增文件（相对路径）。
    virtual bool restoreBackup(const QString &sessionId, const QString &backupId,
                               QString *preRestoreBackupId, QString *problem,
                               QStringList *skippedSettings = nullptr,
                               QStringList *keptModified = nullptr) = 0;

    // ---------- 备份与加载器列表（异步，#498）----------
    //
    // 上面那三个同步方法要在主线程上等后台任务，在工具回调里会弹嵌套事件循环：等待期间界面照常
    // 收点击与关窗，事件循环退栈后直接回到已销毁的调用栈。工具层一律走下面这几个异步入口，
    // 宿主**不得**在 `done` 回调里同步执行；默认实现退回同步方法（测试夹具不用改）。

    struct BackupCreateResult {
        bool ok = false;
        QString backupId;
        QString problem;
        QStringList skipped;
    };
    using BackupCreateCompletion = std::function<void(const BackupCreateResult &)>;
    /// 异步建备份：立即返回，结果经 @p done 回主线程。
    virtual bool createBackupAsync(const QString &sessionId, const QString &instanceId,
                                   const AgentHostBackupPlan &plan,
                                   const BackupCreateCompletion &done, QString *problem) {
        Q_UNUSED(problem);
        BackupCreateResult result;
        result.ok = createBackup(sessionId, instanceId, plan, &result.backupId, &result.problem,
                                 &result.skipped);
        if (done) done(result);
        return true;
    }

    struct BackupRestoreResult {
        bool ok = false;
        QString preRestoreBackupId;
        QString problem;
        QStringList skippedSettings;
        QStringList keptModified;
    };
    using BackupRestoreCompletion = std::function<void(const BackupRestoreResult &)>;
    /// 异步还原备份：立即返回，结果经 @p done 回主线程。
    virtual bool restoreBackupAsync(const QString &sessionId, const QString &backupId,
                                    const BackupRestoreCompletion &done, QString *problem) {
        Q_UNUSED(problem);
        BackupRestoreResult result;
        result.ok = restoreBackup(sessionId, backupId, &result.preRestoreBackupId,
                                  &result.problem, &result.skippedSettings, &result.keptModified);
        if (done) done(result);
        return true;
    }

    // ---------- 加载器 ----------
    /// 查某个 Minecraft 版本可装哪些加载器版本（只读、走缓存）。
    /// @param loader 加载器键（fabric / forge / neoforge / quilt）；空 = 用实例当前那个。
    /// @param versionsOut 载器版本号，新到旧；@p stableOut 同一顺序的稳定档标。
    /// @param errorCode 可选：`invalid_arguments` / `missing_required_context` /
    ///        `not_found` / `timeout` / `network_error` / `unsupported_operation`。
    virtual bool loaderVersions(const QString &instanceId, const QString &loader,
                                const QString &minecraftVersion, QStringList *versionsOut,
                                QList<bool> *stableOut, QString *problem,
                                QString *errorCode = nullptr) = 0;

    struct LoaderVersionsResult {
        bool ok = false;
        QStringList versions;
        QList<bool> stable;
        QString problem;
        QString errorCode;
    };
    using LoaderVersionsCompletion = std::function<void(const LoaderVersionsResult &)>;
    /// 异步版 `loaderVersions()`（#498）：立即返回，结果经 @p done 回主线程。默认实现退回同步方法。
    virtual bool loaderVersionsAsync(const QString &instanceId, const QString &loader,
                                     const QString &minecraftVersion,
                                     const LoaderVersionsCompletion &done, QString *problem) {
        Q_UNUSED(problem);
        LoaderVersionsResult result;
        result.ok = loaderVersions(instanceId, loader, minecraftVersion, &result.versions,
                                   &result.stable, &result.problem, &result.errorCode);
        if (done) done(result);
        return true;
    }

    /// 装一个**独立的**加载器版本目录（`versions/<loaderId>/`），不碰任何实例的 json。
    /// @param loaderVersion 钉死的加载器版本号（不是频道键）。
    /// @param done 终态回调（装成 / 失败）；成功时给出装载器目录名。
    /// 实例当前的加载器状态（只读）：`{loaderId, loaderType, loaderVersion, minecraftVersion, jsonExists}`。
    virtual bool loaderStatus(const QString &instanceId, QJsonObject *data, QString *problem) = 0;

    using LoaderInstallCompletion =
        std::function<void(bool ok, const QString &loaderId, const QString &problem)>;
    virtual bool installLoaderVersion(const QString &minecraftVersion, const QString &loaderKind,
                                      const QString &loaderVersion,
                                      const LoaderInstallCompletion &done, QString *problem) = 0;

    /// 盘上的 `versions/<instanceId>/` 被智能体直接改过（`loader.attach` / `loader.rollback`）之后，
    /// 让宿主丢掉那一个版本的 json / meta 缓存。不实现就是“什么都不用做”（测试夹具与
    /// 不带缓存的宿主）；产品实现必须实现，否则切完加载器界面与启动参数还按旧 json 算。
    virtual void invalidateVersionCache(const QString &instanceId) { Q_UNUSED(instanceId); }

    // ---------- 资源搜索与安装 ----------
    // 三个方法都不收实例 id：只认 @p sessionId 锁定的那个实例（没锁回 `no_instance`）。
    // plan 含下载地址，留在宿主里，用 `token` 取回；审批请求与模型结果里都没有地址。

    using ResourceSearchCompletion =
        std::function<void(const AgentHostResourceSearchResult &result)>;
    virtual bool searchResources(const QString &sessionId,
                                 const AgentHostResourceSearchRequest &request,
                                 const ResourceSearchCompletion &done, QString *problem,
                                 QString *errorCode = nullptr) {
        Q_UNUSED(sessionId);
        Q_UNUSED(request);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "资源搜索尚未就绪。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }

    using ResourcePreviewCompletion =
        std::function<void(const AgentHostResourcePreviewResult &result)>;
    virtual bool previewResourceInstall(const QString &sessionId,
                                        const AgentHostResourceInstallRequest &request,
                                        const ResourcePreviewCompletion &done, QString *problem,
                                        QString *errorCode = nullptr) {
        Q_UNUSED(sessionId);
        Q_UNUSED(request);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "资源安装尚未就绪。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }

    using ResourceInstallCompletion =
        std::function<void(const AgentHostResourceInstallResult &result)>;
    virtual bool installResource(const QString &sessionId, const QString &token,
                                 const ResourceInstallCompletion &done, QString *problem,
                                 QString *errorCode = nullptr) {
        Q_UNUSED(sessionId);
        Q_UNUSED(token);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "资源安装尚未就绪。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    /// 拒绝、卡片失效、会话结束：丢掉这一份 plan。同 token 再来就不认了。
    virtual void discardResourcePreview(const QString &token) { Q_UNUSED(token); }

    // ---------- 升级 / 页面 ----------
    // 只在本地已安装列表里查找。点名时先匹配再读实例，不能把模型给的字符串直接用于读盘。
    static QStringList selectUpgradeTargetIds(QStringList installed, const QString &instanceId,
                                              const QString &targetId, qsizetype &total) {
        installed.removeAll(instanceId);
        total = installed.size();
        if (!targetId.isEmpty()) {
            return installed.contains(targetId) ? QStringList{targetId} : QStringList{};
        }
        return installed.mid(0, 40);
    }
    virtual bool upgradeInspect(const QString &instanceId, const QString &targetId,
                                QJsonObject *data, QString *problem) = 0;
    /// `upgrade.preflight`：只读预检目标版本下每个模组的替换发行版与依赖闭包。
    ///
    /// 用与执行同一套 `Presets::planModInstall()` 算，不下载、不写盘；平台查询只发模组文件的
    /// SHA-1，不发文件名。异步：结果经 @p done 回来（`data` 里带 `summary`）。
    /// @param targetId `upgrade.inspect` 的 `targets[].id`。
    /// @param errorCode 可选：`invalid_arguments` / `not_found` / `missing_required_context` /
    ///        `network_error` / `unsupported_operation`。
    using UpgradePreflightCompletion =
        std::function<void(const QJsonObject &data, const QString &problem)>;
    virtual bool upgradePreflight(const QString &instanceId, const QString &targetId,
                                  const UpgradePreflightCompletion &done, QString *problem,
                                  QString *errorCode = nullptr) {
        Q_UNUSED(instanceId);
        Q_UNUSED(targetId);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "升级预检尚未就绪。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    /// `upgrade.preflight` 原地升级入口：不要求目标已存在本地实例，直接按目标游戏版本与加载器预检。
    virtual bool upgradePreflightTarget(const QString &instanceId, const QString &gameVersion,
                                        const QString &loader, const QString &loaderVersion,
                                        const UpgradePreflightCompletion &done, QString *problem,
                                        QString *errorCode = nullptr) {
        Q_UNUSED(instanceId);
        Q_UNUSED(gameVersion);
        Q_UNUSED(loader);
        Q_UNUSED(loaderVersion);
        Q_UNUSED(done);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost", "原地升级预检尚未就绪。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
    /// 取消仍在飞的 `upgrade.preflight` 任务，置位取消标记并丢弃晚到结果。
    virtual void cancelUpgradePreflights() {}
    /// 只打开已有入口，不执行写操作（§9.4 `launcher.openPage`）。
    virtual bool openPage(const QString &page, const QString &instanceId, QString *problem) = 0;

    // ---------- 运行中的进程 / 服务端（只读） ----------

    /// `perf.sample`：会话锁定实例现在正在跑的游戏进程（没有就回 false 并写原因）。
    /// 默认不实现：测试夹具与评测宿主不用为它改代码，工具那一侧按"宿主不支持"报错。
    virtual bool runningGameProcess(const QString &instanceId, qint64 *processId,
                                    QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(processId);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost",
                                                   "当前宿主不支持读取运行中的游戏进程。");
        }
        return false;
    }

    /// `perf.jfr`：这一趟游戏用的 Java 运行时里 `jcmd` 与 `jfr` 的绝对路径（没有就回 false 并写
    /// 原因：JRE 不带这两个工具）。默认不实现。
    virtual bool jfrTools(const QString &instanceId, QString *jcmdPath, QString *jfrPath,
                          QString *problem) {
        Q_UNUSED(instanceId);
        Q_UNUSED(jcmdPath);
        Q_UNUSED(jfrPath);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost",
                                                   "当前宿主不支持查找 JFR 工具。");
        }
        return false;
    }

    /// `server.overview`：服务端会话关联的那台服务端、启动器自己记的那一份事实（端类型、版本、
    /// 端口、装好没有、Java、内存、JVM 参数）。**不含任何本机路径**；备注与 JVM 参数里万一带
    /// 路径，由工具那一侧再过一遍遮挡。默认不实现。
    /// @param errorCode 可选：`not_found`（服务端不在当前游戏目录）/ `unsupported_operation`。
    virtual bool serverFacts(const QString &serverId, QJsonObject *data, QString *problem,
                             QString *errorCode = nullptr) {
        Q_UNUSED(serverId);
        Q_UNUSED(data);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentLauncherHost",
                                                   "当前宿主不支持读取服务端信息。");
        }
        if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
        return false;
    }
};
