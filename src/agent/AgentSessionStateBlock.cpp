/**
 * @file AgentSessionStateBlock.cpp
 * @brief 状态块的排版（见 .hpp）。
 */

#include "AgentSessionStateBlock.hpp"

namespace {

/// 各段最多列几条：一轮长修复会写上百次，状态块只带最近这些，其余给总数。
constexpr int kMaxWrites = 30;
constexpr int kMaxEvidenceIds = 20;
constexpr int kMaxSealedCalls = 10;
constexpr int kMaxResolved = 20;

QString orNone(const QString &text) {
    return text.isEmpty() ? QStringLiteral("none") : text;
}

QString instanceLine(const AgentSessionStateBlock::Input &input) {
    if (input.instanceId.isEmpty() && input.instanceName.isEmpty()) return QStringLiteral("none");
    if (input.instanceName.isEmpty()) return input.instanceId;
    if (input.instanceId.isEmpty()) return input.instanceName;
    return QStringLiteral("%1 (%2)").arg(input.instanceName, input.instanceId);
}

QString transactionLine(const AgentSessionStateBlock::Input &input) {
    if (input.transactionId.isEmpty()) return QStringLiteral("none");
    if (input.workspaceId.isEmpty()) return input.transactionId;
    return QStringLiteral("%1 (workspace %2)").arg(input.transactionId, input.workspaceId);
}

QString planLine(const AgentSessionStateBlock::Input &input) {
    if (input.planSteps <= 0) return QStringLiteral("none");
    return QStringLiteral("%1, %2/%3 steps executed (%4 failed)")
        .arg(input.planApproved ? QStringLiteral("approved") : QStringLiteral("not approved"))
        .arg(input.planExecuted)
        .arg(input.planSteps)
        .arg(input.planFailed);
}

/// 一条写入：`工具 | 路径 | 事务`。直写原实例的那几条单独标明，撤销记录 id 一并带上。
QString writeLine(const AgentRepairState::WriteRecord &write) {
    QStringList parts{write.tool};
    parts.append(write.paths.isEmpty() ? QStringLiteral("(no path reported)")
                                       : write.paths.join(QStringLiteral(", ")));
    if (write.direct()) {
        QString target = QStringLiteral("direct write to the original instance");
        if (!write.backupId.isEmpty()) target += QStringLiteral(" (undo backup %1)").arg(write.backupId);
        parts.append(target);
    } else {
        parts.append(write.transactionId.isEmpty() ? write.workspaceId : write.transactionId);
    }
    return parts.join(QStringLiteral(" | "));
}

QStringList tail(const QStringList &all, int limit) {
    if (all.size() <= limit) return all;
    return all.mid(all.size() - limit);
}

}  // namespace

namespace AgentSessionStateBlock {

QString render(const Input &input) {
    QStringList lines;
    lines.append(QStringLiteral(
        "Machine state (written by the program at compaction time; authoritative; never restate, "
        "summarize or contradict it):"));
    lines.append(QStringLiteral("- locked instance: %1").arg(instanceLine(input)));
    lines.append(QStringLiteral("- mode: %1").arg(orNone(input.skillId)));
    lines.append(QStringLiteral("- open repair transaction: %1").arg(transactionLine(input)));
    lines.append(QStringLiteral("- plan: %1").arg(planLine(input)));

    // 只有加载过才出行：没加载过时不占行，前缀在两次压缩之间保持稳定（#317 E1）。
    if (!input.loadedSkills.isEmpty()) {
        lines.append(QStringLiteral("- Loaded skills: %1 (details were compacted; reload with "
                                    "skill.load if needed)")
                         .arg(input.loadedSkills.join(QStringLiteral(", "))));
    }

    if (input.writes.isEmpty()) {
        lines.append(QStringLiteral("- files written in this session: none"));
    } else {
        const int shown = qMin(int(input.writes.size()), kMaxWrites);
        lines.append(QStringLiteral("- files written in this session (tool | path | transaction), "
                                    "oldest first:"));
        for (int i = input.writes.size() - shown; i < input.writes.size(); ++i) {
            lines.append(QStringLiteral("  - %1").arg(writeLine(input.writes.at(i))));
        }
        if (input.writes.size() > shown) {
            lines.append(QStringLiteral("  - … %1 earlier writes not listed")
                             .arg(input.writes.size() - shown));
        }
    }

    lines.append(QStringLiteral("- evidence ids already collected: %1")
                     .arg(input.evidenceIds.isEmpty()
                              ? QStringLiteral("none")
                              : tail(input.evidenceIds, kMaxEvidenceIds).join(QStringLiteral(", "))));

    if (input.sealedCalls.isEmpty()) {
        lines.append(QStringLiteral("- sealed calls (already failed, not retryable): none"));
    } else {
        lines.append(QStringLiteral("- sealed calls (already failed, not retryable):"));
        for (const QString &call : tail(input.sealedCalls, kMaxSealedCalls)) {
            lines.append(QStringLiteral("  - %1").arg(call));
        }
    }

    QStringList mismatched;
    for (const AgentRepairState::ResolvedProject &resolved : input.resolvedProjects) {
        if (!resolved.mismatched()) continue;
        mismatched.append(QStringLiteral("  - \"%1\" -> versionNumber %2%3")
                              .arg(resolved.fileName, resolved.versionNumber,
                                   resolved.projectId.isEmpty()
                                       ? QString()
                                       : QStringLiteral(" (project %1)").arg(resolved.projectId)));
    }
    if (!mismatched.isEmpty()) {
        lines.append(QStringLiteral("- mod files whose name disagrees with the platform version "
                                    "number (write tools take the file name, never the version "
                                    "number):"));
        lines += tail(mismatched, kMaxResolved);
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace AgentSessionStateBlock
