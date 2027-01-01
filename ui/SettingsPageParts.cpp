#include "SettingsPageParts.hpp"

#include "Animations.hpp"
#include "InputSizing.hpp"
#include "MainWindowPageLayout.hpp"
#include "Popups.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"

#include <QAbstractButton>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QEnterEvent>
#include <QEvent>
#include <QFontMetrics>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QTextDocument>
#include <QPropertyAnimation>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>
#include <QWheelEvent>

using namespace MainWindowPageLayout;

namespace SettingsParts {
namespace {

constexpr int kRadiusGroup = Theme::groupRadius();  // --r-pop：分组首尾行的外圆角
constexpr int kRadiusInner = 0;   // 行与行之间不留缝也不切角：分组淡底连成一块

QFont uiFont(int pixel, QFont::Weight weight = QFont::Normal) {
    QFont font = QApplication::font();
    font.setPixelSize(pixel);
    font.setWeight(weight);
    return font;
}

QColor accentText() {
    const Theme::Tokens t = Theme::tokens();
    return Theme::textTone(t.accentInk, t.deep);
}

/// 四角半径各自给定的圆角矩形。
QPainterPath cornerPath(const QRectF &r, qreal tl, qreal tr, qreal br, qreal bl) {
    QPainterPath p;
    p.moveTo(r.left() + tl, r.top());
    p.lineTo(r.right() - tr, r.top());
    p.arcTo(QRectF(r.right() - 2 * tr, r.top(), 2 * tr, 2 * tr), 90, -90);
    p.lineTo(r.right(), r.bottom() - br);
    p.arcTo(QRectF(r.right() - 2 * br, r.bottom() - 2 * br, 2 * br, 2 * br), 0, -90);
    p.lineTo(r.left() + bl, r.bottom());
    p.arcTo(QRectF(r.left(), r.bottom() - 2 * bl, 2 * bl, 2 * bl), 270, -90);
    p.lineTo(r.left(), r.top() + tl);
    p.arcTo(QRectF(r.left(), r.top(), 2 * tl, 2 * tl), 180, -90);
    p.closeSubpath();
    return p;
}

/// 标签旁的 ⓘ：只给它挂 tooltip，不可点。
class InfoDot : public QWidget {
public:
    explicit InfoDot(const QString &tip, QWidget *parent) : QWidget(parent) {
        setFixedSize(16, 16);
        setToolTip(tip);
        setAccessibleName(QCoreApplication::translate("SettingsParts", "说明"));
        setAccessibleDescription(tip);
        setCursor(Qt::WhatsThisCursor);
        setProperty("settingsInfoDot", true);
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        QColor ink = Theme::tokens().secondary;
        ink.setAlphaF(0.8);
        p.setPen(QPen(ink, 1.2));
        p.drawEllipse(QRectF(1.5, 1.5, 13, 13));
        p.setFont(uiFont(11, QFont::DemiBold));
        p.drawText(QRectF(0, 0, 16, 16), Qt::AlignCenter, QStringLiteral("i"));
    }
};

QString savedToastText() {
    return QCoreApplication::translate("SettingsParts", "已保存");
}

}  // namespace

// ---------------------------------------------------------------------------
// SettingsRow
// ---------------------------------------------------------------------------

SettingsRow::SettingsRow(const RowSpec &spec, QWidget *control, QWidget *parent)
    : QWidget(parent), m_spec(spec), m_control(control) {
    setProperty("settingsItemRow", true);
    setAttribute(Qt::WA_Hover, true);
    setMinimumHeight(52);

    m_grid = new QGridLayout(this);
    m_grid->setContentsMargins(14, 9, 14, 9);
    m_grid->setHorizontalSpacing(24);
    m_grid->setVerticalSpacing(10);
    m_grid->setColumnStretch(0, 1);

    m_left = new QWidget(this);
    m_left->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    if (spec.label.isEmpty() && spec.help.isEmpty() && spec.tip.isEmpty()) m_left->hide();
    auto *leftLayout = new QVBoxLayout(m_left);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(2);
    auto *top = new QHBoxLayout;
    top->setContentsMargins(0, 0, 0, 0);
    top->setSpacing(6);
    m_label = new QLabel(spec.label, m_left);
    m_label->setProperty("settingsItemLabel", true);
    m_label->setWordWrap(true);
    m_label->setFont(uiFont(14));
    if (!spec.labelUrl.isEmpty()) {
        // 人名即链接：调色板 `Link` 是主题强调色（见 Theme.cpp），Qt 自己画手型光标、
        // 处理键盘回车；`toHtmlEscaped()` 防账号里的 `&` / `<` 被当成标记。
        m_label->setTextFormat(Qt::RichText);
        m_label->setText(QStringLiteral("<a href=\"%1\">%2</a>")
                             .arg(spec.labelUrl.toHtmlEscaped(), spec.label.toHtmlEscaped()));
        m_label->setOpenExternalLinks(true);
        m_label->setTextInteractionFlags(Qt::TextBrowserInteraction);
        m_label->setFocusPolicy(Qt::StrongFocus);
        m_label->setAccessibleName(spec.label);
        m_label->setToolTip(spec.labelUrl);
    }
    m_label->ensurePolished();
    m_label->setMaximumWidth(m_label->fontMetrics().horizontalAdvance(spec.label) + 2);
    top->addWidget(m_label, 100, Qt::AlignVCenter);  // 吃到一行宽为止，行再窄才换行
    if (!spec.tip.isEmpty()) top->addWidget(new InfoDot(spec.tip, m_left), 0, Qt::AlignVCenter);
    top->addStretch(1);
    leftLayout->addLayout(top);
    if (!spec.help.isEmpty()) {
        auto *help = new QLabel(spec.help, m_left);
        help->setProperty("settingsHelp", true);
        help->setWordWrap(true);
        help->setFont(uiFont(Theme::textSize(Theme::TextRole::Caption)));
        markTextRole(help, Theme::secondaryTextRoleValue());
        leftLayout->addWidget(help);
    }

    m_cell = new QWidget(this);
    auto *cellLayout = new QHBoxLayout(m_cell);
    cellLayout->setContentsMargins(0, 0, 0, 0);
    cellLayout->setSpacing(0);
    control->setParent(m_cell);
    cellLayout->addWidget(control);
    if (auto *combo = qobject_cast<QComboBox *>(control)) {
        // 列宽固定 220：下拉框不能被自身文字撑出这一列。
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->setMinimumContentsLength(6);
        combo->setMinimumWidth(0);
    }
    if (spec.placement == Placement::Column) {
        control->setSizePolicy(QSizePolicy::Expanding, control->sizePolicy().verticalPolicy());
        control->setMinimumWidth(0);
        // 占位文字比控件列还长（译文）就放宽这一格；中文短，不起作用。
        if (auto *edit = qobject_cast<QLineEdit *>(control)) {
            edit->ensurePolished();
            const int wanted = edit->fontMetrics().horizontalAdvance(edit->placeholderText()) +
                               InputSizing::kHorizontalChrome;
            if (wanted > kControlColumn) edit->setMinimumWidth(wanted);
        }
    }

    m_hoverAnim = new QVariantAnimation(this);
    m_hoverAnim->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_hoverAnim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_hover = v.toReal();
        update();
    });
    place();
}

void SettingsRow::place() {
    m_grid->removeWidget(m_left);
    m_grid->removeWidget(m_cell);
    const bool below = m_stacked || m_spec.placement == Placement::Wide;
    auto *cellLayout = qobject_cast<QHBoxLayout *>(m_cell->layout());
    if (below) {
        m_grid->addWidget(m_left, 0, 0, 1, 2);
        // Column / Wide 行不设对齐：铺满行宽，Column 由 m_cell 的最大宽 320 封顶（对齐为空时靠左）。
        m_grid->addWidget(m_cell, 1, 0, 1, 2, m_spec.placement == Placement::Natural ? Qt::AlignLeft : Qt::Alignment());
        if (m_spec.placement == Placement::Column) {
            m_cell->setMinimumWidth(kControlColumn);
            m_cell->setMaximumWidth(kStackedControlMax);
        } else {
            m_cell->setMinimumWidth(0);
            m_cell->setMaximumWidth(QWIDGETSIZE_MAX);
        }
        // Column 行的控件铺满那一列；Natural 行靠左。
        if (cellLayout) cellLayout->setAlignment(m_control, m_spec.placement == Placement::Natural ? Qt::AlignLeft : Qt::Alignment());
    } else {
        m_grid->addWidget(m_left, 0, 0, Qt::AlignVCenter);
        m_grid->addWidget(m_cell, 0, 1, Qt::AlignRight | Qt::AlignVCenter);
        if (m_spec.placement == Placement::Column) {
            m_cell->setFixedWidth(qMax(kControlColumn, m_control->minimumWidth()));
        } else {
            m_cell->setMinimumWidth(0);
            m_cell->setMaximumWidth(QWIDGETSIZE_MAX);
        }
        if (cellLayout) cellLayout->setAlignment(m_control, m_spec.placement == Placement::Natural ? Qt::AlignRight : Qt::Alignment());
    }
    m_grid->invalidate();
}

void SettingsRow::setStacked(bool stacked) {
    if (stacked == m_stacked) return;
    m_stacked = stacked;
    setProperty("settingsRowStacked", stacked);
    place();
}

void SettingsRow::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    setStacked(width() < kStackBelow);
}

void SettingsRow::enterEvent(QEnterEvent *event) {
    QWidget::enterEvent(event);
    m_hoverAnim->stop();
    if (Anim::enabled()) {
        m_hoverAnim->setDuration(100);
        m_hoverAnim->setStartValue(m_hover);
        m_hoverAnim->setEndValue(1.0);
        m_hoverAnim->start();
    } else {
        m_hover = 1;
        update();
    }
}

void SettingsRow::leaveEvent(QEvent *event) {
    QWidget::leaveEvent(event);
    m_hoverAnim->stop();
    if (Anim::enabled()) {
        m_hoverAnim->setDuration(160);
        m_hoverAnim->setStartValue(m_hover);
        m_hoverAnim->setEndValue(0.0);
        m_hoverAnim->start();
    } else {
        m_hover = 0;
        update();
    }
}

void SettingsRow::paintEvent(QPaintEvent *) {
    const bool dark = Theme::isDark();
    const QColor fill = Theme::groupFill(m_hover);
    int index = 0;
    int count = 1;
    SettingsGroup::position(this, &index, &count);
    const qreal top = index == 0 ? kRadiusGroup : kRadiusInner;
    const qreal bottom = index == count - 1 ? kRadiusGroup : kRadiusInner;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawPath(cornerPath(QRectF(rect()), top, top, bottom, bottom));
    // 行间分隔：缩进 14 的一像素底色差（深色压暗、浅色压暗），不画描边。
    if (index > 0) {
        QColor divider(0, 0, 0);
        divider.setAlphaF(dark ? 0.16 : 0.07);
        p.setBrush(divider);
        p.drawRect(QRectF(14, 0, width() - 28, 1));
    }
}

// ---------------------------------------------------------------------------
// SettingsGroup
// ---------------------------------------------------------------------------

SettingsGroup::SettingsGroup(const QString &title, QWidget *parent, bool showTitle) : QWidget(parent), m_title(title) {
    setProperty("settingsSectionTitle", title);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    m_header = new QHBoxLayout;
    m_header->setContentsMargins(0, 0, 0, 0);
    auto *titleLabel = new QLabel(title, this);
    titleLabel->setVisible(showTitle);
    markTextRole(titleLabel, Theme::sectionTitleTextRoleValue());
    titleLabel->setFont(uiFont(16, QFont::DemiBold));
    m_header->addWidget(titleLabel);
    m_header->addStretch(1);
    layout->addLayout(m_header);
    m_rows = new QWidget(this);
    m_rowsLayout = new QVBoxLayout(m_rows);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(0);
    layout->addWidget(m_rows);
}

SettingsRow *SettingsGroup::addRow(const RowSpec &spec, QWidget *control) {
    // 开关一律按自身尺寸靠右摆，防止误传 Column 把药丸拉成长条。
    RowSpec effective = spec;
    if (qobject_cast<ToggleSwitch *>(control) != nullptr) {
        effective.placement = Placement::Natural;
    }
    auto *row = new SettingsRow(effective, control, m_rows);
    m_rowsLayout->addWidget(row);
    return row;
}

void SettingsGroup::setHeaderNote(QWidget *note) {
    note->setParent(this);
    m_header->insertWidget(1, note);
}

void SettingsGroup::setHeaderAction(QWidget *action) {
    action->setParent(this);
    m_header->addWidget(action, 0, Qt::AlignVCenter);
}

void SettingsGroup::position(const QWidget *row, int *index, int *count) {
    *index = 0;
    *count = 1;
    const QWidget *host = row->parentWidget();
    if (host == nullptr || host->layout() == nullptr) return;
    QLayout *layout = host->layout();
    int visible = 0;
    int mine = 0;
    for (int i = 0; i < layout->count(); ++i) {
        const QWidget *w = layout->itemAt(i)->widget();
        if (w == nullptr || w->isHidden()) continue;
        if (w == row) mine = visible;
        ++visible;
    }
    *index = mine;
    *count = qMax(1, visible);
    // 折叠体夹在同一组里：它里面的行接着外面的行画，只在它是组里最后一块时收底边圆角。
    const QVariant nested = host->property(nestedRowsProperty());
    if (nested.isValid()) {
        *index += 1;
        *count += nested.toBool() ? 1 : 2;
    }
}

// ---------------------------------------------------------------------------
// SlidingTabs
// ---------------------------------------------------------------------------

namespace {

/// 页签条那几档尺寸（设计稿 r2，别改）：条高 36、胶囊高 30、胶囊离条边 3、页签间隔 2、
/// 页签宽 = 文字宽 + 28。
constexpr int kTabsHeight = 36;
constexpr int kCapsuleInset = 3;
constexpr int kCapsuleHeight = 30;
constexpr int kTabTextPad = 28;
constexpr int kTabGap = 2;

QFont tabsFont() { return uiFont(14, QFont::Medium); }

}  // namespace

SlidingTabs::SlidingTabs(QWidget *parent) : QTabBar(parent) {
    setFocusPolicy(Qt::TabFocus);
    // 焦点环只在键盘操作时画（F1）：由 Theme 那个焦点过滤器按"最后一次输入是不是键盘"挂 wtfmlKeyboardFocus。
    setProperty("wtfmlFocusRingOwner", true);
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    // 基类多出来的几样全关掉：不画底线、页签不拉伸、文字不省略、不要滚轮按钮。
    // 滚轮切页由 wheelEvent() 吃掉，文字里的 `&` 由 event() 挡住（不当助记符快捷键）。
    setDrawBase(false);
    setExpanding(false);
    setElideMode(Qt::ElideNone);
    setUsesScrollButtons(false);
    m_anim = new QVariantAnimation(this);
    Anim::finishOnDisable(m_anim);
    m_anim->setDuration(Theme::segmentSlideMs());
    m_anim->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_indicator = v.toRectF();
        update();
    });
    // 滑块挂在「当前页变了」这一条上：程序调 setCurrentIndex、鼠标点页签、键盘左右都只走它。
    // 第一次 addTab 时基类也会发一次 currentChanged(0)：那时整条还没上屏，滑块直接落在第 0 个上。
    connect(this, &QTabBar::currentChanged, this, [this](int index) {
        const QRectF target = capsuleRect(index);
        m_anim->stop();
        if (Anim::enabled() && isVisible()) {
            m_anim->setStartValue(m_indicator);
            m_anim->setEndValue(target);
            m_anim->start();
        } else {
            m_indicator = target;
        }
        update();
    });
}

QRect SlidingTabs::capsuleRect(int index) const {
    if (index < 0 || index >= count()) return QRect();
    const QFontMetrics fm(tabsFont());
    int x = kCapsuleInset;
    for (int i = 0; i < count(); ++i) {
        const int w = fm.horizontalAdvance(tabText(i)) + kTabTextPad;
        if (i == index) return QRect(x, kCapsuleInset, w, kCapsuleHeight);
        x += w + kTabGap;
    }
    return QRect();
}

QSize SlidingTabs::tabSizeHint(int index) const {
    // 基类按这个尺寸排页签、认鼠标点的是哪一个（`tabRect()` 就是它），读屏报的位置也是它。
    // 点击区是「胶囊外扩 1px、上下 3px」摊平成拼满整条的一格格：首尾两个页签各多吃条边那 3px
    // 内缩，中间的只多两边各 1px。各格加起来正好等于 sizeHint() 的整条宽。
    if (index < 0 || index >= count()) return QSize();
    const QRect capsule = capsuleRect(index);
    if (capsule.isNull()) return QSize();
    const int extra = count() == 1 ? 2 * kCapsuleInset : (index == 0 || index == count() - 1 ? 4 : 2);
    return QSize(capsule.width() + extra, kTabsHeight);
}

QSize SlidingTabs::sizeHint() const {
    if (count() == 0) return QSize(0, kTabsHeight);
    const QRect last = capsuleRect(count() - 1);
    return QSize(last.right() + 1 + kCapsuleInset, kTabsHeight);
}

void SlidingTabs::tabInserted(int index) {
    QTabBar::tabInserted(index);
    // 页签多了整条要宽一截；已经落定的滑块跟着当前页走（位置的算法变了）。
    updateGeometry();
    if (m_anim->state() != QAbstractAnimation::Running) m_indicator = capsuleRect(currentIndex());
    update();
}

bool SlidingTabs::event(QEvent *event) {
    // 基类给带 `&` 的页签文字抓助记符快捷键（Alt + 那个字母会切页）；这里文字原样画，不吃助记符。
    if (event->type() == QEvent::Shortcut) return false;
    return QTabBar::event(event);
}

void SlidingTabs::wheelEvent(QWheelEvent *event) {
    // 滚轮不切页（基类默认会切）：和改之前一样，滚轮往上交给页面。
    event->ignore();
}

void SlidingTabs::mouseMoveEvent(QMouseEvent *event) {
    const int i = tabAt(event->position().toPoint());
    if (i != m_hover) {
        m_hover = i;
        update();
    }
}

void SlidingTabs::leaveEvent(QEvent *) {
    m_hover = -1;
    update();
}

void SlidingTabs::resizeEvent(QResizeEvent *event) {
    QTabBar::resizeEvent(event);
    if (m_anim->state() != QAbstractAnimation::Running) m_indicator = capsuleRect(currentIndex());
}

void SlidingTabs::paintEvent(QPaintEvent *) {
    const Theme::Tokens t = Theme::tokens();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(t.hover);
    p.drawRoundedRect(QRectF(rect()), 12, 12);
    p.setBrush(t.selected);
    p.drawRoundedRect(m_indicator, 9, 9);
    p.setFont(tabsFont());
    const int current = currentIndex();
    for (int i = 0; i < count(); ++i) {
        p.setPen(i == current ? accentText() : (i == m_hover ? t.text : t.secondary));
        p.drawText(capsuleRect(i), Qt::AlignCenter, tabText(i));
    }
    // 鼠标点页签后焦点会被 Qt 从藏起来的那一页挪到这儿 —— 只认键盘到达，不然整条外面一圈绿框。
    if (hasFocus() && property("wtfmlKeyboardFocus").toBool()) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(Theme::focusRingColor(palette()), Theme::focusRingWidth()));
        const qreal half = Theme::focusRingInset();
        p.drawRoundedRect(QRectF(rect()).adjusted(half, half, -half, -half), 11, 11);
    }
}

// ---------------------------------------------------------------------------
// FoldMotion
// ---------------------------------------------------------------------------

namespace {

/// 把已经排队的版面请求当场处理完（父链上每一层各占一轮，4 轮够用）。
void settleLayouts() {
    for (int i = 0; i < 4; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
}

/// 找包含 @p widget 的最近外层竖向滚动区（且开启了竖向滚动条）。
QScrollArea *enclosingScrollArea(QWidget *widget) {
    for (QWidget *p = widget != nullptr ? widget->parentWidget() : nullptr; p != nullptr; p = p->parentWidget()) {
        if (auto *scroll = qobject_cast<QScrollArea *>(p)) {
            QWidget *content = scroll->widget();
            if (content != nullptr && (content == widget || content->isAncestorOf(widget)) &&
                scroll->verticalScrollBarPolicy() != Qt::ScrollBarAlwaysOff &&
                scroll->verticalScrollBar() != nullptr) {
                return scroll;
            }
        }
    }
    return nullptr;
}

/// 折叠块展开后要把内容露出来所需的目标滚动值；内容本已完全在视口内时返回 -1（不滚）。
/// 整块比视口高时把标题行顶到视口上沿，否则把整块底边带 16px 余量滚进视口。
int revealScrollTarget(QScrollArea *scroll, QWidget *header, QWidget *body, int expectedBodyHeight) {
    if (scroll == nullptr || body == nullptr || expectedBodyHeight <= 0) return -1;
    QWidget *content = scroll->widget();
    QWidget *viewport = scroll->viewport();
    QScrollBar *vbar = scroll->verticalScrollBar();
    if (content == nullptr || viewport == nullptr || vbar == nullptr) return -1;
    const int viewH = viewport->height();
    if (viewH <= 0) return -1;
    const int viewTop = vbar->value();
    const int viewBottom = viewTop + viewH;
    QWidget *topAnchor = header != nullptr ? header : body;
    const int headerTop = topAnchor->mapTo(content, QPoint(0, 0)).y();
    const int bodyTop = body->mapTo(content, QPoint(0, 0)).y();
    const int fullBottom = bodyTop + expectedBodyHeight;
    constexpr int kRevealMargin = 16;
    if (headerTop >= viewTop && fullBottom <= viewBottom) return -1;  // 本来就完全看得见：不滚
    if (fullBottom <= viewBottom) return -1;
    const int sectionHeight = (fullBottom + kRevealMargin) - headerTop;
    const int target = sectionHeight <= viewH ? (fullBottom + kRevealMargin) - viewH
                                              : qMax(0, headerTop - kRevealMargin);
    return target > viewTop ? target : -1;
}

} // namespace

FoldMotion::FoldMotion(QWidget *body, bool fillsSpace, QWidget *header)
    : QObject(body), m_body(body), m_header(header), m_open(!body->isHidden()), m_fillsSpace(fillsSpace) {
    m_anim = new QPropertyAnimation(m_body, "maximumHeight", this);
    Anim::finishOnDisable(m_anim);
    m_anim->setDuration(200);
    m_anim->setEasingCurve(QEasingCurve::OutCubic);
}

void FoldMotion::setOpen(bool open, bool animate) {
    if (open == m_open) return;
    m_open = open;
    m_anim->stop();
    m_anim->disconnect(this);
    const QPointer<QScrollArea> scroll =
        open && animate && m_autoScroll ? enclosingScrollArea(m_body) : nullptr;
    const auto settle = [this, open, animate, scroll] {
        m_body->setMaximumHeight(QWIDGETSIZE_MAX);
        m_body->setVisible(open);
        settleLayouts();
        if (open && animate && !scroll.isNull() && scroll->isVisible()) {
            const int target = revealScrollTarget(scroll, m_header, m_body, m_body->height());
            QScrollBar *vbar = scroll->verticalScrollBar();
            if (target > vbar->value()) {
                Anim::smoothScrollTo(vbar, target, 120);
            }
        }
        emit settled(open);
    };
    QWidget *host = m_body->parentWidget();
    if (!animate || !Anim::enabled() || host == nullptr || !host->isVisible() || m_body->layout() == nullptr) {
        settle();
        return;
    }
    QLayout *inner = m_body->layout();
    inner->activate();
    int width = host->width();
    if (const QLayout *hostLayout = host->layout()) width -= hostLayout->contentsMargins().left() + hostLayout->contentsMargins().right();
    width = qMax(1, width);
    int full = inner->hasHeightForWidth() ? inner->totalHeightForWidth(width) : inner->totalSizeHint().height();
    if (open && m_fillsSpace) {
        // 先摊开量一次再缩回 0：这一段全在同一个事件处理里，不会画出来。
        m_body->setMaximumHeight(QWIDGETSIZE_MAX);
        m_body->show();
        settleLayouts();
        full = qMax(full, m_body->height());
        m_body->hide();
    }
    const int from = open ? 0 : m_body->height();
    const int to = open ? full : 0;
    m_body->setMaximumHeight(from);
    m_body->show();
    if (open) {
        // 先让 body 以 0 高度落位，这样 bodyTop 就是展开后真实的起点坐标。
        settleLayouts();
    }
    const int startScroll = !scroll.isNull() ? scroll->verticalScrollBar()->value() : 0;
    const int desiredScroll =
        open && !scroll.isNull() ? revealScrollTarget(scroll, m_header, m_body, full) : -1;
    m_anim->setStartValue(from);
    m_anim->setEndValue(to);
    // 每一帧改完 body 高度，当场把版面排完：滚动区的内容窗口要晚一个事件轮才被撑高，
    // 这一轮里表单按旧高度排版，标题行被压上去，下一轮才排回来，两轮之间会画一次，
    // 展开时就是标题行每帧往上闪一下；若展开区落出视口底边，同步平滑上推滚动区露出内容。
    connect(m_anim, &QVariantAnimation::valueChanged, this,
            [scroll, open, full, startScroll, desiredScroll](const QVariant &v) {
                settleLayouts();
                if (!open || scroll.isNull() || desiredScroll <= startScroll || full <= 0) return;
                QScrollBar *vbar = scroll->verticalScrollBar();
                if (vbar == nullptr) return;
                const qreal progress = qBound(0.0, v.toReal() / qreal(full), 1.0);
                const int stepTarget =
                    qMin(vbar->maximum(), qRound(startScroll + (desiredScroll - startScroll) * progress));
                if (stepTarget > vbar->value()) vbar->setValue(stepTarget);
            });
    connect(m_anim, &QPropertyAnimation::finished, this, settle);
    m_anim->start();
}

// ---------------------------------------------------------------------------
// ExpandSection
// ---------------------------------------------------------------------------

ExpandSection::ExpandSection(const QString &title, QWidget *parent) : QWidget(parent) {
    setProperty("settingsExpandSection", true);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto *header = Theme::makeFoldRow(this, title);
    // 单独做成一张卡片：透明折叠行在长设置页里太像普通正文，用户找不到入口。
    Theme::markFoldCard(header);
    m_header = header;
    layout->addWidget(header);
    m_body = new QWidget(this);
    m_bodyLayout = new QVBoxLayout(m_body);
    m_bodyLayout->setContentsMargins(0, 22, 0, 0);
    m_bodyLayout->setSpacing(22);
    m_body->hide();
    layout->addWidget(m_body);
    m_motion = new FoldMotion(m_body, /*fillsSpace=*/false, header);
    connect(header, &QAbstractButton::toggled, this, [this](bool open) { setExpanded(open); });
}

void ExpandSection::setExpanded(bool expanded, bool animate) {
    if (expanded == m_expanded) return;
    m_expanded = expanded;
    static_cast<QAbstractButton *>(m_header)->setChecked(expanded);
    m_motion->setOpen(expanded, animate);
    emit toggled(expanded);
}

// ---------------------------------------------------------------------------
// SavedToast
// ---------------------------------------------------------------------------

SavedToast::SavedToast(QWidget *parent, QWidget *bottomOf) : QWidget(parent), m_bottomOf(bottomOf) {
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setObjectName(QStringLiteral("settingsSavedToast"));
    setFixedSize(sizeHint());
    if (parent != nullptr) parent->installEventFilter(this);
    // 导航轨收起 / 展开只改内容区的几何，parent 尺寸不变。
    if (bottomOf != nullptr) bottomOf->installEventFilter(this);
    m_hold = new QTimer(this);
    m_hold->setSingleShot(true);
    connect(m_hold, &QTimer::timeout, this, [this] { animateTo(0, 300); });
    m_anim = new QVariantAnimation(this);
    Anim::finishOnDisable(m_anim);
    connect(m_anim, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
        m_opacity = v.toReal();
        update();
    });
    connect(m_anim, &QVariantAnimation::finished, this, [this] {
        if (m_opacity <= 0.001) hide();
    });
    hide();
}

QSize SavedToast::sizeHint() const {
    const QFontMetrics fm(uiFont(Theme::textSize(Theme::TextRole::Caption)));
    return QSize(fm.horizontalAdvance(text()) + 42, 26);
}

QString SavedToast::text() const {
    return m_text.isEmpty() ? savedToastText() : m_text;
}

void SavedToast::anchor() {
    if (parentWidget() == nullptr) return;
    if (m_bottomOf) {
        const QRect area = m_bottomOf->geometry();
        move(area.x() + (area.width() - width()) / 2,
             area.y() + area.height() - height() - MainWindowUI::pageMargin());
    } else {
        move(parentWidget()->width() - width() - 18, 10);
    }
    raise();
}

bool SavedToast::eventFilter(QObject *watched, QEvent *event) {
    // 排到下一拍：parent 刚改尺寸时里面的布局（m_bottomOf）还没摆好。
    if ((watched == parentWidget() || watched == m_bottomOf) && !isHidden() &&
        (event->type() == QEvent::Resize || event->type() == QEvent::Move))
        QTimer::singleShot(0, this, [this] { anchor(); });
    return QWidget::eventFilter(watched, event);
}

void SavedToast::animateTo(qreal target, int ms) {
    m_anim->stop();
    if (!Anim::enabled()) {
        m_opacity = target;
        setVisible(target > 0);
        update();
        return;
    }
    m_anim->setDuration(ms);
    m_anim->setEasingCurve(target > m_opacity ? QEasingCurve::OutCubic : QEasingCurve::InCubic);
    m_anim->setStartValue(m_opacity);
    m_anim->setEndValue(target);
    m_anim->start();
}

void SavedToast::ping(const QString &message) {
    m_text = message;
    const int wanted = sizeHint().width();
    const QWidget *area = m_bottomOf ? m_bottomOf.data() : parentWidget();
    setFixedSize(area != nullptr ? qMin(wanted, area->width() - 36) : wanted, 26);
    setAccessibleName(text());
    update();
    anchor();
    show();
    raise();
    animateTo(1, 180);
    m_hold->start(m_text.isEmpty() ? 1200 : 4000);
}

void SavedToast::paintEvent(QPaintEvent *) {
    const Theme::Tokens t = Theme::tokens();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setOpacity(m_opacity);
    // okSoft 是半透明的：长句会压在列表上，先垫一层浮层底，否则读不清。
    if (!m_text.isEmpty()) Popups::paintSurface(p, QRectF(rect()), height() / 2.0);
    p.setPen(Qt::NoPen);
    p.setBrush(t.okSoft);
    p.drawRoundedRect(QRectF(rect()), height() / 2.0, height() / 2.0);
    const QColor ink = Theme::textTone(t.okInk, t.ok);
    QPen pen(ink, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.drawPolyline(QPolygonF({QPointF(11, 13.5), QPointF(14.2, 16.5), QPointF(19, 10)}));
    p.setFont(uiFont(Theme::textSize(Theme::TextRole::Caption)));
    p.drawText(QRectF(24, 0, width() - 24, height()), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(text(), Qt::ElideMiddle, width() - 36));
}

QWidget *sliderWithValue(QSlider *slider, QLabel *value, QWidget *parent) {
    auto *box = new QWidget(parent);
    auto *layout = new QHBoxLayout(box);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    slider->setMinimumWidth(0);
    slider->setMaximumWidth(QWIDGETSIZE_MAX);
    slider->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    layout->addWidget(slider, 1);
    value->setFixedWidth(44);
    value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    QFont font = value->font();
    font.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
    value->setFont(font);
    markTextRole(value, Theme::secondaryTextRoleValue());
    layout->addWidget(value, 0);
    return box;
}

// ---------------------------------------------------------------------------
// CommitOnFocusOut / watchSaved
// ---------------------------------------------------------------------------

CommitOnFocusOut::CommitOnFocusOut(QWidget *edit) : QObject(edit) {
    edit->installEventFilter(this);
}

bool CommitOnFocusOut::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::FocusOut) {
        emit committed();
    } else if (event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) &&
            (key->modifiers() & Qt::ControlModifier)) {
            emit committed();
            return true;
        }
    }
    return QObject::eventFilter(watched, event);
}

void watchSaved(QWidget *root, const std::function<void()> &ping) {
    for (auto *combo : root->findChildren<QComboBox *>())
        QObject::connect(combo, &QComboBox::activated, combo, [ping](int) { ping(); });
    for (auto *button : root->findChildren<QAbstractButton *>())
        if (button->isCheckable() && !button->property("wtfmlFoldRow").toBool())
            QObject::connect(button, &QAbstractButton::clicked, button, [ping](bool) { ping(); });
    for (auto *slider : root->findChildren<QSlider *>()) {
        QObject::connect(slider, &QSlider::sliderReleased, slider, [ping] { ping(); });
        QObject::connect(slider, &QSlider::actionTriggered, slider, [ping](int action) {
            if (action != QAbstractSlider::SliderMove) ping();
        });
    }
    // 单行输入：改过才算，失焦或回车时 ping。
    for (auto *edit : root->findChildren<QLineEdit *>()) {
        if (edit->parentWidget() != nullptr && qobject_cast<QAbstractSpinBox *>(edit->parentWidget()) != nullptr)
            continue;
        QObject::connect(edit, &QLineEdit::textEdited, edit, [edit](const QString &) {
            edit->setProperty("settingsDirty", true);
        });
        QObject::connect(edit, &QLineEdit::editingFinished, edit, [edit, ping] {
            if (!edit->property("settingsDirty").toBool()) return;
            edit->setProperty("settingsDirty", false);
            ping();
        });
    }
    for (auto *spin : root->findChildren<QAbstractSpinBox *>()) {
        if (auto *inner = spin->findChild<QLineEdit *>())
            QObject::connect(inner, &QLineEdit::textEdited, spin,
                             [spin](const QString &) { spin->setProperty("settingsDirty", true); });
        if (auto *plain = qobject_cast<QSpinBox *>(spin))
            QObject::connect(plain, &QSpinBox::valueChanged, spin, [spin](int) {
                if (spin->hasFocus()) spin->setProperty("settingsDirty", true);
            });
        QObject::connect(spin, &QAbstractSpinBox::editingFinished, spin, [spin, ping] {
            if (!spin->property("settingsDirty").toBool()) return;
            spin->setProperty("settingsDirty", false);
            ping();
        });
    }
    // 多行文本：用户改过（文档已修改）才算，失焦 / Ctrl+Enter 提交时 ping。
    for (auto *plain : root->findChildren<QPlainTextEdit *>()) {
        if (auto *commit = plain->findChild<CommitOnFocusOut *>())
            QObject::connect(commit, &CommitOnFocusOut::committed, plain, [plain, ping] {
                if (!plain->document()->isModified()) return;
                plain->document()->setModified(false);
                ping();
            });
    }
}

}  // namespace SettingsParts
