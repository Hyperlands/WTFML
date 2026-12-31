/**
 * @file AgentLauncherToolsInternals.hpp
 * @brief `AgentLauncherTools` 的几个 .cpp 之间共用的、只在实现层存在的小工具。
 *
 * 【为什么单独拿一个头文件】
 *
 * `AgentLauncherTools` 按职责拆成了五个 .cpp：主文件（规格 / 审批 / 分发）、
 * 诊断与日志、实例只读查询、加载器、写工具与审批。这些常量与助手原来住在主文件的
 * 匿名命名空间里 —— 匿名命名空间是**内部链接**，另外几个 .cpp 看不见。拆文件的时候
 * 它们必须有个共同的家。
 *
 * 【写法】
 *
 * * 函数一律 `inline`：头文件里有定义，非 inline 的函数被两个 .cpp 各包含一次就是
 *   链接期的 duplicate symbol。
 * * `constexpr` 自带 inline，不用额外写。
 *
 * NOTE: 这里面的东西不属于 `AgentLauncherTools` 的接口，也不许类外面用。
 */

#pragma once

#include "AgentDiagnosticProjection.hpp"
#include "AgentTool.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace AgentLauncherToolsInternals {

constexpr int kLogTailLinesDefault = 120;
constexpr int kLogTailLinesMax = 500;
constexpr int kLogRangeLinesDefault = 50;
/// `logs.readRange` 的默认字符预算：MC 日志一行 150–250 字，4096 会在 ~20 行就卡住，
/// 模型第一发必定白耗一次翻页（#499 第 4 项）。16000 够一次读完常见的 50 行窗口。
constexpr int kLogRangeCharsDefault = 16000;
/// `logs.search` 正文预算：默认与上限 24000 字符（与 `AgentLogIndex::SearchOptions::maxChars` 一致），
/// 下限 1000 —— 再小就只剩一两行，搜出来也读不出东西。
constexpr int kLogSearchCharsMin = 1000;
constexpr int kLogSearchCharsMax = 24000;
constexpr int kEvidenceExcerpt = 400;

inline QJsonArray evidenceJson(const QList<AgentDiagnosticProjection::Evidence> &evidence) {
    QJsonArray array;
    for (const AgentDiagnosticProjection::Evidence &item : evidence) array.append(item.toJson());
    return array;
}

inline void addEvidence(QList<AgentDiagnosticProjection::Evidence> *evidence, const QString &kind,
                        const QString &source, const QString &excerpt,
                        const QString &sha256 = QString()) {
    AgentDiagnosticProjection::Evidence item;
    item.id = QStringLiteral("E%1").arg(evidence->size() + 1);
    item.kind = kind;
    item.source = source;
    item.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    item.excerpt = excerpt.left(kEvidenceExcerpt);
    item.sha256 = sha256;
    evidence->append(item);
}

/// 写类工具也带一个 egress 字段：kind 为 `local`（什么都不发出本机，审批卡不显示外发行），
/// 说明留给模型看。
inline QJsonObject writeEgress() {
    return QJsonObject{{QStringLiteral("kind"), QStringLiteral("local")},
                       {QStringLiteral("decision"), QStringLiteral("auto")},
                       {QStringLiteral("reason"),
                        QCoreApplication::translate("AgentLauncherTools", "写操作审批，不发送文件内容。")},
                       {QStringLiteral("redactionHits"), 0}};
}

/// 参数 `detail` 只认 summary（默认）/ full。
inline bool wantsFull(const Agent::ToolCall &call) {
    return call.arguments.value(QStringLiteral("detail")).toString() == QStringLiteral("full");
}

}  // namespace AgentLauncherToolsInternals
