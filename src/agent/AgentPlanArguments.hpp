/**
 * @file AgentPlanArguments.hpp
 * @brief 计划参数的执行期解析：把 `{"$from":"step:N.result.data.workspaceId"}` 换成真值。
 *
 * 【为什么要有这一层】
 *
 * `workspaceId` 由 `repair.begin` 执行后才产生，而计划在提交时就要写死参数。此前模型只有两条路：
 * 猜一个 ID（必然错），或者干脆不带（被写操作工作区闸拒绝）。两种都是本可避免的失败。
 *
 * 现在计划里写引用，提交时只做语法与顺序校验（见 `AgentWorkflow::submitPlan`），
 * 执行到那一步之前由这里取值：从已执行步骤的结果里按路径取，取不到就回一条
 * `invalid_arguments` 并指出步骤号与字段 —— 模型照着改一次引用即可，不必重猜 ID。
 *
 * 这里是纯函数：不读盘、不问网络，只按路径在已收集的结果里查。
 */

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace AgentPlanArguments {

/// 一步的执行结果快照：计划里用 `step:N.result.<路径>` 引用它。
struct StepResult {
    int index = -1;    ///< 步骤下标（从 0 起，与 `$from` 里的 N 一致）
    QJsonObject data;  ///< 那一步的结果 `data`
};

struct Resolved {
    bool ok = false;
    QJsonObject arguments;
    /// 解析失败的字段名与引用路径（`workspaceId` ← `step:0.result.data.workspaceId`）。
    QString failedField;
    QString failedReference;
    /// 人读的一句话：指出哪一步、哪个字段、为什么取不到。
    QString problem;
};

/// 把 @p step 的 `arguments` 与 `deferredArguments` 合成一份可以直接派发的参数。
/// @param executed 已经执行完、结果已拿到的前序步骤。
Resolved resolve(const QJsonObject &arguments, const QJsonObject &deferredArguments,
                 const QList<StepResult> &executed);

/// 按 `step:N.result.a.b[0].c` 取值。取不到返回 `QJsonValue::Undefined`。
/// 同一步有多条结果时取**最后一条**（重跑以最新为准）。
QJsonValue lookup(const QList<StepResult> &executed, const QString &reference);

/// 这条引用指向的步骤下标（`step:N.…` → N）；写法不对返回 -1。
int referencedStep(const QString &reference);

/// 取出计划里所有引用（字段名 → 引用路径），用于报错与计划卡展示。
QJsonObject referencesOf(const QJsonObject &deferredArguments);

}  // namespace AgentPlanArguments
