/**
 * @file UpgradePageState.hpp
 * @brief 实例升级目标、迁移内容和进入预览的判据。
 */
#pragma once

#include <QString>
#include <QStringList>

#include "UpgradeSelection.hpp"

namespace UpgradePageState {

/// 目标那一栏（新实例）。`loaderKey` 为空 = 原版。
struct Target {
    QString gameVersion;
    QString loaderKey;
    QString loaderVersion;
    QString instanceName;
};

/// 用户此刻看到的整页状态。
struct State {
    // 来源（进入页面时锁定，页面内不允许改）
    QString sourceId;
    QString sourceGameVersion;
    QString sourceLoaderKey;
    QString sourceLoaderVersion;
    /// 来源实例现有的名字集合之外的重名判断由调用方给（见 `nameTaken`）
    Target target;
    bool targetOlder = false;
    UpgradeSelection::Plan selection;
    /// 来源实例此刻是不是"正被占用"（在跑 / 有别的作业压着）。占用时不允许开始迁移。
    bool instanceBusy = false;
    QString instanceBusyReason;
};

/// 挡住"确认迁移"的第一条原因（`None` = 可以确认）。
enum class Blocker {
    None,
    TargetIncomplete,  ///< 目标版本 / 加载器组合没填全
    TargetOlder,       ///< 目标游戏版本早于来源
    InstanceBusy,      ///< 来源实例正在运行或被别的作业占用
    NameEmpty,
    NameTaken,
    NoSelection,       ///< 一类都没选
    ConfigWithoutMods, ///< 勾了 Mod 配置却没勾 Mod 文件（归属不能按文件名猜）
};

/// 改目标版本。
/// @return 是否发生了变化。
bool setTargetVersion(State &state, const QString &gameVersion);
bool setTargetLoader(State &state, const QString &loaderKey, const QString &loaderVersion);

/// 正式版按版本号比较，快照和旧版使用版本清单由新到旧的顺序。
bool isOlderVersion(const QString &sourceVersion, const QString &targetVersion,
                    const QStringList &newestFirst);

/// 改新实例名；空名照收（由 `firstBlocker()` 拦住并说明），重名交给 @p nameTaken 判。
/// @return 名字是否合法（非空且不重名）。
bool setInstanceName(State &state, const QString &name, const QString &sourceId,
                     const QStringList &existingNames);

/// 挡住打开预览的第一条原因。模组检查和逐项选择由向导校验。
Blocker firstBlocker(const State &state);

/// 给用户看的一句话（`None` 回空串）。
QString blockerText(Blocker blocker);

}  // namespace UpgradePageState


