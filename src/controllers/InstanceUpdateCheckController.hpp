#pragma once
#include <QHash>
#include <QObject>
#include "InstanceFilesPage.hpp"
#include "download/ResourceCatalog.hpp"
#include <QPointer>
#include <QSet>
#include "download/ModDependencies.hpp"
#include "manage/InstanceIconLookup.hpp"

class MainWindow;
class InstanceSettingsDialog;
class QThread;

// Owns this workflow and its transient state; shared session caches stay with MainWindow.
class InstanceUpdateCheckController final : public QObject {
public:
    explicit InstanceUpdateCheckController(MainWindow *owner);
    ~InstanceUpdateCheckController() override;
    void waitForLookup();
    void invalidateClientCheck(const QString &instanceId);
    void decorateServerMods(const QString &serverId, const QString &folder,
                            QList<InstanceFilesPage::ListedFile> &files);
    /// 服务端的模组更新检查（结果记在 `server:<id>` 键上，和客户端实例完全隔离）。
    void checkServerUpdates(const QString &serverId);
    QPair<qint64, qint64> serverModStamp(const QString &path) const {
        return m_serverMods.stamps.value(path, {-1, -1});
    }

    /// @param selectedPaths 只查这几个模组文件；空 = 查整个 `mods/`。资源包、数据包、
    /// 光影包不在检查范围内（见 `checkInstanceUpdates()` ①）。
    void checkInstanceUpdates(const QString &instanceId, InstanceSettingsDialog *dialog,
                                     const QStringList &selectedPaths);
    void beginUpdateCheck(const QString &instanceId, InstanceSettingsDialog *dialog,
                          const QStringList &paths, const ModDependencies::Target &target,
                          const QString &targetProblem, const QSet<QString> &selectedScope);

    void onUpdateCheckLookupFinished(const InstanceIconLookup::Result &result,
                                            const QString &instanceId);
    void requestUpdateCheckVersions(const QString &requestKey);
    void onUpdateCheckLatestFinished(
    const QString &requestKey, const QHash<QString, ResourceCatalog::VersionEntry> &latest,
    const QString &problem);
    void onUpdateCheckVersionsFinished(const QString &requestKey,
                                              const QList<ResourceCatalog::VersionEntry> &versions,
                                              const QString &problem);
    void finishUpdateCheck(QString instanceId);
private:
    MainWindow &m_owner;
    // 列表监听目录变化。文件替换、启停或切服后，旧异步结果不能写回新的一页。
    struct ServerMods {
        QString id;
        QString folder;
        QHash<QString, QPair<qint64, qint64>> stamps;
        QHash<QString, QString> notes;
        QHash<QString, QPixmap> icons;
        quint64 generation = 0;
    } m_serverMods;
    QString m_pendingServer;
    void refreshServerMods();
    struct UpdateCheckRun {
        quint64 serverGeneration = 0;
        QString gameDirectory;
        bool obsolete = false;
        /// 这一趟只查选中的那几个文件。空 = 整个 `mods/`。
        QSet<QString> selectedScope;
        /// 反查那一趟读不动的文件数（这几条没有结论可判，收尾时算进「未能检查」）。
        int unreadable = 0;
        /// 反查那一趟自己没跑完（整趟失败，一条结论都没有）。
        bool lookupFailed = false;
        /// 这一趟查的是哪个实例（回来时按它认人：用户在等着的时候完全可能换了实例设置页）。
        QString instanceId;
        /// 这一趟开始时的目标（游戏版本 / 加载器 / 来源）。整趟用同一份：钥匙、请求体和
        /// 判定读的都是它，中途重读实例 meta 会让前后两半对不上（#349）。
        ModDependencies::Target target;
        /// 还差几发没回来。**只有它到 0 才收尾** —— 少等一发的话，报告里会凭空少几条，
        /// 而屏幕上一点异常都没有（"这个模组已经是最新的"和"没查到"是两句话）。
        int pending = 0;
        /// 钥匙（`versionsRequestKey`）→ 等这个答案的那几条文件。
        ///
        /// 为什么要按钥匙分组、而不是"一个项目一个条目"：同一个资源在 mods/ 里摆两份是
        /// 常事（`X.jar` 和 `X.jar.disabled` 也在候选里），两份**同一次答案就能判**，
        /// 所以一发请求判两条。**反查那一趟回来之后才有它**（那时才知道哪个文件是哪个项目）。
        QHash<QString, QList<ModDependencies::InstalledItem>> itemsByKey;
        QSet<QString> waitingKeys;
        QSet<QString> activeVersionKeys;
        /// NOTE: 同一个 sha1 底下可能挂着**两条路径**（`X.jar` 和 `X.jar.disabled`）——
        /// 那一发只问一次，两条照同一份答案判。
        QHash<QString, QHash<QString, QList<ModDependencies::InstalledItem>>> batchItems;
        /// 批量那一发的钥匙 → 发那一发时要递回去的**加载器**（空串 = 不带这一格）。
        /// 刻意**不放进钥匙里再拆**：拆字符串的写法一改就静默对不上（同 `versionsKeyFor`
        /// 那段说的道理），而从 `batchItems` 里读第一条也在读同一个值 —— 存一份最省事。
        QHash<QString, QString> batchLoader;
        QSet<QString> pendingBatchKeys;
        /// 批量那几发**一共答出来过哪些 sha1**（跨所有批量钥匙攒的一份）。
        ///
        /// 只给"退回问 CurseForge"那一拨当判据用（"Modrinth 到底答没答过这一个哈希"）——
        /// 批量分了几发之后，单看某一发的回复就判不全了，见 `onUpdateCheckLatestFinished()`
        /// 里那两段。
        QSet<QString> batchAnswered;
        /// 现在**一个文件只查一家**：两家都有时走 Modrinth（这一栏就是等它先答），只有
        /// CurseForge 认出来的照旧直接问 CurseForge。而 Modrinth 那一发**没给出
        /// 这个 sha1 的答案**时（作者只往 CF 传过那一版 / 这个哈希不在 Modrinth 的表里），
        /// 这一栏**退回问 CurseForge** —— 见 `onUpdateCheckLatestFinished()` 那一处。
        ///
        /// NOTE: "两家都认得出"这件事**必须能跨会话**（同一个文件下次不会再重查一遍）：
        /// `InstanceIconLookup` 的盘上缓存一个文件记主身份 + `fallbacks`（#354）。那一版只留
        /// 一条时这一栏永远是空的 —— Modrinth 那条身份早被 CurseForge 挤掉了。
        ///
        /// NOTE: 这一栏非空 ⇒ `batchItems` 非空（能押在这儿的前提就是"同一个文件 Modrinth
        /// 也认出来了"，那种文件一定在 `batchItems` 里）—— 所以"只有它非空才收尾"那句
        /// 判据（`pendingBatchKeys` 非空）一定立着。
        QHash<QString, QList<ModDependencies::InstalledItem>> fallbackItems;
        QList<ModDependencies::UpdateVerdict> verdicts;
        /// NOTE: 值就是 `judgeUpdate()` 认定"最新"的那一条（先按发布日期排序、再筛掉
        /// 不支持目标实例的版本；**不是**接口顺序的第一条）。判"最新"和拿"最新那一版"
        /// 必须是同一句话，不另算一份。
        QHash<QString, ResourceCatalog::VersionEntry> latestByPath;
        QString lookupNote;
        /// 点「检查更新」那一颗按钮时开着的那一页。**弱引用** —— 结果回来的时候这一页
        /// 完全可能已经被收掉了（那几发是异步的），那时候**不碰它**（往一个已经析构了的
        /// 对话框上写是 use-after-free，不是"多画一笔"；同 ServerPingRun::dialog 那段）。
        QPointer<InstanceSettingsDialog> dialog;
        /// 跑着的时候就把重活派出去的那个线程（跑完 deleteLater，见 startInstanceFileIconLookup
        /// 那套写法）。
        QThread *thread = nullptr;
    };
    UpdateCheckRun m_updateCheck;
    void dispatchVersionChecks();
    QHash<QString, QPointer<InstanceSettingsDialog>> m_pendingChecks;
    QHash<QString, QString> m_lastIncompleteReports;
};
