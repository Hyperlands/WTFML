/**
 * @file PlayAfterInstall.cpp
 * @brief 装完就启动的收尾（见 .hpp）。
 */

#include "PlayAfterInstall.hpp"

#include "tasks/TaskManager.hpp"

#include "util/MemoryBudget.hpp"

#include <QCoreApplication>
#include <QTimer>

#include <utility>

namespace {

/// 建议值和生效值都是 MB，提示里那句写 GB（8196 MB 给 8，4096 给 4）。
QString gbText(int mb) {
    return QString::number((mb + 512) / 1024);  // 四舍五入到整 GB，不引浮点
}

/// HUD 那一行该写什么（R8）：当前步骤有小字就写小字，进度条留给「不确定」。
///
/// 小字是这一步的补充说明（`TaskStep::note`，任务中心一直读它），最长的一段是 Java 下载
/// —— 那一段有三分钟，写步骤名等于三分钟不更新。带小字时百分比已经在字里，`percent`
/// 交回 -1，HUD 的进度条转圈而不是再画一个数。
struct StepLine {
    QString text;
    int percent = -1;
};

StepLine stepLineOf(const Tasks::TaskSnapshot &task) {
    const Tasks::TaskStepSummary step = Tasks::currentStepOf(task);
    StepLine line{step.name, Tasks::percentOf(task)};
    if (step.index < 0 || step.index >= task.steps.size()) return line;
    const QString note = task.steps.at(step.index).note;
    if (note.isEmpty()) return line;
    line.text = note;
    line.percent = -1;
    return line;
}

/// 终态那句话给不出原因时的兜底（任务的失败原因可能被上游漏填）。
QString reasonOrFallback(const QString &reason) {
    return reason.trimmed().isEmpty()
               ? QCoreApplication::translate("PlayAfterInstall", "原因见任务中心。")
               : reason;
}

/// 装完那一刻对这个实例的内存该说什么（#2）。空串 = 什么都不说。
///
/// 判据：要求值只认一个数 —— 包里 Memory Settings 的客户端最低值，没有才用清单的建议值。
/// 自动档（值由我们现算）、没有要求值、生效值已经够了，都不说话。
///
/// 这一发启动走 `launchInstance()`：它先把实例选进主页下拉框再启动，内存跟设置页走
/// （见 `MainWindow::memoryFollowsSettings()`），写实例覆盖对这次启动不生效。所以这里
/// 只提醒，不改任何设置：要求值放得进当前可用内存（不超过它的 80%，和启动检查
/// `MemoryBudget::lowMemory()` 同一个口径）时说设置页当前分配多少，放不进时只说本机可用
/// 内存不足。
QString memoryNote(const PlayAfterInstall::MemoryFacts &facts) {
    const int requiredMb = facts.minimumMb > 0 ? facts.minimumMb : facts.recommendedMb;
    if (facts.autoMemory || requiredMb <= 0 || facts.effectiveMb <= 0) return {};
    if (facts.effectiveMb >= requiredMb) return {};
    const bool fits = facts.availableMb > 0 &&
                      qint64(requiredMb) <= MemoryBudget::heapLimitMb(facts.availableMb);
    if (!fits) {
        return QCoreApplication::translate(
                   "PlayAfterInstall",
                   "整合包需要 %1 GB 内存，本机当前可用内存不足，启动时可能卡顿。")
            .arg(gbText(requiredMb));
    }
    return QCoreApplication::translate(
               "PlayAfterInstall",
               "整合包需要 %1 GB 内存，设置页当前最多分配 %2 GB，启动时可能卡顿。")
        .arg(gbText(requiredMb))
        .arg(gbText(facts.effectiveMb));
}

}  // namespace

PlayAfterInstall::PlayAfterInstall(QObject *parent) : QObject(parent) {}

void PlayAfterInstall::setTaskManager(Tasks::TaskManager *tasks) {
    if (m_tasks == tasks) return;
    if (m_tasks != nullptr) m_tasks->disconnect(this);
    m_tasks = tasks;
    if (m_tasks != nullptr) {
        connect(m_tasks, &Tasks::TaskManager::taskFinished, this,
                &PlayAfterInstall::onTaskFinished);
        connect(m_tasks, &Tasks::TaskManager::taskChanged, this, &PlayAfterInstall::onTaskChanged);
    }
}

void PlayAfterInstall::watch(Tasks::TaskId taskId, const QString &instanceName) {
    if (taskId == Tasks::invalidTaskId() || instanceName.isEmpty()) return;
    if (m_watched.contains(taskId)) return;
    m_watched.insert(taskId, instanceName);
    m_tracked.insert(instanceName);
    // 会话只在登记时问一次：装十几分钟，中途用户可能另开了对话，结果仍要回到当时那一条。
    if (m_sessionProbe) m_sessions.insert(instanceName, m_sessionProbe());
}

bool PlayAfterInstall::watchingInstance(const QString &instanceName) const {
    if (instanceName.isEmpty()) return false;
    for (auto it = m_watched.cbegin(); it != m_watched.cend(); ++it) {
        if (it.value() == instanceName) return true;
    }
    return m_tracked.contains(instanceName) || m_launching.contains(instanceName) ||
           m_launchTasks.values().contains(instanceName);
}

void PlayAfterInstall::note(const QString &sessionId, const QString &text) {
    if (text.isEmpty()) return;
    emit conversationNote(sessionId, text);
}

void PlayAfterInstall::settle(const QString &instanceName) {
    m_tracked.remove(instanceName);
    m_launching.remove(instanceName);
    // 会话只陪这一段：装完、启动有结果之后就不该再留着，否则下一次 `play.launch` 同一个
    // 实例时 `sessionOf()` 查到的还是上一次安装登记的那条会话（#4）。
    m_sessions.remove(instanceName);
}

void PlayAfterInstall::settleSoon(const QString &instanceName) {
    // 安装失败这一格：`DownloadCompletionController` 的「导入失败」是和任务的终态在同一轮里
    // 到的（同一个 `versionDownloadFinished`），谁先谁后不定。被盯着的失败不弹那个框，判据是
    // `watchingInstance()` —— 所以名字留到本轮事件循环走完再摘，之后就不该再算了。
    m_launching.remove(instanceName);
    QTimer::singleShot(0, this, [this, instanceName] {
        m_tracked.remove(instanceName);
        m_sessions.remove(instanceName);
    });
}

void PlayAfterInstall::onTaskFinished(Tasks::TaskId id, bool success) {
    const Tasks::TaskSnapshot task = m_tasks != nullptr ? m_tasks->snapshot(id) : Tasks::TaskSnapshot{};
    if (const auto launch = m_launchTasks.constFind(id); launch != m_launchTasks.cend()) {
        // 同一个启动任务重复终态只报一次（`TaskManager` 本来只发一发，这一条是兜底）。
        if (m_reportedLaunchTasks.contains(id)) return;
        m_reportedLaunchTasks.insert(id);
        const QString instanceName = launch.value();
        const QString reason = success ? QString() : reasonOrFallback(task.errorSummary);
        emit launchResult(instanceName, success, reason);
        note(sessionOf(instanceName), success
                                          ? QCoreApplication::translate("PlayAfterInstall", "%1 已启动。")
                                                .arg(instanceName)
                                          : QCoreApplication::translate("PlayAfterInstall",
                                                                        "%1 已装好，但没有启动：%2")
                                                .arg(instanceName, reason));
        settle(instanceName);
        return;
    }
    const auto it = m_watched.find(id);
    if (it == m_watched.end()) return;
    // 先摘掉再启动：同一个任务重复终态只启动一次（`TaskManager` 本来也只发一次，这一条是兜底）。
    const QString instanceName = it.value();
    m_watched.erase(it);
    const QString sessionId = sessionOf(instanceName);
    if (!success) {
        if (task.state == Tasks::TaskState::Cancelled) {
            emit installCancelled(instanceName);
            note(sessionId, QCoreApplication::translate("PlayAfterInstall", "%1 的安装已取消。")
                                .arg(instanceName));
        } else {
            // #1：原因原样带出去（Java 自动下载失败会让整条安装带原因中止），对话里也是这一句。
            const QString reason = reasonOrFallback(task.errorSummary);
            emit installFailed(instanceName, reason);
            note(sessionId, QCoreApplication::translate("PlayAfterInstall", "%1 安装失败：%2")
                                .arg(instanceName, reason));
        }
        // 失败这一格：本轮的「导入失败」收尾也得先认得它（见 `settleSoon()`）。
        settleSoon(instanceName);
        return;
    }
    announceMemory(instanceName, sessionId);
    if (m_accountReady && !m_accountReady()) {
        // #2：没登录就不启动。只记这一个实例，登录成功（或选中离线账号）后由 `onAccountReady()` 接着走。
        m_pendingLoginName = instanceName;
        m_pendingLoginSession = sessionId;
        emit launchNeedsLogin(instanceName);
        note(sessionId, QCoreApplication::translate("PlayAfterInstall", "%1 已装好，登录后自动启动。")
                            .arg(instanceName));
        return;
    }
    if (!m_launch) return;
    expectLaunch(instanceName);
    m_launch(instanceName);
}

void PlayAfterInstall::announceMemory(const QString &instanceName, const QString &sessionId) {
    if (!m_memoryProbe) return;
    const QString text = memoryNote(m_memoryProbe(instanceName));
    if (text.isEmpty()) return;
    emit memoryNotice(instanceName, text);
    note(sessionId, text);
}

void PlayAfterInstall::onAccountReady() {
    if (m_pendingLoginName.isEmpty()) return;
    const QString instanceName = std::exchange(m_pendingLoginName, QString());
    m_pendingLoginSession.clear();
    m_tracked.remove(instanceName);
    if (!m_launch) return;
    expectLaunch(instanceName);
    m_launch(instanceName);
}

void PlayAfterInstall::expectLaunch(const QString &instanceName) {
    if (instanceName.isEmpty()) return;
    m_launching.insert(instanceName);
    emit launchProgress(instanceName, QString(), -1);
}

void PlayAfterInstall::onTaskChanged(Tasks::TaskId id) {
    if (m_tasks == nullptr) return;
    const Tasks::TaskSnapshot task = m_tasks->snapshot(id);
    if (!Tasks::isActiveState(task.state)) return;  // 终态走 onTaskFinished
    if (const auto it = m_watched.constFind(id); it != m_watched.cend()) {
        const StepLine line = stepLineOf(task);
        emit installProgress(it.value(), line.text, line.percent,
                             task.state == Tasks::TaskState::Queued);
        return;
    }
    if (task.kind != Tasks::TaskKind::Launch) return;
    QString instanceName = m_launchTasks.value(id);
    if (instanceName.isEmpty()) {
        if (!m_launching.remove(task.targetId)) return;
        instanceName = task.targetId;
        m_launchTasks.insert(id, instanceName);
    }
    emit launchProgress(instanceName, Tasks::currentStepOf(task).name, Tasks::percentOf(task));
}

void PlayAfterInstall::launchReturned(const QString &instanceName) {
    if (!m_launching.remove(instanceName)) return;
    // 早退（没选上实例、别的启动正在半路）不建任务；原因要去任务中心看，照抄宿主那一句。
    const QString reason =
        QCoreApplication::translate("AgentPlayHostImpl", "启动没有完成，原因见任务中心。");
    emit launchResult(instanceName, false, reason);
    note(sessionOf(instanceName),
         QCoreApplication::translate("PlayAfterInstall", "%1 已装好，但没有启动：%2")
             .arg(instanceName, reason));
    settle(instanceName);
}
