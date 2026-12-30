/**
 * @file SystemMemory.cpp
 * @brief 读取 Windows 或 Linux 的物理内存及可用量。
 */

#include "SystemMemory.hpp"

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#elif defined(Q_OS_LINUX)
#include <QDir>
#include <QFile>
#endif

namespace SystemMemory {

namespace {
constexpr qint64 kBytesPerMb = 1024 * 1024;

#ifdef Q_OS_LINUX
qint64 readNumber(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return -1;
    bool valid = false;
    const qint64 value = file.readLine(64).trimmed().toLongLong(&valid);
    return valid && value >= 0 ? value : -1;
}

void applyCgroupLimits(Usage &usage) {
    QFile cgroup(QStringLiteral("/proc/self/cgroup"));
    if (!cgroup.open(QIODevice::ReadOnly)) return;
    while (true) {
        const auto line = cgroup.readLine();
        if (line.isEmpty()) break;
        const auto fields = line.trimmed().split(':');
        if (fields.size() != 3) continue;
        const bool unified = fields.at(0) == "0" && fields.at(1).isEmpty();
        if (!unified && !fields.at(1).split(',').contains("memory")) continue;

        const QString root = unified ? QStringLiteral("/sys/fs/cgroup")
                                     : QStringLiteral("/sys/fs/cgroup/memory");
        const QString limitName = unified ? QStringLiteral("memory.max")
                                          : QStringLiteral("memory.limit_in_bytes");
        const QString usageName = unified ? QStringLiteral("memory.current")
                                          : QStringLiteral("memory.usage_in_bytes");
        QString group = QDir::cleanPath(root + QString::fromUtf8(fields.at(2)));
        while (group == root || group.startsWith(root + QLatin1Char('/'))) {
            const QDir directory(group);
            const qint64 limit = readNumber(directory.filePath(limitName));
            if (limit > 0) {
                usage.totalMb = qMin(usage.totalMb, limit / kBytesPerMb);
                const qint64 used = readNumber(directory.filePath(usageName));
                if (used >= 0) {
                    usage.availableMb = qMin(usage.availableMb, qMax<qint64>(0, limit - used) / kBytesPerMb);
                }
            }
            if (group == root) break;
            group = group.left(group.lastIndexOf(QLatin1Char('/')));
        }
    }
    usage.availableMb = qMin(usage.availableMb, usage.totalMb);
}
#endif
}

Usage read() {
    Usage usage;

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    // GlobalMemoryStatusEx 是唯一一个不用额外链接库、还能一次拿到"总量 + 当前可用"的调用。
    // ullAvailPhys 的语义是"现在立刻就能拿来用的物理内存"（不用先把页写回磁盘），
    // 和任务管理器里那个「可用」是同一个量级 —— 自动档要的正是这个：机器此刻还剩多少。
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == 0) {
        // 调用失败：原样返回 {0, 0}，让调用方退回内置默认值。
        // 这里刻意不打日志 —— 每次启动都会读一次，失败也只会退回一个能用的默认值。
        return usage;
    }
    usage.totalMb = static_cast<qint64>(status.ullTotalPhys) / kBytesPerMb;
    usage.availableMb = static_cast<qint64>(status.ullAvailPhys) / kBytesPerMb;
#elif defined(Q_OS_LINUX)
    QFile meminfo(QStringLiteral("/proc/meminfo"));
    if (!meminfo.open(QIODevice::ReadOnly)) return usage;
    while (true) {
        const auto line = meminfo.readLine();
        if (line.isEmpty()) break;
        const auto colon = line.indexOf(':');
        if (colon < 0) continue;
        const auto key = line.left(colon);
        if (key != "MemTotal" && key != "MemAvailable") continue;
        bool valid = false;
        const qint64 kib = line.mid(colon + 1).trimmed().split(' ').value(0).toLongLong(&valid);
        if (!valid || kib < 0) continue;
        if (key == "MemTotal") usage.totalMb = kib / 1024;
        else usage.availableMb = kib / 1024;
    }
    if (usage.totalMb > 0) applyCgroupLimits(usage);
#endif

    return usage;
}

qint64 processResidentMb(qint64 pid) {
    if (pid <= 0) return -1;
#ifdef Q_OS_WIN
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!process) return -1;
    PROCESS_MEMORY_COUNTERS counters{};
    const BOOL ok = K32GetProcessMemoryInfo(process, &counters, sizeof(counters));
    CloseHandle(process);
    return ok ? static_cast<qint64>(counters.WorkingSetSize / kBytesPerMb) : -1;
#elif defined(Q_OS_LINUX)
    QFile status(QStringLiteral("/proc/%1/status").arg(pid));
    if (!status.open(QIODevice::ReadOnly)) return -1;
    while (true) {
        const QByteArray line = status.readLine();
        if (line.isEmpty()) return -1;
        if (!line.startsWith("VmRSS:")) continue;
        bool valid = false;
        const qint64 kib = line.mid(6).simplified().split(' ').value(0).toLongLong(&valid);
        return valid && kib > 0 ? kib / 1024 : -1;
    }
#else
    return -1;
#endif
}

}  // namespace SystemMemory
