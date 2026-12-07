/**
 * @file AgentSkillToolEngine.cpp
 * @brief `skill.load` 的 schema 与执行（见 .hpp）。
 */

#include "AgentSkillToolEngine.hpp"

#include "AgentSkillLibrary.hpp"

#include <QCoreApplication>
#include <QJsonObject>
#include <QStringList>

namespace {

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

QJsonObject idSchema() {
    QJsonObject schema{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("maxLength"), 64},
                       {QStringLiteral("description"),
                        QStringLiteral("Registered built-in skill id, exactly as listed in the "
                                       "Skills index.")}};
    const QStringList ids = AgentSkillLibrary::registeredIds();
    if (!ids.isEmpty()) {
        schema.insert(QStringLiteral("enum"), QJsonArray::fromStringList(ids));
    }
    return schema;
}

}  // namespace

QList<AgentToolSpec> AgentSkillToolEngine::specs() {
    return {AgentToolSpec{
        QStringLiteral("skill.load"),
        QCoreApplication::translate("AgentSkillToolEngine", "加载 skill 手册"),
        QStringLiteral(
            "Load one built-in skill playbook by id and return its full text. Call this before "
            "acting on a task the Skills index lists; skip ids the launcher already attached "
            "(they appear under an \"Attached skill:\" heading). Local read-only, no approval."),
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("id")}, {{QStringLiteral("id"), idSchema()}})}};
}

bool AgentSkillToolEngine::isSkillTool(const QString &internalName) {
    return internalName == QStringLiteral("skill.load");
}

QJsonArray AgentSkillToolEngine::schemas() const {
    QJsonArray result;
    for (const AgentToolSpec &item : specs()) {
        result.append(QJsonObject{
            {QStringLiteral("type"), QStringLiteral("function")},
            {QStringLiteral("function"),
             QJsonObject{{QStringLiteral("name"), AgentToolRegistry::wireName(item.name)},
                         {QStringLiteral("description"), item.description},
                         {QStringLiteral("parameters"), item.schema}}}});
    }
    return result;
}

bool AgentSkillToolEngine::handles(const QString &internalName) const {
    return isSkillTool(internalName);
}

void AgentSkillToolEngine::setSkillLoadState(const QStringList &loadedIds, bool compacted) {
    m_loadedSkills = loadedIds;
    m_compacted = compacted;
}

AgentToolResult AgentSkillToolEngine::errorResult(Agent::ErrorKind kind, const QString &message,
                                                  const QString &errorCode) {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    if (!errorCode.isEmpty()) result.data.insert(QStringLiteral("errorCode"), errorCode);
    return result;
}

AgentToolResult AgentSkillToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    if (!isSkillTool(internal)) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentSkillToolEngine", "未知工具。"),
                           QStringLiteral("unsupported_operation"));
    }
    const QString id = call.arguments.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentSkillToolEngine", "缺少 skill id。"),
                           QStringLiteral("invalid_arguments"));
    }
    const QStringList registered = AgentSkillLibrary::registeredIds();
    if (!registered.contains(id)) {
        return errorResult(
            Agent::ErrorKind::ToolError,
            QCoreApplication::translate("AgentSkillToolEngine", "没有这个 skill：%1。可用的：%2")
                .arg(id, registered.isEmpty()
                              ? QCoreApplication::translate("AgentSkillToolEngine", "（没有注册任何 skill）")
                              : registered.join(QStringLiteral(", "))),
            QStringLiteral("invalid_arguments"));
    }
    QString problem;
    const AgentSkillDoc doc = AgentSkillLibrary::load(id, &problem);
    if (!doc.ok()) {
        // 文件坏了是启动器安装问题：换参数也修不好，别让模型反复重试。
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentSkillToolEngine", "skill 不可用：%1").arg(problem),
                           QStringLiteral("unsupported_operation"));
    }
    AgentToolResult result;
    result.status = AgentToolResult::Status::Ok;
    if (!m_compacted && m_loadedSkills.contains(doc.id)) {
        // 这个对话里前面已经附上过或加载过：正文就在上文，再回一遍只是白花 token（#317 E5）。
        // 压缩之后不算：那段正文可能已经被摘要掉，模型需要真的一份来照着做。
        result.summary = QCoreApplication::translate(
            "AgentSkillToolEngine", "skill %1（v%2）在本对话前面已经附上或加载过，见上文，不再重复正文。")
                             .arg(doc.id)
                             .arg(doc.version);
        result.data = QJsonObject{{QStringLiteral("id"), doc.id},
                                  {QStringLiteral("version"), doc.version},
                                  {QStringLiteral("alreadyLoaded"), true}};
        return result;
    }
    result.summary = QCoreApplication::translate("AgentSkillToolEngine", "已加载 skill：%1（v%2）")
                         .arg(doc.id)
                         .arg(doc.version);
    result.data = QJsonObject{{QStringLiteral("id"), doc.id},
                              {QStringLiteral("version"), doc.version},
                              {QStringLiteral("text"), doc.text}};
    return result;
}

AgentToolResult AgentSkillToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    Q_UNUSED(approvalId);
    Q_UNUSED(approved);
    // 只读工具从不发审批卡；走到这里说明卡已经作废或来源不对。
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentSkillToolEngine", "审批请求已失效。"),
                       QStringLiteral("transaction_conflict"));
}
