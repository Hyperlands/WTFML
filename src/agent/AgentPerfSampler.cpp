/**
 * @file AgentPerfSampler.cpp
 * @brief `AgentPerfSampler` 的实现（见 .hpp）：Windows 走进程句柄 + PDH，其它平台不支持。
 *
 * 显卡利用率取「这个进程自己的那些引擎里最大的那个」：任务管理器也是按引擎分行的，
 * 各引擎相加会超过 100%，不能当"显卡占用"读。计数路径写死英文名（`PdhAddEnglishCounterW`），
 * 免得跟着系统语言变。
 */

#include "AgentPerfSampler.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>

#include <algorithm>
#include <cmath>
#include <memory>

#if defined(Q_OS_WIN)
// MinGW 默认的 `_WIN32_WINNT` 停在 Windows Server 2003，`GetActiveProcessorCount` 与 PDH 的
// 那几个声明都要更新的值才肯露头。这一份 .cpp 只包含 QtCore 头（都不引 windows.h），
// 所以在这里抬版本号是安全的；`WIN32_LEAN_AND_MEAN` 与 `NOMINMAX` 照仓库里其它文件的写法。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#endif

namespace {

/// 百分比保留一位小数：给模型看的数字不需要更多位。
double roundPercent(double value) { return std::round(value * 10.0) / 10.0; }

/// 一组读到的百分比：几拍、平均、峰值、最低。
struct PercentStat {
    int samples = 0;
    double sum = 0.0;
    double max = 0.0;
    double min = 0.0;

    void add(double value) {
        if (samples == 0) {
            max = value;
            min = value;
        } else {
            max = std::max(max, value);
            min = std::min(min, value);
        }
        sum += value;
        ++samples;
    }

    QJsonObject toJson() const {
        QJsonObject out{{QStringLiteral("samples"), samples}};
        if (samples > 0) {
            out.insert(QStringLiteral("avgPercent"), roundPercent(sum / samples));
            out.insert(QStringLiteral("maxPercent"), roundPercent(max));
            out.insert(QStringLiteral("minPercent"), roundPercent(min));
        }
        return out;
    }
};

}  // namespace

QJsonObject summarizeAgentPerfPoints(const QList<AgentPerfPoint> &points, bool gpuSupported,
                                     int logicalCores) {
    PercentStat cpu;
    PercentStat gpu;
    qint64 workingSetSum = 0;
    int workingSetSamples = 0;
    qint64 workingSetMax = 0;
    qint64 privateMax = 0;
    QStringList engines;
    QJsonArray series;

    int bucket = -1;
    double bucketCpuSum = 0.0;
    double bucketGpuSum = 0.0;
    int bucketCpuSamples = 0;
    int bucketGpuSamples = 0;
    const auto flushBucket = [&] {
        if (bucket < 0 || series.size() >= 60) return;
        QJsonObject entry{{QStringLiteral("second"), bucket}};
        if (bucketCpuSamples > 0) {
            entry.insert(QStringLiteral("cpuPercent"),
                         roundPercent(bucketCpuSum / bucketCpuSamples));
        }
        if (bucketGpuSamples > 0) {
            entry.insert(QStringLiteral("gpuPercent"),
                         roundPercent(bucketGpuSum / bucketGpuSamples));
        }
        series.append(entry);
    };

    for (const AgentPerfPoint &point : points) {
        const bool hasCpu = point.cpuPercent >= 0.0;
        const bool hasGpu = point.gpuPercent >= 0.0;
        if (hasCpu) cpu.add(point.cpuPercent);
        if (hasGpu) gpu.add(point.gpuPercent);
        if (point.workingSetBytes > 0) {
            workingSetSum += point.workingSetBytes;
            workingSetMax = std::max(workingSetMax, point.workingSetBytes);
            ++workingSetSamples;
        }
        privateMax = std::max(privateMax, point.privateBytes);
        for (const QString &engine : point.gpuEngines) {
            if (!engines.contains(engine)) engines.append(engine);
        }

        const int second = point.elapsedMs / 1000;
        if (second != bucket) {
            flushBucket();
            bucket = second;
            bucketCpuSum = 0.0;
            bucketGpuSum = 0.0;
            bucketCpuSamples = 0;
            bucketGpuSamples = 0;
        }
        if (hasCpu) {
            bucketCpuSum += point.cpuPercent;
            ++bucketCpuSamples;
        }
        if (hasGpu) {
            bucketGpuSum += point.gpuPercent;
            ++bucketGpuSamples;
        }
    }
    flushBucket();

    engines.sort();
    QJsonObject gpuJson = gpu.toJson();
    gpuJson.insert(QStringLiteral("supported"), gpuSupported);
    if (gpuSupported && gpu.samples > 0) {
        gpuJson.insert(QStringLiteral("engines"), QJsonArray::fromStringList(engines));
    }

    QJsonObject memory{{QStringLiteral("workingSetMaxBytes"), workingSetMax},
                       {QStringLiteral("privateMaxBytes"), privateMax}};
    if (workingSetSamples > 0) {
        memory.insert(QStringLiteral("workingSetAvgBytes"),
                      qint64(workingSetSum / workingSetSamples));
    }

    QJsonObject out{{QStringLiteral("samples"), int(points.size())},
                    {QStringLiteral("logicalCores"), logicalCores},
                    {QStringLiteral("cpu"), cpu.toJson()},
                    {QStringLiteral("gpu"), gpuJson},
                    {QStringLiteral("memory"), memory},
                    {QStringLiteral("series"), series}};
    if (!points.isEmpty()) out.insert(QStringLiteral("elapsedMs"), points.constLast().elapsedMs);
    return out;
}

#if defined(Q_OS_WIN)

namespace {

/// 计数实例名形如 `pid_1234_luid_0x…_phys_0_eng_0_engtype_3D`；引擎类型是最后那一段。
QString engineTypeOf(const QString &instanceName) {
    const int at = instanceName.lastIndexOf(QStringLiteral("_engtype_"));
    return at < 0 ? QString() : instanceName.mid(at + 9);
}

quint64 fileTimeTo100ns(const FILETIME &time) {
    return (quint64(time.dwHighDateTime) << 32) | quint64(time.dwLowDateTime);
}

class WindowsPerfProbe final : public AgentPerfProbe {
public:
    ~WindowsPerfProbe() override {
        if (m_query != nullptr) PdhCloseQuery(m_query);
        if (m_process != nullptr) CloseHandle(m_process);
    }

    bool open(qint64 processId, QString *problem, QString *errorCode) {
        if (processId <= 0 || processId > qint64(MAXDWORD)) {
            if (errorCode != nullptr) *errorCode = QStringLiteral("not_found");
            if (problem != nullptr) {
                *problem = QCoreApplication::translate("AgentPerfSampler", "没有可采样的进程号。");
            }
            return false;
        }
        const DWORD pid = DWORD(processId);
        m_process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
        if (m_process == nullptr && GetLastError() == ERROR_ACCESS_DENIED) {
            // 有些进程不给 VM_READ：只查信息的权限也够读处理器时间与内存计数。
            m_process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        }
        if (m_process == nullptr) {
            const bool denied = GetLastError() == ERROR_ACCESS_DENIED;
            if (errorCode != nullptr) {
                *errorCode = denied ? QStringLiteral("permission_denied")
                                    : QStringLiteral("not_found");
            }
            if (problem != nullptr) {
                *problem = denied
                               ? QCoreApplication::translate(
                                     "AgentPerfSampler",
                                     "没有权限读取这个进程（它属于别的用户，或已提权）。")
                               : QCoreApplication::translate("AgentPerfSampler",
                                                             "这个进程已经不在了。");
            }
            return false;
        }
        m_pidToken = QStringLiteral("pid_%1_").arg(processId);
        const DWORD cores = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        m_cores = cores > 0 ? int(cores) : 1;
        if (PdhOpenQueryW(nullptr, 0, &m_query) == ERROR_SUCCESS) {
            if (PdhAddEnglishCounterW(m_query, L"\\GPU Engine(*)\\Utilization Percentage", 0,
                                      &m_gpuCounter) != ERROR_SUCCESS) {
                m_gpuCounter = nullptr;  // 这台机器没有显卡计数：处理器与内存照旧给
            }
        } else {
            m_query = nullptr;
        }
        // 预热一次：处理器时间与显卡计数各取一遍，第一拍就有差值可算。
        FILETIME creation = {};
        FILETIME exit = {};
        FILETIME kernel = {};
        FILETIME user = {};
        if (GetProcessTimes(m_process, &creation, &exit, &kernel, &user)) {
            m_lastProcessTime = fileTimeTo100ns(kernel) + fileTimeTo100ns(user);
            m_lastWallMs = QDateTime::currentMSecsSinceEpoch();
        }
        if (m_query != nullptr) PdhCollectQueryData(m_query);
        return true;
    }

    bool sample(AgentPerfPoint *point, QString *problem) override {
        FILETIME creation = {};
        FILETIME exit = {};
        FILETIME kernel = {};
        FILETIME user = {};
        if (!GetProcessTimes(m_process, &creation, &exit, &kernel, &user)) {
            if (problem != nullptr) {
                *problem = QCoreApplication::translate(
                    "AgentPerfSampler", "采样中断：读不到这个进程（它可能已经退出）。");
            }
            return false;
        }
        const quint64 processTime = fileTimeTo100ns(kernel) + fileTimeTo100ns(user);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (m_lastWallMs > 0 && nowMs > m_lastWallMs && processTime >= m_lastProcessTime) {
            const double processMs = double(processTime - m_lastProcessTime) / 10000.0;
            const double wallMs = double(nowMs - m_lastWallMs);
            point->cpuPercent =
                std::clamp(100.0 * processMs / (wallMs * double(m_cores)), 0.0, 100.0);
        }
        m_lastProcessTime = processTime;
        m_lastWallMs = nowMs;

        // `_EX` 那一份才带 `PrivateUsage`（任务管理器里的「提交大小」那一栏）。
        PROCESS_MEMORY_COUNTERS_EX counters = {};
        counters.cb = sizeof(counters);
        if (GetProcessMemoryInfo(m_process, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                                sizeof(counters))) {
            point->workingSetBytes = qint64(counters.WorkingSetSize);
            point->privateBytes = qint64(counters.PrivateUsage);
        }
        collectGpu(point);
        return true;
    }

    bool gpuSupported() const override { return m_gpuCounter != nullptr; }
    int logicalCores() const override { return m_cores; }

private:
    void collectGpu(AgentPerfPoint *point) {
        if (m_query == nullptr || m_gpuCounter == nullptr) return;
        if (PdhCollectQueryData(m_query) != ERROR_SUCCESS) return;
        DWORD bytes = 0;
        DWORD count = 0;
        PDH_STATUS status =
            PdhGetFormattedCounterArrayW(m_gpuCounter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
        // PDH_MORE_DATA 是 DWORD，PDH_STATUS 是 long：直接比会撞 -Wsign-compare。
        if (status != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bytes == 0) return;
        // `operator new[]` 给的内存按最大基本对齐，够放这个结构体数组。
        const std::unique_ptr<char[]> buffer(new char[bytes]);
        auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.get());
        status = PdhGetFormattedCounterArrayW(m_gpuCounter, PDH_FMT_DOUBLE, &bytes, &count, items);
        if (status != ERROR_SUCCESS) return;
        double best = -1.0;
        QStringList engines;
        for (DWORD index = 0; index < count; ++index) {
            if (items[index].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
            const QString name = QString::fromWCharArray(items[index].szName);
            // 带尾下划线：pid 123 的前缀不该命中 pid 1234 的那些条目。
            if (!name.startsWith(m_pidToken)) continue;
            const double value = items[index].FmtValue.doubleValue;
            if (!std::isfinite(value) || value < 0.0) continue;
            best = std::max(best, std::min(value, 100.0));
            const QString engine = engineTypeOf(name);
            if (!engine.isEmpty() && !engines.contains(engine)) engines.append(engine);
        }
        point->gpuPercent = best;
        engines.sort();
        point->gpuEngines = engines;
    }

    HANDLE m_process = nullptr;
    PDH_HQUERY m_query = nullptr;
    PDH_HCOUNTER m_gpuCounter = nullptr;
    QString m_pidToken;
    quint64 m_lastProcessTime = 0;
    qint64 m_lastWallMs = 0;
    int m_cores = 1;
};

}  // namespace

std::unique_ptr<AgentPerfProbe> openAgentPerfProbe(qint64 processId, QString *problem,
                                                   QString *errorCode) {
    auto probe = std::make_unique<WindowsPerfProbe>();
    if (!probe->open(processId, problem, errorCode)) return nullptr;
    return probe;
}

#else

std::unique_ptr<AgentPerfProbe> openAgentPerfProbe(qint64 processId, QString *problem,
                                                   QString *errorCode) {
    Q_UNUSED(processId);
    if (errorCode != nullptr) *errorCode = QStringLiteral("unsupported_operation");
    if (problem != nullptr) {
        *problem = QCoreApplication::translate("AgentPerfSampler", "当前平台不支持进程性能采样。");
    }
    return nullptr;
}

#endif
