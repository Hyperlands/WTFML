/**
 * @file UpgradePageState.cpp
 * @brief 见头文件：升级页的状态判断（纯逻辑）。
 */
#include "UpgradePageState.hpp"
#include <QCoreApplication>

#include <QVersionNumber>

namespace UpgradePageState {

bool setTargetVersion(State &state, const QString &gameVersion) {
    if (state.target.gameVersion == gameVersion) {
        return false;
    }
    state.target.gameVersion = gameVersion;
    return true;
}

bool setTargetLoader(State &state, const QString &loaderKey, const QString &loaderVersion) {
    if (state.target.loaderKey == loaderKey && state.target.loaderVersion == loaderVersion) {
        return false;
    }
    state.target.loaderKey = loaderKey;
    state.target.loaderVersion = loaderVersion;
    return true;
}

bool isOlderVersion(const QString &sourceVersion, const QString &targetVersion,
                    const QStringList &newestFirst) {
    if (sourceVersion.isEmpty() || targetVersion.isEmpty() || sourceVersion == targetVersion) return false;
    qsizetype sourceEnd = 0;
    qsizetype targetEnd = 0;
    const auto source = QVersionNumber::fromString(sourceVersion, &sourceEnd);
    const auto target = QVersionNumber::fromString(targetVersion, &targetEnd);
    if (sourceEnd == sourceVersion.size() && targetEnd == targetVersion.size()) {
        return target.normalized() < source.normalized();
    }
    const qsizetype sourceIndex = newestFirst.indexOf(sourceVersion);
    const qsizetype targetIndex = newestFirst.indexOf(targetVersion);
    return sourceIndex >= 0 && targetIndex > sourceIndex;
}

bool setInstanceName(State &state, const QString &name, const QString &sourceId,
                     const QStringList &existingNames) {
    state.target.instanceName = name;
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    if (trimmed.compare(sourceId, Qt::CaseInsensitive) == 0) {
        return false;
    }
    for (const QString &existing : existingNames) {
        if (trimmed.compare(existing, Qt::CaseInsensitive) == 0) {
            return false;
        }
    }
    return true;
}

Blocker firstBlocker(const State &state) {
    if (state.targetOlder) return Blocker::TargetOlder;
    const bool versionMissing = state.target.gameVersion.trimmed().isEmpty();
    const bool loaderVersionMissing = !state.target.loaderKey.isEmpty()
                                      && state.target.loaderVersion.trimmed().isEmpty();
    if (versionMissing || loaderVersionMissing) {
        return Blocker::TargetIncomplete;
    }
    if (state.instanceBusy) {
        return Blocker::InstanceBusy;
    }
    const QString name = state.target.instanceName.trimmed();
    if (name.isEmpty()) {
        return Blocker::NameEmpty;
    }
    if (state.selection.state.ordered().isEmpty()) {
        return Blocker::NoSelection;
    }
    // 配置的归属不能按文件名猜：没搬模组就别单独搬配置，让用户在页面上二选一。
    if (state.selection.state.contains(QStringLiteral("config"))
        && !state.selection.state.contains(QStringLiteral("mods"))) {
        return Blocker::ConfigWithoutMods;
    }
    return Blocker::None;
}

QString blockerText(Blocker blocker) {
    switch (blocker) {
    case Blocker::TargetIncomplete:
        return QCoreApplication::translate("UpgradePageState", "请选择目标游戏版本和加载器。");
    case Blocker::TargetOlder:
        return QCoreApplication::translate("UpgradePageState", "目标游戏版本低于当前版本，请选择相同或更新的版本。");
    case Blocker::InstanceBusy:
        return QCoreApplication::translate("UpgradePageState", "此实例正在运行或被其他操作占用，请等待其结束后再升级。");
    case Blocker::NameEmpty:
        return QCoreApplication::translate("UpgradePageState", "新实例名称不能为空。");
    case Blocker::NameTaken:
        return QCoreApplication::translate("UpgradePageState", "此名称已被其他实例使用，请更换。");
    case Blocker::NoSelection:
        return QCoreApplication::translate("UpgradePageState", "至少选择一类要迁移的内容。");
    case Blocker::ConfigWithoutMods:
        return QCoreApplication::translate("UpgradePageState", "已选中模组配置，未选中模组文件。请同时迁移模组，或取消迁移相关配置。");
    case Blocker::None:
        break;
    }
    return QString();
}

}  // namespace UpgradePageState




