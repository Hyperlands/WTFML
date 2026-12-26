/**
 * @file AgentLoaderTransaction.hpp
 * @brief 加载器改动的**定向快照**：改实例那份版本 JSON 之前先落一份可校验的 pre-image。
 *
 * 【为什么不是完整实例备份】
 *
 * 换加载器只动一样东西：实例解析到的那份版本 json（一般是 `versions/<实例>/<实例>.json`，
 * 目录被外部改名后可能是 `versions/<实例>/<旧名>.json`，由 `InstanceFiles::jsonPath()` 解析）。
 * 归档整个实例（模组 + 存档 + 资源）只是为了改一行字，IO 和空间都不划算，而且会让"回滚"
 * 变成一件重活。所以这里只存**那一个文件**的原文与哈希，外加一份说明新旧加载器的清单。
 *
 * 【扁平实例多存两样（schema 2）】
 *
 * WTFML 自己的安装器装出来的实例是**扁平自包含目录**（没有 `inheritsFrom`）：切加载器要换
 * 整份核心 json、`wtfml.meta` 的加载器两格，必要时还要换客户端 jar。只存 json 的话
 * `loader.rollback` 还原不回去，所以记录里额外带 `extraFiles`，每一份都有自己的快照与哈希。
 *
 * 【落盘形状】
 *
 * ```
 * agent/transactions/loader-<id>/
 *   ├── manifest.json          实例、json 路径（相对游戏根）、原/新加载器、sha256、状态
 *   └── snapshots/<名字>.json  改动前那份 json 的原字节（extraFiles 各占一份）
 * ```
 *
 * 顺序是**先写快照并核对哈希，再动真实文件**：快照没落稳就中止，一行都不改。
 *
 * 【不变式】
 *
 * - `manifest.json` 与快照同时存在才算有效记录；缺一个就当没有（宁可拒绝回滚，也不猜）。
 * - 回滚只恢复记录里那几个文件，**不删**加载器目录与 libraries（它们可能被别的实例共享）。
 * - 回滚是幂等的：已经是目标内容时直接报"无需恢复"。
 */

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>

namespace AgentLoaderTransaction {

/// 改动前的一份附加文件（`wtfml.meta`、客户端 jar）。
struct FilePreImage {
    QString relativePath;  ///< 相对游戏根
    QByteArray bytes;      ///< 改动前那份的原始字节；文件本来不存在时为空
    bool existed = false;
};

/// 记录里的一条附加文件：只记路径与哈希，字节在 `snapshots/` 里。
struct ExtraFile {
    QString relativePath;
    QString oldSha256;  ///< 空 = 当时这个文件不存在
};

/// 一次加载器改动的记录。
struct Record {
    QString id;              ///< `loader-<uuid>`
    QString instanceId;
    QString sessionId;       ///< 归属智能体会话；删会话时一并清理
    /// 被保护的文件，相对游戏根（`versions/<id>/<解析到的 json 名>`），写进清单时**不带**盘符。
    QString relativeJsonPath;
    QString oldSha256;       ///< 改动前那份的 sha256（空 = 当时文件不存在）
    QString oldLoaderId;     ///< 旧的 `inheritsFrom`
    QString newLoaderId;     ///< 要切过去的那一个
    QString state;           ///< prepared / applied / rolled_back / failed
    QDateTime createdAt;
    /// schema 2：除版本 json 之外一并存了 pre-image 的文件（`wtfml.meta`、客户端 jar）。
    /// 扁平实例切加载器要换整份核心 json 与元数据，只存 json 回滚不回去。
    QList<ExtraFile> extraFiles;

    QJsonObject toJson() const;
    static Record fromJson(const QJsonObject &object);
};

/// 记录根目录（`agent/transactions`）。测试可传临时目录。
QString transactionsRoot();

/// 落一份快照并写清单。**调用方必须先拿到用户审批**。
/// @param originalBytes 改动前那份 json 的原始字节；文件本来不存在时传空并把
///        @p existed 置 false（清单里记 `existed: false`）。
/// @param recordOut 成功时填好 id 等字段。
/// @return 成功即表示"快照已落盘、哈希已核对"；此后才允许动真实文件。
bool prepare(const QString &instanceId, const QString &relativeJsonPath,
             const QByteArray &originalBytes, bool existed, const QString &oldLoaderId,
             const QString &newLoaderId, Record *recordOut, QString *problem,
             const QString &sessionId = QString());

/// 同上，但额外把 @p extraFiles 里那几份（`wtfml.meta`、客户端 jar）的 pre-image 一并落盘。
/// 每一份都**回读核对哈希之后**才算成功；任何一份对不上就整条记录删掉、一行都不改。
bool prepare(const QString &instanceId, const QString &relativeJsonPath,
             const QByteArray &originalBytes, bool existed,
             const QList<FilePreImage> &extraFiles, const QString &oldLoaderId,
             const QString &newLoaderId, Record *recordOut, QString *problem,
             const QString &sessionId = QString());

/// 把记录里的快照写回文件（原子写）。**幂等**：目标内容已经一致时不算失败。
/// @param alreadyMatchesOut 目标本来就一致（什么都没做）。
bool restore(const QString &recordId, bool *alreadyMatchesOut, QString *problem);

/// 改状态（applied / rolled_back / failed）。找不到记录返回 false。
bool setState(const QString &recordId, const QString &state, const QString &note,
              QString *problem);

/// 实例最近一条还活着的记录（回滚用）。没有就返回空记录。
Record latestForInstance(const QString &instanceId);
Record load(const QString &recordId);
QJsonObject snapshotInfo(const QString &recordId);

}  // namespace AgentLoaderTransaction
