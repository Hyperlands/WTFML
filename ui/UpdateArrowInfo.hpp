/**
 * @file UpdateArrowInfo.hpp
 * @brief 文件页上「可更新」那颗箭头（名字后面的 ↑）要的数据：悬停提示的版本信息和右键更新日志的链接。
 *
 * 单独一个头文件，是因为实例设置对话框只前置声明 `InstanceFilesPage`，却要把这份数据转给它。
 */
#pragma once

#include <QString>

/// 字段为空 = 拿不到：版本号空就不写那一行，时间空就不写括号那一段，链接空 = 这一边没有来源。
struct UpdateArrowInfo {
    QString currentVersion;  ///< 盘上这一版的版本号
    QString currentAge;      ///< 它发布的相对时间（「14 天前」）
    QString latestVersion;   ///< 最新版的版本号
    QString latestAge;       ///< 最新版发布的相对时间
    QString modrinthChangelogUrl;    ///< Modrinth 上这个模组的更新日志页
    QString curseforgeChangelogUrl;  ///< CurseForge 上这个模组的文件页
    bool canIgnore = false;
    bool canPin = false;
    bool ignored = false;
    bool pinned = false;
};
