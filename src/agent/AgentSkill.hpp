/**
 * @file AgentSkill.hpp
 * @brief 会话定义注册表：只有一个内置会话 `general`（#317 E3 去模式）。
 *
 * 会话定义编译进程序、版本随程序走，不从远程下载。它**只能缩小**工具集合，改不了审批策略
 * 和外发策略（docs/features/AGENT.md §11.1）。工作流状态机在 `AgentWorkflow`，这里只放
 * 定义：白名单、是否只读、是否必须先提交计划、最大步数。
 *
 * 操作手册不再写进系统提示：常驻段是 `core.md` 加一段 skill 索引，按需由 `skill.load`
 * 取全文（`AgentSkillLibrary`）。
 */

#pragma once

#include <QList>
#include <QString>
#include <QStringList>

struct AgentSkill {
    QString id;
    QString name;
    QString description;
    QString systemPrompt;
    /// 常驻提示词资源 id（`assets/agent/prompts/core.md`）。
    QString promptId;
    /// 加载时的 SHA-256（十六进制）；会话与报告可据此判断用的是哪一版提示词。
    QString promptHash;
    /// 人工版本号，改提示词时递增；hash 是内容算出来的，两者一起用。
    int promptVersion = 1;
    /// 非空 = 资源缺失/为空/超限/编码错误，技能不可用；调用方不要下发空提示。
    QString promptProblem;
    /// 工具内部名白名单。空 = 不限制（只有"没有模式"的测试夹具会这样）；
    /// 生产里是显式清单。末尾带 `*` 的条目按前缀放行（`mcp__*`）。
    QStringList allowedTools;
    bool readOnly = true;
    /// 一份计划最多几步。**0 = 不限制**（修复类工具链默认这样：模组多的整合包要逐个改）。
    int maxSteps = 0;
    /// 必须先 `workflow.submitPlan` 并通过计划审批，才能调写类工具。
    /// 内置会话是 false：计划改成「一次批准覆盖多步」的手段，不再是写操作的前提。
    bool requiresPlan = false;
    int version = 1;
    qsizetype commonPromptLength = 0;

    bool promptAvailable() const { return promptProblem.isEmpty() && !systemPrompt.isEmpty(); }
    bool restrictsTools() const { return !allowedTools.isEmpty(); }
    bool allows(const QString &toolName) const {
        if (allowedTools.isEmpty()) return true;
        if (allowedTools.contains(toolName)) return true;
        for (const QString &entry : allowedTools) {
            if (entry.endsWith(QLatin1Char('*')) && !entry.isEmpty() &&
                toolName.startsWith(entry.left(entry.size() - 1))) {
                return true;
            }
        }
        return false;
    }
};

class AgentSkillRegistry {
public:
    /// 编译进程序的会话定义：只有 `general`（旧会话里的 `crash-rescue` / `play` 读回落它）。
    static QList<AgentSkill> builtins();
    static bool contains(const QString &id);
    static AgentSkill find(const QString &id);
};
