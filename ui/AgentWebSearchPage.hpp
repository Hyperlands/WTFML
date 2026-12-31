/**
 * @file AgentWebSearchPage.hpp
 * @brief 「搜索服务」页：启用哪几家、先后顺序、各家的密钥与 SearXNG 地址。
 *
 * 嵌在 `AgentSettingsPage` 里当第二层（从「联网」组点进来），版式照设置页的 `SettingsParts`。
 * 没有「保存」：开关与顺序当场发出去，密钥和地址在回车或焦点离开时发出去。
 * 只认值、信号和槽；读写设置与密钥归控制器。
 */

#pragma once

#include "AgentViewTypes.hpp"
#include "SettingsPageParts.hpp"

#include <QHash>
#include <QList>
#include <QStringList>
#include <QWidget>

class AgentSecretEdit;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QVariantAnimation;
class ToggleSwitch;

/// 整行可点的设置行。行里的开关和按钮照常自己接点击；键盘停在它们上面按回车等于按下它们。
class ClickableSettingsRow : public SettingsParts::SettingsRow {
    Q_OBJECT
public:
    /// @p focusable：Tab 能停在行上，空格 / 回车等于点它。行里已有同样作用的按钮时给 false。
    ClickableSettingsRow(const SettingsParts::RowSpec &spec, QWidget *control, QWidget *parent, bool focusable);

signals:
    void clicked();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
};

class AgentWebSearchPage : public QWidget {
    Q_OBJECT
public:
    explicit AgentWebSearchPage(QWidget *parent = nullptr);

    /// @p services 按目录顺序，@p enabled 按使用顺序。首次调用建行，之后就地更新。
    void setServices(const QList<AgentView::WebSearchService> &services, const QStringList &enabled);
    /// 这一家的密钥或地址没存成：原因写在它的行里。在 `keySubmitted` / `endpointSubmitted` 的槽里调。
    void setProblem(const QString &serviceId, const QString &text);
    /// 重新进页：收起展开的那家，丢掉没存成的内容，回到顶上。
    void reset();
    QStringList enabledServices() const { return m_enabled; }

signals:
    void enabledServicesChanged(const QStringList &serviceIds);
    /// 空密钥 = 清除已存的那份。
    void keySubmitted(const QString &serviceId, const QString &key);
    void endpointSubmitted(const QString &endpoint);

protected:
    void hideEvent(QHideEvent *event) override;

private:
    struct Row {
        AgentView::WebSearchService service;
        ClickableSettingsRow *head = nullptr;
        QLabel *status = nullptr;
        QPushButton *up = nullptr;
        QPushButton *down = nullptr;
        ToggleSwitch *toggle = nullptr;
        QWidget *body = nullptr;
        SettingsParts::FoldMotion *fold = nullptr;
        AgentSecretEdit *secret = nullptr;  ///< SearXNG 没有，下面的 link、clear 同
        QLineEdit *address = nullptr;       ///< 只有 SearXNG 有
        QLabel *problem = nullptr;
        QLabel *link = nullptr;
        QPushButton *clear = nullptr;
    };

    Row makeRow(const AgentView::WebSearchService &service);
    void updateRow(Row &row);
    void onToggled(const QString &id, bool on);
    void move(const QString &id, int step);
    void clearKey(const QString &id);
    /// 展开这一家（空 = 全部收起），原来展开的先收起。
    void open(const QString &id);
    /// 把展开那一家填着的密钥或地址存下；没填、没改就什么都不做。
    void commitDraft();
    void enable(const QString &id);
    void applyOrder(const QStringList &order, const QString &moved);
    /// 按 `m_enabled` 把各行摆进两组；@p moved 是主动换位置的那一家，滑动时压在别的行上面。
    void arrange(bool animate, const QString &moved = QString());
    void saved();

    QScrollArea *m_scroll = nullptr;
    QWidget *m_content = nullptr;
    SettingsParts::SettingsGroup *m_on = nullptr;
    SettingsParts::SettingsGroup *m_off = nullptr;
    QWidget *m_empty = nullptr;
    SettingsParts::SavedToast *m_toast = nullptr;
    QVariantAnimation *m_slide = nullptr;
    QHash<QString, Row> m_rows;
    QStringList m_catalog;
    QStringList m_enabled;
    QString m_open;
    /// 点了开关但还缺密钥或地址的那家：存好就启用。
    QString m_enableWhenReady;
};
