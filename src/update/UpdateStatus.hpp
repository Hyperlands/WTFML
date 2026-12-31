/**
 * @file UpdateStatus.hpp
 * @brief 启动器自身更新的状态：更新核心写，「关于」页读。
 */
#pragma once

#include <QString>
#include <QtGlobal>

enum class LauncherUpdateMode { Automatic = 0, NotifyOnly = 1, Off = 2 };

enum class UpdateState { Idle, Checking, UpToDate, Newer, Available, Downloading, Ready, Failed, ManualOnly };

enum class UpdateProblem { None, Network, NotPublished, Invalid, NotWritable, DiskFull, SelfCheck };

struct UpdateStatus {
    UpdateState state = UpdateState::Idle;
    UpdateProblem problem = UpdateProblem::None;
    QString version;      ///< 新版本号，不带 v；没有就空
    QString tag;          ///< 发布页标签，如 v0.8.2；没有就空
    qint64 received = 0;  ///< Downloading 时已下字节
    qint64 total = 0;     ///< Downloading 时总字节，0 = 未知
};
