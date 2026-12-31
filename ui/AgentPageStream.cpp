/**
 * @file AgentPageStream.cpp
 * @brief 智能体页的对话流：消息、工具卡、审批卡、长会话窗口与滚动（见 AgentPage.hpp）。
 */

#include "AgentPage.hpp"
#include "AgentPageParts.hpp"

#include "AgentApprovalCard.hpp"
#include "AgentMessageView.hpp"
#include "AgentToolCard.hpp"

#include <QCoreApplication>
#include <QJsonObject>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

using namespace AgentPageParts;

void AgentPage::insertStreamWidget(QWidget *widget) {
    // 流的顺序：空状态 · 消息 / 工具卡 / 审批卡 … · 系统提示 · 弹簧。新来的插在系统提示前面。
    m_messageLayout->insertWidget(m_messageLayout->indexOf(m_notice), widget);
}

int AgentPage::anchoredInsertIndex(const QString &afterMessageId) const {
    const int tail = m_messageLayout->indexOf(m_notice);
    if (afterMessageId.isEmpty()) return tail;
    AgentMessageView *anchorView = m_views.value(afterMessageId, nullptr);
    if (anchorView == nullptr) {
        // 锚点消息被长会话窗口折在前面时，不把旧卡堆到最新消息之后。
        const int idx = messageIndex(afterMessageId);
        if (idx >= 0 && idx < m_visibleFrom) return streamStartIndex();
        return tail;
    }
    int pos = m_messageLayout->indexOf(anchorView);
    if (pos < 0) return tail;
    ++pos;
    // 同一条消息后挂着多张卡时，按先后排在同锚点卡片之后。
    while (pos < tail) {
        QLayoutItem *item = m_messageLayout->itemAt(pos);
        QWidget *w = item != nullptr ? item->widget() : nullptr;
        if (w == nullptr || w->property("afterMessageId").toString() != afterMessageId) break;
        ++pos;
    }
    return pos;
}

void AgentPage::setMessages(const QList<AgentView::Message> &messages) {
    clearMessages();
    m_allMessages = messages;
    m_visibleFrom = qMax(0, messages.size() - kMessageWindow);
    for (int i = m_visibleFrom; i < m_allMessages.size(); ++i) {
        renderMessage(m_allMessages.at(i), streamStartIndex() + (i - m_visibleFrom));
    }
    updateLoadEarlier();
    updateEmptyState();
    scrollToLatest();
}

void AgentPage::upsertMessage(const AgentView::Message &message) {
    // 直接落地的那一份更晚：把攒着的旧正文取消掉，否则下一轮会把界面写回旧样子。
    m_pendingMessages.remove(message.id);
    int index = messageIndex(message.id);
    if (index < 0) {
        m_allMessages.append(message);
        index = m_allMessages.size() - 1;
    } else {
        m_allMessages[index] = message;
    }
    if (index < m_visibleFrom) {
        // 窗口外的旧消息只更新数据；等用户点「显示更早的消息」再画。
        updateLoadEarlier();
        return;
    }
    AgentMessageView *view = viewFor(message.id);
    if (view == nullptr) {
        renderMessage(message, -1);
        // 自己说的话靠右一块淡底气泡，助手的话铺满（样张 .msg.me / .msg.ai）。
    } else {
        view->setMessage(message);
    }
    trimVisibleWindow();
    updateLoadEarlier();
    updateEmptyState();
    scrollToLatestIfSticky();
}

void AgentPage::upsertMessageBatched(const AgentView::Message &message) {
    if (message.id.isEmpty()) return;
    m_pendingMessages.insert(message.id, message);
    if (m_messageFlushQueued) return;
    m_messageFlushQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_messageFlushQueued = false;
        flushBatchedMessages();
    });
}

void AgentPage::flushBatchedMessages() {
    if (m_pendingMessages.isEmpty()) return;
    // 只处理这一次取到的那几份：处理期间新来的继续攒着，下一轮再排。
    const QHash<QString, AgentView::Message> pending = m_pendingMessages;
    m_pendingMessages.clear();
    for (const AgentView::Message &message : pending) upsertMessage(message);
}

void AgentPage::removeMessage(const QString &messageId) {
    m_pendingMessages.remove(messageId);
    const int index = messageIndex(messageId);
    if (index >= 0) {
        m_allMessages.removeAt(index);
        if (index < m_visibleFrom) m_visibleFrom -= 1;
        m_visibleFrom = qBound(0, m_visibleFrom, m_allMessages.size());
    }
    AgentMessageView *view = m_views.take(messageId);
    if (view != nullptr) {
        m_messageLayout->removeWidget(view);
        view->deleteLater();
    }
    updateLoadEarlier();
    updateEmptyState();
}

void AgentPage::clearMessages() {
    // 攒着的那几份属于上一份列表，不能在两份会话之间落地。
    m_pendingMessages.clear();
    const auto views = m_views;
    m_views.clear();
    for (AgentMessageView *view : views) {
        m_messageLayout->removeWidget(view);
        view->hide();
        view->setParent(nullptr);
        view->deleteLater();
    }
    m_allMessages.clear();
    m_visibleFrom = 0;
    clearToolCards();
    clearAutoExecutedCards();
    hideApproval();
    updateLoadEarlier();
    updateEmptyState();
}

int AgentPage::messageIndex(const QString &messageId) const {
    for (int i = 0; i < m_allMessages.size(); ++i) {
        if (m_allMessages.at(i).id == messageId) return i;
    }
    return -1;
}

int AgentPage::streamStartIndex() const {
    // 流里的顺序：空状态 · 更早按钮 · 消息/工具卡/审批卡 … · 系统提示 · 弹簧。
    const int anchor = m_messageLayout->indexOf(m_loadEarlier);
    return anchor >= 0 ? anchor + 1 : 1;
}

void AgentPage::renderMessage(const AgentView::Message &message, int layoutIndex) {
    AgentMessageView *view = new AgentMessageView(message, m_messageHost);
    connect(view, &AgentMessageView::retryRequested, this, &AgentPage::retryRequested);
    connect(view, &AgentMessageView::continueRequested, this, &AgentPage::continueRequested);
    m_views.insert(message.id, view);
    if (layoutIndex < 0) {
        insertStreamWidget(view);
    } else {
        m_messageLayout->insertWidget(layoutIndex, view);
    }
}

void AgentPage::trimVisibleWindow() {
    // 只在末尾追加时回收最老的已渲染消息，保持窗口大小；用户点「显示更早的消息」补回来的
    // 那一段在下一次追加时同样会被回收，避免长会话越滚越慢。
    while (m_allMessages.size() - m_visibleFrom > kMessageWindow) {
        const QString oldest = m_allMessages.at(m_visibleFrom).id;
        AgentMessageView *view = m_views.take(oldest);
        if (view != nullptr) {
            m_messageLayout->removeWidget(view);
            view->deleteLater();
        }
        m_visibleFrom += 1;
    }
}

void AgentPage::updateLoadEarlier() {
    if (m_loadEarlier == nullptr) return;
    const int hidden = m_visibleFrom;
    m_loadEarlier->setVisible(hidden > 0);
    if (hidden > 0) {
        m_loadEarlier->setText(
            QCoreApplication::translate("AgentPage", "显示更早的 %1 条消息").arg(hidden));
    }
}

void AgentPage::loadEarlier() {
    if (m_visibleFrom <= 0) return;
    QScrollBar *bar = m_scroll != nullptr ? m_scroll->verticalScrollBar() : nullptr;
    const int beforeValue = bar != nullptr ? bar->value() : 0;
    const int beforeMax = bar != nullptr ? bar->maximum() : 0;
    const int from = qMax(0, m_visibleFrom - kMessageWindow);
    // 从旧到新插到现有窗口之前：插完顺序仍是 m_allMessages 的顺序。
    for (int i = from; i < m_visibleFrom; ++i) {
        renderMessage(m_allMessages.at(i), streamStartIndex() + (i - from));
    }
    m_visibleFrom = from;
    updateLoadEarlier();
    // 内容向上长高：按滚动范围长大的量平移同样的距离，阅读位置不动、也不跳回底部。
    if (m_scroll != nullptr) {
        QScrollBar *bar = m_scroll->verticalScrollBar();
        m_messageHost->layout()->activate();
        const int grown = bar->maximum() - beforeMax;
        m_stickyBottom = false;
        m_programmaticScroll = true;
        bar->setValue(qBound(0, beforeValue + qMax(0, grown), bar->maximum()));
        m_programmaticScroll = false;
        m_lastScrollValue = bar->value();
    }
}

void AgentPage::setToolCards(const QList<AgentView::ToolCard> &cards) {
    clearToolCards();
    for (const AgentView::ToolCard &card : cards) upsertToolCard(card);
}

void AgentPage::upsertToolCard(const AgentView::ToolCard &card) {
    AgentToolCard *view = m_toolCards.value(card.id, nullptr);
    if (view == nullptr) {
        view = new AgentToolCard(card, m_messageHost);
        view->setProperty("afterMessageId", card.afterMessageId);
        m_toolCards.insert(card.id, view);
        m_messageLayout->insertWidget(anchoredInsertIndex(card.afterMessageId), view);
    } else {
        view->setCard(card);
    }
    updateEmptyState();
    scrollToLatestIfSticky();
}

void AgentPage::clearToolCards() {
    const auto cards = m_toolCards;
    m_toolCards.clear();
    for (AgentToolCard *card : cards) {
        m_messageLayout->removeWidget(card);
        card->hide();
        card->setParent(nullptr);
        card->deleteLater();
    }
    updateEmptyState();
}

void AgentPage::setAutoExecutedCards(const QList<AgentView::AutoExecutedCard> &cards) {
    clearAutoExecutedCards();
    for (const AgentView::AutoExecutedCard &card : cards) upsertAutoExecutedCard(card);
}

void AgentPage::upsertAutoExecutedCard(const AgentView::AutoExecutedCard &card) {
    if (card.id.isEmpty()) return;
    AgentAutoExecutedCard *view = m_autoExecutedCards.value(card.id, nullptr);
    if (view == nullptr) {
        view = new AgentAutoExecutedCard(card, m_messageHost);
        connect(view, &AgentAutoExecutedCard::undoRequested, this,
                &AgentPage::autoExecutedUndoRequested);
        m_autoExecutedCards.insert(card.id, view);
        // 优先紧跟在同 id（call.id）的工具卡之后；无对应工具卡时按 afterMessageId 插回原位。
        if (AgentToolCard *pairedTool = m_toolCards.value(card.id, nullptr);
            pairedTool != nullptr) {
            const int toolPos = m_messageLayout->indexOf(pairedTool);
            const QString anchor = !card.afterMessageId.isEmpty()
                                       ? card.afterMessageId
                                       : pairedTool->property("afterMessageId").toString();
            view->setProperty("afterMessageId", anchor);
            if (toolPos >= 0) {
                m_messageLayout->insertWidget(toolPos + 1, view);
            } else {
                m_messageLayout->insertWidget(anchoredInsertIndex(anchor), view);
            }
        } else {
            view->setProperty("afterMessageId", card.afterMessageId);
            m_messageLayout->insertWidget(anchoredInsertIndex(card.afterMessageId), view);
        }
    } else {
        view->setCard(card);
    }
    updateEmptyState();
    scrollToLatestIfSticky();
}

void AgentPage::clearAutoExecutedCards() {
    const auto cards = m_autoExecutedCards;
    m_autoExecutedCards.clear();
    for (AgentAutoExecutedCard *card : cards) {
        m_messageLayout->removeWidget(card);
        card->hide();
        card->setParent(nullptr);
        card->deleteLater();
    }
    updateEmptyState();
}

void AgentPage::showApproval(const QJsonObject &request) {
    if (m_approvalCard == nullptr) {
        m_approvalCard = new AgentApprovalCard(m_messageHost);
        connect(m_approvalCard, &AgentApprovalCard::allowed, this,
                &AgentPage::approvalAllowed);
        connect(m_approvalCard, &AgentApprovalCard::denied, this,
                &AgentPage::approvalDenied);
        connect(m_approvalCard, &AgentApprovalCard::sessionAllowed, this,
                &AgentPage::approvalSessionAllowed);
        insertStreamWidget(m_approvalCard);
    }
    m_approvalCard->setRequest(request);
    m_approvalCard->show();
    scrollToLatestIfSticky();
}

void AgentPage::hideApproval() {
    if (m_approvalCard == nullptr) return;
    m_messageLayout->removeWidget(m_approvalCard);
    m_approvalCard->hide();
    m_approvalCard->deleteLater();
    m_approvalCard = nullptr;
}

bool AgentPage::atBottom() const {
    if (m_scroll == nullptr) return true;
    const QScrollBar *bar = m_scroll->verticalScrollBar();
    return bar->maximum() <= 0 || bar->value() >= bar->maximum() - 8;
}

void AgentPage::jumpScrollToBottom() {
    if (m_scroll == nullptr) return;
    QScrollBar *bar = m_scroll->verticalScrollBar();
    if (bar == nullptr || bar->isSliderDown()) return;
    if (bar->value() == bar->maximum()) {
        m_lastScrollValue = bar->value();
        return;
    }
    m_programmaticScroll = true;
    bar->setValue(bar->maximum());
    m_programmaticScroll = false;
    m_lastScrollValue = bar->value();
}

void AgentPage::scheduleScrollToBottom() {
    if (m_scrollToLatestQueued) return;
    m_scrollToLatestQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_scrollToLatestQueued = false;
        if (m_scroll == nullptr || !m_stickyBottom) return;
        jumpScrollToBottom();
    });
}

void AgentPage::scrollToLatest() {
    m_stickyBottom = true;
    scheduleScrollToBottom();
}

void AgentPage::scrollToLatestIfSticky() {
    if (!m_stickyBottom) return;
    scheduleScrollToBottom();
}

AgentMessageView *AgentPage::viewFor(const QString &messageId) {
    return m_views.value(messageId, nullptr);
}
