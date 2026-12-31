/**
 * @file MultiplayerPage.cpp
 * @brief 「联机」页的搭建与各状态的显示（见 .hpp）。
 */
#include "MultiplayerPage.hpp"

#include "AgentPageParts.hpp"
#include "Animations.hpp"
#include "ElidedLabel.hpp"
#include "InputSizing.hpp"
#include "LoadingState.hpp"
#include "MainWindowPageLayout.hpp"
#include "MultiplayerParts.hpp"
#include "SettingsPageParts.hpp"
#include "TaskProgressBar.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QComboBox>
#include <QEnterEvent>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QIcon>
#include <QLineEdit>
#include <QLocale>
#include <QPainter>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

using namespace MultiplayerParts;
using AgentPageParts::iconButton;
using AgentPageParts::markOpen;
using AgentPageParts::PopMenu;
using AgentPageParts::pxFont;
using Network::ConnectStep;
using Network::LinkMode;
using Network::SessionRole;
using Network::SessionState;
using SettingsParts::ExpandSection;
using SettingsParts::FoldMotion;
using SettingsParts::Placement;
using SettingsParts::RowSpec;
using SettingsParts::SettingsGroup;
using SettingsParts::SettingsRow;
using Theme::BadgeTone;
using Theme::ButtonKind;

namespace {

constexpr int kColumnMax = 760;
constexpr int kCopiedMs = 1400;
constexpr int kSlowLatencyMs = 150;

QPushButton *button(QWidget *parent, const char *name, const QString &text, ButtonKind kind) {
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QString::fromLatin1(name));
    b->setAutoDefault(false);
    Theme::markButton(b, kind);
    return b;
}

/// 按钮前的线稿图标，颜色跟按钮的档位和主题走。
void setButtonIcon(QPushButton *b, const QString &icon) {
    const bool first = !b->property("multiplayerIcon").isValid();
    b->setProperty("multiplayerIcon", icon);
    const auto apply = [b] {
        const bool primary = b->property("wtfmlPrimaryIcon").toBool();
        const QColor ink = primary ? Theme::tokens().onPrimary : Theme::neutralInkColor();
        b->setIcon(VersionIcons::line(b->property("multiplayerIcon").toString(), 16, ink));
        b->setIconSize(QSize(16, 16));
    };
    apply();
    if (first) Theme::follow(b, apply);
}

ElidedLabel *elided(QWidget *parent, int px, int weight = QFont::Normal, bool secondary = false) {
    auto *l = new ElidedLabel(parent);
    l->setFont(pxFont(l->font(), px, weight));
    l->setMinimumWidth(1);
    if (secondary) MainWindowPageLayout::markTextRole(l, Theme::secondaryTextRoleValue());
    return l;
}

QWidget *addWide(SettingsGroup *group, QWidget *content) {
    return group->addRow(RowSpec{{}, {}, {}, Placement::Wide, {}}, content);
}

QHBoxLayout *line(QWidget *box, int spacing = 12) {
    auto *h = new QHBoxLayout(box);
    h->setContentsMargins(0, 4, 0, 4);
    h->setSpacing(spacing);
    return h;
}

/// 提示行：图标 + 标题 + 说明 + 右侧按钮。
QWidget *notice(QWidget *parent, const QString &icon, BadgeTone tone, QLabel **title, QLabel **text,
                QPushButton *action) {
    auto *group = new SettingsGroup(QString(), parent, false);
    auto *box = new QWidget(group);
    auto *h = line(box);
    auto *mark = new QLabel(box);
    mark->setFixedSize(20, 20);
    const auto paint = [mark, icon, tone] { mark->setPixmap(VersionIcons::line(icon, 20, toneInk(tone))); };
    paint();
    Theme::follow(mark, paint);
    h->addWidget(mark);
    auto *words = new QVBoxLayout;
    words->setSpacing(2);
    if (title != nullptr) {
        *title = label(box, QString(), 14, QFont::Medium);
        (*title)->setWordWrap(true);
        words->addWidget(*title);
    }
    if (text != nullptr) {
        *text = caption(box);
        (*text)->setWordWrap(true);
        words->addWidget(*text);
    }
    h->addLayout(words, 1);
    if (action != nullptr) h->addWidget(action);
    addWide(group, box);
    return group;
}

/// 分段控件。
QWidget *segments(QWidget *parent, const QStringList &texts, QList<QPushButton *> *out) {
    auto *box = new QWidget(parent);
    auto *h = new QHBoxLayout(box);
    h->setContentsMargins(3, 3, 3, 3);
    h->setSpacing(2);
    for (const QString &text : texts) {
        auto *b = new QPushButton(text, box);
        b->setAutoDefault(false);
        h->addWidget(b);
        out->append(b);
    }
    Theme::markSegmented(box, *out);
    return box;
}

int checkedIndex(const QList<QPushButton *> &buttons) {
    for (int i = 0; i < buttons.size(); ++i)
        if (buttons.at(i)->isChecked()) return i;
    return 0;
}

}  // namespace

namespace MultiplayerParts {

/// 成员一行。数据变化时只改字和徽章；「…」在悬停、键盘聚焦或菜单打开时露出。
class MemberRow final : public QWidget {
public:
    explicit MemberRow(QWidget *parent) : QWidget(parent) {
        setFixedHeight(52);
        setAttribute(Qt::WA_Hover, true);
        auto *h = new QHBoxLayout(this);
        h->setContentsMargins(14, 0, 14, 0);
        h->setSpacing(10);
        m_name = elided(this, 14, QFont::Medium);
        m_name->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        h->addWidget(m_name);
        m_host = new ToneBadge(this);
        h->addWidget(m_host);
        h->addStretch(1);
        m_link = new ToneBadge(this);
        h->addWidget(m_link);
        m_latency = label(this, QString(), 13, QFont::Medium);
        m_latency->setFixedWidth(64);
        m_latency->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        Theme::tabularDigits(m_latency);
        tint(m_latency, [this] { return toneInk(m_slow ? BadgeTone::Warn : BadgeTone::Ok); });
        h->addWidget(m_latency);
        menu = iconButton(this, QStringLiteral("multiplayerMemberMenu"), QStringLiteral("more"),
                          QCoreApplication::translate("MultiplayerPage", "成员操作"), 28, 16);
        m_fade = new QGraphicsOpacityEffect(menu);
        m_fade->setOpacity(0);
        menu->setGraphicsEffect(m_fade);
        menu->installEventFilter(this);
        h->addWidget(menu);
        m_motion = new QPropertyAnimation(m_fade, "opacity", this);
    }

    /// @p showLink 为 false 时连接方式和延迟留空：房客之间不一定直连，看到的状态与能不能玩无关。
    void setMember(const Network::MemberInfo &m, bool canManage, bool showLink) {
        const QString name = memberName(m.name);
        const bool nameChanged = name != m_name->text();
        if (nameChanged) {
            m_name->setText(name);
            m_name->updateGeometry();
            menu->setAccessibleName(QCoreApplication::translate("MultiplayerPage", "%1 的成员操作").arg(name));
        }
        m_host->show(m.isHost ? QCoreApplication::translate("MultiplayerPage", "房主") : QString(), BadgeTone::Accent);
        const BadgeTone tone = m.link == LinkMode::Direct         ? BadgeTone::Ok
                               : m.link == LinkMode::Disconnected ? BadgeTone::Danger
                                                                  : BadgeTone::Neutral;
        m_link->show(showLink ? linkText(m.link) : QString(), tone);
        const QString latency = !showLink || m.link == LinkMode::Disconnected ? QString() : latencyText(m.latencyMs);
        if (latency != m_latency->text()) m_latency->setText(latency);
        const bool slow = m.latencyMs >= kSlowLatencyMs;
        if (slow != m_slow) {
            m_slow = slow;
            AgentPageParts::setInk(m_latency, toneInk(slow ? BadgeTone::Warn : BadgeTone::Ok));
        }
        // 不能管理的行（自己、房客看到的所有人）也留着这一格，延迟那一列才对得齐。
        menu->setEnabled(canManage && !m.isSelf);
        menu->setFocusPolicy(menu->isEnabled() ? Qt::StrongFocus : Qt::NoFocus);
        menu->setVisible(canManage);
        reveal();
    }

    void setMenuOpen(bool open) {
        m_open = open;
        markOpen(menu, open);
        reveal();
    }

    QPushButton *menu = nullptr;

protected:
    void enterEvent(QEnterEvent *event) override {
        QWidget::enterEvent(event);
        m_hover = true;
        reveal();
        update();
    }
    void leaveEvent(QEvent *event) override {
        QWidget::leaveEvent(event);
        m_hover = false;
        reveal();
        update();
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut)
            QTimer::singleShot(0, this, [this] { reveal(); });
        return QWidget::eventFilter(watched, event);
    }
    void paintEvent(QPaintEvent *) override {
        if (!m_hover && !m_open) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(Theme::tokens().hover);
        p.drawRoundedRect(QRectF(rect()), 10, 10);
    }

private:
    void reveal() {
        const qreal target = menu->isEnabled() && (m_hover || m_open || menu->hasFocus()) ? 1.0 : 0.0;
        if (qFuzzyCompare(m_target + 1, target + 1)) return;
        m_target = target;
        m_motion->stop();
        if (!Anim::enabled() || !isVisible()) {
            m_fade->setOpacity(target);
            return;
        }
        m_motion->setDuration(target > 0 ? 100 : 160);
        m_motion->setStartValue(m_fade->opacity());
        m_motion->setEndValue(target);
        m_motion->start();
    }

    ElidedLabel *m_name = nullptr;
    ToneBadge *m_host = nullptr;
    ToneBadge *m_link = nullptr;
    QLabel *m_latency = nullptr;
    QGraphicsOpacityEffect *m_fade = nullptr;
    QPropertyAnimation *m_motion = nullptr;
    qreal m_target = 0;
    bool m_hover = false;
    bool m_open = false;
    bool m_slow = false;
};

}  // namespace MultiplayerParts

// ---------------------------------------------------------------------------
// 搭建
// ---------------------------------------------------------------------------

MultiplayerPage::MultiplayerPage(QWidget *parent) : ThemeBackground(Theme::Part::PageBackground, parent) {
    setObjectName(QStringLiteral("multiplayerPage"));
    setMinimumWidth(0);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, Theme::pageInsetRight(), 0);
    root->setSpacing(0);
    buildHeader(root);
    m_stack = new QStackedWidget(this);
    m_stack->setObjectName(QStringLiteral("multiplayerStack"));
    root->addWidget(m_stack, 1);
    // 顺序就是 Pane。
    buildSetup();
    buildIdle();
    buildRoom();
    buildConnecting();
    buildError();
    buildEnded();

    m_clock = new QTimer(this);
    m_clock->setInterval(1000);
    connect(m_clock, &QTimer::timeout, this, &MultiplayerPage::syncBadge);
    connect(m_clock, &QTimer::timeout, this, &MultiplayerPage::syncReconnect);
    setState(SessionState::Idle);
}

QVBoxLayout *MultiplayerPage::addPane() {
    auto *scroll = new Theme::GutterScrollArea(m_stack);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *holder = new QWidget(scroll);
    auto *outer = new QHBoxLayout(holder);
    outer->setContentsMargins(Theme::pageInsetLeft(), 4, Theme::contentToScrollBarGap(), 32);
    auto *content = new QWidget(holder);
    content->setMaximumWidth(kColumnMax);
    content->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    outer->addStretch(1);
    outer->addWidget(content, 1000);
    outer->addStretch(1);
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(20);
    scroll->setWidget(holder);
    m_stack->addWidget(scroll);
    return layout;
}

void MultiplayerPage::buildHeader(QVBoxLayout *root) {
    auto *header = new QWidget(this);
    auto *outer = new QHBoxLayout(header);
    outer->setContentsMargins(Theme::pageInsetLeft(), Theme::pageTitleInsetTop(), Theme::scrollBarGutterInset(), 14);
    auto *inner = new QWidget(header);
    inner->setMaximumWidth(kColumnMax);
    inner->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    outer->addStretch(1);
    outer->addWidget(inner, 1000);
    outer->addStretch(1);
    auto *h = new QHBoxLayout(inner);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(6);
    auto *title = new QLabel(tr("联机"), inner);
    title->setObjectName(QStringLiteral("multiplayerTitle"));
    MainWindowPageLayout::markTextRole(title, Theme::pageTitleTextRoleValue());
    Theme::markDisplay(title, Theme::textFont(title->font(), Theme::TextRole::Display));
    h->addWidget(title);
    h->addSpacing(8);
    m_badge = new ToneBadge(inner);
    m_badge->setObjectName(QStringLiteral("multiplayerBadge"));
    h->addWidget(m_badge);
    h->addStretch(1);
    m_leave = button(inner, "multiplayerLeave", tr("关闭房间"), ButtonKind::Danger);
    h->addWidget(m_leave);
    m_more = iconButton(inner, QStringLiteral("multiplayerMore"), QStringLiteral("more"), tr("更多操作"), 28, 16);
    h->addWidget(m_more);
    auto *settings =
        iconButton(inner, QStringLiteral("multiplayerSettings"), QStringLiteral("gear"), tr("联机设置"), 28, 16);
    h->addWidget(settings);
    root->addWidget(header);
    connect(m_leave, &QPushButton::clicked, this, &MultiplayerPage::leaveRequested);
    connect(m_more, &QPushButton::clicked, this, &MultiplayerPage::showMore);
    connect(settings, &QPushButton::clicked, this, &MultiplayerPage::settingsRequested);
}

namespace {

/// 居中的一块：图标、手写体标题、说明，按钮由调用方接着加。
QVBoxLayout *centered(QVBoxLayout *pane, const QString &icon, BadgeTone tone, QLabel **title, QLabel **text) {
    auto *box = new QWidget;
    auto *v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(12);
    auto *mark = new QLabel(box);
    mark->setAlignment(Qt::AlignCenter);
    const auto paint = [mark, icon, tone] { mark->setPixmap(VersionIcons::line(icon, 40, toneInk(tone), 1.4)); };
    paint();
    Theme::follow(mark, paint);
    v->addWidget(mark);
    *title = new QLabel(box);
    (*title)->setAlignment(Qt::AlignCenter);
    (*title)->setWordWrap(true);
    Theme::markDisplay(*title, Theme::textFont((*title)->font(), Theme::TextRole::Empty));
    v->addWidget(*title);
    *text = label(box, QString());
    (*text)->setAlignment(Qt::AlignCenter);
    (*text)->setWordWrap(true);
    MainWindowPageLayout::markTextRole(*text, Theme::secondaryTextRoleValue());
    v->addWidget(*text);
    pane->addStretch(2);
    pane->addWidget(box);
    pane->addStretch(3);
    return v;
}

void buttonLine(QVBoxLayout *layout, const QList<QPushButton *> &buttons) {
    auto *h = new QHBoxLayout;
    h->setContentsMargins(0, 8, 0, 0);
    h->setSpacing(8);
    h->addStretch(1);
    for (QPushButton *b : buttons) h->addWidget(b);
    h->addStretch(1);
    layout->addLayout(h);
}

}  // namespace

void MultiplayerPage::buildSetup() {
    QVBoxLayout *v = centered(addPane(), QStringLiteral("users"), BadgeTone::Accent, &m_setupTitle, &m_setupText);
    QWidget *box = m_setupTitle->parentWidget();
    m_setupText->setObjectName(QStringLiteral("multiplayerSetupText"));
    Theme::tabularDigits(m_setupText);
    m_setupProblem = label(box, QString());
    m_setupProblem->setObjectName(QStringLiteral("multiplayerSetupProblem"));
    m_setupProblem->setAlignment(Qt::AlignCenter);
    m_setupProblem->setWordWrap(true);
    tint(m_setupProblem, [] { return toneInk(BadgeTone::Danger); });
    v->addWidget(m_setupProblem);
    m_setupBar = new TaskProgressBar(box);
    m_setupBar->setObjectName(QStringLiteral("multiplayerSetupBar"));
    m_setupBar->setFixedSize(360, 4);
    m_setupBar->setRange(0, 1000);
    v->addWidget(m_setupBar, 0, Qt::AlignHCenter);
    m_install = button(box, "multiplayerInstall", tr("下载组件"), ButtonKind::Primary);
    m_import = button(box, "multiplayerImport", tr("从本地导入…"), ButtonKind::Ghost);
    m_cancelInstall = button(box, "multiplayerCancelInstall", tr("取消"), ButtonKind::Neutral);
    buttonLine(v, {m_install, m_import, m_cancelInstall});
    connect(m_install, &QPushButton::clicked, this, &MultiplayerPage::installRequested);
    connect(m_import, &QPushButton::clicked, this, &MultiplayerPage::importRequested);
    connect(m_cancelInstall, &QPushButton::clicked, this, &MultiplayerPage::cancelInstallRequested);
}

QWidget *MultiplayerPage::makeInstanceLine(QWidget *parent, QPushButton *action, QLabel **icon, ElidedLabel **name,
                                           ElidedLabel **meta, QPushButton *before) {
    auto *box = new QWidget(parent);
    auto *h = line(box);
    *icon = new QLabel(box);
    (*icon)->setFixedSize(32, 32);
    (*icon)->setScaledContents(true);
    h->addWidget(*icon);
    auto *words = new QVBoxLayout;
    words->setSpacing(2);
    *name = elided(box, 14, QFont::Medium);
    *meta = elided(box, 13, QFont::Normal, true);
    words->addWidget(*name);
    words->addWidget(*meta);
    h->addLayout(words, 1);
    if (before != nullptr) {
        before->setParent(box);
        h->addWidget(before);
    }
    action->setParent(box);
    h->addWidget(action);
    return box;
}

void MultiplayerPage::buildIdle() {
    QVBoxLayout *v = addPane();
    QWidget *form = v->parentWidget();

    // ---------- 联机实例 ----------
    auto *instanceGroup = new SettingsGroup(tr("联机实例"), form);
    v->addWidget(instanceGroup);
    m_instanceCombo = new QComboBox(instanceGroup);
    m_instanceCombo->setObjectName(QStringLiteral("multiplayerInstanceCombo"));
    m_instanceCombo->setPlaceholderText(tr("暂无已安装的实例"));
    m_instanceCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_instanceCombo->setMinimumContentsLength(16);
    instanceGroup->addRow({tr("实例"), tr("建房、加入和启动游戏都用它，不跟随主页选中的实例。"), {},
                           Placement::Natural, {}},
                          m_instanceCombo);

    // ---------- 创建房间 ----------
    auto *host = new SettingsGroup(tr("创建房间"), form);
    v->addWidget(host);
    QWidget *sources = segments(host, {tr("局域网世界"), tr("本地服务端"), tr("指定端口")}, &m_sources);
    sources->setObjectName(QStringLiteral("multiplayerSources"));
    m_sources.first()->setChecked(true);
    auto *sourceRow = host->addRow(
        {tr("联机来源"), tr("该服务端已开启正版验证，仅微软账号可加入。"), {}, Placement::Natural, {}}, sources);
    for (QLabel *l : sourceRow->findChildren<QLabel *>())
        if (l->property("settingsHelp").toBool()) m_onlineModeNote = l;
    m_onlineModeNote->setObjectName(QStringLiteral("multiplayerOnlineModeNote"));

    auto *serverCell = new QWidget(host);
    auto *serverLine = new QHBoxLayout(serverCell);
    serverLine->setContentsMargins(0, 0, 0, 0);
    serverLine->setSpacing(8);
    m_serverCombo = new QComboBox(serverCell);
    m_serverCombo->setObjectName(QStringLiteral("multiplayerServerCombo"));
    m_serverCombo->setPlaceholderText(tr("暂无本地服务端"));
    m_serverCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_serverCombo->setMinimumContentsLength(16);
    serverLine->addWidget(m_serverCombo);
    auto *manage = button(serverCell, "multiplayerManageServers", tr("管理"), ButtonKind::Ghost);
    serverLine->addWidget(manage);
    m_serverRow = host->addRow({tr("目标服务端"), {}, {}, Placement::Natural, {}}, serverCell);

    m_port = new QSpinBox(host);
    m_port->setObjectName(QStringLiteral("multiplayerPort"));
    m_port->setRange(1024, 65535);
    m_port->setValue(25565);
    InputSizing::shortValue(m_port, 0);
    m_portRow = host->addRow({tr("本机端口"), {}, {}, Placement::Natural, {}}, Theme::makeNumberStepper(host, m_port, 80));

    // ---------- 房间选项（折叠） ----------
    m_options = button(host, "multiplayerOptions", tr("展开"), ButtonKind::Ghost);
    auto *optionsRow = host->addRow({tr("房间选项"), QStringLiteral(" "), {}, Placement::Natural, {}}, m_options);
    for (QLabel *l : optionsRow->findChildren<QLabel *>())
        if (l->property("settingsHelp").toBool()) m_optionsSummary = l;
    auto *fold = new QWidget(host->rowsHost());
    fold->setProperty(SettingsGroup::nestedRowsProperty(), false);
    auto *foldLayout = new QVBoxLayout(fold);
    foldLayout->setContentsMargins(0, 0, 0, 0);
    foldLayout->setSpacing(0);
    const auto foldRow = [&](const QString &text, QWidget *control, Placement placement) {
        foldLayout->addWidget(new SettingsRow(RowSpec{text, {}, {}, placement, {}}, control, fold));
    };
    m_roomName = new QLineEdit(fold);
    m_roomName->setObjectName(QStringLiteral("multiplayerRoomName"));
    m_roomName->setMaxLength(24);
    m_roomName->setPlaceholderText(tr("周末生存"));
    InputSizing::shortValue(m_roomName, InputSizing::kNameChars, InputSizing::Script::Han);
    foldRow(tr("房间名称"), m_roomName, Placement::Column);
    foldRow(tr("访问方式"), segments(fold, {tr("凭邀请码"), tr("需房主批准")}, &m_access), Placement::Natural);
    m_access.first()->setChecked(true);
    m_maxPlayers = new QSpinBox(fold);
    m_maxPlayers->setObjectName(QStringLiteral("multiplayerMaxPlayers"));
    m_maxPlayers->setRange(2, 32);
    m_maxPlayers->setValue(8);
    InputSizing::shortValue(m_maxPlayers, 0);
    foldRow(tr("人数上限"), Theme::makeNumberStepper(fold, m_maxPlayers, 56), Placement::Natural);
    host->rowsHost()->layout()->addWidget(fold);
    fold->hide();  // 先藏再建：FoldMotion 按这一刻的显隐记初始状态
    m_optionsFold = new FoldMotion(fold, false, optionsRow);

    m_create = button(host, "multiplayerCreate", tr("创建房间"), ButtonKind::Primary);
    addWide(host, makeInstanceLine(host, m_create, &m_createIcon, &m_createName, &m_createMeta));
    m_createName->setObjectName(QStringLiteral("multiplayerCreateName"));

    // ---------- 加入房间 ----------
    auto *join = new SettingsGroup(tr("加入房间"), form);
    v->addWidget(join);
    auto *joinBox = new QWidget(join);
    auto *joinLayout = new QVBoxLayout(joinBox);
    joinLayout->setContentsMargins(0, 4, 0, 4);
    joinLayout->setSpacing(6);
    auto *joinLine = new QHBoxLayout;
    joinLine->setSpacing(10);
    m_code = new QLineEdit(joinBox);
    m_code->setObjectName(QStringLiteral("multiplayerInviteEdit"));
    m_code->setAccessibleName(tr("邀请码"));
    m_code->setPlaceholderText(QStringLiteral("U/XXXX-XXXX-XXXX-XXXX"));
    m_code->setFont(monoFont(14));
    InputSizing::longValue(m_code, QStringLiteral("邀请码：整行输入，等宽显示"));  // i18n-ignore
    joinLine->addWidget(m_code, 1);
    m_join = button(joinBox, "multiplayerJoin", tr("加入房间"), ButtonKind::Primary);
    joinLine->addWidget(m_join);
    joinLayout->addLayout(joinLine);
    m_joinProblem = label(joinBox, QString(), 13);
    m_joinProblem->setObjectName(QStringLiteral("multiplayerJoinProblem"));
    m_joinProblem->setWordWrap(true);
    tint(m_joinProblem, [] { return toneInk(BadgeTone::Danger); });
    m_joinProblem->hide();
    joinLayout->addWidget(m_joinProblem);
    addWide(join, joinBox);

    m_offerBox = new QWidget(join->rowsHost());
    m_offerBox->setObjectName(QStringLiteral("multiplayerClipboardOffer"));
    m_offerBox->setProperty(SettingsGroup::nestedRowsProperty(), true);
    auto *offerLayout = new QVBoxLayout(m_offerBox);
    offerLayout->setContentsMargins(0, 0, 0, 0);
    auto *offer = new QWidget(m_offerBox);
    auto *offerLine = line(offer, 8);
    m_offerText = elided(offer, 13);
    offerLine->addWidget(m_offerText, 1);
    auto *accept = button(offer, "multiplayerClipboardFill", tr("填入"), ButtonKind::Ghost);
    offerLine->addWidget(accept);
    auto *dismiss = iconButton(offer, QStringLiteral("multiplayerClipboardDismiss"), QStringLiteral("close"),
                               tr("忽略"), 28, 14);
    offerLine->addWidget(dismiss);
    offerLayout->addWidget(new SettingsRow(RowSpec{{}, {}, {}, Placement::Wide, {}}, offer, m_offerBox));
    join->rowsHost()->layout()->addWidget(m_offerBox);
    m_offerBox->hide();
    m_offerFold = new FoldMotion(m_offerBox);

    // ---------- 网络状态 ----------
    auto *probe = new QWidget(form);
    auto *probeLine = line(probe, 8);
    m_probeDot = new StatusDot(probe);
    probeLine->addWidget(m_probeDot);
    m_probeText = caption(probe);
    m_probeText->setObjectName(QStringLiteral("multiplayerProbeText"));
    probeLine->addWidget(m_probeText);
    probeLine->addStretch(1);
    m_probe = button(probe, "multiplayerProbe", tr("重新检测"), ButtonKind::Ghost);
    probeLine->addWidget(m_probe);
    v->addWidget(probe);
    v->addStretch(1);
    setProbe(Probe::Checking);

    for (QPushButton *b : std::as_const(m_sources)) connect(b, &QPushButton::clicked, this, &MultiplayerPage::syncIdle);
    for (QPushButton *b : std::as_const(m_access)) connect(b, &QPushButton::clicked, this, &MultiplayerPage::syncIdle);
    connect(m_instanceCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index >= 0) emit instanceChosen(m_instanceCombo->itemData(index).toString());
    });
    connect(m_serverCombo, &QComboBox::currentIndexChanged, this, &MultiplayerPage::syncIdle);
    connect(m_port, &QSpinBox::valueChanged, this, &MultiplayerPage::syncIdle);
    connect(m_maxPlayers, &QSpinBox::valueChanged, this, &MultiplayerPage::syncIdle);
    connect(m_roomName, &QLineEdit::textChanged, this, &MultiplayerPage::syncIdle);
    connect(m_options, &QPushButton::clicked, this, [this] {
        const bool open = !m_optionsFold->open();
        m_options->setText(open ? tr("收起") : tr("展开"));
        m_optionsFold->setOpen(open);
    });
    connect(manage, &QPushButton::clicked, this, &MultiplayerPage::manageServersRequested);
    connect(m_create, &QPushButton::clicked, this, [this] { emit createRequested(hostChoice()); });
    connect(m_code, &QLineEdit::textChanged, this, [this](const QString &text) {
        setJoinProblem(QString());
        syncIdle();
        emit inviteEdited(text);
    });
    connect(m_code, &QLineEdit::returnPressed, this, [this] {
        if (m_join->isEnabled()) emit joinRequested(inviteInput());
    });
    connect(m_join, &QPushButton::clicked, this, [this] { emit joinRequested(inviteInput()); });
    connect(accept, &QPushButton::clicked, this, [this] {
        const QString code = m_offer;
        setClipboardOffer(QString());
        m_code->setText(code);
        m_code->setFocus(Qt::OtherFocusReason);
        emit clipboardAccepted(code);
    });
    connect(dismiss, &QPushButton::clicked, this, [this] {
        const QString code = m_offer;
        setClipboardOffer(QString());
        emit clipboardDismissed(code);
    });
    connect(m_probe, &QPushButton::clicked, this, &MultiplayerPage::probeRequested);
}

void MultiplayerPage::buildRoom() {
    QVBoxLayout *v = addPane();
    v->setSpacing(16);
    QWidget *form = v->parentWidget();

    // ---------- 提示：重连、服务端停止、版本不一致、入房申请 ----------
    auto *reconnect = button(form, "multiplayerReconnect", tr("立即重试"), ButtonKind::Ghost);
    m_reconnectBox = notice(form, QStringLiteral("warn"), BadgeTone::Warn, &m_reconnectText, nullptr, reconnect);
    v->addWidget(m_reconnectBox);

    auto *startServer = button(form, "multiplayerStartServer", tr("启动服务端"), ButtonKind::Ghost);
    QLabel *serverTitle = nullptr;
    QLabel *serverText = nullptr;
    m_serverNoticeBox =
        notice(form, QStringLiteral("warn"), BadgeTone::Warn, &serverTitle, &serverText, startServer);
    m_serverNoticeBox->setObjectName(QStringLiteral("multiplayerServerNotice"));
    serverTitle->setText(tr("本地服务端未在运行"));
    serverText->setText(tr("房间仍保留，服务端启动后恢复访问。"));
    m_serverNoticeBox->hide();
    v->addWidget(m_serverNoticeBox);

    auto *switchInstance = button(form, "multiplayerSwitchInstance", tr("切换实例"), ButtonKind::Ghost);
    QLabel *versionTitle = nullptr;
    m_versionBox = notice(form, QStringLiteral("info"), BadgeTone::Warn, &versionTitle, &m_versionText, switchInstance);
    m_versionBox->setObjectName(QStringLiteral("multiplayerVersionNotice"));
    versionTitle->setText(tr("当前实例与房主不一致"));
    m_versionBox->hide();
    v->addWidget(m_versionBox);

    auto *requests = new SettingsGroup(QString(), form, false);
    m_requestBox = requests;
    m_requestRows = qobject_cast<QVBoxLayout *>(requests->rowsHost()->layout());
    requests->hide();
    v->addWidget(requests);

    // ---------- 房主：等待世界 ----------
    auto *wait = new SettingsGroup(QString(), form, false);
    m_waitBox = wait;
    auto *steps = new QWidget(wait);
    auto *stepLine = line(steps, 8);
    for (const QString &text : {tr("准备网络"), tr("等待世界"), tr("房间就绪")}) {
        if (!m_hostMarks.isEmpty()) {
            auto *hair = new AgentPageParts::HairLine(steps);
            hair->setMaximumWidth(QWIDGETSIZE_MAX);
            stepLine->addWidget(hair, 1);
        }
        m_hostMarks.append(new StepMark(steps));
        m_hostSteps.append(label(steps, text, 13));
        stepLine->addWidget(m_hostMarks.last());
        stepLine->addWidget(m_hostSteps.last());
    }
    addWide(wait, steps);
    m_listen = new QWidget(wait);
    m_listen->setFixedHeight(112);
    m_listenRow = addWide(wait, m_listen);
    m_worldBox = new QWidget(wait->rowsHost());
    m_worldBox->setObjectName(QStringLiteral("multiplayerWorlds"));
    m_worldBox->setProperty(SettingsGroup::nestedRowsProperty(), false);
    m_worldRows = new QVBoxLayout(m_worldBox);
    m_worldRows->setContentsMargins(0, 0, 0, 0);
    m_worldRows->setSpacing(0);
    wait->rowsHost()->layout()->addWidget(m_worldBox);
    m_waitLaunch = button(wait, "multiplayerWaitLaunch", tr("启动游戏"), ButtonKind::Primary);
    m_waitLaunch->setProperty("wtfmlPrimaryIcon", true);
    setButtonIcon(m_waitLaunch, QStringLiteral("play"));
    auto *waitSwitch = button(wait, "multiplayerWaitSwitch", tr("切换实例"), ButtonKind::Ghost);
    addWide(wait, makeInstanceLine(wait, m_waitLaunch, &m_waitIcon, &m_waitName, &m_waitMeta, waitSwitch));
    m_waitName->setObjectName(QStringLiteral("multiplayerWaitName"));
    v->addWidget(wait);

    // ---------- 房间 ----------
    auto *room = new SettingsGroup(QString(), form, false);
    m_roomGroup = room;
    auto *invite = new QWidget(room);
    auto *inviteLine = line(invite, 8);
    auto *inviteWords = new QVBoxLayout;
    inviteWords->setSpacing(4);
    auto *inviteHead = new QHBoxLayout;
    inviteHead->setSpacing(8);
    inviteHead->addWidget(caption(invite, tr("邀请码")));
    auto *approval = new ToneBadge(invite);
    approval->show(tr("需房主批准"), BadgeTone::Neutral);
    m_approvalBadge = approval;
    inviteHead->addWidget(approval);
    inviteHead->addStretch(1);
    inviteWords->addLayout(inviteHead);
    m_invite = new QLabel(invite);
    m_invite->setObjectName(QStringLiteral("multiplayerInviteCode"));
    m_invite->setFont(monoFont(22, QFont::DemiBold));
    inviteWords->addWidget(m_invite);
    inviteLine->addLayout(inviteWords, 1);
    m_reveal = iconButton(invite, QStringLiteral("multiplayerReveal"), QStringLiteral("eye"), tr("遮盖邀请码"), 28, 16);
    inviteLine->addWidget(m_reveal);
    // iconButton 换主题时会把图标刷回「睁眼」，等它刷完再按当前状态补一次。
    Theme::follow(m_reveal, [this] { QTimer::singleShot(0, this, &MultiplayerPage::syncInvite); });
    m_copyInvite = button(invite, "multiplayerCopyInvite", tr("复制邀请码"), ButtonKind::Primary);
    m_copyInvite->setProperty("wtfmlPrimaryIcon", true);
    setButtonIcon(m_copyInvite, QStringLiteral("copy"));
    inviteLine->addWidget(m_copyInvite);
    m_inviteRow = addWide(room, invite);

    auto *guest = new QWidget(room);
    auto *guestLine = line(guest);
    auto *guestWords = new QVBoxLayout;
    guestWords->setSpacing(4);
    m_guestTitle = elided(guest, 18, QFont::DemiBold);
    m_guestTitle->setObjectName(QStringLiteral("multiplayerGuestTitle"));
    m_guestMeta = elided(guest, 13, QFont::Normal, true);
    m_guestMeta->setObjectName(QStringLiteral("multiplayerGuestMeta"));
    guestWords->addWidget(m_guestTitle);
    guestWords->addWidget(m_guestMeta);
    guestLine->addLayout(guestWords, 1);
    m_guestLaunch = button(guest, "multiplayerGuestLaunch", tr("启动游戏"), ButtonKind::Primary);
    m_guestLaunch->setProperty("wtfmlPrimaryIcon", true);
    setButtonIcon(m_guestLaunch, QStringLiteral("play"));
    auto *guestSwitch = button(guest, "multiplayerGuestSwitch", tr("切换实例"), ButtonKind::Ghost);
    guestLine->addWidget(guestSwitch);
    guestLine->addWidget(m_guestLaunch);
    m_guestRow = addWide(room, guest);

    auto *address = new QWidget(room);
    auto *addressBox = new QVBoxLayout(address);
    addressBox->setContentsMargins(0, 4, 0, 4);
    addressBox->setSpacing(4);
    auto *addressLine = new QHBoxLayout;
    addressLine->setSpacing(8);
    m_addressDot = new StatusDot(address);
    addressLine->addWidget(m_addressDot);
    m_addressText = label(address, QString(), 13);
    m_addressText->setObjectName(QStringLiteral("multiplayerAddressText"));
    m_addressText->setWordWrap(true);
    addressLine->addWidget(m_addressText, 1);
    m_address = new QLabel(address);
    m_address->setObjectName(QStringLiteral("multiplayerAddress"));
    m_address->setFont(monoFont(13, QFont::DemiBold));
    addressLine->addWidget(m_address);
    m_copyAddress = button(address, "multiplayerCopyAddress", tr("复制地址"), ButtonKind::Ghost);
    addressLine->addWidget(m_copyAddress);
    addressBox->addLayout(addressLine);
    m_addressHint = caption(address, tr("在游戏的「直接连接」中填这个地址，房主的虚拟 IP 连不上。"));
    m_addressHint->setObjectName(QStringLiteral("multiplayerAddressHint"));
    m_addressHint->setWordWrap(true);
    addressBox->addWidget(m_addressHint);
    m_addressRow = addWide(room, address);

    auto *facts = new QWidget(room);
    auto *factLine = line(facts);
    const auto fact = [&](QLabel **head, auto **main, ElidedLabel **note, auto *made) {
        auto *column = new QVBoxLayout;
        column->setSpacing(3);
        *head = caption(facts);
        *main = made;
        *note = elided(facts, 13, QFont::Normal, true);
        column->addWidget(*head);
        column->addWidget(*main);
        column->addWidget(*note);
        column->addStretch(1);
        factLine->addLayout(column, 1);
    };
    fact(&m_factCaption, &m_factValue, &m_factNote, elided(facts, 14, QFont::DemiBold));
    m_factValue->setObjectName(QStringLiteral("multiplayerFact"));
    QLabel *onlineCaption = nullptr;
    fact(&onlineCaption, &m_onlineValue, &m_onlineNote, label(facts, QString(), 14, QFont::DemiBold));
    m_onlineValue->setObjectName(QStringLiteral("multiplayerOnline"));
    onlineCaption->setText(tr("在线人数"));
    auto *detail = button(facts, "multiplayerNetworkDetail", tr("网络详情"), ButtonKind::Ghost);
    factLine->addWidget(detail, 0, Qt::AlignVCenter);
    m_factsRow = addWide(room, facts);
    v->addWidget(room);

    // ---------- 换来源的两个入口 ----------
    m_waitActions = new QWidget(form);
    auto *waitLine = new QHBoxLayout(m_waitActions);
    waitLine->setContentsMargins(0, 0, 0, 0);
    waitLine->setSpacing(8);
    auto *manual = button(m_waitActions, "multiplayerManualPort", tr("指定端口…"), ButtonKind::Ghost);
    auto *pickServer = button(m_waitActions, "multiplayerPickServer", tr("使用本地服务端…"), ButtonKind::Ghost);
    waitLine->addWidget(manual);
    waitLine->addWidget(pickServer);
    waitLine->addStretch(1);
    v->addWidget(m_waitActions);

    auto *players = new SettingsGroup(tr("在线玩家"), form);
    m_playerBox = players;
    m_playerNames = label(players, QString(), 14, QFont::Normal);
    m_playerNames->setObjectName(QStringLiteral("multiplayerServerPlayers"));
    m_playerNames->setTextFormat(Qt::PlainText);
    m_playerNames->setWordWrap(true);
    m_playerNames->setTextInteractionFlags(Qt::TextSelectableByMouse);
    addWide(players, m_playerNames);
    v->addWidget(players);

    // ---------- 成员 ----------
    auto *memberGroup = new SettingsGroup(tr("房间成员"), form);
    m_memberBox = memberGroup;
    m_memberCount = caption(m_memberBox);
    m_memberCount->setObjectName(QStringLiteral("multiplayerMemberCount"));
    memberGroup->setHeaderNote(m_memberCount);
    m_memberRows = qobject_cast<QVBoxLayout *>(memberGroup->rowsHost()->layout());
    v->addWidget(m_memberBox);
    v->addStretch(1);

    connect(reconnect, &QPushButton::clicked, this, &MultiplayerPage::reconnectRequested);
    connect(startServer, &QPushButton::clicked, this, &MultiplayerPage::startServerRequested);
    connect(switchInstance, &QPushButton::clicked, this, &MultiplayerPage::switchInstanceRequested);
    connect(waitSwitch, &QPushButton::clicked, this, &MultiplayerPage::switchInstanceRequested);
    connect(guestSwitch, &QPushButton::clicked, this, &MultiplayerPage::switchInstanceRequested);
    connect(m_waitLaunch, &QPushButton::clicked, this, &MultiplayerPage::launchRequested);
    connect(m_guestLaunch, &QPushButton::clicked, this, &MultiplayerPage::launchRequested);
    connect(m_reveal, &QPushButton::clicked, this, [this] {
        m_codeHidden = !m_codeHidden;
        syncInvite();
    });
    connect(m_copyInvite, &QPushButton::clicked, this, [this] {
        emit copyInviteRequested();
        copied(m_copyInvite);
    });
    connect(m_copyAddress, &QPushButton::clicked, this, [this] {
        emit copyAddressRequested();
        copied(m_copyAddress);
    });
    connect(detail, &QPushButton::clicked, this, &MultiplayerPage::networkDetailRequested);
    connect(manual, &QPushButton::clicked, this, &MultiplayerPage::manualPortRequested);
    connect(pickServer, &QPushButton::clicked, this, &MultiplayerPage::pickServerRequested);
}

void MultiplayerPage::buildConnecting() {
    QVBoxLayout *v = addPane();
    auto *group = new SettingsGroup(tr("加入房间"), v->parentWidget());
    for (const QString &text : {tr("验证邀请码"), tr("准备联机环境"), tr("连接房主"), tr("获取世界信息")}) {
        auto *box = new QWidget(group);
        auto *h = line(box);
        m_guestMarks.append(new StepMark(box));
        h->addWidget(m_guestMarks.last());
        h->addWidget(label(box, text, 14, QFont::Medium), 1);
        m_guestStates.append(caption(box));
        m_guestStates.last()->setObjectName(QStringLiteral("multiplayerGuestStep%1").arg(m_guestStates.size()));
        h->addWidget(m_guestStates.last());
        addWide(group, box);
    }
    v->addWidget(group);
    v->addStretch(1);
}

void MultiplayerPage::buildError() {
    QVBoxLayout *pane = addPane();
    QVBoxLayout *v = centered(pane, QStringLiteral("warn"), BadgeTone::Danger, &m_errorTitle, &m_errorText);
    QWidget *box = m_errorTitle->parentWidget();
    m_errorTitle->setObjectName(QStringLiteral("multiplayerErrorTitle"));
    m_errorText->setObjectName(QStringLiteral("multiplayerErrorText"));
    m_errorText->setTextFormat(Qt::PlainText);
    m_retry = button(box, "multiplayerRetry", tr("重新连接"), ButtonKind::Primary);
    auto *exportLogs = button(box, "multiplayerErrorExport", tr("导出日志…"), ButtonKind::Ghost);
    auto *back = button(box, "multiplayerErrorBack", tr("返回"), ButtonKind::Ghost);
    buttonLine(v, {m_retry, exportLogs, back});
    m_errorDetail = new ExpandSection(tr("技术详情"), pane->parentWidget());
    m_errorDetail->setObjectName(QStringLiteral("multiplayerErrorDetail"));
    auto *group = new SettingsGroup(QString(), m_errorDetail, false);
    m_errorRaw = new QLabel(group);
    m_errorRaw->setObjectName(QStringLiteral("multiplayerErrorRaw"));
    m_errorRaw->setTextFormat(Qt::PlainText);
    m_errorRaw->setFont(monoFont(12));
    m_errorRaw->setWordWrap(true);
    m_errorRaw->setTextInteractionFlags(Qt::TextSelectableByMouse);
    addWide(group, m_errorRaw);
    m_errorDetail->bodyLayout()->addWidget(group);
    pane->insertWidget(pane->count() - 1, m_errorDetail);
    connect(m_retry, &QPushButton::clicked, this, [this] {
        if (m_errorNeedsInstall) emit installRequested();
        else emit retryRequested();
    });
    connect(exportLogs, &QPushButton::clicked, this, &MultiplayerPage::exportLogsRequested);
    connect(back, &QPushButton::clicked, this, &MultiplayerPage::backRequested);
}

void MultiplayerPage::buildEnded() {
    QVBoxLayout *v = centered(addPane(), QStringLiteral("info"), BadgeTone::Accent, &m_endedTitle, &m_endedText);
    QWidget *box = m_endedTitle->parentWidget();
    m_endedTitle->setObjectName(QStringLiteral("multiplayerEndedTitle"));
    m_endedText->setObjectName(QStringLiteral("multiplayerEndedText"));
    auto *back = button(box, "multiplayerEndedBack", tr("返回"), ButtonKind::Primary);
    auto *exportLogs = button(box, "multiplayerEndedExport", tr("导出日志…"), ButtonKind::Ghost);
    buttonLine(v, {back, exportLogs});
    connect(back, &QPushButton::clicked, this, &MultiplayerPage::backRequested);
    connect(exportLogs, &QPushButton::clicked, this, &MultiplayerPage::exportLogsRequested);
}

void MultiplayerPage::showMore() {
    auto *menu = new PopMenu(this, QStringLiteral("multiplayerMenu"), 212);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    const auto add = [&](const char *name, const char *icon, const QString &text, void (MultiplayerPage::*signal)()) {
        QPushButton *row = menu->addRow(QString::fromLatin1(name), QString::fromLatin1(icon), text);
        menu->setFixedWidth(qMax(menu->width(), row->sizeHint().width() + 12));  // 英文项比中文长，装不下时放宽
        connect(row, &QPushButton::clicked, this, [this, menu, signal] {
            menu->close();
            emit (this->*signal)();
        });
    };
    if (isHost() && (m_state == SessionState::HostActive || m_state == SessionState::HostScanning)) {
        add("multiplayerMenuReset", "refresh", tr("重置邀请码…"), &MultiplayerPage::resetInviteRequested);
        add("multiplayerMenuSource", "swap", tr("更换共享来源…"), &MultiplayerPage::changeSourceRequested);
        menu->addDivider();
    }
    add("multiplayerMenuDetail", "info", tr("网络详情"), &MultiplayerPage::networkDetailRequested);
    add("multiplayerMenuExport", "export", tr("导出日志…"), &MultiplayerPage::exportLogsRequested);
    markOpen(m_more, true);
    connect(menu, &QObject::destroyed, m_more, [this] { markOpen(m_more, false); });
    menu->popBelow(m_more);
}

void MultiplayerPage::copied(QPushButton *b) {
    if (b->property("multiplayerCopied").toBool()) return;
    b->setProperty("multiplayerCopied", true);
    const QString text = b->text();
    const QString icon = b->property("multiplayerIcon").toString();
    b->setMinimumWidth(b->width());  // 换字不挪旁边的东西
    b->setText(tr("已复制"));
    if (!icon.isEmpty()) setButtonIcon(b, QStringLiteral("check"));
    QTimer::singleShot(kCopiedMs, b, [b, text, icon] {
        b->setText(text);
        if (!icon.isEmpty()) setButtonIcon(b, icon);
        b->setMinimumWidth(0);
        b->setProperty("multiplayerCopied", false);
    });
}

// ---------------------------------------------------------------------------
// 会话数据
// ---------------------------------------------------------------------------

void MultiplayerPage::setState(SessionState state) {
    m_state = state;
    Pane pane = IdlePane;
    switch (state) {
    case SessionState::CoreMissing:
    case SessionState::CoreInstalling: pane = SetupPane; break;
    case SessionState::Idle: break;
    case SessionState::HostPreparing:
    case SessionState::HostScanning:
    case SessionState::HostActive:
    case SessionState::GuestActive:
    case SessionState::Reconnecting: pane = RoomPane; break;
    case SessionState::GuestConnecting: pane = ConnectingPane; break;
    case SessionState::Error: pane = ErrorPane; break;
    case SessionState::Ended: pane = EndedPane; break;
    }
    if (state == SessionState::HostPreparing || state == SessionState::GuestConnecting) m_codeHidden = false;
    if (state == SessionState::CoreInstalling) {
        m_installFailed = false;
        setInstallProgress({});
    } else if (state == SessionState::CoreMissing) {
        m_setupTitle->setText(tr("需要下载联机组件"));
        m_setupText->setText(tr("约 31 MB，仅首次使用时下载。"));
        m_setupText->show();
    }
    const bool installing = state == SessionState::CoreInstalling;
    m_setupBar->setVisible(installing);
    m_install->setVisible(!installing);
    m_import->setVisible(!installing);
    if (!installing) m_cancelInstall->hide();
    m_setupProblem->setVisible(!installing && !m_setupProblem->text().isEmpty());
    if (state == SessionState::Idle) {
        m_sharedServer.clear();
        syncIdle();
    }
    syncHeader();
    syncSteps();
    syncRoom();
    m_stack->setCurrentIndex(pane);
}

void MultiplayerPage::setStep(ConnectStep step) {
    m_step = step;
    syncSteps();
}

void MultiplayerPage::setRoom(const Network::RoomInfo &room) {
    m_room = room;
    syncHeader();
    syncSteps();
    syncRoom();
}

void MultiplayerPage::setSharedServer(const QString &name) {
    m_sharedServer = name;
    syncFacts();
}

void MultiplayerPage::setServerStopped(bool stopped) { m_serverNoticeBox->setVisible(stopped); }

void MultiplayerPage::setVersionNotice(const QString &text) {
    m_versionText->setText(text);
    m_versionBox->setVisible(!text.isEmpty());
}

void MultiplayerPage::setReconnect(int attempt, int maxAttempts, int nextRetryMs) {
    m_reconnectAttempt = attempt;
    m_reconnectMax = maxAttempts;
    m_reconnectAt = nextRetryMs > 0 ? QDateTime::currentDateTimeUtc().addMSecs(nextRetryMs) : QDateTime();
    syncReconnect();
}

void MultiplayerPage::syncReconnect() {
    const qint64 left = m_reconnectAt.isValid() ? QDateTime::currentDateTimeUtc().msecsTo(m_reconnectAt) : 0;
    m_reconnectText->setText(
        left > 0 ? tr("连接已中断，%1 秒后重连（第 %2 / %3 次）").arg((left + 999) / 1000).arg(m_reconnectAttempt).arg(m_reconnectMax)
                 : tr("连接已中断，正在重连（第 %1 / %2 次）").arg(m_reconnectAttempt).arg(m_reconnectMax));
}

void MultiplayerPage::setMembers(const QList<Network::MemberInfo> &members) {
    m_members = members;
    QHash<QString, MemberRow *> gone = m_memberById;
    const bool manage = isHost() && (m_state == SessionState::HostActive || m_state == SessionState::HostScanning);
    const bool server = m_room.source == Network::HostSource::Server;
    int count = 0;
    for (const Network::MemberInfo &m : members) {
        // 本地服的名单只来自状态协议。另保留房主能管理的房客连接，不能按游戏名猜测踢谁。
        if (server && (!isHost() || m.isHost || m.isSelf)) continue;
        MemberRow *row = m_memberById.value(m.id);
        gone.remove(m.id);
        if (row == nullptr) {
            row = new MemberRow(m_memberBox);
            m_memberById.insert(m.id, row);
            connect(row->menu, &QPushButton::clicked, row, [this, row, id = m.id] {
                auto *menu = new PopMenu(this, QStringLiteral("multiplayerMemberPopup"), 160);
                menu->setAttribute(Qt::WA_DeleteOnClose);
                auto *kick = menu->addRow(QStringLiteral("multiplayerKick"), QStringLiteral("close"), tr("踢出"));
                auto *ban = menu->addRow(QStringLiteral("multiplayerBan"), QStringLiteral("warn"), tr("拉黑…"), false, true);
                connect(kick, &QPushButton::clicked, this, [this, menu, id] { menu->close(); emit kickRequested(id); });
                connect(ban, &QPushButton::clicked, this, [this, menu, id] { menu->close(); emit banRequested(id); });
                row->setMenuOpen(true);
                connect(menu, &QObject::destroyed, row, [row] { row->setMenuOpen(false); });
                menu->popBelow(row->menu);
            });
        }
        if (m_memberRows->indexOf(row) != count) m_memberRows->insertWidget(count, row);
        ++count;
        row->setMember(m, manage, isHost() || m.isSelf || m.isHost);
        row->show();
    }
    for (auto it = gone.cbegin(); it != gone.cend(); ++it) {
        m_memberById.remove(it.key());
        m_memberRows->removeWidget(it.value());
        it.value()->hide();
        it.value()->deleteLater();
    }
    m_memberCount->setText(server ? tr("已连接的房客 %1").arg(count) : QString::number(count));
    m_memberBox->setVisible(m_state != SessionState::HostPreparing &&
        !(m_state == SessionState::HostScanning && count < 2) && (!server || count > 0));
    syncBadge();
    syncFacts();
}

void MultiplayerPage::setWorlds(const QList<World> &worlds) {
    if (worlds == m_worlds) return;
    m_worlds = worlds;
    while (QLayoutItem *item = m_worldRows->takeAt(0)) {
        item->widget()->hide();
        item->widget()->deleteLater();
        delete item;
    }
    for (const World &world : worlds) {
        auto *pick = button(m_worldBox, "multiplayerPickWorld", tr("共享"), ButtonKind::Neutral);
        connect(pick, &QPushButton::clicked, this, [this, port = world.port] { emit worldChosen(port); });
        const QString name = world.name.isEmpty() ? tr("未命名世界") : world.name;
        pick->setAccessibleName(tr("共享「%1」").arg(name));
        m_worldRows->addWidget(new SettingsRow(
            RowSpec{name, tr("端口 %1").arg(world.port), {}, Placement::Natural, {}}, pick, m_worldBox));
    }
    syncRoom();
}

void MultiplayerPage::addJoinRequest(const Network::JoinRequest &request) {
    if (m_requests.contains(request.id)) return;
    auto *box = new QWidget(m_requestBox);
    auto *h = line(box);
    auto *mark = new QLabel(box);
    mark->setFixedSize(20, 20);
    const auto paint = [mark] {
        mark->setPixmap(VersionIcons::line(QStringLiteral("user"), 20, Theme::tokens().secondary));
    };
    paint();
    Theme::follow(mark, paint);
    h->addWidget(mark);
    auto *text = elided(box, 14, QFont::Medium);
    text->setText(tr("%1 请求加入房间").arg(memberName(request.name)));
    h->addWidget(text, 1);
    auto *reject = button(box, "multiplayerReject", tr("拒绝"), ButtonKind::Ghost);
    auto *approve = button(box, "multiplayerApprove", tr("允许"), ButtonKind::Neutral);
    h->addWidget(reject);
    h->addWidget(approve);
    auto *row = new SettingsRow(RowSpec{{}, {}, {}, Placement::Wide, {}}, box, m_requestBox);
    m_requestRows->addWidget(row);
    m_requests.insert(request.id, row);
    const QString id = request.id;
    const auto answer = [this, id](bool ok) {
        removeJoinRequest(id);
        emit joinRequestAnswered(id, ok);
    };
    connect(reject, &QPushButton::clicked, this, [answer] { answer(false); });
    connect(approve, &QPushButton::clicked, this, [answer] { answer(true); });
    m_requestBox->show();
}

void MultiplayerPage::removeJoinRequest(const QString &id) {
    QWidget *row = m_requests.take(id);
    if (row == nullptr) return;
    m_requestRows->removeWidget(row);
    row->hide();
    row->deleteLater();
    m_requestBox->setVisible(!m_requests.isEmpty());
}

void MultiplayerPage::clearJoinRequests() {
    for (const QString &id : m_requests.keys()) removeJoinRequest(id);
}

QPair<QString, QString> MultiplayerPage::errorText(const Network::SessionError &error) {
    using Code = Network::MultiplayerErrorCode;
    switch (error.code) {
    case Code::CoreNotFound: return {tr("联机组件未安装"), tr("组件文件缺失，重新安装后重试。")};
    case Code::CoreChecksumMismatch: return {tr("联机组件校验失败"), tr("组件文件不完整或版本不符，重新安装后重试。")};
    case Code::CoreStartFailed:
        return {tr("联机组件启动失败"), tr("请重试，或导出日志排查。")};
    case Code::RoomFull: return {tr("房间人数已满"), tr("有成员离开后重试。")};
    case Code::JoinRejected: return {tr("加入申请被拒绝"), tr("房主拒绝了本次申请，与房主确认后重试。")};
    case Code::JoinBanned: return {tr("已被房主拉黑"), tr("本次房间关闭前无法再次加入。")};
    case Code::HostNotFound: return {tr("未找到房主"), tr("房主可能已离线，确认房间仍在运行后重试。")};
    case Code::DirectConnectFailed:
        return {tr("无法与房主建立连接"), tr("双方网络无法直连。更换网络，或由其他玩家创建房间。")};
    case Code::HandshakeTimeout: return {tr("连接超时"), tr("房主未及时响应，确认双方网络正常后重试。")};
    case Code::RelayUnreachable:
        return {tr("无法接入联机网络"), tr("发现节点没有响应。检查网络连接，或在联机设置中更换发现节点。")};
    case Code::PortInUse:
        return {tr("本机端口被占用"), tr("关闭占用端口的程序，或在联机设置中更换本地端口范围。")};
    case Code::None:
    case Code::Unknown: break;
    }
    return {tr("联机已中断"), tr("发生未知错误。重试，或导出日志排查。")};
}

void MultiplayerPage::setError(const Network::SessionError &error) {
    using Code = Network::MultiplayerErrorCode;
    const auto [title, text] = errorText(error);
    m_errorTitle->setText(title);
    // 组件启动失败时把进程返回的原因作为纯文本展示，其他分类保留各自的操作说明。
    const QString reason = error.code == Code::CoreStartFailed ? error.message.trimmed() : QString();
    m_errorText->setText(reason.isEmpty() ? text : reason + QLatin1Char('\n') + text);
    m_errorNeedsInstall = error.code == Code::CoreNotFound || error.code == Code::CoreChecksumMismatch;
    m_retry->setText(m_errorNeedsInstall ? tr("重新安装") : isHost() ? tr("重新创建") : tr("重新连接"));
    QStringList raw{tr("错误码：%1").arg(Network::SessionStateMachine::errorKey(error.code))};
    if (!error.stage.isEmpty()) raw << tr("阶段：%1").arg(error.stage);
    if (!error.selfNat.isEmpty()) raw << tr("本机 NAT：%1").arg(error.selfNat);
    if (!error.hostNat.isEmpty()) raw << tr("房主 NAT：%1").arg(error.hostNat);
    if (!error.message.isEmpty()) raw << tr("原因：%1").arg(error.message);
    if (!error.rawDetail.isEmpty()) raw << error.rawDetail;
    m_retry->setVisible(error.code != Code::JoinBanned);  // 房间关闭前重试没有用
    m_errorRaw->setText(raw.join(QLatin1Char('\n')));
    m_errorDetail->setExpanded(false, false);
}

void MultiplayerPage::setEnded(Network::EndReason reason, bool serverStopped, int durationSec, int peakMembers) {
    QString title;
    switch (reason) {
    case Network::EndReason::HostClosedBySelf: title = serverStopped ? tr("本地服务端已停止") : tr("房间已关闭"); break;
    case Network::EndReason::LeftBySelf: title = tr("已离开房间"); break;
    case Network::EndReason::HostClosed: title = tr("房主已关闭房间"); break;
    case Network::EndReason::InviteReset: title = tr("邀请码已重置"); break;
    case Network::EndReason::Kicked: title = tr("已被房主踢出"); break;
    case Network::EndReason::Banned: title = tr("已被房主拉黑"); break;
    case Network::EndReason::GameExited: title = tr("局域网世界已关闭"); break;
    }
    m_endedTitle->setText(title);
    QStringList facts;
    if (reason == Network::EndReason::InviteReset) facts << tr("需凭新邀请码加入");
    if (serverStopped || reason == Network::EndReason::GameExited) facts << tr("房间已自动关闭");
    if (durationSec > 0) facts << tr("联机时长 %1").arg(durationText(durationSec));
    if (peakMembers > 1) facts << tr("最多 %1 人同时在线").arg(peakMembers);
    m_endedText->setText(facts.join(QStringLiteral(" · ")));
    m_endedText->setVisible(!facts.isEmpty());
}

// ---------------------------------------------------------------------------
// 组件、网络、建房与加入
// ---------------------------------------------------------------------------

void MultiplayerPage::setInstallProgress(const Network::CoreInstallProgress &progress) {
    using Phase = Network::CoreInstallPhase;
    const bool downloading = progress.phase == Phase::Downloading;
    m_setupTitle->setText(downloading                          ? tr("正在下载联机组件")
                          : progress.phase == Phase::Verifying ? tr("正在校验联机组件")
                                                               : tr("正在安装联机组件"));
    const bool known = downloading && progress.totalBytes > 0;
    m_setupBar->setRange(0, known ? 1000 : 0);
    if (known) Anim::smoothProgress(m_setupBar, int(progress.receivedBytes * 1000 / progress.totalBytes));
    const QLocale locale;
    QString text;
    if (known) {
        text = QStringLiteral("%1 / %2").arg(locale.formattedDataSize(progress.receivedBytes, 1, QLocale::DataSizeTraditionalFormat),
                                             locale.formattedDataSize(progress.totalBytes, 1, QLocale::DataSizeTraditionalFormat));
        if (progress.bytesPerSecond >= 0)
            text += QStringLiteral(" · %1/s").arg(locale.formattedDataSize(progress.bytesPerSecond, 1, QLocale::DataSizeTraditionalFormat));
    }
    m_setupText->setText(text);
    m_setupText->setVisible(!text.isEmpty());
    m_cancelInstall->setVisible(progress.phase != Phase::Extracting);  // 解压并替换时不能取消
}

void MultiplayerPage::setInstallProblem(const QString &text) {
    m_installFailed = !text.isEmpty();
    m_setupProblem->setText(text);
    m_setupProblem->setVisible(!text.isEmpty() && m_state != SessionState::CoreInstalling);
    m_install->setText(m_installFailed ? tr("重试") : tr("下载组件"));
}

void MultiplayerPage::setProbe(Probe probe) {
    static_cast<StatusDot *>(m_probeDot)
        ->setTone(probe == Probe::Ok ? BadgeTone::Ok : probe == Probe::Failed ? BadgeTone::Danger : BadgeTone::Neutral);
    m_probeText->setText(probe == Probe::Ok       ? tr("网络正常")
                         : probe == Probe::Failed ? tr("网络异常，暂时无法联机")
                                                  : tr("正在检测网络"));
    m_probe->setEnabled(probe != Probe::Checking);
}

void MultiplayerPage::setDefaults(const QString &accessMode, int maxPlayers) {
    m_access.at(accessMode == QLatin1String("approval") ? 1 : 0)->setChecked(true);
    m_maxPlayers->setValue(maxPlayers);
    syncIdle();
}

void MultiplayerPage::setServers(const QList<Server> &servers) {
    const QString current = m_serverCombo->currentData().toString();
    m_servers = servers;
    const QSignalBlocker block(m_serverCombo);
    m_serverCombo->clear();
    int selected = servers.isEmpty() ? -1 : 0;
    for (int i = 0; i < servers.size(); ++i) {
        m_serverCombo->addItem(servers.at(i).name, servers.at(i).id);
        // 没选过时先选正在运行的那台。
        if (servers.at(i).id == current || (current.isEmpty() && servers.at(i).running && !servers.at(selected).running))
            selected = i;
    }
    m_serverCombo->setCurrentIndex(selected);
    m_serverCombo->setEnabled(!servers.isEmpty());
    syncIdle();
}

void MultiplayerPage::setInstances(const QList<Instance> &instances, const QString &currentId) {
    const QSignalBlocker block(m_instanceCombo);
    m_instanceCombo->clear();
    int selected = -1;
    for (int i = 0; i < instances.size(); ++i) {
        const Instance &item = instances.at(i);
        m_instanceCombo->addItem(QIcon(item.icon),
                                 item.meta.isEmpty() ? item.name : QStringLiteral("%1 · %2").arg(item.name, item.meta),
                                 item.id);
        if (item.id == currentId) selected = i;
    }
    m_instanceCombo->setCurrentIndex(selected);
    m_instanceCombo->setEnabled(!instances.isEmpty());
    applyInstance(selected < 0 ? Instance{} : instances.at(selected));
}

void MultiplayerPage::applyInstance(const Instance &instance) {
    m_instance = instance;
    m_waitName->setText(instance.id.isEmpty() ? tr("未选择实例") : instance.name);
    m_waitMeta->setText(instance.meta);
    m_waitMeta->setVisible(!instance.meta.isEmpty());
    m_waitIcon->setPixmap(instance.icon);
    m_waitIcon->setVisible(!instance.icon.isNull());
    setLaunching(m_launching);
    syncIdle();
    syncFacts();
}

void MultiplayerPage::setLaunching(bool launching) {
    m_launching = launching;
    for (QPushButton *b : {m_waitLaunch, m_guestLaunch}) {
        b->setEnabled(!launching && !m_instance.id.isEmpty());
        b->setText(launching ? tr("正在启动") : tr("启动游戏"));
    }
}

void MultiplayerPage::setOfflineAccount(bool offline) {
    if (m_offlineAccount == offline) return;
    m_offlineAccount = offline;
    syncRoom();
}

void MultiplayerPage::setClipboardOffer(const QString &code) {
    m_offer = code;
    if (!code.isEmpty()) m_offerText->setText(tr("检测到剪贴板中的邀请码：%1").arg(code));
    m_offerFold->setOpen(!code.isEmpty());
}

void MultiplayerPage::setJoinProblem(const QString &text) {
    m_joinProblem->setText(text);
    m_joinProblem->setVisible(!text.isEmpty());
}

QString MultiplayerPage::inviteInput() const { return m_code->text().trimmed(); }

MultiplayerPage::HostChoice MultiplayerPage::hostChoice() const {
    HostChoice choice;
    choice.source = Source(checkedIndex(m_sources));
    if (choice.source == Source::Server) {
        const int i = m_serverCombo->currentIndex();
        if (i >= 0 && i < m_servers.size()) {
            choice.serverId = m_servers.at(i).id;
            choice.port = m_servers.at(i).port;
        }
    } else if (choice.source == Source::Port) {
        choice.port = quint16(m_port->value());
    }
    choice.roomName = m_roomName->text().trimmed();
    choice.accessMode = checkedIndex(m_access) == 1 ? QStringLiteral("approval") : QStringLiteral("code");
    choice.maxPlayers = m_maxPlayers->value();
    return choice;
}

int MultiplayerPage::currentPane() const { return m_stack->currentIndex(); }
QString MultiplayerPage::badgeText() const { return m_badge->isHidden() ? QString() : m_badge->text(); }

QString MultiplayerPage::durationText(int seconds) {
    return QStringLiteral("%1:%2:%3")
        .arg(seconds / 3600, 2, 10, QLatin1Char('0'))
        .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

// ---------------------------------------------------------------------------
// 显示
// ---------------------------------------------------------------------------

void MultiplayerPage::showEvent(QShowEvent *event) {
    ThemeBackground::showEvent(event);
    syncBadge();
    syncReconnect();
    m_clock->start();
}

void MultiplayerPage::hideEvent(QHideEvent *event) {
    ThemeBackground::hideEvent(event);
    m_clock->stop();
}

void MultiplayerPage::syncHeader() {
    QString leave;
    bool danger = true;
    switch (m_state) {
    case SessionState::HostPreparing:
    case SessionState::HostScanning:
        // 换来源后会回到等待世界，那时房间已经开过了。
        danger = m_room.startedAt.isValid();
        leave = danger ? tr("关闭房间") : tr("取消创建");
        break;
    case SessionState::GuestConnecting:
        leave = tr("取消连接");
        danger = false;
        break;
    case SessionState::HostActive: leave = tr("关闭房间"); break;
    case SessionState::GuestActive: leave = tr("离开房间"); break;
    case SessionState::Reconnecting: leave = isHost() ? tr("关闭房间") : tr("离开房间"); break;
    default: break;
    }
    m_leave->setVisible(!leave.isEmpty());
    if (!leave.isEmpty() && leave != m_leave->text()) {
        m_leave->setText(leave);
        Theme::markButton(m_leave, danger ? ButtonKind::Danger : ButtonKind::Ghost);
    }
    syncBadge();
}

void MultiplayerPage::syncBadge() {
    const auto elapsed = [this] {
        return m_room.startedAt.isValid()
                   ? durationText(int(qMax<qint64>(0, m_room.startedAt.secsTo(QDateTime::currentDateTimeUtc()))))
                   : QString();
    };
    switch (m_state) {
    case SessionState::HostPreparing: m_badge->show(tr("准备中"), BadgeTone::Accent); return;
    case SessionState::HostScanning: m_badge->show(tr("等待世界"), BadgeTone::Accent); return;
    case SessionState::HostActive: {
        const QString time = elapsed();
        m_badge->show(time.isEmpty() ? tr("房间运行中") : tr("房间运行中 · %1").arg(time), BadgeTone::Ok);
        return;
    }
    case SessionState::GuestConnecting:
        m_badge->show(m_room.awaitingApproval ? tr("等待批准") : tr("正在连接"), BadgeTone::Accent);
        return;
    case SessionState::GuestActive: {
        const QString time = elapsed();
        m_badge->show(time.isEmpty() ? tr("已加入") : tr("已加入 · %1").arg(time), BadgeTone::Ok);
        return;
    }
    case SessionState::Reconnecting: m_badge->show(tr("正在重连"), BadgeTone::Warn); return;
    default: m_badge->show(QString(), BadgeTone::Neutral); return;
    }
}

void MultiplayerPage::syncIdle() {
    const HostChoice choice = hostChoice();
    m_serverRow->setVisible(choice.source == Source::Server);
    const int server = m_serverCombo->currentIndex();
    m_onlineModeNote->setVisible(choice.source == Source::Server && server >= 0 && server < m_servers.size() &&
                                 m_servers.at(server).onlineMode);
    m_portRow->setVisible(choice.source == Source::Port);
    m_optionsSummary->setText(QStringList{choice.roomName.isEmpty() ? tr("未命名") : choice.roomName,
                                          m_access.at(checkedIndex(m_access))->text(),
                                          tr("上限 %1 人").arg(choice.maxPlayers)}
                                  .join(QStringLiteral(" · ")));
    QString name = m_instance.id.isEmpty() ? tr("未选择实例") : m_instance.name;
    QString meta = m_instance.meta;
    bool ready = true;
    if (choice.source == Source::Server) {
        const int i = m_serverCombo->currentIndex();
        ready = i >= 0 && i < m_servers.size() && choice.port != 0;
        name = i >= 0 && i < m_servers.size() ? m_servers.at(i).name : tr("暂无本地服务端");
        QStringList parts;
        if (i >= 0 && i < m_servers.size()) {
            const Server &server = m_servers.at(i);
            if (!server.meta.isEmpty()) parts << server.meta;
            parts << (server.port == 0 ? tr("无法读取端口") : tr("端口 %1").arg(server.port))
                  << (server.running ? tr("运行中") : tr("未运行"));
        }
        meta = parts.join(QStringLiteral(" · "));
    }
    m_createName->setText(name);
    m_createMeta->setText(meta);
    m_createMeta->setVisible(!meta.isEmpty());
    const bool icon = choice.source != Source::Server && !m_instance.icon.isNull();
    m_createIcon->setVisible(icon);
    if (icon) m_createIcon->setPixmap(m_instance.icon);
    m_create->setEnabled(ready);
    m_join->setEnabled(!inviteInput().isEmpty());
}

void MultiplayerPage::syncSteps() {
    using Mark = StepMark::Mark;
    // 房主：来源是端口时没有「等待世界」这一步。
    m_hostSteps.at(1)->setText(m_room.source == Network::HostSource::LanWorld ? tr("等待世界") : tr("共享端口"));
    const int host = m_step == ConnectStep::HostWaitWorld ? 1 : m_step == ConnectStep::HostReady ? 3 : 0;
    for (int i = 0; i < m_hostMarks.size(); ++i)
        m_hostMarks.at(i)->setMark(i < host ? Mark::Done : i == host ? Mark::Active : Mark::Pending);

    const int guest = m_state == SessionState::GuestActive ? 4 : int(m_step) - int(ConnectStep::GuestVerifyCode);
    for (int i = 0; i < m_guestMarks.size(); ++i) {
        m_guestMarks.at(i)->setMark(i < guest ? Mark::Done : i == guest ? Mark::Active : Mark::Pending);
        QString text = i < guest ? tr("已完成") : i > guest ? tr("等待中") : tr("进行中");
        if (i == guest && i == 2 && m_room.awaitingApproval) text = tr("正在等待房主批准");
        if (i == guest && i == 3) text = tr("正在等待房主打开世界");
        m_guestStates.at(i)->setText(text);
    }
}

void MultiplayerPage::syncInvite() {
    QString code = m_room.inviteCode;
    if (m_codeHidden) {
        for (qsizetype i = code.indexOf(QLatin1Char('/')) + 1; i < code.size(); ++i)
            if (code.at(i) != QLatin1Char('-')) code[i] = QChar(0x2022);
    }
    m_invite->setText(code);
    const QString tip = m_codeHidden ? tr("显示邀请码") : tr("遮盖邀请码");
    if (m_reveal->toolTip() != tip) {
        m_reveal->setToolTip(tip);
        m_reveal->setAccessibleName(tip);
    }
    m_reveal->setIcon(VersionIcons::line(m_codeHidden ? QStringLiteral("eyeoff") : QStringLiteral("eye"), 16,
                                         Theme::tokens().secondary));
}

void MultiplayerPage::syncRoom() {
    const bool preparing = m_state == SessionState::HostPreparing;
    const bool scanning = m_state == SessionState::HostScanning;
    const bool host = isHost();
    const bool guest = m_room.role == SessionRole::Guest;
    m_reconnectBox->setVisible(m_state == SessionState::Reconnecting);
    m_waitBox->setVisible(preparing || scanning);
    m_waitActions->setVisible(preparing || scanning);

    // 只有一个世界时后端约 2 秒后自己绑定；有多个才列出来选。
    const bool choose = scanning && m_worlds.size() > 1;
    m_worldBox->setVisible(choose);
    m_listenRow->setVisible(!choose);
    if (preparing || scanning) {
        const QString text = preparing          ? tr("正在准备联机网络")
                             : m_worlds.isEmpty() ? tr("正在等待游戏打开局域网世界")
                                                  : tr("已检测到「%1」").arg(m_worlds.first().name);
        if (m_listen->property("multiplayerText").toString() != text) {
            m_listen->setProperty("multiplayerText", text);
            LoadingState::begin(m_listen, text);
        }
    } else if (!m_listen->property("multiplayerText").toString().isEmpty()) {
        m_listen->setProperty("multiplayerText", QString());
        LoadingState::finish(m_listen);
    }

    // 准备网络期间邀请码还不能用，等到能用了再露出来。
    m_inviteRow->setVisible(host && !preparing && !m_room.inviteCode.isEmpty());
    m_approvalBadge->setVisible(m_room.accessMode == QLatin1String("approval"));
    // 等待世界时主动作是启动游戏，复制邀请码退一档；全页只留一颗实心主按钮。
    const bool primary = !scanning;
    if (m_copyInvite->property("wtfmlPrimaryIcon").toBool() != primary) {
        m_copyInvite->setProperty("wtfmlPrimaryIcon", primary);
        Theme::markButton(m_copyInvite, primary ? ButtonKind::Primary : ButtonKind::Neutral);
        setButtonIcon(m_copyInvite, m_copyInvite->property("multiplayerIcon").toString());
    }
    syncInvite();

    m_guestRow->setVisible(guest);
    m_guestTitle->setText(!m_room.roomName.isEmpty()   ? m_room.roomName
                          : !m_room.hostName.isEmpty() ? tr("%1 的房间").arg(m_room.hostName)
                                                       : tr("已加入房间"));
    QStringList meta;
    if (!m_room.worldName.isEmpty()) meta << m_room.worldName;
    if (!m_room.game.mcVersion.isEmpty()) meta << QStringLiteral("Minecraft %1").arg(m_room.game.mcVersion);
    if (!m_room.game.loader.isEmpty())
        meta << QStringList{m_room.game.loader, m_room.game.loaderVersion}.join(QLatin1Char(' ')).trimmed();
    m_guestMeta->setText(meta.join(QStringLiteral(" · ")));
    m_guestMeta->setVisible(!meta.isEmpty());

    m_addressRow->setVisible(guest && !m_room.localAddress.isEmpty());
    const auto addressState = [this](BadgeTone tone, const QString &text) {
        static_cast<StatusDot *>(m_addressDot)->setTone(tone);
        m_addressText->setText(text);
    };
    if (m_state == SessionState::Reconnecting) addressState(BadgeTone::Neutral, tr("连接恢复后可继续使用"));
    else if (!m_room.hostReady) addressState(BadgeTone::Warn, tr("房主的世界未在运行，恢复后可继续进入"));
    else if (m_room.lanAnnounced)
        addressState(BadgeTone::Ok, m_offlineAccount ? tr("在游戏「多人游戏」的局域网列表中进入")
                                                     : tr("已出现在游戏「多人游戏」的局域网列表中"));
    else addressState(BadgeTone::Neutral, tr("未能加入局域网列表，可在游戏中直接连接右侧地址"));
    m_address->setText(m_room.localAddress);
    const bool lanOnly = m_offlineAccount && m_room.lanAnnounced;
    m_address->setVisible(!lanOnly);
    m_addressHint->setVisible(!lanOnly);
    m_copyAddress->setVisible(!lanOnly);

    m_factsRow->setVisible(!preparing && !scanning);
    m_roomGroup->setVisible(guest || (host && !preparing));
    if (!host) clearJoinRequests();
    setMembers(m_members);
}

void MultiplayerPage::syncFacts() {
    QString value;
    QString note;
    if (isHost()) {
        if (m_room.source == Network::HostSource::LanWorld) {
            m_factCaption->setText(tr("共享世界"));
            value = m_room.worldName;
        } else {
            m_factCaption->setText(m_sharedServer.isEmpty() ? tr("共享端口") : tr("共享服务端"));
            value = m_sharedServer;
        }
        QStringList notes;
        if (!m_room.game.instanceName.isEmpty() && m_sharedServer.isEmpty()) notes << m_room.game.instanceName;
        if (m_room.gamePort != 0) {
            const QString port = tr("端口 %1").arg(m_room.gamePort);
            if (value.isEmpty()) value = port;
            else notes << port;
            // 本地服务端停了另有一行提示。
            if (m_room.source == Network::HostSource::Port && !m_room.hostReady && m_sharedServer.isEmpty())
                notes << tr("暂无响应");
        }
        note = notes.join(QStringLiteral(" · "));
    } else {
        m_factCaption->setText(tr("与房主的连接"));
        for (const Network::MemberInfo &m : std::as_const(m_members)) {
            if (!m.isHost) continue;
            value = linkText(m.link);
            if (m.link != LinkMode::Disconnected && m.latencyMs >= 0) value += QStringLiteral(" · ") + latencyText(m.latencyMs);
        }
        if (value.isEmpty()) value = m_state == SessionState::Reconnecting ? tr("已断开") : tr("已连接");
    }
    m_factValue->setText(value);
    m_factNote->setText(note);
    m_factNote->setVisible(!note.isEmpty());

    const bool server = m_room.source == Network::HostSource::Server;
    const bool stale = !m_room.hostReady || (!isHost() && m_state == SessionState::Reconnecting);
    const auto &players = m_room.players;
    const int count = server ? (stale ? -1 : players.online) : int(m_members.size());
    const int limit = server ? players.maximum : m_room.maxPlayers;
    m_onlineValue->setText(count < 0 ? QStringLiteral("—") : limit > 0
        ? QStringLiteral("%1 / %2").arg(count).arg(limit) : QString::number(count));
    m_playerBox->setVisible(server && m_state != SessionState::HostPreparing);
    if (server) {
        QString text;
        if (count < 0) text = tr("暂时无法获取在线玩家。");
        else if (count == 0) text = tr("暂无玩家在线。");
        else if (players.names.isEmpty()) text = tr("服务端未公开玩家名单。");
        else {
            text = players.names.join(QStringLiteral(" · "));
            if (players.names.size() < count) text += tr("（仅显示部分玩家）");
        }
        if (m_playerNames->text() != text) m_playerNames->setText(text);
    } else {
        m_playerNames->clear();
    }
    QString online;
    if (isHost() && !server) {
        int direct = 0;
        for (const Network::MemberInfo &m : std::as_const(m_members)) direct += m.link == LinkMode::Direct ? 1 : 0;
        if (direct > 0) online = tr("%1 人直连").arg(direct);
    } else if (!isHost() && !m_room.hostName.isEmpty()) {
        online = tr("房主：%1").arg(m_room.hostName);
    }
    m_onlineNote->setText(online);
    m_onlineNote->setVisible(!online.isEmpty());
}
