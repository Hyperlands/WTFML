/**
 * @file GameWindowTracker.hpp
 * @brief 盯着哪个游戏的窗口现在在前台、它的画面在屏幕的哪里（#204 小方要跟着它摆）。
 *
 * 每 100 毫秒按前台窗口的进程号认一次，不记窗口句柄：旧版本按 F11 会销毁重建窗口，全屏时直接关窗口后
 * 进程还能再活一分钟。游戏最小化、不在前台、窗口没了，都是「现在没有」。几个游戏同时开着时，
 * 前台是谁就跟谁。有启动包装器时窗口属于子进程，沿父进程链认回会话。
 *
 * 全屏的游戏自己也置顶，切回来时会盖住别的置顶窗，所以还要负责把我们的窗口重新抬上来（`keepAbove`）。
 */

#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QRect>

#include <functional>

class QTimer;
class QWidget;

class GameWindowTracker : public QObject {
    Q_OBJECT

public:
    struct Target {
        int sessionId = 0;   ///< 0 = 前台不是任何一个游戏
        quintptr window = 0;
        QRect client;        ///< 游戏画面，全局逻辑坐标
        bool operator==(const Target &) const = default;
    };
    /// 进程号 → 会话号。
    using Sessions = QHash<qint64, int>;
    using Probe = std::function<Target(const Sessions &sessions)>;

    explicit GameWindowTracker(QObject *parent = nullptr);

    /// 现在开着的游戏；空表就停下不轮询。
    void setSessions(const Sessions &sessions);
    const Target &target() const { return m_target; }
    /// 立刻看一次（定时器也走它）。
    void poll();
    /// 每次轮询时要保证在游戏上面的窗口，从下到上。
    void setKeepAbove(std::function<QList<QWidget *>()> windows) { m_windows = std::move(windows); }
    /// 屏幕上的物理像素矩形 → Qt 全局逻辑坐标（按它的中心落在哪块屏换算）。
    static QRect toLogical(const QRect &physical);

    /// 测试钩子：离屏平台上没有真窗口，换一个假的来源。
    void setProbeForTest(Probe probe) { m_probe = std::move(probe); }

signals:
    void targetChanged();

private:
    Target look();

    QTimer *m_timer = nullptr;
    Sessions m_sessions;
    QHash<qint64, int> m_known;  ///< 查过父进程链的进程号 → 会话号（0 = 不是游戏）
    Target m_target;
    Probe m_probe;
    std::function<QList<QWidget *>()> m_windows;
};
