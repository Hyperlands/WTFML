/**
 * @file MultiplayerNetworkDetail.cpp
 * @brief 「网络详情」浮层的内容，以及联机页共用的小部件（见 MultiplayerParts.hpp）。
 */
#include "MultiplayerNetworkDetail.hpp"

#include "Animations.hpp"
#include "MainWindowPageLayout.hpp"
#include "MultiplayerParts.hpp"
#include "VersionIcons.hpp"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QPainter>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariantAnimation>

namespace MultiplayerParts {
namespace {

QColor toneFill(Theme::BadgeTone tone) {
    const Theme::Tokens t = Theme::tokens();
    switch (tone) {
    case Theme::BadgeTone::Accent: return t.primary;
    case Theme::BadgeTone::Ok: return t.ok;
    case Theme::BadgeTone::Warn: return t.warn;
    case Theme::BadgeTone::Danger: return t.danger;
    case Theme::BadgeTone::Neutral: break;
    }
    return t.disabled;
}


}  // namespace

QColor toneInk(Theme::BadgeTone tone) {
    const Theme::Tokens t = Theme::tokens();
    switch (tone) {
    case Theme::BadgeTone::Accent: return Theme::textTone(t.accentInk, t.deep);
    case Theme::BadgeTone::Ok: return Theme::textTone(t.okInk, t.ok);
    case Theme::BadgeTone::Warn: return Theme::textTone(t.warnInk, t.warn);
    case Theme::BadgeTone::Danger: return Theme::textTone(t.dangerInk, t.danger);
    case Theme::BadgeTone::Neutral: break;
    }
    return t.secondary;
}

void tint(QWidget *widget, std::function<QColor()> ink) {
    const auto apply = [widget, ink = std::move(ink)] { AgentPageParts::setInk(widget, ink()); };
    apply();
    Theme::follow(widget, apply);
}

QLabel *label(QWidget *parent, const QString &text, int px, int weight) {
    auto *l = new QLabel(text, parent);
    l->setFont(AgentPageParts::pxFont(l->font(), px, weight));
    return l;
}

QLabel *caption(QWidget *parent, const QString &text) {
    QLabel *l = label(parent, text, Theme::textSize(Theme::TextRole::Caption));
    MainWindowPageLayout::markTextRole(l, Theme::secondaryTextRoleValue());
    return l;
}

QFont monoFont(int px, int weight) {
    QFont font(QStringLiteral("Cascadia Mono"));
    font.setStyleHint(QFont::Monospace);
    return AgentPageParts::pxFont(font, px, weight);
}

QString memberName(const QString &name) {
    return name.isEmpty() ? QCoreApplication::translate("MultiplayerParts", "未知玩家") : name;
}

QString linkText(Network::LinkMode link) {
    switch (link) {
    case Network::LinkMode::Self: return QCoreApplication::translate("MultiplayerParts", "本机");
    case Network::LinkMode::Direct: return QCoreApplication::translate("MultiplayerParts", "直连");
    case Network::LinkMode::Relay: return QCoreApplication::translate("MultiplayerParts", "已连接");
    case Network::LinkMode::Connecting: return QCoreApplication::translate("MultiplayerParts", "连接中");
    case Network::LinkMode::Disconnected: return QCoreApplication::translate("MultiplayerParts", "已断开");
    }
    return {};
}

QString latencyText(qint64 ms) {
    return ms < 0 ? QString() : ms == 0 ? QStringLiteral("<1 ms") : QStringLiteral("%1 ms").arg(ms);
}

StepMark::StepMark(QWidget *parent) : QWidget(parent) {
    setFixedSize(18, 18);
    m_pulse = new QVariantAnimation(this);
    m_pulse->setDuration(1400);
    m_pulse->setLoopCount(-1);
    m_pulse->setKeyValueAt(0.0, 1.0);
    m_pulse->setKeyValueAt(0.5, 0.35);
    m_pulse->setKeyValueAt(1.0, 1.0);
    connect(m_pulse, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
}

void StepMark::setMark(Mark mark) {
    if (m_mark == mark) return;
    m_mark = mark;
    syncPulse();
    update();
}

void StepMark::syncPulse() {
    if (m_mark == Mark::Active && isVisible() && Anim::enabled()) {
        if (m_pulse->state() != QAbstractAnimation::Running) m_pulse->start();
    } else {
        m_pulse->stop();
    }
}

void StepMark::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    syncPulse();
}

void StepMark::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    m_pulse->stop();
}

void StepMark::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const Theme::Tokens t = Theme::tokens();
    const QRectF box(rect());
    switch (m_mark) {
    case Mark::Pending:
        p.setPen(QPen(t.disabled, 1.5));
        p.drawEllipse(box.adjusted(4, 4, -4, -4));
        return;
    case Mark::Active: {
        QColor ring = t.primary;
        ring.setAlphaF(0.28);
        p.setPen(Qt::NoPen);
        p.setBrush(ring);
        p.drawEllipse(box.adjusted(1, 1, -1, -1));
        if (m_pulse->state() == QAbstractAnimation::Running) p.setOpacity(m_pulse->currentValue().toReal());
        p.setBrush(t.primary);
        p.drawEllipse(box.adjusted(5, 5, -5, -5));
        return;
    }
    case Mark::Done:
        VersionIcons::paintLine(p, QStringLiteral("check"), box, toneInk(Theme::BadgeTone::Ok), 2.4);
        return;
    case Mark::Failed:
        VersionIcons::paintLine(p, QStringLiteral("close"), box, toneInk(Theme::BadgeTone::Danger), 2.4);
        return;
    }
}

StatusDot::StatusDot(QWidget *parent) : QWidget(parent) { setFixedSize(7, 7); }

void StatusDot::setTone(Theme::BadgeTone tone) {
    m_tone = tone;
    update();
}

void StatusDot::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(toneFill(m_tone));
    p.drawEllipse(QRectF(rect()));
}

ToneBadge::ToneBadge(QWidget *parent) : QLabel(parent) {
    setFixedHeight(22);
    setAlignment(Qt::AlignCenter);
    setFont(AgentPageParts::pxFont(font(), Theme::textSize(Theme::TextRole::Caption)));
    Theme::tabularDigits(this);
    Theme::follow(this, [this] { apply(); });
}

void ToneBadge::show(const QString &text, Theme::BadgeTone tone) {
    setText(text);
    setVisible(!text.isEmpty());
    if (tone == m_tone && !styleSheet().isEmpty()) return;
    m_tone = tone;
    apply();
}

void ToneBadge::apply() {
    const Theme::Tokens t = Theme::tokens();
    const QColor fill = m_tone == Theme::BadgeTone::Ok       ? t.okSoft
                        : m_tone == Theme::BadgeTone::Warn   ? t.warnSoft
                        : m_tone == Theme::BadgeTone::Danger ? t.dangerSoft
                        : m_tone == Theme::BadgeTone::Accent ? t.selected
                                                             : t.subtle;
    setStyleSheet(QStringLiteral("QLabel { background-color: %1; color: %2; border-radius: 11px; padding: 0 9px; }")
                      .arg(fill.name(QColor::HexArgb), toneInk(m_tone).name(QColor::HexArgb)));
}

}  // namespace MultiplayerParts

using namespace MultiplayerParts;

namespace {

void clearGrid(QGridLayout *grid) {
    while (QLayoutItem *item = grid->takeAt(0)) {
        delete item->widget();
        delete item;
    }
}

QLabel *value(QWidget *parent, const QString &text) {
    QLabel *l = label(parent, text, 13);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    l->setFocusPolicy(Qt::NoFocus);
    return l;
}

QGridLayout *section(QWidget *box, const QString &title) {
    auto *layout = new QVBoxLayout(box);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);
    layout->addWidget(label(box, title, 14, QFont::DemiBold));
    auto *grid = new QGridLayout;
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(20);
    grid->setVerticalSpacing(8);
    layout->addLayout(grid);
    return grid;
}

}  // namespace

MultiplayerNetworkDetail::MultiplayerNetworkDetail(QWidget *parent) : QWidget(parent) {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 8);  // 加上对话框自己的 12，和分组间距一样是 20
    root->setSpacing(20);
    auto *localBox = new QWidget(this);
    m_local = section(localBox, tr("本机"));
    m_local->setColumnMinimumWidth(0, 112);
    m_local->setColumnStretch(1, 1);
    root->addWidget(localBox);
    m_memberBox = new QWidget(this);
    m_members = section(m_memberBox, tr("成员"));
    for (int c = 0; c < 5; ++c) m_members->setColumnStretch(c, c < 4 ? 2 : 1);
    root->addWidget(m_memberBox);
    m_note = caption(this);
    m_note->setWordWrap(true);
    m_note->hide();
    root->addWidget(m_note);

    // 这一格由 InlineMessageBox 挪到「关闭」那一行的左边。
    auto *actions = new QWidget(this);
    actions->setProperty("wtfmlPromptActionsLead", true);
    auto *row = new QHBoxLayout(actions);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);
    m_copy = new QPushButton(tr("复制摘要"), actions);
    m_copy->setObjectName(QStringLiteral("multiplayerCopySummary"));
    auto *exportLogs = new QPushButton(tr("导出日志…"), actions);
    exportLogs->setObjectName(QStringLiteral("multiplayerDetailExport"));
    for (QPushButton *b : {m_copy, exportLogs}) {
        b->setAutoDefault(false);
        b->setProperty("wtfmlRoomy", true);
        Theme::markButton(b, Theme::ButtonKind::Neutral);
        row->addWidget(b);
    }
    row->addStretch(1);
    root->addWidget(actions);
    connect(m_copy, &QPushButton::clicked, this, [this] {
        emit copyRequested();
        m_copy->setText(tr("已复制"));
        QTimer::singleShot(1400, m_copy, [this] { m_copy->setText(tr("复制摘要")); });
    });
    connect(exportLogs, &QPushButton::clicked, this, &MultiplayerNetworkDetail::exportRequested);
}

void MultiplayerNetworkDetail::setNote(const QString &text) {
    m_note->setText(text);
    m_note->setVisible(!text.isEmpty());
}

void MultiplayerNetworkDetail::setContent(const QString &coreVersion, const Network::RoomInfo &room,
                                          const QList<Network::MemberInfo> &members) {
    clearGrid(m_local);
    clearGrid(m_members);
    const auto line = [this](const QString &name, const QString &text) {
        if (text.isEmpty()) return;
        const int row = m_local->rowCount();
        m_local->addWidget(caption(this, name), row, 0);
        m_local->addWidget(value(this, text), row, 1);
    };
    line(tr("联机组件"), coreVersion.isEmpty() ? QString() : QStringLiteral("EasyTier %1").arg(coreVersion));
    for (const Network::MemberInfo &m : members) {
        if (!m.isSelf) continue;
        line(tr("NAT 类型"), m.natType);
        line(tr("虚拟 IP"), m.virtualIp);
    }
    line(tr("共享端口"), room.gamePort == 0 ? QString() : QString::number(room.gamePort));
    line(tr("本机地址"), room.localAddress);

    bool others = false;
    int row = 0;
    const QStringList heads{tr("玩家"), tr("虚拟 IP"), tr("NAT 类型"), tr("连接方式"), tr("延迟")};
    for (int c = 0; c < heads.size(); ++c) m_members->addWidget(caption(this, heads.at(c)), row, c);
    for (const Network::MemberInfo &m : members) {
        if (m.isSelf) continue;
        others = true;
        ++row;
        const auto cell = [](const QString &text) { return text.isEmpty() ? QStringLiteral("—") : text; };
        m_members->addWidget(value(this, memberName(m.name)), row, 0);
        m_members->addWidget(value(this, cell(m.virtualIp)), row, 1);
        m_members->addWidget(value(this, cell(m.natType)), row, 2);
        // 房客之间没连通是常态，不影响游戏，不写「连接中」。
        const bool unknown = room.role == Network::SessionRole::Guest && !m.isHost && m.link == Network::LinkMode::Connecting;
        m_members->addWidget(value(this, cell(unknown ? QString() : linkText(m.link))), row, 3);
        m_members->addWidget(value(this, cell(unknown ? QString() : latencyText(m.latencyMs))), row, 4);
    }
    m_memberBox->setVisible(others);
}
