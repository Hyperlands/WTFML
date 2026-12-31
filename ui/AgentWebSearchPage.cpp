/**
 * @file AgentWebSearchPage.cpp
 * @brief 「搜索服务」页（见 .hpp）。
 */

#include "AgentWebSearchPage.hpp"

#include "AgentNoteLabel.hpp"
#include "AgentSecretEdit.hpp"
#include "Animations.hpp"
#include "InputSizing.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"
#include "VersionIcons.hpp"

#include <QApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QToolButton>
#include <QVariantAnimation>
#include <QVBoxLayout>

using SettingsParts::FoldMotion;
using SettingsParts::Placement;
using SettingsParts::RowSpec;
using SettingsParts::SettingsGroup;
using SettingsParts::SettingsRow;

namespace {

QPushButton *moveButton(const QString &icon, const QString &tip, const QString &name, QWidget *parent) {
    auto *button = new QPushButton(parent);
    button->setObjectName(name);
    Theme::markButton(button, Theme::ButtonKind::Ghost);
    Theme::markIconButton(button);
    button->setFixedSize(Theme::iconButtonSide(), Theme::iconButtonSide());
    button->setToolTip(tip);
    button->setAccessibleName(tip);
    const auto tint = [button, icon] {
        QIcon glyph = VersionIcons::line(icon, 16, Theme::tokens().secondary);
        glyph.addPixmap(VersionIcons::line(icon, 16, Theme::tokens().disabled), QIcon::Disabled);
        button->setIcon(glyph);
    };
    tint();
    Theme::follow(button, tint);
    return button;
}

}  // namespace

// ---------------------------------------------------------------------------
// ClickableSettingsRow
// ---------------------------------------------------------------------------

ClickableSettingsRow::ClickableSettingsRow(const RowSpec &spec, QWidget *control, QWidget *parent, bool focusable)
    : SettingsRow(spec, control, parent) {
    if (focusable) {
        setFocusPolicy(Qt::TabFocus);
        setProperty("wtfmlFocusRingOwner", true);
        setAccessibleName(spec.label);
    }
}

void ClickableSettingsRow::mousePressEvent(QMouseEvent *event) {
    event->setAccepted(event->button() == Qt::LeftButton);
}

void ClickableSettingsRow::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && rect().contains(event->position().toPoint())) emit clicked();
}

void ClickableSettingsRow::keyPressEvent(QKeyEvent *event) {
    const bool enter = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter;
    if (hasFocus() && (enter || event->key() == Qt::Key_Space)) {
        emit clicked();
    } else if (auto *button = qobject_cast<QAbstractButton *>(QApplication::focusWidget()); enter && button != nullptr) {
        button->click();  // 开关自己只认空格
    } else {
        SettingsRow::keyPressEvent(event);
    }
}

void ClickableSettingsRow::paintEvent(QPaintEvent *event) {
    SettingsRow::paintEvent(event);
    if (!hasFocus() || !property("wtfmlKeyboardFocus").toBool()) return;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(QPen(Theme::focusRingColor(palette()), Theme::focusRingWidth()));
    const qreal half = Theme::focusRingInset();
    p.drawRoundedRect(QRectF(rect()).adjusted(half, half, -half, -half), 12, 12);
}

// ---------------------------------------------------------------------------
// AgentWebSearchPage
// ---------------------------------------------------------------------------

AgentWebSearchPage::AgentWebSearchPage(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("agentWebSearchPage"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    m_scroll = new Theme::GutterScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setFrameShape(QFrame::NoFrame);
    // 和智能体设置页同一个摆法：表单最宽 720、在窗口里居中。
    auto *holder = new QWidget(m_scroll);
    auto *holderLayout = new QHBoxLayout(holder);
    holderLayout->setContentsMargins(0, 4, 20, 24);
    m_content = new QWidget(holder);
    m_content->setMaximumWidth(SettingsParts::kFormMaxWidth);
    m_content->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    holderLayout->addStretch(1);
    holderLayout->addWidget(m_content, 1000);
    holderLayout->addStretch(1);
    auto *form = new QVBoxLayout(m_content);
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(22);
    auto *intro = AgentNoteLabel::caption(m_content, QStringLiteral("agentWebSearchIntro"));
    intro->setText(tr("按顺序使用已启用的服务，不可用时自动更换为下一项。"));
    form->addWidget(intro);
    m_on = new SettingsGroup(tr("已启用"), m_content);
    m_on->setObjectName(QStringLiteral("agentWebEnabledGroup"));
    form->addWidget(m_on);
    m_empty = m_on->addRow(RowSpec{{}, tr("未启用搜索服务，智能体无法联网搜索。"), {}, Placement::Natural, {}},
                           new QWidget(m_content));
    m_empty->setObjectName(QStringLiteral("agentWebEmptyRow"));
    m_off = new SettingsGroup(tr("未启用"), m_content);
    m_off->setObjectName(QStringLiteral("agentWebDisabledGroup"));
    form->addWidget(m_off);
    form->addStretch(1);
    m_scroll->setWidget(holder);
    root->addWidget(m_scroll);

    m_toast = new SettingsParts::SavedToast(this);
    m_slide = new QVariantAnimation(this);
    m_slide->setDuration(Theme::segmentSlideMs());
    m_slide->setEasingCurve(QEasingCurve::OutCubic);
    m_slide->setStartValue(1.0);
    m_slide->setEndValue(0.0);

    // 失焦即存。只看输入框的 editingFinished 不行：点「显示密钥」也会让它失焦，那时还没填完。
    // 切到别的程序（now 为空）不算，多半是去复制密钥。
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget *old, QWidget *now) {
        if (old == nullptr || now == nullptr) return;
        const auto row = m_rows.constFind(m_open);
        if (row == m_rows.constEnd()) return;
        const QWidget *field = row->secret != nullptr ? static_cast<QWidget *>(row->secret) : row->address;
        const auto inside = [field](const QWidget *w) { return w == field || field->isAncestorOf(w); };
        if (inside(old) && !inside(now)) commitDraft();
    });
}

AgentWebSearchPage::Row AgentWebSearchPage::makeRow(const AgentView::WebSearchService &service) {
    const QString id = service.id;
    const auto named = [&id](const char *part) { return QString::fromLatin1(part) + QLatin1Char('_') + id; };
    Row row;
    row.service = service;

    auto *controls = new QWidget(m_content);
    controls->setAttribute(Qt::WA_NoMousePropagation);  // 点在灰掉的上移 / 下移上不算点了这一行
    auto *line = new QHBoxLayout(controls);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(4);
    row.up = moveButton(QStringLiteral("up"), tr("上移"), named("agentWebMoveUp"), controls);
    row.down = moveButton(QStringLiteral("down"), tr("下移"), named("agentWebMoveDown"), controls);
    row.toggle = new ToggleSwitch(controls);
    row.toggle->setObjectName(named("agentWebToggle"));
    row.toggle->setAccessibleName(service.name);
    line->addWidget(row.up);
    line->addWidget(row.down);
    line->addSpacing(8);
    line->addWidget(row.toggle);
    // 状态写在名称下面：说明那一行先占位，updateRow() 填字。
    row.head = new ClickableSettingsRow(RowSpec{service.name, QStringLiteral(" "), {}, Placement::Natural, {}}, controls,
                                        m_off->rowsHost(), true);
    row.head->setObjectName(named("agentWebRow"));
    for (QLabel *label : row.head->findChildren<QLabel *>())
        if (label->property("settingsHelp").toBool()) row.status = label;
    row.status->setObjectName(named("agentWebStatus"));

    // ---------- 展开后的配置 ----------
    row.body = new QWidget(m_off->rowsHost());
    auto *bodyLayout = new QVBoxLayout(row.body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    auto *panel = new QWidget(row.body);
    auto *fields = new QVBoxLayout(panel);
    fields->setContentsMargins(0, 0, 0, 0);
    fields->setSpacing(6);
    row.problem = AgentNoteLabel::caption(panel, named("agentWebProblem"));
    AgentNoteLabel::setTone(row.problem, AgentNoteLabel::Tone::Error);
    row.problem->hide();
    if (service.keyUrl.isEmpty()) {
        row.address = new QLineEdit(panel);
        row.address->setObjectName(named("agentWebAddress"));
        row.address->setAccessibleName(tr("SearXNG 地址"));
        row.address->setPlaceholderText(QStringLiteral("https://searx.example.com"));
        InputSizing::longValue(row.address, "网址：路径长度不定");  // i18n-ignore
        fields->addWidget(row.address);
        fields->addWidget(row.problem);
        auto *help = AgentNoteLabel::caption(panel, named("agentWebHelp"));
        help->setText(tr("实例须启用 JSON 输出格式。"));
        fields->addWidget(help);
        connect(row.address, &QLineEdit::returnPressed, this, &AgentWebSearchPage::commitDraft);
    } else {
        row.secret = new AgentSecretEdit(panel);
        row.secret->lineEdit()->setObjectName(named("agentWebKeyEdit"));
        row.secret->lineEdit()->setAccessibleName(tr("%1 密钥").arg(service.name));
        row.secret->revealButton()->setObjectName(QStringLiteral("agentWebKeyRevealButton"));
        fields->addWidget(row.secret);
        fields->addWidget(row.problem);
        auto *actions = new QHBoxLayout;
        actions->setContentsMargins(0, 0, 0, 0);
        actions->setSpacing(8);
        // 和「关于」页的外链同一种写法：键盘可聚焦，点开交给系统浏览器。
        auto *link = row.link = AgentNoteLabel::caption(panel, named("agentWebKeyLink"));
        link->setWordWrap(false);
        link->setTextFormat(Qt::RichText);
        // 富文本里的链接色排版时就定下了，换主题不会自己跟着变。
        const auto paintLink = [link, url = service.keyUrl.toHtmlEscaped()] {
            link->setText(QStringLiteral("<a href=\"%1\" style=\"color:%2\">%3</a>")
                              .arg(url, qApp->palette().color(QPalette::Link).name(), tr("申请密钥").toHtmlEscaped()));
        };
        paintLink();
        Theme::follow(link, paintLink);
        link->setOpenExternalLinks(true);
        link->setTextInteractionFlags(Qt::TextBrowserInteraction);
        link->setFocusPolicy(Qt::StrongFocus);
        link->setAccessibleName(tr("申请密钥"));
        link->setToolTip(service.keyUrl);
        actions->addWidget(link);
        row.clear = new QPushButton(tr("清除已存密钥"), panel);
        row.clear->setObjectName(named("agentWebClearKey"));
        Theme::markButton(row.clear, Theme::ButtonKind::Ghost);
        actions->addWidget(row.clear);
        // 清除按钮时有时无，这一行的高度不跟着变。
        actions->addStrut(Theme::actionHeight());
        actions->addStretch(1);
        fields->addLayout(actions);
        connect(row.secret->lineEdit(), &QLineEdit::returnPressed, this, &AgentWebSearchPage::commitDraft);
        connect(row.clear, &QPushButton::clicked, this, [this, id] { clearKey(id); });
    }
    bodyLayout->addWidget(new SettingsRow(RowSpec{{}, {}, {}, Placement::Wide, {}}, panel, row.body));
    row.body->hide();  // 先藏再建：FoldMotion 按这一刻的显隐记初始状态
    row.fold = new FoldMotion(row.body, false, row.head);

    connect(row.head, &ClickableSettingsRow::clicked, this, [this, id] { open(m_open == id ? QString() : id); });
    connect(row.toggle, &QAbstractButton::clicked, this, [this, id](bool on) { onToggled(id, on); });
    connect(row.up, &QPushButton::clicked, this, [this, id] { move(id, -1); });
    connect(row.down, &QPushButton::clicked, this, [this, id] { move(id, 1); });
    return row;
}

void AgentWebSearchPage::updateRow(Row &row) {
    using AgentView::WebSearchFailure;
    const AgentView::WebSearchService &service = row.service;
    const bool failed = service.failure != WebSearchFailure::None;
    QString status;
    switch (service.failure) {
    case WebSearchFailure::BadKey: status = tr("密钥无效"); break;
    case WebSearchFailure::Limited: status = tr("额度已用尽或请求过于频繁"); break;
    case WebSearchFailure::Unavailable: status = tr("连接失败"); break;
    case WebSearchFailure::None:
        if (row.address != nullptr) status = service.ready ? tr("无需密钥") : tr("需要地址");
        else if (service.ready) status = tr("已保存密钥");
        else status = service.required ? tr("需要密钥") : tr("密钥可选");
        break;
    }
    row.status->setText(status);
    AgentNoteLabel::setTone(row.status, failed ? AgentNoteLabel::Tone::Error : AgentNoteLabel::Tone::Plain);
    if (row.secret != nullptr) {
        row.secret->setStoredKey(service.ready);
        // 控件默认写「API Key」，这一页统一叫「密钥」；要放在 setStoredKey() 之后，它会重设占位文字。
        if (!service.ready)
            row.secret->lineEdit()->setPlaceholderText(service.required ? tr("尚未保存密钥") : tr("可留空"));
        row.clear->setVisible(service.ready);
    }
}

void AgentWebSearchPage::setServices(const QList<AgentView::WebSearchService> &services, const QStringList &enabled) {
    const bool first = m_rows.isEmpty();
    for (const AgentView::WebSearchService &service : services) {
        if (!m_rows.contains(service.id)) {
            m_catalog.append(service.id);
            m_rows.insert(service.id, makeRow(service));
        }
        Row &row = m_rows[service.id];
        row.service = service;
        if (row.address != nullptr && row.address->text().trimmed() != service.endpoint) {
            row.address->setText(service.endpoint);
        }
        updateRow(row);
    }
    QStringList known;
    for (const QString &id : enabled)
        if (m_rows.contains(id)) known.append(id);  // 认不得的 id 来自更新的版本，不画
    if (!first && known == m_enabled) return;
    m_enabled = known;
    arrange(false);
}

void AgentWebSearchPage::setProblem(const QString &serviceId, const QString &text) {
    const auto row = m_rows.constFind(serviceId);
    if (row == m_rows.constEnd()) return;
    row->problem->setText(text);
    row->problem->setVisible(!text.isEmpty());
}

void AgentWebSearchPage::reset() {
    m_enableWhenReady.clear();
    if (!m_open.isEmpty()) m_rows[m_open].fold->setOpen(false, false);
    m_open.clear();
    for (const Row &row : std::as_const(m_rows)) {
        if (row.secret != nullptr) row.secret->clear();
        row.problem->clear();
        row.problem->hide();
    }
    m_scroll->verticalScrollBar()->setValue(0);
}

void AgentWebSearchPage::onToggled(const QString &id, bool on) {
    commitDraft();  // 可能正好把这一家的密钥存好、已经启用了
    const Row &row = m_rows[id];
    if (on == m_enabled.contains(id)) {
        row.toggle->setChecked(on);
        return;
    }
    if (on && row.service.required && !row.service.ready) {
        row.toggle->setChecked(false);
        open(id);
        m_enableWhenReady = id;
        (row.secret != nullptr ? row.secret->lineEdit() : row.address)->setFocus(Qt::OtherFocusReason);
        return;
    }
    if (on) {
        enable(id);
        return;
    }
    QStringList order = m_enabled;
    order.removeOne(id);
    applyOrder(order, id);
}

void AgentWebSearchPage::enable(const QString &id) {
    QStringList order = m_enabled;
    qsizetype at = order.size();
    // 玩家自己配好的（有密钥或自建）排在公开端点前面。
    if (m_rows.value(id).service.ready) {
        for (at = 0; at < order.size() && m_rows.value(order.at(at)).service.ready; ++at) {}
    }
    order.insert(at, id);
    applyOrder(order, id);
}

void AgentWebSearchPage::move(const QString &id, int step) {
    const qsizetype at = m_enabled.indexOf(id);
    const qsizetype to = at + step;
    if (at < 0 || to < 0 || to >= m_enabled.size()) return;
    commitDraft();
    if (m_enabled.indexOf(id) != at) return;  // 刚存的那家自动启用、插了进来：这一下作废，免得挪错
    QStringList order = m_enabled;
    order.swapItemsAt(at, to);
    const Row &row = m_rows[id];
    const bool onButton = row.up->hasFocus() || row.down->hasFocus();
    applyOrder(order, id);
    // 到头的那颗会灰掉，焦点落回这一行：不然会跳到旁边的「下移」，再按一下又挪回去。
    if (onButton && !(step < 0 ? row.up : row.down)->isEnabled()) row.head->setFocus(Qt::OtherFocusReason);
}

void AgentWebSearchPage::clearKey(const QString &id) {
    m_rows[id].secret->clear();
    setProblem(id, {});
    emit keySubmitted(id, {});
    const Row &row = m_rows[id];
    if (!row.problem->text().isEmpty()) return;
    row.secret->lineEdit()->setFocus(Qt::OtherFocusReason);
    if (row.service.required && m_enabled.contains(id)) {
        // 没有密钥就用不了，移出「已启用」；接着填上新的会自动启用。
        QStringList order = m_enabled;
        order.removeOne(id);
        applyOrder(order, id);
        m_enableWhenReady = id;
        return;
    }
    saved();
}

void AgentWebSearchPage::open(const QString &id) {
    commitDraft();
    if (id == m_open) return;
    if (!m_open.isEmpty()) m_rows[m_open].fold->setOpen(false);
    m_enableWhenReady.clear();
    m_open = id;
    if (!id.isEmpty()) m_rows[id].fold->setOpen(true);
}

void AgentWebSearchPage::commitDraft() {
    const QString id = m_open;
    if (!m_rows.contains(id)) return;
    const Row &row = m_rows[id];
    const QString text = (row.secret != nullptr ? row.secret->text() : row.address->text()).trimmed();
    if (row.secret != nullptr ? text.isEmpty() : text == row.service.endpoint) return;
    setProblem(id, {});
    if (row.secret != nullptr) {
        emit keySubmitted(id, text);
    } else {
        emit endpointSubmitted(text);
    }
    // 槽里会调 setProblem() 或 setServices()。
    if (!row.problem->text().isEmpty()) return;
    if (row.secret != nullptr) row.secret->clear();
    if (row.service.ready && m_enableWhenReady == id) {
        m_enableWhenReady.clear();
        enable(id);
    } else if (!row.service.ready && m_enabled.contains(id)) {  // 地址删空了
        QStringList order = m_enabled;
        order.removeOne(id);
        applyOrder(order, id);
        m_enableWhenReady = id;
    } else {
        saved();
    }
}

void AgentWebSearchPage::applyOrder(const QStringList &order, const QString &moved) {
    m_enabled = order;
    arrange(true, moved);
    emit enabledServicesChanged(order);
    saved();
}

void AgentWebSearchPage::saved() {
    if (isVisible()) m_toast->ping();
}

void AgentWebSearchPage::arrange(bool animate, const QString &moved) {
    animate = animate && Anim::enabled() && isVisible();
    m_slide->stop();
    m_slide->disconnect(this);
    // 记下各块现在画在哪，摆好之后从那儿滑过来（上一趟没滑完也接得上）。组排在前面：行的位移要扣掉组的。
    QWidgetList blocks{m_on, m_off};
    for (const QString &id : std::as_const(m_catalog)) blocks << m_rows[id].head << m_rows[id].body;
    const auto top = [this](const QWidget *w) { return w->mapTo(m_content, QPoint(0, 0)).y(); };
    QHash<const QWidget *, int> before;
    if (animate) {
        for (const QWidget *w : std::as_const(blocks))
            if (w->isVisible()) before.insert(w, top(w));
    }
    // 上一趟停在半路的位置不算数，下面重新排过。
    m_content->layout()->invalidate();
    m_content->layout()->update();
    const QPointer<QWidget> focused = QApplication::focusWidget();

    QStringList rest;
    for (const QString &id : std::as_const(m_catalog))
        if (!m_enabled.contains(id)) rest.append(id);
    QWidget *previous = nullptr;
    const auto chain = [&previous](QWidget *w) {
        if (w == nullptr) return;
        if (previous != nullptr) QWidget::setTabOrder(previous, w);
        previous = w;
    };
    const auto fill = [&](SettingsGroup *group, const QStringList &ids, bool on) {
        QWidget *host = group->rowsHost();
        for (const QString &id : ids) {
            Row &row = m_rows[id];
            for (QWidget *w : {static_cast<QWidget *>(row.head), row.body}) {
                const bool hidden = w->isHidden();
                if (w->parentWidget() != host) w->setParent(host);
                host->layout()->addWidget(w);
                w->setVisible(!hidden || w == row.head);
            }
            row.body->setProperty(SettingsGroup::nestedRowsProperty(), id == ids.constLast());
            row.toggle->setChecked(on);
            row.up->setVisible(on);
            row.down->setVisible(on);
            row.up->setEnabled(id != ids.constFirst());
            row.down->setEnabled(id != ids.constLast());
            for (QWidget *w : {static_cast<QWidget *>(row.head), static_cast<QWidget *>(row.up),
                               static_cast<QWidget *>(row.down), static_cast<QWidget *>(row.toggle)})
                chain(w);
            if (row.secret != nullptr) {
                chain(row.secret->lineEdit());
                chain(row.secret->revealButton());
                chain(row.link);
                chain(row.clear);
            } else {
                chain(row.address);
            }
        }
    };
    m_empty->setVisible(m_enabled.isEmpty());
    m_off->setVisible(!rest.isEmpty());
    fill(m_on, m_enabled, true);
    fill(m_off, rest, false);
    if (focused != nullptr && !focused->hasFocus() && isAncestorOf(focused)) focused->setFocus(Qt::OtherFocusReason);
    if (!animate) return;

    // 把排队的版面请求当场处理完，才量得到新位置。
    for (int i = 0; i < 4; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    struct Shift {
        QPointer<QWidget> widget;
        int y;
        int offset;
    };
    QList<Shift> shifts;
    QHash<const QWidget *, int> offsets;
    for (QWidget *w : std::as_const(blocks)) {
        if (!w->isVisible() || !before.contains(w)) continue;
        const QWidget *group = m_on->isAncestorOf(w) ? m_on : m_off;
        const int offset = before.value(w) - top(w) - (w == group ? 0 : offsets.value(group));
        offsets.insert(w, offset);
        if (offset != 0) shifts.append({w, w->y(), offset});
    }
    if (m_rows.contains(moved)) {
        m_rows[moved].head->raise();
        m_rows[moved].body->raise();
    }
    const auto place = [shifts](qreal left) {
        for (const Shift &shift : shifts)
            if (shift.widget != nullptr) shift.widget->move(shift.widget->x(), shift.y + qRound(shift.offset * left));
    };
    place(1.0);
    connect(m_slide, &QVariantAnimation::valueChanged, this, [place](const QVariant &v) { place(v.toReal()); });
    m_slide->start();
}

void AgentWebSearchPage::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    if (!event->spontaneous()) commitDraft();
}
