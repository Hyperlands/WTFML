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
    QString sessionId;          ///< 归属智能体会话；删会话时一并清理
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
             QString *problem, const QString &sessionId = QString());

/// 记下 staging 目录（准备开始下载）。
bool setStaging(const QString &recordId, const QString &stagingDir, QString *problem);

/// 装完核对：目录在、版本 json 可解析、声明的库文件都在。缺什么都写进 @p problem。
///
/// 两种合法形态都算装好：`inheritsFrom` 在（继承型薄壳 json）与不在（**扁平自包含目录**：
/// 自带客户端 JAR、完整 `libraries`、`mainClass` 与 `clientVersion`，WTFML 自己的安装器装出来的
/// 就是这一种）。扁平目录额外核对客户端 JAR、加载器坐标与 Minecraft 版本。
/// @param flatJsonOut 可选：版本 json **没有** `inheritsFrom` 时置 true（只告知形态，不算失败）。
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

/// 从版本 json 的 `libraries` 里认出加载器（种类键 + 版本号）。
///
/// 判据是 maven 坐标的 artifact 段：`fabric-loader` / `quilt-loader` / `forge` / `neoforge`。
/// 扁平实例与刚装好的加载器目录都靠这一条（`wtfml.meta` 里没写那两格时也只有这一条可读）。
/// @return 认出来了返回 true；@p kindOut 给 `fabric` / `quilt` / `forge` / `neoforge`。
bool detectLoader(const QJsonObject &versionJson, QString *kindOut, QString *versionOut);

/// 清理本次新建且核对失败的派生版本目录。调用方须确认安装前目录不存在，
/// 安装回报的 ID 与预期相同，并且游戏目录没有切换。
/// 核对路径、目录类型与 JSON 身份（`id` 与目录名一致）后，仅处理该版本目录；
/// 目录里已经有 `mods/` `saves/` `config/` `logs/` `crash-reports/` 任一个时不碰
/// （那是玩家已经在用的实例目录，不是刚装出来的加载器目录）。
bool discardHalfInstalled(const QString &targetVersionId, QString *removedOut = nullptr);

}  // namespace AgentLoaderInstall
