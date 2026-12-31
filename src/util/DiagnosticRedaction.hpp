/**
 * @file DiagnosticRedaction.hpp
 * @brief 供导出文件和复制诊断使用的隐私过滤，不改动原始记录。
 */
#pragma once
#include <QStringList>

class QIODevice;

namespace DiagnosticRedaction {
/// names 是本次会话已知的账号名、实例名或其他私有标识。
QString text(const QString &input, const QStringList &names = {});
/// 从当前位置读取指定字节。读取或写入不完整时，调用方应放弃提交目标文件。
bool copyLog(QIODevice &source, QIODevice &target, qint64 remaining, const QStringList &names = {});
} // namespace DiagnosticRedaction
