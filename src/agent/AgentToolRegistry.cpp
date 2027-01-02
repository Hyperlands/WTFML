/**
 * @file AgentToolRegistry.cpp
 * @brief 工具 schema 与参数校验（见 .hpp）。
 */

#include "AgentTool.hpp"

#include "AgentCommandTools.hpp"
#include "AgentGameToolEngine.hpp"
#include "AgentLauncherTools.hpp"
#include "AgentModToolEngine.hpp"
#include "AgentJfrToolEngine.hpp"
#include "AgentOperationReportTools.hpp"
#include "AgentPerfToolEngine.hpp"
#include "AgentPlayToolEngine.hpp"
#include "AgentSkillLibrary.hpp"
#include "AgentSkillToolEngine.hpp"
#include "AgentTestLaunchToolEngine.hpp"
#include "AgentRepairToolEngine.hpp"
#include "AgentWebTools.hpp"
#include "AgentWorkflowEngine.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QJsonValue>
#include <QMap>
#include <QMutex>
#include <QMutexLocker>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace {
QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("required"), QJsonArray::fromStringList(required)},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
}

/// 未知字段报错要用的上下文：工具名（跨工具点名）、整份 schema（生成改对后的示例）与别名表。
struct ValidationContext {
    QString toolName;
    QJsonObject schema;
    QMap<QString, QString> argAliases;
};

/// 编辑距离（Levenshtein）：给未知字段找最接近的合法字段。
int editDistance(const QString &left, const QString &right) {
    QList<int> previous(right.size() + 1);
    QList<int> current(right.size() + 1);
    for (int j = 0; j <= right.size(); ++j) previous[j] = j;
    for (int i = 1; i <= left.size(); ++i) {
        current[0] = i;
        for (int j = 1; j <= right.size(); ++j) {
            const int cost = left.at(i - 1) == right.at(j - 1) ? 0 : 1;
            current[j] = std::min({previous[j] + 1, current[j - 1] + 1, previous[j - 1] + cost});
        }
        previous = current;
    }
    return previous.constLast();
}

/// @p field 在 @p candidates 里最接近的一个；距离超过 3 就不给建议（宁可不说，也不乱指）。
QString closestField(const QString &field, const QStringList &candidates) {
    const QString wanted = field.toLower();
    QString best;
    int bestDistance = 4;
    for (const QString &candidate : candidates) {
        const int distance = editDistance(wanted, candidate.toLower());
        if (distance < bestDistance) {
            bestDistance = distance;
            best = candidate;
        }
    }
    return best;
}

/// 按字段 schema 给一个类型合法的占位值（枚举取第一个，数字取下限）。
QJsonValue exampleValue(const QJsonObject &schema) {
    const QJsonArray allowed = schema.value(QStringLiteral("enum")).toArray();
    if (!allowed.isEmpty()) return allowed.first();
    const QString type = schema.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("string")) return QStringLiteral("<string>");
    if (type == QStringLiteral("integer") || type == QStringLiteral("number")) {
        return schema.value(QStringLiteral("minimum")).toDouble(0);
    }
    if (type == QStringLiteral("boolean")) return false;
    if (type == QStringLiteral("array")) return QJsonArray{};
    if (type == QStringLiteral("object")) {
        QJsonObject object;
        const QJsonObject properties = schema.value(QStringLiteral("properties")).toObject();
        for (auto it = properties.begin(); it != properties.end(); ++it) {
            object.insert(it.key(), exampleValue(it.value().toObject()));
        }
        return object;
    }
    return QJsonValue::Null;
}

/// 「改对后的完整参数」示例：每个字段一个占位值，模型照着改一次就能过。
QString exampleArguments(const QJsonObject &schema) {
    const QJsonObject properties = schema.value(QStringLiteral("properties")).toObject();
    QJsonObject example;
    for (auto it = properties.begin(); it != properties.end(); ++it) {
        example.insert(it.key(), exampleValue(it.value().toObject()));
    }
    return QString::fromUtf8(QJsonDocument(example).toJson(QJsonDocument::Compact));
}

/// 别的内置工具用这个字段名（模型把 A 工具的字段写到 B 工具上）：最多列 3 个。
QStringList toolsDeclaring(const QString &field, const QString &self) {
    QStringList names;
    for (const AgentToolSpec &spec : AgentToolRegistry::builtins()) {
        if (spec.name == self) continue;
        if (spec.schema.value(QStringLiteral("properties")).toObject().contains(field)) {
            names.append(spec.name);
        }
    }
    names.sort();
    if (names.size() > 3) names = names.mid(0, 3);
    return names;
}

/// 未知字段的纠错建议：最接近的合法字段、这个字段其实是哪个工具的、本工具的别名、
/// 以及一份改对后的完整参数示例。只说「不认这个字段」模型只能换个写法再撞一次。
/// 嵌套对象里的未知字段不给整份示例（示例是按顶层参数生成的，拿去套内层会误导）。
QString unknownFieldAdvice(const QString &field, const QJsonObject &properties,
                           const ValidationContext &context, bool topLevel) {
    QString advice;
    if (properties.isEmpty()) {
        advice += QStringLiteral(" This tool takes no arguments.");
    } else {
        const QString closest = closestField(field, properties.keys());
        if (!closest.isEmpty()) advice += QStringLiteral(" Did you mean %1?").arg(closest);
    }
    const QString alias = context.argAliases.value(field);
    if (!alias.isEmpty()) {
        advice += QStringLiteral(" %1 is an alias of %2 here, but aliases are only accepted for "
                                 "read-only tools; call it %2.")
                      .arg(field, alias);
    }
    const QStringList others = toolsDeclaring(field, context.toolName);
    if (!others.isEmpty()) {
        advice += QStringLiteral(" %1 is a field of %2, not of this tool.")
                      .arg(field, others.join(QStringLiteral(" / ")));
    }
    if (topLevel && !context.schema.isEmpty()) {
        advice += QStringLiteral(" Corrected example: %1").arg(exampleArguments(context.schema));
    }
    return advice;
}

bool validateValue(const QJsonValue &schemaValue, const QJsonValue &value, const QString &path,
                   QString *problem, const ValidationContext &context) {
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
    } else if (type == QStringLiteral("boolean")) {
        if (!value.isBool()) {
            if (problem != nullptr) *problem = QStringLiteral("%1 must be a boolean.").arg(path);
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
                                   path + QStringLiteral("[%1]").arg(i), problem, context)) {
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
        QStringList requiredFields;
        for (const QJsonValue &required : schema.value(QStringLiteral("required")).toArray()) {
            const QString key = required.toString();
            requiredFields.append(key);
            if (!object.contains(key) || object.value(key).isNull()) {
                if (problem != nullptr) {
                    *problem = QStringLiteral("%1 is missing required field %2.").arg(path, key);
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
                                       .arg(path, it.key(),
                                            allowed.isEmpty() ? QStringLiteral("(none)")
                                                              : allowed.join(QStringLiteral(", ")));
                        // 再加三句能直接照做的：最接近的合法字段、这个字段其实是哪个工具的、
                        // 以及一份改对后的完整参数示例。
                        *problem += unknownFieldAdvice(it.key(), properties, context,
                                                       path == QStringLiteral("arguments"));
                    }
                    return false;
                }
                continue;
            }
            if (!requiredFields.contains(it.key()) && it.value().isNull()) continue;
            if (!validateValue(properties.value(it.key()), it.value(), path + QLatin1Char('.') + it.key(),
                               problem, context)) {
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

namespace {

/// 内置工具的作用域登记表：新增工具必须在这里写一行，`toolsWithoutScope()` 会把漏写的抓出来。
const QHash<QString, AgentToolScope> &scopeTable() {
    static const QHash<QString, AgentToolScope> table{
        // 不依赖实例：会话级工具、启动器级查询、跨实例的 play.*
        {QStringLiteral("artifact.read"), AgentToolScope::Session},
        {QStringLiteral("artifact.search"), AgentToolScope::Session},
        {QStringLiteral("instance.list"), AgentToolScope::Session},
        {QStringLiteral("settings.get"), AgentToolScope::Session},
        {QStringLiteral("settings.set"), AgentToolScope::Session},
        {QStringLiteral("java.list"), AgentToolScope::Session},
        {QStringLiteral("java.select"), AgentToolScope::Session},
        {QStringLiteral("memory.suggest"), AgentToolScope::Session},
        {QStringLiteral("backup.list"), AgentToolScope::Session},
        {QStringLiteral("operations.list"), AgentToolScope::Session},
        {QStringLiteral("operations.report"), AgentToolScope::Session},
        {QStringLiteral("resources.search"), AgentToolScope::Session},
        {QStringLiteral("workflow.submitPlan"), AgentToolScope::Session},
        {QStringLiteral("workflow.amendPlan"), AgentToolScope::Session},
        {QStringLiteral("workflow.finish"), AgentToolScope::Session},
        {QStringLiteral("workflow.startNewIncident"), AgentToolScope::Session},
        {QStringLiteral("skill.load"), AgentToolScope::Session},
        {QStringLiteral("web.search"), AgentToolScope::Session},
        {QStringLiteral("web.fetch"), AgentToolScope::Session},
        {QStringLiteral("command.diagnose"), AgentToolScope::Session},
        {QStringLiteral("play.instances"), AgentToolScope::Session},
        {QStringLiteral("play.launch"), AgentToolScope::Session},
        {QStringLiteral("play.gameVersions"), AgentToolScope::Session},
        {QStringLiteral("play.loaderVersions"), AgentToolScope::Session},
        {QStringLiteral("play.searchModpacks"), AgentToolScope::Session},
        {QStringLiteral("play.modpackVersions"), AgentToolScope::Session},
        {QStringLiteral("play.install"), AgentToolScope::Session},
        // 游戏内提问（#204）：向正在跑的游戏问事，跟会话锁的是哪个实例无关
        {QStringLiteral("game.context"), AgentToolScope::Session},
        {QStringLiteral("game.items"), AgentToolScope::Session},
        {QStringLiteral("game.recipes"), AgentToolScope::Session},
        {QStringLiteral("game.perf"), AgentToolScope::Session},
        // 客户端实例与服务端会话都能取证：日志、崩溃报告、崩溃快照
        {QStringLiteral("logs.tail"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("logs.search"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("logs.readRange"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("crash.list"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("crash.readFull"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("diagnostics.crash"), AgentToolScope::InstanceOrServer},
        {QStringLiteral("diagnostics.crashSnapshot"), AgentToolScope::InstanceOrServer},
        // 只在服务端会话里能用
        {QStringLiteral("server.overview"), AgentToolScope::Server},
        // 必须有锁定的客户端实例
        {QStringLiteral("fs.list"), AgentToolScope::Instance},
        {QStringLiteral("fs.listNames"), AgentToolScope::Instance},
        {QStringLiteral("fs.listArchive"), AgentToolScope::Instance},
        {QStringLiteral("fs.read"), AgentToolScope::Instance},
        {QStringLiteral("fs.readArchiveEntry"), AgentToolScope::Instance},
        {QStringLiteral("fs.write"), AgentToolScope::Instance},
        {QStringLiteral("instance.context"), AgentToolScope::Instance},
        {QStringLiteral("instance.integrity"), AgentToolScope::Instance},
        {QStringLiteral("instance.classpath"), AgentToolScope::Instance},
        {QStringLiteral("instance.repairCore"), AgentToolScope::Instance},
        {QStringLiteral("instance.testLaunch"), AgentToolScope::Instance},
        {QStringLiteral("diagnostics.startup"), AgentToolScope::Instance},
        {QStringLiteral("perf.sample"), AgentToolScope::Instance},
        {QStringLiteral("perf.jfr"), AgentToolScope::Instance},
        {QStringLiteral("mods.list"), AgentToolScope::Instance},
        {QStringLiteral("mods.setEnabled"), AgentToolScope::Instance},
        {QStringLiteral("mods.remove"), AgentToolScope::Instance},
        {QStringLiteral("mods.analyzeCompatibility"), AgentToolScope::Instance},
        {QStringLiteral("mods.verifyFiles"), AgentToolScope::Instance},
        {QStringLiteral("mods.dependencyGraph"), AgentToolScope::Instance},
        {QStringLiteral("mods.listIssues"), AgentToolScope::Instance},
        {QStringLiteral("mods.listVersions"), AgentToolScope::Instance},
        {QStringLiteral("mods.resolveProject"), AgentToolScope::Instance},
        {QStringLiteral("mods.resolveCompatibleSet"), AgentToolScope::Instance},
        {QStringLiteral("mods.projectInfo"), AgentToolScope::Instance},
        {QStringLiteral("mods.installFix"), AgentToolScope::Instance},
        {QStringLiteral("mods.bisect"), AgentToolScope::Instance},
        {QStringLiteral("backup.create"), AgentToolScope::Instance},
        {QStringLiteral("backup.restore"), AgentToolScope::Instance},
        {QStringLiteral("upgrade.inspect"), AgentToolScope::Instance},
        {QStringLiteral("upgrade.openWizard"), AgentToolScope::Instance},
        {QStringLiteral("upgrade.preflight"), AgentToolScope::Instance},
        {QStringLiteral("loader.listVersions"), AgentToolScope::Instance},
        {QStringLiteral("loader.install"), AgentToolScope::Instance},
        {QStringLiteral("loader.attach"), AgentToolScope::Instance},
        {QStringLiteral("loader.verify"), AgentToolScope::Instance},
        {QStringLiteral("loader.rollback"), AgentToolScope::Instance},
        {QStringLiteral("loader.inspect"), AgentToolScope::Instance},
        {QStringLiteral("launcher.openPage"), AgentToolScope::Instance},
        {QStringLiteral("resources.install"), AgentToolScope::Instance},
        {QStringLiteral("repair.begin"), AgentToolScope::Instance},
        {QStringLiteral("repair.diff"), AgentToolScope::Instance},
        {QStringLiteral("repair.verify"), AgentToolScope::Instance},
        {QStringLiteral("repair.finish"), AgentToolScope::Instance},
        {QStringLiteral("repair.recover"), AgentToolScope::Instance},
        {QStringLiteral("repair.status"), AgentToolScope::Instance},
    };
    return table;
}

}  // namespace

AgentToolScope AgentToolRegistry::scopeOf(const QString &internalName) {
    return scopeTable().value(internalName, AgentToolScope::Session);
}

QStringList AgentToolRegistry::toolsWithoutScope() {
    QStringList missing;
    for (const AgentToolSpec &spec : builtins()) {
        if (!scopeTable().contains(spec.name)) missing.append(spec.name);
    }
    missing.sort();
    return missing;
}

bool AgentToolRegistry::allowedInGameTurn(const QString &internalName) {
    if (internalName.startsWith(QLatin1String("game.")) ||
        internalName.startsWith(QLatin1String("web."))) {
        return true;
    }
    // `perf.sample` 也是只读：游戏里问「为什么卡」时量一下正在跑的进程，不改任何东西。
    return internalName == QStringLiteral("skill.load") ||
           internalName == QStringLiteral("workflow.reportBlocked") ||
           internalName == QStringLiteral("perf.sample");
}

bool AgentToolRegistry::availableInSession(const QString &internalName,
                                           const AgentToolAvailability &availability) {
    // 游戏内提问那一回合先判：只答不改，其余作用域规则都不必再看。
    if (availability.inGameTurn) return allowedInGameTurn(internalName);
    const AgentToolScope scope = scopeOf(internalName);
    // 只在服务端会话里能用的工具反过来：客户端会话不下发。
    if (scope == AgentToolScope::Server) return availability.serverSession;
    if (scope != AgentToolScope::Instance) return true;
    return !(availability.serverSession && !availability.instanceLocked);
}

QStringList AgentToolRegistry::unavailableGroups(const AgentToolAvailability &availability) {
    QHash<QString, int> totalByPrefix;
    QHash<QString, int> hiddenByPrefix;
    QStringList hidden;
    for (const AgentToolSpec &spec : builtins()) {
        const QString prefix = spec.name.section(QLatin1Char('.'), 0, 0);
        totalByPrefix[prefix] += 1;
        if (availableInSession(spec.name, availability)) continue;
        hiddenByPrefix[prefix] += 1;
        hidden.append(spec.name);
    }
    QStringList groups;
    for (auto it = hiddenByPrefix.constBegin(); it != hiddenByPrefix.constEnd(); ++it) {
        // 整组都不可用才合并成 `fs.*`；只藏了一部分的前缀保留单名，免得把还能用的说成不能用。
        if (it.value() == totalByPrefix.value(it.key())) {
            groups.append(it.key() + QStringLiteral(".*"));
        }
    }
    for (const QString &name : hidden) {
        const QString prefix = name.section(QLatin1Char('.'), 0, 0);
        if (hiddenByPrefix.value(prefix) == totalByPrefix.value(prefix)) continue;
        groups.append(name);
    }
    groups.sort();
    return groups;
}

QList<AgentToolSpec> AgentToolRegistry::fileBuiltins() {
    auto fileSpec = [](const QString &name, const QString &displayName, const QString &description,
                       AgentRisk risk, const QJsonObject &schema,
                       const QMap<QString, QString> &argAliases = {}) {
        AgentToolSpec spec{name, displayName, description, risk, schema};
        spec.argAliases = argAliases;
        return spec;
    };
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
    list.append(fileSpec(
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
                                                   "(the copy written by fs.write with the same workspaceId).")}}}}),
        {{QStringLiteral("length"), QStringLiteral("maxBytes")},
         {QStringLiteral("limit"), QStringLiteral("maxBytes")}}));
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
    list.append(fileSpec(
        QStringLiteral("fs.listArchive"), QCoreApplication::translate("AgentToolRegistry", "列出压缩包条目"),
        QStringLiteral("列出锁定实例内 zip/jar 归档的条目名、大小与是否目录，不解压任何内容；"  // i18n-ignore
                       "path 与 fs.read 同一套相对路径规则；默认 500 条，用 offset 续读。"  // i18n-ignore
                       "条目数超过 20000 的包拒绝。"  // i18n-ignore
                       "只拿得到文件名与哈希时（数据包、整合包里的 zip）用它看结构。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("path")},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024}}},
                      {QStringLiteral("limit"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 500}}},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("workspaceId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 80}}}}),
        {{QStringLiteral("maxEntries"), QStringLiteral("limit")},
         {QStringLiteral("maxResults"), QStringLiteral("limit")}}));
    list.append(AgentToolSpec{
        QStringLiteral("fs.readArchiveEntry"), QCoreApplication::translate("AgentToolRegistry", "读取压缩包内条目"),
        QStringLiteral("读锁定实例内 zip/jar 归档里的一个文本条目（默认 256 KB，上限 256 KB，"  // i18n-ignore
                       "offset 续读）；entry 用 fs.listArchive 给出的条目名，绝对路径与 .. 拒绝。"  // i18n-ignore
                       "二进制与凭据文件拒绝；单条目超过 32 MB、压缩比超过 200 的条目拒绝。"  // i18n-ignore
                       "读别的条目要先 fs.listArchive 拿到名字。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("path"), QStringLiteral("entry")},
                     {{QStringLiteral("path"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024}}},
                      {QStringLiteral("entry"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 1024}}},
                      {QStringLiteral("maxBytes"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 262144}}},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0}}},
                      {QStringLiteral("workspaceId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 80}}}})});
    list.append(fileSpec(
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
                                   {QStringLiteral("maximum"), 1048576}}}}),
        {{QStringLiteral("maxChars"), QStringLiteral("length")},
         {QStringLiteral("limit"), QStringLiteral("length")}}));
    list.append(fileSpec(
        QStringLiteral("artifact.search"), QCoreApplication::translate("AgentToolRegistry", "检索模型 artifact"),
        QStringLiteral("在本会话模型可读 artifact 内按关键词检索命中行、字符偏移与上下文；"  // i18n-ignore
                       "同一超长行内相距较远的多处命中会分别返回，相邻行命中并成一段。"  // i18n-ignore
                       "单次结果受 maxChars（默认 8000）约束，放不下时 truncated=true 并给 nextOffset："  // i18n-ignore
                       "把 nextOffset 传给本工具的 offset 可继续翻页检索，或传给 artifact.read 精读原文。"),  // i18n-ignore
        AgentRisk::ReadOnly,
        objectSchema({QStringLiteral("artifactId"), QStringLiteral("query")},
                     {{QStringLiteral("artifactId"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("maxLength"), 64}}},
                      {QStringLiteral("query"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                   {QStringLiteral("minLength"), 1},
                                   {QStringLiteral("maxLength"), 200}}},
                      {QStringLiteral("offset"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0},
                                   {QStringLiteral("description"),
                                    QStringLiteral("Character offset to resume searching from (pass previous nextOffset).")}}},
                      {QStringLiteral("maxMatches"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1},
                                   {QStringLiteral("maximum"), 50}}},
                      {QStringLiteral("contextLines"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 0},
                                   {QStringLiteral("maximum"), 10}}},
                      {QStringLiteral("maxChars"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                                   {QStringLiteral("minimum"), 1000},
                                   {QStringLiteral("maximum"), 32000}}},
                      {QStringLiteral("caseSensitive"),
                       QJsonObject{{QStringLiteral("type"), QStringLiteral("boolean")}}}}),
        {{QStringLiteral("limit"), QStringLiteral("maxMatches")},
         {QStringLiteral("maxResults"), QStringLiteral("maxMatches")}}));
    return list;
}

namespace {

/// 注册表索引。`builtins()` 每调一次就重建约 80 个 spec 的 JSON 树，而 `find()` /
/// `internalName()` 在每次发请求前会被逐个工具调上几百次（复合引擎对 80 个工具各调一遍，
/// 每次 `internalName()` 原来要扫两遍全表）。按「翻译结果 + skill 根目录」缓存一份：
/// 翻译装卸或测试换根目录时自动重建（#502-4）。
struct RegistryIndex {
    QString probe;
    QString skillRoot;
    QStringList skillIds;
    QList<AgentToolSpec> specs;
    QHash<QString, AgentToolSpec> byName;
    QHash<QString, QString> internalByWire;
};

QMutex &registryMutex() {
    static QMutex mutex;
    return mutex;
}

QList<AgentToolSpec> buildSpecs() {
    QList<AgentToolSpec> list = AgentToolRegistry::fileBuiltins();
    list.append(AgentLauncherTools::specs());
    list.append(AgentOperationReportTools::specs());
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
    // 游戏内提问（#204）：三个只读查询，线上名 `game_*`。只在开关打开时下发（AgentSkill）。
    list.append(AgentGameToolEngine::specs());
    // 运行中进程的只读取样（`perf.sample`）与 JFR 录制（`perf.jfr`）。
    list.append(AgentPerfToolEngine::specs());
    list.append(AgentJfrToolEngine::specs());
    return list;
}

/// 调用方已持锁。返回的引用只在持锁期间用；调用方拿到的是值拷贝。
const RegistryIndex &ensureIndex() {
    static RegistryIndex index;
    // 工具的 displayName 走翻译：装卸翻译后重建，否则界面语言切了工具名还是旧的。
    const QString probe = QCoreApplication::translate("AgentToolRegistry", "查看目录概况");
    // `skill.load` 的 id enum 来自注册表：根目录或目录内容变了都要重建。
    const QString skillRoot = AgentSkillLibrary::resourceRoot();
    const QStringList skillIds = AgentSkillLibrary::registeredIds();
    if (!index.specs.isEmpty() && index.probe == probe && index.skillRoot == skillRoot &&
        index.skillIds == skillIds) {
        return index;
    }
    RegistryIndex rebuilt;
    rebuilt.probe = probe;
    rebuilt.skillRoot = skillRoot;
    rebuilt.skillIds = skillIds;
    rebuilt.specs = buildSpecs();
    for (const AgentToolSpec &spec : std::as_const(rebuilt.specs)) {
        rebuilt.byName.insert(spec.name, spec);
        const QString wire = AgentToolRegistry::wireName(spec.name);
        // 同名时保留先登记的那个，与原来「按顺序取第一个」一致。
        if (!rebuilt.internalByWire.contains(wire)) rebuilt.internalByWire.insert(wire, spec.name);
    }
    index = std::move(rebuilt);
    return index;
}

/// 调用方已持锁。线上名 → 内部名：先认内部名本身，再认下划线写法，最后是执行控制器那两条。
QString internalNameFrom(const RegistryIndex &index, const QString &wire) {
    if (index.byName.contains(wire)) return wire;
    const auto found = index.internalByWire.constFind(wire);
    if (found != index.internalByWire.constEnd()) return found.value();
    if (wire == QStringLiteral("workflow_requestBudget")) return QStringLiteral("workflow.requestBudget");
    if (wire == QStringLiteral("workflow_reportBlocked")) return QStringLiteral("workflow.reportBlocked");
    return wire;
}

}  // namespace

QList<AgentToolSpec> AgentToolRegistry::builtins() {
    QMutexLocker locker(&registryMutex());
    return ensureIndex().specs;
}

QString AgentToolRegistry::wireName(const QString &internal) {
    QString wire = internal;
    wire.replace(QLatin1Char('.'), QLatin1Char('_'));
    return wire;
}

QString AgentToolRegistry::internalName(const QString &wire) {
    QMutexLocker locker(&registryMutex());
    return internalNameFrom(ensureIndex(), wire);
}

AgentToolSpec AgentToolRegistry::find(const QString &name) {
    QMutexLocker locker(&registryMutex());
    const RegistryIndex &index = ensureIndex();
    return index.byName.value(internalNameFrom(index, name));
}

bool AgentToolRegistry::validateArguments(const QJsonObject &schema, const QJsonObject &arguments,
                                          QString *problem) {
    ValidationContext context;
    context.schema = schema;
    return validateValue(schema, arguments, QStringLiteral("arguments"), problem, context);
}

bool AgentToolRegistry::validateArguments(const AgentToolSpec &spec, const QJsonObject &arguments,
                                          QString *problem) {
    ValidationContext context;
    context.toolName = spec.name;
    context.schema = spec.schema;
    context.argAliases = spec.argAliases;
    return validateValue(spec.schema, arguments, QStringLiteral("arguments"), problem, context);
}

QJsonObject AgentToolRegistry::canonicalArguments(const AgentToolSpec &spec,
                                                 const QJsonObject &arguments, QJsonArray *notes) {
    // 写类工具不收别名：照原样交回校验，由未知字段那条报错说清正名。
    const bool logsSearch = spec.name == QLatin1String("logs.search");
    if ((spec.argAliases.isEmpty() && !logsSearch) ||
        (spec.risk != AgentRisk::ReadOnly && spec.risk != AgentRisk::NetworkRead)) {
        return arguments;
    }
    QJsonObject canonical = arguments;
    for (auto it = spec.argAliases.constBegin(); it != spec.argAliases.constEnd(); ++it) {
        if (!canonical.contains(it.key())) continue;
        const QJsonValue value = canonical.take(it.key());
        const bool alreadyGiven = canonical.contains(it.value());
        if (!alreadyGiven) canonical.insert(it.value(), value);
        if (notes != nullptr) {
            notes->append(alreadyGiven
                              ? QStringLiteral("%1 ignored (%2 already given)").arg(it.key(), it.value())
                              : QStringLiteral("%1 -> %2").arg(it.key(), it.value()));
        }
    }
    // 1 对 2 别名：不写进 schema properties / argAliases，保持 validateArguments 仍提示 artifact.search；
    // 运行时由控制器和 AgentLauncherTools 自动展开为 before / after。
    if (logsSearch && canonical.contains(QStringLiteral("contextLines"))) {
        const QJsonValue value = canonical.take(QStringLiteral("contextLines"));
        const bool hasBefore = canonical.contains(QStringLiteral("before"));
        const bool hasAfter = canonical.contains(QStringLiteral("after"));
        if (!hasBefore) canonical.insert(QStringLiteral("before"), value);
        if (!hasAfter) canonical.insert(QStringLiteral("after"), value);
        if (notes != nullptr) {
            if (!hasBefore && !hasAfter) {
                notes->append(QStringLiteral("contextLines -> before/after"));
            } else if (!hasBefore) {
                notes->append(QStringLiteral("contextLines -> before (after already given)"));
            } else if (!hasAfter) {
                notes->append(QStringLiteral("contextLines -> after (before already given)"));
            } else {
                notes->append(QStringLiteral("contextLines ignored (before/after already given)"));
            }
        }
    }
    return canonical;
}

namespace {

QJsonValue stripNullOptionalsValue(const QJsonObject &schema, const QJsonValue &value) {
    const QString type = schema.value(QStringLiteral("type")).toString();
    if (type == QStringLiteral("object") && value.isObject()) {
        const QJsonObject object = value.toObject();
        const QJsonObject properties = schema.value(QStringLiteral("properties")).toObject();
        const bool allowAdditional = schema.value(QStringLiteral("additionalProperties")).toBool(true);
        QStringList requiredFields;
        for (const QJsonValue &item : schema.value(QStringLiteral("required")).toArray()) {
            requiredFields.append(item.toString());
        }
        QJsonObject out;
        for (auto it = object.begin(); it != object.end(); ++it) {
            const QString key = it.key();
            const bool known = properties.contains(key);
            if (it.value().isNull() && !requiredFields.contains(key) && (known || allowAdditional)) {
                continue;
            }
            out.insert(key, known ? stripNullOptionalsValue(properties.value(key).toObject(), it.value())
                                  : it.value());
        }
        return out;
    }
    if (type == QStringLiteral("array") && value.isArray()) {
        const QJsonObject items = schema.value(QStringLiteral("items")).toObject();
        if (items.isEmpty()) return value;
        QJsonArray out;
        for (const QJsonValue &item : value.toArray()) {
            out.append(stripNullOptionalsValue(items, item));
        }
        return out;
    }
    return value;
}

}  // namespace

QJsonObject AgentToolRegistry::stripNullOptionals(const QJsonObject &schema,
                                                  const QJsonObject &arguments) {
    return stripNullOptionalsValue(schema, arguments).toObject();
}

QJsonObject AgentToolRegistry::normalizeToolArguments(const QString &internalName,
                                                      const QJsonObject &arguments) {
    if (internalName != QStringLiteral("settings.set") ||
        !arguments.contains(QStringLiteral("value"))) {
        return arguments;
    }
    QJsonObject normalized = arguments;
    const QJsonValue value = normalized.value(QStringLiteral("value"));
    if (value.isBool()) {
        normalized.insert(QStringLiteral("value"),
                          value.toBool() ? QStringLiteral("true") : QStringLiteral("false"));
    } else if (value.isDouble() && value.toDouble() == double(value.toInteger())) {
        normalized.insert(QStringLiteral("value"), QString::number(value.toInteger()));
    }
    return normalized;
}

namespace {

/// `modelSchema()` 的实现。规则与 `AgentToolRegistry::modelSchema()` 的注释一一对应。
///
/// 长度约束仍不作为关键字下发（#317 工具定义压缩），但**数字要说给模型听**：本地校验照旧按
/// 完整 schema 拒收，模型看不到上限就只能盲撞，撞上才知道（12-09 那一发）。所以去掉关键字的
/// 同时把上限写进该字段的 `description`；本来就填不满的大上限（1 MB 这类）不写，免得白占上下文。
/// 写法用最短的括号短语（#502-4）：原来每个字段改写成 30–45 字节的英文句子，比去掉的关键字还长，
/// 一轮 80 个工具净增 3–5 KB；` (max 1024)` 这种比关键字本身还短。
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
                    limitNote += QStringLiteral(" (max %1)").arg(limit);
                }
                continue;
            }
            if (key == QStringLiteral("minLength")) {
                const int limit = it.value().toInt(-1);
                if (limit == 1) {
                    limitNote += QStringLiteral(" (non-empty)");
                } else if (limit > 1) {
                    limitNote += QStringLiteral(" (min %1 chars)").arg(limit);
                }
                continue;
            }
            // 默认冗余的关键字：`additionalProperties: false` 与空 `required: []` 对模型没有信息量
            // （#502-4，每轮白占几 KB）；本地校验照旧按完整 schema 拒收未知字段，报错里点名正确写法。
            if (key == QStringLiteral("additionalProperties") && it.value().isBool() &&
                !it.value().toBool()) {
                continue;
            }
            if (key == QStringLiteral("required") && it.value().isArray() &&
                it.value().toArray().isEmpty()) {
                continue;
            }
            if (it.value().isDouble()) {
                const double number = it.value().toDouble();
                // 只去掉「本来就没什么可填」的那几档：minimum 0/1、minItems 1，同时把含义写进 description。
                const bool minimum = key == QStringLiteral("minimum");
                const bool minItems = key == QStringLiteral("minItems");
                if (minimum && number == 0.0) {
                    limitNote += QStringLiteral(" (min 0)");
                    continue;
                }
                if (minimum && number == 1.0) {
                    limitNote += QStringLiteral(" (min 1)");
                    continue;
                }
                if (minItems && number == 1.0) {
                    limitNote += QStringLiteral(" (min 1 item)");
                    continue;
                }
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
