/**
 * @file AgentToolCard.hpp
 * @brief 工具调用卡片：工具显示名、摘要、展开详情、状态（待执行/执行中/结束/失败）。
 *        一轮里的联网调用合成一张：收起时一句话，展开后逐行列搜索词与网页，网页可点开。
 *
 * 纯界面；不执行工具、不做审批。
 */

#pragma once

#include "AgentViewTypes.hpp"

#include <QWidget>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QToolButton;

class AgentToolCard : public QWidget {
    Q_OBJECT

public:
    explicit AgentToolCard(const AgentView::ToolCard &card, QWidget *parent = nullptr);

    QString cardId() const { return m_card.id; }
    void setCard(const AgentView::ToolCard &card);
    AgentView::ToolCard card() const { return m_card; }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void refresh();
    void syncExpandedVisibility();

    AgentView::ToolCard m_card;
    QLabel *m_title = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_detail = nullptr;
    QToolButton *m_toggle = nullptr;
    QToolButton *m_rawToggle = nullptr;
    QPlainTextEdit *m_rawDetail = nullptr;
};

/// 完全访问档自动执行后的只读卡片（#317 E5）：标题「已自动执行」、工具显示名、摘要与还原按钮。
class AgentAutoExecutedCard : public QWidget {
    Q_OBJECT

public:
    explicit AgentAutoExecutedCard(const AgentView::AutoExecutedCard &card,
                                   QWidget *parent = nullptr);

    QString cardId() const { return m_card.id; }
    void setCard(const AgentView::AutoExecutedCard &card);
    AgentView::AutoExecutedCard card() const { return m_card; }

signals:
    void undoRequested(const QString &recordId);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void refresh();

    AgentView::AutoExecutedCard m_card;
    QLabel *m_heading = nullptr;
    QLabel *m_tool = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_error = nullptr;
    QPushButton *m_undoButton = nullptr;
};
