/**
 * @file GameAskDeck.cpp
 * @brief 分步卡片的翻页（规则见头文件）。
 */

#include "agent/GameAskDeck.hpp"

#include <algorithm>

void GameAskDeck::begin() {
    m_askedAt = m_at;
    m_answers.append(Answer());
    m_at = int(m_answers.size()) - 1;
}

void GameAskDeck::setAnswer(const AgentAnswer &answer, bool finished) {
    if (m_answers.isEmpty()) return;
    Answer &latest = m_answers.last();
    const bool before = written(latest);
    latest.content = answer;
    latest.finished = finished;
    latest.index = std::clamp(latest.index, 0, std::max(0, int(answer.steps.size()) - 1));
    if (before || !written(latest)) return;
    m_at = int(m_answers.size()) - 1;
    m_collapsed = false;
}

void GameAskDeck::drop() {
    if (m_answers.isEmpty()) return;
    m_answers.removeLast();
    if (m_at == m_answers.size()) m_at = m_askedAt;
}

QString GameAskDeck::summary() const {
    const Answer now = at();
    const bool untitled = now.content.steps.size() == 1 && now.content.steps.constFirst().title.isEmpty();
    return now.index > 0 || untitled ? QString() : now.content.summary;
}

QStringList GameAskDeck::imageIds() const {
    QStringList ids;
    for (const AgentAnswerStep &step : at().content.steps) {
        if (!step.imageId.isEmpty() && !ids.contains(step.imageId)) ids.append(step.imageId);
    }
    return ids;
}

void GameAskDeck::next() {
    if (!ready()) return;
    if (m_collapsed) m_collapsed = false;
    else if (!atLast()) ++m_answers[m_at].index;
    else if (hasNewer()) ++m_at;
    else if (!growing()) m_collapsed = true;
}

void GameAskDeck::prev() {
    if (!ready()) {  // 新的一问还没写出来：先回去看前一份
        if (!hasOlder()) return;
        --m_at;
        m_collapsed = false;
    } else if (m_collapsed) {
        m_collapsed = false;
    } else if (index() > 0) {
        --m_answers[m_at].index;
    } else if (hasOlder()) {
        --m_at;
    } else {
        m_collapsed = true;
    }
}
