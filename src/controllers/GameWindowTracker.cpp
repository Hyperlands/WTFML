/**
 * @file GameWindowTracker.cpp
 * @brief 前台游戏窗口的识别、坐标换算与置顶重抬（做法见头文件）。
 */

#include "controllers/GameWindowTracker.hpp"

#include <QGuiApplication>
#include <QScreen>
#include <QTimer>
#include <QWidget>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <tlhelp32.h>
#endif

namespace {

constexpr int kPollMs = 100;
constexpr int kMinWidth = 300;   // 比这小的是启动时的提示框，不是游戏画面
constexpr int kMinHeight = 200;

#ifdef Q_OS_WIN
HWND handleOf(quintptr window) { return reinterpret_cast<HWND>(window); }

/// 进程号 → 它的父进程号（全机一份快照，只在前台换成没见过的进程时拍一次）。
QHash<qint64, qint64> parents() {
    QHash<qint64, qint64> out;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        out.insert(entry.th32ProcessID, entry.th32ParentProcessID);
    }
    CloseHandle(snapshot);
    return out;
}

/// 从最上层往下数，先碰到谁谁在上面。
bool isAbove(HWND a, HWND b) {
    for (HWND h = GetTopWindow(nullptr); h != nullptr; h = GetWindow(h, GW_HWNDNEXT)) {
        if (h == a) return true;
        if (h == b) return false;
    }
    return false;
}
#endif

}  // namespace

GameWindowTracker::GameWindowTracker(QObject *parent) : QObject(parent), m_timer(new QTimer(this)) {
    m_timer->setInterval(kPollMs);
    connect(m_timer, &QTimer::timeout, this, &GameWindowTracker::poll);
}

void GameWindowTracker::setSessions(const Sessions &sessions) {
    m_sessions = sessions;
    m_known.clear();
    m_sessions.isEmpty() ? m_timer->stop() : m_timer->start();
    poll();
}

void GameWindowTracker::poll() {
    const Target now = m_sessions.isEmpty() ? Target() : m_probe ? m_probe(m_sessions) : look();
    if (now != m_target) {
        m_target = now;
        emit targetChanged();
    }
#ifdef Q_OS_WIN
    if (m_target.sessionId == 0 || m_probe || !m_windows) return;
    const QList<QWidget *> ours = m_windows();
    const HWND game = handleOf(m_target.window);
    const bool covered = std::any_of(ours.cbegin(), ours.cend(), [game](const QWidget *w) {
        return isAbove(game, handleOf(w->winId()));
    });
    if (!covered) return;
    for (const QWidget *w : ours) {
        SetWindowPos(handleOf(w->winId()), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
#endif
}

GameWindowTracker::Target GameWindowTracker::look() {
#ifdef Q_OS_WIN
    const HWND window = GetForegroundWindow();
    if (window == nullptr || !IsWindowVisible(window) || IsIconic(window)) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    auto known = m_known.constFind(pid);
    if (known == m_known.constEnd()) {
        int session = m_sessions.value(pid);
        if (session == 0 && pid != GetCurrentProcessId()) {
            const QHash<qint64, qint64> up = parents();
            qint64 at = pid;
            for (int depth = 0; session == 0 && depth < 8 && up.contains(at); ++depth) {
                at = up.value(at);
                if (at == GetCurrentProcessId()) break;  // 到启动器自己为止
                session = m_sessions.value(at);
            }
        }
        known = m_known.insert(pid, session);
    }
    if (*known == 0) return {};
    RECT client{};
    POINT corner{};
    if (!GetClientRect(window, &client) || !ClientToScreen(window, &corner)) return {};
    if (client.right < kMinWidth || client.bottom < kMinHeight || GetWindow(window, GW_OWNER) != nullptr) return {};
    return {*known, reinterpret_cast<quintptr>(window),
            toLogical(QRect(corner.x, corner.y, client.right, client.bottom))};
#else
    return {};
#endif
}

QRect GameWindowTracker::toLogical(const QRect &physical) {
    // Qt 在 Windows 上的屏幕坐标：左上角是物理值，往里才除以缩放。
    const QScreen *where = QGuiApplication::primaryScreen();
    for (const QScreen *screen : QGuiApplication::screens()) {
        const QRect g = screen->geometry();
        if (QRect(g.topLeft(), g.size() * screen->devicePixelRatio()).contains(physical.center())) where = screen;
    }
    if (where == nullptr) return physical;
    const QPointF origin = where->geometry().topLeft();
    const qreal scale = where->devicePixelRatio();
    const QPointF at = origin + (QPointF(physical.topLeft()) - origin) / scale;
    return QRectF(at, QSizeF(physical.size()) / scale).toRect();
}
