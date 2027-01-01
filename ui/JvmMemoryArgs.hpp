/**
 * @file JvmMemoryArgs.hpp
 * @brief 设置提示和启动命令共用的 JVM 堆参数判定。只读参数，不改写用户输入。
 */
#pragma once

#include <QCoreApplication>
#include <QRegularExpression>
#include <QStringList>
#include <limits>

namespace JvmMemoryArgs {

inline QString conflictReason(int initialMb, int maximumMb) {
    if (maximumMb <= 0 || initialMb <= maximumMb) return {};
    return QCoreApplication::translate("LaunchController",
        "JVM 参数指定的初始内存 %1 MB 大于最大内存 %2 MB，请调整 -Xms 或最大内存。")
        .arg(initialMb).arg(maximumMb);
}

struct Flags {
    bool hasXmx = false;
    bool hasXms = false;
    int xmxMb = 0;
    int xmsMb = 0;
};

/// 客户端额外参数按任意空白分隔。实例追加参数和服务端脚本由调用方按原格式拆词。
inline QStringList split(const QString &text) {
    static const QRegularExpression space(QStringLiteral("\\s+"));
    return text.split(space, Qt::SkipEmptyParts);
}

/// 裸数字为字节。无法估算时仍保留玩家的参数，避免再生成一个同名选项。
inline int sizeMb(QStringView value) {
    if (value.isEmpty()) return 0;
    int shift = 0;
    switch (value.back().toLower().unicode()) {
    case 'k': shift = 10; break;
    case 'm': shift = 20; break;
    case 'g': shift = 30; break;
    case 't': shift = 40; break;
    default: break;
    }
    if (shift) value.chop(1);
    bool ok = false;
    const quint64 number = value.toULongLong(&ok);
    constexpr quint64 limit = quint64(std::numeric_limits<int>::max()) << 20;
    if (!ok || number > (limit >> shift)) return 0;
    return int((number << shift) >> 20);
}

inline bool isMaximum(QStringView arg) {
    return (arg.startsWith(u"-Xmx") && arg.size() > 4) || arg.startsWith(u"-XX:MaxHeapSize=");
}

inline bool isInitial(QStringView arg) {
    return (arg.startsWith(u"-Xms") && arg.size() > 4) || arg.startsWith(u"-XX:InitialHeapSize=");
}

inline Flags parse(const QStringList &args) {
    Flags result;
    for (const QString &arg : args) {
        const QStringView token(arg);
        if (isMaximum(token)) {
            result.hasXmx = true;
            result.xmxMb = sizeMb(token.sliced(token.startsWith(u"-Xmx") ? 4 : token.indexOf(u'=') + 1));
        } else if (isInitial(token)) {
            result.hasXms = true;
            result.xmsMb = sizeMb(token.sliced(token.startsWith(u"-Xms") ? 4 : token.indexOf(u'=') + 1));
        }
    }
    return result;
}

} // namespace JvmMemoryArgs
