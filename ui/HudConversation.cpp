#include "HudConversation.hpp"

#include "AgentApprovalCard.hpp"
#include "AgentMarkdown.hpp"
#include "Animations.hpp"
#include "ElidedLabel.hpp"
#include "HudMascot.hpp"
#include "HudScale.hpp"
#include "TaskProgressBar.hpp"
#include "Theme.hpp"

#include <QCoreApplication>
#include <QEasingCurve>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {
constexpr int kSpacing = 8;
constexpr int kBarHeight = 6;

/// 对话里的一段字。用户那句垫一层淡主题色的圆角底、靠右；助手的不垫底、占满宽。
class Bubble final : public QLabel {
public:
    Bubble(bool user, QWidget *parent) : QLabel(parent), m_user(user) {
        setWordWrap(true);
        if (user) {
            setTextFormat(Qt::PlainText);
            setTextInteractionFlags(Qt::TextSelectableByMouse);
        } else {
            setTextFormat(Qt::RichText);
            setOpenExternalLinks(true);
            setTextInteractionFlags(Qt::TextBrowserInteraction);
            setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        }
    }
    void setScale(qreal scale) {
        m_scale = scale;
        const int x = HudScale::px(m_user ? 10 : 2, scale), y = HudScale::px(m_user ? 6 : 0, scale);
        setContentsMargins(x, y, x, y);
        setFont(HudScale::font(font(), Theme::TextRole::Body, scale));
    }
    bool isUser() const { return m_user; }
    QString plain;  ///< 用户那句的原文（量宽用）

protected:
    void paintEvent(QPaintEvent *event) override {
        if (m_user) {
            QPainter p(this);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(Qt::NoPen);
            p.setBrush(Theme::tokens().selected);
            p.drawRoundedRect(QRectF(rect()), 10 * m_scale, 10 * m_scale);
        }
        QLabel::paintEvent(event);
    }

private:
    bool m_user = false;
    qreal m_scale = 1.0;
};

/// 淡字挂应用样式表的 `wtfmlTextRole=secondary`，绘制时按当前主题取色。只写调色板留不住：真窗口样张里
/// 工具行画成了正文色。最可能的来路是换主题时 Theme::repolishWidgets 对每个控件 polish，QStyleSheetStyle
/// 先把第一次 polish 时存下的调色板还原回去，而这几行第一次 polish 早于 restyle() 着色。
void markSecondary(QLabel *label, bool on) {
    Theme::setTextRole(label, on ? Theme::secondaryTextRoleValue() : QString());
}

/// 收尾行：Failed 垫一层淡危险色，Cancelled 不垫。
class EndRow final : public QWidget {
public:
    using QWidget::QWidget;
    bool failure = false;
    qreal scale = 1.0;

protected:
    void paintEvent(QPaintEvent *) override {
        if (!failure) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::tokens().dangerSoft);
        p.drawRoundedRect(QRectF(rect()), 8 * scale, 8 * scale);
    }
};
/// 「模型在忙」的小指示器（#541 U3）：自己不写字，放在助手回话将要长出来的位置（对话下面、左对齐、一行字高）。
/// 回话一开始出字它就收起，正文接在原位置。工具运行时的显示名只放在悬停提示里；联网时由旁边的 `m_statusLine` 写出在查什么。
/// 外形是「小方」，画法在 `HudMascot`（游戏里的小方也用它）；时间轴按一周 2400 ms 的毫秒数 timeMs() 算。
/// 动画只在可见时跑（show 开始、hide 停止），HUD 闲着时不占 CPU；出现时只淡入 120 ms。
/// `Anim::setEnabled(false)`（测试截图）时不起动画：停在 t = 0 那一帧（眼睛睁着、平视），淡入直接落到终态。
class ThinkingIndicator final : public QWidget {
public:
    static constexpr int kCycleMs = HudMascot::kCycleMs;
    static constexpr int kFadeMs = 120;

    explicit ThinkingIndicator(QWidget *parent) : QWidget(parent) {
        setScale(1.0);
        m_loop = new QVariantAnimation(this);
        m_loop->setStartValue(0.0);
        m_loop->setEndValue(qreal(kCycleMs));
        m_loop->setDuration(kCycleMs);
        m_loop->setEasingCurve(QEasingCurve::Linear);
        m_loop->setLoopCount(-1);
        connect(m_loop, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            m_t = v.toDouble();
            update();
        });
        m_fade = new QVariantAnimation(this);
        m_fade->setStartValue(0.0);
        m_fade->setEndValue(1.0);
        m_fade->setDuration(kFadeMs);
        connect(m_fade, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            if (auto *fx = qobject_cast<QGraphicsOpacityEffect *>(graphicsEffect())) fx->setOpacity(v.toDouble());
        });
        connect(m_fade, &QVariantAnimation::finished, this, [this]() { setGraphicsEffect(nullptr); });
    }

    void setScale(qreal scale) {
        m_scale = scale;
        setFixedSize(HudScale::px(HudMascot::kWidth, scale), HudScale::px(HudMascot::kHeight, scale));
        update();
    }
    /// 动画走到一周里的第几毫秒（0 ~ 2400）；绘制只读它。
    qreal timeMs() const { return m_t; }

protected:
    void showEvent(QShowEvent *event) override {
        QWidget::showEvent(event);
        if (!Anim::enabled()) return;
        m_t = 0.0;
        m_loop->start();
        setGraphicsEffect(new QGraphicsOpacityEffect(this));
        static_cast<QGraphicsOpacityEffect *>(graphicsEffect())->setOpacity(0.0);
        m_fade->start();
    }
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        m_loop->stop();
        m_fade->stop();
        setGraphicsEffect(nullptr);
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        HudMascot::paint(p, QPointF(), m_scale, m_t);
    }

private:
    QVariantAnimation *m_loop = nullptr;
    QVariantAnimation *m_fade = nullptr;
    qreal m_t = 0.0;
    qreal m_scale = 1.0;
};
}  // namespace

HudConversation::HudConversation(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("hudConversation"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSizeConstraint(QLayout::SetNoConstraint);

    // ---- 进度条：紧挨输入条，标题 + 右边百分比，副行是任务步骤原文 ----
    m_progress = new QWidget(this);
    m_progress->setObjectName(QStringLiteral("hudProgress"));
    auto *progress = new QVBoxLayout(m_progress);
    m_progressTitle = new QLabel(m_progress);
    m_progressTitle->setObjectName(QStringLiteral("hudProgressTitle"));
    m_progressTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progress->addWidget(m_progressTitle);
    m_progressStep = new QLabel(m_progress);
    m_progressStep->setObjectName(QStringLiteral("hudProgressStep"));
    m_progressStep->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progress->addWidget(m_progressStep);
    m_bar = new TaskProgressBar(m_progress);
    m_bar->setObjectName(QStringLiteral("hudProgressBar"));
    m_bar->setTextVisible(false);
    progress->addWidget(m_bar);
    m_progress->hide();
    layout->addWidget(m_progress);

    // ---- 滚动区：对话、指示器、确认卡、收尾行 ----
    m_scroll = new QScrollArea(this);
    m_scroll->setObjectName(QStringLiteral("hudConversationScroll"));
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setAutoFillBackground(false);
    m_scroll->viewport()->setAutoFillBackground(false);
    m_flow = new QWidget;
    m_flow->setObjectName(QStringLiteral("hudConversationFlow"));
    m_flow->setAutoFillBackground(false);
    m_flowLayout = new QVBoxLayout(m_flow);
    m_flowLayout->setContentsMargins(0, 0, 0, 0);
    m_messages = new QWidget(m_flow);
    m_messages->setObjectName(QStringLiteral("hudMessages"));
    m_messagesLayout = new QVBoxLayout(m_messages);
    m_messagesLayout->setContentsMargins(0, 0, 0, 0);
    m_messages->hide();
    m_flowLayout->addWidget(m_messages);
    m_status = new ThinkingIndicator(m_flow);
    m_status->setObjectName(QStringLiteral("hudThinking"));
    m_status->hide();
    // 每句至少停 statusHoldMs：到点才换成等着的那一句（更新的一句顶掉没轮到的）。
    m_statusHold = new QTimer(this);
    m_statusHold->setSingleShot(true);
    connect(m_statusHold, &QTimer::timeout, this, [this]() {
        if (m_status->isHidden() || !m_statusPending) return;
        applyStatus(*m_statusPending);
        touched();
    });
    m_statusLine = new ElidedLabel(m_flow);
    m_statusLine->setObjectName(QStringLiteral("hudStatusLine"));
    // ElidedLabel 直接按前景角色绘制。Qt 6.8 换主题后可能把 WindowText 还原为正文色。
    m_statusLine->setForegroundRole(QPalette::PlaceholderText);
    m_statusLine->setTextFormat(Qt::PlainText);
    m_statusLine->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_statusLine->hide();
    m_statusRow = new QHBoxLayout;
    m_statusRow->addWidget(m_status, 0, Qt::AlignLeft | Qt::AlignVCenter);
    m_statusRow->addWidget(m_statusLine, 1, Qt::AlignVCenter);
    m_flowLayout->addLayout(m_statusRow);
    m_card = new AgentApprovalCard(m_flow);
    m_card->hide();
    connect(m_card, &AgentApprovalCard::allowed, this, [this]() { answerApproval(true); });
    connect(m_card, &AgentApprovalCard::denied, this, [this]() { answerApproval(false); });
    connect(m_card, &AgentApprovalCard::sessionAllowed, this, [this]() { answerApproval(true, true); });
    m_flowLayout->addWidget(m_card);
    auto *end = new EndRow(m_flow);
    end->setObjectName(QStringLiteral("hudEndRow"));
    m_endRow = end;
    auto *endLayout = new QHBoxLayout(m_endRow);
    m_endText = new QLabel(m_endRow);
    m_endText->setObjectName(QStringLiteral("hudEndText"));
    m_endText->setWordWrap(true);
    endLayout->addWidget(m_endText, 1);
    // 和启动失败那一行同一句（同一条译文）。
    m_endExpand = new QPushButton(QCoreApplication::translate("HudWindow", "打开完整界面"), m_endRow);
    m_endExpand->setObjectName(QStringLiteral("hudEndExpand"));
    Theme::markButton(m_endExpand, Theme::ButtonKind::Ghost);
    connect(m_endExpand, &QPushButton::clicked, this, &HudConversation::expandRequested);
    endLayout->addWidget(m_endExpand, 0, Qt::AlignVCenter);
    m_endRow->hide();
    m_flowLayout->addWidget(m_endRow);
    // 装好但没登录：一句话 +「登录」，和收尾行同一套版式；不垫底色。
    m_loginRow = new QWidget(m_flow);
    m_loginRow->setObjectName(QStringLiteral("hudLoginRow"));
    auto *loginLayout = new QHBoxLayout(m_loginRow);
    m_loginText = new QLabel(m_loginRow);
    m_loginText->setObjectName(QStringLiteral("hudLoginText"));
    m_loginText->setWordWrap(true);
    loginLayout->addWidget(m_loginText, 1);
    m_loginButton = new QPushButton(tr("登录"), m_loginRow);
    m_loginButton->setObjectName(QStringLiteral("hudLoginButton"));
    Theme::markButton(m_loginButton, Theme::ButtonKind::Ghost);
    connect(m_loginButton, &QPushButton::clicked, this, &HudConversation::loginRequested);
    loginLayout->addWidget(m_loginButton, 0, Qt::AlignVCenter);
    m_loginRow->hide();
    m_flowLayout->addWidget(m_loginRow);
    m_scroll->setWidget(m_flow);
    m_scroll->hide();
    layout->addWidget(m_scroll);

    // 先装滚轮缓动、再挂本页过滤器：Qt 按后装先调执行，确保用户向上拨轮时先解除贴底，
    // 避免流式更新在缓动起步或 8 px 容差内把滚动条拽回底部并中止缓动。
    Anim::installSmoothWheel(m_scroll);
    QScrollBar *bar = m_scroll->verticalScrollBar();
    m_scroll->viewport()->installEventFilter(this);
    bar->installEventFilter(this);
    m_lastScrollValue = bar->value();
    connect(bar, &QScrollBar::rangeChanged, bar, [this](int, int) {
        if (m_stickToBottom) jumpScrollToBottom();
    });
    connect(bar, &QScrollBar::valueChanged, this, [this, bar](int value) {
        const int prev = m_lastScrollValue;
        m_lastScrollValue = value;
        if (m_programmaticScroll) return;
        const int max = bar->maximum();
        if (max <= 0) {
            m_stickToBottom = true;
        } else if (value < prev) {
            if (value < max) m_stickToBottom = false;
        } else if (value > prev) {
            if (value >= max - 8) m_stickToBottom = true;
        }
    });

    for (QLabel *label : {m_progressStep, m_endText, m_loginText, static_cast<QLabel *>(m_statusLine)}) markSecondary(label, true);
    setScale(1.0);
    Theme::follow(this, [this]() { restyle(); });
    restyle();
}

void HudConversation::setScale(qreal scale) {
    m_scale = scale;
    const auto px = [scale](int value) { return HudScale::px(value, scale); };
    for (QLayout *column : {layout(), static_cast<QLayout *>(m_flowLayout), static_cast<QLayout *>(m_messagesLayout),
                            static_cast<QLayout *>(m_statusRow), m_endRow->layout(), m_loginRow->layout()})
        column->setSpacing(px(kSpacing));
    for (QWidget *row : {m_endRow, m_loginRow}) row->layout()->setContentsMargins(px(12), px(4), px(4), px(4));
    m_progress->layout()->setContentsMargins(px(4), px(2), px(4), px(2));
    m_progress->layout()->setSpacing(px(4));
    m_bar->setFixedHeight(px(kBarHeight));
    m_progressTitle->setFont(HudScale::font(m_progressTitle->font(), Theme::TextRole::Body, scale));
    for (QLabel *small : {m_progressStep, static_cast<QLabel *>(m_statusLine), m_endText, m_loginText})
        small->setFont(HudScale::font(small->font(), Theme::TextRole::Caption, scale));
    HudScale::setBodyFont({m_endExpand, m_loginButton}, scale);
    static_cast<ThinkingIndicator *>(m_status)->setScale(scale);
    static_cast<EndRow *>(m_endRow)->scale = scale;
    for (QLabel *bubble : std::as_const(m_bubbles)) static_cast<Bubble *>(bubble)->setScale(scale);
    m_card->setScale(scale);
}

void HudConversation::restyle() {
    const Theme::Tokens t = Theme::tokens();
    const auto tone = [](QLabel *label, const QColor &color) {
        QPalette pal = label->palette();
        pal.setColor(QPalette::WindowText, color);
        label->setPalette(pal);
    };
    tone(m_progressTitle, t.text);
    tone(m_progressStep, t.secondary);
    tone(m_loginText, t.secondary);
    tone(m_endText, static_cast<EndRow *>(m_endRow)->failure ? Theme::textTone(t.dangerInk, t.danger) : t.secondary);
    for (QLabel *bubble : std::as_const(m_bubbles)) tone(bubble, t.text);
    update();
}

bool HudConversation::hasContent() const {
    return !m_messages->isHidden() || !m_status->isHidden() || !m_card->isHidden() || !m_endRow->isHidden() ||
           !m_loginRow->isHidden() || !m_progress->isHidden();
}

void HudConversation::setState(HudAgentState state) {
    if (m_state == state) return;
    m_state = state;
    emit stateChanged(state);
}

void HudConversation::touched() { emit contentChanged(); }

void HudConversation::clearSegment() {
    for (QLabel *bubble : std::as_const(m_bubbles)) {
        QWidget *row = bubble->parentWidget();  // 用户那句外面套着一层靠右的行
        (row != m_messages ? row : bubble)->deleteLater();
        (row != m_messages ? row : bubble)->hide();
    }
    m_bubbles.clear();
    m_messages->hide();
    hideStatus();
    m_card->hide();
    m_endRow->hide();
    m_progress->hide();
    m_progressKind = Progress::None;
    m_toolUsed = false;
    m_launchSucceeded = false;
    m_modelError.clear();
}

void HudConversation::beginTurn() {
    if (hudAgentSegmentOver(m_state)) clearSegment();
    m_stopRequested = false;
    m_toolUsed = false;
    m_launchSucceeded = false;
    m_modelError.clear();
    m_stickToBottom = true;  // 用户刚说了一句：回到底部看回话
    jumpScrollToBottom();
    if (m_state != HudAgentState::Confirming) {
        setState(HudAgentState::Thinking);
        showStatus(QString());  // 回车当下就有反应，不等流式信号
    }
}

void HudConversation::reset() {
    clearSegment();
    m_streaming = false;
    m_stopRequested = false;
    setState(HudAgentState::Idle);
    touched();
}

void HudConversation::upsertMessage(const AgentView::Message &message) {
    const QString key = message.id.isEmpty() ? QStringLiteral("#%1").arg(m_bubbles.size()) : message.id;
    QLabel *label = m_bubbles.value(key);
    auto *bubble = static_cast<Bubble *>(label);
    if (bubble == nullptr) {
        bubble = new Bubble(message.user, m_messages);
        bubble->setScale(m_scale);
        bubble->setObjectName(message.user ? QStringLiteral("hudUserLine") : QStringLiteral("hudAssistantLine"));
        if (message.user) {
            auto *row = new QWidget(m_messages);
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->addStretch(1);
            bubble->setParent(row);
            rowLayout->addWidget(bubble);
            m_messagesLayout->addWidget(row);
            row->show();  // addWidget 只排了个异步 show：赶在它之前量高度会把这一行漏掉
        } else {
            m_messagesLayout->addWidget(bubble);
        }
        m_bubbles.insert(key, bubble);
        QPalette pal = bubble->palette();
        pal.setColor(QPalette::WindowText, Theme::tokens().text);
        bubble->setPalette(pal);
    }
    const QString content = message.content.trimmed();
    if (message.user) {
        bubble->plain = content;
        bubble->setText(content);
    } else {
        bubble->setText(AgentMarkdown::toHtml(message.content));
        if (!content.isEmpty()) hideStatus();  // 出字了：状态行让位给正文，不等停留
    }
    bubble->setVisible(!content.isEmpty());
    m_messages->setVisible(std::any_of(m_bubbles.cbegin(), m_bubbles.cend(),
                                       [](const QLabel *b) { return !b->isHidden(); }));
    if (!message.user && message.status == AgentView::MessageStatus::Error) {
        m_modelError = message.errorText.isEmpty() ? content : message.errorText;
        if (!m_streaming) {
            setFailed(m_modelError);
            return;
        }
    }
    touched();
}

void HudConversation::setToolStatus(const QString &displayName, bool mutating, bool spelledOut) {
    QString name = displayName.trimmed();
    if (name.endsWith(QChar(0x2026))) name.chop(1);  // 悬停提示里不带「…」
    if (!name.isEmpty() && mutating) m_toolUsed = true;
    if (spelledOut) m_spelledOut = name;
    showStatus(name);  // 空串 = 工具跑完，回到只有动画、没有提示的「想着」
}

void HudConversation::setStatusHoldMs(int ms) { m_statusHoldMs = qMax(0, ms); }

void HudConversation::showStatus(const QString &tool) {
    // 确认卡、进度、收尾行在场时它们就是当前的状态，不再叠指示器。
    if (!m_card->isHidden() || !m_progress->isHidden() || !m_endRow->isHidden()) return;
    if (m_status->isHidden()) {
        applyStatus(tool);
        m_status->show();
        touched();
        return;
    }
    if (m_status->toolTip() == tool) {  // 最新一句就是正在显示的这句：等着的那句作废
        m_statusPending.reset();
        m_statusHold->stop();
        return;
    }
    const int left = m_statusHoldMs - int(m_statusClock.elapsed());
    if (left <= 0) {
        applyStatus(tool);
        touched();
        return;
    }
    m_statusPending = tool;  // 每句至少停够时长；期间来了多句，只留最新的
    m_statusHold->start(left);
}

void HudConversation::applyStatus(const QString &tool) {
    m_status->setToolTip(tool);
    m_statusLine->setText(tool);
    m_statusLine->setVisible(!tool.isEmpty() && tool == m_spelledOut);
    m_statusClock.restart();
    m_statusPending.reset();
    m_statusHold->stop();
}

void HudConversation::hideStatus() {
    m_statusHold->stop();
    m_statusPending.reset();
    m_statusLine->hide();
    m_status->hide();  // 收起优先于停留；调用方各自会 touched()
}

void HudConversation::showApproval(const QJsonObject &request) {
    m_card->setRequest(request);
    m_card->show();
    hideStatus();
    m_progressName = request.value(QStringLiteral("play")).toObject().value(QStringLiteral("instanceName")).toString();
    setState(HudAgentState::Confirming);
    touched();
}

void HudConversation::hideApproval() {
    if (m_card->isHidden()) return;
    m_card->hide();
    if (m_state == HudAgentState::Confirming) {
        setState(m_streaming ? HudAgentState::Thinking : HudAgentState::Asking);
        if (m_streaming) showStatus(QString());
    }
    touched();
}

void HudConversation::answerApproval(bool approved, bool session) {
    if (m_card->isHidden()) return;
    const bool play = m_card->isPlayMode();
    m_card->hide();
    if (session) {
        emit approvalSessionAllowed();
    } else {
        emit approvalAnswered(approved);
    }
    if (approved && play) {
        // 批准即「安装 + 启动」：进度先摆「排队中」，真进度由 setInstallProgress 接着更新。
        setInstallProgress(m_progressName, QString(), 0, true);
        return;
    }
    setState(HudAgentState::Thinking);  // 取消：模型收到 denied，接着问改哪项
    showStatus(QString());
    touched();
}

void HudConversation::markStopRequested() { m_stopRequested = true; }

void HudConversation::setStreaming(bool streaming) {
    // 本来就没在流式时再来的「不忙」（新会话 updateHeader 那一发）不算收尾，别把回车时亮的小方收掉。
    if (!streaming && !m_streaming) return;
    m_streaming = streaming;
    if (streaming) {
        if (m_progressKind == Progress::None && m_state != HudAgentState::Confirming) setState(HudAgentState::Thinking);
        emit stateChanged(m_state);
        return;
    }
    hideStatus();
    if (m_state == HudAgentState::Thinking) {
        if (m_stopRequested) {
            setState(HudAgentState::Cancelled);
        } else if (!m_modelError.isEmpty()) {
            setFailed(m_modelError);
            return;
        } else {
            setState(HudAgentState::Asking);
        }
    }
    emit stateChanged(m_state);  // ▷ / 停止跟着换
}

void HudConversation::showProgressStep(const QString &step) {
    // 步骤小字里可能带句末百分比（Java 下载那句「正在下载 Java 21… 37%」，任务中心要看）；HUD 只流光，不显示数字。
    static const QRegularExpression trailingPercent(QStringLiteral(R"(\s*\d{1,3}%$)"));
    QString text = step;
    text.remove(trailingPercent);
    m_progressStep->setText(text);
    m_progressStep->setVisible(!text.isEmpty());
}

void HudConversation::setInstallProgress(const QString &instanceName, const QString &step, int percent, bool waiting) {
    Q_UNUSED(percent);
    m_progressKind = Progress::Install;
    m_launchSucceeded = false;
    m_progressName = instanceName;
    m_progressTitle->setText(waiting ? tr("排队中") : tr("安装 %1").arg(instanceName));
    showProgressStep(step);
    m_bar->setRange(0, 0);  // HUD 一律流光：百分比会从 60% 一下跳到 100%，看着不协调（percent 不用）
    m_progress->show();
    m_endRow->hide();
    hideStatus();
    setState(HudAgentState::Installing);
    touched();
}

void HudConversation::setLaunchProgress(const QString &instanceName, const QString &step, int percent) {
    Q_UNUSED(percent);
    m_progressKind = Progress::Launch;
    m_launchSucceeded = false;
    m_progressName = instanceName;
    m_progressTitle->setText(tr("启动 %1").arg(instanceName));
    showProgressStep(step);
    m_bar->setRange(0, 0);
    m_progress->show();
    m_endRow->hide();
    hideStatus();
    setState(HudAgentState::Launching);
    touched();
}

void HudConversation::setLaunchResult(bool started, const QString &reason) {
    if (!started) {
        setFailed(reason);
        return;
    }
    m_progress->hide();
    m_progressKind = Progress::None;
    hideStatus();
    m_launchSucceeded = true;
    setState(HudAgentState::Done);
    touched();
}

void HudConversation::showEnd(const QString &text, bool failure) {
    static_cast<EndRow *>(m_endRow)->failure = failure;
    hideStatus();
    m_endText->setText(text);
    markSecondary(m_endText, !failure);  // 失败那行用危险色（restyle 里写调色板）
    m_endExpand->setVisible(failure);
    m_endRow->show();
    restyle();
}

void HudConversation::setFailed(const QString &reason) {
    m_progress->hide();
    m_progressKind = Progress::None;
    m_launchSucceeded = false;
    m_card->hide();
    showEnd(reason, true);
    setState(HudAgentState::Failed);
    touched();
}

void HudConversation::setInstallCancelled() {
    m_progress->hide();
    m_progressKind = Progress::None;
    m_launchSucceeded = false;
    showEnd(tr("已取消安装。"), false);
    setState(HudAgentState::Cancelled);
    touched();
}

void HudConversation::setLaunchNeedsLogin(const QString &name) {
    Q_UNUSED(name);
    m_progress->hide();
    m_progressKind = Progress::None;
    m_launchSucceeded = false;
    m_loginText->setText(tr("尚未登录账号"));
    m_loginRow->show();
    hideStatus();
    setState(HudAgentState::Done);
    touched();
}

void HudConversation::clearLaunchNeedsLogin() {
    if (m_loginRow->isHidden()) return;
    m_loginRow->hide();
    touched();
}

void HudConversation::showNotice(const QString &text) {
    showEnd(text, false);
    touched();
}

int HudConversation::fitHeight(int width, int maxHeight) {
    const auto flowHeight = [this](int w) {
        // 用户那句：按原文量宽，太长才折行（QLabel 自己估的宽会折得太早）。
        for (QLabel *label : std::as_const(m_bubbles)) {
            auto *bubble = static_cast<Bubble *>(label);
            if (!bubble->isUser()) continue;
            const QMargins m = bubble->contentsMargins();
            const int natural = bubble->fontMetrics().horizontalAdvance(bubble->plain) + m.left() + m.right() + 2;
            bubble->setFixedWidth(qMin(natural, w * 4 / 5));
        }
        m_flowLayout->invalidate();
        return m_flowLayout->hasHeightForWidth() ? m_flowLayout->totalHeightForWidth(w)
                                                 : m_flowLayout->totalSizeHint().height();
    };
    const bool flowContent = !m_messages->isHidden() || !m_status->isHidden() || !m_card->isHidden() ||
                             !m_endRow->isHidden() || !m_loginRow->isHidden();
    int progressH = 0;
    if (!m_progress->isHidden()) {
        m_progress->layout()->activate();
        progressH = m_progress->sizeHint().height();
    }
    const int gap = progressH > 0 && flowContent ? HudScale::px(kSpacing, m_scale) : 0;
    const int avail = qMax(0, maxHeight - progressH - gap);
    int flowH = flowContent ? flowHeight(width) : 0;
    const bool over = flowH > avail;
    if (over) flowH = flowHeight(width - m_scroll->verticalScrollBar()->sizeHint().width());
    // 滚动条按这里量的结果定死：交给 AsNeeded 的话，内容由矮变高时旧高度先逼出滚动条、正文变窄折行变多，
    // 放得下也收不回去。
    m_scroll->setVerticalScrollBarPolicy(over ? Qt::ScrollBarAlwaysOn : Qt::ScrollBarAlwaysOff);
    const int scrollH = qMin(flowH, avail);
    m_scroll->setVisible(flowContent);
    m_scroll->setFixedHeight(scrollH);
    const int total = progressH + gap + scrollH;
    setFixedSize(width, total);
    return total;
}

void HudConversation::jumpScrollToBottom() {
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

bool HudConversation::eventFilter(QObject *watched, QEvent *event) {
    if (m_scroll != nullptr &&
        (watched == m_scroll->viewport() || watched == m_scroll->verticalScrollBar()) &&
        event->type() == QEvent::Wheel) {
        const auto *wheel = static_cast<QWheelEvent *>(event);
        if (wheel->modifiers() == Qt::NoModifier) {
            QScrollBar *bar = m_scroll->verticalScrollBar();
            const int dy = !wheel->pixelDelta().isNull() ? wheel->pixelDelta().y()
                                                         : wheel->angleDelta().y();
            if (bar != nullptr && bar->maximum() > bar->minimum()) {
                if (dy > 0) {
                    m_stickToBottom = false;
                } else if (dy < 0 && bar->value() >= bar->maximum() - 8) {
                    m_stickToBottom = true;
                }
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}
