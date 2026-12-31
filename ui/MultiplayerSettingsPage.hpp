/**
 * @file MultiplayerSettingsPage.hpp
 * @brief 「联机设置」子页：建房默认值、自动关房，以及发现节点、端口范围和联机组件。
 *
 * 纯视图：改一项就发 `configEdited`，由控制器存盘后把实际生效的值推回来。
 */
#pragma once

#include "network/MultiplayerConfig.hpp"

#include <QDialog>
#include <QList>

class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class ToggleSwitch;

namespace SettingsParts {
class ExpandSection;
}

class MultiplayerSettingsPage final : public QDialog {
    Q_OBJECT

public:
    explicit MultiplayerSettingsPage(QWidget *parent = nullptr);

    void setConfig(const Network::MultiplayerConfig &config);
    Network::MultiplayerConfig config() const;
    /// 组件那一行：@p status 是版本或安装进度；@p busy 时两颗按钮置灰。
    void setCore(const QString &status, bool installed, bool busy);

    /// 展开「高级选项」（截图和测试用）。
    void expandAdvanced();

signals:
    void configEdited(const Network::MultiplayerConfig &config);
    void reinstallRequested();
    void importRequested();

private:
    void commit();
    /// 把实际生效的值写回输入框；用户刚输入的值没被采用时保留原文并说明原因。
    void showText(QLineEdit *edit, QLabel *problem, const QString &effective, const QString &message);

    QList<QPushButton *> m_access;
    QSpinBox *m_maxPlayers = nullptr;
    ToggleSwitch *m_autoClose = nullptr;
    ToggleSwitch *m_broadcastWorldName = nullptr;
    SettingsParts::ExpandSection *m_advanced = nullptr;
    QLineEdit *m_node = nullptr;
    QLabel *m_nodeProblem = nullptr;
    QLineEdit *m_ports = nullptr;
    QLabel *m_portsProblem = nullptr;
    QLabel *m_core = nullptr;
    QPushButton *m_reinstall = nullptr;
    QPushButton *m_import = nullptr;
    bool m_committing = false;
};
