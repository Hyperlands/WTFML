/**
 * @file AgentGameToolEngine.cpp
 * @brief `game.context` / `game.items` / `game.recipes` 的参数、转发与结果换算（见 .hpp）。
 */

#include "AgentGameToolEngine.hpp"

#include "AgentDiagnosticProjection.hpp"

#include "util/SentenceJoin.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QList>
#include <QStringList>

#include <utility>

namespace {

/// 通信约定 v1 里这两个查询的默认与上限（schema 里的 `maximum` 与这里夹的同源）。
constexpr int kDefaultItemLimit = 20;
constexpr int kMaxItemLimit = 50;
constexpr int kDefaultRecipeLimit = 10;
constexpr int kMaxRecipeLimit = 20;
/// `game.perf`：帧时间窗口的默认与上限秒数；按秒的序列最多这么多格。
constexpr int kDefaultPerfSeconds = 10;
constexpr int kMaxPerfSeconds = 60;
/// 显卡与驱动那几串（`GL_VENDOR` / `GL_RENDERER` / `GL_VERSION`）交给模型时截到这么长。
constexpr int kMaxRendererChars = 200;
/// 没有格子信息、只有 `raw` 的模组配方，序列化后最多给模型这么多字符。
constexpr int kRawRecipeLimit = 2000;
/// 一格有多种可选物品时，`anyOf` 只列前几个名字（排在 `name` 那个之后的先不列）。
constexpr int kAnyOfNames = 3;

/// 配方格子里的一件物品：只留 id / 名称 / 中文名（`zh` 有就保留，其余字段不进材料表）。
QJsonObject slimChoice(const QJsonObject &item) {
    QJsonObject out;
    for (const QString &key : {QStringLiteral("id"), QStringLiteral("name"), QStringLiteral("zh")}) {
        const QString value = item.value(key).toString();
        if (!value.isEmpty()) out.insert(key, value);
    }
    return out;
}

/// 把配方的 `slots`（逐格、每格是可选物品列表）合并成材料表：可选物品完全相同的格子
/// 并成一项、计数相加；`choices` 是可选种数，大于 1 时另给 `anyOf`（前 3 个名字）。
QJsonArray recipeIngredients(const QJsonObject &recipe) {
    struct Group {
        QJsonArray choices;
        int count = 0;
    };
    QList<Group> groups;
    QHash<QString, int> index;
    for (const QJsonValue &slotValue : recipe.value(QStringLiteral("slots")).toArray()) {
        const QJsonArray choices = slotValue.toArray();
        if (choices.isEmpty()) continue;  // 空格
        QJsonArray normalized;
        for (const QJsonValue &choice : choices) normalized.append(slimChoice(choice.toObject()));
        // 可选物品完全相同才合并：归一化后的列表原样序列化当键（QJsonDocument 的键按字典序
        // 输出，同一份可选物品每次都得到同一个串）。
        const QString key = QString::fromUtf8(QJsonDocument(normalized).toJson(QJsonDocument::Compact));
        const auto found = index.constFind(key);
        if (found == index.constEnd()) {
            index.insert(key, int(groups.size()));
            groups.append(Group{normalized, 1});
        } else {
            groups[found.value()].count += 1;
        }
    }
    QJsonArray out;
    for (const Group &group : std::as_const(groups)) {
        QJsonObject item = group.choices.isEmpty() ? QJsonObject{}
                                                   : group.choices.first().toObject();
        item.insert(QStringLiteral("count"), group.count);
        item.insert(QStringLiteral("choices"), int(group.choices.size()));
        if (group.choices.size() > 1) {
            QJsonArray anyOf;
            for (int i = 0; i < group.choices.size() && i < kAnyOfNames; ++i) {
                const QJsonObject choice = group.choices.at(i).toObject();
                const QString name = choice.value(QStringLiteral("name")).toString();
                anyOf.append(name.isEmpty() ? choice.value(QStringLiteral("id")).toString() : name);
            }
            item.insert(QStringLiteral("anyOf"), anyOf);
        }
        out.append(item);
    }
    return out;
}

/// 一份配方交给模型的样子：只留 `id` / `type` / `station` / `result` / `results` / `source`
/// 与合并后的材料表 `ingredients`；没有 `slots` 只有 `raw` 的，`raw` 序列化后截到
/// `kRawRecipeLimit` 字符。界面画合成表时自己向游戏取完整格子，不吃这一份。
QJsonObject slimRecipe(const QJsonObject &recipe) {
    QJsonObject out;
    for (const QString &key :
         {QStringLiteral("id"), QStringLiteral("type"), QStringLiteral("station"),
          QStringLiteral("result"), QStringLiteral("results"), QStringLiteral("source")}) {
        if (recipe.contains(key)) out.insert(key, recipe.value(key));
    }
    if (recipe.contains(QStringLiteral("slots"))) {
        out.insert(QStringLiteral("ingredients"), recipeIngredients(recipe));
    } else if (recipe.contains(QStringLiteral("raw"))) {
        const QJsonValue raw = recipe.value(QStringLiteral("raw"));
        QString text;
        if (raw.isString()) {
            text = raw.toString();
        } else if (raw.isObject()) {
            text = QString::fromUtf8(QJsonDocument(raw.toObject()).toJson(QJsonDocument::Compact));
        } else if (raw.isArray()) {
            text = QString::fromUtf8(QJsonDocument(raw.toArray()).toJson(QJsonDocument::Compact));
        }
        out.insert(QStringLiteral("raw"), text.left(kRawRecipeLimit));
    }
    return out;
}

QJsonObject stringField(int maxLength) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                       {QStringLiteral("maxLength"), maxLength}};
}

QJsonObject limitField(int minimum, int maximum) {
    return QJsonObject{{QStringLiteral("type"), QStringLiteral("integer")},
                       {QStringLiteral("minimum"), minimum},
                       {QStringLiteral("maximum"), maximum}};
}

QJsonObject objectSchema(const QStringList &required, const QJsonObject &properties) {
    QJsonObject schema{{QStringLiteral("type"), QStringLiteral("object")},
                       {QStringLiteral("properties"), properties},
                       {QStringLiteral("additionalProperties"), false}};
    if (!required.isEmpty()) {
        schema.insert(QStringLiteral("required"), QJsonArray::fromStringList(required));
    }
    return schema;
}

AgentToolSpec makeSpec(const QString &name, const QString &displayName, const QString &description,
                       const QJsonObject &schema) {
    AgentToolSpec spec;
    spec.name = name;
    spec.displayName = displayName;
    spec.description = description;
    // 三个都只读：三档权限下都自动放行，不弹确认。
    spec.risk = AgentRisk::ReadOnly;
    spec.schema = schema;
    return spec;
}

}  // namespace

AgentGameToolEngine::AgentGameToolEngine(AgentGameHost *host) : m_host(host) {}

QList<AgentToolSpec> AgentGameToolEngine::specs() {
    return {
        makeSpec(QStringLiteral("game.context"),
                 QCoreApplication::translate("AgentGameToolEngine", "查看游戏现场"),
                 QStringLiteral("读正在跑的游戏里的现场：版本、加载器、维度、手持物品、是否多人。"),  // i18n-ignore
                 objectSchema({}, {})),
        makeSpec(QStringLiteral("game.items"),
                 QCoreApplication::translate("AgentGameToolEngine", "在游戏里找物品"),
                 QStringLiteral("按名字在游戏里找物品 ID，如「信标」；回 id 与名称。"),  // i18n-ignore
                 objectSchema({QStringLiteral("text")},
                              {{QStringLiteral("text"), stringField(64)},
                               {QStringLiteral("limit"), limitField(1, kMaxItemLimit)}})),
        makeSpec(QStringLiteral("game.recipes"),
                 QCoreApplication::translate("AgentGameToolEngine", "查游戏里的配方"),
                 QStringLiteral("按物品 ID 查游戏里真实的配方：怎么做（make）或能用来做什么（use）。"),  // i18n-ignore
                 objectSchema({QStringLiteral("item")},
                              {{QStringLiteral("item"), stringField(128)},
                               {QStringLiteral("mode"),
                                QJsonObject{{QStringLiteral("type"), QStringLiteral("string")},
                                            {QStringLiteral("enum"),
                                             QJsonArray::fromStringList(
                                                 {QStringLiteral("make"),
                                                  QStringLiteral("use")})}}},
                               {QStringLiteral("limit"), limitField(1, kMaxRecipeLimit)}})),
        makeSpec(QStringLiteral("game.perf"),
                 QCoreApplication::translate("AgentGameToolEngine", "看游戏帧率"),
                 QStringLiteral("读正在跑的游戏最近一段时间的帧时间：平均、95% 与最长一帧，"  // i18n-ignore
                                "超过 50 毫秒的帧数，按秒的序列；另带显卡与驱动、渲染距离等设置、"  // i18n-ignore
                                "实体与区块数、堆内存。seconds 是窗口秒数（默认 10，最多 60）。"  // i18n-ignore
                                "帧数是游戏自己一帧一帧记的，量的是帧时间不是显卡占用；"  // i18n-ignore
                                "显卡占用看 perf.sample。模组版本太旧时不认识这个查询。"),  // i18n-ignore
                 objectSchema({}, {{QStringLiteral("seconds"),
                                    limitField(1, kMaxPerfSeconds)}})),
    };
}

AgentToolSpec AgentGameToolEngine::specFor(const QString &internalName) {
    for (const AgentToolSpec &item : specs()) {
        if (item.name == internalName) return item;
    }
    return {};
}

bool AgentGameToolEngine::isGameTool(const QString &internalName) {
    return !specFor(internalName).name.isEmpty();
}

QJsonArray AgentGameToolEngine::schemas() const {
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

bool AgentGameToolEngine::handles(const QString &internalName) const {
    return isGameTool(internalName);
}

void AgentGameToolEngine::cancelPending() {
    // 照 AgentPlayToolEngine::cancelPending()：没回来的调用各送一条 Cancelled。
    const QList<Agent::ToolCall> calls = m_async.values();
    m_async.clear();
    if (!m_sink) return;
    for (const Agent::ToolCall &call : calls) {
        m_sink(call, errorResult(Agent::ErrorKind::Cancelled,
                                 QCoreApplication::translate("AgentGameToolEngine",
                                                             "本次游戏内查询已取消。")));
    }
}

AgentToolResult AgentGameToolEngine::errorResult(Agent::ErrorKind kind,
                                                 const QString &message) const {
    AgentToolResult result;
    result.status = AgentToolResult::Status::Error;
    result.summary = message;
    result.error.kind = kind;
    result.error.message = message;
    return result;
}

AgentToolResult AgentGameToolEngine::resolveApproval(const QString &approvalId, bool approved) {
    Q_UNUSED(approvalId);
    Q_UNUSED(approved);
    // 三个只读工具从不弹确认：走到这里说明那张卡早就不是这一层的了。
    return errorResult(Agent::ErrorKind::ToolError,
                       QCoreApplication::translate("AgentGameToolEngine", "审批请求已失效。"));
}

void AgentGameToolEngine::deliver(const Agent::ToolCall &call, AgentToolResult result) {
    // 调用已经不在 m_async 里（取消过了）就直接返回：迟到的回包不再交给循环。
    if (!m_async.contains(call.id)) return;
    m_async.remove(call.id);
    if (m_sink) m_sink(call, result);
}

AgentToolResult AgentGameToolEngine::invoke(const Agent::ToolCall &call) {
    const QString internal = AgentToolRegistry::internalName(call.name);
    const AgentToolSpec spec = specFor(internal);
    if (spec.name.isEmpty()) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentGameToolEngine", "未知工具。"));
    }
    QString problem;
    if (!AgentToolRegistry::validateArguments(spec.schema, call.arguments, &problem)) {
        return errorResult(Agent::ErrorKind::ToolError, problem);
    }
    if (m_host == nullptr) {
        return errorResult(Agent::ErrorKind::ToolError,
                           QCoreApplication::translate("AgentGameToolEngine",
                                                       "游戏内提问的宿主未接入。"));
    }
    QString notConnected;
    if (!m_host->connected(&notConnected)) {
        // 没有游戏连着：明说，并告诉模型改用已有资料 —— 别在这里等一个不会来的回包。
        return errorResult(
            Agent::ErrorKind::ToolError,
            notConnected.isEmpty()
                ? QCoreApplication::translate(
                      "AgentGameToolEngine",
                      "游戏未连接（游戏内提问只在游戏运行时可用）。请改用已有资料回答，不要等待游戏。")
                : notConnected);
    }
    Agent::ToolCall routed = call;
    routed.name = internal;

    QString name;
    QJsonObject args;
    int limit = 0;
    int seconds = 0;
    if (internal == QLatin1String("game.context")) {
        name = QStringLiteral("context");
    } else if (internal == QLatin1String("game.perf")) {
        name = QStringLiteral("perf");
        seconds = qBound(1, routed.arguments.value(QStringLiteral("seconds")).toInt(kDefaultPerfSeconds),
                         kMaxPerfSeconds);
        args.insert(QStringLiteral("seconds"), seconds);
    } else if (internal == QLatin1String("game.items")) {
        name = QStringLiteral("items");
        const QString text = routed.arguments.value(QStringLiteral("text")).toString().trimmed();
        limit = routed.arguments.value(QStringLiteral("limit")).toInt(kDefaultItemLimit);
        limit = qBound(1, limit, kMaxItemLimit);
        args.insert(QStringLiteral("text"), text);
        args.insert(QStringLiteral("limit"), limit);
    } else {
        name = QStringLiteral("recipes");
        const QString item = routed.arguments.value(QStringLiteral("item")).toString().trimmed();
        const QString mode = routed.arguments.value(QStringLiteral("mode")).toString();
        limit = routed.arguments.value(QStringLiteral("limit")).toInt(kDefaultRecipeLimit);
        limit = qBound(1, limit, kMaxRecipeLimit);
        args.insert(QStringLiteral("item"), item);
        args.insert(QStringLiteral("mode"),
                    mode.isEmpty() ? QStringLiteral("make") : mode);
        args.insert(QStringLiteral("limit"), limit);
    }

    m_async.insert(routed.id, routed);
    QString startProblem;
    const bool started = m_host->query(
        name, args,
        [this, routed, internal, limit, seconds](bool ok, const QJsonObject &data,
                                                 const QString &error) {
            if (!ok) {
                if (internal == QLatin1String("game.perf")) {
                    // 老模组不认识 `perf` 查询：说清是模组旧，别让模型以为是游戏没连上。
                    AgentToolResult unsupported = errorResult(
                        Agent::ErrorKind::ToolError,
                        QCoreApplication::translate(
                            "AgentGameToolEngine",
                            "游戏内取不到帧时间数据：%1。模组版本太旧时不认识这个查询，"
                            "请更新模组或让启动器附带新版本后再试。")
                            .arg(error.isEmpty()
                                     ? QCoreApplication::translate("AgentGameToolEngine",
                                                                   "游戏未返回结果。")
                                     : error));
                    unsupported.data.insert(QStringLiteral("errorCode"),
                                            QStringLiteral("unsupported_operation"));
                    deliver(routed, unsupported);
                    return;
                }
                deliver(routed,
                        errorResult(Agent::ErrorKind::ToolError,
                                    error.isEmpty()
                                        ? QCoreApplication::translate(
                                              "AgentGameToolEngine",
                                              "游戏未返回结果，请改用已有资料回答。")
                                        : error));
                return;
            }
            AgentToolResult out;
            out.status = AgentToolResult::Status::Ok;
            out.data = data;
            if (internal == QLatin1String("game.items")) {
                const QJsonArray items = data.value(QStringLiteral("items")).toArray();
                QJsonArray kept;
                for (int i = 0; i < items.size() && i < limit; ++i) kept.append(items.at(i));
                out.data.insert(QStringLiteral("items"), kept);
                out.data.insert(QStringLiteral("total"), int(items.size()));
                out.data.insert(QStringLiteral("truncated"), items.size() > kept.size());
                out.summary = QCoreApplication::translate("AgentGameToolEngine",
                                                          "游戏内找到 %1 个物品。")
                                  .arg(items.size());
            } else if (internal == QLatin1String("game.recipes")) {
                const QJsonArray recipes = data.value(QStringLiteral("recipes")).toArray();
                QJsonArray kept;
                for (int i = 0; i < recipes.size() && i < limit; ++i) {
                    kept.append(slimRecipe(recipes.at(i).toObject()));
                }
                out.data.insert(QStringLiteral("recipes"), kept);
                out.data.insert(QStringLiteral("total"), int(recipes.size()));
                out.data.insert(QStringLiteral("truncated"), recipes.size() > kept.size());
                const bool complete = data.value(QStringLiteral("complete")).toBool(true);
                out.summary =
                    QCoreApplication::translate("AgentGameToolEngine", "游戏内找到 %1 份配方。")
                        .arg(recipes.size());
                if (!complete) {
                    out.summary = joinSentences(
                        {out.summary,
                         QCoreApplication::translate("AgentGameToolEngine", "服务器未提供全部配方。")});
                }
            } else if (internal == QLatin1String("game.perf")) {
                QJsonObject shaped = data;
                // 按秒的序列最多 60 格；显卡与驱动那几串截到 200 字符（驱动串偶尔很长）。
                const QJsonArray series = shaped.value(QStringLiteral("series")).toArray();
                if (series.size() > kMaxPerfSeconds) {
                    QJsonArray kept;
                    for (int i = 0; i < kMaxPerfSeconds; ++i) kept.append(series.at(i));
                    shaped.insert(QStringLiteral("series"), kept);
                    shaped.insert(QStringLiteral("seriesTruncated"), true);
                }
                QJsonObject renderer = shaped.value(QStringLiteral("renderer")).toObject();
                for (const QString &key : {QStringLiteral("vendor"), QStringLiteral("renderer"),
                                           QStringLiteral("version")}) {
                    const QString value = renderer.value(key).toString();
                    if (value.size() > kMaxRendererChars) {
                        renderer.insert(key, value.left(kMaxRendererChars));
                    }
                }
                shaped.insert(QStringLiteral("renderer"), renderer);
                const QJsonObject frameMs = shaped.value(QStringLiteral("frameMs")).toObject();
                const QJsonObject fps = shaped.value(QStringLiteral("fps")).toObject();
                const int frames = shaped.value(QStringLiteral("frames")).toInt();
                const int stutter =
                    shaped.value(QStringLiteral("stutter")).toObject()
                        .value(QStringLiteral("over50ms")).toInt();
                out.summary =
                    frames > 0
                        ? QCoreApplication::translate(
                              "AgentGameToolEngine",
                              "游戏内帧时间：最近 %1 秒 %2 帧，平均 %3 帧，最长一帧 %4 毫秒，"
                              "超过 50 毫秒的帧 %5 个。")
                              .arg(seconds)
                              .arg(frames)
                              .arg(fps.value(QStringLiteral("avg")).toDouble(), 0, 'f', 1)
                              .arg(frameMs.value(QStringLiteral("max")).toDouble(), 0, 'f', 1)
                              .arg(stutter)
                        : QCoreApplication::translate("AgentGameToolEngine",
                                                      "游戏内还没有记到帧时间，请稍后再问一次。");
                AgentDiagnosticProjection::Evidence evidence;
                evidence.id = QStringLiteral("E1");
                evidence.kind = QStringLiteral("game");
                evidence.source = QStringLiteral("game.perf");
                evidence.capturedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
                evidence.excerpt = out.summary;
                shaped.insert(QStringLiteral("evidence"), QJsonArray{evidence.toJson()});
                shaped.insert(QStringLiteral("evidenceIds"), QJsonArray{evidence.id});
                out.data = shaped;
            } else {
                out.summary =
                    QCoreApplication::translate("AgentGameToolEngine", "已读取游戏现场。");
            }
            deliver(routed, out);
        },
        &startProblem);
    if (!started) {
        m_async.remove(routed.id);
        return errorResult(Agent::ErrorKind::ToolError,
                           startProblem.isEmpty()
                               ? QCoreApplication::translate("AgentGameToolEngine", "游戏未连接。")
                               : startProblem);
    }
    AgentToolResult pending;
    pending.status = AgentToolResult::Status::Pending;
    pending.summary =
        QCoreApplication::translate("AgentGameToolEngine", "正在向游戏查询…");
    return pending;
}
