/**
 * @file AgentToolRegistry.cpp
 * @brief 工具 schema 与参数校验（见 .hpp）。
 */

#include "AgentTool.hpp"

#include "AgentCommandTools.hpp"
#include "AgentLauncherTools.hpp"
#include "AgentModToolEngine.hpp"
#include "AgentPlayToolEngine.hpp"
#include "AgentSkillToolEngine.hpp"
#include "AgentTestLaunchToolEngine.hpp"
#include "AgentRepairToolEngine.hpp"
#include "AgentWebTools.hpp"
#include "AgentWorkflowEngine.hpp"

#include <QCoreApplication>
#include <QJsonValue>
#include <QStringList>

namespace {
QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

bool validateValue(const QJsonValue &schemaValue, const QJsonValue &value, const QString &path,
                   QString *problem) {
    const QJsonObject schema = schemaValue.toObject();
    const QString type = schema.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("string")) {
        if (!value.isString()) {
            if (problem != nullptr) *problem = QStringLiteral("%1 must be a string.").arg(path);
            return false;
        }
        const QString text = value.toString();
        // 超长/过短都带上实际值与上限：只说「超了」模型只能猜要缩到多少（12-09 那一发
        // 就是这么撞的：本地校验拒了，报错里却没有数字）。
        const int maxLength = schema.value(QStringLiteral("maxLength")).toInt(-1);
        if (maxLength >= 0 && text.size() > maxLength) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 exceeds maxLength (%2 > %3).")
                               .arg(path)
                               .arg(text.size())
                               .arg(maxLength);
            }
            return false;
        }
        const int minLength = schema.value(QStringLiteral("minLength")).toInt(-1);
        if (minLength >= 0 && text.size() < minLength) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 is shorter than minLength (%2 < %3).")
                               .arg(path)
                               .arg(text.size())
                               .arg(minLength);
            }
            return false;
        }
    } else if (type == QStringLiteral("integer") || type == QStringLiteral("number")) {
        if (!value.isDouble()) {
            if (problem != nullptr) *problem = QStringLiteral("%1 must be a number.").arg(path);
            return false;
        }
        if (type == QStringLiteral("integer") && value.toDouble() != double(value.toInt())) {
            if (problem != nullptr) *problem = QStringLiteral("%1 must be an integer.").arg(path);
            return false;
        }
        const int maximum = schema.value(QStringLiteral("maximum")).toInt(-1);
        if (maximum >= 0 && value.toDouble() > maximum) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 exceeds maximum (%2 > %3).")
                               .arg(path)
                               .arg(value.toDouble(), 0, 'g', 12)
                               .arg(maximum);
            }
            return false;
        }
        const bool hasMinimum = schema.contains(QStringLiteral("minimum"));
        if (hasMinimum && value.toDouble() < schema.value(QStringLiteral("minimum")).toDouble()) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 is below minimum (%2 < %3).")
                               .arg(path)
                               .arg(value.toDouble(), 0, 'g', 12)
                               .arg(schema.value(QStringLiteral("minimum")).toDouble(), 0, 'g', 12);
            }
            return false;
        }
    } else if (type == QStringLiteral("array")) {
        if (!value.isArray()) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 must be an array.").arg(path);
                // 模型常把计划/清单序列化成一个加引号的 JSON 字符串：这一句直接说清怎么改。
                if (value.isString()) {
                    *problem += QStringLiteral(
                        " Pass a JSON array, not a JSON-encoded string.");
                }
            }
            return false;
        }
        const QJsonArray array = value.toArray();
        const int maxItems = schema.value(QStringLiteral("maxItems")).toInt(-1);
        if (maxItems >= 0 && array.size() > maxItems) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 allows at most %2 items, got %3.")
                               .arg(path)
                               .arg(maxItems)
                               .arg(array.size());
            }
            return false;
        }
        const int minItems = schema.value(QStringLiteral("minItems")).toInt(-1);
        if (minItems >= 0 && array.size() < minItems) {
            if (problem != nullptr) {
                *problem = QStringLiteral("%1 needs at least %2 items, got %3.")
                               .arg(path)
                               .arg(minItems)
                               .arg(array.size());
            }
            return false;
        }
        const QJsonObject items = schema.value(QStringLiteral("items")).toObject();
        if (!items.isEmpty()) {
            for (int i = 0; i < array.size(); ++i) {
                if (!validateValue(items, array.at(i),
                                   path + QStringLiteral("[%1]").arg(i), problem)) {
                    return false;
                }
            }
        }
    } else if (type == QStringLiteral("object")) {
        if (!value.isObject()) {
            if (problem != nullptr) *problem = QStringLiteral("%1 must be an object.").arg(path);
            return false;
        }
        const QJsonObject object = value.toObject();
        const QJsonObject properties = schema.value(QStringLiteral("properties")).toObject();
        for (const QJsonValue &required : schema.value(QStringLiteral("required")).toArray()) {
            if (!object.contains(required.toString())) {
                if (problem != nullptr) {
                    *problem = QStringLiteral("%1 is missing required field %2.")
                                   .arg(path, required.toString());
                }
                return false;
            }
        }
        const bool allowAdditional = schema.value(QStringLiteral("additionalProperties")).toBool(true);
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (!properties.contains(it.key())) {
                if (!allowAdditional) {
                    if (problem != nullptr) {
                        // 列出这个对象收哪些字段：只说"不认这个"模型只能猜，来回撞同一面墙。
                        QStringList allowed = properties.keys();
                        allowed.sort();
                        *problem = QStringLiteral("%1 contains unknown field %2 (this tool does not accept it). Allowed fields: %3.")
                                       .arg(path, it.key(), allowed.join(QStringLiteral(", ")));
                    }
                    return false;
                }
                continue;
            }
            if (!validateValue(properties.value(it.key()), it.value(), path + QLatin1Char('.') + it.key(),
                               problem)) {
                return false;
            }
        }
    }
    const QJsonArray allowed = schema.value(QStringLiteral("enum")).toArray();
    if (!allowed.isEmpty()) {
        bool found = false;
        for (const QJsonValue &candidate : allowed) {
            if (candidate == value) found = true;
        }
        if (!found) {
            if (problem != nullptr) {
                QStringList names;
                for (const QJsonValue &candidate : allowed) names.append(candidate.toVariant().toString());
                *problem = QStringLiteral("%1 must be one of: %2.")
                               .arg(path, names.join(QStringLiteral(", ")));
            }
            return false;
        }
    }
    return true;
}
}  // namespace

QString AgentToolRegistry::riskKey(AgentRisk risk) {
    switch (risk) {
    case AgentRisk::ReadOnly: return QStringLiteral("read-only");
    case AgentRisk::NetworkRead: return QStringLiteral("network-read");
    case AgentRisk::Write: return QStringLiteral("write");
    case AgentRisk::Destructive: return QStringLiteral("destructive");
    case AgentRisk::Command: return QStringLiteral("command");
    case AgentRisk::ExternalMcp: return QStringLiteral("external-mcp");
    }
    return QStringLiteral("external-mcp");
}

QList<AgentToolSpec> AgentToolRegistry::fileBuiltins() {
    QList<AgentToolSpec> list;
    list.append(AgentToolSpec{
        QStringLiteral("fs.list"), QCoreApplication::translate("AgentToolRegistry", "查看目录概况"),
        QStringLiteral("只返回锁定实例内的目录元数据（数量/大小），不返回文件名。"  // i18n-ignore
                       "path 是实例内相对路径（斜杠分隔，不带盘符）：省略或 \".\" 表示实例根目录。"  // i18n-ignore
                       "目录不存在会回 not_found。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Relative path inside the instance; omit or \".\" for the instance root.")}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("fs.listNames"), QCoreApplication::translate("AgentToolRegistry", "查看完整文件名"),
        QStringLiteral("返回目录内完整文件名；每次都需要用户确认，截断到 2000 项。"  // i18n-ignore
                       "path 省略或 \".\" 表示实例根目录。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Relative path inside the instance; omit or \".\" for the instance root.")}}},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), 2000}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("fs.read"), QCoreApplication::translate("AgentToolRegistry", "读取文本文件"),
        QStringLiteral("读锁定实例里的文本（默认 256 KB，最大 1 MB，拒绝二进制）；"  // i18n-ignore
                       "offset/tailBytes 可读中间或末尾（互斥）；带 workspaceId 读事务工作区副本。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("path")},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024}}},
                      {QStringLiteral("maxBytes"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), 1048576}}},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("tailBytes"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 1048576}}},
                      {QStringLiteral("workspaceId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 80},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Repair transaction workspace to read from "
                                                   "(the copy written by fs.write with the same workspaceId).")}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("fs.write"), QCoreApplication::translate("AgentToolRegistry", "写入文本配置"),
        QStringLiteral("只允许 config/**、defaultconfigs/**、options.txt；必须带旧内容哈希与身份 token；"  // i18n-ignore
                       "写前备份，原子写，写后校验。"),  // i18n-ignore
        AgentRisk::Write,
        objectSchema({QStringLiteral("path"), QStringLiteral("content")},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024}}},
                      {QStringLiteral("content"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1048576}}},
                      {QStringLiteral("expectedSha256"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("fileIdentityToken"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 256}}},
                      {QStringLiteral("workspaceId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 80}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("artifact.read"), QCoreApplication::translate("AgentToolRegistry", "读取模型 artifact"),
        QStringLiteral("只读本会话模型可读 artifact；每次重新脱敏；本地原始存档不可读。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("artifactId")},
                     {{QStringLiteral("artifactId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")}}},
                      {QStringLiteral("length"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("maximum"), 1048576}}}})});
    list.append(AgentToolSpec{
        QStringLiteral("artifact.search"), QCoreApplication::translate("AgentToolRegistry", "检索模型 artifact"),
        QStringLiteral("在本会话模型可读 artifact 内按关键词检索命中行、字符偏移与上下文；"  // i18n-ignore
                       "比从头分页 artifact.read 快，定位后可用返回 offset 精确读取。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("artifactId"), QStringLiteral("query")},
                     {{QStringLiteral("artifactId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("query"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("minLength"), 1},
                                   {QStringLiteral("maxLength"), 200}}},
                      {QStringLiteral("maxMatches"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 50}}},
                      {QStringLiteral("contextLines"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0},
                                   {QStringLiteral("maximum"), 10}}},
                      {QStringLiteral("caseSensitive"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}}})});
    return list;
}

QList<AgentToolSpec> AgentToolRegistry::builtins() {
    QList<AgentToolSpec> list = fileBuiltins();
    list.append(AgentLauncherTools::specs());
    list.append(AgentTestLaunchToolEngine::specs());
    list.append(AgentRepairToolEngine::specs());
    list.append(AgentModToolEngine::specs());
    list.append(AgentWorkflowEngine::specs());
    // #317 E1：按需加载的内置 skill 手册。只读、自动执行，工具 id 的 enum 由注册表生成。
    list.append(AgentSkillToolEngine::specs());
    list.append(AgentWebTools::specs());
    list.append(AgentCommandTools::specs());
    // 「启动游戏」（HUD 的 play 技能）：线上名 `play_*`，内部名 `play.*`。登记进这里才认得出
    // 谁来处理、以及每条的风险等级（D13：launch 不审批、install 每次审批）。
    list.append(AgentPlayToolEngine::specs());
    return list;
}

QString AgentToolRegistry::wireName(const QString &internal) {
    QString wire = internal;
    wire.replace(QLatin1Char('.'), QLatin1Char('_'));
    return wire;
}

QString AgentToolRegistry::internalName(const QString &wire) {
    for (const AgentToolSpec &spec : builtins()) {
        if (spec.name == wire) return spec.name;
    }
    for (const AgentToolSpec &spec : builtins()) {
        if (wireName(spec.name) == wire) return spec.name;
    }
    if (wire == QStringLiteral("workflow_requestBudget")) return QStringLiteral("workflow.requestBudget");
    if (wire == QStringLiteral("workflow_reportBlocked")) return QStringLiteral("workflow.reportBlocked");
    return wire;
}

AgentToolSpec AgentToolRegistry::find(const QString &name) {
    const QString internal = internalName(name);
    for (const AgentToolSpec &spec : builtins()) {
        if (spec.name == internal) return spec;
    }
    return {};
}

bool AgentToolRegistry::validateArguments(const QJsonObject &schema, const QJsonObject &arguments,
                                          QString *problem) {
    return validateValue(schema, arguments, QStringLiteral("arguments"), problem);
}

namespace {

/// `modelSchema()` 的实现。规则与 `AgentToolRegistry::modelSchema()` 的注释一一对应。
///
/// 长度约束仍不作为关键字下发（#317 工具定义压缩），但**数字要说给模型听**：本地校验照旧按
/// 完整 schema 拒收，模型看不到上限就只能盲撞，撞上才知道（12-09 那一发）。所以去掉关键字的
/// 同时把上限写进该字段的 `description`；本来就填不满的大上限（1 MB 这类）不写，免得白占上下文。
constexpr int kDescribedMaxLength = 2000;

QJsonValue stripLocalOnlyConstraints(const QJsonValue &value) {
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        QJsonObject filtered;
        QString limitNote;
        for (auto it = object.begin(); it != object.end(); ++it) {
            const QString key = it.key();
            if (key == QStringLiteral("maxLength")) {
                const int limit = it.value().toInt(-1);
                if (limit > 0 && limit <= kDescribedMaxLength) {
                    limitNote += QStringLiteral(" Max length: %1 characters.").arg(limit);
                }
                continue;
            }
            if (key == QStringLiteral("minLength")) {
                const int limit = it.value().toInt(-1);
                if (limit > 1) {
                    limitNote += QStringLiteral(" Min length: %1 characters.").arg(limit);
                }
                continue;
            }
            if (it.value().isDouble()) {
                const double number = it.value().toDouble();
                // 只去掉「本来就没什么可填」的那几档：minimum 0/1、minItems 1。
                // 其它下限（以及 maximum、maxItems）会影响模型怎么填，留着。
                const bool minimum = key == QStringLiteral("minimum");
                const bool minItems = key == QStringLiteral("minItems");
                if ((minimum || minItems) && (number == 0.0 || number == 1.0)) continue;
            }
            filtered.insert(key, stripLocalOnlyConstraints(it.value()));
        }
        if (!limitNote.isEmpty()) {
            const QString description = filtered.value(QStringLiteral("description")).toString();
            filtered.insert(QStringLiteral("description"),
                            description.isEmpty() ? limitNote.trimmed() : description + limitNote);
        }
        return filtered;
    }
    if (value.isArray()) {
        QJsonArray filtered;
        for (const QJsonValue &item : value.toArray()) {
            filtered.append(stripLocalOnlyConstraints(item));
        }
        return filtered;
    }
    return value;
}

}  // namespace

QJsonObject AgentToolRegistry::modelSchema(const QJsonObject &schema) {
    return stripLocalOnlyConstraints(schema).toObject();
}
