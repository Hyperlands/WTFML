/**
 * @file PlayAfterInstall.hpp
 * @brief 「确认一次」之后那段全自动：`play.install` 排上的安装任务装完就正式启动那个实例。
 *
 * 依据是那一次批准（方案 §6.1）：模型不在这条链上 —— 整合包可能装十几分钟，让模型一直挂着
 * Pending 既费 token，又受会话取消、换页、重启的影响。
 *
 * 口径：
 * - 只订 `Tasks::TaskManager` 的终态；成功才启动，失败与取消都不启动；
 * - 同一个任务重复终态只启动一次；几个任务各管各的；
 * - 只放在内存里：重启后安装若被续上（#355 的恢复记录），只是装完，不自动启动；
 * - 与窗口无关：HUD 收起、展开、切回完整界面都照常接着启动。
 *
 * 进度（B7）：安装任务的进度、终态，和装完之后那一次启动的进度、结果，都从这里发信号给 HUD
 * （HUD 自己不轮询任务账本）。安装那一行通常是当前步骤名；这一步有小字（`TaskStep::note`）时
 * 显示小字 —— Java 下载那三分钟就是靠这一点把百分比送到 HUD 的。
 * 启动那一项认的是「登记之后、同一个实例新建的 Launch 任务」。
 * `play.launch`（启动已有实例）也走同一套：宿主启动前 `expectLaunch()`、回来后 `launchReturned()`（#453）。
 *
 * 装完之后还有三件事（HUD 修复单 B）：
 * - **结果回到对话**（#1）：终态那句话经 `conversationNote()` 交给 `AgentController::notePlayOutcome()`，
 *   写进 `watch()` 那一刻记下的那条会话。失败原因原样带出去（Java 自动下载失败会让整条安装带原因中止）。
 * - **没登录不启动**（#2）：账号没就绪就记下这一个实例、发 `launchNeedsLogin()`，等 `onAccountReady()`
 *   再启动，只触发一次。
 * - **内存**（#6、#2）：`MemoryFacts` 由主窗口给（包里 Memory Settings 的客户端最低值、清单的建议值、
 *   生效值、当前可用内存）。手动档、生效值低于要求值时说一句：要求值放得进当前可用内存时说设置页
 *   当前分配多少，放不下时只提醒。自动档不动。这一发启动的内存跟设置页走，不改任何设置。
 */

#pragma once

#include "tasks/TaskId.hpp"

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>

#include <functional>

namespace Tasks {
class TaskManager;
}

class PlayAfterInstall : public QObject {
    Q_OBJECT

public:
    /// 装成功之后做什么：正式启动这个实例（实例名就是 `versions/` 下面那个目录名）。
    using LaunchCallback = std::function<void(const QString &instanceName)>;

    /// 装好那一刻的四格事实（#6），由主窗口算好递进来：要求值来自包里的 Memory Settings 与导入报告，
    /// 生效值来自 `EffectiveJavaSettings`，可用内存问系统。判据留在这里，测试才好钉。
    struct MemoryFacts {
        /// 整合包建议分配（CurseForge 清单的 `recommendedRam`，0 = 包里没写）
        int recommendedMb = 0;
        /// 整合包要求的客户端最低内存（Memory Settings 的 `minimumClient`，0 = 包里没写这个模组/没写值）。
        /// 有它就用它：启动时那条检查用的也是它。
        int minimumMb = 0;
        int effectiveMb = 0;   ///< 这次启动真的会给 JVM 的 -Xmx
        bool autoMemory = true;  ///< 自动档：值由我们现算，不提示也不改设置
        /// 本机**当前**可用物理内存（MB，-1 = 问不到）。判据是"要求值放不放得进现在这点内存"，
        /// 和启动检查（`MemoryBudget::lowMemory()`）同一个口径。
        qint64 availableMb = -1;
    };
    using MemoryProbe = std::function<MemoryFacts(const QString &instanceName)>;

    explicit PlayAfterInstall(QObject *parent = nullptr);

    void setTaskManager(Tasks::TaskManager *tasks);
    void setLaunchCallback(LaunchCallback callback) { m_launch = std::move(callback); }

    /// 账号就绪判据（`offlineIdentity() || loggedIn()` 这一条，由主窗口给；不注入就算就绪）。
    void setAccountReadyProbe(std::function<bool()> probe) { m_accountReady = std::move(probe); }
    /// 这次安装属于哪一条对话（`watch()` 时问一次，结果回到那条会话里）。
    void setSessionProbe(std::function<QString()> probe) { m_sessionProbe = std::move(probe); }
    /// 建议内存、要求内存与当前可用内存（#6、#2）。
    void setMemoryProbe(MemoryProbe probe) { m_memoryProbe = std::move(probe); }

    /// 记一条：这个任务装完就启动这个实例。同一个任务重复记是空操作。
    void watch(Tasks::TaskId taskId, const QString &instanceName);
    bool watching(Tasks::TaskId taskId) const { return m_watched.contains(taskId); }
    /// 这个实例正被一条「装完就启动」盯着（还在装，或装完那一段还没收尾）。完成弹窗据此让位。
    bool watchingInstance(const QString &instanceName) const;
    /// 这次待启动的实例所属的会话（没有就是空串）。
    QString sessionOf(const QString &instanceName) const { return m_sessions.value(instanceName); }
    /// 装好了、等登录的那个实例（没有就是空串）。
    QString waitingForLogin() const { return m_pendingLoginName; }
    int pendingCount() const { return int(m_watched.size()); }

    /// 终态事件（`attach` 之后由 `TaskManager::taskFinished` 喂；测试直接调）。
    void onTaskFinished(Tasks::TaskId id, bool success);
    /// 任务有变化（`TaskManager::taskChanged` 喂）：盯着的安装、认领到的启动发进度。
    void onTaskChanged(Tasks::TaskId id);
    /// 马上要启动这个实例：登记下来认领接下来新建的 Launch 任务，并先报一次「启动 <实例>」（不确定进度）。
    void expectLaunch(const QString &instanceName);
    /// 启动回调那一趟（同步路径）走完了：一个启动任务都没建出来（早退）就按失败收尾。
    void launchReturned(const QString &instanceName);
    /// 这个启动任务是不是装完自动启动的那一次（HUD 的 ▷ 失败行据此让位给对话区那一行）。
    bool ownsLaunchTask(Tasks::TaskId id) const { return m_launchTasks.contains(id); }
    /// 账号就绪了（登录成功 / 选中离线账号）：装好等着启动的那一个接着启动，只这一次。
    void onAccountReady();

signals:
    /// 安装进度：@p step 是这一行该显示的字（步骤名，或步骤的小字，见 .cpp 的 `stepLineOf()`）；
    /// @p percent < 0 是不可测（带小字时百分比已经写在字里）；@p waiting 是还在排队。
    void installProgress(const QString &instanceName, const QString &step, int percent, bool waiting);
    void installFailed(const QString &instanceName, const QString &reason);
    void installCancelled(const QString &instanceName);
    /// 装完之后那一次启动的进度（刚装完、启动任务还没建出来时 @p percent 为 -1）。
    void launchProgress(const QString &instanceName, const QString &step, int percent);
    /// 启动有结果：游戏起来了（启动任务成功）或失败（@p reason 是任务的失败原因）。
    void launchResult(const QString &instanceName, bool started, const QString &reason);
    /// 装好了但账号没就绪：不启动，HUD 显示「登录后自动启动」那一行。
    void launchNeedsLogin(const QString &instanceName);
    /// 要写进对话的一句（#1）。@p sessionId 是 `watch()` 那一刻的会话，空串就交给调用方兜底。
    void conversationNote(const QString &sessionId, const QString &text);
    /// 内存那一句（#2）：只提醒，不改设置。HUD 那一头的连线已去掉，留这个信号是给测试和别的宿主用。
    void memoryNotice(const QString &instanceName, const QString &text);

private:
    void announceMemory(const QString &instanceName, const QString &sessionId);
    void note(const QString &sessionId, const QString &text);
    void settle(const QString &instanceName);
    /// 同 `settle()`，但名字要留到本轮事件循环走完才摘（安装失败那一格用，见 .cpp）。
    void settleSoon(const QString &instanceName);

    Tasks::TaskManager *m_tasks = nullptr;
    LaunchCallback m_launch;
    std::function<bool()> m_accountReady;
    std::function<QString()> m_sessionProbe;
    MemoryProbe m_memoryProbe;
    /// 任务号 → 实例名。只在内存里（方案 §6.3「重启」那一条）。
    QHash<Tasks::TaskId, QString> m_watched;
    /// 实例名 → 这条安装所属的会话号（`watch()` 时问一次，`settle()` 收尾时摘掉）。
    /// 只在「装完自动启动」这一段有效：`play.launch` 同一个实例时查不到旧会话。
    QHash<QString, QString> m_sessions;
    /// 被盯过、这整段还没收尾的实例（完成弹窗据此让位；终态与启动结果到达时摘掉）。
    QSet<QString> m_tracked;
    /// 装好了、已叫启动、还没认领到启动任务的实例。
    QSet<QString> m_launching;
    /// 认领到的启动任务 → 实例名（收尾后也留着，给 `ownsLaunchTask()` 认）。
    QHash<Tasks::TaskId, QString> m_launchTasks;
    /// 已经报过结果的启动任务：重复终态（换会话、重复回调）只报一次。
    QSet<Tasks::TaskId> m_reportedLaunchTasks;
    /// 装好了、账号还没就绪，等登录回来再启动的那一个（只留一个，只触发一次）。
    QString m_pendingLoginName;
    QString m_pendingLoginSession;
};
