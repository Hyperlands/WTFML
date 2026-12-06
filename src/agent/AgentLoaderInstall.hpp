/**
 * @file AgentLoaderInstall.hpp
 * @brief 加载器**安装**的定向快照：装之前先把“要写什么”记成一份可校验清单。
 *
 * 【和 `AgentLoaderTransaction` 的分工】
 *
 * - `AgentLoaderTransaction` 管 `loader.attach`：只改实例那份 json 的 `inheritsFrom`，
 *   存的是那一个文件的 pre-image。
 * - 这一层管 `loader.install`：真的往 `versions/<loaderId>/` 和共享 `libraries/` 写入。
 *   装的东西不一定属于某个实例，失败之后也不该让下一次安装重新摸黑。
 *
 * 之所以要记：`VersionManager::installLoaderVersion()` 有自己的下载与校验，但失败时只回一句
 * 报错；装了一半的 `versions/<id>/` 留在盘上，下一次要么被判成“已装”（幂等那一档），
 * 要么撞到残缺目录。这里把“这次要装的是哪个 id、tarGet 是哪些文件、staging 在哪”落成记录，
 * 失败时保留 staging 与记录，供下一次定向恢复，而不是重新下一遍。
 *
 * 限制：这一层只删**自己记下来、且确实是自己造出来的**半成品版本目录（`discardHalfInstalled()`）；
 * 更宽的垃圾回收归 `loader.cleanup`（还没做），回滚归 `AgentLoaderTransaction`。
 */

#pragma once

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace AgentLoaderInstall {

/// 一次加载器安装的记录。
struct Record {
    QString id;                 ///< `install-<uuid>`
    QString instanceId;         ///< 触发它的实例（只用于追溯，不影响安装位置）
    QString loaderKind;         ///< fabric / quilt / forge / neoforge
    QString loaderVersion;
    QString minecraftVersion;
    QString targetVersionId;    ///< 预计装出来的 `versions/<id>`（算不出来时为空）
    QString stagingDir;         ///< 下载暂存目录（相对 agent 数据根或绝对路径，落盘时脱敏）
    QJsonArray files;           ///< 记下的文件清单：{path(相对), bytes, sha1}
    QString state;              ///< prepared / installing / installed / failed
    QString note;               ///< 失败原因（脱敏后）
    QDateTime createdAt;

    QJsonObject toJson() const;
    static Record fromJson(const QJsonObject &object);
};

QString installsRoot();

/// 落一份安装前记录。@return 成功即表示清单已落盘；此后才允许开始下载。
bool prepare(const QString &instanceId, const QString &loaderKind,
             const QString &loaderVersion, const QString &minecraftVersion,
             const QString &targetVersionId, const QStringList &plannedFiles, Record *recordOut,
             QString *problem);

/// 记下 staging 目录（准备开始下载）。
bool setStaging(const QString &recordId, const QString &stagingDir, QString *problem);

/// 装完核对：目录在、版本 json 可解析、`libraries/` 里该有的都在。缺什么都写进 @p problem。
/// @param flatJsonOut 可选：版本 json **没有** `inheritsFrom` 时置 true（#303：那是自带的扁平版本
///        目录，不是“装坏了”，调用方按另一条路回答）。
bool verifyInstalled(const Record &record, QString *problem, bool *flatJsonOut = nullptr);

/// 改状态。找不到记录返回 false。
bool setState(const QString &recordId, const QString &state, const QString &note,
              QString *problem);

/// 把整条记录写回（`setStaging` / `setState` 的底层）。
bool writeRecord(const Record &record, QString *problem);

Record load(const QString &recordId);
/// 这个目标版本 id 最近一条还没收尾的记录；没有就返回空记录。
Record latestForTarget(const QString &targetVersionId);
QJsonObject info(const QString &recordId);

/**
 * 装失败之后清掉这次安装建出来的半成品（#303 第 3 项）。
 *
 * 判据只有三条，少一条都不删：
 * 1. `versions/<targetVersionId>/` 存在；
 * 2. 那个目录里有版本 json，而且 json 的 `id` 就是 `targetVersionId`（不是别人的目录）；
 * 3. json **没有** `inheritsFrom` —— 有 `inheritsFrom` 说明它已经挂到父版本上了，那要么是
 *    装成了、要么是别人本来就有的东西，一律不碰。
 *
 * 只删这个目录本身，共享的 `libraries/` 与 `assets/` 一个文件都不动（别的版本可能共用）。
 * @return 删掉了就回 true，并交回删的那个目录名。
 */
bool discardHalfInstalled(const QString &targetVersionId, QString *removedOut = nullptr);

}  // namespace AgentLoaderInstall
