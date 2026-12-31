/**
 * @file GameAskDeck.hpp
 * @brief 游戏内提问（#204）的分步卡片：这一次游戏的几份答案、现在翻到哪一份的第几步、收没收起。
 *
 * 只是状态，不碰界面。输入是 `AgentAnswerSteps::split()` 切好的答案（流式期间反复给），翻页规则：
 * - 第 1 步写完才有得显示（`ready()`），后面的步骤写到哪显示到哪（`current().complete` 为假 = 正在写）；
 * - 前面的答案都留着：第 1 步再往前是上一份答案离开时的那一步，最后一步再往后是下一份答案；
 * - 最早那份的第 1 步再往前、最新那份写完后的最后一步再往后，收成一行（`collapsed()`）；收着时按任一方向原地打开；
 * - 新答案的第 1 步一写完就翻过去，不管正停在哪一份。
 *
 * `imageIds()` 给当前这份答案所有步骤的图片编号：只要答案里写出了编号，调用方就去下，不等翻到那一步。
 */

#pragma once

#include "agent/AgentAnswerSteps.hpp"

class GameAskDeck {
public:
    /// 新的一问：翻到它那一份（还没有内容），前面的答案留着。
    void begin();
    /// 最近一问的答案（流式期间反复调，以最近一次为准）。
    void setAnswer(const AgentAnswer &answer, bool finished);
    /// 最近一问没有答上来：去掉它那一份，回到提问时正在看的那一份。
    void drop();

    void next();
    void prev();
    void setCollapsed(bool collapsed) { m_collapsed = collapsed; }

    bool ready() const { return written(at()); }
    bool collapsed() const { return m_collapsed; }
    int answer() const { return m_at; }
    bool hasOlder() const { return m_at > 0; }
    bool hasNewer() const { return m_at + 1 < m_answers.size(); }
    int index() const { return at().index; }
    int count() const { return int(at().content.steps.size()); }
    /// 这一份还会不会有后面的步骤（没写完）。
    bool growing() const { return !at().finished; }
    bool atLast() const { return index() >= count() - 1; }
    AgentAnswerStep current() const { return at().content.steps.value(index()); }
    /// 当前这份答案里所有步骤的图片编号（按步骤顺序去重，没有是空表）。
    QStringList imageIds() const;
    /// 结论：只在第 1 步上方出；答案没有分步时它和正文是同一句，不重复给。
    QString summary() const;
    /// 来源：只在最后一步下面出。
    QString source() const { return !growing() && atLast() ? at().content.source : QString(); }

private:
    struct Answer {
        AgentAnswer content;
        bool finished = false;
        int index = 0;  ///< 离开时停在第几步
    };
    static bool written(const Answer &a) { return !a.content.steps.isEmpty() && a.content.steps.constFirst().complete; }
    Answer at() const { return m_answers.value(m_at); }

    QList<Answer> m_answers;  ///< 从早到晚
    int m_at = 0;
    int m_askedAt = 0;  ///< 最近一问提出时停在哪一份
    bool m_collapsed = false;
};
