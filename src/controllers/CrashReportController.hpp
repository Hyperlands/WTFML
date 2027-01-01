#pragma once

#include "diag/GameExitDiagnosis.hpp"
#include "tasks/TaskId.hpp"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>

#include <functional>

class ActivityCenterController;
class OverlayHost;
class QTimer;
class QWidget;

class CrashReportController final : public QObject {
    Q_OBJECT

public:
    struct LaunchFacts {
        QString instanceId;
        QString instanceName;
        QString accountName;
        qint64 processId = 0;
        qint64 startedAtMs = 0;
        int requiredJavaMajor = 0;
        QString javaPath;
        int xmxMb = 0;
        int xmsMb = 0;
        QString loaderName;
        QString loaderVersion;
        QString gameScope;
        bool adopted = false;
        QString reportName;
        qint64 logBytes = 0;
    };

    struct Host {
        std::function<void(const QString &instanceId, const QString &page)> openSettings;
        std::function<void(const QString &)> log;
        /// 「使用智能体询问」：把这次崩溃的摘要、实例 id、crashKey 与**用户挑的对话**交给智能体页。
        /// 接收失败返回 false。@p sessionId 为空 = 「新建对话」（原来的默认路径）。
        std::function<bool(const QString &context, const QString &instanceId,
                           const QString &crashKey, const QString &sessionId)>
            askAgent;
        /// 二级弹窗「使用已有对话或新建对话」。空 = 不摆，直接走「新建对话」。
        /// @param sessionIdOut 选中的对话 id；空串 = 用户按了「新建对话」。
        /// @return false = 用户按了「取消」（调用方回到上一级弹窗）。
        std::function<bool(const QString &instanceId, QString *sessionIdOut)> pickAgentConversation;
        /// 启动器现在有没有一扇**看得见的**界面（完整界面或 HUD）。空 = 一直按看得见算。
        ///
        /// 崩溃那一刻启动器常常是藏着的（「启动后」那三档、HUD 形态、用户自己收进托盘）。
        /// 卡片挂在主窗的覆盖层上，界面看不见时先排队，等界面回来再摆（见 `flushPendingDialogs()`）。
        std::function<bool()> launcherVisible;
        /// 宿主可接管日志保存位置选择，返回空路径表示取消。默认使用系统保存框。
        std::function<QString(const QString &suggested)> chooseLogExportPath{};
    };

    CrashReportController(ActivityCenterController *activity, OverlayHost *overlay,
                          QWidget *dialogParent, Host host, QObject *parent = nullptr);

    Tasks::TaskId report(int sessionId, int exitCode, bool crashed,
                         const LaunchFacts &launch, const QString &errorLog,
                         const QString &fullLog);
    QSet<Tasks::TaskId> recordIds() const;
    bool hasRecord(Tasks::TaskId id) const;

    /// 账上**还没处理掉**的那几笔异常退出 —— 底栏那颗红方块的判据就是"这个空不空"。
    ///
    /// 【为什么不是 recordIds()】
    ///
    /// `m_records` 只在 `report()` 里顺手清一遍（见那个函数开头那两行），所以它**留着已经
    /// 作废的号**是常态；而"用户处理掉没有"这件事只有账本说得清（`Tasks::TaskManager::has()`：
    /// 清掉那一项 —— 任务中心里那颗「清理」走的就是 `clearFinished()` —— 号就从账本里没了）。
    /// 于是这里的每一项都要过一遍账本，回出去的是**两处都还在**的那些。
    QSet<Tasks::TaskId> pendingRecordIds() const;

    /// 上面那几笔里**最靠后**那一笔的实例显示名（底栏第二行写它）。没有 pending 的回空串。
    ///
    /// 用户 定的是「显示最后启动的那个实例的状态」：几件事同时摆着的时候，
    /// 说话的是**最近那一个**。号是单调递增的（见 `Tasks::TaskId` 的文件头），所以"最靠后"
    /// 就是号最大的那一个，不用另存时间戳。
    QString latestPendingInstanceName() const;

    int sessionIdForTask(Tasks::TaskId id) const;

    /// 交给智能体的那一份（实例 id + 摘要）。任务中心那一颗「询问智能体」和崩溃卡片
    /// 用的是同一份 —— 两个入口进去看到的东西必须一样。
    ///
    /// 重启后的摘要取自任务历史。没有实例标识或无法核实游戏目录时禁止交接。
    struct AgentHandoff {
        bool available = false;
        QString instanceId;
        QString context;
        QString crashKey;
    };
    AgentHandoff agentHandoff(const QString &key) const;

    /// 用户确定对话后才让出覆盖层。返回 true 表示已安排交接，实际接收成功后才移除卡片。
    bool requestAgentHandoff(const QString &key, const std::function<void()> &closeDetails = {});

    /// 排着队、还没摆出来的那几张崩溃卡片（界面看不见或覆盖层被占着时先记着）。
    QList<Tasks::TaskId> pendingDialogIds() const { return m_pendingDialogs; }
    /// 现在能不能摆一张卡片：启动器有看得见的界面，且覆盖层空着。
    bool canShowCrashDialog() const;
    /// 把排着的那几张里现在能摆的摆出来；摆不了的继续排着（`schedulePendingRetry()`）。
    void flushPendingDialogs();
    void exportReport(const QString &key);
    void exportFullLog(const QString &key);
    void openReportsDirectory();

private:
    struct Record {
        GameExitDiagnosis::Facts facts;
        int sessionId = 0;
        bool adopted = false;
        QString reportName;
        qint64 logBytes = 0;
        QString accountName;
        qint64 processId = 0;
        QDateTime startedAt;
        QDateTime exitedAt;
        QString errorExcerpt;
        QString logTail;
        QString fullLog;
        int errorLines = 0;
        int totalLines = 0;
    };

    Record buildRecord(int sessionId, int exitCode, bool crashed,
                       const LaunchFacts &launch, const QString &errorLog,
                       const QString &fullLog) const;
    static int lineCount(const QString &text);
    static QString lastLines(const QString &text, int maxLines);
    static QString exportDirectory();
    static QString writeExportFile(const QString &path, const QString &text);
    void log(const QString &message) const;
    /// 把这一笔排进「等着摆卡片」的队尾（已经在队里就不重复排），然后试着摆。
    void showCrashDialog(Tasks::TaskId id);
    /// 真的把这一张卡片摆出来（`execPrompt()` 是一层嵌套事件循环）。
    void presentCrashDialog(Tasks::TaskId id);
    void schedulePendingRetry();

    ActivityCenterController *m_activity = nullptr;
    OverlayHost *m_overlay = nullptr;
    QWidget *m_dialogParent = nullptr;
    Host m_host;
    QHash<Tasks::TaskId, Record> m_records;
    /// 还没摆出来的卡片（按报出来的先后）。记录被清掉 / 用户已经把它交给智能体就出队。
    QList<Tasks::TaskId> m_pendingDialogs;
    QTimer *m_pendingTimer = nullptr;
    /// `presentCrashDialog()` 正在跑（它自己那一层事件循环里定时器照常响）。
    bool m_presenting = false;
    bool m_dispatching = false;
};
