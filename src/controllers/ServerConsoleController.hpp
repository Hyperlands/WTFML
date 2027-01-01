/**
 * @file ServerConsoleController.hpp
 * @brief 为每个服务端维护独立控制台，按服务端 ID 路由命令与输出。
 */
#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>

#include "server/ServerModel.hpp"
#include "settings/LauncherSettings.hpp"

class MainWindowUI;
class ServerConsolePage;
class ServerWorkspaceController;

class ServerConsoleController final : public QObject {
    Q_OBJECT

public:
    /// 这一层做不了、得回头问主窗口的三件事（都是"别处那一段"的入口）。
    struct Host {
        /// 往启动器日志里写一句（主窗口那句 `appendLog`）。
        std::function<void(const QString &)> log;
        /// 让它停下来（`ServerRunController::stop`）—— 页上那颗「停止」。
        std::function<void(const QString &)> stop;
        /// 强制结束（`ServerRunController::forceKill`）—— 页上那颗「强制结束」。
        std::function<void(const QString &)> forceKill;
        /// 设置页选的控制台行为；空 = 手动打开和关闭。
        std::function<ServerConsoleBehavior()> consoleBehavior;
    };

    ServerConsoleController(ServerWorkspaceController *workspace, MainWindowUI *ui, Host host,
                            QObject *parent = nullptr);

    /// 开启对应服务端的控制台，已有窗口时将其带到前台。
    void open(const QString &serverId);
    /// 按「控制台行为」处理服务端状态变化：自动开窗 / 停止后自动关窗。
    void onServerStateChanged(const QString &serverId, ServerModel::Status status);
    void refresh();
    void clearLog(const QString &serverId);
    void reloadLog(const QString &serverId);
    void appendLine(const QString &serverId, const QString &line);
    void announceForceKill(const QString &serverId, int seconds);
    void forget(const QString &serverId);
    void closeAll();
    bool hasLiveConsole(const QString &serverId) const;
    /// 主窗关闭时只保留可见且仍有输出的内置控制台。
    bool keepLiveConsolesOnClose();
    void resumeLiveConsoles();

signals:
    void openLauncherRequested();

private:
    void openInternal(const QString &serverId, bool automatic);
    void exportLog(ServerConsolePage *page, const QString &serverId);

    ServerWorkspaceController *m_workspace = nullptr;
    MainWindowUI *m_ui = nullptr;
    Host m_host;
    QHash<QString, QPointer<ServerConsolePage>> m_windows;
};
