/**
 * @file AgentTaskStateTests.cpp
 * @brief 统一任务状态的落盘格式（#209 B2-1）：schema 2 往返、schema 1 迁移、坏档隔离、
 *        更新版本的档只读，以及"事务 id 只引用 `AgentRepairTransaction`"这一条。
 */

#include "Support.hpp"

#include "agent/AgentExecutionController.hpp"
#include "agent/AgentRepairState.hpp"
#include "agent/AgentRepairTransaction.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {

QByteArray fileBytes(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    return file.readAll();
}

void writeBytes(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) file.write(bytes);
    file.close();
}

QJsonObject evidenceJson(const QString &key, const QString &tool, const QString &summary) {
    return QJsonObject{{QStringLiteral("key"), key},
                       {QStringLiteral("tool"), tool},
                       {QStringLiteral("fingerprint"), QStringLiteral("fp-1")},
                       {QStringLiteral("evidenceIds"), QJsonArray{QStringLiteral("E1")}},
                       {QStringLiteral("summary"), summary},
                       {QStringLiteral("capturedAt"), QStringLiteral("2026-12-01T00:00:00Z")}};
}

/// 一份 schema 1 的旧档（扁平形状）：两条证据、工作区副本、已完成任务、要求主菜单。
QJsonObject legacyV1(const QString &sessionId, const QString &transactionId) {
    return QJsonObject{
        {QStringLiteral("schema"), 1},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("incidentId"), QStringLiteral("incident-legacy1")},
        {QStringLiteral("instanceId"), QStringLiteral("inst-1")},
        {QStringLiteral("skill"), QStringLiteral("crash-rescue")},
        {QStringLiteral("stage"), QStringLiteral("diagnosing")},
        {QStringLiteral("diagnosis"),
         QJsonObject{{QStringLiteral("signature"),
                      QStringLiteral("crash:x|phase:mod_initialization")}}},
        {QStringLiteral("completedTasks"), QJsonArray{QStringLiteral("采到崩溃快照")}},
        {QStringLiteral("pendingTasks"), QJsonArray{QStringLiteral("验证")}},
        {QStringLiteral("transactionId"), transactionId},
        {QStringLiteral("workspaceId"), QStringLiteral("ws-1")},
        {QStringLiteral("requiredMilestone"), QStringLiteral("main_menu")},
        {QStringLiteral("reachedMilestone"), QString()},
        {QStringLiteral("evidence"),
         QJsonArray{evidenceJson(QStringLiteral("diagnostics.crashSnapshot\n{}"),
                                 QStringLiteral("diagnostics.crashSnapshot"),
                                 QStringLiteral("崩溃在 mod_initialization")),
                    evidenceJson(QStringLiteral("mods.list\n{}"), QStringLiteral("mods.list"),
                                 QStringLiteral("42 个模组"))}}};
}

/// 一份 schema 2 的文件（带计划、一条撤销引用、崩溃键）。
AgentRepairState::State sampleV2(const QString &sessionId) {
    AgentRepairState::State state = AgentRepairState::fresh(
        sessionId, QStringLiteral("inst-1"), QStringLiteral("crash-rescue"),
        QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
    state.crashKey = QStringLiteral("crash-key-1");
    state.crashAt = QStringLiteral("2026-12-03T10:00:00Z");
    state.stage = QStringLiteral("verifying");
    state.diagnosis =
        QJsonObject{{QStringLiteral("signature"), QStringLiteral("crash:x|phase:mod_init")}};
    state.requiredMilestone = QStringLiteral("main_menu");
    state.reachedMilestone = QStringLiteral("process_started");
    state.transactionId = QStringLiteral("tx-abc");
    AgentRepairState::Evidence evidence;
    evidence.key = QStringLiteral("mods.list\n{}");
    evidence.tool = QStringLiteral("mods.list");
    evidence.fingerprint = QStringLiteral("fp-9");
    evidence.summary = QStringLiteral("42 个模组");
    evidence.evidenceIds = {QStringLiteral("E7")};
    state.evidence.insert(evidence.key, evidence);

    state.plan.sha256 = QStringLiteral("plan-sha-1");
    state.plan.goal = QStringLiteral("停用冲突模组再验证");
    state.plan.approved = true;
    state.plan.approvedAt = QStringLiteral("2026-12-02T08:10:00Z");
    state.plan.executedSteps = 1;
    state.plan.failedSteps = 0;
    state.plan.workflowStage = QStringLiteral("execute");
    AgentRepairState::PlanStepRecord beginStep;
    beginStep.tool = QStringLiteral("repair.begin");
    beginStep.argumentsSha256 = QStringLiteral("sha-begin");
    AgentRepairState::PlanStepRecord writeStep;
    writeStep.tool = QStringLiteral("mods.setEnabled");
    writeStep.argumentsSha256 = QStringLiteral("sha-write");
    writeStep.verify = true;
    state.plan.steps = {beginStep, writeStep};

    AgentRepairState::ChangeRecord change;
    change.kind = QStringLiteral("resource_install");
    change.id = QStringLiteral("install-1");
    change.at = QStringLiteral("2026-12-02T08:05:00Z");
    state.changes = {change};

    AgentRepairState::WriteRecord write;
    write.tool = QStringLiteral("resources.install");
    write.paths = {QStringLiteral("mods/sodium-fabric-0.9.2+mc26.2.jar")};
    write.backupId = QStringLiteral("backup-res-1");
    write.at = QStringLiteral("2026-12-02T08:06:00Z");
    state.writes = {write};

    AgentRepairState::ResolvedProject resolved;
    resolved.fileName = QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar");
    resolved.versionNumber = QStringLiteral("0.9.4-beta.1");
    resolved.projectId = QStringLiteral("sodium");
    resolved.at = QStringLiteral("2026-12-02T08:07:00Z");
    state.resolvedProjects = {resolved};
    return state;
}

}  // namespace

void runAgentTaskStateTests() {
    // ---------------------------------------------------------------- v1 迁移
    {
        QTemporaryDir sandbox;
        check(sandbox.isValid(), "任务状态：临时目录可用");
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-v1");
        const QByteArray original =
            QJsonDocument(legacyV1(sessionId, QStringLiteral("tx-abc"))).toJson();
        writeBytes(store.pathFor(sessionId), original);

        AgentRepairState::State state;
        QString problem;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(store.load(sessionId, &state, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::Migrated,
              "v1 迁移：旧档读成 Migrated", problem);
        check(state.incidentId == QStringLiteral("incident-legacy1") &&
                  state.stage == QStringLiteral("diagnosing") &&
                  state.evidence.size() == 2 &&
                  state.requiredMilestone == QStringLiteral("main_menu"),
              "v1 迁移：incidentId、阶段、证据数、验证目标都搬过来了", state.incidentId);
        check(state.incidentReason ==
                  QString::fromLatin1(AgentRepairState::Reason::kLegacy),
              "v1 迁移：起因记 legacy", state.incidentReason);
        check(state.skill == QStringLiteral("crash-rescue"),
              "v1 迁移：模式取自 skill", state.skill);
        check(state.transactionId == QStringLiteral("tx-abc"),
              "v1 迁移：合法事务 id 照搬", state.transactionId);
        check(fileBytes(store.pathFor(sessionId)) == original,
              "v1 迁移：读的时候不回写，盘上文件字节没变");
    }

    // ---------------------------------------------------------------- v1 里的非法事务 id
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-v1-bad");
        writeBytes(store.pathFor(sessionId),
                   QJsonDocument(legacyV1(sessionId, QStringLiteral("loader-123"))).toJson());
        AgentRepairState::State state;
        check(store.load(sessionId, &state) &&
                  state.transactionId.isEmpty() && state.isValid(),
              "v1 迁移：loader-… 这类 id 不进事务字段", state.transactionId);
    }

    // ---------------------------------------------------------------- v2 往返
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-v2");
        const AgentRepairState::State state = sampleV2(sessionId);
        QString problem;
        check(store.save(sessionId, state, &problem), "v2 往返：能落盘", problem);
        const QByteArray first = fileBytes(store.pathFor(sessionId));

        AgentRepairState::State loaded;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(store.load(sessionId, &loaded, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::Loaded,
              "v2 往返：读成 Loaded", problem);
        check(loaded.incidentId == state.incidentId && loaded.instanceId == state.instanceId &&
                  loaded.skill == state.skill && loaded.stage == state.stage &&
                  loaded.incidentReason == state.incidentReason &&
                  loaded.incidentStartedAt == state.incidentStartedAt &&
                  loaded.crashKey == state.crashKey &&
                  loaded.crashAt == state.crashAt,
              "v2 往返：处置身份与起因一致");
        check(loaded.requiredMilestone == state.requiredMilestone &&
                  loaded.reachedMilestone == state.reachedMilestone &&
                  loaded.transactionId == state.transactionId,
              "v2 往返：验证目标与事务 id 一致");
        check(loaded.plan.sha256 == state.plan.sha256 && loaded.plan.goal == state.plan.goal &&
                  loaded.plan.approved && loaded.plan.approvedAt == state.plan.approvedAt &&
                  loaded.plan.executedSteps == 1 && loaded.plan.failedSteps == 0 &&
                  loaded.plan.workflowStage == QStringLiteral("execute") &&
                  loaded.plan.steps.size() == 2 &&
                  loaded.plan.steps.at(1).tool == QStringLiteral("mods.setEnabled") &&
                  loaded.plan.steps.at(1).verify &&
                  loaded.plan.steps.at(1).argumentsSha256 == QStringLiteral("sha-write"),
              "v2 往返：计划各字段一致");
        check(loaded.changes.size() == 1 &&
                  loaded.changes.at(0).id == QStringLiteral("install-1") &&
                  loaded.changes.at(0).kind == QStringLiteral("resource_install"),
              "v2 往返：撤销引用一致");
        check(loaded.evidence.size() == 1 &&
                  loaded.evidence.value(QStringLiteral("mods.list\n{}")).fingerprint ==
                      QStringLiteral("fp-9") &&
                  loaded.evidence.value(QStringLiteral("mods.list\n{}")).evidenceIds ==
                      QStringList{QStringLiteral("E7")},
              "v2 往返：证据表一致");
        check(loaded.writes.size() == 1 &&
                  loaded.writes.at(0).tool == QStringLiteral("resources.install") &&
                  loaded.writes.at(0).paths ==
                      QStringList{QStringLiteral("mods/sodium-fabric-0.9.2+mc26.2.jar")} &&
                  loaded.writes.at(0).direct() &&
                  loaded.writes.at(0).backupId == QStringLiteral("backup-res-1"),
              "★ v2 往返：写入流水一致（直写原实例的那一条）");
        check(loaded.resolvedProjects.size() == 1 &&
                  loaded.resolvedProjects.at(0).fileName ==
                      QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar") &&
                  loaded.resolvedProjects.at(0).mismatched(),
              "★ v2 往返：认领记录一致，文件名与版本号不一致判得出来");

        // 加密会话落盘：路径与文件名同证据摘要一样清掉，工具名、事务与时间留着。
        const AgentRepairState::State redacted = AgentRepairState::withoutEvidenceSummaries(state);
        check(redacted.writes.size() == 1 && redacted.writes.at(0).paths.isEmpty() &&
                  redacted.writes.at(0).tool == QStringLiteral("resources.install") &&
                  redacted.resolvedProjects.isEmpty() && redacted.plan.goal.isEmpty(),
              "★ 加密会话：写入流水的路径与认领记录不落盘");

        check(store.save(sessionId, state, &problem) &&
                  fileBytes(store.pathFor(sessionId)) == first,
              "v2 往返：连续保存两次字节相同");
    }

    // ---------------------------------------------------------------- 旧版程序按旧形状写回的 v2 文件
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-v2-flat");
        QJsonObject flat = legacyV1(sessionId, QStringLiteral("tx-flat"));
        flat.insert(QStringLiteral("schema"), 2);  // 版本号是新的，形状还是旧的
        writeBytes(store.pathFor(sessionId), QJsonDocument(flat).toJson());

        AgentRepairState::State state;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(store.load(sessionId, &state, nullptr, &result) &&
                  result == AgentRepairState::Store::LoadResult::Migrated &&
                  state.incidentId == QStringLiteral("incident-legacy1") &&
                  state.transactionId == QStringLiteral("tx-flat"),
              "旧形状的 v2：按迁移读，incidentId 不丢", state.incidentId);
    }

    // ---------------------------------------------------------------- 更新版本写的档：只读
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-v3");
        const QByteArray original =
            QJsonDocument(QJsonObject{{QStringLiteral("schema"), 3},
                                      {QStringLiteral("sessionId"), sessionId},
                                      {QStringLiteral("incident"),
                                       QJsonObject{{QStringLiteral("id"),
                                                    QStringLiteral("incident-new")}}},
                                      {QStringLiteral("futureField"), true}})
                .toJson();
        writeBytes(store.pathFor(sessionId), original);

        AgentRepairState::State state = sampleV2(sessionId);
        QString problem;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(!store.load(sessionId, &state, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::TooNew,
              "新版本档：读成 TooNew", problem);
        check(!state.isValid() && state.evidence.isEmpty(),
              "新版本档：内存里当作没有状态", state.incidentId);
        check(!store.save(sessionId, sampleV2(sessionId), &problem),
              "新版本档：本次运行内拒绝覆盖", problem);
        check(fileBytes(store.pathFor(sessionId)) == original,
              "新版本档：盘上字节没变");
    }

    // ---------------------------------------------------------------- 坏档隔离
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-corrupt");
        writeBytes(store.pathFor(sessionId), QByteArrayLiteral("{bad"));

        AgentRepairState::State state = sampleV2(sessionId);
        QString problem;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(!store.load(sessionId, &state, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::Corrupt,
              "坏档：读成 Corrupt", problem);
        check(!QFileInfo::exists(store.pathFor(sessionId)),
              "坏档：原文件改名走了");
        check(fileBytes(store.corruptPathFor(sessionId)) == QByteArrayLiteral("{bad"),
              "坏档：隔离档留着原来的字节",
              store.corruptPathFor(sessionId));

        // 第二次坏档只留最近一份。
        writeBytes(store.pathFor(sessionId), QByteArrayLiteral("{bad-again"));
        check(!store.load(sessionId, &state) &&
                  fileBytes(store.corruptPathFor(sessionId)) == QByteArrayLiteral("{bad-again"),
              "坏档：只留最近一份");

        QString removeProblem;
        check(store.remove(sessionId, &removeProblem) &&
                  !QFileInfo::exists(store.corruptPathFor(sessionId)) &&
                  !QFileInfo::exists(store.pathFor(sessionId)),
              "坏档：会话删除时连隔离档一起删", removeProblem);
    }

    // ---------------------------------------------------------------- 坏档隔离不成功时不覆盖
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        const QString sessionId = QStringLiteral("session-corrupt-blocked");
        const QByteArray original = QByteArrayLiteral("{bad-no-isolation");
        writeBytes(store.pathFor(sessionId), original);
        // 隔离位置故意做成一个非空目录：改名必然失败，原档只能留在原地。
        const QString corruptPath = store.corruptPathFor(sessionId);
        QDir().mkpath(corruptPath + QStringLiteral("/keep"));
        writeBytes(corruptPath + QStringLiteral("/keep/hold.txt"), QByteArrayLiteral("x"));

        AgentRepairState::State state;
        QString problem;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(!store.load(sessionId, &state, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::Corrupt,
              "坏档无法隔离：照样读成 Corrupt", problem);
        check(problem.contains(QStringLiteral("无法隔离")),
              "坏档无法隔离：说明写清没有隔离成功", problem);
        check(fileBytes(store.pathFor(sessionId)) == original,
              "坏档无法隔离：原坏档一个字节都没动");
        check(fileBytes(corruptPath + QStringLiteral("/keep/hold.txt")) == QByteArrayLiteral("x"),
              "坏档无法隔离：隔离位置那份没被动过");
        check(!store.save(sessionId, sampleV2(sessionId), &problem),
              "坏档无法隔离：本次运行内不覆盖它", problem);
        check(fileBytes(store.pathFor(sessionId)) == original,
              "坏档无法隔离：保存被拒之后原档仍是原来的字节");
    }

    // ---------------------------------------------------------------- 没读过就写：也不覆盖新版本档
    {
        QTemporaryDir sandbox;
        const QString sessionId = QStringLiteral("session-save-only");
        AgentRepairState::Store probe(sandbox.path());
        const QByteArray original =
            QJsonDocument(QJsonObject{{QStringLiteral("schema"), 3},
                                      {QStringLiteral("sessionId"), sessionId},
                                      {QStringLiteral("incident"),
                                       QJsonObject{{QStringLiteral("id"),
                                                    QStringLiteral("incident-new")}}},
                                      {QStringLiteral("futureField"), true}})
                .toJson();
        writeBytes(probe.pathFor(sessionId), original);

        // 新 Store，一次 load 都没做过：直接写不下去。
        AgentRepairState::Store store(sandbox.path());
        QString problem;
        check(!store.save(sessionId, sampleV2(sessionId), &problem),
              "没读过就写：盘上是更新版本的档，拒写", problem);
        check(fileBytes(store.pathFor(sessionId)) == original, "没读过就写：盘上字节没变");
    }

    // ---------------------------------------------------------------- 非法会话 id
    {
        QTemporaryDir sandbox;
        AgentRepairState::Store store(sandbox.path());
        AgentRepairState::State state;
        QString problem;
        AgentRepairState::Store::LoadResult result = AgentRepairState::Store::LoadResult::Missing;
        check(!store.load(QStringLiteral("../x"), &state, &problem, &result) &&
                  result == AgentRepairState::Store::LoadResult::BadId,
              "非法会话 id：读回 BadId", problem);
        check(!store.save(QStringLiteral("../x"), sampleV2(QStringLiteral("../x")), &problem),
              "非法会话 id：保存返回 false", problem);
        const QDir root(sandbox.path());
        const QString outside = root.absoluteFilePath(QStringLiteral("../x.state.json"));
        const QString outsideSessions =
            root.absoluteFilePath(QStringLiteral("../sessions/x.state.json"));
        check(!QFileInfo::exists(outside) && !QFileInfo::exists(outsideSessions) &&
                  !QFileInfo::exists(root.absoluteFilePath(QStringLiteral("x.state.json"))),
              "非法会话 id：临时目录外没有生成文件", outside);
    }

    // ---------------------------------------------------------------- 加密会话剥离
    {
        const AgentRepairState::State state = sampleV2(QStringLiteral("session-enc"));
        const AgentRepairState::State redacted = AgentRepairState::withoutEvidenceSummaries(state);
        check(redacted.plan.goal.isEmpty(),
              "加密剥离：计划目标不落原文", redacted.plan.goal);
        check(redacted.plan.sha256 == state.plan.sha256 &&
                  redacted.plan.steps.size() == state.plan.steps.size(),
              "加密剥离：计划的哈希与步骤照旧");
        check(!state.plan.goal.isEmpty(), "加密剥离：只在落盘那一份上去掉，内存里的不动");
    }

    // ---------------------------------------------------------------- 本处置的事务 → 工作区现查
    {
        QTemporaryDir txRoot;
        check(txRoot.isValid(), "事务现查：临时目录可用");
        AgentRepairTransactionStore transactions(txRoot.path());
        AgentRepairTransactionRecord record;
        record.id = AgentRepairTransactionStore::newId();
        record.instanceId = QStringLiteral("inst-1");
        record.workspaceId = QStringLiteral("ws-1");
        record.state = QStringLiteral("ready");
        QString problem;
        check(transactions.create(record, &problem), "事务现查：建一条活动事务", problem);

        AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-tx"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        state.transactionId = record.id;
        check(AgentRepairState::transactionWorkspace(state, transactions,
                                                     QStringLiteral("inst-1")) ==
                  QStringLiteral("ws-1"),
              "事务现查：活动事务的工作区查得到");
        check(AgentRepairState::transactionWorkspace(state, transactions,
                                                     QStringLiteral("inst-2"))
                  .isEmpty(),
              "事务现查：实例对不上就不算本处置的事务");

        transactions.updateState(record.id, QStringLiteral("committed"), QString(), &problem);
        check(AgentRepairState::transactionWorkspace(state, transactions,
                                                     QStringLiteral("inst-1"))
                  .isEmpty(),
              "事务现查：事务结束之后不再给工作区");

        state.transactionId.clear();
        check(AgentRepairState::transactionWorkspace(state, transactions,
                                                     QStringLiteral("inst-1"))
                  .isEmpty(),
              "事务现查：没有事务 id 时为空");
    }

    // ---------------------------------------------------------------- noteTransaction 只收 tx id
    {
        AgentExecutionController controller;
        controller.beginIncident();
        AgentRepairState::State state = AgentRepairState::fresh(
            QStringLiteral("session-note"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        state.transactionId = QStringLiteral("tx-keep");
        controller.setRepairState(QStringLiteral("session-note"), state,
                                  [] { return QString(); });

        controller.noteTransaction(QStringLiteral("ws-1"));
        check(controller.repairState().transactionId == QStringLiteral("tx-keep"),
              "noteTransaction：工作区 id 不进事务字段",
              controller.repairState().transactionId);
        controller.noteTransaction(QStringLiteral("loader-123"));
        check(controller.repairState().transactionId == QStringLiteral("tx-keep"),
              "noteTransaction：loader 记录 id 不进事务字段",
              controller.repairState().transactionId);
        controller.noteTransaction(QStringLiteral("tx-9"));
        check(controller.repairState().transactionId == QStringLiteral("tx-9"),
              "noteTransaction：tx- 开头的 id 照收",
              controller.repairState().transactionId);
    }

    // ---------------------------------------------------------------- 新处置沿用本会话的写入流水（#300）
    {
        AgentRepairState::State previous = AgentRepairState::fresh(
            QStringLiteral("session-carry"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        AgentRepairState::WriteRecord write;
        write.tool = QStringLiteral("resources.install");
        write.paths = {QStringLiteral("mods/sodium.jar")};
        previous.writes = {write};
        AgentRepairState::ResolvedProject resolved;
        resolved.fileName = QStringLiteral("[钠] sodium-fabric-0.9.1+mc26.2.jar");
        resolved.versionNumber = QStringLiteral("0.9.4-beta.1");
        previous.resolvedProjects = {resolved};

        AgentRepairState::State next = AgentRepairState::fresh(
            QStringLiteral("session-carry"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"),
            QString::fromLatin1(AgentRepairState::Reason::kNewCrash));
        AgentRepairState::carryOverSessionWrites(&next, previous);
        check(next.writes.size() == 1 && next.resolvedProjects.size() == 1 &&
                  next.incidentId != previous.incidentId && next.evidence.isEmpty(),
              "★ 新处置：同一会话内写入流水与认领记录照旧带着，证据与处置身份换新");

        AgentRepairState::State other = AgentRepairState::fresh(
            QStringLiteral("session-other"), QStringLiteral("inst-1"),
            QStringLiteral("crash-rescue"));
        AgentRepairState::carryOverSessionWrites(&other, previous);
        check(other.writes.isEmpty() && other.resolvedProjects.isEmpty(),
              "★ 新处置：换会话不沿用别的会话的写入流水");
    }
}
