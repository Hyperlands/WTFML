/**
 * @file EasyTierBackend.hpp
 * @brief EasyTier 适配：把独立进程和本机 RPC 包装成 NetworkBackend。
 *
 * 这里只做四件事：按安全策略写房间配置、用 QProcess 参数数组起进程、轮询本机状态、
 * 收尾时把进程和临时凭据清干净。房间码、好友列表、Minecraft 端口都不在这里。
 *
 * NOTE: RPC 门户与 easytier-cli 的输出格式随 EasyTier 版本变化。固定版本升级时，
 * 先用 tests/core_modules/NetworkTests.cpp 里的解析用例核对，再改 applyRpcStatus/
 * parsePeerTable。
 */
#pragma once

#include "NetworkBackend.hpp"
#include "NetworkSecurityPolicy.hpp"
#include "NetworkStatusMonitor.hpp"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QPointer>
#include <QStringList>
#include <QTimer>

namespace Network {

/// 运行时二进制位置。由 NetworkRuntimeManager 解析后传进来，这里只负责用。
struct EasyTierPaths {
    QString coreBinary;  ///< easytier-core
    QString cliBinary;   ///< easytier-cli，可空；空时只走 RPC
};

struct EasyTierOptions {
    PolicyOptions policy;
    int startTimeoutMs = 15000;
    int rpcTimeoutMs = 5000;
    int stopTimeoutMs = 5000;
    int pollIntervalMs = 500;
};

class EasyTierBackend final : public NetworkBackend {
    Q_OBJECT

public:
    explicit EasyTierBackend(QObject *parent = nullptr);
    ~EasyTierBackend() override;

    void configure(const EasyTierPaths &paths, const QString &workDir, const EasyTierOptions &options = {});

    EngineKind kind() const override { return EngineKind::EasyTier; }
    BackendCapabilities capabilities() const override;
    bool start(const RoomConfig &room, QString *problem) override;
    void stop() override;
    NetworkSnapshot snapshot() const override { return m_snapshot; }
    bool processRunning() const override;
    /// 用 `easytier-cli port-forward add` 热加一条转发规则（2.6.4 支持，不用重启引擎）。
    bool addPortForward(const PortForwardRule &rule) override;

    /// 本机绑定信息（端口、令牌、PID、运行目录）。令牌只给同进程的 RPC 客户端用。
    RuntimeBinding binding() const { return m_binding; }

    // ---- 纯解析，验证工程直接调用 ----

    /// 解析 `easytier-cli -o json peer`。`cost` 为 Local 的那一行是本机，只取 IP 不算成员。
    static bool parsePeerJson(const QByteArray &json, QList<PeerInfo> *peers, QString *selfVirtualIp,
                              QString *problem = nullptr);

    /// 解析 easytier-cli 的表格输出（竖线分隔）。`cost` 为 Local 的本机行会写进 selfVirtualIp。
    static QList<PeerInfo> parsePeerTable(const QString &text, QString *selfVirtualIp = nullptr);

    /// 把 RPC 返回的 JSON 映射成快照。认不出任何字段时返回 false 并写 problem。
    static bool applyRpcStatus(const QJsonObject &root, NetworkSnapshot *snapshot, QString *problem);

private slots:
    void poll();
    void onRpcProbeFinished();
    void onCliProbeFinished(int exitCode, QProcess::ExitStatus status);
    void onProbeTimeout();
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onProcessError(QProcess::ProcessError error);

private:
    void publish(RoomState state, const QString &reason);
    void applyObservation(const NetworkObservation &observation);
    bool writeConfigFile(const RoomConfig &room, quint16 listenPort, QString *problem);
    bool probeStatus(NetworkSnapshot *snapshot, QString *problem);
    bool probeRpc(NetworkSnapshot *snapshot, QString *problem);
    bool probeCli(NetworkSnapshot *snapshot, QString *problem);
    void teardownProcess(int timeoutMs);
    void emitLog(const QString &line);
    void removeConfigFile();
    void rememberSecrets(const RoomConfig &room);
    void startRpcProbe();
    void startCliProbe();
    void finishProbeFailure(const QString &problem);

    EasyTierPaths m_paths;
    EasyTierOptions m_options;
    QString m_workDir;
    RoomConfig m_room;
    QString m_configPath;
    RuntimeBinding m_binding;
    NetworkStatusMonitor m_monitor;
    NetworkSnapshot m_snapshot;
    QProcess m_process;
    QTimer m_pollTimer;
    QElapsedTimer m_rpcDeadline;
    QNetworkAccessManager m_network;
    QPointer<QNetworkReply> m_rpcReply;
    QProcess m_cliProbe;
    QTimer m_probeGuard;
    bool m_probeInFlight = false;
    QString m_probeProblem;
    QStringList m_secrets;
    bool m_stopping = false;
};

}  // namespace Network
