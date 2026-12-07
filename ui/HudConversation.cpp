#include "HudConversation.hpp"

#include "AgentApprovalCard.hpp"
#include "AgentMarkdown.hpp"
#include "Animations.hpp"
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
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>

#include <algorithm>
#include <cmath>

namespace {
constexpr int kSpacing = 8;
constexpr int kBarHeight = 6;

QFont pixelFont(QFont font, int px) {
    font.setPixelSize(px);
    return font;
}

/// 对话里的一段字。用户那句垫一层淡主题色的圆角底、靠右；助手的不垫底、占满宽。
class Bubble final : public QLabel {
public:
    Bubble(bool user, QWidget *parent) : QLabel(parent), m_user(user) {
        setWordWrap(true);
        setFont(pixelFont(font(), Theme::textSize(Theme::TextRole::Body)));
        if (user) {
            setTextFormat(Qt::PlainText);
            setContentsMargins(10, 6, 10, 6);
            setTextInteractionFlags(Qt::TextSelectableByMouse);
        } else {
            setTextFormat(Qt::RichText);
            setContentsMargins(2, 0, 2, 0);
            setOpenExternalLinks(true);
            setTextInteractionFlags(Qt::TextBrowserInteraction);
            setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        }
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
            p.drawRoundedRect(QRectF(rect()), 10, 10);
        }
        QLabel::paintEvent(event);
    }

private:
    bool m_user = false;
};

/// 淡字挂应用样式表的 `wtfmlTextRole=secondary`，绘制时按当前主题取色。只写调色板留不住：真窗口样张里
/// 工具行画成了正文色。最可能的来路是换主题时 Theme::repolishWidgets 对每个控件 polish，QStyleSheetStyle
/// 先把第一次 polish 时存下的调色板还原回去，而这几行第一次 polish 早于 restyle() 着色。
void markSecondary(QLabel *label, bool on) {
    const QByteArray role = Theme::textRolePropertyName().toUtf8();
    if (label->property(role.constData()).isValid() == on) return;
    label->setProperty(role.constData(), on ? QVariant(Theme::secondaryTextRoleValue()) : QVariant());
    label->style()->unpolish(label);  // 属性变了要重算样式表
    label->style()->polish(label);
}

/// 收尾行：Failed 垫一层淡危险色，Cancelled 不垫。
class EndRow final : public QWidget {
public:
    using QWidget::QWidget;
    bool failure = false;

protected:
    void paintEvent(QPaintEvent *) override {
        if (!failure) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::tokens().dangerSoft);
        p.drawRoundedRect(QRectF(rect()), 8, 8);
    }
};
/// 「模型在忙」的小指示器（#541 U3）：不写字，放在助手回话将要长出来的位置（对话下面、左对齐、一行字高）。
/// 回话一开始出字它就收起，正文接在原位置。工具运行时的显示名只放在悬停提示里。
/// 外形是「小方」：带一双眼睛的圆角小方块，原地轻跳一下，抬眼往右上想一想，中途眨一下眼，再回正。
/// **外形只在 paintEvent 里画**，换动画只改那一个函数；时间轴按一周 2400 ms 的毫秒数 timeMs() 算。
/// 动画只在可见时跑（show 开始、hide 停止），HUD 闲着时不占 CPU；出现时只淡入 120 ms。
/// `Anim::setEnabled(false)`（测试截图）时不起动画：停在 t = 0 那一帧（眼睛睁着、平视），淡入直接落到终态。
class ThinkingIndicator final : public QWidget {
public:
    static constexpr int kWidth = 32;   ///< 固定 32 × 20 逻辑 px，换外形别越过这块
    static constexpr int kHeight = 20;
    static constexpr int kCycleMs = 2400;
    static constexpr int kFadeMs = 120;

    explicit ThinkingIndicator(QWidget *parent) : QWidget(parent) {
        setFixedSize(kWidth, kHeight);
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
    /// 换外形只改这里：在 kWidth × kHeight 的框里按 timeMs() 画。几何、关键帧与缓动见 .tongxi/209/hud-fix-shots/r3-A/mascot/README.md。
    void paintEvent(QPaintEvent *) override {
        constexpr qreal kPi = 3.14159265358979323846;
        const auto seg = [](qreal t, qreal a, qreal b) { return std::clamp((t - a) / (b - a), 0.0, 1.0); };
        const auto sine = [](qreal x) { return 0.5 - 0.5 * std::cos(kPi * x); };  // InOutSine
        const qreal t = m_t;
        // 跳：120–620 起跳落下，高 2.5 px；其余时间压扁回弹（保体积）
        const qreal hop = std::sin(kPi * seg(t, 120, 620)) * 2.5;
        qreal sy = 1.0;
        if (t < 120) {
            sy = 1 - 0.10 * std::sin(kPi * seg(t, 0, 120));
        } else if (t >= 620 && t < 760) {
            sy = 1 - 0.10 * std::sin(kPi * seg(t, 620, 760));
        } else if (t >= 760) {
            sy = 1 + 0.02 * std::sin(2 * kPi * seg(t, 760, kCycleMs));  // 极轻的呼吸
        }
        const qreal sx = 1 + (1 - sy) * 0.8;
        // 眼神：900–1100 往右上看，停到 1800，1800–2000 回正；眨眼：1350–1490
        const qreal gaze = sine(seg(t, 900, 1100)) - sine(seg(t, 1800, 2000));
        const qreal eyeH = 3.2 + (0.6 - 3.2) * std::sin(kPi * seg(t, 1350, 1490));

        const QColor accent = Theme::accentShade(Theme::AccentShade::Pure);
        QColor accentHi(accent.red() + (255 - accent.red()) * 3 / 10, accent.green() + (255 - accent.green()) * 3 / 10,
                        accent.blue() + (255 - accent.blue()) * 3 / 10);
        accentHi.setAlpha(accent.alpha());
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        // 影子：跳高时变小变淡（深色主题黑 α .35，浅色主题用正文色 α .16）
        const qreal k = hop / 2.5;
        QColor shadow = Theme::isDark() ? QColor(0, 0, 0) : Theme::tokens().text;
        shadow.setAlphaF((Theme::isDark() ? 0.35 : 0.16) * (1 - 0.5 * k));
        p.setBrush(shadow);
        const qreal rx = 6.5 * (1 - 0.3 * k);
        p.drawEllipse(QRectF(16 - rx, 18.9 - 1.1, 2 * rx, 2.2));
        // 身体：整块亮色，顶边往下 4.2·sy 起盖主色，形成一条亮一点的顶面
        const qreal w = 15 * sx, h = 15 * sy, y1 = 17.8 - hop, y0 = y1 - h;
        QPainterPath body;
        body.addRoundedRect(QRectF(16 - w / 2, y0, w, h), 3.75, 3.75);
        QPainterPath lower;
        lower.addRect(QRectF(0, y0 + 4.2 * sy, kWidth, kHeight));
        p.fillPath(body, accentHi);
        p.fillPath(body.intersected(lower), accent);
        // 眼睛：两只圆角竖条
        p.setBrush(Theme::tokens().onPrimary);
        for (const qreal ex : {16 - 3.0, 16 + 3.0}) {
            const qreal x = ex + 1.2 * gaze, y = y0 + 9.2 * sy - 1.0 * gaze;
            p.drawRoundedRect(QRectF(x - 1.0, y - eyeH / 2, 2.0, eyeH), 1.0, 1.0);
        }
    }

private:
    QVariantAnimation *m_loop = nullptr;
    QVariantAnimation *m_fade = nullptr;
    qreal m_t = 0.0;
};
}  // namespace

HudConversation::HudConversation(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("hudConversation"));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(kSpacing);
    layout->setSizeConstraint(QLayout::SetNoConstraint);

    // ---- 进度条：紧挨输入条，标题 + 右边百分比，副行是任务步骤原文 ----
    m_progress = new QWidget(this);
    m_progress->setObjectName(QStringLiteral("hudProgress"));
    auto *progress = new QVBoxLayout(m_progress);
    progress->setContentsMargins(4, 2, 4, 2);
    progress->setSpacing(4);
    m_progressTitle = new QLabel(m_progress);
    m_progressTitle->setObjectName(QStringLiteral("hudProgressTitle"));
    m_progressTitle->setFont(pixelFont(m_progressTitle->font(), Theme::textSize(Theme::TextRole::Body)));
    m_progressTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progress->addWidget(m_progressTitle);
    m_progressStep = new QLabel(m_progress);
    m_progressStep->setObjectName(QStringLiteral("hudProgressStep"));
    m_progressStep->setFont(pixelFont(m_progressStep->font(), Theme::textSize(Theme::TextRole::Caption)));
    m_progressStep->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progress->addWidget(m_progressStep);
    m_bar = new TaskProgressBar(m_progress);
    m_bar->setObjectName(QStringLiteral("hudProgressBar"));
    m_bar->setFixedHeight(kBarHeight);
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
    m_flowLayout->setSpacing(kSpacing);
    m_messages = new QWidget(m_flow);
    m_messages->setObjectName(QStringLiteral("hudMessages"));
    m_messagesLayout = new QVBoxLayout(m_messages);
    m_messagesLayout->setContentsMargins(0, 0, 0, 0);
    m_messagesLayout->setSpacing(kSpacing);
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
    m_flowLayout->addWidget(m_status, 0, Qt::AlignLeft);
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
    endLayout->setContentsMargins(12, 4, 4, 4);
    endLayout->setSpacing(8);
    m_endText = new QLabel(m_endRow);
    m_endText->setObjectName(QStringLiteral("hudEndText"));
    m_endText->setWordWrap(true);
    m_endText->setFont(pixelFont(m_endText->font(), Theme::textSize(Theme::TextRole::Caption)));
    endLayout->addWidget(m_endText, 1);
    // 和启动失败那一行同一句（同一条译文）。
    m_endExpand = new QPushButton(QCoreApplication::translate("HudWindow", "打开完整界面"), m_endRow);
    m_endExpand->setObjectName(QStringLiteral("hudEndExpand"));
    m_endExpand->setCursor(Qt::PointingHandCursor);
    Theme::markButton(m_endExpand, Theme::ButtonKind::Ghost);
    connect(m_endExpand, &QPushButton::clicked, this, &HudConversation::expandRequested);
    endLayout->addWidget(m_endExpand, 0, Qt::AlignVCenter);
    m_endRow->hide();
    m_flowLayout->addWidget(m_endRow);
    // 装好但没登录：一句话 +「登录」，和收尾行同一套版式；不垫底色。
    m_loginRow = new QWidget(m_flow);
    m_loginRow->setObjectName(QStringLiteral("hudLoginRow"));
    auto *loginLayout = new QHBoxLayout(m_loginRow);
    loginLayout->setContentsMargins(12, 4, 4, 4);
    loginLayout->setSpacing(8);
    m_loginText = new QLabel(m_loginRow);
    m_loginText->setObjectName(QStringLiteral("hudLoginText"));
    m_loginText->setWordWrap(true);
    m_loginText->setFont(pixelFont(m_loginText->font(), Theme::textSize(Theme::TextRole::Caption)));
    loginLayout->addWidget(m_loginText, 1);
    m_loginButton = new QPushButton(tr("登录"), m_loginRow);
    m_loginButton->setObjectName(QStringLiteral("hudLoginButton"));
    m_loginButton->setCursor(Qt::PointingHandCursor);
    Theme::markButton(m_loginButton, Theme::ButtonKind::Ghost);
    connect(m_loginButton, &QPushButton::clicked, this, &HudConversation::loginRequested);
    loginLayout->addWidget(m_loginButton, 0, Qt::AlignVCenter);
    m_loginRow->hide();
    m_flowLayout->addWidget(m_loginRow);
    m_scroll->setWidget(m_flow);
    m_scroll->hide();
    layout->addWidget(m_scroll);

    // 和智能体页一个规矩（AgentPage::atBottom）：原本停在底部（差 8 px 以内）才跟着新内容走，往上翻过就不拽回去。
    QScrollBar *bar = m_scroll->verticalScrollBar();
    connect(bar, &QScrollBar::rangeChanged, bar, [this, bar](int, int max) {
        if (m_stickToBottom) bar->setValue(max);
    });
    connect(bar, &QScrollBar::valueChanged, this, [this, bar](int value) {
        m_stickToBottom = bar->maximum() <= 0 || value >= bar->maximum() - 8;
    });

    for (QLabel *label : {m_progressStep, m_endText, m_loginText}) markSecondary(label, true);
    Theme::follow(this, [this]() { restyle(); });
    restyle();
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
    m_scroll->verticalScrollBar()->setValue(m_scroll->verticalScrollBar()->maximum());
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

void HudConversation::setToolStatus(const QString &displayName, bool mutating) {
    QString name = displayName.trimmed();
    if (name.endsWith(QChar(0x2026))) name.chop(1);  // 悬停提示里不带「…」
    if (!name.isEmpty() && mutating) m_toolUsed = true;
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
    m_statusClock.restart();
    m_statusPending.reset();
    m_statusHold->stop();
}

void HudConversation::hideStatus() {
    m_statusHold->stop();
    m_statusPending.reset();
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
    const int gap = progressH > 0 && flowContent ? kSpacing : 0;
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
