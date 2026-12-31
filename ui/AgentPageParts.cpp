/**
 * @file AgentPageParts.cpp
 * @brief 智能体页内部那一批小部件与画法（见 AgentPageParts.hpp）。
 */

#include "AgentPageParts.hpp"

#include "Glass.hpp"
#include "GlassPopover.hpp"
#include "Popups.hpp"
#include "VersionIcons.hpp"

#include <QApplication>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSizePolicy>
#include <QStyle>
#include <QVBoxLayout>

namespace AgentPageParts {

namespace {

QColor accentInk() { return Theme::textTone(Theme::tokens().accentInk, Theme::tokens().deep); }

}  // namespace

QFont pxFont(const QFont &base, qreal px, int weight) {
    QFont f = base;
    f.setPixelSize(qRound(px));
    f.setWeight(QFont::Weight(weight));
    return f;
}

void setInk(QWidget *w, const QColor &ink) {
    QPalette p = w->palette();
    p.setColor(QPalette::WindowText, ink);
    p.setColor(QPalette::ButtonText, ink);
    w->setPalette(p);
}

QSize SessionDelegate::sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const {
    return {0, index.data(kGroupHeaderRole).toBool() ? 32 : 40};
}

void SessionDelegate::paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const {
    const Theme::Tokens t = Theme::tokens();
    // 行右缘离滑条留 contentToScrollBarGap()，和上面搜索框右缘对齐（#136 批 4）。
    const QRect r = option.rect.adjusted(0, 0, -Theme::contentToScrollBarGap(), 0);
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    if (index.data(kGroupHeaderRole).toBool()) {
        p->setFont(pxFont(option.font, Theme::textSize(Theme::TextRole::Caption), QFont::DemiBold));
        p->setPen(t.secondary);
        p->drawText(r.adjusted(10, 0, -10, -6), Qt::AlignLeft | Qt::AlignBottom, index.data().toString());
        p->restore();
        return;
    }
    const bool on = option.state & QStyle::State_Selected;
    const bool hover = option.state & QStyle::State_MouseOver;
    if (on || hover) {
        p->setPen(Qt::NoPen);
        p->setBrush(on ? t.selected : t.hover);
        p->drawRoundedRect(QRectF(r), 10, 10);
    }
    if (index.data(kEditingRole).toBool()) {
        p->restore();
        return;
    }
    const QColor ink = on ? accentInk() : t.text;
    const QString time = index.data(kTimeRole).toString();
    const QFont small = pxFont(option.font, 12.5);
    const int timeWidth = time.isEmpty() ? 0 : QFontMetrics(small).horizontalAdvance(time);
    const QRect body = r.adjusted(10, 0, -10, 0);
    if (timeWidth > 0) {
        QColor timeInk = on ? ink : t.secondary;
        if (on) timeInk.setAlphaF(0.75);
        p->setFont(small);
        p->setPen(timeInk);
        p->drawText(body, Qt::AlignRight | Qt::AlignVCenter, time);
    }
    const QFont titleFont = pxFont(option.font, 14);
    // 未收尾（还有事务开着）：标题前一颗警示点，标题往右让出它的位置。
    const bool unfinished = index.data(kUnfinishedRole).toBool();
    const int dotSpace = unfinished ? 14 : 0;
    if (unfinished) {
        p->setPen(Qt::NoPen);
        p->setBrush(on ? ink : t.warn);
        p->drawEllipse(QRectF(body.left() + 1, body.center().y() - 3.0, 6.0, 6.0));
    }
    const QRect titleBox = body.adjusted(dotSpace, 0, -(timeWidth > 0 ? timeWidth + 10 : 0), 0);
    p->setFont(titleFont);
    p->setPen(ink);
    p->drawText(titleBox, Qt::AlignLeft | Qt::AlignVCenter,
                QFontMetrics(titleFont).elidedText(index.data().toString(), Qt::ElideRight, titleBox.width()));
    p->restore();
}

void ComposerBox::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 20, 20);
    p.fillPath(path, Theme::tokens().glass);
}

void HintBox::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 14, 14);
    p.fillPath(path, Theme::tokens().glass);
}

InlineRenameEdit::InlineRenameEdit(QWidget *parent, const QString &text, std::function<void(const QString &)> commit,
                                   std::function<void()> finished)
    : QLineEdit(text, parent), m_original(text), m_commit(std::move(commit)), m_finished(std::move(finished)) {
    setMaxLength(80);  // 和 AgentSessionStore::rename 的截断一致
    selectAll();
}

bool InlineRenameEdit::event(QEvent *event) {
    // 回车 / Esc 先归自己：窗口级的 Esc（关覆盖层）之类快捷键别抢走。
    if (event->type() == QEvent::ShortcutOverride) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Escape || key == Qt::Key_Return || key == Qt::Key_Enter) {
            event->accept();
            return true;
        }
    }
    return QLineEdit::event(event);
}

void InlineRenameEdit::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Escape) {
        finish(false);
        return;
    }
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        finish(true);
        return;
    }
    QLineEdit::keyPressEvent(event);
}

void InlineRenameEdit::focusOutEvent(QFocusEvent *event) {
    QLineEdit::focusOutEvent(event);
    // 输入框自带的右键菜单弹出来也会抢焦点，那不算离开。
    if (event->reason() != Qt::PopupFocusReason) finish(true);
}

void InlineRenameEdit::finish(bool accept) {
    if (m_done) return;
    m_done = true;
    const QString name = text().simplified();
    const bool changed = accept && !name.isEmpty() && name != m_original.simplified();
    hide();
    if (m_finished) m_finished();
    if (changed && m_commit) m_commit(name);
    deleteLater();
}

HairLine::HairLine(QWidget *parent) : QWidget(parent) {
    setFixedHeight(1);
    setMaximumWidth(120);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void HairLine::paintEvent(QPaintEvent *) { QPainter(this).fillRect(rect(), Theme::tokens().divider); }

PopMenu::PopMenu(QWidget *owner, const QString &name, int width) : QFrame(owner, Qt::Popup) {
    setObjectName(name);
    setFixedWidth(width);
    auto *box = new QVBoxLayout(this);
    box->setContentsMargins(6, 6, 6, 6);
    box->setSpacing(0);
    // 无边框必须赶在 HWND 之前：原先只挂了半透明，Windows 不建分层窗口，圆角外套一圈直角黑框。
    Popups::preparePopup(this);
}

QPushButton *PopMenu::addRow(const QString &name, const QString &icon, const QString &text, bool on, bool danger) {
    auto *b = new QPushButton(text, this);
    b->setObjectName(name);
    b->setFocusPolicy(Qt::StrongFocus);
    b->setAutoDefault(false);
    b->setFixedHeight(Theme::actionHeight());
    b->setProperty("on", on);
    Theme::markIconButton(b);
    const auto style = [b, icon, on, danger] {
        const Theme::Tokens t = Theme::tokens();
        const QColor ink = danger ? Theme::textTone(t.dangerInk, t.danger) : on ? accentInk() : t.text;
        // 高度写进样式表：全局 QSS 重新 polish 时会把 setFixedHeight 钉的最小高度改回去。
        b->setStyleSheet(QStringLiteral("QPushButton { text-align: left; padding: 0 12px; border: none; border-radius: 8px;"
                                        " min-height: %4px; max-height: %4px; background: %1; color: %2; }"
                                        "QPushButton:hover, QPushButton:focus { background: %3; outline: none; }")
                             .arg(on ? t.selected.name(QColor::HexArgb) : QStringLiteral("transparent"),
                                  ink.name(QColor::HexArgb),
                                  (on ? t.selected : t.hover).name(QColor::HexArgb))
                             .arg(Theme::actionHeight()));
        // 没有图标的行放一枚透明占位，字和有图标的行对齐。
        QPixmap blank(18, 18);
        blank.fill(Qt::transparent);
        b->setIcon(icon.isEmpty() ? QIcon(blank) : VersionIcons::line(icon, 18, danger ? ink : t.secondary));
        b->setIconSize(QSize(18, 18));
    };
    style();
    Theme::follow(b, style);
    b->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    QLayout *rows = m_scrollRows ? static_cast<QLayout *>(m_scrollRows) : layout();
    rows->addWidget(b);
    m_rows.append(b);
    b->installEventFilter(this);
    return b;
}

QPushButton *PopMenu::addOptionRow(const QString &name, const QString &title,
                                   const QString &description, bool on) {
    auto *b = new QPushButton(this);
    b->setObjectName(name);
    b->setFocusPolicy(Qt::StrongFocus);
    b->setAutoDefault(false);
    b->setProperty("on", on);
    b->setAccessibleName(title);
    b->setAccessibleDescription(description);
    Theme::markIconButton(b);

    auto *rowLayout = new QHBoxLayout(b);
    rowLayout->setContentsMargins(12, 8, 12, 8);
    rowLayout->setSpacing(10);

    auto *textCol = new QVBoxLayout;
    textCol->setContentsMargins(0, 0, 0, 0);
    textCol->setSpacing(2);

    auto *titleLbl = new QLabel(title, b);
    titleLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    titleLbl->setFont(pxFont(titleLbl->font(), 13.5, QFont::DemiBold));

    auto *descLbl = new QLabel(description, b);
    descLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    descLbl->setFont(pxFont(descLbl->font(), 12));
    descLbl->setWordWrap(true);

    textCol->addWidget(titleLbl);
    textCol->addWidget(descLbl);
    // 只有标题的选项（思考档）：收起说明行，行高同普通菜单行。
    const bool plain = description.isEmpty();
    if (plain) {
        descLbl->hide();
        rowLayout->setContentsMargins(12, 0, 12, 0);
    }
    rowLayout->addLayout(textCol, 1);

    auto *checkLbl = new QLabel(b);
    checkLbl->setAttribute(Qt::WA_TransparentForMouseEvents);
    checkLbl->setFixedSize(18, 18);
    checkLbl->setAlignment(Qt::AlignCenter);
    rowLayout->addWidget(checkLbl, 0, Qt::AlignVCenter);

    // 按实际可用列宽算折行高度，避免说明文字在任何字号下被裁切（单行放下时不强行撑成两行）。
    const int contentW = qMax(140, width() - 12 - 24 - 18 - 10);
    const int titleH = QFontMetrics(titleLbl->font()).height();
    const QFontMetrics descFm(descLbl->font());
    const int descH =
        descFm.boundingRect(QRect(0, 0, contentW, 10000), Qt::TextWordWrap, description).height();
    const int rowH = plain ? Theme::actionHeight()
                           : qMax(48, 16 + titleH + 3 + qMax(descFm.lineSpacing(), descH) + 3);
    b->setFixedHeight(rowH);

    const auto style = [b, titleLbl, descLbl, checkLbl, on, rowH] {
        const Theme::Tokens t = Theme::tokens();
        const QColor titleInk = on ? accentInk() : t.text;
        b->setStyleSheet(QStringLiteral("QPushButton { text-align: left; padding: 0; border: none; border-radius: 8px;"
                                        " min-height: %1px; max-height: %1px; background: %2; }"
                                        "QPushButton:hover, QPushButton:focus { background: %3; outline: none; }")
                             .arg(rowH)
                             .arg(on ? t.selected.name(QColor::HexArgb) : QStringLiteral("transparent"),
                                  (on ? t.selected : t.hover).name(QColor::HexArgb)));
        titleLbl->setStyleSheet(
            QStringLiteral("background: transparent; color: %1;").arg(titleInk.name(QColor::HexArgb)));
        descLbl->setStyleSheet(
            QStringLiteral("background: transparent; color: %1;").arg(t.secondary.name(QColor::HexArgb)));
        checkLbl->setStyleSheet(QStringLiteral("background: transparent;"));
        if (on) {
            checkLbl->setPixmap(VersionIcons::line(QStringLiteral("check"), 16, accentInk(), 2.0));
        } else {
            checkLbl->clear();
        }
    };
    style();
    Theme::follow(b, style);
    layout()->addWidget(b);
    m_rows.append(b);
    b->installEventFilter(this);
    return b;
}

void PopMenu::addHead(const QString &text) {
    auto *l = new QLabel(text, this);
    l->setFont(pxFont(font(), Theme::textSize(Theme::TextRole::Caption), QFont::DemiBold));
    l->setContentsMargins(12, 10, 12, 6);
    setInk(l, Theme::tokens().secondary);
    layout()->addWidget(l);
}

void PopMenu::addDivider() {
    auto *line = new HairLine(this);
    line->setMaximumWidth(QWIDGETSIZE_MAX);
    line->setContentsMargins(0, 0, 0, 0);
    auto *wrap = new QWidget(this);
    auto *h = new QHBoxLayout(wrap);
    h->setContentsMargins(8, 6, 8, 6);
    h->addWidget(line);
    layout()->addWidget(wrap);
}

QScrollArea *PopMenu::addScrollableRows(int maxHeight) {
    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setFixedHeight(maxHeight);
    auto *rows = new QWidget;
    m_scrollRows = new QVBoxLayout(rows);
    m_scrollRows->setContentsMargins(0, 0, 0, 0);
    m_scrollRows->setSpacing(0);
    m_scrollRows->setAlignment(Qt::AlignTop);
    m_scroll->setWidget(rows);
    layout()->addWidget(m_scroll);
    return m_scroll;
}

void PopMenu::popBelow(QWidget *anchor) {
    m_anchor = anchor;
    Popups::suppressAnchorReplay(this, anchor);
    Popups::setSlideOffset(this, -Popups::slideDistancePx());
    adjustSize();
    const QRect win = anchor->window()->geometry();
    QPoint at = anchor->mapToGlobal(QPoint(anchor->width() - width(), anchor->height() + 6));
    at.setX(qBound(win.left() + 8, at.x(), qMax(win.left() + 8, win.right() - width() - 8)));
    at.setY(qBound(win.top() + 8, at.y(), qMax(win.top() + 8, win.bottom() - height() - 8)));
    move(at);
    show();
    raise();
    activateWindow();
}

void PopMenu::popAbove(QWidget *anchor, QWidget *boundsWidget) {
    m_anchor = anchor;
    Popups::suppressAnchorReplay(this, anchor);
    Popups::setSlideOffset(this, Popups::slideDistancePx());
    adjustSize();
    const QRect win = anchor->window()->geometry();
    const QPoint topLeft = anchor->mapToGlobal(QPoint(0, 0));
    int x = topLeft.x();
    if (boundsWidget != nullptr && boundsWidget->width() > 0) {
        const int bLeft = boundsWidget->mapToGlobal(QPoint(0, 0)).x();
        const int bRight = bLeft + boundsWidget->width();
        if (x + width() > bRight) x = qMax(bLeft, bRight - width());
    }
    x = qBound(win.left() + 8, x, qMax(win.left() + 8, win.right() - width() - 8));
    int y = topLeft.y() - height() - 6;
    if (y < win.top() + 8) {
        y = topLeft.y() + anchor->height() + 6;
    }
    y = qBound(win.top() + 8, y, qMax(win.top() + 8, win.bottom() - height() - 8));
    move(x, y);
    show();
    raise();
    activateWindow();
}

void PopMenu::focusRow(QPushButton *row) {
    if (row != nullptr && row->isEnabled() && row->isVisibleTo(this)) {
        row->setFocus(Qt::PopupFocusReason);
        return;
    }
    for (QPushButton *candidate : std::as_const(m_rows)) {
        if (candidate != nullptr && candidate->isEnabled() && candidate->isVisibleTo(this)) {
            candidate->setFocus(Qt::PopupFocusReason);
            return;
        }
    }
}

void PopMenu::moveFocus(int delta) {
    QList<QPushButton *> active;
    for (QPushButton *row : std::as_const(m_rows)) {
        if (row != nullptr && row->isEnabled() && row->isVisibleTo(this)) active.append(row);
    }
    if (active.isEmpty()) return;
    int idx = -1;
    for (int i = 0; i < active.size(); ++i) {
        if (active.at(i)->hasFocus()) {
            idx = i;
            break;
        }
    }
    const int next = idx < 0 ? (delta > 0 ? 0 : active.size() - 1)
                             : (idx + delta + active.size()) % active.size();
    active.at(next)->setFocus(Qt::TabFocusReason);
    if (m_scroll && m_scroll->widget()->isAncestorOf(active.at(next)))
        m_scroll->ensureWidgetVisible(active.at(next), 0, 0);
}

bool PopMenu::handleKey(QKeyEvent *event) {
    switch (event->key()) {
    case Qt::Key_Down:
        moveFocus(1);
        event->accept();
        return true;
    case Qt::Key_Up:
        moveFocus(-1);
        event->accept();
        return true;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        for (QPushButton *row : std::as_const(m_rows)) {
            if (row != nullptr && row->hasFocus() && row->isEnabled()) {
                row->click();
                event->accept();
                return true;
            }
        }
        return false;
    case Qt::Key_Escape:
        close();
        if (m_anchor != nullptr) m_anchor->setFocus(Qt::PopupFocusReason);
        event->accept();
        return true;
    default:
        return false;
    }
}

void PopMenu::keyPressEvent(QKeyEvent *event) {
    if (!handleKey(event)) QFrame::keyPressEvent(event);
}

bool PopMenu::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::KeyPress && handleKey(static_cast<QKeyEvent *>(event))) {
        return true;
    }
    return QFrame::eventFilter(watched, event);
}

void PopMenu::paintEvent(QPaintEvent *) {
    QPainter p(this);
    Popups::paintSurface(p, QRectF(rect()), GlassPopover::kRadius);
}

QPushButton *iconButton(QWidget *parent, const QString &name, const QString &icon, const QString &tip, int side,
                        int glyph) {
    auto *b = new QPushButton(parent);
    b->setObjectName(name);
    Theme::markButton(b, Theme::ButtonKind::Ghost);
    Theme::markIconButton(b);
    b->setFixedSize(side, side);
    b->setToolTip(tip);
    b->setAccessibleName(tip);
    const auto tint = [b, icon, glyph] {
        b->setIcon(VersionIcons::line(icon, glyph, Theme::tokens().secondary, icon == QLatin1String("more") ? 2.4 : 1.6));
        b->setIconSize(QSize(glyph, glyph));
        // 弹层开着时锚点留着悬停那层底（样张 .ib.on）。
        b->setStyleSheet(QStringLiteral("QPushButton[open=\"true\"] { background: %1; border-radius: 10px; }")
                             .arg(Theme::tokens().hover.name(QColor::HexArgb)));
    };
    tint();
    Theme::follow(b, tint);
    return b;
}

void markRoundButton(QPushButton *button, const QString &icon, const QString &tip, Theme::ButtonKind kind) {
    Theme::markButton(button, kind);
    Theme::markIconButton(button);
    button->setFixedSize(36, 36);
    button->setToolTip(tip);
    button->setAccessibleName(tip);
    const auto tint = [button, icon, kind] {
        const Theme::Tokens t = Theme::tokens();
        // 禁用态：中性按下那档的淡底 + 禁用字色的箭头。全局禁用底（浅色主题近白）落在输入岛上
        // 看不出是颗按钮，白箭头又自动淡成近白（真机 r104 冰川碧湖：底 249 / 箭头 253 叠在 239 上）。
        QString sheet = QStringLiteral("QPushButton { border-radius: 18px; padding: 0; }"
                                       "QPushButton:disabled { background-color: %1; }")
                            .arg(t.fillPress.name(QColor::HexArgb));
        if (kind == Theme::ButtonKind::Primary) {
            // 发送：本样式表盖掉了 markButton 给主按钮挂的控件级悬停 / 按下，这里按全局主按钮同一取法补回；
            // 常态底和那 1px 同色边仍走应用级主按钮规则，不碰。
            sheet += QStringLiteral("QPushButton:hover:enabled { background-color: %1; border-color: %1; }"
                                    "QPushButton:pressed:enabled { background-color: %2; border-color: %2; }")
                         .arg(Theme::primaryHoverFill().name(QColor::HexArgb),
                              Theme::primaryPressedFill().name(QColor::HexArgb));
        } else {
            // 中性圆钮（停止）：图标钮那条全局规则把底刷成透明（r104 真机只剩一个小空心框），
            // 这里自己给常态 / 悬停 / 按下三档底。fillPress 是「字色 × 9% 透明度」，按比例加深，
            // 深浅主题同一套取法；常态和禁用发送钮同底，两颗放一起是一套。
            const auto deeper = [&t](qreal factor) {
                QColor c = t.fillPress;
                c.setAlphaF(qMin(1.0, c.alphaF() * factor));
                return c.name(QColor::HexArgb);
            };
            sheet += QStringLiteral("QPushButton:enabled { background-color: %1; }"
                                    "QPushButton:hover:enabled { background-color: %2; }"
                                    "QPushButton:pressed:enabled { background-color: %3; }")
                         .arg(t.fillPress.name(QColor::HexArgb), deeper(1.7), deeper(2.4));
        }
        button->setStyleSheet(sheet);
        const QColor ink = kind == Theme::ButtonKind::Primary ? t.onPrimary : t.text;
        // 停止画实心圆角方块（线框 10px 小方框太弱，不像「点这里停」）。
        const auto solidStop = [](const QColor &color) {
            const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
            QPixmap pixmap(QSize(18, 18) * dpr);
            pixmap.setDevicePixelRatio(dpr);
            pixmap.fill(Qt::transparent);
            QPainter p(&pixmap);
            p.setRenderHint(QPainter::Antialiasing);
            p.setPen(Qt::NoPen);
            p.setBrush(color);
            p.drawRoundedRect(QRectF(4, 4, 10, 10), 2.5, 2.5);
            return pixmap;
        };
        const bool stop = icon == QLatin1String("stop");
        QIcon glyph(stop ? solidStop(ink) : VersionIcons::line(icon, 18, ink, 2.0));
        glyph.addPixmap(stop ? solidStop(t.disabled) : VersionIcons::line(icon, 18, t.disabled, 2.0), QIcon::Disabled);
        button->setIcon(glyph);
        button->setIconSize(QSize(18, 18));
    };
    tint();
    Theme::follow(button, tint);
}

void styleCapsule(QPushButton *b, int height, std::function<QColor()> fill, std::function<QColor()> hover,
                  std::function<QColor()> ink) {
    Theme::markIconButton(b);
    b->setFixedHeight(height);
    const auto apply = [b, height, fill, hover, ink] {
        b->setStyleSheet(QStringLiteral("QPushButton { border: none; border-radius: %1px; padding: 0 12px; background: %2;"
                                        " color: %3; }"
                                        "QPushButton:hover, QPushButton:focus, QPushButton[open=\"true\"] { background: %4; outline: none; }")
                             .arg(height / 2)
                             .arg(fill().name(QColor::HexArgb), ink().name(QColor::HexArgb),
                                  hover().name(QColor::HexArgb)));
    };
    apply();
    Theme::follow(b, apply);
}

void markOpen(QPushButton *anchor, bool open) {
    anchor->setProperty("open", open);
    anchor->style()->unpolish(anchor);
    anchor->style()->polish(anchor);
}

void DrawerShadow::draw(QPainter *painter) {
    painter->save();
    painter->setOpacity(painter->opacity() * m_fade);
    QGraphicsDropShadowEffect::draw(painter);
    painter->restore();
}

SessionDrawer::SessionDrawer(QWidget *parent) : QFrame(parent) {
    setObjectName(QStringLiteral("agentSidebar"));
    setFrameShape(QFrame::NoFrame);
    setProperty("wtfmlGlassPopover", true);
    setFocusPolicy(Qt::StrongFocus);
    m_shadow = new DrawerShadow(this);
    m_shadow->setBlurRadius(36);
    m_shadow->setOffset(0, 10);
    const auto tintShadow = [shadow = m_shadow] {
        shadow->setColor(QColor(0, 0, 0, Theme::isDark() ? 120 : 60));
    };
    tintShadow();
    Theme::follow(this, tintShadow);
    setGraphicsEffect(m_shadow);
}

void SessionDrawer::paintEvent(QPaintEvent *) {
    QPainter p(this);
    QPainterPath path;
    path.addRoundedRect(QRectF(rect()), GlassPopover::kRadius, GlassPopover::kRadius);
    p.setRenderHint(QPainter::Antialiasing, true);
    Glass::Backdrop *backdrop = window() != nullptr ? window()->findChild<Glass::Backdrop *>() : nullptr;
    if (backdrop != nullptr && !Glass::systemBackdrop()) {
        p.save();
        p.setClipPath(path);
        backdrop->paintBase(p, this, true);
        p.restore();
    }
    GlassPopover::paintSurface(p, QRectF(rect()), GlassPopover::kRadius,
                               backdrop == nullptr || Glass::systemBackdrop());
}

}  // namespace AgentPageParts
