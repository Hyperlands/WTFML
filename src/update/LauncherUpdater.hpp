/**
 * @file LauncherUpdater.hpp
 * @brief 启动器自动更新的主流程：定时检查、下载、还原、自检，然后等退出时替换。
 *
 * 只给状态，不写任何给玩家看的句子。行为约定见 docs/features/LAUNCHER_UPDATE.md。
 */
#pragma once

#include "update/UpdateInstall.hpp"
#include "update/UpdateManifest.hpp"
#include "update/UpdateSources.hpp"
#include "update/UpdateStatus.hpp"

#include <QFutureWatcher>
#include <QObject>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;
class ResumableDownload;

namespace Update {
class RegionProbe;
}

struct LauncherUpdaterConfig {
    using SelfCheck = std::function<Update::SelfCheckResult(const QString &exe, const QString &version,
                                                            const std::function<bool()> &cancelled)>;

    bool supported = true;
    QString currentVersion;
    Update::Paths paths;
    QList<Update::Source> sources;
    QByteArray publicKey;  ///< 64 字节 X||Y
    int firstCheckMs = 10 * 1000;
    int intervalMs = 6 * 60 * 60 * 1000;
    SelfCheck selfCheck;  ///< 空 = 真的把新程序跑一遍
    /// 探测出口 IP 所在国家来决定线路顺序；空 = 不探测，按 sources 的原顺序试。
    QList<QUrl> regionProbeEndpoints;
    int regionProbeTimeoutMs = 4000;
    bool regionProbeFallbackChina = false;  ///< 探测全都不通时按哪个地区排线路

    static LauncherUpdaterConfig production();
};

class LauncherUpdater : public QObject {
    Q_OBJECT
public:
    explicit LauncherUpdater(QObject *parent = nullptr,
                             LauncherUpdaterConfig config = LauncherUpdaterConfig::production());
    ~LauncherUpdater() override;

    /// 这个构建能不能自己换自己：Windows 静态构建、且没有跑在隔离档案里。
    /// 为假时本类什么都不做，手动检查由「关于」页原有的 GitHub 查询承担。
    static bool supported();
    bool isSupported() const { return m_config.supported; }

    const UpdateStatus &status() const { return m_status; }
    void setMode(LauncherUpdateMode mode);
    void check();
    void download();
    void setRestartAfterExit(bool on);

signals:
    void statusChanged();
    void updateApplied(const QString &version);
    void updateRolledBack(const QString &version);

private:
    enum class Prepared { Ready, BadPackage, DiskFull, SelfCheckFailed, Cancelled };
    struct Attempt {
        int source = 0;
        QList<Update::Package> steps;  ///< 一个 zip，或依次套用的补丁；正在做的那一份已取出
    };

    void setStatus(UpdateState state, UpdateProblem problem = UpdateProblem::None);
    void announceLastUpdate();
    bool stagedMatches(const QString &version) const;
    void dropStaged();

    void startCheck(bool manual);
    void orderSourcesThenCheck();
    void fetchManifest(int source);
    void get(const QUrl &url, std::function<void(QNetworkReply *)> done);
    void sourceFailed(int source, UpdateProblem problem);
    void manifestReady(int source, const Update::Manifest &manifest);

    void startDownload(bool automatic);
    void buildAttempts(const QString &localSha256);
    void nextAttempt();
    void fetchStep();
    void attemptFailed(UpdateProblem problem);
    void prepare();
    void prepared(Prepared result);
    /// 把 @p base 加上下好的包变成 staged()；接力途中 @p base 就是上一段留下的 staged()。
    static Prepared runPrepare(const Update::Paths &paths, const QString &base, const Update::Package &package,
                               const std::function<bool()> &cancelled);
    QString packagePath() const { return m_config.paths.dir + QStringLiteral("/package.bin"); }

    LauncherUpdaterConfig m_config;
    LauncherUpdateMode m_mode = LauncherUpdateMode::Off;
    UpdateStatus m_status;
    QTimer m_timer;
    QNetworkAccessManager *m_network = nullptr;
    Update::RegionProbe *m_probe = nullptr;
    ResumableDownload *m_download = nullptr;
    QFutureWatcher<QString> m_hash;
    QFutureWatcher<Prepared> m_prepare;
    std::shared_ptr<std::atomic_bool> m_abort = std::make_shared<std::atomic_bool>(false);

    bool m_checking = false;
    bool m_manual = false;              ///< 这一次检查要不要把失败原因摆出来
    bool m_downloadAfterCheck = false;  ///< 检查都没成功过时点了「重试」
    bool m_downloading = false;         ///< 从开始下载到自检结束
    bool m_automatic = false;           ///< 这一份是自动下的，不是玩家点的
    UpdateStatus m_beforeCheck;
    std::optional<Update::Manifest> m_manifest;
    int m_source = 0;  ///< 清单来自哪条线路，下载先从它开始
    QList<Attempt> m_attempts;
    Attempt m_current;
    Update::Package m_step;      ///< 正在下载或还原的那一份
    bool m_relaying = false;     ///< 前面已经还原过至少一段，staged() 是中间产物
    qint64 m_finishedBytes = 0;  ///< 前面各段的合计
    UpdateProblem m_problem = UpdateProblem::None;
};
