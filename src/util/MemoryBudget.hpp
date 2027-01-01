/**
 * @file MemoryBudget.hpp
 * @brief 启动前的物理内存预算和整合包内存声明。
 *
 * 为什么放在这里而不是 LaunchController 里：这条判断是纯算术，验证工程要在
 * 不启动进程、不问系统的情况下把边界钉住。取物理内存那一半有平台分支，失败返回 -1
 * （"问不到"→ 不提醒，绝不拿猜出来的数去拦用户）。
 */
#pragma once

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QtGlobal>

#include <iterator>
#include <limits>

#include "SystemMemory.hpp"

namespace MemoryBudget {

inline constexpr int minimumPackLaunchMb = 2048;
inline constexpr int maximumDeclaredPackHeapMb = 65536;

/// 保留当前可用物理内存的 20% 给堆外内存和系统。
inline qint64 heapLimitMb(qint64 availableMb) {
    return availableMb - availableMb / 5 - (availableMb % 5 != 0);
}

/// 大包为系统和堆外内存保留至少 20%，余量允许时也留出 2 GiB。
inline qint64 packHeapLimitMb(qint64 availableMb, qint64 remainingGameHeapMb = 0) {
    const qint64 available = qMax<qint64>(0, availableMb);
    const qint64 systemBudget = qMin(heapLimitMb(available), qMax(available / 2, available - 2048));
    return qMax<qint64>(0, systemBudget - qMax<qint64>(0, remainingGameHeapMb));
}

/// 系统可用量已经扣除了进程的当前驻留量，只再为堆可能增长的部分预留空间。
inline int remainingHeapMb(int xmxMb, qint64 residentMb) {
    return static_cast<int>(qMax<qint64>(0, qint64(xmxMb) - qMax<qint64>(0, residentMb)));
}

/// 当前可用物理内存（MB）；问不到返回 -1。
inline qint64 availablePhysicalMb(const SystemMemory::Usage &usage = SystemMemory::read()) {
    // 测试缝：验证工程要在"这台机器刚好内存紧张"时也能稳定跑，不能因为宿主机负载
    // 突然多弹一个确认框就红。产品运行时不设这个变量。
    const int overridden = qEnvironmentVariableIntValue("WTFML_AVAILABLE_MB");
    if (overridden > 0) {
        return overridden;
    }
    return usage.totalMb > 0 ? usage.availableMb : -1;
}

/// 这次要的堆内存是否已经超过"当前可用物理内存"的 80%。
///
/// 留 20% 是给 JVM 元空间、显存映射、系统缓存和启动器自己的：Xmx 只是 Java 堆，
/// 进程实际占用会更大，把 100% 都算给堆一定会先卡死系统再失败。
inline bool lowMemory(qint64 xmxMb, qint64 availableMb) {
    return xmxMb > 0 && availableMb >= 0 && xmxMb > heapLimitMb(availableMb);
}

/// 同时预留已运行实例还可能增长的堆内存。
inline bool lowMemoryFor(int currentXmxMb, qint64 remainingGameHeapMb, qint64 availableMb) {
    return lowMemory(qint64(currentXmxMb) + qMax<qint64>(0, remainingGameHeapMb), availableMb);
}

/// 低内存选项按 256 MiB 刻度向下取整，最低为 2 GiB。
inline int lowPackLaunchMb(int balancedMb, qint64 remainingGameHeapMb, qint64 availableMb) {
    constexpr int stepMb = 256;
    const qint64 freeHeapMb = packHeapLimitMb(availableMb, remainingGameHeapMb);
    return static_cast<int>(qMax(qint64(minimumPackLaunchMb),
                                qMin(qint64(balancedMb), freeHeapMb) / stepMb * stepMb));
}

struct ModpackHints {
    int minimumMb = 0;
    int recommendedMb = 0;
};

/// Memory Settings 的客户端阈值与建议。禁用模组、关闭警告或缺配置时返回空值。
inline ModpackHints modpackHints(const QString &gameDir, qint64 totalMb = 0) {
    const QDir game(gameDir);
    QFile config(game.filePath(QStringLiteral("config/memorysettings.json")));
    constexpr qint64 maxConfigBytes = 64 * 1024;
    if (!config.open(QIODevice::ReadOnly) || config.size() > maxConfigBytes ||
        QDir(game.filePath(QStringLiteral("mods")))
            .entryList({QStringLiteral("memorysettings*.jar")}, QDir::Files).isEmpty()) {
        return {};
    }
    const QByteArray bytes = config.read(maxConfigBytes + 1);
    if (bytes.size() > maxConfigBytes || config.error() != QFileDevice::NoError) return {};

    // Cupboard 会在 JSON 中写入注释。保留字符串里的斜杠、引号和 URL。
    static const QRegularExpression comments(
        QStringLiteral(R"rx(("(?:[^"\\]|\\.)*")|//[^\r\n]*|/\*[\s\S]*?\*/)rx"));
    const QString json = QString::fromUtf8(bytes).replace(comments, QStringLiteral("\\1"));
    const QJsonObject settings = QJsonDocument::fromJson(json.toUtf8()).object();
    const QLatin1String warnings("disableWarnings");
    const QLatin1String minimum("minimumClient");
    if (settings.value(warnings).toObject().value(warnings).toBool()) return {};
    const int minimumMb = settings.value(minimum).toObject().value(minimum).toInt();
    ModpackHints hints;
    if (minimumMb >= 2500 && minimumMb <= 25000) hints.minimumMb = minimumMb;
    if (totalMb <= 0) return hints;

    QMap<int, int> recommendations;
    const auto values = settings.value(QStringLiteral("recommendedMemory")).toObject()
                            .value(QStringLiteral("memory values")).toArray();
    for (const QJsonValue &value : values) {
        const QString entry = value.toString();
        const qsizetype separator = entry.indexOf(QLatin1Char(':'));
        if (separator < 0) continue;
        const int systemMb = entry.left(separator).toInt();
        const int heapMb = entry.mid(separator + 1).toInt();
        if (systemMb > 0 && heapMb >= minimumPackLaunchMb && heapMb <= maximumDeclaredPackHeapMb) {
            recommendations.insert(systemMb, heapMb);
        }
    }
    if (recommendations.isEmpty()) return hints;

    // 与 Memory Settings 一致，在相邻物理内存档之间做线性插值。
    const int systemMb = static_cast<int>(qMin(totalMb, qint64(std::numeric_limits<int>::max())));
    const auto &ordered = recommendations;
    const auto upper = ordered.lowerBound(systemMb);
    if (upper == recommendations.cend()) {
        hints.recommendedMb = recommendations.last();
    } else if (upper == recommendations.cbegin()) {
        hints.recommendedMb = upper.value();
    } else {
        const auto lower = std::prev(upper);
        hints.recommendedMb = static_cast<int>(lower.value() +
            qint64(systemMb - lower.key()) * (upper.value() - lower.value()) /
                (upper.key() - lower.key()));
    }
    const QLatin1String maximum("maximumClient");
    const int maximumMb = settings.value(maximum).toObject().value(maximum).toInt();
    if (maximumMb >= qMax(hints.minimumMb, minimumPackLaunchMb)) {
        hints.recommendedMb = qMin(hints.recommendedMb, maximumMb);
    }
    return hints;
}

inline int modpackMinimumMb(const QString &gameDir) {
    return modpackHints(gameDir).minimumMb;
}

}  // namespace MemoryBudget


