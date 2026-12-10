/**
 * @file AgentSkillLibrary.hpp
 * @brief 内置 skill（按需加载的操作手册）：文件头校验、注册表、索引与「自动附上」。
 *
 * #317 E1：修复、安装、排查这些操作手册从常驻提示词里拆出来，放 `assets/agent/skills/<id>.md`
 * （资源路径 `:/agent/skills/<id>.md`，登记进 `assets/agent/agent.qrc`）。常驻提示词里只留
 * `indexText()` 生成的一行一个索引；模型用 `skill.load` 按需取全文。
 *
 * 每个文件头固定三行加一个空行：
 *
 * ```
 * id: crash-rescue
 * when: The game crashed or exited abnormally; diagnose, repair, verify, roll back.
 * version: 1
 *
 * <正文>
 * ```
 *
 * 校验：文件头 id 与文件名一致、`when` 非空且只有一行、`version` 是正整数、文件 ≤ 8 KB。
 * UTF-8 无 BOM、换行归一、哈希与字节上限复用 `AgentPromptLibrary::loadResource()`，不另写一份。
 *
 * 注册顺序 = 资源目录里按文件名排序（`QDir::Name`）：改顺序靠改文件名，运行时稳定。
 *
 * 触发分两种（#317 定案第 1 条）：启动器在确定的场景把正文直接附进上下文
 * （`attachSkillsToUserMessage` / `attachSkillsToToolResult`），其余场景由模型自己 `skill.load`。
 * 两条路都记进 `AgentRepairState::State::loadedSkills` 去重。
 */

#pragma once

#include "AgentRepairState.hpp"
#include "AgentTool.hpp"

#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>

/// 一份通过校验的 skill。
struct AgentSkillDoc {
    QString id;
    QString when;      ///< 索引里那一行「什么时候用」
    int version = 0;
    QString text;      ///< 正文（不含文件头）
    QString hash;      ///< 整份文件（含文件头）的 SHA-256
    QString problem;   ///< 非空 = 不可用（格式/大小/资源缺失）

    bool ok() const {
        return problem.isEmpty() && !id.isEmpty() && version > 0 && !text.isEmpty();
    }
};

class AgentSkillLibrary {
public:
    /// 单个 skill 的字节上限，与 `AgentPromptLibrary::maxSkillPromptBytes()` 同一个数。
    static int maxSkillBytes();

    /// 资源根目录；默认 `:/agent/skills`。
    static QString resourceRoot();
    /// 测试专用：把根目录指到测试专用资源或临时目录。只允许在测试启动时调。
    static void setResourceRootForTest(const QString &root);
    /// 恢复默认根目录。
    static void resetResourceRoot();

    /// 已注册的 skill id，按文件名排序；目录不存在时为空的。
    static QStringList registeredIds();
    /// `<根目录>/<id>.md`；id 不合法时返回空串。
    static QString resourcePath(const QString &id);

    /// 加载并校验一个 skill。@p problem 非空表示失败；失败时返回的结构里只有 problem。
    static AgentSkillDoc load(const QString &id, QString *problem = nullptr);

    /// 常驻提示词末尾那段索引。没有可用 skill 时返回空串（不注入空标题）。
    static QString indexText();

    /// 附上块的固定写法：`Attached skill: <id> (v<version>)` 一行，接正文。自动附上与压缩后
    /// 捡回（`AgentContextCompactor::project`）共用这一种写法。
    static QString attachedBlock(const QString &id, int version, const QString &text);
    /// 从 @p text 里切出附上块：每块从行首 `Attached skill: <id> (v<n>)` 起，到下一块或结尾。
    /// 附上永远是拼消息的最后一步，块后面不会再跟别的内容。返回按出现顺序的 (id, 块全文)。
    static QList<QPair<QString, QString>> attachedBlocksIn(const QString &text);

    /// 把 skill 正文并进用户消息的 `modelContext`（写法同 `AgentRepairState::attachResumeNotice`：
    /// `content` 一个字都不动，气泡里看不到）。没压缩过时同一条用户消息只带一次。
    /// @p state 非空时按 `loadedSkills` 去重，并把这次附上的 id 记进去。
    /// @return 本次真的附上的 id（调用方据此落盘状态）。
    static QStringList attachSkillsToUserMessage(Agent::Message *message, const QStringList &ids,
                                                 AgentRepairState::State *state = nullptr);

    /// 把 skill 正文附在工具结果末尾。正文进 `AgentToolResult::attachedSkills`，由 `AgentLoop`
    /// 在工具结果截断（含落 artifact）**之后**拼进正文，所以不会被截掉。
    /// @p state 的用法同上。
    /// @return 本次真的附上的 id。
    static QStringList attachSkillsToToolResult(AgentToolResult *result, const QStringList &ids,
                                                AgentRepairState::State *state = nullptr);
};
