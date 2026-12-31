/**
 * @file AgentMessageView.cpp
 * @brief 消息气泡的渲染（Markdown 全部走 AgentMarkdown 的白名单）。
 */

#include "AgentMessageView.hpp"

#include "AgentMarkdown.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QTextDocument>

#include <cmath>
#include <QLabel>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

namespace {

constexpr int kChipEdge = 40;
constexpr int kChipNameChars = 18;

QPixmap roundedChip(const QImage &image) {
    QPixmap pixmap(kChipEdge, kChipEdge);
    pixmap.fill(Qt::transparent);
    if (image.isNull()) return pixmap;
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, kChipEdge, kChipEdge), 8, 8);
    painter.setClipPath(path);
    const QImage scaled = image.scaled(kChipEdge, kChipEdge, Qt::KeepAspectRatioByExpanding,
                                       Qt::SmoothTransformation);
    painter.drawImage(QPoint((kChipEdge - scaled.width()) / 2, (kChipEdge - scaled.height()) / 2), scaled);
    return pixmap;
}

QPixmap documentChip() {
    const Theme::Tokens tokens = Theme::tokens();
    QPixmap pixmap(kChipEdge, kChipEdge);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, kChipEdge, kChipEdge), 8, 8);
    painter.fillPath(path, tokens.subtle);
    painter.drawPixmap(QPoint((kChipEdge - 20) / 2, (kChipEdge - 20) / 2),
                       VersionIcons::line(QStringLiteral("document"), 20, tokens.secondary, 1.6));
    return pixmap;
}

int countRenderedPlainChars(const QString &html) {
    if (html.isEmpty()) return 0;
    QTextDocument doc;
    doc.setHtml(html);
    const QString plain = doc.toPlainText();
    int count = 0;
    for (const QChar ch : plain) {
        if (ch == QLatin1Char('\r') || ch == QLatin1Char('\n') ||
            ch == QChar::LineSeparator || ch == QChar::ParagraphSeparator ||
            ch == QChar::ObjectReplacementCharacter) {
            continue;
        }
        if (ch.isLowSurrogate()) continue;
        ++count;
    }
    return count;
}

}  // namespace

AgentMessageView::AgentMessageView(const AgentView::Message &message, QWidget *parent)
    : QWidget(parent), m_message(message) {
    setObjectName(QStringLiteral("agentMessageView"));
    // 整行铺满对话列；自己的话是右边一块定宽气泡（宽 = 正文一行排开的宽，最多 520），
    // 这样高度按气泡宽折行，不会被父布局按整列宽量矮了截字。
    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    m_bubble = new QWidget(this);
    if (message.user) row->addStretch(1);
    row->addWidget(m_bubble, message.user ? 0 : 1);
    auto *layout = new QVBoxLayout(m_bubble);
    layout->setContentsMargins(message.user ? QMargins(16, 10, 16, 10) : QMargins());
    layout->setSpacing(4);

    m_role = new QLabel(this);
    m_role->setObjectName(QStringLiteral("agentMessageRole"));
    QFont roleFont = m_role->font();
    roleFont.setBold(true);
    m_role->setFont(Theme::textFont(roleFont, Theme::TextRole::Caption));
    m_role->setForegroundRole(QPalette::PlaceholderText);
    m_role->hide();
    layout->addWidget(m_role);

    m_reasoningToggle = new QToolButton(this);
    m_reasoningToggle->setObjectName(QStringLiteral("agentReasoningToggle"));
    m_reasoningToggle->setText(tr("思考过程"));
    m_reasoningToggle->setCheckable(true);
    m_reasoningToggle->setChecked(false);
    m_reasoningToggle->setToolButtonStyle(Qt::ToolButtonTextOnly);
    // 扁平：不留系统 QToolButton 那圈方框（悬停 / 勾上才出底）。
    m_reasoningToggle->setAutoRaise(true);
    layout->addWidget(m_reasoningToggle);
    m_reasoning = new QLabel(this);
    m_reasoning->setObjectName(QStringLiteral("agentReasoningLabel"));
    m_reasoning->setWordWrap(true);
    m_reasoning->setTextFormat(Qt::RichText);
    m_reasoning->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_reasoning->setForegroundRole(QPalette::PlaceholderText);
    m_reasoning->hide();
    // 点思考正文就折叠 / 展开（和 pi 那个手感一样）：光标变手形，悬停提示写清点一下会怎样。
    // 拖选文字不算点击 —— 按下与松开隔得太远就不动那一位（见 eventFilter）。
    m_reasoning->setToolTip(tr("折叠或展开思考过程"));
    m_reasoning->installEventFilter(this);
    layout->addWidget(m_reasoning);
    connect(m_reasoningToggle, &QToolButton::toggled, this, [this](bool checked) {
        m_reasoning->setVisible(checked);
        refreshReasoningToggle();
    });

    m_body = new QLabel(this);
    m_body->setObjectName(QStringLiteral("agentMessageBody"));
    m_body->setWordWrap(true);
    m_body->setTextFormat(Qt::RichText);
    m_body->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::LinksAccessibleByMouse);
    // `AgentMarkdown` 只产出 http/https 链接，点开交给系统浏览器。
    m_body->setOpenExternalLinks(true);
    layout->addWidget(m_body);

    // #389：附件小卡摆在正文下面；没有附件时整排收着。
    m_attachmentRow = new QWidget(m_bubble);
    m_attachmentRow->setObjectName(QStringLiteral("agentMessageAttachments"));
    auto *attachmentLayout = new QHBoxLayout(m_attachmentRow);
    attachmentLayout->setContentsMargins(0, 2, 0, 0);
    attachmentLayout->setSpacing(8);
    m_attachmentRow->hide();
    layout->addWidget(m_attachmentRow);

    auto *footer = new QHBoxLayout;
    footer->setContentsMargins(0, 0, 0, 0);
    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("agentMessageStatus"));
    m_status->setForegroundRole(QPalette::PlaceholderText);
    footer->addWidget(m_status);
    footer->addStretch(1);
    m_retry = new QPushButton(tr("重试"), this);
    m_retry->setObjectName(QStringLiteral("agentRetryButton"));
    Theme::markButton(m_retry, Theme::ButtonKind::Accent);
    m_retry->hide();
    footer->addWidget(m_retry);
    // 流中断后接着写：不丢已收到的正文，也不重放已经跑完的工具调用。
    m_continue = new QPushButton(tr("继续"), this);
    m_continue->setObjectName(QStringLiteral("agentContinueButton"));
    Theme::markButton(m_continue, Theme::ButtonKind::Accent);
    m_continue->hide();
    footer->addWidget(m_continue);
    layout->addLayout(footer);
    connect(m_retry, &QPushButton::clicked, this, [this] {
        emit retryRequested(m_message.id);
    });
    connect(m_continue, &QPushButton::clicked, this, [this] {
        emit continueRequested(m_message.id);
    });

    refresh();
}

void AgentMessageView::setMessage(const AgentView::Message &message) {
    m_message = message;
    refresh();
}

int AgentMessageView::reasoningCharCount(const QString &markdown) {
    return countRenderedPlainChars(AgentMarkdown::toHtml(markdown));
}

void AgentMessageView::refreshReasoningToggle() {
    if (m_reasoningToggle == nullptr) return;
    const bool expanded = m_reasoningToggle->isChecked();
    const int chars = m_reasoningCharCount;
    // 收起时把长度写进那行按钮里：折叠之后仍然看得出"这里有这么一段、有多长"。
    m_reasoningToggle->setText(expanded || chars == 0
                                   ? tr("思考过程")
                                   : tr("思考过程（已折叠 · %1 字）").arg(chars));
    m_reasoningToggle->setToolTip(expanded ? tr("折叠思考过程") : tr("展开思考过程"));
}

bool AgentMessageView::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_reasoning && m_reasoningToggle != nullptr) {
        if (event->type() == QEvent::MouseButtonPress) {
            auto *press = static_cast<QMouseEvent *>(event);
            if (press->button() == Qt::LeftButton) {
                m_reasoningPressed = true;
                m_reasoningPressPos = press->pos();
            }
        } else if (event->type() == QEvent::MouseButtonRelease) {
            auto *release = static_cast<QMouseEvent *>(event);
            const bool wasPress = m_reasoningPressed;
            m_reasoningPressed = false;
            // 挪开超过 4 px 当成拖选文字，不折叠（否则选字永远选不完）。
            if (wasPress && release->button() == Qt::LeftButton &&
                (release->pos() - m_reasoningPressPos).manhattanLength() <= 4) {
                m_reasoningToggle->toggle();
                return true;
            }
        } else if (event->type() == QEvent::Hide) {
            m_reasoningPressed = false;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void AgentMessageView::refreshAttachments() {
    if (m_attachmentRow == nullptr) return;
    auto *row = qobject_cast<QHBoxLayout *>(m_attachmentRow->layout());
    if (row == nullptr) return;
    while (QLayoutItem *item = row->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
    for (const AgentView::AttachmentChip &chip : m_message.attachments) {
        auto *tile = new QWidget(m_attachmentRow);
        tile->setObjectName(QStringLiteral("agentMessageAttachmentChip"));
        auto *tileLayout = new QVBoxLayout(tile);
        tileLayout->setContentsMargins(0, 0, 0, 0);
        tileLayout->setSpacing(2);
        auto *preview = new QLabel(tile);
        preview->setObjectName(QStringLiteral("agentMessageAttachmentThumb"));
        preview->setFixedSize(kChipEdge, kChipEdge);
        preview->setPixmap(chip.thumb.isNull() ? documentChip() : roundedChip(chip.thumb));
        auto *name = new QLabel(tile);
        name->setObjectName(QStringLiteral("agentMessageAttachmentName"));
        name->setFont(Theme::textFont(name->font(), Theme::TextRole::Caption));
        name->setForegroundRole(QPalette::PlaceholderText);
        name->setText(QFontMetrics(name->font()).elidedText(chip.name, Qt::ElideMiddle,
                                                            QFontMetrics(name->font()).horizontalAdvance(
                                                                QString(kChipNameChars, QLatin1Char('W')))));
        const QString tip = chip.detail.isEmpty() ? chip.name
                                                  : QStringLiteral("%1\n%2").arg(chip.name, chip.detail);
        tile->setToolTip(tip);
        tile->setAccessibleName(chip.name);
        tileLayout->addWidget(preview, 0, Qt::AlignLeft);
        tileLayout->addWidget(name, 0, Qt::AlignLeft);
        row->addWidget(tile);
    }
    row->addStretch(1);
    m_attachmentRow->setVisible(!m_message.attachments.isEmpty());
}

void AgentMessageView::refresh() {
    if (m_message.system) {
        // 本地说明行（例如「早先的对话已压缩为摘要」）：居中淡字，没有角色、状态和重试。
        m_role->hide();
        m_reasoningToggle->hide();
        m_reasoning->hide();
        m_status->hide();
        m_retry->hide();
        if (m_attachmentRow != nullptr) m_attachmentRow->hide();
        m_body->setTextFormat(Qt::PlainText);
        m_body->setAlignment(Qt::AlignCenter);
        m_body->setForegroundRole(QPalette::PlaceholderText);
        if (m_bodyMarkdown != m_message.content) {
            m_bodyMarkdown = m_message.content;
            m_body->setText(m_message.content);
        }
        m_reasoningMarkdown.clear();
        m_reasoningCharCount = 0;
        setAccessibleName(tr("说明"));
        return;
    }
    const bool user = m_message.user;
    m_body->setTextFormat(Qt::RichText);
    m_body->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_body->setForegroundRole(QPalette::WindowText);
    m_role->setText(user ? tr("你") : tr("助手"));
    setAccessibleName(m_role->text());
    // 正文没变就不重转 Markdown、不重排：只有状态或思考在涨时省下的是整段重解析。
    if (m_bodyMarkdown != m_message.content) {
        m_bodyMarkdown = m_message.content;
        m_body->setText(AgentMarkdown::toHtml(m_message.content));
    }
    refreshAttachments();
    if (user) {
        QTextDocument doc;
        doc.setDefaultFont(m_body->font());
        doc.setDocumentMargin(0);
        doc.setHtml(m_body->text());
        const int bodyWidth = int(std::ceil(doc.idealWidth())) + 32 + 4;
        const int chipWidth = m_attachmentRow != nullptr && m_attachmentRow->isVisible()
                                  ? m_attachmentRow->sizeHint().width() + 32 + 4
                                  : 0;
        m_bubble->setFixedWidth(qMin(520, qMax(bodyWidth, chipWidth)));
    }
    const bool hasReasoning = !m_message.reasoning.trimmed().isEmpty();
    m_reasoningToggle->setVisible(hasReasoning);
    if (m_reasoningMarkdown != m_message.reasoning) {
        m_reasoningMarkdown = m_message.reasoning;
        const QString reasoningHtml = AgentMarkdown::toHtml(m_message.reasoning);
        m_reasoning->setText(reasoningHtml);
        m_reasoningCharCount = countRenderedPlainChars(reasoningHtml);
    }
    if (!hasReasoning) m_reasoning->hide();
    refreshReasoningToggle();

    QString status;
    switch (m_message.status) {
    case AgentView::MessageStatus::Streaming: status = tr("正在生成…"); break;
    case AgentView::MessageStatus::Interrupted: status = tr("已中断"); break;
    case AgentView::MessageStatus::Error: status = tr("失败"); break;
    case AgentView::MessageStatus::ToolPending: status = tr("等待工具…"); break;
    case AgentView::MessageStatus::AwaitingApproval: status = tr("等待确认…"); break;
    case AgentView::MessageStatus::Complete: status.clear(); break;
    }
    if (!m_message.errorText.isEmpty()) {
        status = m_message.errorText;
    }
    m_status->setText(status);
    m_status->setVisible(!status.isEmpty());
    const bool canRetry = !user && (m_message.status == AgentView::MessageStatus::Error ||
                                    m_message.status == AgentView::MessageStatus::Interrupted);
    m_retry->setVisible(canRetry);
    // 「继续」只给「流中断、且已经收到一段正文」的那一条：没有正文可接就只能重试。
    m_continue->setVisible(!user && m_message.status == AgentView::MessageStatus::Interrupted &&
                           !m_message.content.trimmed().isEmpty());
    // 只调了工具、一个字没说的那几条不占位：联网合成一张卡后，它们会在卡下面叠出一段空白。
    const bool blank = !user && status.isEmpty() && !hasReasoning && m_message.content.trimmed().isEmpty() &&
                       m_message.attachments.isEmpty();
    if (blank) {
        hide();
    } else if (m_blank) {
        show();
    }
    m_blank = blank;
}

void AgentMessageView::paintEvent(QPaintEvent *) {
    if (!m_message.user) return;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = QRectF(m_bubble->geometry());
    // 圆角 16、右下角 4：气泡「指」向说话的一侧。
    const qreal big = 16;
    const qreal small = 4;
    QPainterPath path;
    path.moveTo(r.left() + big, r.top());
    path.arcTo(QRectF(r.right() - 2 * big, r.top(), 2 * big, 2 * big), 90, -90);
    path.arcTo(QRectF(r.right() - 2 * small, r.bottom() - 2 * small, 2 * small, 2 * small), 0, -90);
    path.arcTo(QRectF(r.left(), r.bottom() - 2 * big, 2 * big, 2 * big), 270, -90);
    path.arcTo(QRectF(r.left(), r.top(), 2 * big, 2 * big), 180, -90);
    path.closeSubpath();
    p.fillPath(path, Theme::tokens().subtle);
}
