/**
 * @file AgentPageParts.hpp
 * @brief 智能体页内部用的那一批小部件与画法：会话列表行、输入岛、提示条、就地改名框、细线、
 *        浮层菜单、会话抽屉，以及它们共用的常量和取色 / 字号函数。
 *
 * 这些原先是 `AgentPage.cpp` 匿名命名空间里的东西，拆文件后由 `AgentPage*.cpp` 共用。
 * 不是对外接口：只有智能体页自己那几个 cpp 该 include 它。
 */

#pragma once

#include "Theme.hpp"

#include <QColor>
#include <QFont>
#include <QFrame>
#include <QGraphicsDropShadowEffect>
#include <QLineEdit>
#include <QList>
#include <QPointer>
#include <QSize>
#include <QStyledItemDelegate>

#include <functional>

class QPainter;
class QPushButton;
class QKeyEvent;
class QFocusEvent;
class QPaintEvent;

class QScrollArea;
class QVBoxLayout;

namespace AgentPageParts {

constexpr int kInstanceChipValueMax = 200;     // 页头实例胶囊里实例名最宽，超出省略号
constexpr int kColumnMax = 760;              // 对话流与输入岛最宽（样张 .col / .composer）
constexpr int kGroupHeaderRole = Qt::UserRole + 2;  // 「固定 / 今天 / 更早」小标题行
constexpr int kTimeRole = Qt::UserRole + 3;         // 会话行右侧的相对时间
constexpr int kEditingRole = Qt::UserRole + 4;      // 这一行正在就地改名：字不画，让给输入框
constexpr int kUnfinishedRole = Qt::UserRole + 5;   // 还有没提交也没回滚的事务：标题前画一颗警示点
// 长会话窗口：一次只画最后 200 条，更早的点「显示更早的消息」再补一页。
// 2000 条一次全摆的实测约 3.8 s（perf-notes AGENT_STAGE4），窗口化后是它的一页。
constexpr int kMessageWindow = 200;

QFont pxFont(const QFont &base, qreal px, int weight = QFont::Normal);

void setInk(QWidget *w, const QColor &ink);

/// 会话列表的行：小标题 12px/600 淡字；会话 40 高，标题省略 + 右侧时间；选中 = 强调淡底圆角 10，不画条。
class SessionDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const override;
    void paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

/// 输入岛：磨砂圆角 20（样张 .composer.glass），和浮层同一种玻璃色。
/// 只铺面、不走 GlassPopover::paintSurface：那条顶边 glassEdge 高光两头各收进一个圆角（20px），
/// 落在岛上沿，看着像对话区底下多了一条细线（体验反馈 3-2；原则 36 去线改底色差）。
class ComposerBox final : public QWidget {
public:
    using QWidget::QWidget;
protected:
    void paintEvent(QPaintEvent *) override;
};

/// 输入框上方的提示条：和输入岛同一种玻璃底，圆角小一号。
class HintBox final : public QWidget {
public:
    using QWidget::QWidget;
protected:
    void paintEvent(QPaintEvent *) override;
};

/// 就地改名的输入框（顶行标题、会话列表共用）：回车或失焦确认，Esc 取消；空串、没改动都算取消。
/// 收尾时先回调 @p finished（把原来的字摆回去），真改了名才回调 @p commit，然后自删。
class InlineRenameEdit final : public QLineEdit {
public:
    InlineRenameEdit(QWidget *parent, const QString &text, std::function<void(const QString &)> commit,
                     std::function<void()> finished);
protected:
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
private:
    void finish(bool accept);
    QString m_original;
    std::function<void(const QString &)> m_commit;
    std::function<void()> m_finished;
    bool m_done = false;
};

/// 系统提示两侧那道细线（最长 120）。
class HairLine final : public QWidget {
public:
    explicit HairLine(QWidget *parent);
protected:
    void paintEvent(QPaintEvent *) override;
};

/// 右上角 ⋯ 菜单、实例下拉与权限档下拉共用的小浮层：`Qt::Popup` 顶层窗，底是 Popups 那块磨砂面，
/// 支持单行按钮（34 高）与双行说明选项（标题 + 折行说明 + 选中勾选），并支持方向键/回车/Esc 键盘操作。
class PopMenu final : public QFrame {
public:
    explicit PopMenu(QWidget *owner, const QString &name, int width);
    QPushButton *addRow(const QString &name, const QString &icon, const QString &text, bool on = false,
                        bool danger = false);
    QPushButton *addOptionRow(const QString &name, const QString &title, const QString &description,
                              bool on = false);
    void addHead(const QString &text);
    void addDivider();
    QScrollArea *addScrollableRows(int maxHeight);
    /// 贴在锚点下方 6px、右缘对齐锚点，出不了窗口。
    void popBelow(QWidget *anchor);
    /// 贴在锚点上方 6px、左缘对齐锚点（上方放不下时自动翻到下方）；传入 @p boundsWidget 时水平不超出该容器。
    void popAbove(QWidget *anchor, QWidget *boundsWidget = nullptr);
    /// 把键盘焦点放到指定选项行（空则选第一条可用行）。
    void focusRow(QPushButton *row = nullptr);

protected:
    void paintEvent(QPaintEvent *) override;
    void keyPressEvent(QKeyEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    bool handleKey(QKeyEvent *event);
    void moveFocus(int delta);

    QList<QPushButton *> m_rows;
    QScrollArea *m_scroll = nullptr;
    QVBoxLayout *m_scrollRows = nullptr;
    QPointer<QWidget> m_anchor;
};

/// 图标钮（新建 / ⋯ / ⚙）：Ghost、定边长、字进悬停提示。
QPushButton *iconButton(QWidget *parent, const QString &name, const QString &icon, const QString &tip, int side,
                        int glyph);

/// 圆形发送 / 停止钮（输入岛右下）。
void markRoundButton(QPushButton *button, const QString &icon, const QString &tip, Theme::ButtonKind kind);

/// 胶囊（实例下拉 / API 警示）：定高、圆角全、底色自己挂。
void styleCapsule(QPushButton *b, int height, std::function<QColor()> fill, std::function<QColor()> hover,
                  std::function<QColor()> ink);

void markOpen(QPushButton *anchor, bool open);

/// 阴影 + 整体透明度合在一个效果里（与 GlassPopover 同款参数：blur 36 / offset (0, 10) / 暗 120 浅 60）。
class DrawerShadow final : public QGraphicsDropShadowEffect {
public:
    using QGraphicsDropShadowEffect::QGraphicsDropShadowEffect;
    qreal fade() const { return m_fade; }
    void setFade(qreal fade) {
        m_fade = fade;
        update();
    }

protected:
    void draw(QPainter *painter) override;

private:
    qreal m_fade = 1.0;
};

/// 智能体页左缘玻璃会话抽屉：作为 AgentPage 子控件盖在对话区上（不入布局、不推开内容），
/// 玻璃底、圆角（14）和柔和阴影与配置编辑器「条目」浮层（GlassPopover）一致。
class SessionDrawer final : public QFrame {
public:
    explicit SessionDrawer(QWidget *parent);

    qreal fade() const { return m_shadow != nullptr ? m_shadow->fade() : 1.0; }
    void setFade(qreal fade) {
        if (m_shadow != nullptr) m_shadow->setFade(fade);
    }

protected:
    void paintEvent(QPaintEvent *) override;

private:
    DrawerShadow *m_shadow = nullptr;
};

}  // namespace AgentPageParts
