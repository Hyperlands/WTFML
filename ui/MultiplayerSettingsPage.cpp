/**
 * @file MultiplayerSettingsPage.cpp
 * @brief 「联机设置」子页（见 .hpp）。
 */
#include "MultiplayerSettingsPage.hpp"

#include "InputSizing.hpp"
#include "MultiplayerParts.hpp"
#include "SettingsPageParts.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"

#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

using namespace MultiplayerParts;
using SettingsParts::ExpandSection;
using SettingsParts::Placement;
using SettingsParts::RowSpec;
using SettingsParts::SettingsGroup;

namespace {

/// 输入框 + 下面一行出错原因（没有时不占位）。
QWidget *withProblem(QWidget *parent, QLineEdit *edit, QLabel **problem) {
    auto *box = new QWidget(parent);
    auto *v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(6);
    edit->setParent(box);
    v->addWidget(edit);
    *problem = label(box, QString(), Theme::textSize(Theme::TextRole::Caption));
    (*problem)->setWordWrap(true);
    tint(*problem, [] { return toneInk(Theme::BadgeTone::Danger); });
    (*problem)->hide();
    v->addWidget(*problem);
    return box;
}

}  // namespace

MultiplayerSettingsPage::MultiplayerSettingsPage(QWidget *parent) : QDialog(parent) {
    setProperty("wtfmlSelfScrollingPage", true);
    setObjectName(QStringLiteral("multiplayerSettingsPage"));
    setWindowTitle(tr("联机设置"));
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    auto *scroll = new Theme::GutterScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *holder = new QWidget(scroll);
    auto *outer = new QHBoxLayout(holder);
    outer->setContentsMargins(0, 4, 20, 24);
    auto *content = new QWidget(holder);
    content->setMaximumWidth(SettingsParts::kFormMaxWidth);
    content->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    outer->addStretch(1);
    outer->addWidget(content, 1000);
    outer->addStretch(1);
    auto *form = new QVBoxLayout(content);
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(22);
    scroll->setWidget(holder);
    root->addWidget(scroll, 1);

    // ---------- 房间 ----------
    auto *room = new SettingsGroup(tr("房间"), content);
    form->addWidget(room);
    auto *access = new QWidget(room);
    auto *accessLine = new QHBoxLayout(access);
    accessLine->setContentsMargins(3, 3, 3, 3);
    accessLine->setSpacing(2);
    for (const QString &text : {tr("凭邀请码"), tr("需房主批准")}) {
        auto *b = new QPushButton(text, access);
        b->setAutoDefault(false);
        accessLine->addWidget(b);
        m_access.append(b);
    }
    Theme::markSegmented(access, m_access);
    m_access.first()->setChecked(true);
    room->addRow({tr("默认访问方式"), {}, {}, Placement::Natural, {}}, access);
    m_maxPlayers = new QSpinBox(room);
    m_maxPlayers->setObjectName(QStringLiteral("multiplayerDefaultMaxPlayers"));
    m_maxPlayers->setRange(2, 32);
    InputSizing::shortValue(m_maxPlayers, 0);
    room->addRow({tr("默认人数上限"), {}, {}, Placement::Natural, {}}, Theme::makeNumberStepper(room, m_maxPlayers, 56));
    m_broadcastWorldName = new ToggleSwitch(room);
    m_broadcastWorldName->setObjectName(QStringLiteral("multiplayerBroadcastWorldName"));
    m_broadcastWorldName->setAccessibleName(tr("广播真实世界名"));
    room->addRow({tr("广播真实世界名"), tr("作为房客时，同一局域网内的其他设备也能看到房主的世界名。"),
                  {}, Placement::Natural, {}}, m_broadcastWorldName);
    m_autoClose = new ToggleSwitch(room);
    m_autoClose->setObjectName(QStringLiteral("multiplayerAutoClose"));
    m_autoClose->setAccessibleName(tr("游戏退出后关闭房间"));
    room->addRow({tr("游戏退出后关闭房间"), tr("共享的世界或本地服务端停止时，自动关闭房间。"), {}, Placement::Natural, {}},
                 m_autoClose);

    // ---------- 高级选项 ----------
    m_advanced = new ExpandSection(tr("高级选项"), content);
    m_advanced->setObjectName(QStringLiteral("multiplayerAdvanced"));
    form->addWidget(m_advanced);
    auto *group = new SettingsGroup(tr("高级选项"), m_advanced, false);
    m_advanced->bodyLayout()->addWidget(group);
    m_node = new QLineEdit(group);
    m_node->setObjectName(QStringLiteral("multiplayerDiscoveryNode"));
    m_node->setPlaceholderText(tr("自动选择内置节点"));
    InputSizing::longValue(m_node, QStringLiteral("网址：长度不定"));  // i18n-ignore
    group->addRow({tr("发现节点"), {}, tr("双方节点须一致。留空使用内置公共节点，与陶瓦联机互通。"),
                   Placement::Wide, {}},
                  withProblem(group, m_node, &m_nodeProblem));
    m_ports = new QLineEdit(group);
    m_ports->setObjectName(QStringLiteral("multiplayerPortRange"));
    m_ports->setPlaceholderText(QStringLiteral("25565-25665"));
    InputSizing::shortValue(m_ports, 11);
    group->addRow({tr("本地端口范围"), {}, tr("加入房间后，本机地址的端口从该范围内选取。"), Placement::Column, {}},
                  withProblem(group, m_ports, &m_portsProblem));
    m_ports->parentWidget()->layout()->setAlignment(m_ports, Qt::AlignRight);
    m_portsProblem->setAlignment(Qt::AlignRight);
    auto *core = new QWidget(group);
    auto *coreLine = new QHBoxLayout(core);
    coreLine->setContentsMargins(0, 0, 0, 0);
    coreLine->setSpacing(8);
    m_core = caption(core);
    m_core->setObjectName(QStringLiteral("multiplayerCoreStatus"));
    Theme::tabularDigits(m_core);
    coreLine->addWidget(m_core);
    m_reinstall = new QPushButton(tr("重新安装"), core);
    m_reinstall->setObjectName(QStringLiteral("multiplayerReinstall"));
    m_import = new QPushButton(tr("从本地导入…"), core);
    m_import->setObjectName(QStringLiteral("multiplayerSettingsImport"));
    for (QPushButton *b : {m_reinstall, m_import}) {
        b->setAutoDefault(false);
        Theme::markButton(b, Theme::ButtonKind::Ghost);
        coreLine->addWidget(b);
    }
    group->addRow({tr("联机组件"), {}, {}, Placement::Natural, {}}, core);
    form->addStretch(1);

    for (QPushButton *b : std::as_const(m_access)) connect(b, &QPushButton::clicked, this, &MultiplayerSettingsPage::commit);
    connect(m_maxPlayers, &QSpinBox::valueChanged, this, &MultiplayerSettingsPage::commit);
    connect(m_broadcastWorldName, &QAbstractButton::toggled, this, &MultiplayerSettingsPage::commit);
    connect(m_autoClose, &QAbstractButton::toggled, this, &MultiplayerSettingsPage::commit);
    connect(m_node, &QLineEdit::editingFinished, this, &MultiplayerSettingsPage::commit);
    connect(m_ports, &QLineEdit::editingFinished, this, &MultiplayerSettingsPage::commit);
    connect(m_reinstall, &QPushButton::clicked, this, &MultiplayerSettingsPage::reinstallRequested);
    connect(m_import, &QPushButton::clicked, this, &MultiplayerSettingsPage::importRequested);
}

void MultiplayerSettingsPage::expandAdvanced() { m_advanced->setExpanded(true, false); }

Network::MultiplayerConfig MultiplayerSettingsPage::config() const {
    Network::MultiplayerConfig config;
    config.defaultAccessMode = m_access.last()->isChecked() ? QStringLiteral("approval") : QStringLiteral("code");
    config.defaultMaxPlayers = m_maxPlayers->value();
    config.broadcastWorldName = m_broadcastWorldName->isChecked();
    config.autoCloseOnGameExit = m_autoClose->isChecked();
    const QString node = m_node->text().trimmed();
    config.discoveryNode = node.isEmpty() ? QStringLiteral("auto") : node;
    const QString ports = m_ports->text().simplified().remove(QLatin1Char(' '));
    if (!ports.isEmpty()) config.localMapPortRange = ports;
    return config;
}

void MultiplayerSettingsPage::commit() {
    m_committing = true;
    emit configEdited(config());
    m_committing = false;
}

void MultiplayerSettingsPage::showText(QLineEdit *edit, QLabel *problem, const QString &effective,
                                       const QString &message) {
    const QString typed = edit->text().simplified().remove(QLatin1Char(' '));
    const bool rejected = m_committing && !typed.isEmpty() && typed != effective;
    problem->setText(rejected ? message : QString());
    problem->setVisible(rejected);
    if (!rejected && edit->text() != effective) edit->setText(effective);
}

void MultiplayerSettingsPage::setConfig(const Network::MultiplayerConfig &config) {
    const QSignalBlocker blockMax(m_maxPlayers);
    const QSignalBlocker blockBroadcast(m_broadcastWorldName);
    const QSignalBlocker blockClose(m_autoClose);
    m_access.at(config.defaultAccessMode == QLatin1String("approval") ? 1 : 0)->setChecked(true);
    m_maxPlayers->setValue(config.defaultMaxPlayers);
    m_broadcastWorldName->setChecked(config.broadcastWorldName);
    m_autoClose->setChecked(config.autoCloseOnGameExit);
    showText(m_node, m_nodeProblem, config.discoveryNode == QLatin1String("auto") ? QString() : config.discoveryNode,
             tr("地址应以 http:// 或 https:// 开头，当前使用内置节点。"));
    showText(m_ports, m_portsProblem, config.localMapPortRange,
             tr("格式应为 25565-25665，当前使用 %1。").arg(config.localMapPortRange));
}

void MultiplayerSettingsPage::setCore(const QString &status, bool installed, bool busy) {
    m_core->setText(status);
    m_reinstall->setText(installed ? tr("重新安装") : tr("安装"));
    m_reinstall->setEnabled(!busy);
    m_import->setEnabled(!busy);
}
