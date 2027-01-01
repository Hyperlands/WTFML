/**
 * @file ServerWorkspaceController.hpp
 * @brief 持有全部服务端进程及其生命周期，向主窗口暴露稳定的领域信号。
 */
#pragma once

#include <QObject>
#include <QHash>
#include <QStringList>

#include "server/ServerProcess.hpp"
#include "download/ServerInstall.hpp"

class QTimer;

class ServerWorkspaceController final : public QObject {
    Q_OBJECT

public:
    explicit ServerWorkspaceController(QObject *parent = nullptr);

    ServerRun::ServerProcess *ensureProcess(const QString &serverId);
    ServerRun::ServerProcess *process(const QString &serverId) const;
    QStringList runningServerIds() const;
    /// 外部服务端只参与展示和写入保护，不能加入命令、停服和自动重启的会话表。
    QStringList externalServerIds() const;
    bool isExternalRunning(const QString &serverId) const;
    void removeProcess(const QString &serverId);
    bool detach(const QString &serverId);
    void restoreManaged(const QStringList &serverIds);

    static ServerInstall::Plan launchPlan(const QString &serverId, QString *problem = nullptr);
    static int countEnabledMods(const QString &serverDir);
    static qint64 defaultWorldBytes(const QString &serverDir);

signals:
    void message(const QString &text);
    void statusChanged(const QString &serverId, ServerModel::Status status);
    void connectionChanged(const QString &serverId);
    void externalStateChanged(const QString &serverId);
    void lineAppended(const QString &serverId, const QString &line);
    void logReset(const QString &serverId);
    void forceKillAvailable(const QString &serverId);
    void exited(const QString &serverId, int exitCode);

private:
    void scanExternalServers();
    QTimer *m_externalTimer = nullptr;
    bool m_scanningExternal = false;
    QStringList m_externalIds;
    QString m_serversRoot;
    QHash<QString, ServerRun::ServerProcess *> m_processes;
};
