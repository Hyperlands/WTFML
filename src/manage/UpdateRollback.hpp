/**
 * @file UpdateRollback.hpp
 * @brief 更新前的那个**轻量回滚点**：「把要被换掉的那几个文件先抄一份
 * 放边上，出事能退回来」。
 *
 * 【它和整份备份不是一回事】
 *
 * `BackupFiles` 打的是**一整份存档 / 一整个实例**的 zip（几百 MB、几千个文件、逐文件 sha1
 * 清单、走 PowerShell 打包）—— 那是"用户点了一下备份"那个动作要的东西。而这里的场景是
 * "用户点了更新，我要在他原来的那几份 jar 上动手"：要抄的只有**这一批真会被写到的文件**
 * （几个到几十个、每个几 MB），所以不进 zip、不打包、就一个目录里平铺一份目录树 + 一张小
 * 清单。**轻量**这两个字说的就是这件事。
 *
 * 【为什么必须有一张清单，而不是"把目录抄过去就完了"】
 *
 * 因为**"这个文件原来不在"也是一件事**：更新可能给实例**添**一个新文件（用户勾了一条
 * 新装的资源），退回来的时候它得**消失**，而不是留着。只有清单记得住"当时它在不在"。
 * 清单里还记大小和 sha1：退回来之后能照着对一遍账 —— "文件在那儿"和"文件是对的"是两件事
 * （`BackupFiles::verifyTree()` 那段同一个理由）。
 *
 * 【按更新逆序撤销】
 *
 * 最新回滚点仍在原位。提交时将上一份平移到同级的 .history 下，只保留连续的最近几批。
 * 不能跳过中间一批直接还原同名文件。下载未开始或暂存发布失败时只退回创建前的状态。
 *
 * 【落点】
 *
 * `<当前游戏目录>/versions/.wtfml/cache/update-rollback/<实例身份>/` —— 和 `config-backups` /
 * `world-backups` 同一个约定（挂当前游戏目录的启动器数据根下、可以整体拷走、游戏不认这个目录）。
 * 目录里：`wtfml-rollback.json`（清单）+ `files/<实例内相对路径>`（那几份原件）。
 * 那层 `files/` 是**故意**的：相对路径那一段原样保留下来之后，"这份回滚点是哪个文件的"
 * 一眼看得出，还原也不用另记一张表来映射（`ConfigFileText::backupPathFor()` 同一个路数）。
 *
 * 这一层不 include 任何 QWidget、不发信号、不碰账本：进度那几句由调用方（MainWindow）
 * 往任务中心和日志里写。
 */

#pragma once

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace UpdateRollback {

inline constexpr int kMaxPoints = 20;
inline constexpr qint64 kMaxBytes = 512LL * 1024 * 1024;

/// 清单里的一条：这一趟碰过的一个文件。
struct Entry {
    /// 相对实例目录、`/` 分隔（和 `UpdatePolicy::storeKey()` 拼出来的是同一个形状）。
    QString relativePath;
    /// 当时盘上有没有它。撤销时仅移除能核实内容的新增文件。
    bool existed = false;
    qint64 size = 0;
    /// 抄下来那一份的内容 sha1（小写十六进制）。`existed = false` 时可记录新增前置的预期摘要。
    QString sha1;
    QString afterSha1; ///< 计划写入的版本，用于识别此后手动替换的文件。
};

/// 一份回滚点（清单）。**纯值**。
struct Snapshot {
    QString instanceId;
    QDateTime createdAt;
    /// 这一份落在哪个目录（`snapshotDir(instanceId)`）。
    QString dir;
    QList<Entry> entries;
    quint64 taskId = 0; ///< 关联任务历史，早期清单没有这一项。
    QString previousKey; ///< 上一份归档的随机标识。遇到缺失或损坏的记录即停止追溯。
    QString stagingName; ///< 实例内本批次的暂存子目录名，供核实发布中断。
    QString ownerId; ///< 实例元数据里的稳定标识。旧清单没有此字段。

    bool isValid() const { return !dir.isEmpty() && !instanceId.isEmpty() && !entries.isEmpty(); }
    int fileCount() const {
        int n = 0;
        for (const Entry &entry : entries) {
            if (entry.existed) {
                ++n;
            }
        }
        return n;
    }
    /// 这一份抄下来占了多少字节（界面上那句「NN MB」和"要不要清"都看它）。
    qint64 totalBytes() const {
        qint64 n = 0;
        for (const Entry &entry : entries) {
            if (entry.existed) {
                n += entry.size;
            }
        }
        return n;
    }
    /// 这一份里有没有需要"删掉"的条目（更新新添的文件）。撤销那句话说清这一点用。
    int addedCount() const {
        int n = 0;
        for (const Entry &entry : entries) {
            if (!entry.existed) {
                ++n;
            }
        }
        return n;
    }
};

/// 回滚点根目录：`<当前游戏目录>/versions/.wtfml/cache/update-rollback`。
QString rootDir();
/// 生产更新按稳定标识定位，早期清单仍可按目录名定位：`rootDir()/<实例 id>`。★ 实例 id 里可能有 `/` 这种字面量
/// （`isKnownGameVersion()` 那种放行的名字），所以这一层会把它换成合法的一段（见 .cpp）。
QString snapshotDir(const QString &instanceId);
/// 清单在那一份里叫什么（唯一出处）。
QString manifestName();
/// 清单第一行那个格式标记。
QString formatTag();

QByteArray manifestToJson(const Snapshot &snapshot);
/// @param ok 回"读不读得动"（和"是不是我们写的"分开：两句不同的错）。
Snapshot manifestFromJson(const QByteArray &bytes, bool *ok = nullptr);

/**
 * @brief 摆一份回滚点。生产更新用 keepPrevious 暂存上一份，提交后轮换。
 *
 * @param instanceDir 实例目录（`versions/<id>`）。
 * @param instanceId 实例 id（只用来记账 / 拼目录名）。
 * @param relativePaths 这一趟**会碰到**的那些文件，实例内相对路径。
 * @param problemOut 失败原因。
 * @return `isValid()` 为假 = 没摆成（调用方**必须当场停下来**，理由见下）。
 *
 * 抄不出来就别往下走：这一整套存在的意义就是"动手之前手上有一份旧的"。抄不动（盘满、
 * 文件被别的程序锁着）还硬往下更新，等于把"能退回来"这句话删掉之后再动手 —— 那比
 * 一开始就没这个功能更糟（用户是看着这句话才按下去的）。
 * 清单里的路径**先过一遍合法性**（不许绝对路径、不许 `..`、不许盘符）：那些路径是我们
 * 自己按目录走出来的，真出现一个不合法的，那是**上面那一层算错了**，不是用户干了什么 ——
 * 当场拒绝，比往实例目录外面写/删东西强。
 */
Snapshot create(const QString &instanceDir, const QString &instanceId,
                const QStringList &relativePaths, QString *problemOut = nullptr,
                bool keepPrevious = false, const QHash<QString, QString> &addedHashes = {},
                const QHash<QString, QString> &afterHashes = {}, quint64 taskId = 0,
                const QString &stagingName = {}, const QString &expectedOwner = {});

/// 提交时归档上一批，按时间和体积保留连续历史，最近一份即使单独超限也保留。
///
/// `create()` **不能"先把上一趟那份删掉、再摆新的"**：那样"这一批没开起来"
/// （下载器正忙、另一套安装状态机占着、接口给的文件名不能用）那个分支虽然一个字节都没
/// 动过，上一趟的回滚点却已经没了 —— 用户失去了"撤销上一次更新"这个能力。调用方
/// 传 `keepPrevious = true` 时：旧的那份先改名成 `<dir>.previous`，摆新的失败就还回去；
/// 摆好了但这一批被拒（`discard()`）也还回去。撤销成功用 consume() 重新挂回上一份。
bool commit(const QString &instanceId);
QList<Snapshot> history(const QString &instanceId);
bool consume(const Snapshot &snapshot);

/// 读盘上那一个实例的回滚点（`snapshotDir()` + 清单）。**不读那份清单就不是"有一份"**：
/// 无法读取清单 = 这一份回滚点用不了（数据不全的东西不能拿去还原）。
/// @param ok 回"读没读到一份能用的"。
Snapshot read(const QString &instanceId, bool *ok = nullptr, QString *problemOut = nullptr);

/// 放弃当前批次，如有暂存的上一份则还原它。回"删干净了没有"
/// （本来就没有 = true）。
bool discard(const QString &instanceId);

/// 暂存发布中途失败时只回退已操作的前缀。所有主件都尝试恢复，任一失败就保留新增前置。
template <typename HasOriginal, typename Recover>
bool unwindStaged(int saved, HasOriginal hasOriginal, Recover recover) {
    bool restored = true;
    for (int i = saved - 1; i >= 0; --i) {
        if (hasOriginal(i) && !recover(i)) restored = false;
    }
    if (!restored) return false;
    for (int i = saved - 1; i >= 0; --i) {
        if (!hasOriginal(i) && !recover(i)) restored = false;
    }
    return restored;
}

/// 还原的结果。
struct RestoreResult {
    int restored = 0;   ///< 放回去几个
    int removed = 0;    ///< 删掉几个（更新新添的、当时不在的那些）
    int failed = 0;     ///< 几个没能动
    QStringList problems;  ///< 逐条原因（去过重）
    QHash<QString, QString> restoredSha1;  ///< 放回成功的：相对路径 → 内容 sha1
    bool ok() const { return failed == 0; }
};

/**
 * @brief 照着 @p snapshot 把 @p instanceDir 里的文件退回更新前。
 *
 * 先核对整批备份及目标。原件移出后发布中断时，可独占移回本批暂存的原件。
 * 新增文件仅在当前内容与登记的摘要一致时移除。
 *
 * 预检查失败时整批不动。实际写入时先还原原件，一旦出错便保留新增前置。
 * 抄回去用的是 `QSaveFile`（目标旁写临时文件、commit 时原子替换），**不是**
 * `QFile::remove` + `QFile::copy`：后者删完目标再拷，中途断电就只剩半截，用户当前文件和
 * 回滚文件同时丢失。临时文件提交前后各照清单里记的 sha1 对一遍 —— 文件在那儿不等于它是
 * 对的（对不上按失败记，不装作退回去了）。
 */
RestoreResult restore(const Snapshot &snapshot, const QString &instanceDir);

}  // namespace UpdateRollback
