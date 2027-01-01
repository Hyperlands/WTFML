#pragma once

#include "tasks/TaskManager.hpp"
#include "TaskCenterPanel.hpp"

#include <QObject>
#include <QSet>
#include <QPointer>
#include <QHash>

#include <functional>

/**
 * Owns the activity ledger and the cross-task decisions used by the activity
 * centre. Executors still live in their own domains; during the incremental
 * migration they may update the ledger through tasks().
 */
class ActivityCenterController final : public QObject {
    Q_OBJECT

public:
    explicit ActivityCenterController(QObject *parent = nullptr);

    Tasks::TaskManager *tasks() { return &m_tasks; }
    const Tasks::TaskManager *tasks() const { return &m_tasks; }

    void loadHistory();
    void clearFinished();
    /// @p ready 为空 = 随时可开始；返回 false 时这一项留在队里，后面 ready 的先跑（每秒复查）。
    Tasks::TaskId enqueue(Tasks::TaskKind kind, const QString &title, const QString &target,
        const QList<Tasks::TaskStep> &steps, const QString &lane, QObject *owner,
        std::function<void(Tasks::TaskId)> start, std::function<bool()> ready = {});
    bool moveQueued(Tasks::TaskId id, int delta);
    bool isQueued(Tasks::TaskId id) const;
    void releaseLane(Tasks::TaskId id);
    /// @p front：用户点了「继续」的那一项插到同一条 lane 等待队列的最前，不打断正在跑的。
    bool queueRecovery(Tasks::TaskId id, QObject *owner, std::function<void(Tasks::TaskId)> start,
        const QString &lane = QStringLiteral("direct-download"), bool front = false,
        std::function<bool()> ready = {});
    /// lane 的占用者暂停、且同一条 lane 有人在等时调用 @p yield；返回 true 即放出 lane。
    void setYield(Tasks::TaskId id, std::function<bool()> yield);
    Tasks::TaskId laneHolder(const QString &lane) const { return m_runningLanes.value(lane, Tasks::invalidTaskId()); }
    int queuedCount(const QString &lane) const;
    void startReady() { dispatch(); }

    Tasks::TaskId begin(Tasks::TaskKind kind, const QString &title,
                        const QString &targetId = QString(),
                        const QList<Tasks::TaskStep> &steps = {}, const QString &gameScope = {});
    static bool canAskAboutCrash(const Tasks::TaskSnapshot &task);
    void finish(Tasks::TaskId id, bool success, const QString &errorSummary,
                bool retryPayloadAvailable);
    bool bindSession(Tasks::TaskId id, int sessionId);

    Tasks::TaskSummary collapsedSummary(const QDateTime &now, qint64 recentWindowMs) const;
    bool isUnreadFailure(Tasks::TaskId id) const;
    bool markAllViewed();
    bool markViewed(const QString &key);
    bool markSeen(const QString &key);
    void setTransferSpeed(Tasks::TaskId id, qint64 bytesPerSecond);
    qint64 transferSpeed(Tasks::TaskId id) const { return m_transferSpeeds.value(id, -1); }
    bool retryWouldWork(const Tasks::TaskSnapshot &task, bool retryPayloadAvailable) const;
    void markRetryConsumed(Tasks::TaskId id);

    TaskCenter::Item item(const Tasks::TaskSnapshot &task, bool cancelAvailable,
                          bool retryPayloadAvailable, bool crashRecordAvailable) const;
    QList<TaskCenter::Item> items(
        const std::function<bool(const Tasks::TaskSnapshot &)> &cancelAvailable,
        bool retryPayloadAvailable, const QSet<Tasks::TaskId> &crashRecordIds,
        bool *viewStateChanged = nullptr);
    bool itemForKey(const QString &key, TaskCenter::Item *out,
                    const std::function<bool(const Tasks::TaskSnapshot &)> &cancelAvailable,
                    bool retryPayloadAvailable,
                    const QSet<Tasks::TaskId> &crashRecordIds) const;

    static TaskCenter::State presentationState(Tasks::TaskState state);

    static Tasks::TaskCapabilities defaultCapabilities(Tasks::TaskKind kind);

signals:
    void activityChanged();
    void historyChanged();

private:
    struct QueuedJob { Tasks::TaskId id; QString lane; QPointer<QObject> owner; std::function<void(Tasks::TaskId)> start; std::function<bool()> ready; };
    QList<QueuedJob> m_queue;
    QHash<QString, Tasks::TaskId> m_runningLanes;
    QHash<Tasks::TaskId, std::function<bool()>> m_yields;
    bool m_dispatchPending = false, m_retryPending = false;
    void scheduleDispatch();
    void scheduleRetry();
    bool laneWaiting(const QString &lane) const;
    void dispatch();
    Tasks::TaskManager m_tasks;
    Tasks::TaskId m_retryableTaskId = Tasks::invalidTaskId();
    QSet<Tasks::TaskId> m_unreadFailures;
    QHash<Tasks::TaskId, qint64> m_transferSpeeds; // Live only; never persisted with history.
};
