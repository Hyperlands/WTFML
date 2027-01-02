/**
 * @file AgentTool.hpp
 * @brief 工具接口/风险等级/注册表/执行引擎抽象（Stage 1B 文件工具）。
 *
 * 工具结果一律视为不可信数据；参数 JSON Schema 只支持所需子集，未知字段默认拒绝。
 * 写入/外发确认由引擎返回 ApprovalRequired，AgentLoop 暂停等待用户决定。
 */

#pragma once

#include "AgentSettings.hpp"
#include "AgentTypes.hpp"

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>

enum class AgentRisk { ReadOnly, NetworkRead, Write, Destructive, Command, ExternalMcp };

/**
 * 一次工具调用所处的位置：会话、锁定的实例、根目录、当前模型服务。
 * 实例 id 只由控制器填（会话锁定的结果），模型参数里的 instanceId 一律不看。
 */
struct AgentToolContext {
    QString sessionId;
    QString instanceId;
    QString instanceName;
    QString gameRootId;
    QString rootPath;
    QString providerHost;
    bool strictEgress = false;
    /// 当前权限档；缺省 Ask（未传上下文的独立单测走最保守档）。控制器填 `AgentSettings::permissionMode()`。
    AgentPermissionMode permissionMode = AgentPermissionMode::Ask;
    /// 当前会话定义是否只读（`AgentSkill::readOnly`）。只读会话里写类工具会被工作流闸拦掉，
    /// 读类工具据此如实回答"装不了"，不再让模型去撞那面墙。
    bool readOnly = false;
    QString sessionTitle;  ///< 写进备份清单，备份列表按它标明来自哪次会话
    /// 服务端工作区上下文（放在末尾以不改变既有聚合初始化）：询问服务端退出原因时
    /// 没有客户端实例可锁，但日志工具仍要能读到 `<serverPath>/logs/latest.log`。
    QString serverId;
    QString serverPath;
};

/**
 * 工具在什么会话里能用。服务端会话（只锁了服务端）没有客户端实例，需要实例的工具在那里
 * 永远只会回「会话尚未锁定实例」，所以不下发、硬调也当场说清。
 */
enum class AgentToolScope {
    Session,          ///< 不依赖实例：artifact.*、workflow.*、启动器级查询、play.*
    Instance,         ///< 必须有锁定的客户端实例：fs.*、mods.*、repair.*、loader.* 等
    InstanceOrServer, ///< 客户端实例或服务端会话都能用：logs.*、crash.*、崩溃快照
    Server,           ///< 只在服务端会话里能用：server.overview
};

/// 本会话的工具可用性事实。只读会话锁，**不触发自动锁定**（工具上下文那一条会锁实例）。
struct AgentToolAvailability {
    bool instanceLocked = false;  ///< 会话锁定了可用的客户端实例
    bool serverSession = false;   ///< 服务端会话：只有 serverPath，没有客户端实例
    /// 这一回合是游戏内提问（`/wtf`）：只答不改，工具表收窄到
    /// `AgentToolRegistry::allowedInGameTurn()` 列的那几样。
    bool inGameTurn = false;
};

struct AgentToolSpec {
    QString name;
    /// 用户可见的工具名（工具卡、审批卡、命令摘要）：必须按界面语言翻译，
    /// 用 `QCoreApplication::translate("<模块名>", "…")` 或 `tr()` 写死。
    QString displayName;
    /// 发给模型的说明（`tools[].function.description`）：统一用源语言中文，**不**翻译，
    /// 免得同一份 schema 随界面语言变成半中半英。
    QString description;
    AgentRisk risk = AgentRisk::ExternalMcp;
    QJsonObject schema;
    /// 模型常写错的参数别名 → 正名（`lines` → `lineCount`）。
    /// 只读/联网读工具直接接受（改回正名并记进结果的 `data.argumentNotes`），写类工具照旧拒绝；
    /// 见 `AgentToolRegistry::canonicalArguments()`。带默认成员初始化：`AgentToolSpec` 是聚合类型，
    /// 几十处按位置初始化时不能因为多一个成员触发 `-Wmissing-field-initializers`。
    QMap<QString, QString> argAliases{};
};

struct AgentToolResult {
    enum class Status { Ok, Error, ApprovalRequired, Blocked, Cancelled, Pending };
    Status status = Status::Error;
    QString summary;
    QJsonObject data;
    QJsonObject approval;
    Agent::Error error;
    /// 附在模型可见正文末尾的 skill 正文（`AgentSkillLibrary::attachSkillsToToolResult`）。
    /// 不进 `data`，所以不算进工具结果的大小上限；`AgentLoop` 在截断/落 artifact 之后才把它
    /// 拼进正文，附上的内容不会被截掉。
    QString attachedSkills;

    bool ok() const { return status == Status::Ok; }
};

/// 异步工具的交付回调：`invoke()`/`resolveApproval()` 可以先回 `Status::Pending`，
/// 之后由引擎通过这个回调交最终结果（MCP 的工具调用就是这样）。
using AgentToolSink = std::function<void(const Agent::ToolCall &, const AgentToolResult &)>;

class AgentToolEngine {
public:
    virtual ~AgentToolEngine() = default;
    virtual QJsonArray schemas() const = 0;
    virtual AgentToolResult invoke(const Agent::ToolCall &call) = 0;
    virtual AgentToolResult resolveApproval(const QString &approvalId, bool approved) = 0;
    /// Auto-safe 拒绝时清掉子引擎已建立的待审批项；默认按“拒绝本次”消费，保证 id 一次性。
    virtual void discardApproval(const QString &approvalId) { resolveApproval(approvalId, false); }
    /// 用户点“本会话允许”：这一次照常执行，同一个来源在本会话里不再逐次确认。
    /// 只有 `AgentApprovalPolicy::allowsSessionApproval()` 的工具会让 UI 给出这个按钮；
    /// 默认实现等同于“允许本次”，不改变其它工具的行为。
    virtual AgentToolResult resolveSessionApproval(const QString &approvalId) {
        return resolveApproval(approvalId, true);
    }
    virtual void cancelPending() = 0;
    /// 文件提交阶段：取消只能登记“提交后停止”，不能强杀。
    virtual bool committing() const { return false; }
    /// 这个引擎认不认这个内部工具名（复合引擎按它分派，不用试错）。
    virtual bool handles(const QString &internalName) const = 0;
    /// 复合引擎的技能/阶段闸要不要先于这个引擎判。只回固定「不提供」的引擎可以关掉：
    /// 否则同一个工具名会先被阶段闸改写成 `missing_required_context`，模型看到两种答复。
    virtual bool passesWorkflowGate() const { return true; }
    /// 这一发能不能和同批里还在跑的只读调用并发（#499 第 2 项）。
    /// 引擎内部只有单槽在飞状态（写任务、二分、暂存目录）时必须回 false —— 第二个并发调用
    /// 要么被当场拒成 `transaction_conflict`，要么把前一个的回调顶掉。按 call.id 记账的
    /// 异步引擎回 true。默认 false：没显式声明的引擎一律串行。
    virtual bool allowsConcurrentRead(const Agent::ToolCall &) const { return false; }
    /// 只有会回 `Pending` 的引擎需要接这条线；同步引擎忽略。
    virtual void setCompletionSink(AgentToolSink sink) { Q_UNUSED(sink); }
    virtual bool allowsResultReuse(const Agent::ToolCall &) const { return true; }
    /// 一轮工具调用开始（模型刚回完一条带 `tool_calls` 的 assistant）。
    /// 「同一批里同参只执行一次」那种去重只能在本批内有效，下一批必须重新执行。
    virtual void beginToolBatch() {}
    /// 会话内的 skill 记账（#317 E5）：已经附上或加载过的 id，以及会话是否压缩过。
    /// `skill.load` 据此在重复请求时只回摘要；执行控制器每次派发前推一份，其余引擎忽略。
    virtual void setSkillLoadState(const QStringList &loadedIds, bool compacted) {
        Q_UNUSED(loadedIds);
        Q_UNUSED(compacted);
    }
};

class AgentToolRegistry {
public:
    /// 文件工具（Stage 1B）与全部静态内建工具（含 Stage 2 的启动器/工作流工具）。
    static QList<AgentToolSpec> fileBuiltins();
    static QList<AgentToolSpec> builtins();
    static AgentToolSpec find(const QString &name);
    /// 线上 function name 只允许 `[A-Za-z0-9_-]`：内部名里的点在这里换成下划线。
    static QString wireName(const QString &internal);
    static QString internalName(const QString &wire);
    static QString riskKey(AgentRisk risk);

    /// 工具的作用域。登记表里没有的名字（MCP 工具）按 `Session`：拿不准就不隐藏。
    static AgentToolScope scopeOf(const QString &internalName);
    /// 登记表里没写作用域的内置工具名（新增工具忘了登记时给测试用），按名字排序。
    static QStringList toolsWithoutScope();
    /// 当前会话能不能用这个工具。只有「必须实例」的工具会在服务端会话里被隐藏：
    /// 没锁实例的普通会话第一次调用就会自动锁定，所以那种会话什么都不隐藏。
    static bool availableInSession(const QString &internalName,
                                   const AgentToolAvailability &availability);
    /// 当前会话用不了的工具，按前缀合并成 `fs.*` 这样的短名（整组都不可用才合并），按名字排序。
    static QStringList unavailableGroups(const AgentToolAvailability &availability);
    /// 游戏内提问那一回合只下发这些：查游戏（`game.*`）、联网（`web.*`）、`skill.load` 与
    /// `workflow.reportBlocked`（缺能力时还能如实上报）。写类、修复、启动与 MCP 一律不下发 ——
    /// `in-game` 手册本来就写着「只答不改」，这里把它从提示词约定变成工具表事实。
    static bool allowedInGameTurn(const QString &internalName);

    /// JSON Schema 子集：type/required/properties/enum/maxLength/maximum/additionalProperties。
    static bool validateArguments(const QJsonObject &schema, const QJsonObject &arguments,
                                  QString *problem);
    /// 同上，但知道是哪个工具：未知字段的报错额外点名「这个字段其实是哪个工具的」，
    /// 以及本工具登记的别名（写类工具不接受别名，报错里直说正名）。
    static bool validateArguments(const AgentToolSpec &spec, const QJsonObject &arguments,
                                  QString *problem);
    /// 把 `AgentToolSpec::argAliases` 里登记的别名改回正名。只有只读/联网读工具接受别名，
    /// 写类工具原样返回（照旧由校验拒绝）。被改写的字段记进 @p notes（给模型的
    /// `data.argumentNotes`），已经给了正名时别名丢弃并记一条。
    static QJsonObject canonicalArguments(const AgentToolSpec &spec, const QJsonObject &arguments,
                                          QJsonArray *notes = nullptr);
    /// 递归剥离非必填、且 schema 认识（或允许额外字段）的 `null` 字段：模型常对不用的可选参数
    /// 传 `null`，剥离后与省略等效；必填字段的 `null` 保留，交由校验拒绝。
    static QJsonObject stripNullOptionals(const QJsonObject &schema, const QJsonObject &arguments);
    /// 安全的入参归一化（例如 `settings.set` 的布尔/整数 `value` 转为字符串）。
    static QJsonObject normalizeToolArguments(const QString &internalName,
                                              const QJsonObject &arguments);

    /// 发给模型的那一份 schema（#317 工具定义压缩）：去掉只用于本地校验的长度与下限约束
    /// （`maxLength` / `minLength`、值为 0 或 1 的 `minimum`、值为 1 的 `minItems`），以及
    /// 对模型没有信息量的 `additionalProperties: false` 与空 `required: []`（#502-4）。
    /// 长度上限的数字用最短的括号短语补进该字段的 `description`（≤ 2000 的才写）：本地校验照旧按
    /// 完整 schema 拒收，模型看不到上限就只能盲撞，撞上才知道。
    /// 本地校验一律用完整 schema（`validateArguments`），不受这里影响。
    static QJsonObject modelSchema(const QJsonObject &schema);
};
