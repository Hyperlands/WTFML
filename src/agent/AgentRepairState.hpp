/**
 * @file AgentRepairState.hpp
 * @brief 一次处置的统一任务状态（#209 B2）：跨回合、跨重启都留得住的那一份。
 *
 * 名字还叫 `AgentRepairState`，但内容已经从"处置状态"扩成一次处置的全部程序侧任务状态：
 * 处置身份与起因、执行阶段、诊断、证据、事务引用、计划快照（B2-2）与事务外真实写入的撤销引用（D2）。
 *
 * 【三条规则（#209 §2.3）】
 *
 * 1. 事务只有一个字段 `transactionId`，值必须能通过 `AgentRepairTransactionStore::validId()`
 *    （`tx-` 开头）。`loader-…`、安装记录 id、工作区 id 都不许放进这个字段。
 * 2. 工作区 id、事务是否还活着、事务属于哪个实例，一律由 `AgentRepairTransactionStore` 现查，
 *    这里（以及 Auto-safe）不存可以独立变化的副本。
 * 3. 别的组件要"本处置的事务"时，都从这个状态取 id 再现查：`transactionWorkspace()` 是那条现查的入口。
 *
 * 【为什么需要它】
 *
 * 状态原来只活在会话正文与进程内存里：`AgentWorkflow` 的阶段、`AgentExecutionController`
 * 的预算与去重缓存都是进程内的。重启，或者用户只说一句"继续"，下一步就只能由模型的聊天
 * 记忆决定 —— 于是反复跑 `crashSnapshot`、`instance.context`、`mods.analyzeCompatibility`，
 * 每一轮都是几千 token 的重复采集。
 *
 * 这一层把"这次处置查到哪一步、哪些证据还有效、事务和工作区是哪两个"落成
 * `sessions/<id>.state.json`，让程序和模型看到同一份事实（#221 第 4、8 项）。
 *
 * 【证据什么时候失效】
 *
 * 用**内容指纹**判：实例目录里模组清单（文件名 + 大小 + 修改时间）、版本 json、`logs/latest.log`
 * 的大小与修改时间、`crash-reports/` 里最近几份。指纹没变 = 磁盘上是同一份现场，旧证据仍然成立；
 * 变一次就只重采受影响的那几项（指纹是整实例的一份，宁可多采一次，不拿过期证据下结论）。
 *
 * 【不存什么】
 *
 * 不存日志原文、不存绝对路径、不存凭据。只存指纹、证据 id、阶段与 id 类字段。加密会话不落
 * 证据摘要原文，见 `withoutEvidenceSummaries()`。
 */

#pragma once

#include "AgentRepairTransaction.hpp"
#include "AgentTypes.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>

namespace AgentRepairState {

/// 落盘格式版本。读到更高版本的状态文件时不覆盖（见 `Store::LoadResult::TooNew`）。
inline constexpr int kSchema = 2;

/// 处置从哪里开始（`incident.reason`）：新建会话、新的崩溃、玩家换了新问题，外加旧档 `legacy`。
namespace Reason {
inline constexpr char kLegacy[] = "legacy";  ///< 从 schema 1 迁移过来的旧档
inline constexpr char kNewSession[] = "new_session";
inline constexpr char kNewCrash[] = "new_crash";
inline constexpr char kUserNewProblem[] = "user_new_problem";
}  // namespace Reason

/// 一条"已经采到的证据"。
struct Evidence {
    QString key;            ///< 工具签名（工具名 + 规范化参数）
    QString tool;           ///< 工具内部名
    QString fingerprint;    ///< 采集当时的内容指纹
    QStringList evidenceIds;///< 那条结果里的证据 id
    QString summary;        ///< 一句话结论（不含原文）
    QString capturedAt;     ///< ISO-8601
    /// 那一步的完整结果 `data`，**只活在内存里**：计划里的 `$from` 引用到复用的步骤时要用它。
    /// 不落盘（`toJson()` 不写、`fromJson()` 读不到就是空），重启后按指纹决定要不要重采。
    QJsonObject data;

    QJsonObject toJson() const;
    static Evidence fromJson(const QJsonObject &object);
};

/// 计划的一步。只存参数哈希、不存原文：`fs.write` 的参数里有文件内容。
struct PlanStepRecord {
    QString tool;            ///< 内部名
    bool verify = false;
    QString argumentsSha256; ///< sha256(compact JSON {arguments, deferredArguments})
    QJsonObject toJson() const;
    static PlanStepRecord fromJson(const QJsonObject &object);
};

/// 计划快照。批准不跨重启：从盘上读回时 `approved` 一律改成 false、`workflowStage` 改成 "restored"。
struct PlanRecord {
    QString sha256;  ///< 整份计划规范化后的哈希；空 = 没有计划
    QString goal;    ///< 加密会话落盘时清空
    QList<PlanStepRecord> steps;
    bool approved = false;
    QString approvedAt;     ///< ISO-8601；`approved` 从 false 变 true 时记
    int executedSteps = 0;
    int failedSteps = 0;
    QString workflowStage;  ///< `AgentWorkflow::stageName()`
    /// 已执行步骤留下的 id 类小标量（键 = 步骤下标）：重启后 `$from` 引用靠它续上。
    /// 只收白名单字段（`transactionId` / `workspaceId` 这类），不存文件内容与日志原文。
    QJsonObject stepOutputs;
    bool isEmpty() const { return sha256.isEmpty(); }
    QJsonObject toJson() const;
    static PlanRecord fromJson(const QJsonObject &object);
};

/// 事务之外、自带撤销记录的真实写入（D2 用）。
struct ChangeRecord {
    QString kind;  ///< "resource_install"；以后可加 "loader"
    QString id;    ///< 那份撤销记录自己的 id（installId / recordId）
    QString at;
    QJsonObject toJson() const;
    static ChangeRecord fromJson(const QJsonObject &object);
};

/**
 * 本会话真实写过一次的一步（#299 / #300）。
 *
 * 压缩把早先消息换成模型写的摘要，模型自己装进去的模组会被当成"原本就有的重复"。这份流水
 * 由程序记：哪个工具、写了哪些路径、落在哪个事务里。压缩时整段进状态块，摘要正文不写它。
 */
struct WriteRecord {
    QString tool;           ///< 内部工具名（点号形式）
    QStringList paths;      ///< 相对实例目录的路径；设置类写 `settings:<键>`
    QString transactionId;  ///< 写进哪个事务；空 = 直写原实例
    QString workspaceId;
    QString backupId;       ///< 自带撤销记录的 id（`resources.install` / `fs.write`）
    QString at;             ///< ISO-8601
    /// 没有事务也没有工作区 = 直写原实例：状态块里单独标出来。
    bool direct() const { return transactionId.isEmpty() && workspaceId.isEmpty(); }

    QJsonObject toJson() const;
    static WriteRecord fromJson(const QJsonObject &object);
};

/**
 * `mods.resolveProject` 按哈希认领到的一条：盘上文件名 ↔ 平台版本号（#300 第 4 项）。
 *
 * 两者对不上时（文件名带的是另一个版本号），模型容易把版本号当成文件名去写工具。状态块把
 * 这类条目单独列一行，写操作一律用文件名。
 */
struct ResolvedProject {
    QString fileName;       ///< `mods/` 下那个文件名
    QString versionNumber;  ///< 平台认领到的版本号
    QString projectId;
    QString at;
    /// 文件名里没有这个版本号 = 两者不一致。
    bool mismatched() const;

    QJsonObject toJson() const;
    static ResolvedProject fromJson(const QJsonObject &object);
};

struct State {
    int schema = kSchema;
    QString sessionId;      ///< 这份状态属于哪个会话（`fresh()` 记上）；对不上就是别人的账
    QString incidentId;     ///< `incident-<uuid 前 8>`
    QString incidentReason; ///< `Reason::*`：这次处置因什么开始
    QString incidentStartedAt;  ///< ISO-8601
    QString crashKey;       ///< 「新的崩溃」的判据（`AgentCrashSnapshot::crashKey()`）
    QString crashAt;        ///< 当前崩溃时间（ISO-8601 UTC，可选；schema 不升）
    QString instanceId;
    QString skill;          ///< 旧的内部 `mode` 字段（只剩程序内部含义），落盘时叫 `incident.mode`
    QString stage;          ///< collecting / diagnosing / solution_ready / blocked / verifying / completed / failed
    /// 诊断结论的类型与证据哈希（`fabric_mod_resolution` 这类），决定验证目标。
    QJsonObject diagnosis;
    QString transactionId;  ///< 只放 `tx-…`，见文件头的三条规则
    /// 这条故障要求达到的验证里程碑，与已经达到的那个。
    QString requiredMilestone;
    QString reachedMilestone;
    QHash<QString, Evidence> evidence;  ///< 工具签名 → 证据
    PlanRecord plan;                    ///< 计划快照（B2-2 写，B2-1 定义并落盘）
    QList<ChangeRecord> changes;        ///< 事务外、自带撤销记录的真实写入（D2 用）
    QList<WriteRecord> writes;          ///< 本会话写过的文件流水（#299 / #300）
    QList<ResolvedProject> resolvedProjects;  ///< `mods.resolveProject` 的文件名 ↔ 版本号
    /// 本会话已经加载过的内置 skill id，按加载顺序（#317 E1）。压缩把正文摘要掉之后，状态块
    /// 靠它告诉模型「哪些加载过、需要细节再 skill.load」；同会话的自动附上也靠它去重。
    /// 跨处置沿用（同写入流水）：换一次事故并不把已经教过模型的 skill 忘掉。
    QStringList loadedSkills;

    QJsonObject toJson() const;
    /// 同时认 schema 2 的嵌套形状与 schema 1 的扁平形状（含旧版程序按扁平形状写回的 schema 2 文件）。
    static State fromJson(const QJsonObject &object);

    bool isValid() const { return !incidentId.isEmpty(); }
};

/// `sessions/<id>.state.json` 的读写。测试可传临时根目录。
class Store {
public:
    enum class LoadResult {
        Missing,   ///< 没有这个文件（第一次处置本来就没有）
        Loaded,    ///< 读到 schema 2 的嵌套形状
        Migrated,  ///< 读到 schema 1 的扁平形状（或旧版程序按扁平形状写回的 schema 2）
        Corrupt,   ///< 解析失败，已改名隔离为 `.state.json.corrupt`
        TooNew,    ///< 更新的版本写的：本次运行内不覆盖它
        BadId,     ///< 会话 id 不合法（它同时是文件名）
    };
    explicit Store(const QString &root = QString());

    void setRoot(const QString &root);
    QString root() const { return m_root; }
    QString pathFor(const QString &sessionId) const;
    /// `<id>.state.json.corrupt`：读坏的档隔离到这里，只留最近一份。
    QString corruptPathFor(const QString &sessionId) const;

    bool load(const QString &sessionId, State *state, QString *problem = nullptr,
              LoadResult *result = nullptr);
    bool save(const QString &sessionId, const State &state, QString *problem = nullptr);
    /// 删 `.state.json` 与 `.state.json.corrupt`（会话删除时连隔离出来的坏档一起删）。
    bool remove(const QString &sessionId, QString *problem = nullptr);
    /// 新的一次处置：换 incidentId、清证据与任务，保留实例/会话归属。
    bool reset(const QString &sessionId, State *state, QString *problem = nullptr);

private:
    QString m_root;
    QSet<QString> m_readOnly;  ///< 本次运行内读到 schema > kSchema 的会话：只读，不覆盖
};

/// 新的一次处置的初始状态。@p reason 是 `Reason::*`。
State fresh(const QString &sessionId, const QString &instanceId, const QString &skill,
            const QString &reason = QString());

/**
 * 新的一次处置沿用本会话的写入流水、认领记录与已加载 skill（#300 / #317 E1）。
 *
 * 这几份记的是「这个会话动过盘上的什么、已经教过模型什么」：换一次事故（新的崩溃、玩家换了
 * 问题）并不撤销那些文件，也不把已经加载过的 skill 忘掉，清空之后模型会把自己装进去的模组
 * 再当成既有重复、把同一份 skill 再加载一遍。跨会话一律不沿用。
 */
void carryOverSessionWrites(State *next, const State &previous);

/**
 * 会话新建/切回时要用的那一份状态（#221 第 4 项）：三处入口共用这一条判据。
 *
 * 状态文件缺失、读坏、或者实例归属对不上（换了实例）一律回 `fresh()` —— 会话之间的证据不能
 * 互相沿用，上个会话采到的证据在本会话里是假的。@p loaded 是刚从盘上读到的状态（读不到时为空）。
 */
State stateForSession(const State &loaded, const QString &sessionId, const QString &instanceId,
                      const QString &skill);

/// 上一次处置是否还有进度（#221 第 8 项）：只看证据。阶段只是说明文字，不参与判断。
bool hasResumeProgress(const State &state);

/**
 * 本处置的活动事务落在哪个工作区（#209 §2.3 第 2 条）：id 无效、记录不在、已经不 active、
 * 实例对不上，一律返回空串。工作区不存副本，每次现查。
 */
QString transactionWorkspace(const State &state, const AgentRepairTransactionStore &store,
                             const QString &instanceId);

/**
 * 「上一次处置还没收尾」的说明文字（#221 第 4、8 项）。
 *
 * 固定英文、不走翻译：它只发给模型，不进用户气泡，不跟界面语言走。
 * @p transactionId / @p workspaceId 由调用方从 `AgentRepairTransactionStore` **现查**，
 * 不用状态文件里那一份副本；没有在办的事务就传空，对应的行不出现。
 */
QString resumeBriefing(const State &state, const QString &transactionId,
                       const QString &workspaceId);

/// 把上面那段说明并进用户消息的 `modelContext`：`content` 一个字都不动，气泡里看不到它。
void attachResumeNotice(Agent::Message *message, const State &state, const QString &transactionId,
                        const QString &workspaceId);

/// 加密会话落盘前用：去掉证据摘要原文与 `plan.goal`（摘要可能带模组名、路径）。其余字段照旧。
/// 写入流水的路径与认领到的文件名同样可能带模组名与路径，一起清掉（工具名、事务与时间留着）。
State withoutEvidenceSummaries(const State &state);

/// 实例现场的内容指纹。@p versionDir 是 `versions/<id>`，@p jsonPath 是那份版本 json。
/// 读不动任何一项时返回空串（空 = 没有指纹，调用方按"不确定"处理，不当成"没变"）。
/// 每次都现扫一遍 `mods/`、`config/`、`crash-reports/` 与两份文件，不缓存：实测中位数不到 10 ms，
/// 不值得用一层会漏改动的缓存去换（#221 第 15 项）。
QString fingerprintOfInstance(const QString &versionDir, const QString &jsonPath);

/// 哪些工具算"采集类"：已经有有效证据时，它们直接回"证据仍有效"而不是重跑。
bool isCollectTool(const QString &internalName);

/// 故障类型 → 要求的验证里程碑。类型认不出时给 `main_menu`（最低的那一档）。
/// 取值只有 `main_menu` / `world_loaded`：`instance.testLaunch` 能观测的里程碑只有
/// `process_started` / `main_menu` / `world_loaded`，其余档位没有观测手段，不拿来当目标。
QString milestoneForFault(const QString &faultType, const QString &stage);

/// 从崩溃快照/诊断的类型字段判故障类别（纯字符串映射，不看原文）。
QString faultTypeOf(const QJsonObject &diagnosis);

}  // namespace AgentRepairState
