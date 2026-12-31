/**
 * @file AgentToolCard.cpp
 * @brief 工具卡片的渲染。
 */

#include "AgentToolCard.hpp"
#include "AgentPanelPaint.hpp"

#include "Theme.hpp"

#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextOption>
#include <QToolButton>
#include <QVBoxLayout>

namespace {
constexpr int kRawDetailMaxHeight = 220;
constexpr int kRawDetailFramePadding = 18;

/// 联网卡的明细：左列写做了什么，右列是搜索词或网页。标题来自网页，一律转义。
QString webDetailHtml(const QList<AgentView::WebStep> &steps) {
    const Theme::Tokens t = Theme::tokens();
    const auto tinted = [](const QString &text, const QColor &ink) {
        return QStringLiteral("<span style=\"color:%1\">%2</span>").arg(ink.name(QColor::HexArgb), text.toHtmlEscaped());
    };
    QString html = QStringLiteral("<table cellspacing=\"0\" cellpadding=\"0\">");
    for (const AgentView::WebStep &step : steps) {
        const bool unread = !step.search && !step.note.isEmpty();
        const QString label = step.search ? AgentToolCard::tr("搜索")
                              : unread    ? AgentToolCard::tr("未读到")
                                          : AgentToolCard::tr("读取");
        QString body = step.text.toHtmlEscaped();
        if (!step.url.isEmpty()) body = QStringLiteral("<a href=\"%1\">%2</a>").arg(step.url.toHtmlEscaped(), body);
        if (!step.note.isEmpty()) body += QStringLiteral("<p style=\"margin:2px 0 0 0\">%1</p>").arg(tinted(step.note, t.secondary));
        html += QStringLiteral("<tr><td style=\"white-space:nowrap; padding:2px 14px 2px 0\">%1</td>"
                               "<td style=\"padding:2px 0\">%2</td></tr>")
                    .arg(tinted(label, unread ? Theme::textTone(t.warnInk, t.warn) : t.secondary), body);
    }
    return html + QStringLiteral("</table>");
}
}  // namespace

AgentToolCard::AgentToolCard(const AgentView::ToolCard &card, QWidget *parent)
    : QWidget(parent), m_card(card) {
    setObjectName(QStringLiteral("agentToolCard"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 8, 12, 8);
    layout->setSpacing(4);
    auto *header = new QHBoxLayout;
    header->setContentsMargins(0, 0, 0, 0);
    m_title = new QLabel(this);
    m_title->setObjectName(QStringLiteral("agentToolTitle"));
    QFont titleFont = m_title->font();
    titleFont.setBold(true);
    m_title->setFont(Theme::textFont(titleFont, Theme::TextRole::Caption));
    header->addWidget(m_title);
    m_summary = new QLabel(this);
    m_summary->setObjectName(QStringLiteral("agentToolSummary"));
    m_summary->setWordWrap(true);
    m_summary->setForegroundRole(QPalette::PlaceholderText);
    header->addWidget(m_summary, 1);
    m_toggle = new QToolButton(this);
    m_toggle->setObjectName(QStringLiteral("agentToolToggle"));
    m_toggle->setText(tr("详情"));
    m_toggle->setCheckable(true);
    m_toggle->setAutoRaise(true);
    // 还没有明细时也占着位置：结果回来按钮出现，卡片不变高。
    QSizePolicy togglePolicy = m_toggle->sizePolicy();
    togglePolicy.setRetainSizeWhenHidden(true);
    m_toggle->setSizePolicy(togglePolicy);
    header->addWidget(m_toggle);
    layout->addLayout(header);
    m_detail = new QLabel(this);
    m_detail->setObjectName(QStringLiteral("agentToolDetail"));
    m_detail->setWordWrap(true);
    m_detail->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);
    m_detail->setOpenExternalLinks(true);
    m_detail->hide();
    layout->addWidget(m_detail);
    m_rawToggle = new QToolButton(this);
    m_rawToggle->setObjectName(QStringLiteral("agentToolRawToggle"));
    m_rawToggle->setText(tr("原始数据"));
    m_rawToggle->setCheckable(true);
    m_rawToggle->setAutoRaise(true);
    m_rawToggle->hide();
    layout->addWidget(m_rawToggle, 0, Qt::AlignLeft);
    m_rawDetail = new QPlainTextEdit(this);
    m_rawDetail->setObjectName(QStringLiteral("agentToolRawDetail"));
    m_rawDetail->setReadOnly(true);
    QFont rawFont =
        Theme::textFont(QFontDatabase::systemFont(QFontDatabase::FixedFont), Theme::TextRole::Caption);
    rawFont.setStyleHint(QFont::Monospace);
    rawFont.setFixedPitch(true);
    m_rawDetail->setFont(rawFont);
    m_rawDetail->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_rawDetail->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    m_rawDetail->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_rawDetail->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_rawDetail->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_rawDetail->hide();
    layout->addWidget(m_rawDetail);
    connect(m_toggle, &QToolButton::toggled, this, [this](bool on) {
        if (!on) m_rawToggle->setChecked(false);
        syncExpandedVisibility();
    });
    connect(m_rawToggle, &QToolButton::toggled, this, [this](bool) { syncExpandedVisibility(); });
    refresh();
    // 联网明细里嵌的是色值，换主题时重写一遍。
    Theme::follow(this, [this] {
        if (!m_card.web.isEmpty()) m_detail->setText(webDetailHtml(m_card.web));
    });
}

void AgentToolCard::setCard(const AgentView::ToolCard &card) {
    m_card = card;
    refresh();
}

void AgentToolCard::syncExpandedVisibility() {
    const bool expanded = m_toggle->isChecked();
    const bool hasDetail = !m_card.detail.isEmpty() || !m_card.web.isEmpty();
    const bool hasRaw = !m_card.rawDetail.isEmpty();
    m_detail->setVisible(expanded && hasDetail);
    m_rawToggle->setVisible(expanded && hasRaw);
    m_rawDetail->setVisible(expanded && hasRaw && m_rawToggle->isChecked());
}

void AgentToolCard::refresh() {
    m_title->setText(m_card.title);
    m_summary->setText(m_card.summary);
    QString status;
    switch (m_card.status) {
    case AgentView::ToolCardStatus::Pending: status = tr("待执行"); break;
    case AgentView::ToolCardStatus::Running: status = tr("执行中…"); break;
    case AgentView::ToolCardStatus::Done: status = tr("已完成"); break;
    case AgentView::ToolCardStatus::Error: status = tr("失败"); break;
    case AgentView::ToolCardStatus::Cancelled: status = tr("已取消"); break;
    }
    const QString suffix = status.isEmpty() ? QString() : QStringLiteral(" · ") + status;
    if (!suffix.isEmpty() && !m_summary->text().endsWith(suffix)) {
        m_summary->setText(m_card.summary + suffix);
    }
    // 联网卡只有一句话，做完、在做都写在那一句里；状态只在没做成时补上。
    const bool web = m_card.id.startsWith(QLatin1String("web:"));
    m_title->setWordWrap(web);
    if (web) {
        const bool stopped = m_card.status == AgentView::ToolCardStatus::Error ||
                             m_card.status == AgentView::ToolCardStatus::Cancelled;
        m_title->setText(stopped ? m_card.title + suffix : m_card.title);
    }
    m_summary->setVisible(!web);
    m_detail->setTextFormat(m_card.web.isEmpty() ? Qt::AutoText : Qt::RichText);
    m_detail->setText(m_card.web.isEmpty() ? m_card.detail : webDetailHtml(m_card.web));
    m_rawDetail->setPlainText(m_card.rawDetail);
    const int lineHeight = QFontMetrics(m_rawDetail->font()).lineSpacing();
    const int lines = qMax(2, m_rawDetail->document()->blockCount());
    m_rawDetail->setFixedHeight(qBound(lineHeight * 2 + kRawDetailFramePadding,
                                       lineHeight * lines + kRawDetailFramePadding, kRawDetailMaxHeight));
    const bool hasAnyDetail = !m_card.detail.isEmpty() || !m_card.web.isEmpty() || !m_card.rawDetail.isEmpty();
    m_toggle->setVisible(hasAnyDetail);
    if (!hasAnyDetail) m_toggle->setChecked(false);
    if (m_card.rawDetail.isEmpty()) m_rawToggle->setChecked(false);
    syncExpandedVisibility();
}

void AgentToolCard::paintEvent(QPaintEvent *) {
    paintAgentSoftPanel(this, 10);
}

AgentAutoExecutedCard::AgentAutoExecutedCard(const AgentView::AutoExecutedCard &card,
                                             QWidget *parent)
    : QWidget(parent), m_card(card) {
    setObjectName(QStringLiteral("agentAutoExecutedCard"));
    setProperty("recordId", card.id);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(4);

    auto *header = new QHBoxLayout;
    header->setContentsMargins(0, 0, 0, 0);
    header->setSpacing(8);
    m_heading = new QLabel(tr("已自动执行"), this);
    m_heading->setObjectName(QStringLiteral("agentAutoExecutedTitle"));
    QFont headingFont = Theme::textFont(m_heading->font(), Theme::TextRole::Caption);
    headingFont.setWeight(QFont::DemiBold);
    m_heading->setFont(headingFont);
    header->addWidget(m_heading);
    header->addStretch(1);

    m_undoButton = new QPushButton(this);
    m_undoButton->setObjectName(QStringLiteral("agentAutoExecutedUndoButton"));
    Theme::markButton(m_undoButton, Theme::ButtonKind::Ghost);
    connect(m_undoButton, &QPushButton::clicked, this, [this] {
        if (!m_card.undone && m_card.canUndo) emit undoRequested(m_card.id);
    });
    header->addWidget(m_undoButton);
    layout->addLayout(header);

    m_tool = new QLabel(this);
    m_tool->setObjectName(QStringLiteral("agentAutoExecutedTool"));
    QFont toolFont = Theme::textFont(m_tool->font(), Theme::TextRole::Body);
    toolFont.setWeight(QFont::DemiBold);
    m_tool->setFont(toolFont);
    m_tool->setWordWrap(true);
    layout->addWidget(m_tool);

    m_summary = new QLabel(this);
    m_summary->setObjectName(QStringLiteral("agentAutoExecutedSummary"));
    m_summary->setWordWrap(true);
    m_summary->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(m_summary);

    m_error = new QLabel(this);
    m_error->setObjectName(QStringLiteral("agentAutoExecutedError"));
    m_error->setWordWrap(true);
    m_error->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_error->hide();
    layout->addWidget(m_error);

    const auto applyTheme = [this] {
        const Theme::Tokens t = Theme::tokens();
        m_heading->setStyleSheet(
            QStringLiteral("color: %1;")
                .arg(Theme::textTone(t.accentInk, t.deep).name(QColor::HexArgb)));
        m_tool->setStyleSheet(QStringLiteral("color: %1;").arg(t.text.name(QColor::HexArgb)));
        m_summary->setStyleSheet(
            QStringLiteral("color: %1;").arg(t.secondary.name(QColor::HexArgb)));
        m_error->setStyleSheet(
            QStringLiteral("color: %1;")
                .arg(Theme::textTone(t.dangerInk, t.danger).name(QColor::HexArgb)));
    };
    applyTheme();
    Theme::follow(this, applyTheme);
    refresh();
}

void AgentAutoExecutedCard::setCard(const AgentView::AutoExecutedCard &card) {
    m_card = card;
    setProperty("recordId", card.id);
    refresh();
}

void AgentAutoExecutedCard::refresh() {
    m_tool->setText(m_card.displayName.isEmpty() ? m_card.toolName : m_card.displayName);
    m_summary->setText(m_card.summary);
    m_summary->setVisible(!m_card.summary.isEmpty());

    const bool showButton = m_card.canUndo || m_card.undone;
    m_undoButton->setVisible(showButton);
    if (m_card.undone) {
        m_undoButton->setText(tr("已还原"));
        m_undoButton->setEnabled(false);
    } else if (m_card.canUndo) {
        m_undoButton->setText(m_card.undoLabel.isEmpty() ? tr("还原") : m_card.undoLabel);
        m_undoButton->setEnabled(true);
    }

    m_error->setText(m_card.errorText);
    m_error->setVisible(!m_card.errorText.isEmpty());
}

void AgentAutoExecutedCard::paintEvent(QPaintEvent *) {
    paintAgentSoftPanel(this, 10);
}
