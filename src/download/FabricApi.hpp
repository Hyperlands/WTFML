/**
 * @file FabricApi.hpp
 * @brief 安装 Fabric 时一并装的那份 Fabric API（#167）：挑默认版、显示版本号、转成附带文件、
 *        查实例里是不是已经有了。
 *
 * 这一层只是几个纯函数（`installedIn()` 例外：它读盘），界面在 `InstallPageController`，
 * 下载走 `VersionManager` 命名安装的「附带文件」——数据层不认识「Fabric API」这个词。
 */

#pragma once

#include "download/ResourceCatalog.hpp"
#include "manage/VersionManager.hpp"

#include <QList>
#include <QString>

namespace FabricApi {

/// Modrinth 上 Fabric API 的项目 id（唯一出处：前置判定和安装页都读它）。
/// 写成 inline：ModDependencies 只要这一个常量，不必把本文件的 .cpp 拖进每个测试工程。
inline QString modrinthProjectId() { return QStringLiteral("P7dR8mSH"); }
/// 行名与失败文案里的名字（专有名词，不翻译）。
inline QString title() { return QStringLiteral("Fabric API"); }  // i18n-ignore

/// 安装页问版本列表那一发的钥匙（和资源页那把分开：同一把钥匙的第二发会把第一发顶掉）。
QString requestKey(const QString &gameVersion);
/// 「新建服务端」那一页问版本列表那一发的钥匙（和安装页那把分开，理由同上）。
QString serverRequestKey(const QString &gameVersion);
/// 实例升级「检查现有模组」那一行问版本列表那一发的钥匙（和上面两把互不顶掉）。
QString upgradeRequestKey(const QString &gameVersion);
/// HUD 的 `play.install` 问版本列表那一发的钥匙（和上面三把互不顶掉：同一把钥匙的第二发
/// 会把第一发的回复顶掉，见 `ResourceStore::fetchVersions()` 开头那句 `delete`）。
QString hudRequestKey(const QString &gameVersion);

/// 默认选哪一条：**最新正式版**；一条正式版都没有时取最新一条；空表回 -1。
/// @p versions 是 `ResourceCatalog::parseVersions()` 的输出（已按发布日期新的在前）。
int defaultVersionIndex(const QList<ResourceCatalog::VersionEntry> &versions);

/// 界面上写的版本号：`0.119.4+1.21.4` → `0.119.4`；没有 `+` 的原样返回。
QString displayVersion(const QString &versionNumber);

/// 选中的那一版 → 随实例下的附带文件（落到 `<versionDir>/mods/`）。
/// 没有主文件、文件名不安全、sha1 不是 40 位十六进制等一律回 false，@p problem 写原因。
bool toInstanceFile(const ResourceCatalog::VersionEntry &version, const QString &versionDir,
                    VersionManager::ResourceFile *out, QString *problem = nullptr);

/// @p modsDir 里有没有 Fabric API（`.jar` 与 `.jar.disabled` 都算）。先看文件名：有一个以
/// `fabric-api` 开头（不分大小写）就算有，不起进程；都没命中且目录里有 jar 时，才同步起一个
/// PowerShell 按 jar 内 `fabric.mod.json` 的 `id == "fabric-api"` 认（改过名的那种）。
bool installedIn(const QString &modsDir);

}  // namespace FabricApi
