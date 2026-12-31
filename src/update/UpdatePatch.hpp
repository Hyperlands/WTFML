/**
 * @file UpdatePatch.hpp
 * @brief .wtfmpatch 的还原：LZMS 解压 + 标准 bspatch。格式见 docs/features/LAUNCHER_UPDATE.md。
 */
#pragma once

#include <QByteArray>

#include <optional>

namespace Update {

/// 解出来超过 @p maximumBytes 就拒绝。非 Windows 一律回 nullopt。
std::optional<QByteArray> decompressLzms(const QByteArray &compressed, qint64 maximumBytes);

/// @p payload 是解压后的补丁。所有长度逐项查越界；结果不是 @p newSize 字节就回 nullopt。
std::optional<QByteArray> applyPatch(const QByteArray &oldFile, const QByteArray &payload, qint64 newSize);

}  // namespace Update
