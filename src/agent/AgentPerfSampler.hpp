/**
 * @file AgentPerfSampler.hpp
 * @brief 对一个正在跑的进程取样：处理器占用、显卡利用率与内存（`perf.sample` 用）。
 *
 * 只读：不改进程、不注入、不暂停它。Windows 上处理器与内存走进程句柄；显卡利用率走 PDH 的
 * `\GPU Engine(*)\Utilization Percentage`（与任务管理器同一来源），按进程号筛出这个进程自己的
 * 那几条，取各引擎利用率的最大值（各引擎相加会超过 100%，不能当"显卡占用"读）。读不到显卡
 * 计数时照旧给处理器与内存，`gpuSupported()` 为假。
 *
 * 采样会话（`AgentPerfProbe`）打开一次、反复取样、关掉；把一串采样点压成给模型的那份摘要是
 * 纯函数（`summarizeAgentPerfPoints`），测试直接喂点验它，不碰真进程。
 */

#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <memory>

/// 一拍取样。
struct AgentPerfPoint {
    /// 这一拍相对采样开始的毫秒数（由调用方填）。
    int elapsedMs = 0;
    /// 进程占用的处理器时间占**全部逻辑核**的百分比（0–100）；这一拍没读到 = -1。
    double cpuPercent = -1.0;
    /// 该进程各显卡引擎利用率的最大值（0–100）；没读到或不支持 = -1。
    double gpuPercent = -1.0;
    qint64 workingSetBytes = 0;
    qint64 privateBytes = 0;
    /// 这一拍见到的显卡引擎类型（`3D` / `Copy` / `VideoDecode` …），去重后按名字排序。
    QStringList gpuEngines;
};

/// 一次采样会话。
class AgentPerfProbe {
public:
    virtual ~AgentPerfProbe() = default;

    /// 取一拍。进程没了之类回 false 并写 `problem`（给模型看的一句话）。
    virtual bool sample(AgentPerfPoint *point, QString *problem) = 0;
    /// 这一台机器读不读得到显卡利用率（读不到时每一拍的 `gpuPercent` 都是 -1）。
    virtual bool gpuSupported() const = 0;
    /// 逻辑核数（处理器百分比按它归一）。
    virtual int logicalCores() const = 0;
};

/// 打开一次采样会话。失败回空指针：`problem` 是给模型看的原因，`errorCode` 是
/// `not_found` / `permission_denied` / `unsupported_operation` 之一。
std::unique_ptr<AgentPerfProbe> openAgentPerfProbe(qint64 processId, QString *problem,
                                                   QString *errorCode);

/// 纯函数：把一串采样点压成给模型的那份摘要。
///
/// - `cpu` / `gpu`：读到的那几拍的平均、峰值与最低值；`samples` 是读到的那几拍数。
/// - `gpu.supported`：这台机器读不读得到显卡计数；读不到时只有 `supported` 与 `samples`。
/// - `memory`：工作集的平均与峰值、私有内存的峰值（字节）。
/// - `series`：按秒取平均的序列（`second` 从 0 起），最多 60 格。
QJsonObject summarizeAgentPerfPoints(const QList<AgentPerfPoint> &points, bool gpuSupported,
                                     int logicalCores);
