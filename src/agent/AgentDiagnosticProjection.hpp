/**
 * @file AgentDiagnosticProjection.hpp
 * @brief 诊断结果的字段白名单投影（docs/features/AGENT.md §9.4.1）。
 *
 * `StartupDiagnosis` / `GameExitDiagnosis` / `VersionIntegrity` 的报告是**给人看的**，
 * 里面带绝对路径、Java 路径、原始日志片段。这些不能原样进模型上下文，所以工具执行完
 * 报告之后先过这一层纯函数：只留白名单字段，证据另给一条本地 id。
 *
 * 这里是纯函数：不读盘、不联网、不看时钟。测试按字段逐格断言，别处不要再写第二份过滤。
 */

#pragma once

#include "../diag/GameExitDiagnosis.hpp"
#include "../diagnose/StartupDiagnosis.hpp"
#include "../manage/VersionIntegrity.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace AgentDiagnosticProjection {

/// 锁定实例的元数据白名单。**没有** Java 路径、数据根、账户字段。
struct InstanceFacts {
    QString instanceId;
    QString instanceName;
    /// 这个实例跑的是哪个 **Minecraft 版本**（例如 `26.2`）。空串 = 认不出来。
    ///
    /// 注意：**绝不能拿 instanceId 兜底**（r138 真机事故：实例 `hyperlands` 的 id 被当成
    /// Minecraft 版本，兼容性分析器于是报「声明不支持 Minecraft hyperlands」）。
    /// 取值只认这三处，按顺序：meta 的 `realVersion`、版本 json 的 `inheritsFrom` 链底、
    /// id 本身**当且仅当**它长得像版本号（以数字开头且带点）。
    QString minecraftVersion;
    /// `minecraftVersion` 是从哪儿来的：`meta` / `inheritsfrom` / `manifest` / `empty`。
    ///
    /// 为什么单列一个字段：三个来源以前不一致时**静默取前一档**，模型只能看到一个数字，
    /// 分不清「这是用户确认过的」还是「这是从目录名猜的」。现在来源跟版本一起给，冲突时
    /// 由调用方决定报错还是跳过，不在投影层替人拍板。
    QString minecraftVersionSource;
    /// 各来源给出的不同版本号（`{"meta":"26.2","inheritsfrom":"26.1"}`）。空 = 无冲突。
    QJsonObject versionConflicts;
    /// 加载器：类型（`fabric` / `forge` / `neoforge` / `quilt` / 空 = 原版或认不出）
    /// 与版本号分开存，不和 Minecraft 版本混在一个字段里。
    QString loaderName;
    QString loaderVersion;
    int requiredJavaMajor = -1;   ///< -1 = 不知道
    int usedJavaMajor = -1;       ///< -1 = 不知道
    int xmxMb = 0;
    int xmsMb = 0;
    bool autoMemory = true;
    int modCount = 0;
    int disabledModCount = 0;
    /// 游戏进程此刻是不是真的在跑（`LauncherManager::isVersionRunning()`）。
    bool running = false;
    /// 这个实例正被复制/安装/还原（`installingVersionIds()`）；与 `running` 是两回事（#498）。
    bool installing = false;
    int suggestedXmxMb = 0;  ///< 仅供本机计算建议值，包含包声明和模组数。

    /// 三个来源是否互相矛盾（`versionConflicts` 非空）。
    bool versionConflicted() const { return !versionConflicts.isEmpty(); }
    QJsonObject toJson() const;
};

/// 一条证据。`id` 由本层生成（`E1`、`E2`…），最终报告按它引用。
struct Evidence {
    QString id;
    QString kind;      ///< log | file | diagnostic | network | tool
    QString source;    ///< 不含绝对路径的来源标签（`startup-diagnosis` / `crash-report#1`）
    QString capturedAt;
    QString sha256;
    QString excerpt;   ///< 已脱敏的片段，可为空

    QJsonObject toJson() const;
};

/// 文本里有没有本机路径/账户痕迹（`X:\`、`/Users/`、`file://`、UNC）。证据片段用它兜底。
bool containsLocalPath(const QString &text);

/// 去掉含本机路径的句子，其余保留。空串表示整段都不适合外发。
QString sanitizeEvidence(const QString &text);

/// 把本机绝对路径就地替换成 `<path>`（保留行结构）。日志/崩溃报告结尾用它：整行丢掉会
/// 让证据对不上号，留着原路径又会带出用户名和目录结构。
QString scrubPaths(const QString &text);

/// 路径之外的账户与硬件痕迹，就地换成占位符：
/// - 启动参数里的账户字段（`--accessToken` / `--uuid` / `--username` / `--xuid` 等）→ `<redacted>`；
/// - MAC 地址 → `<mac>`；Windows 用户 SID → `<sid>`；
/// - `HWID=` / `MachineGuid=` / `serial=` 这类硬件标识字段 → `<redacted>`；
/// - @p knownNames 里点名的账户名（`` 整词，短于 4 个字符的不动）→ `<user>`。
QString scrubIdentifiers(const QString &text, const QStringList &knownNames = {});

/// 日志/崩溃报告进模型或 artifact 之前的统一出口：`redact`（凭据）之外的路径 + 账户 + 硬件痕迹。
QString scrubLogText(const QString &text);

/// 本机账户名候选（`USERNAME` / `USER` / 主目录最后一段），只用来做整词替换。
QStringList localAccountNames();

/// Fabric loader 的模组解析结论：`Immediate reason` / `Reason` / `Fix` 三行。
///
/// 验证失败时 `repair.verify` 会把日志尾整段给模型，但结论层只说「进程在达到观察窗口前
/// 退出」；这三行是 loader 自己给的机器可读结论，抽出来才能直接说清“还差哪一步”（#297）。
struct ModResolutionFindings {
    QString immediateReason;   ///< `Immediate reason:` 后面那段（已剥掉外层方括号）
    QString reason;            ///< `Reason:` 后面那段
    QStringList add;           ///< `Fix:` 里的 add 列表
    QStringList remove;
    QStringList replace;

    bool isEmpty() const {
        return immediateReason.isEmpty() && reason.isEmpty() && add.isEmpty() &&
               remove.isEmpty() && replace.isEmpty();
    }
    /// 第一条冲突（`reason` 的第一项，没有就退到 `immediateReason`）；空 = 没有。
    QString firstConflict() const;
    QJsonObject toJson() const;
};

/// 从日志文本里抽这三行；没有就回空结构。纯函数：不读盘、不联网。
ModResolutionFindings modResolutionFindings(const QString &logText);

/// `Fix:` 行里的三组顶层条目。半开区间（`[0.20.1,∞)`）与嵌套方括号不拆，整行方括号不配平时
/// 按行尾收；同一个动词写了两组就都收下。纯函数。
struct FixLineGroups {
    QStringList add;
    QStringList remove;
    QStringList replace;
    bool isEmpty() const { return add.isEmpty() && remove.isEmpty() && replace.isEmpty(); }
};

/// 拆一行 `Fix:`（`add [...], remove [...], replace [...]`）；没有可拆的组时回空结构。
FixLineGroups fixLineGroups(const QString &fixLine);

/// 日志行的级别标签：`[12:00:00] [main/WARN]:` → `WARN`；报告正文、栈帧续行这类认不出级别的
/// 回空串。失败信号分类与崩溃解析（`AgentCrashSnapshot`）共用这一份，不各写一套正则。
QString logLineLevel(const QString &line);

/// 异常类型是不是致命/根因那一档（Mixin 注入、ModLoading、OOM、链接错误…）。
bool isCriticalExceptionType(const QString &exceptionType, const QString &line);

/// 与「游戏能不能跑起来」无关的环境噪音：归非致命，不进 failureSummary，也不否决验证。
/// 命中时回信号类别（`authlib_auth` / `realms_auth` / `network` / `mod_update_check` / `ping`），否则回空串。
///
/// @param authlibNoise 整份日志里出现过 authlib 认证失败（`Failed to fetch user properties`
///                     或 authlib 的 401/403）。为真时 authlib 自己的异常行一并归非致命 ——
///                     那一行常紧跟在认证失败后面，单看它就是一条 `ERROR`。
/// @param realmsNoise  整份日志里出现过 Realms 认证失败（`Could not authorize you against Realms`
///                     / `SignedJWT` 等）。为真时 Realms 客户端异常行一并归非致命。
QString nonFatalLaunchKind(const QString &line, bool authlibNoise, bool realmsNoise);

/// 测试启动/事务验证失败时给模型看的一眼结论（M1）。
///
/// `summary` 是一句可直接进结果摘要的原因；`signals` 每项固定形状：
/// `{kind, headline, exceptionType, missingPaths[], excerpt}`，kind 取
/// `missing_loader_libraries` / `mod_resolution` / `native_crash` / `exception` / `other`，
/// 最多 4 条。`nonFatalSignals` 是同形状的环境噪音（authlib 401/403、DNS 与连接超时、
/// 模组更新检查失败、`Can't ping`），它们不参与 `summary`，也不否决一次验证。
/// 纯函数：不读盘、不联网，路径已脱敏归一。
struct LaunchFailureFindings {
    QString summary;
    QJsonArray failureSignals;
    QJsonArray nonFatalSignals;
};

LaunchFailureFindings launchFailureFindings(const QString &text);

/// 启动诊断 → 允许进模型上下文的 JSON。`report.findings` 的 `detail` 只过 sanitize 后再给。
QJsonObject startup(const StartupDiagnosis::Report &report, const InstanceFacts &facts,
                    QList<Evidence> *evidence);

/// 崩溃/异常退出事实 → 白名单 JSON（不含 Java 路径、原始 stack trace）。
QJsonObject crash(const GameExitDiagnosis::Facts &facts, const QStringList &hints,
                  const InstanceFacts &instance, QList<Evidence> *evidence);

/// 完整性报告 → 只给计数与分类，不给路径。
QJsonObject integrity(const VersionIntegrity::Report &report, const InstanceFacts &facts,
                      QList<Evidence> *evidence);

/// 投影后还剩下什么可说的：空结果不许报成功（§9.4.1）。
bool hasContent(const QJsonObject &projected);

}  // namespace AgentDiagnosticProjection
