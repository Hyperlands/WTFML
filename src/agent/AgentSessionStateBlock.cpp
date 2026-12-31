/**
 * @file AgentSessionStateBlock.cpp
 * @brief 状态块的排版（见 .hpp）。
 */

#include "AgentSessionStateBlock.hpp"

#include "AgentContextBuilder.hpp"

namespace {

/// 各段最多列几条：一轮长修复会写上百次，状态块只带最近这些，其余给总数。
constexpr int kMaxWrites = 30;
constexpr int kMaxEvidenceIds = 20;
constexpr int kMaxSealedCalls = 10;
constexpr int kMaxResolved = 20;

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

/// 按各段条数上限排一份。超限的段留一行「还有多少条没列」，模型知道这份流水不是全部。
QString renderWithLimits(const AgentSessionStateBlock::Input &input, int maxWrites, int maxEvidence,
                         int maxSealed, int maxResolved) {
    QStringList lines;
    lines.append(QStringLiteral(
        "Machine state (written by the program at compaction time; authoritative; never restate, "
        "summarize or contradict it):"));
    lines.append(QStringLiteral("- locked instance: %1").arg(instanceLine(input)));
    lines.append(QStringLiteral("- open repair transaction: %1").arg(transactionLine(input)));
    lines.append(QStringLiteral("- plan: %1").arg(planLine(input)));

    // 只有加载过才出行：没加载过时不占行，前缀在两次压缩之间保持稳定（#317 E1）。
    // 正文由压缩投影原样捡回（#502-6）：这里只说加载过哪些、还想要别的就 skill.load。
    if (!input.loadedSkills.isEmpty()) {
        lines.append(QStringLiteral("- Loaded skills: %1 (their text is carried into this hand-off; "
                                    "load another one with skill.load)")
                         .arg(input.loadedSkills.join(QStringLiteral(", "))));
    }

    if (input.writes.isEmpty()) {
        lines.append(QStringLiteral("- files written in this session: none"));
    } else {
        const int shown = qMin(int(input.writes.size()), maxWrites);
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

    QString evidence = input.evidenceIds.isEmpty() ? QStringLiteral("none")
                                                  : tail(input.evidenceIds, maxEvidence)
                                                        .join(QStringLiteral(", "));
    if (input.evidenceIds.size() > maxEvidence) {
        evidence += QStringLiteral(" (… %1 earlier not listed)")
                        .arg(input.evidenceIds.size() - maxEvidence);
    }
    lines.append(QStringLiteral("- evidence ids already collected: %1").arg(evidence));

    if (input.sealedCalls.isEmpty()) {
        lines.append(QStringLiteral("- sealed calls (already failed, not retryable): none"));
    } else {
        lines.append(QStringLiteral("- sealed calls (already failed, not retryable):"));
        for (const QString &call : tail(input.sealedCalls, maxSealed)) {
            lines.append(QStringLiteral("  - %1").arg(call));
        }
        if (input.sealedCalls.size() > maxSealed) {
            lines.append(QStringLiteral("  - … %1 earlier sealed calls not listed")
                             .arg(input.sealedCalls.size() - maxSealed));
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
        lines += tail(mismatched, maxResolved);
        if (mismatched.size() > maxResolved) {
            lines.append(QStringLiteral("  - … %1 earlier entries not listed")
                             .arg(mismatched.size() - maxResolved));
        }
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace

namespace AgentSessionStateBlock {

QString render(const Input &input, int maxTokens) {
    if (maxTokens <= 0) {
        return renderWithLimits(input, kMaxWrites, kMaxEvidenceIds, kMaxSealedCalls, kMaxResolved);
    }
    // 超预算就四段一起对半砍：流水类信息留在 artifact 与工具结果里，状态块只要保证
    // 「实例、事务、计划、最近的写入、证据 id」这几行在。砍到 0 条还超就照实给（#502-2）。
    int writes = kMaxWrites;
    int evidence = kMaxEvidenceIds;
    int sealed = kMaxSealedCalls;
    int resolved = kMaxResolved;
    QString block = renderWithLimits(input, writes, evidence, sealed, resolved);
    while (AgentContextBuilder::estimateTokens(block) > maxTokens &&
           (writes > 0 || evidence > 0 || sealed > 0 || resolved > 0)) {
        writes /= 2;
        evidence /= 2;
        sealed /= 2;
        resolved /= 2;
        block = renderWithLimits(input, writes, evidence, sealed, resolved);
    }
    return block;
}

}  // namespace AgentSessionStateBlock
