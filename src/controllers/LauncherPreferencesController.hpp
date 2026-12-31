#pragma once

#include "settings/LauncherSettings.hpp"

#include <QObject>
#include <QUrl>
#include <functional>

class GlobalJavaSettings;
class MainWindowUI;
class QNetworkAccessManager;
class ResourceStore;
class VersionManager;

class LauncherPreferencesController final : public QObject {
    Q_OBJECT

public:
    struct Host {
        std::function<void(const QString &)> log;
        std::function<void()> refreshInstalled;
        std::function<void()> refreshAvailable;
        QUrl releaseApiUrl{};
    };

    LauncherPreferencesController(MainWindowUI *ui, LauncherSettings *settings,
                                  GlobalJavaSettings *javaSettings,
                                  VersionManager *versions, ResourceStore *resources,
                                  Host host, QObject *parent = nullptr);

    void launcherBehaviourChanged();
    void downloadSourceChanged();
    void downloadConcurrencyChanged();
    void downloadSpeedLimitChanged();
    void downloadProxyModeChanged();
    void downloadProxyManualChanged();
    void downloadAutoIntoInstanceChanged();
    void warnMissingDependenciesChanged();
    void gameLogWindowModeChanged();
    void serverConsoleStyleChanged();
    void serverConsoleBehaviorChanged();
    void warnDuplicateLaunchChanged();
    void warnWorldLossChanged();
    void processPriorityChanged();
    void gameWindowSizeChanged();
    void gameWindowModeChanged();
    void updateGameWindowSizeEnabled();
    void syncDownloadSource();
    void syncDownloadConcurrency();
    void syncDownloadSpeedLimit();
    void syncDownloadProxy();
    void syncCatalogCredentials();
    void curseForgeApiKeyEdited();
    void garbageCollectorChanged();
    void applyExtraJvmArgs();
    /// 「启动包装器」那一行改完（失焦 / Ctrl+Enter）：校验后落盘，并把那句结果写进日志。
    /// 校验只判"这一行拆不拆得开 / 拆开了能不能用"（`LaunchWrapper` 那一层），**不拦**
    /// 程序不在盘上那一档 —— 那条判据留给真要启动的那一次（见 LaunchController）。
    void applyLaunchWrapper(const QString &command);
    /// 查 GitHub 发布接口，结果直接画到「关于」页；有新版时只给 ManualOnly（开发构建与 Linux 用）。
    void checkLauncherUpdate();

signals:
    /// 「关于」页的更新按钮与「启动器更新」那一项（已落盘）。
    void updateCheckRequested();
    void updateDownloadRequested();
    void updateRestartRequested();
    void launcherUpdateModeChanged(LauncherUpdateMode mode);

private:
    void log(const QString &message) const;

    MainWindowUI *m_ui = nullptr;
    LauncherSettings *m_settings = nullptr;
    GlobalJavaSettings *m_javaSettings = nullptr;
    VersionManager *m_versions = nullptr;
    ResourceStore *m_resources = nullptr;
    Host m_host;
    QNetworkAccessManager *m_updateNetwork = nullptr;
};
