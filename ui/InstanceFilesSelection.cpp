/**
 * @file InstanceFilesSelection.cpp
 * @brief File selection state, bulk commands, and action panel layout.
 * Scan results and row construction remain in InstanceFilesPage.cpp.
 */
#include "InstanceFilesPage.hpp"
#include "InstanceFilesPageInternals.hpp"
#include "Animations.hpp"
#include "Popups.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"
#include "UpdateGlyph.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleOptionButton>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QSettings>
#include <QToolButton>
#include <QPainter>
#include <QPainterPath>
#include <QIconEngine>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace {
/// 「已选 N 项」按这个数预留宽度（批量行判定带字 / 图标时用）。
///
/// 这句话跟着选中数变长，而它就在那条宽度里 —— 按当前文字算的话，选中第 10 个时多出来
/// 的一位数字会突然把六颗按钮的文字收掉（#363）。四位是按模组目录的量级取的；真选到
/// 一万条以上时这句话自己会长，判定跟着它走。
constexpr int kSelectionCountReserve = 9999;

QIcon panelActionIcon(int action, const QColor &color) {
    if (action == 2) return UpdateGlyph::icon(color);
    QPixmap pixmap(54, 54);
    pixmap.setDevicePixelRatio(3);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(color, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    QPainterPath path;
    switch (action) {
    case 0:
        path.moveTo(3, 9); path.lineTo(7, 13); path.lineTo(15, 5);
        break;
    case 1:
        painter.drawEllipse(QRectF(2, 2, 14, 14));
        path.moveTo(4, 4); path.lineTo(14, 14);
        break;
    case 3:
        painter.drawRoundedRect(QRectF(6, 6, 10, 10), 1.5, 1.5);
        path.moveTo(3, 12); path.lineTo(2, 12); path.lineTo(2, 2); path.lineTo(12, 2); path.lineTo(12, 3);
        break;
    case 4:
        path.moveTo(9, 6); path.lineTo(9, 3); path.lineTo(2, 3);
        path.lineTo(2, 15); path.lineTo(9, 15); path.lineTo(9, 12);
        path.moveTo(6, 9); path.lineTo(16, 9);
        path.moveTo(12, 5); path.lineTo(16, 9); path.lineTo(12, 13);
        break;
    case 5:
        path.moveTo(2, 5); path.lineTo(16, 5);
        path.moveTo(6, 5); path.lineTo(6, 2); path.lineTo(12, 2); path.lineTo(12, 5);
        path.moveTo(4, 5); path.lineTo(5, 16); path.lineTo(13, 16); path.lineTo(14, 5);
        path.moveTo(7, 8); path.lineTo(7, 13); path.moveTo(11, 8); path.lineTo(11, 13);
        break;
    case 7:
        painter.drawRoundedRect(QRectF(6, 1, 6, 5), 1, 1);
        painter.drawRoundedRect(QRectF(1, 12, 6, 5), 1, 1);
        painter.drawRoundedRect(QRectF(11, 12, 6, 5), 1, 1);
        path.moveTo(9, 6); path.lineTo(9, 9);
        path.moveTo(4, 12); path.lineTo(4, 9); path.lineTo(14, 9); path.lineTo(14, 12);
        break;
    case 8:
    case 17:  // 打开项目网页
        painter.drawEllipse(QRectF(2, 2, 14, 14));
        painter.drawEllipse(QRectF(6, 2, 6, 14));
        path.moveTo(2, 9); path.lineTo(16, 9);
        break;
    case 9:
    case 18:  // 打开文件位置
        path.moveTo(2, 15); path.lineTo(2, 3); path.lineTo(7, 3);
        path.lineTo(9, 5); path.lineTo(16, 5); path.lineTo(16, 15); path.closeSubpath();
        break;
    case 16:  // 查看详情：圆圈里一个小写 i
        painter.drawEllipse(QRectF(2, 2, 14, 14));
        painter.drawEllipse(QPointF(9, 5), 0.9, 0.9);
        path.moveTo(9, 7); path.lineTo(9, 14);
        break;
    case 10:
        painter.drawRoundedRect(QRectF(3, 2, 12, 14), 1, 1);
        for (int y : {6, 9, 12}) { path.moveTo(6, y); path.lineTo(12, y); }
        break;
    case 12:  // 清除选择
        path.moveTo(4, 4); path.lineTo(14, 14);
        path.moveTo(14, 4); path.lineTo(4, 14);
        break;
    case 13:  // 加入（服务器）：播放三角
        path.moveTo(5, 3); path.lineTo(15, 9); path.lineTo(5, 15); path.closeSubpath();
        break;
    case 14:  // 编辑：斜笔
        path.moveTo(3, 15); path.lineTo(4, 11); path.lineTo(12, 3); path.lineTo(15, 6);
        path.lineTo(7, 14); path.closeSubpath();
        path.moveTo(10, 5); path.lineTo(13, 8);
        break;
    case 15:  // 收藏：五角星
        for (int i = 0; i < 10; ++i) {
            const qreal r = i % 2 == 0 ? 7.5 : 3.2;
            const qreal a = (-0.5 + i / 5.0) * 3.14159265358979;
            const QPointF at(9 + r * std::cos(a), 9.5 + r * std::sin(a));
            if (i == 0) path.moveTo(at); else path.lineTo(at);
        }
        path.closeSubpath();
        break;
    case 11:
        path.moveTo(3, 5); path.lineTo(15, 5);
        path.moveTo(12, 2); path.lineTo(15, 5); path.lineTo(12, 8);
        path.moveTo(15, 13); path.lineTo(3, 13);
        path.moveTo(6, 10); path.lineTo(3, 13); path.lineTo(6, 16);
        break;
    default:
        painter.setBrush(color);
        for (int x : {3, 9, 15}) painter.drawEllipse(QPointF(x, 9), 0.7, 0.7);
        break;
    }
    painter.drawPath(path);
    return QIcon(pixmap);
}

class PanelActionIconEngine final : public QIconEngine {
public:
    explicit PanelActionIconEngine(int action) : m_action(action) {}
    QIconEngine *clone() const override { return new PanelActionIconEngine(m_action); }
    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override {
        const auto colors = Theme::tokens();
        QColor ink = m_action == 5 ? Theme::textTone(colors.dangerInk, colors.danger)
            : m_action == 2 || m_action == 13 ? Theme::textTone(colors.accentInk, colors.primary) : colors.text;
        if (mode == QIcon::Disabled) {
            ink = colors.text;
            ink.setAlphaF(0.38);
        }
        panelActionIcon(m_action, ink).paint(painter, rect, Qt::AlignCenter, QIcon::Normal, state);
    }
    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override {
        QPixmap result(size);
        result.fill(Qt::transparent);
        QPainter painter(&result);
        paint(&painter, QRect(QPoint(), size), mode, state);
        return result;
    }
private:
    int m_action;
};

/// 按钮带上 @p text 时有多宽（照 QPushButton::sizeHint 的算法，图标另加 4 像素间隔），不动按钮本身。
int labeledButtonWidth(const QPushButton *button, const QString &text) {
    QStyleOptionButton option;
    option.initFrom(button);
    option.text = text;
    option.icon = button->icon();
    option.iconSize = button->iconSize();
    QSize content = button->fontMetrics().size(Qt::TextShowMnemonic, text);
    if (!option.icon.isNull()) content.rwidth() += option.iconSize.width() + 4;
    // 此刻收成图标的钮内边距是 6，带上字是 16（见 fitSelectionLabels）。
    if (!button->property("wtfmlRoomy").toBool() &&
        button->property("wtfmlButtonKind").toString() != QLatin1String("primary"))
        content.rwidth() += 2 * (16 - 6);
    return button->style()->sizeFromContents(QStyle::CT_PushButton, &option, content, button).width();
}

}

void InstanceFilesPage::markSelectionAction(QPushButton *button, SelectionIcon icon) {
    const int index = static_cast<int>(icon);
    button->setProperty("actionLabel", button->text());
    button->setIcon(QIcon(new PanelActionIconEngine(index)));
    button->setProperty("wtfmlModAction", true);
    Theme::markButton(button, icon == SelectionIcon::Delete ? Theme::ButtonKind::Danger
                              : icon == SelectionIcon::Update || icon == SelectionIcon::Join ? Theme::ButtonKind::Accent
                                                                                             : Theme::ButtonKind::Neutral);
    button->setAccessibleName(button->text());
    button->setIconSize(QSize(18, 18));
    button->setMinimumWidth(0);
}

void InstanceFilesPage::setSelectionActionLabel(QPushButton *button, const QString &label) {
    button->setProperty("actionLabel", label);
    button->setAccessibleName(label);
    if (!button->text().isEmpty()) button->setText(label);
}

bool InstanceFilesPage::fitSelectionLabels(QWidget *bar, int available, int reserve) {
    // 按「带字时」的宽度判，和此刻是哪一档无关：改字之后再排一轮也得出同一个结论，不会来回翻。
    const auto buttons = bar->findChildren<QPushButton *>();
    if (bar->layout() != nullptr) bar->layout()->activate();
    int labeled = bar->sizeHint().width() + reserve;
    int actions = 0;
    for (auto *button : buttons) {
        // 这一页用不上的按钮（资源包/数据包/光影包的启用禁用、模组的复制移动等）是显式藏着的；
        // 它们不占布局宽度，也不能参与「带字时排不排得下」的判定。否则当前收成图标时，它们
        // 的标签宽度会被算进去，展开阈值被抬高，而带字后又不算 —— 同一个宽度下出现来回翻的
        // 死区（用户反馈：默认宽度收着，拉宽一点才展开）。
        if (button->isHidden()) continue;
        const QVariant label = button->property("actionLabel");
        if (label.isValid()) {
            labeled += labeledButtonWidth(button, label.toString()) - button->sizeHint().width();
            ++actions;
        }
    }
    // 先缩小左右留白，再考虑收起文字。保留右侧全选和反选的独立空间。
    const bool roomy = labeled <= available;
    const bool compact = labeled - actions * 2 * (16 - 6) > available;
    for (auto *button : buttons) {
        const QVariant label = button->property("actionLabel");
        if (!label.isValid()) continue;
        const QString text = compact ? QString() : label.toString();
        if (button->text() == text && button->property("wtfmlRoomy").toBool() == roomy) continue;
        button->setText(text);
        // 只剩图标就不吃文字按钮那档左右内边距；属性变了要重挑样式规则。
        button->setProperty("wtfmlRoomy", roomy);
        button->style()->unpolish(button);
        button->style()->polish(button);
    }
    return compact;
}

void InstanceFilesPage::setActionPanelEnabled(bool enabled, const QList<QPushButton *> &leadingActions) {
    // 常用行 / 批量行在构造里就建好了（buildActionPanel）；这里只把本页专属动作插到常用行最前。
    if (!enabled || m_actionStack == nullptr) return;
    auto *idleRow = qobject_cast<QHBoxLayout *>(m_actionStack->widget(0)->layout());
    int at = 0;
    for (QPushButton *button : leadingActions) {
        if (button == nullptr) continue;
        InstanceFilesPageInternals::markPageAction(button);
        idleRow->insertWidget(at++, button);
    }
    repositionSelectionBar();
}

void InstanceFilesPage::buildActionPanel() {
    // 列表正上方那一行，没选中时是常用行、选中一项起原地换成批量行（模组页定下来的样子，
    // 所有文件列表页都用它）。右边常驻「全选 / 反选」。
    m_actionPanelEnabled = true;
    m_actionStack = new QStackedWidget(m_selectionTools);
    m_actionStack->setObjectName(QStringLiteral("modActionStack"));
    m_actionStack->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);

    auto *idle = new QWidget(m_actionStack);
    idle->setObjectName(QStringLiteral("modIdleActions"));
    auto *idleRow = new QHBoxLayout(idle);
    idleRow->setContentsMargins(0, 0, 0, 0);
    idleRow->setSpacing(8);
    for (QPushButton *button : {m_batch, m_import, m_download}) {
        const bool visible = !button->isHidden();
        idleRow->addWidget(button);
        button->setVisible(visible);
    }
    idleRow->addWidget(m_openFolder);
    auto *headerMore = new QPushButton(tr("更多"), idle);
    headerMore->setObjectName(QStringLiteral("modHeaderMore"));
    InstanceFilesPageInternals::markPageAction(headerMore);
    Theme::markButton(headerMore, Theme::ButtonKind::Neutral);
    idleRow->addWidget(headerMore);
    connect(headerMore, &QPushButton::clicked, this, [this, headerMore] {
        QMenu menu(this);
        Popups::suppressAnchorReplay(&menu, headerMore);
        menu.addAction(VersionIcons::actionIcon(VersionIcons::Action::Refresh), tr("刷新列表"), m_refresh, &QPushButton::click);
        auto *copy = menu.addAction(panelActionIcon(3, Theme::tokens().text), tr("复制文件夹路径"));
        connect(copy, &QAction::triggered, this, [this] {
            const QStringList dirs = scanDirectories();
            QApplication::clipboard()->setText(QDir::toNativeSeparators(dirs.isEmpty() ? m_directory : dirs.first()));
        });
        menu.exec(headerMore->mapToGlobal(QPoint(0, headerMore->height())));
    });
    idleRow->addStretch(1);
    m_selectionSummary = new QLabel(idle);
    m_selectionSummary->setObjectName(QStringLiteral("instanceFilesSummary"));
    idleRow->addWidget(m_selectionSummary);

    // 批量行：「已选 N 项」→ 本页能做的批量动作 →「更多」，右边「清除选择」。
    delete m_selectionBar->layout();
    auto *bar = new QHBoxLayout(m_selectionBar);
    bar->setContentsMargins(0, 0, 0, 0);
    bar->setSpacing(8);
    bar->addWidget(m_selectionCount);
    // 「已选 N 项」按最大位数预留宽度：数字变长时后面的按钮不跟着挪。
    {
        const QString text = m_selectionCount->text();
        m_selectionCount->setText(selectionCountText(kSelectionCountReserve));
        m_selectionCountWidth = m_selectionCount->sizeHint().width();
        m_selectionCount->setText(text);
        m_selectionCount->setMinimumWidth(m_selectionCountWidth);
    }
    const auto markAction = [](QPushButton *button, int icon) {
        markSelectionAction(button, static_cast<SelectionIcon>(icon));
    };
    for (const auto &[action, icon] : {std::pair{SelectionAction::Enable, 0}, std::pair{SelectionAction::Disable, 1},
                                       std::pair{SelectionAction::Update, 2}}) {
        auto *button = selectionButtonAt(static_cast<int>(action));
        markAction(button, icon);
        bar->addWidget(button);
    }
    bar->addWidget(m_join);
    for (const bool move : {false, true}) {
        auto *button = new QPushButton(move ? tr("移动到…") : tr("复制到…"), m_selectionBar);
        button->setObjectName(move ? QStringLiteral("instanceFilesMoveTo") : QStringLiteral("instanceFilesCopyTo"));
        InstanceFilesPageInternals::markPageAction(button);
        markAction(button, move ? 4 : 3);
        button->setVisible(false);
        connect(button, &QPushButton::clicked, this, [this, move] {
            const QStringList paths = selectedPathList();
            if (!paths.isEmpty()) emit transferSelectionRequested(paths, move);
        });
        bar->addWidget(button);
        (move ? m_moveTo : m_copyTo) = button;
    }
    auto *remove = selectionButtonAt(static_cast<int>(SelectionAction::Delete));
    markAction(remove, 5);
    bar->addWidget(remove);
    // 资源包 / 数据包 / 光影包没有模组那套「更多」菜单（改名、迁移、依赖检查）；
    // 它们只剩的三项直接摆在操作条上，不再多一次「更多」点击。模组页仍走原来的菜单。
    {
        const struct {
            const char *objectName;
            int icon;
        } directActions[] = {
            {"instanceFilesDetailAction", 16},
            {"instanceFilesWebsiteAction", 17},
            {"instanceFilesLocationAction", 18},
        };
        for (const auto &spec : directActions) {
            const QString label = spec.icon == 16 ? tr("查看详情")
                                  : spec.icon == 17 ? tr("打开项目网页")
                                                    : tr("打开文件位置");
            auto *button = new QPushButton(label, m_selectionBar);
            button->setObjectName(QString::fromLatin1(spec.objectName));
            InstanceFilesPageInternals::markPageAction(button);
            button->setToolTip(label);
            markAction(button, spec.icon);
            bar->addWidget(button);
            button->hide();
            if (spec.icon == 16) {
                connect(button, &QPushButton::clicked, this, [this] {
                    const QStringList paths = selectedPathList();
                    if (paths.size() == 1) emit detailRequested(paths.first());
                });
                m_detailActionButton = button;
            } else if (spec.icon == 17) {
                connect(button, &QPushButton::clicked, this, [this] {
                    const QStringList paths = selectedPathList();
                    if (paths.size() == 1) emit projectWebsiteRequested(paths.first());
                });
                m_websiteActionButton = button;
            } else {
                connect(button, &QPushButton::clicked, this, [this] {
                    const QStringList paths = selectedPathList();
                    if (!paths.isEmpty())
                        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(paths.first()).absolutePath()));
                });
                m_locationActionButton = button;
            }
        }
    }
    auto *more = new QPushButton(tr("更多"), m_selectionBar);
    more->setObjectName(QStringLiteral("modMoreActions"));
    m_moreActionsButton = more;
    InstanceFilesPageInternals::markPageAction(more);
    more->setToolTip(more->text());
    markAction(more, 6);
    bar->addWidget(more);
    connect(more, &QPushButton::clicked, this, [this, more] {
        const auto paths = selectedPathList();
        QMenu menu(this);
        Popups::suppressAnchorReplay(&menu, more);
        const auto menuIcon = [](int action) { return panelActionIcon(action, Theme::tokens().text); };
        if (m_modMenu) {
            auto *alias = menu.addAction(tr("自定义显示名…"));
            alias->setObjectName(QStringLiteral("modEditAlias"));
            alias->setEnabled(paths.size() == 1 && !m_modAliasKey.isEmpty());
            connect(alias, &QAction::triggered, this, [this, paths] { editModAlias(paths.value(0)); });
            for (bool move : {false, true}) {
                auto *transfer = menu.addAction(menuIcon(move ? 4 : 3), move ? tr("移动到其它实例") : tr("复制到其它实例"));
                transfer->setObjectName(move ? QStringLiteral("modMoveSelection") : QStringLiteral("modCopySelection"));
                connect(transfer, &QAction::triggered, this, [this, paths, move] {
                    emit transferSelectionRequested(paths, move);
                });
            }
            menu.addSeparator();
            if (paths.size() == 1 && m_updateInfo.contains(paths.first())) {
                const auto path = paths.first();
                const auto info = m_updateInfo.value(path);
                if (info.canIgnore || info.ignored) {
                    auto *ignore = menu.addAction(info.ignored ? tr("不再忽略") : tr("忽略此版本"));
                    ignore->setObjectName(QStringLiteral("modIgnoreUpdate"));
                    connect(ignore, &QAction::triggered, this, [this, path, info] {
                        emit ignoreUpdateRequested(path, !info.ignored);
                    });
                }
                if (info.canPin || info.pinned) {
                    auto *pin = menu.addAction(info.pinned ? tr("不再固定") : tr("固定此版本"));
                    pin->setObjectName(QStringLiteral("modPinUpdate"));
                    connect(pin, &QAction::triggered, this, [this, path, info] {
                        emit pinUpdateRequested(path, !info.pinned);
                    });
                }
            }
            auto *inspect = menu.addAction(menuIcon(7), tr("前置与冲突"));
            inspect->setObjectName(QStringLiteral("modInspectDependencies"));
            inspect->setEnabled(!paths.isEmpty());
            connect(inspect, &QAction::triggered, this, [this, paths] { emit inspectDependenciesRequested(paths); });
        }
        if (m_batchMode) {
            auto *detail = menu.addAction(VersionIcons::actionIcon(VersionIcons::Action::Details), tr("查看详情"));
            detail->setEnabled(paths.size() == 1 && m_resourceTips.contains(identityPath(paths.value(0))));
            connect(detail, &QAction::triggered, this, [this, paths] { emit detailRequested(paths.first()); });
            auto *website = menu.addAction(menuIcon(8), tr("打开项目网页"));
            website->setEnabled(detail->isEnabled());
            connect(website, &QAction::triggered, this, [this, paths] { emit projectWebsiteRequested(paths.first()); });
        }
        auto *location = menu.addAction(menuIcon(9), tr("打开文件位置"));
        connect(location, &QAction::triggered, this, [paths] {
            if (!paths.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(paths.first()).absolutePath()));
        });
        if (m_modMenu) {
            auto *exportList = menu.addAction(menuIcon(10), tr("复制选中模组清单"));
            connect(exportList, &QAction::triggered, this, [paths] {
                QStringList names; for (const auto &path : paths) names.append(QFileInfo(path).fileName());
                QApplication::clipboard()->setText(names.join(QLatin1Char('\n')));
            });
        }
        if (m_canToggle) {
            auto *invert = menu.addAction(menuIcon(11), tr("反转每项启用状态"));
            connect(invert, &QAction::triggered, this, [this] {
                // 先算好两组再发：第一组发出去后列表会重列，再读选择就晚了。
                const auto disable = selectedTogglePaths(true);
                const auto enable = selectedTogglePaths(false);
                if (!disable.isEmpty()) requestToggle(disable, true);
                if (!enable.isEmpty()) requestToggle(enable, false);
            });
        }
        menu.exec(more->mapToGlobal(QPoint(0, more->height())));
    });
    bar->addStretch(1);
    auto *clear = selectionButtonAt(static_cast<int>(SelectionAction::ClearAll));
    clear->setText(tr("清除选择"));
    markAction(clear, 12);
    bar->addWidget(clear);

    m_actionStack->addWidget(idle);
    m_actionStack->addWidget(m_selectionBar);
    auto *tools = new QHBoxLayout(m_selectionTools);
    tools->setContentsMargins(0, 0, 0, 0);
    tools->setSpacing(8);
    tools->addWidget(m_actionStack, 1);
    for (auto action : {SelectionAction::SelectAll, SelectionAction::InvertAll})
        tools->addWidget(selectionButtonAt(static_cast<int>(action)));
    // Esc 清除选择（批量行回到常用行），见 eventFilter。
    m_list->installEventFilter(this);
    m_search->setMinimumWidth(100);
    m_selectionTools->show();
    updateSelectionBar();
}

void InstanceFilesPage::setModNamingScope(const QString &scope) {
    const QString key = scope.isEmpty() ? QString() : QStringLiteral("Resource/ModAliases/")
        + QString::fromLatin1(QCryptographicHash::hash(scope.toUtf8(), QCryptographicHash::Sha256).toHex());
    if (m_modAliasKey == key) return;
    m_modAliasKey = key;
    m_modAliases.clear();
    m_modDisplayNames.clear();
    if (!key.isEmpty()) {
        const QVariantMap stored = QSettings().value(key).toMap();
        for (auto it = stored.cbegin(); it != stored.cend(); ++it)
            m_modAliases.insert(it.key(), it.value().toString());
    }
    if (!m_entries.isEmpty()) rebuildRows();
}

void InstanceFilesPage::editModAlias(const QString &path) {
    if (!m_modMenu || m_modAliasKey.isEmpty() || path.isEmpty()) return;
    const QString scope = m_modAliasKey;
    const QString file = QFileInfo(identityPath(path)).fileName();
    bool accepted = false;
    const QString name = InlineMessage::getText(OverlayHost::forWidget(this), tr("自定义显示名"),
        tr("留空恢复默认显示名。"), m_modAliases.value(file), &accepted).simplified().left(160);
    if (!accepted || scope != m_modAliasKey) return;
    if (name.isEmpty()) m_modAliases.remove(file);
    else m_modAliases.insert(file, name);
    QVariantMap stored;
    for (auto it = m_modAliases.cbegin(); it != m_modAliases.cend(); ++it)
        stored.insert(it.key(), it.value());
    QSettings settings;
    if (stored.isEmpty()) settings.remove(scope);
    else settings.setValue(scope, stored);
    rebuildRows();
}

QStringList InstanceFilesPage::selectedPathList() const {
    // 走**列表里那一行的先后**，不是 `m_selectedPaths` 那个 QSet 的顺序：这是一份要交给
    // MainWindow 去逐条办事的名单，按屏幕上从上到下的次序报出去，出错时日志里那一串
    // 也跟用户看到的一样。不在表里的（理论上没有——见 rebuildRows 那段收窄）跳过。
    QStringList paths;
    if (m_list != nullptr) {
        for (int row = 0; row < m_list->count(); ++row) {
            QListWidgetItem *item = m_list->item(row);
            if (item == nullptr || !item->isSelected()) {
                continue;
            }
            const QString path = item->data(pathRole()).toString();
            if (!path.isEmpty()) {
                paths.append(path);
            }
        }
    }
    return paths;
}

QStringList InstanceFilesPage::selectedTogglePaths(bool disable) const {
    QStringList paths;
    if (!m_canToggle) return paths;
    QSet<QString> eligible;
    for (const Entry &entry : m_entries) {
        if (!entry.isDir && entry.disabled != disable) eligible.insert(entry.path);
    }
    for (const QString &path : selectedPathList()) {
        if (eligible.contains(path)) paths.append(path);
    }
    return paths;
}

void InstanceFilesPage::updateSelectionBar() {
    if (m_selectionBar == nullptr) {
        return;
    }
    // 批量行换上来的条件**三条一起**：开了批量、选中了至少一条、列表正露着。
    // 最后那一条不是多余的：目录空 / 这一页用不上时列表整块收起来了，而"选中"这件事
    // 还压在 m_selectedPaths 上（我**不清它** —— 用户切一眼目录再切回来，选择该还在）。
    const bool show = !m_selectedPaths.isEmpty() && m_list->isVisibleTo(this);

    // Count both target states once. The visible selection is authoritative;
    // hidden/filtered rows and directories must never enter a bulk operation.
    int enableCount = 0;
    int disableCount = 0;
    if (m_canToggle) {
        const QStringList selected = selectedPathList();
        const QSet<QString> paths(selected.cbegin(), selected.cend());
        for (const Entry &entry : m_entries) {
            if (!entry.isDir && paths.contains(entry.path)) {
                if (entry.disabled) ++enableCount;
                else ++disableCount;
            }
        }
    }

    // ---------- 灰化规则（见 .hpp 里那段）----------
    bool anyOutdated = false;
    for (const QString &path : m_selectedPaths) {
        if (m_outdatedPaths.contains(path)) {
            anyOutdated = true;
        }
    }
    const auto buttonFor = [this](SelectionAction action) {
        return selectionButtonAt(static_cast<int>(action));
    };
    const auto setEnabled = [&buttonFor](SelectionAction action, bool on) {
        if (QPushButton *button = buttonFor(action)) {
            button->setEnabled(on);
        }
    };
    setEnabled(SelectionAction::Update, anyOutdated);
    // 「禁用 / 启用」两颗在**没有开关的那一页**（数据包）上不是灰的 —— 是**藏着**
    // （见 .hpp 里 SelectionAction 那段的 NOTE）。所以这里先按"这一页有没有开关"决定摆不摆，
    // 再决定灰不灰。
    //
    // 这里的规矩和批量行上其余每一颗**逐字同一条**：摆着，不适用就灰着。
    // 选中的里面一条禁用着的都没有时，「启用」也仍然摆着（只是灰着）—— 整颗不见会让
    // 用户以为这一页根本没有启用这个功能。
    //
    // NOTE: 判据取的是选中且确实需要改变状态的文件，而不是整页的条数
    // （`stateFilterCount`，那是顶上那四颗筛选按钮的口径）—— 批量行办的一直是
    // "选中的这些"，它上面每一颗的灰化也是同一个口径。
    if (QPushButton *button = buttonFor(SelectionAction::Disable)) {
        const int affected = disableCount;
        button->setVisible(m_canToggle);
        button->setEnabled(affected > 0);
        button->setToolTip(tr("禁用 %1 个文件，%2 项不变。\n%3")
            .arg(affected).arg(m_selectedPaths.size() - affected).arg(selectionToggleTip(true)));
    }
    if (QPushButton *button = buttonFor(SelectionAction::Enable)) {
        const int affected = enableCount;
        button->setVisible(m_canToggle);
        button->setEnabled(affected > 0);
        button->setToolTip(tr("启用 %1 个文件，%2 项不变。\n%3")
            .arg(affected).arg(m_selectedPaths.size() - affected).arg(selectionToggleTip(false)));
    }
    // 全选 / 反选 / 取消 / 删除四颗恒可用（它们要么只动"选中的集合"，要么在按下去之后
    // 还会问一句 —— 灰着反而让用户以为删不了）。
    // NOTE: 「删除」也**选中了才在**（它在批量行上，而批量行只在有选中时换上来）。

    if (QPushButton *remove = buttonFor(SelectionAction::Delete)) {
        remove->setVisible(m_canDelete || m_batchDelete);
        remove->setEnabled(!m_selectedPaths.isEmpty());
    }
    {
        const bool directActions = m_batchMode && !m_modMenu;
        const QStringList paths = selectedPathList();
        const auto setDirect = [directActions](QPushButton *button, bool enabled) {
            if (button == nullptr) return;
            button->setVisible(directActions);
            button->setEnabled(directActions && enabled);
        };
        const bool oneRecognized = paths.size() == 1 && m_resourceTips.contains(identityPath(paths.first()));
        setDirect(m_detailActionButton, oneRecognized || (m_detailAction && paths.size() == 1));
        setDirect(m_websiteActionButton, oneRecognized);
        if (m_detailAction && m_websiteActionButton) m_websiteActionButton->hide();
        setDirect(m_locationActionButton, !paths.isEmpty());
        if (m_moreActionsButton != nullptr) {
            // 模组页的「更多」里有改名 / 跨实例 / 依赖；这三项之外的页面已经直接摆出来了。
            m_moreActionsButton->setVisible(m_batchMode && m_modMenu);
        }
    }
    for (QPushButton *button : {m_copyTo, m_moveTo}) {
        if (button == nullptr) continue;
        button->setVisible(button == m_copyTo ? m_transferCopy : m_transferMove);
        button->setEnabled(!m_selectedPaths.isEmpty());
    }
    updateJoinEnabled();
    if (m_selectionCount != nullptr) {
        m_selectionCount->setText(selectionCountText(m_selectedPaths.size()));
    }
    // 目录为空（或这一页用不上）时没有可选的：「全选 / 反选」收起（计数见 repositionSelectionBar）。
    // 筛完一条不剩时照旧露着 —— 目录里有东西，只是这一趟没筛中。
    for (auto action : {SelectionAction::SelectAll, SelectionAction::InvertAll})
        if (QPushButton *button = buttonFor(action)) button->setVisible(hasListedFiles());
    if (m_actionStack == nullptr) return;
    const int count = m_selectedPaths.size();
    // 有来源筛选片的页按选中的那一类写名词（日志页：「共 N 个日志文件」/「共 N 个崩溃报告」）。
    const QString summary = m_sourceSummaryFormats.value(m_sourceFilter, m_summaryFormat);
    m_selectionSummary->setText((summary.isEmpty() ? tr("共 %1 项") : summary).arg(m_list->count()));
    setEnabled(SelectionAction::ClearAll, count > 0);
    QWidget *target = show ? m_selectionBar : m_actionStack->widget(0);
    if (m_actionStack->currentWidget() != target) {
        // 焦点在换掉的那一行里：交回列表，别让它掉到窗口上。
        QWidget *focus = QApplication::focusWidget();
        const bool refocus = focus != nullptr && m_actionStack->currentWidget()->isAncestorOf(focus);
        m_actionStack->setCurrentWidget(target);
        if (refocus) m_list->setFocus(Qt::OtherFocusReason);
    }
    repositionSelectionBar();
}

void InstanceFilesPage::repositionSelectionBar() {
    // 隐藏页还没有可用宽度。此时逐档改样式会让整排按钮反复重排，显示时再量一次即可。
    if (m_actionStack == nullptr || !isVisible()) return;
    {
        // 批量操作带字排得下就带字，排不下收成图标。按「带字时」的宽度判，和此刻是哪一档无关，
        // 改字之后再排一轮也得出同一个结论，不会来回翻。
        const int available = m_contentHost->width() - Theme::scrollBarGutterInset();
        QWidget *idle = m_actionStack->widget(0);
        // 这一条在英文窄窗口放不下全局那档左右 16 的内边距（常用行裁字、批量行叠在一起），
        // 按实际宽度退档：16 → 11（字到边 12）→ 6。每次都从 16 试起，结果只由宽度决定。
        // 直接累加各控件的 sizeHint：藏着的那一页，整行的 sizeHint 是改字前的旧缓存。
        const auto rowNeed = [this](QWidget *row) {
            int need = 0;
            for (int i = 0; i < row->layout()->count(); ++i) {
                QWidget *widget = row->layout()->itemAt(i)->widget();
                if (widget == nullptr || widget->isHidden() || widget == m_selectionSummary) continue;  // 「共 N 个」放不下本来就收起
                const int width = widget == m_selectionCount ? m_selectionCountWidth : widget->sizeHint().width();
                need += width + (need > 0 ? row->layout()->spacing() : 0);
            }
            return need;
        };
        for (const int pad : {16, 11, 6}) {
            // 只调常用行和右侧两颗；批量行自己收成图标，不吃这条。
            const QString sheet = QStringLiteral("QWidget#modIdleActions QPushButton, QPushButton#%1, QPushButton#%2"
                                                 " { padding-left: %3px; padding-right: %3px; }")
                                      .arg(selectionButtonAt(static_cast<int>(SelectionAction::SelectAll))->objectName(),
                                           selectionButtonAt(static_cast<int>(SelectionAction::InvertAll))->objectName())
                                      .arg(pad);
            if (m_selectionTools->styleSheet() != sheet) m_selectionTools->setStyleSheet(sheet);
            int trailing = 0;
            for (auto action : {SelectionAction::SelectAll, SelectionAction::InvertAll})
                if (!selectionButtonAt(static_cast<int>(action))->isHidden())
                    trailing += m_selectionTools->layout()->spacing() + selectionButtonAt(static_cast<int>(action))->sizeHint().width();
            // 计数那句按预留宽度算：`sizeHint()` 只按此刻的文字量，选中数一变它就窄了。
            // minimumWidth 已计入整行的 sizeHint，不能再加一遍计数预留。
            fitSelectionLabels(m_selectionBar, available - trailing);
            if (qMax(rowNeed(idle), rowNeed(m_selectionBar)) + trailing <= available) break;
        }
        int trailing = 0;
        for (auto action : {SelectionAction::SelectAll, SelectionAction::InvertAll})
            trailing += m_selectionTools->layout()->spacing() + selectionButtonAt(static_cast<int>(action))->sizeHint().width();
        // 常用操作那一页窄了先收起「共 N 个模组」（筛选胶囊上已有同一个数）。
        int idleNeed = idle->sizeHint().width();
        if (m_selectionSummary->isHidden())
            idleNeed += m_selectionSummary->sizeHint().width() + idle->layout()->spacing();
        // 目录为空时「共 0 个」和居中的空状态说的是一回事：只留空状态那一句。
        m_selectionSummary->setVisible(hasListedFiles() && idleNeed + trailing <= available);
        }
}

bool InstanceFilesPage::hasListedFiles() const {
    if (!m_unavailable.isEmpty() || m_empty) return false;
    // 来源筛选片选中的那一类一条都没有（日志页的崩溃报告目录是空的）：和目录为空同一回事。
    return m_sourceButtons.isEmpty() || std::any_of(m_entries.cbegin(), m_entries.cend(),
                                                    [this](const Entry &entry) { return entry.source == m_sourceFilter; });
}

int InstanceFilesPage::possibleStatePillsWidth() const {
    const int spacing = m_stateButtonsRow->layout()->spacing();
    int width = 0;
    for (int i = 0; i < m_stateButtons.size(); ++i) {
        const auto filter = static_cast<StateFilter>(i);
        if (filter == StateFilter::Update && !m_canFilterUpdates) continue;
        if ((filter == StateFilter::Enabled || filter == StateFilter::Disabled) && !m_canToggle) continue;
        width += m_stateButtons.at(i)->sizeHint().width() + spacing;
    }
    return width;
}

bool InstanceFilesPage::placeCompactStateRow() {
    if (!m_actionPanelEnabled || !m_batchMode || m_worldLayout) return false;
    auto *search = qobject_cast<QHBoxLayout *>(m_searchRow->layout());
    auto *outer = qobject_cast<QVBoxLayout *>(layout());
    // 搜索框留出它自己 sizeHint 那么宽，剩下的装得下全部胶囊才同排（和模组页计数排同一判据）。
    const int needed = m_search->sizeHint().width() + search->spacing() + possibleStatePillsWidth() + 24;
    // 按本页宽度判（列表区和本页同宽）：在本页 Resize 里调时列表区还是旧宽度。
    const bool inlineRow = width() - Theme::scrollBarGutterInset() >= needed;
    if (inlineRow == (m_stateRow->parentWidget() == m_searchRow)) return false;
    if (inlineRow) {
        outer->removeWidget(m_stateRow);
        search->insertWidget(search->indexOf(m_search) + 1, m_stateRow);
    } else {
        search->removeWidget(m_stateRow);
        outer->insertWidget(outer->indexOf(m_structureRows) + 1, m_stateRow);
    }
    return true; // 换了父控件会被藏起来，显隐交给 applyState() 重摆
}

void InstanceFilesPage::alignFixedRows() {
    auto *outer = qobject_cast<QVBoxLayout *>(layout());
    if (outer == nullptr) return;
    const auto setRight = [](QLayout *row, int right) {
        if (row == nullptr || row->contentsMargins().right() == right) return;
        QMargins margins = row->contentsMargins();
        margins.setRight(right);
        row->setContentsMargins(margins);
    };
    const int inset = Theme::scrollBarGutterInset();
    for (int i = 0; i < outer->count(); ++i) {
        QLayoutItem *item = outer->itemAt(i);
        if (item->layout() != nullptr) {
            setRight(item->layout(), inset);
        } else if (QWidget *row = item->widget(); row != nullptr && row != m_contentHost) {
            if (row->layout() != nullptr) {
                setRight(row->layout(), inset);
            } else if (qobject_cast<QLabel *>(row) != nullptr && row->contentsMargins().right() != inset) {
                // 只给本身没有布局的提示文字设控件边距：还没建布局的行（如操作行）以后建了布局
                // 会再按布局让一次，这里先设就成了让两次。
                QMargins margins = row->contentsMargins();
                margins.setRight(inset);
                row->setContentsMargins(margins);
            }
        }
    }
    // 状态胶囊并进搜索行时，右边已由搜索行让过，自己不再让一遍。
    if (m_stateRow != nullptr && m_stateRow->parentWidget() == m_searchRow) setRight(m_stateRow->layout(), 0);
}

QPushButton *InstanceFilesPage::selectionButtonAt(int action) const {
    if (action < 0 || action >= m_selectionButtons.size()) {
        return nullptr;
    }
    return m_selectionButtons.at(action);
}

void InstanceFilesPage::requestToggle(const QString &path) {
    if (path.isEmpty()) {
        return;
    }
    // 登记要在 emit **之前**：下面那一发是直接连接，处理函数里就会同步刷新 + 重列，
    // 重列读完这份登记才轮到我们回到这儿。
    m_pendingIdentityMigration.insert(identityPath(path));
    const QHash<QString, bool> was = visibleSwitchStates({path});
    const QPointer<InstanceFilesPage> alive(this);
    emit toggleRequested(path);
    if (alive) slideSwitches(was);
}

void InstanceFilesPage::requestToggle(const QStringList &paths, bool disable) {
    if (paths.isEmpty()) {
        return;
    }
    for (const QString &path : paths) {
        m_pendingIdentityMigration.insert(identityPath(path));
    }
    const QHash<QString, bool> was = visibleSwitchStates(paths);
    const QPointer<InstanceFilesPage> alive(this);
    emit batchToggleRequested(paths, disable);
    if (alive) slideSwitches(was);
}

void InstanceFilesPage::syncSelectedPaths() {
    // 「选中了哪几条」的账**只从列表里现在真选着的那些行问一遍** —— 见 .hpp 里
    // m_selectedPaths 那段：它是那一位的唯一出处（`itemSelectionChanged` 里那一支是
    // 同一个口径，只不过那一支是"用户点了"，这一支是"我们重列完了"）。
    // 重列那段把信号挡着，所以重列之后必须**自己**把账摆对 —— 就是这一句。
    m_selectedPaths.clear();
    // 没开批量管理但列表允许多选（存档 / 原理图）也记账：重列之后按路径把选择还回去。
    if (m_list == nullptr || m_list->selectionMode() == QAbstractItemView::SingleSelection) {
        return;
    }
    // 选中底和选中墨都由 RowDelegate 按 State_Selected 画；挡着信号重列时视图不一定自己重画。
    m_list->viewport()->update();
    const QList<QListWidgetItem *> selected = m_list->selectedItems();
    for (QListWidgetItem *item : selected) {
        if (item == nullptr) {
            continue;
        }
        const QString path = item->data(pathRole()).toString();
        if (!path.isEmpty()) {
            m_selectedPaths.insert(path);
        }
    }
}
