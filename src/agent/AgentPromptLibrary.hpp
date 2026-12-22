/**
 * @file AgentPromptLibrary.hpp
 * @brief 提示词的唯一来源：从 Qt 资源加载、组合、算哈希、校验大小。
 *
 * 常驻提示词只有一份：`core.md` 加一段由 `AgentSkillLibrary::indexText()` 生成的 skill 索引。
 * `AgentSkill.cpp` 只留会话定义、工具白名单和 prompt id。资源缺失、为空、不是 UTF-8 或超过
 * 上限时返回 `promptProblem`，调用方把技能标成不可用，不回退成空提示。
 */

#pragma once

#include <QString>

struct AgentPrompt {
    QString text;
    QString hash;
    /// 常驻段（`core.md` 本身）在 @p text 里的字节长度：前缀缓存诊断用。
    qsizetype commonLength = 0;

    bool ok() const { return !text.isEmpty() && !hash.isEmpty(); }
};

class AgentPromptLibrary {
public:
    /// 加载一份提示词；@p problem 非空表示失败。
    static AgentPrompt load(const QString &id, QString *problem = nullptr);

    /// 从给定资源/文件路径加载，@p budget 是字节上限（超过即失败）。内置 skill 走这一条，
    /// 免得另写一份 BOM/UTF-8/换行/哈希处理（`AgentSkillLibrary`）。缓存按路径分，
    /// `prompts/x.md` 与 `skills/x.md` 不会串。
    static AgentPrompt loadResource(const QString &path, int budget, QString *problem = nullptr);

    /// 保证 `:/agent/…` 资源已注册：qrc 编进静态库时没人引用初始化函数会被链接器丢掉。
    /// 产品里已自动初始化时再调用也无副作用。
    static void ensureResources();

    /// 系统提示：`core` + 空行 + skill 索引。没有可用的 skill 时只有 `core`。
    static AgentPrompt composeCore(QString *problem = nullptr);

    /// `:/agent/prompts/<id>.md`；id 不合法时返回空串。
    static QString resourcePath(const QString &id);

    /// 单份提示词的硬上限（字节；资源被截断/拒读的最后一道闸）。
    static int maxPromptBytes();
    /// 预算：常驻段 `core` ≤6 KB、单个 skill ≤10 KB、常驻组合（core + 索引）≤8 KB。
    /// 这三个数是预算的唯一出处：`tools/check-agent-release.ps1` 从这里读，不另存一份。
    /// 超预算的规则应进知识库或工具。
    static int maxCorePromptBytes();
    static int maxSkillPromptBytes();
    static int maxResidentPromptBytes();

    /// 只允许小写字母、数字、下划线和连字符，防止 id 拼出资源路径之外的名字。
    static bool validId(const QString &id);
};
