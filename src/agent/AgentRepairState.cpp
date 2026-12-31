/**
 * @file AgentRepairState.cpp
 * @brief 处置状态的落盘与证据指纹（见 .hpp）。
 */

#include "AgentRepairState.hpp"

#include "AgentPaths.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

namespace {

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

bool writeAtomic(const QString &path, const QByteArray &bytes, QString *problem) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentRepairState", "写入失败：%1")
                           .arg(file.errorString());
        }
        return false;
    }
    return true;
}

/// 把一段文本按行喂进哈希（避免把整份清单拼成一个大字符串）。
void feed(QCryptographicHash *hash, const QString &line) {
    hash->addData(line.toUtf8());
    hash->addData("\n");
}

}  // namespace

namespace AgentRepairState {

QJsonObject Evidence::toJson() const {
    return QJsonObject{{QStringLiteral("key"), key},
                       {QStringLiteral("tool"), tool},
                       {QStringLiteral("fingerprint"), fingerprint},
                       {QStringLiteral("evidenceIds"), QJsonArray::fromStringList(evidenceIds)},
                       {QStringLiteral("summary"), summary},
                       {QStringLiteral("capturedAt"), capturedAt}};
}

Evidence Evidence::fromJson(const QJsonObject &object) {
    Evidence evidence;
    evidence.key = object.value(QStringLiteral("key")).toString();
    evidence.tool = object.value(QStringLiteral("tool")).toString();
    evidence.fingerprint = object.value(QStringLiteral("fingerprint")).toString();
    for (const QJsonValue &value : object.value(QStringLiteral("evidenceIds")).toArray()) {
        const QString id = value.toString();
        if (!id.isEmpty()) evidence.evidenceIds.append(id);
    }
    evidence.summary = object.value(QStringLiteral("summary")).toString();
    evidence.capturedAt = object.value(QStringLiteral("capturedAt")).toString();
    return evidence;
}

QJsonObject PlanStepRecord::toJson() const {
    return QJsonObject{{QStringLiteral("tool"), tool},
                       {QStringLiteral("verify"), verify},
                       {QStringLiteral("argumentsSha256"), argumentsSha256}};
}

PlanStepRecord PlanStepRecord::fromJson(const QJsonObject &object) {
    PlanStepRecord step;
    step.tool = object.value(QStringLiteral("tool")).toString();
    step.verify = object.value(QStringLiteral("verify")).toBool(false);
    step.argumentsSha256 = object.value(QStringLiteral("argumentsSha256")).toString();
    return step;
}

QJsonObject PlanRecord::toJson() const {
    QJsonArray array;
    for (const PlanStepRecord &step : steps) {
        array.append(step.toJson());
    }
    QJsonObject object{{QStringLiteral("sha256"), sha256},
                       {QStringLiteral("goal"), goal},
                       {QStringLiteral("steps"), array},
                       {QStringLiteral("approved"), approved},
                       {QStringLiteral("approvedAt"), approvedAt},
                       {QStringLiteral("executedSteps"), executedSteps},
                       {QStringLiteral("failedSteps"), failedSteps},
                       {QStringLiteral("workflowStage"), workflowStage}};
    if (!stepOutputs.isEmpty()) object.insert(QStringLiteral("stepOutputs"), stepOutputs);
    return object;
}

PlanRecord PlanRecord::fromJson(const QJsonObject &object) {
    PlanRecord plan;
    plan.sha256 = object.value(QStringLiteral("sha256")).toString();
    plan.goal = object.value(QStringLiteral("goal")).toString();
    for (const QJsonValue &value : object.value(QStringLiteral("steps")).toArray()) {
        plan.steps.append(PlanStepRecord::fromJson(value.toObject()));
    }
    plan.approved = object.value(QStringLiteral("approved")).toBool(false);
    plan.approvedAt = object.value(QStringLiteral("approvedAt")).toString();
    plan.executedSteps = object.value(QStringLiteral("executedSteps")).toInt(0);
    plan.failedSteps = object.value(QStringLiteral("failedSteps")).toInt(0);
    plan.workflowStage = object.value(QStringLiteral("workflowStage")).toString();
    plan.stepOutputs = object.value(QStringLiteral("stepOutputs")).toObject();
    return plan;
}

QJsonObject ChangeRecord::toJson() const {
    return QJsonObject{{QStringLiteral("kind"), kind},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("at"), at}};
}

ChangeRecord ChangeRecord::fromJson(const QJsonObject &object) {
    ChangeRecord change;
    change.kind = object.value(QStringLiteral("kind")).toString();
    change.id = object.value(QStringLiteral("id")).toString();
    change.at = object.value(QStringLiteral("at")).toString();
    return change;
}

QJsonObject WriteRecord::toJson() const {
    return QJsonObject{{QStringLiteral("tool"), tool},
                       {QStringLiteral("paths"), QJsonArray::fromStringList(paths)},
                       {QStringLiteral("transactionId"), transactionId},
                       {QStringLiteral("workspaceId"), workspaceId},
                       {QStringLiteral("backupId"), backupId},
                       {QStringLiteral("at"), at}};
}

WriteRecord WriteRecord::fromJson(const QJsonObject &object) {
    WriteRecord record;
    record.tool = object.value(QStringLiteral("tool")).toString();
    for (const QJsonValue &value : object.value(QStringLiteral("paths")).toArray()) {
        const QString path = value.toString();
        if (!path.isEmpty()) record.paths.append(path);
    }
    record.transactionId = object.value(QStringLiteral("transactionId")).toString();
    record.workspaceId = object.value(QStringLiteral("workspaceId")).toString();
    record.backupId = object.value(QStringLiteral("backupId")).toString();
    record.at = object.value(QStringLiteral("at")).toString();
    return record;
}

bool ResolvedProject::mismatched() const {
    if (fileName.isEmpty() || versionNumber.isEmpty()) return false;
    return !fileName.contains(versionNumber, Qt::CaseInsensitive);
}

QJsonObject ResolvedProject::toJson() const {
    return QJsonObject{{QStringLiteral("fileName"), fileName},
                       {QStringLiteral("versionNumber"), versionNumber},
                       {QStringLiteral("projectId"), projectId},
                       {QStringLiteral("at"), at}};
}

ResolvedProject ResolvedProject::fromJson(const QJsonObject &object) {
    ResolvedProject record;
    record.fileName = object.value(QStringLiteral("fileName")).toString();
    record.versionNumber = object.value(QStringLiteral("versionNumber")).toString();
    record.projectId = object.value(QStringLiteral("projectId")).toString();
    record.at = object.value(QStringLiteral("at")).toString();
    return record;
}

QJsonObject State::toJson() const {
    QJsonArray evidenceArray;
    QStringList keys = evidence.keys();
    keys.sort();  // 稳定输出：同一份状态两次写盘的字节一致，便于比对与测试
    for (const QString &key : std::as_const(keys)) {
        evidenceArray.append(evidence.value(key).toJson());
    }
    QJsonArray changeArray;
    for (const ChangeRecord &change : changes) {
        changeArray.append(change.toJson());
    }
    QJsonArray writeArray;
    for (const WriteRecord &write : writes) {
        writeArray.append(write.toJson());
    }
    QJsonArray resolvedArray;
    for (const ResolvedProject &resolved : resolvedProjects) {
        resolvedArray.append(resolved.toJson());
    }
    // 没有活动事务 / 没有计划时写 null，不写空对象：空对象读回来分不清"没有"和"有但为空"。
    const QJsonValue transactionValue =
        transactionId.isEmpty() ? QJsonValue(QJsonValue::Null)
                                : QJsonValue(QJsonObject{{QStringLiteral("id"), transactionId}});
    const QJsonValue planValue =
        plan.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(plan.toJson());
    QJsonObject incidentObject{{QStringLiteral("id"), incidentId},
                               {QStringLiteral("reason"), incidentReason},
                               {QStringLiteral("startedAt"), incidentStartedAt},
                               {QStringLiteral("mode"), skill},
                               {QStringLiteral("crashKey"), crashKey}};
    if (!crashAt.isEmpty()) incidentObject.insert(QStringLiteral("crashAt"), crashAt);
    return QJsonObject{
        {QStringLiteral("schema"), kSchema},
        {QStringLiteral("sessionId"), sessionId},
        {QStringLiteral("instanceId"), instanceId},
        {QStringLiteral("incident"), incidentObject},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("diagnosis"), diagnosis},
        {QStringLiteral("verification"),
         QJsonObject{{QStringLiteral("required"), requiredMilestone},
                     {QStringLiteral("reached"), reachedMilestone}}},
        {QStringLiteral("evidence"), evidenceArray},
        {QStringLiteral("transaction"), transactionValue},
        {QStringLiteral("plan"), planValue},
        {QStringLiteral("changes"), changeArray},
        {QStringLiteral("writes"), writeArray},
        {QStringLiteral("resolvedProjects"), resolvedArray},
        {QStringLiteral("loadedSkills"), QJsonArray::fromStringList(loadedSkills)}};
}

State State::fromJson(const QJsonObject &object) {
    // 同时认两种形状：schema 2 的嵌套形状，和 schema 1 的扁平形状（含旧版程序打开过 schema 2
    // 文件后按旧形状写回的那种）。按内容判断，不只看 `schema` 字段。
    State state;
    state.schema = kSchema;
    state.sessionId = object.value(QStringLiteral("sessionId")).toString();
    state.instanceId = object.value(QStringLiteral("instanceId")).toString();
    state.stage = object.value(QStringLiteral("stage")).toString();
    state.diagnosis = object.value(QStringLiteral("diagnosis")).toObject();

    const QJsonValue incident = object.value(QStringLiteral("incident"));
    if (incident.isObject()) {
        const QJsonObject nested = incident.toObject();
        state.incidentId = nested.value(QStringLiteral("id")).toString();
        state.incidentReason = nested.value(QStringLiteral("reason")).toString();
        state.incidentStartedAt = nested.value(QStringLiteral("startedAt")).toString();
        state.skill = nested.value(QStringLiteral("mode")).toString();
        state.crashKey = nested.value(QStringLiteral("crashKey")).toString();
        state.crashAt = nested.value(QStringLiteral("crashAt")).toString();
    } else {
        // schema 1 迁移：起因记 "legacy"，开始时间留空（旧档没记），`mode` 取 `skill`。
        state.incidentId = object.value(QStringLiteral("incidentId")).toString();
        state.incidentReason = QString::fromLatin1(Reason::kLegacy);
        state.skill = object.value(QStringLiteral("skill")).toString();
    }

    const QJsonValue verification = object.value(QStringLiteral("verification"));
    if (verification.isObject()) {
        state.requiredMilestone =
            verification.toObject().value(QStringLiteral("required")).toString();
        state.reachedMilestone =
            verification.toObject().value(QStringLiteral("reached")).toString();
    } else {
        state.requiredMilestone = object.value(QStringLiteral("requiredMilestone")).toString();
        state.reachedMilestone = object.value(QStringLiteral("reachedMilestone")).toString();
    }

    // 事务 id 只引用 `AgentRepairTransaction`：过不了 `validId()` 的（`loader-…`、工作区 id）
    // 一律丢弃，不当成事务。工作区 id 不在这一层存副本。
    const QJsonValue transaction = object.value(QStringLiteral("transaction"));
    const QString recordedId = transaction.isObject()
                                   ? transaction.toObject().value(QStringLiteral("id")).toString()
                                   : object.value(QStringLiteral("transactionId")).toString();
    if (AgentRepairTransactionStore::validId(recordedId)) state.transactionId = recordedId;

    const QJsonValue plan = object.value(QStringLiteral("plan"));
    if (plan.isObject()) state.plan = PlanRecord::fromJson(plan.toObject());
    for (const QJsonValue &value : object.value(QStringLiteral("changes")).toArray()) {
        const ChangeRecord change = ChangeRecord::fromJson(value.toObject());
        if (!change.kind.isEmpty() || !change.id.isEmpty()) state.changes.append(change);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("writes")).toArray()) {
        const WriteRecord write = WriteRecord::fromJson(value.toObject());
        if (!write.tool.isEmpty()) state.writes.append(write);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("resolvedProjects")).toArray()) {
        const ResolvedProject resolved = ResolvedProject::fromJson(value.toObject());
        if (!resolved.fileName.isEmpty()) state.resolvedProjects.append(resolved);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("loadedSkills")).toArray()) {
        const QString id = value.toString();
        if (!id.isEmpty() && !state.loadedSkills.contains(id)) state.loadedSkills.append(id);
    }
    for (const QJsonValue &value : object.value(QStringLiteral("evidence")).toArray()) {
        const Evidence evidence = Evidence::fromJson(value.toObject());
        if (!evidence.key.isEmpty()) state.evidence.insert(evidence.key, evidence);
    }
    return state;
}

Store::Store(const QString &root)
    : m_root(root.isEmpty() ? AgentPaths::dataDir() : QDir::cleanPath(root)) {}

void Store::setRoot(const QString &root) {
    m_root = root.isEmpty() ? AgentPaths::dataDir() : QDir::cleanPath(root);
}

QString Store::pathFor(const QString &sessionId) const {
    if (sessionId.isEmpty() || sessionId.size() > 64) return QString();
    for (const QChar ch : sessionId) {
        const bool safe = ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_');
        if (!safe) return QString();
    }
    return m_root + QStringLiteral("/sessions/") + sessionId + QStringLiteral(".state.json");
}

QString Store::corruptPathFor(const QString &sessionId) const {
    const QString path = pathFor(sessionId);
    return path.isEmpty() ? QString() : path + QStringLiteral(".corrupt");
}

bool Store::load(const QString &sessionId, State *state, QString *problem, LoadResult *result) {
    const auto report = [result](LoadResult value) {
        if (result != nullptr) *result = value;
    };
    const QString path = pathFor(sessionId);
    if (path.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentRepairState", "会话 id 不合法。");
        }
        report(LoadResult::BadId);
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        // 没有状态文件不是错误：第一次处置本来就没有。
        if (state != nullptr) *state = State{};
        report(LoadResult::Missing);
        return false;
    }
    const QByteArray bytes = file.readAll();
    file.close();  // Windows 上先关掉才能改名
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        // 坏档隔离：改名留一份现场给排查，只留最近一份；下一次保存写的是新档案。
        // 读的时候不回写，也不在这里补一份空档。
        const QString corruptPath = corruptPathFor(sessionId);
        QFile::remove(corruptPath);
        if (!QFile::rename(path, corruptPath)) {
            // 改名失败（隔离位置是个非空目录之类）：原档一个字节都不动，本次运行内也不覆盖它，
            // 免得下一次保存把唯一一份现场冲掉。
            m_readOnly.insert(sessionId);
            if (problem != nullptr) {
                *problem = QCoreApplication::translate(
                               "AgentRepairState", "状态文件损坏且无法隔离，本次运行内不覆盖：%1")
                               .arg(path);
            }
        } else if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentRepairState", "状态文件损坏，已隔离：%1")
                           .arg(corruptPath);
        }
        if (state != nullptr) *state = State{};
        report(LoadResult::Corrupt);
        return false;
    }
    const QJsonObject object = document.object();
    if (object.value(QStringLiteral("schema")).toInt(kSchema) > kSchema) {
        // 更新的版本写的：内存里当作没有状态，这个会话本次运行内一律不覆盖该文件
        //（做法同 `AgentSessionStore`「会话版本过新，不覆盖原文件」）。
        m_readOnly.insert(sessionId);
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                           "AgentRepairState", "状态文件来自更新的版本，本次运行内不覆盖：%1")
                           .arg(path);
        }
        if (state != nullptr) *state = State{};
        report(LoadResult::TooNew);
        return false;
    }
    if (state != nullptr) *state = State::fromJson(object);
    report(object.value(QStringLiteral("incident")).isObject() ? LoadResult::Loaded
                                                              : LoadResult::Migrated);
    return true;
}

bool Store::save(const QString &sessionId, const State &state, QString *problem) {
    const QString path = pathFor(sessionId);
    if (path.isEmpty()) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentRepairState", "会话 id 不合法。");
        }
        return false;
    }
    if (!m_readOnly.contains(sessionId) && QFileInfo::exists(path)) {
        // 没读过就写：盘上那份可能是更新的版本写的，先看版本号再决定要不要覆盖。
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
            if (document.isObject() &&
                document.object().value(QStringLiteral("schema")).toInt(kSchema) > kSchema) {
                m_readOnly.insert(sessionId);
            }
        }
    }
    if (m_readOnly.contains(sessionId)) {
        if (problem != nullptr) {
            *problem = QCoreApplication::translate(
                           "AgentRepairState", "状态文件来自更新的版本，本次运行内不覆盖：%1")
                           .arg(path);
        }
        return false;
    }
    return writeAtomic(path,
                       QJsonDocument(state.toJson()).toJson(QJsonDocument::Indented), problem);
}

bool Store::remove(const QString &sessionId, QString *problem) {
    m_readOnly.remove(sessionId);
    const QString path = pathFor(sessionId);
    // 路径拿不到 = 文件名不合法，本来就不可能有这个文件，按"没有可删的"处理。
    if (path.isEmpty()) return true;
    for (const QString &target : {path, corruptPathFor(sessionId)}) {
        if (!QFileInfo::exists(target)) continue;
        if (QFile::remove(target)) continue;
        if (problem != nullptr) {
            *problem = QCoreApplication::translate("AgentRepairState", "处置状态删除失败：%1")
                           .arg(target);
        }
        return false;
    }
    return true;
}

bool Store::reset(const QString &sessionId, State *state, QString *problem) {
    State current;
    QString ignored;
    load(sessionId, &current, &ignored);
    State next = fresh(sessionId, current.instanceId, current.skill);
    if (state != nullptr) *state = next;
    return save(sessionId, next, problem);
}

State fresh(const QString &sessionId, const QString &instanceId, const QString &skill,
            const QString &reason) {
    State state;
    state.sessionId = sessionId;
    state.incidentId = QStringLiteral("incident-") +
                       QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    state.incidentReason = reason;
    state.incidentStartedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    state.instanceId = instanceId;
    state.skill = skill;
    state.stage = QStringLiteral("collecting");
    return state;
}

State stateForSession(const State &loaded, const QString &sessionId, const QString &instanceId,
                      const QString &skill) {
    // 归属对不上（换了实例）就不沿用：那是另一次事故的账。
    const bool sameIncident =
        loaded.isValid() &&
        (loaded.instanceId.isEmpty() || instanceId.isEmpty() || loaded.instanceId == instanceId);
    if (sameIncident) return loaded;
    // 没有状态文件、读坏了、或者换过实例：用 fresh() 覆盖内存状态，别把上个会话的证据带过来。
    return fresh(sessionId, instanceId, skill);
}

void carryOverSessionWrites(State *next, const State &previous) {
    if (next == nullptr) return;
    if (previous.sessionId.isEmpty() || next->sessionId.isEmpty() ||
        previous.sessionId != next->sessionId) {
        return;
    }
    next->writes = previous.writes;
    next->resolvedProjects = previous.resolvedProjects;
    // 已加载的 skill 也是「这个会话已经教过模型什么」：换一次事故不清，自动附上才继续去重。
    next->loadedSkills = previous.loadedSkills;
}

bool hasResumeProgress(const State &state) {
    // 只看"有没有采到东西"。阶段（`stage`）只用来写说明文字，不参与判断：写状态的是执行器，
    // 阶段停在 `completed` 也可能是会话结束前最后一刻没落盘，用它当"已收尾"会漏掉真的要接着做的事。
    return state.isValid() && !state.evidence.isEmpty();
}

QString transactionWorkspace(const State &state, const AgentRepairTransactionStore &store,
                             const QString &instanceId) {
    // 工作区 id 不在状态里存副本：事务被自动回滚、启动恢复或在别处结束时，副本会过期。
    if (!AgentRepairTransactionStore::validId(state.transactionId)) return QString();
    AgentRepairTransactionRecord record;
    if (!store.load(state.transactionId, &record) || !record.active()) return QString();
    if (record.instanceId != instanceId) return QString();
    return record.workspaceId;
}

QString resumeBriefing(const State &state, const QString &transactionId,
                       const QString &workspaceId) {
    if (!hasResumeProgress(state)) return QString();
    // 固定英文、不走翻译：这段只发给模型（`user.modelContext`），不进用户气泡。
    QStringList lines;
    lines.append(QStringLiteral("Launcher note, not a user message: the previous incident in this "
                                "session is not closed yet. Known state:"));
    if (!state.stage.isEmpty()) lines.append(QStringLiteral("- stage: %1").arg(state.stage));
    const QString signature = state.diagnosis.value(QStringLiteral("signature")).toString();
    if (!signature.isEmpty()) {
        lines.append(QStringLiteral("- symptom: %1").arg(signature.left(160)));
    }
    QStringList tools;
    for (const Evidence &evidence : state.evidence) {
        if (evidence.tool.isEmpty() || tools.contains(evidence.tool)) continue;
        tools.append(evidence.tool);
    }
    if (!tools.isEmpty()) {
        lines.append(QStringLiteral("- evidence already collected (reuse it, do not collect it "
                                    "again): %1")
                         .arg(tools.join(QStringLiteral(", "))));
    }
    if (!transactionId.isEmpty()) {
        lines.append(QStringLiteral("- open transaction: %1").arg(transactionId));
    }
    if (!workspaceId.isEmpty()) {
        lines.append(QStringLiteral("- transaction workspace: %1").arg(workspaceId));
    }
    if (!state.requiredMilestone.isEmpty()) {
        lines.append(QStringLiteral("- verification target: %1 (reached: %2)")
                         .arg(state.requiredMilestone,
                              state.reachedMilestone.isEmpty()
                                  ? QStringLiteral("not yet")
                                  : state.reachedMilestone));
    }
    lines.append(QStringLiteral("Continue from there."));
    return lines.join(QLatin1Char('\n'));
}

void attachResumeNotice(Agent::Message *message, const State &state, const QString &transactionId,
                        const QString &workspaceId) {
    if (message == nullptr) return;
    const QString briefing = resumeBriefing(state, transactionId, workspaceId);
    if (briefing.isEmpty()) return;
    message->modelContext = message->modelContext.isEmpty()
                                ? briefing
                                : message->modelContext + QStringLiteral("\n\n") + briefing;
}

State withoutEvidenceSummaries(const State &state) {
    State copy = state;
    for (auto it = copy.evidence.begin(); it != copy.evidence.end(); ++it) {
        it->summary.clear();
    }
    // 计划的目标文字也可能带模组名与路径，一起清掉；参数本来就只存哈希，不受影响。
    copy.plan.goal.clear();
    // 写入流水与认领记录里的文件名同样带模组名与路径：加密会话落盘时只留工具名、事务与时间。
    for (WriteRecord &write : copy.writes) write.paths.clear();
    copy.resolvedProjects.clear();
    return copy;
}

QString fingerprintOfInstance(const QString &versionDir, const QString &jsonPath) {
    if (versionDir.isEmpty()) return QString();
    QDir dir(versionDir);
    if (!dir.exists()) return QString();

    // 每次都现扫一遍：300 个模组 + 600 个配置文件的实例实测中位数 6–10 ms（2026-12-01，见
    // docs/dev/PERFORMANCE.md「智能体现场指纹」）。之前按目录修改时间缓存过一层，两个缺陷都成立：
    // Windows 时间戳按系统时钟刻度（约 15.6 ms）更新，同一刻度里写两个文件不改变目录时间，
    // 缓存就漏掉了后写的那个；原地改写已有文件（记事本、VS Code 保存、模组 jar 覆盖）也不改
    // 目录时间，漏得更彻底。用一层会漏改动的缓存换这几个毫秒，不值得。

    QCryptographicHash hash(QCryptographicHash::Sha256);

    // 版本 json：内容一改（换加载器、改 java 参数）证据就可能失效。
    QFile json(jsonPath);
    if (json.open(QIODevice::ReadOnly)) {
        feed(&hash, QStringLiteral("json:%1").arg(sha256Hex(json.readAll()).left(16)));
    } else {
        feed(&hash, QStringLiteral("json:missing"));
    }

    // 模组清单：文件名 + 大小 + 修改时间。不算内容哈希（几十个 JAR 太大），
    // 换文件必然改名或改时间，够用。
    const QDir mods(dir.filePath(QStringLiteral("mods")));
    const QFileInfoList modFiles =
        mods.exists() ? mods.entryInfoList({QStringLiteral("*.jar"), QStringLiteral("*.jar.disabled")},
                                           QDir::Files, QDir::Name)
                      : QFileInfoList{};
    feed(&hash, QStringLiteral("mods:%1").arg(modFiles.size()));
    for (const QFileInfo &file : modFiles) {
        feed(&hash, QStringLiteral("%1|%2|%3")
                        .arg(file.fileName())
                        .arg(file.size())
                        .arg(file.lastModified().toMSecsSinceEpoch()));
    }

    // 日志尾：一次新的启动会把它撑大或改时间。
    const QFileInfo log(dir.filePath(QStringLiteral("logs/latest.log")));
    feed(&hash, log.exists() ? QStringLiteral("log:%1|%2")
                                   .arg(log.size())
                                   .arg(log.lastModified().toMSecsSinceEpoch())
                             : QStringLiteral("log:missing"));

    // 崩溃报告：新出一份 = 又崩了一次。
    const QDir crashes(dir.filePath(QStringLiteral("crash-reports")));
    const QFileInfoList reports =
        crashes.exists() ? crashes.entryInfoList(QDir::Files, QDir::Time) : QFileInfoList{};
    feed(&hash, QStringLiteral("crash:%1").arg(qMin(5, int(reports.size()))));
    for (int i = 0; i < reports.size() && i < 5; ++i) {
        feed(&hash, QStringLiteral("%1|%2")
                        .arg(reports.at(i).fileName())
                        .arg(reports.at(i).size()));
    }

    // 配置目录只取顶层文件的修改时间：改完 config 再诊断是常见操作。
    const QDir config(dir.filePath(QStringLiteral("config")));
    const QFileInfoList configs =
        config.exists() ? config.entryInfoList(QDir::Files, QDir::Name) : QFileInfoList{};
    feed(&hash, QStringLiteral("config:%1").arg(configs.size()));
    for (const QFileInfo &file : configs) {
        feed(&hash, QStringLiteral("%1|%2").arg(file.fileName()).arg(file.lastModified().toMSecsSinceEpoch()));
    }

    return QString::fromLatin1(hash.result().toHex());
}

bool isCollectTool(const QString &internalName) {
    static const QStringList tools{
        QStringLiteral("diagnostics.crashSnapshot"),
        QStringLiteral("diagnostics.startup"),
        QStringLiteral("diagnostics.crash"),
        QStringLiteral("instance.context"),
        QStringLiteral("instance.integrity"),
        QStringLiteral("mods.list"),
        QStringLiteral("mods.analyzeCompatibility"),
        QStringLiteral("loader.inspect"),
        QStringLiteral("java.list"),
    };
    return tools.contains(internalName);
}

QString milestoneForFault(const QString &faultType, const QString &stage) {
    // 判据是"这次失败在哪个阶段显形"，不是模组叫什么名字。
    // 目标只取 `instance.testLaunch` 能观测的档位：资源加载完成 / 持续运行 / 渲染就绪都观测不到，
    // 这几类统一降到 `world_loaded` —— 宁可多跑一段进世界，也不拿一个永远达不到的目标卡住验证。
    Q_UNUSED(stage);
    if (faultType == QStringLiteral("world_crash") ||
        faultType == QStringLiteral("resource_pack") ||
        faultType == QStringLiteral("resource_load") ||
        faultType == QStringLiteral("random_crash") ||
        faultType == QStringLiteral("sustained") ||
        faultType == QStringLiteral("graphics") ||
        faultType == QStringLiteral("native_render")) {
        return QStringLiteral("world_loaded");
    }
    // 依赖 / 加载器 / 初始化阶段 / Java / 内存 / 启动阶段的问题，到主菜单就能显形。
    return QStringLiteral("main_menu");
}

QString faultTypeOf(const QJsonObject &diagnosis) {
    const QString explicitType = diagnosis.value(QStringLiteral("type")).toString();
    if (!explicitType.isEmpty()) return explicitType;
    const QString stage = diagnosis.value(QStringLiteral("stage")).toString();
    const QString phase = diagnosis.value(QStringLiteral("phase")).toString();
    const QJsonArray rules = diagnosis.value(QStringLiteral("matchedRules")).toArray();
    for (const QJsonValue &value : rules) {
        const QString rule = value.toString().toUpper();
        if (rule.contains(QStringLiteral("FABRIC_MOD_RESOLUTION"))) {
            return QStringLiteral("fabric_mod_resolution");
        }
        if (rule.contains(QStringLiteral("MISSING_DEPENDENCY"))) {
            return QStringLiteral("missing_dependency");
        }
        if (rule.contains(QStringLiteral("MEMORY")) || rule.contains(QStringLiteral("OOM"))) {
            return QStringLiteral("memory");
        }
        if (rule.contains(QStringLiteral("JAVA"))) return QStringLiteral("java_version");
        if (rule.contains(QStringLiteral("GRAPHICS")) || rule.contains(QStringLiteral("NATIVE"))) {
            return QStringLiteral("graphics");
        }
        if (rule.contains(QStringLiteral("WORLD_LOAD")) ||
            rule.contains(QStringLiteral("WORLD_LOCK")) ||
            rule.contains(QStringLiteral("DATAPACK_LOAD")) ||
            rule.contains(QStringLiteral("ENTITY_TICK"))) {
            return QStringLiteral("world_crash");
        }
    }
    if (phase == QStringLiteral("world_load") || stage == QStringLiteral("world_load")) {
        return QStringLiteral("world_crash");
    }
    if (!stage.isEmpty()) return stage;
    return phase;
}

}  // namespace AgentRepairState
