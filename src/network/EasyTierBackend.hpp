/**
 * @file EasyTierBackend.hpp
 * @brief EasyTier 适配：把独立进程和本机管理接口包装成 NetworkBackend。
 *
 * 这里只做四件事：按安全策略写房间配置、用 QProcess 参数数组起进程、经 easytier-cli
 * 读状态与改转发、收尾时把进程和临时凭据清干净。房间码、好友列表、Minecraft 端口都不在这里。
 *
 * 状态来源：EasyTier 的 rpc_portal 是它自己的 TCP RPC，没有 HTTP 接口，所以一律调
 * `easytier-cli -p 127.0.0.1:<rpc> -o json peer`，每次一个子进程，异步等结果，不阻塞界面线程。
 * 不用 `node`：它的 JSON 里带着房间密钥原文和本机公网地址。
 *
 * NOTE: easytier-cli 的 JSON 字段随 EasyTier 版本变化。升级固定版本时，先用
 * tests/core_modules/NetworkTests.cpp 里的 2.6.4 样本核对 parsePeerJson / parseProxySources。
 */
#pragma once

#include "NetworkBackend.hpp"
#include "NetworkSecurityPolicy.hpp"
#include "NetworkStatusMonitor.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QProcess>
#include <QStringList>
#include <QTimer>

#include <functional>

namespace Network {

/// 运行时二进制位置。由 NetworkRuntimeManager 解析后传进来，这里只负责用。
struct EasyTierPaths {
    QString coreBinary;  ///< easytier-core
    QString cliBinary;   ///< easytier-cli，读状态和改转发都靠它，不能为空
};

struct EasyTierOptions {
    PolicyOptions policy;
    int startTimeoutMs = 15000;
    int rpcTimeoutMs = 5000;   ///< 启动后多久内 easytier-cli 必须第一次查通
    int stopTimeoutMs = 5000;
    int pollIntervalMs = 1000;
    int cliTimeoutMs = 4000;   ///< 单次 easytier-cli 调用的上限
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
    void addPortForward(const PortForwardRule &rule,
                        std::function<void(bool ok, const QString &problem)> done) override;
    void removePortForward(const PortForwardRule &rule, std::function<void()> done) override;
    void inboundSources(quint16 port, std::function<void(bool ok, const QStringList &sources)> done) override;

    /// 本机绑定信息（RPC 端口、PID、运行目录）。
    RuntimeBinding binding() const { return m_binding; }

    // ---- 纯解析，验证工程直接调用 ----

    /// 解析 `easytier-cli -o json peer`：`cost` 为 `Local` 的一行是本机（给虚拟 IP，不算成员），
    /// 其余每行一个成员（hostname、虚拟 IP、延迟、直连与否）。不是 JSON 数组时返回 false。
    static bool parsePeerJson(const QByteArray &json, NetworkSnapshot *snapshot, QString *problem = nullptr);

    /// 解析 `easytier-cli -o json proxy`：目标端口是 port、还没关闭的连接，各自的 `虚拟 IP:端口`。
    static QStringList parseProxySources(const QByteArray &json, quint16 port);

private slots:
    void poll();
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onProcessError(QProcess::ProcessError error);

private:
    using CliDone = std::function<void(bool ok, const QByteArray &output, const QString &problem)>;

    void publish(RoomState state, const QString &reason);
    void applyObservation(const NetworkObservation &observation);
    bool writeConfigFile(const RoomConfig &room, quint16 listenPort, QString *problem);
    void teardownProcess(int timeoutMs);
    void emitLog(const QString &line);
    void removeConfigFile();
    void rememberSecrets(const RoomConfig &room);
    void runCli(const QStringList &arguments, CliDone done);
    void killCliProcesses();
    void onPeerProbe(bool ok, const QByteArray &output, const QString &problem);
    void failStartup(const QString &problem);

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
    bool m_probeInFlight = false;
    bool m_rpcSeen = false;  ///< easytier-cli 至少查通过一次；之后的偶发失败不判引擎失败
    QStringList m_secrets;
    bool m_stopping = false;
};

}  // namespace Network
