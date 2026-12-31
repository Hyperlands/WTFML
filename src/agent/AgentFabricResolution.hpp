/**
 * @file AgentFabricResolution.hpp
 * @brief Fabric 模组解析失败的**结构化**解析：`Mod resolution failed` 那一段不该交给模型去猜。
 *
 * Fabric 加载器在依赖求解失败时打的是一份高度定型的文本：
 *
 * ```
 * [main/ERROR]: Mod resolution failed
 * [main/ERROR]: Immediate reason: [HARD_DEP mod_a 1.0 {depends mod_b @ [>=2.0,)}]
 * [main/ERROR]: Reason: [HARD_DEP ...]
 * [main/ERROR]: Fix: add [add:mod_b 2.3], replace [...]
 * ```
 *
 * 这里把它切成 `{relation, mod, version, constraint, statement}`，并把 `Fix:` 里的
 * `add` / `remove` / `replace` 拆成一条条可执行建议 —— 这些正是决定"装哪个版本、
 * 停用哪个模组"所需的全部信息，不需要模型从一大段普通文本里读出来。
 *
 * `Fix:` 一行交给 `AgentDiagnosticProjection::fixLineGroups()` 拆（与 `modResolutionFindings`
 * 同一个解析器）：真机写法动词后面不带冒号，版本区间里带 `,` 与 `]`。
 *
 * **纯函数**：只吃文本、不读盘、不联网。
 */

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentFabricResolution {

/// 一条依赖问题（`Immediate reason:` / `Reason:` 里的一个方括号条目）。
struct Problem {
    /// `HARD_DEP` / `NEG_HARD_DEP` / `HARD_DEP_NO_CANDIDATE` / `HARD_DEP_INCOMPATIBLE` …（原样）
    QString relation;
    QString modId;        ///< 出问题的模组
    QString version;      ///< 它自己的版本（可能为空）
    /// `depends minecraft @ [26.2,)` / `breaks mod_x @ *` 这一句（原样，已去首尾空白）
    QString statement;
    /// `depends` / `breaks`（从 statement 里抽出来的第一个词）
    QString constraintKind;
    /// 被依赖/被破坏的那个 id（从 `@` 前面抽）
    QString targetId;
    /// 版本约束原文（`[26.2,)` / `*` / `>=2.0`）
    QString targetConstraint;

    QJsonObject toJson() const;
};

/// `Fix:` 里的一个动作。
struct Fix {
    /// add / remove / replace
    QString action;
    /// 目标：`add:mod_b 2.3` → `mod_b 2.3`；`replace` 那几条是 `[voxy 0.2.19-beta] -> add:voxy 0.2.20` 原样
    QString target;
    QJsonObject toJson() const;
};

struct Result {
    bool detected = false;        ///< 文本里有没有 `Mod resolution failed`
    QString immediateReason;      ///< `Immediate reason:` 那一整行（截断到 400 字）
    QString reason;               ///< `Reason:` 那一整行（截断到 800 字）
    QString fixLine;              ///< `Fix:` 那一整行（截断）
    QList<Problem> problems;      ///< 从 Immediate reason + Reason 里拆出来的条目（去重）
    QList<Fix> fixes;

    /// 涉及的模组 id（去重，按出现顺序）。**不含** `minecraft` / `java` 这类非模组。
    QStringList modIds() const;
    /// 被要求安装的 id（`add:` 那几条），给"缺前置/版本不够"那条路用。
    QStringList requiredIds() const;

    QJsonObject toJson() const;
};

/// 扫文本（完整日志尾或崩溃报告都行）。没命中 `Mod resolution failed` 时 `detected=false`。
Result parse(const QString &text);

}  // namespace AgentFabricResolution
