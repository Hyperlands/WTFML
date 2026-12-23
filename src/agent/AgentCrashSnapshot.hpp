/**
 * @file AgentCrashSnapshot.hpp
 * @brief 崩溃报告/日志的结构化解析与崩溃快照组装（docs/dev/AGENT_AUTONOMY.md S5.3）。
 *
 * 两段职责：
 * 1. `parse()`：把一份崩溃报告、`hs_err_pid` 或游戏日志切成可断言的事实（环境、异常链、
 *    模组清单、mixin 配置名、失败区文本）。纯函数，不读盘。
 * 2. `build()`：把事实 + 命中规则 + mixin 配置归属组装成工具输出的 JSON，并按证据类型算
 *    嫌疑模组的 `role` 与 `confidence`（封顶 0.95；只被提到的模组不超过 0.4）。
 *
 * 约束（和整个 agent 层一致）：不返回绝对路径、不返回原始 stack trace，只给类型名、行数、
 * 计数和脱敏后的摘录。报告头里的 `Suspected Mods` 只算线索，不当根因。
 */

#pragma once

#include "AgentKnowledgeRules.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentCrashSnapshot {

struct ModEntry {
    QString modId;
    QString name;
    QString version;
    QString fileName;
};

struct Environment {
    QString minecraftVersion;
    QString loader;        ///< forge / neoforge / fabric / quilt；空 = 不认识
    QString loaderVersion;
    int javaMajor = 0;     ///< 0 = 不知道
};

struct ModLoadingFailure {
    QString modId;
    QString modVersion;
    QString failureMessage;
    QString requiredModId;
    QString requiredRange;
    QString currentVersion;
};

struct Parsed {
    QString kind;          ///< crash-report / native-log / game-log
    /// 喂进来的原文（QString 隐式共享，不拷贝）；规则匹配用它，分段事实用它派生。
    QString rawText;
    Environment environment;
    QString description;   ///< 报告头的 `Description:`
    QString exception;     ///< 顶层异常类型（全限定名）
    QStringList causeChain;///< 顶层 + `Caused by:` 的类型名
    QStringList suspectedMods;  ///< 报告头 `Suspected Mods` 里的 mod id
    QList<ModEntry> modList;
    QList<ModLoadingFailure> modLoadingFailures;  ///< Forge/NeoForge `-- MOD <id> --` 里的失败条目
    QStringList mixinMods;     ///< `Mixin apply for mod X failed`
    QStringList mixinConfigs;  ///< 文本里点名的 `xxx.mixins.json`
    /// `Invalid paths argument, contained no existing paths: [...]` 里的缺失路径，
    /// 归一成 `libraries/...` 相对路径或 maven 坐标（不含盘符、用户名、绝对路径）。
    QStringList missingPaths;
    QStringList stackClasses;  ///< 失败区栈帧的类名（去重，最多 40）
    QString failureRegion;     ///< 首处异常行起的一小段文本（给“被提到”判定用，已截断）
    int totalLines = 0;
    qint64 totalBytes = 0;
    bool truncated = false;    ///< 输入本身就是截断过的
};

/// @param truncated 输入是否只截了一段（日志尾、报告前 8 MB）。
Parsed parse(const QString &text, bool truncated = false);

struct SnapshotInput {
    Parsed parsed;
    AgentKnowledge::CrashRuleSet rules;
    /// mixin 配置名（归一化后）→ mod id；读不到归属时不要放进来。
    QHash<QString, QString> mixinOwners;
    /// mod id（**小写**）→ 版本（报告里的模组清单；解析不到就不放）
    QHash<QString, QString> modVersions;
    /// 环境里报告缺的部分用会话事实补（例如实例声明的加载器）。
    Environment fallback;
    QString sourceKind;    ///< 传给报告的 `source.kind`
    QString sourceLabel;   ///< 相对标签（不含盘符）
    QString reportId;
    QDateTime sourceModifiedAt;
    qint64 bytes = 0;
    /// 证据 id 从 E<n+1> 开始（同一工具里前面已经有证据时用）。
    int firstEvidenceIndex = 0;
    /// 最新启动日志原文（报告陈旧时由调用方传入）：规则命中、Fabric 解析与 suspects 的版本
    /// 按当前这一份重算，不把过期崩溃报告和当前失败混成一条依据。
    QString currentLaunchText;
    bool reportStale = false;
};

/// 组装后的快照：`json` 直接进工具输出，`evidence` 已带 id。
struct Snapshot {
    QJsonObject json;
    QStringList matchedRuleIds;
};

Snapshot build(const SnapshotInput &input);

/// 一次崩溃的去重键：`instanceId + "|" + 报告标识`。
/// 有崩溃报告文件名（@p reportId）时用文件名；没有报告时用 `"exit@" + 退出时间（UTC，秒）`。
/// 卡片转发和会话内检测统一调它，确保同一崩溃算出同一个值；缺实例 id 或两项都拿不到时回空串。
QString crashKey(const QString &instanceId, const QString &reportId,
                 const QDateTime &exitedAt = QDateTime());

/// 该 crashKey 是否是拿不到崩溃报告时的 `exit@<epoch>` 兜底形式。
bool isExitFallbackKey(const QString &key);

}  // namespace AgentCrashSnapshot
