#pragma once
// 设计稿对照截图（--design-shots）：主页三主题、窄窗、宽窗、折叠轨、组件总表。
// 只截图，不登录、不联网、不启动游戏；实例和账号是写在隔离目录里的夹具。
#include "ActivityPopover.hpp"
#include "AgentApprovalCard.hpp"
#include "AgentPage.hpp"
#include "agent/AgentModelClient.hpp"
#include "agent/AgentSettings.hpp"
#include "controllers/AgentController.hpp"
#include "Animations.hpp"
#include "Glass.hpp"
#include "GlassPopover.hpp"
#include "ListRowDelegate.hpp"
#include "MainWindow.hpp"
#include "MainWindowUI.hpp"
#include "MainWindowPageLayout.hpp"
#include "OverlayHost.hpp"
#include "TaskCenterPanel.hpp"
#include "TaskProgressBar.hpp"
#include "Theme.hpp"
#include "TitleBar.hpp"
#include "auth/AccountStore.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/ServerVersionPicker.hpp"
#include "download/FabricApi.hpp"
#include "download/ResourceStore.hpp"
#include "ToolboxPage.hpp"
#include "GameLogWindow.hpp"
#include "SchematicInfoDialog.hpp"
#include "ChromeDialog.hpp"
#include "DownloadToolPanel.hpp"
#include "InlineMessage.hpp"
#include <QWizard>
#include "ConfigFileEditorPage.hpp"
#include "InstanceFilesPage.hpp"
#include <QThreadPool>
#include "ResourcePackPage.hpp"
#include "ResourceDetailPage.hpp"
#include "MicrosoftLoginPrompt.hpp"
#include "auth/AuthManager.hpp"
#include <QDesktopServices>
#include "LoadingState.hpp"
#include "VersionIcons.hpp"
#include <QDateTime>
#include <QTreeWidget>
#include <QScrollBar>
#include <QScrollArea>
#include <QPlainTextEdit>
#include "PresetModReview.hpp"
#include "PresetEditorPage.hpp"
#include "PresetManagePage.hpp"
#include "UpgradeHistoryDialog.hpp"
#include "UpgradeReportDialog.hpp"
#include "ToggleSwitch.hpp"
#include "VersionIcons.hpp"
#include "InstanceSettingsDialog.hpp"
#include "InstanceUpdateWizard.hpp"
#include "InstanceUpgradePage.hpp"
#include "controllers/UpgradeAssessment.hpp"
#include "manage/ServerListFile.hpp"
#include "NewServerPage.hpp"
#include <QListWidget>
#include <QContextMenuEvent>
#include <QSettings>
#include <QApplication>
#include <QVariantAnimation>
#include <QAbstractButton>
#include <QCheckBox>
#include <QEnterEvent>
#include <QFile>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QStyle>
#include <QComboBox>
#include <QSignalBlocker>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QTableWidget>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QDir>
#include <QVBoxLayout>
#include <functional>

// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <cstdio>
#endif

namespace DesignShots {

/// 边缘样张附带的几何账目（物理像素）：窗口矩形、客户区（换到屏幕坐标）、DWM 实际画出来的可见框。
/// 三者一比就知道左右下各有几像素是系统非客户区条带。
inline QJsonObject frameNumbers(QWidget &window) {
    QJsonObject out;
// Linux 移植：此分支只在 Windows 目标或指定的 Windows 工具链启用。
#ifdef Q_OS_WIN
    const HWND hwnd = reinterpret_cast<HWND>(window.winId());
    const auto rect = [](const RECT &r) { return QJsonArray{int(r.left), int(r.top), int(r.right), int(r.bottom)}; };
    RECT wr{}, cr{}, vis{};
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    POINT tl{cr.left, cr.top}, br{cr.right, cr.bottom};
    ClientToScreen(hwnd, &tl);
    ClientToScreen(hwnd, &br);
    out.insert("windowRect", rect(wr));
    out.insert("clientRect", rect(RECT{tl.x, tl.y, br.x, br.y}));
    using GetAttr = HRESULT(WINAPI *)(HWND, DWORD, PVOID, DWORD);
    if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
        if (auto fn = reinterpret_cast<GetAttr>(reinterpret_cast<void *>(GetProcAddress(dwm, "DwmGetWindowAttribute"))))
            if (SUCCEEDED(fn(hwnd, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */, &vis, sizeof(vis)))) out.insert("visibleFrame", rect(vis));
        FreeLibrary(dwm);
    }
    out.insert("dpiForWindow", int(GetDpiForWindow(hwnd)));
    out.insert("frameGeometry", QJsonArray{window.frameGeometry().x(), window.frameGeometry().y(),
                                           window.frameGeometry().width(), window.frameGeometry().height()});
#else
    Q_UNUSED(window);
#endif
    return out;
}

inline void mute(QWidget *w) {
    QPalette p = w->palette();
    p.setColor(QPalette::WindowText, Theme::tokens().secondary);
    w->setPalette(p);
}

/// 管理页夹具：隔离目录里摆几份"看起来已安装"的实例（<id>/<id>.jar + wtfml.meta），不含真文件。
inline void seedInstances(const QString &versionsDir) {
    const struct { const char *id, *name, *mc, *loader, *loaderVersion; } rows[] = {
        {"spring", "春日生存", "1.21.4", "Fabric", "0.16.9"},
        {"create", "机械动力 Create", "1.20.1", "Forge", "47.3.0"},
        {"sakura", "樱花小屋", "1.21.1", "Fabric", "0.16.9"},
        {"shader", "光影测试", "1.21.1", "OptiFine", "HD U J1"},
        {"skyblock", "空岛生存", "1.21.1", "NeoForge", "21.1.77"},
        {"redstone", "红石实验室", "1.20.1", "", ""},
        {"desert", "沙漠神殿", "1.21.4", "", ""},
    };
    for (const auto &row : rows) {
        const QString dir = versionsDir + QLatin1Char('/') + QString::fromLatin1(row.id);
        QDir().mkpath(dir);
        QFile jar(dir + QLatin1Char('/') + QString::fromLatin1(row.id) + QStringLiteral(".jar"));
        if (jar.open(QIODevice::WriteOnly)) jar.write("stub");
        QJsonObject meta{{"name", QString::fromUtf8(row.name)}, {"realVersion", QString::fromLatin1(row.mc)}};
        if (*row.loader) {
            meta.insert("loaderName", QString::fromLatin1(row.loader));
            meta.insert("loaderVersion", QString::fromLatin1(row.loaderVersion));
        }
        QFile file(dir + QStringLiteral("/wtfml.meta"));
        if (file.open(QIODevice::WriteOnly)) file.write(QJsonDocument(meta).toJson());
    }
}

/// 管理页那棵树：悬停第二个实例行（快捷操作只在悬停时出现）。
inline void hoverInstanceRow(MainWindow &window) {
    QTreeWidget *tree = window.ui()->getInstanceList();
    if (tree == nullptr) return;
    int seen = 0;
    for (QTreeWidgetItemIterator it(tree); *it != nullptr; ++it) {
        if ((*it)->data(0, MainWindowUI::instanceIdRole()).toString().isEmpty() || ++seen < 2) continue;
        const QPoint at = tree->visualItemRect(*it).center();
        QHoverEvent hover(QEvent::HoverMove, at, tree->viewport()->mapToGlobal(at), QPoint(-1, -1));
        QApplication::sendEvent(tree->viewport(), &hover);
        tree->viewport()->repaint();
        return;
    }
}

inline QList<MainWindowUI::HomeQuickItem> fixtureItems() {
    const struct { const char *key, *name, *detail; } rows[] = {
        {"spring", "春日生存", "Minecraft 1.21.4 / Fabric 0.16.9\n上次启动：2 小时前"},
        {"create", "机械动力 Create", "Minecraft 1.20.1 / Forge 47.3.0\n上次启动：昨天"},
        {"sakura", "樱花小屋", "Minecraft 1.21.1 / Fabric 0.16.5\n上次启动：3 天前"},
        {"shader", "光影测试", "Minecraft 1.21.1 / Iris 1.8.1\n上次启动：上周"},
        {"skyblock", "空岛生存", "Minecraft 1.21.1 / NeoForge 21.1.77\n上次启动：上周"},
    };
    QList<MainWindowUI::HomeQuickItem> items;
    for (const auto &row : rows) {
        MainWindowUI::HomeQuickItem item;
        item.key = QString::fromUtf8(row.key);
        item.name = QString::fromUtf8(row.name);
        item.detail = QString::fromUtf8(row.detail);
        item.recent = true;
        items.append(item);
    }
    items.first().current = true;
    items[1].favorite = items[2].favorite = true;
    return items;
}

inline void seedHome(MainWindow &window, bool empty = false) {
    if (empty) {
        // 一个实例都没有时那一张（和 HomeQuickController 灌的空槽同形）：「还没有实例」+「下载游戏」。
        MainWindowUI::HomeQuickItem slot;
        slot.empty = true;
        slot.name = QStringLiteral("暂无实例");
        window.ui()->setHomeQuickRows({slot}, {}, {});
        return;
    }
    const auto items = fixtureItems();
    QList<MainWindowUI::HomeQuickItem> favorites;
    for (const auto &item : items)
        if (item.favorite) favorites.append(item);
    window.ui()->setHomeQuickRows({items.first()}, favorites, items);
}

/// 组件总表：左边折叠后的导航轨，右边 14 种控件 × 6 态。
class Gallery : public QMainWindow {
public:
    QList<QWidget *> focusCells;
    QListWidget *hoverList = nullptr;

    Gallery() {
        setWindowTitle(QStringLiteral("WTFML 组件总表"));
        auto *backdrop = new Glass::Backdrop(this);
        setCentralWidget(backdrop);
        auto *shell = new QHBoxLayout(backdrop);
        shell->setContentsMargins(0, 0, 0, 0);
        shell->setSpacing(0);
        auto *rail = new TitleBar(backdrop);
        rail->setNavItems({QStringLiteral("主页"), QStringLiteral("管理"), QStringLiteral("下载"),
                           QStringLiteral("设置"), QStringLiteral("智能体")});
        rail->setCurrentNav(3);
        rail->setCollapsed(true);
        auto *footer = new QWidget(rail);
        auto *footerLayout = new QVBoxLayout(footer);
        footerLayout->setContentsMargins(0, 0, 0, 0);
        auto *ring = new TaskProgressBar(footer);
        ring->setRing(true);
        ring->setFixedSize(28, 28);
        ring->setRange(0, 0);
        footerLayout->addWidget(ring, 0, Qt::AlignHCenter);
        rail->setFooter(footer);
        shell->addWidget(rail);
        auto *right = new QVBoxLayout;
        right->setContentsMargins(0, 0, 0, 0);
        right->setSpacing(0);
        rail->captionStrip()->setParent(backdrop);
        right->addWidget(rail->captionStrip());
        auto *page = new QWidget(backdrop);
        right->addWidget(page, 1);
        shell->addLayout(right, 1);
        build(page);
    }

private:
    QWidget *cell(QWidget *w, int state) {
        // state：0 常态 1 悬停 2 按下 3 选中 4 禁用 5 焦点
        auto *button = qobject_cast<QAbstractButton *>(w);
        if (state == 1) w->setAttribute(Qt::WA_UnderMouse, true);
        if (state == 1 && qobject_cast<ToggleSwitch *>(w)) {
            QEnterEvent enter(QPointF(1, 1), QPointF(1, 1), QPointF(1, 1));
            QApplication::sendEvent(w, &enter);
        }
        if (state == 1 && qobject_cast<TitleBarButton *>(w)) {
            QEvent enter(QEvent::HoverEnter);
            QApplication::sendEvent(w, &enter);
        }
        if (state == 2 && button) button->setDown(true);
        if (state == 2) if (auto *slider = qobject_cast<QSlider *>(w)) slider->setSliderDown(true);
        if (state == 3 && button) { button->setCheckable(true); button->setChecked(true); }
        if (state == 4) w->setEnabled(false);
        if (state == 5) focusCells.append(w);
        return w;
    }

    static QLabel *head(const QString &text, QWidget *parent, int px = 13) {
        auto *label = new QLabel(text, parent);
        QFont f = label->font();  // 分组头：系统字（手写体只留四处）
        f.setPixelSize(px);
        f.setWeight(QFont::DemiBold);
        label->setFont(f);
        QPalette p = label->palette();
        p.setColor(QPalette::WindowText, px >= 20 ? Theme::tokens().text : Theme::tokens().secondary);
        label->setPalette(p);
        return label;
    }

    void build(QWidget *page) {
        auto *outer = new QVBoxLayout(page);
        outer->setContentsMargins(36, 0, 40, 24);
        outer->setSpacing(14);
        auto *titleRow = new QHBoxLayout;
        auto *title = head(QStringLiteral("组件总表"), page, 30);
        Theme::markDisplay(title, Theme::textFont(title->font(), Theme::TextRole::Display));
        titleRow->addWidget(title);
        titleRow->addStretch(1);
        auto *note = new QLabel(QStringLiteral("左侧为折叠后的导航轨（只剩图标） · Qt 实拍，焦点列逐格取焦后拼合"), page);
        mute(note);
        titleRow->addWidget(note);
        outer->addLayout(titleRow);

        auto *grid = new QGridLayout;
        grid->setHorizontalSpacing(14);
        grid->setVerticalSpacing(14);
        const QStringList states{QStringLiteral("常态"), QStringLiteral("悬停"), QStringLiteral("按下"),
                                 QStringLiteral("选中 / 开"), QStringLiteral("禁用"), QStringLiteral("焦点（键盘）")};
        for (int c = 0; c < states.size(); ++c) grid->addWidget(head(states.at(c), page), 0, c + 1);
        grid->setColumnMinimumWidth(0, 96);
        for (int c = 1; c <= 6; ++c) grid->setColumnStretch(c, 1);
        int row = 1;
        const auto addRow = [&](const QString &name, const std::function<QWidget *(int)> &make, QList<int> skip = {}) {
            grid->addWidget(head(name, page, 14), row, 0);
            for (int s = 0; s < 6; ++s) {
                if (skip.contains(s)) {
                    auto *dash = new QLabel(QStringLiteral("—"), page);
                    mute(dash);
                    grid->addWidget(dash, row, s + 1, Qt::AlignLeft | Qt::AlignVCenter);
                    continue;
                }
                grid->addWidget(cell(make(s), s), row, s + 1, Qt::AlignLeft | Qt::AlignVCenter);
            }
            ++row;
        };
        const auto pushButton = [page](const QString &text, Theme::ButtonKind kind, const QString &icon = {}) {
            auto *b = new QPushButton(text, page);
            Theme::markButton(b, kind);
            b->setFocusPolicy(Qt::StrongFocus);
            if (!icon.isEmpty()) {
                const QColor ink = kind == Theme::ButtonKind::Primary ? Theme::tokens().onPrimary
                                   : kind == Theme::ButtonKind::Danger ? Theme::tokens().danger
                                   : Theme::tokens().onDanger;
                b->setIcon(QIcon(VersionIcons::line(icon, 14, ink, 2.0)));
                b->setIconSize(QSize(14, 14));
            }
            return b;
        };
        addRow(QStringLiteral("主按钮"), [&](int) { return pushButton(QStringLiteral("启动"), Theme::ButtonKind::Primary, QStringLiteral("play")); }, {3});
        addRow(QStringLiteral("次按钮"), [&](int) { return pushButton(QStringLiteral("导入"), Theme::ButtonKind::Neutral); });
        addRow(QStringLiteral("文字按钮"), [&](int) { return pushButton(QStringLiteral("管理"), Theme::ButtonKind::Ghost); }, {3});
        addRow(QStringLiteral("危险按钮"), [&](int) { return pushButton(QStringLiteral("删除"), Theme::ButtonKind::Danger, QStringLiteral("trash")); }, {3});
        addRow(QStringLiteral("危险实心"), [&](int) { return pushButton(QStringLiteral("删除实例"), Theme::ButtonKind::DangerSolid); }, {3});
        addRow(QStringLiteral("图标按钮"), [&](int s) {
            auto *b = new QPushButton(page);
            Theme::markIconButton(b);
            b->setFixedSize(36, 36);
            b->setFocusPolicy(Qt::StrongFocus);
            const QColor ink = s == 3 ? Theme::tokens().deep : s == 4 ? Theme::tokens().disabled
                               : s == 1 || s == 2 ? Theme::tokens().text : Theme::tokens().secondary;
            b->setIcon(QIcon(VersionIcons::line(QStringLiteral("star"), 18, ink)));
            b->setIconSize(QSize(18, 18));
            return b;
        });
        addRow(QStringLiteral("输入框"), [&](int s) {
            auto *e = new QLineEdit(page);
            e->setFixedSize(150, 36);
            e->setPlaceholderText(QStringLiteral("搜索实例"));
            if (s == 3) { e->setText(QStringLiteral("-Xmx99G")); e->setProperty("wtfmlError", true); }
            if (s == 4) e->setPlaceholderText(QStringLiteral("由实例接管"));
            if (s == 5) e->setText(QStringLiteral("春日生存"));
            return e;
        }, {2});
        addRow(QStringLiteral("下拉"), [&](int) {
            auto *c = new QComboBox(page);
            c->addItem(QStringLiteral("跟随系统"));
            c->setFixedSize(150, 36);
            return c;
        }, {2, 3});
        // 设计稿禁用列画的是「开着但禁用」，焦点列开关也是开着的。
        addRow(QStringLiteral("开关"), [&](int s) {
            auto *t = new ToggleSwitch(page);
            t->setChecked(s >= 4);
            return t;
        });
        addRow(QStringLiteral("复选"), [&](int s) {
            auto *c = new QCheckBox(page);
            c->setFocusPolicy(Qt::StrongFocus);
            c->setChecked(s == 4);
            return c;
        });
        addRow(QStringLiteral("滑块"), [&](int) {
            auto *s = new QSlider(Qt::Horizontal, page);
            s->setRange(0, 100);
            s->setValue(40);
            s->setFixedWidth(150);
            return s;
        }, {3});
        addRow(QStringLiteral("胶囊筛选"), [&](int) {
            auto *b = new QPushButton(QStringLiteral("模组  42"), page);
            Theme::markChipButton(b);
            b->setFocusPolicy(Qt::StrongFocus);
            return b;
        });
        addRow(QStringLiteral("导航项"), [&](int s) {
            auto *b = new TitleBarButton(TitleBarButton::Glyph::Text, Theme::tokens().hover, Theme::tokens().text, page);
            b->setNavIcon(TitleBarButton::NavIcon::Download);
            b->setLabel(QStringLiteral("下载"));
            QFont f = b->font();
            f.setPixelSize(TitleBar::navFontPixelSize());
            f.setWeight(QFont::Medium);
            b->setFont(f);
            b->setFixedSize(150, 42);
            b->setPressColor(Theme::tokens().fillPress);
            b->setInkColor(s == 3 ? Theme::tokens().deep : Theme::tokens().secondary);
            if (s == 3) { b->setBaseColor(Theme::tokens().selected); b->setCurrent(true); }
            return b;
        });
        outer->addLayout(grid);

        // 下半：列表行 + 徽标 / 分段 / 进度。
        auto *lower = new QHBoxLayout;
        lower->setSpacing(36);
        auto *listCol = new QVBoxLayout;
        listCol->addWidget(head(QStringLiteral("列表行"), page, 20));
        auto *list = new QListWidget(page);
        list->setFrameShape(QFrame::NoFrame);
        ListRowDelegate::install(list);
        list->setStyleSheet(QStringLiteral("QListWidget { background: transparent; }"));  // 页面里的列表是透明底
        // 设计稿 BLOCKS 下标：0 草 / 7 铜 / 5 樱花。
        const struct { int block; const char *title, *sub, *meta; } rows[] = {
            {0, "春日生存", "Fabric 0.16.9 · 1.21.4", "2 小时前"},
            {7, "机械动力 Create", "Forge 47.3 · 1.20.1", ""},
            {5, "樱花小屋", "Fabric 0.16.9 · 1.21.1", "昨天"},
        };
        for (const auto &row : rows) {
            auto *item = new QListWidgetItem(QString::fromUtf8(row.title), list);
            item->setData(Qt::DecorationRole, VersionIcons::isoBlock(row.block, 48));
            item->setData(ListRowDelegate::SubtitleRole, QString::fromUtf8(row.sub));
            item->setData(ListRowDelegate::MetaRole, QString::fromUtf8(row.meta));
        }
        list->setCurrentRow(2);
        list->setFixedHeight(3 * ListRowDelegate::rowHeight() + 4);
        hoverList = list;
        listCol->addWidget(list);
        lower->addLayout(listCol, 1);

        auto *misc = new QGridLayout;
        misc->setHorizontalSpacing(18);
        misc->setVerticalSpacing(14);
        misc->addWidget(head(QStringLiteral("徽标 · 分段 · 进度"), page, 20), 0, 0, 1, 2);
        misc->addWidget(head(QStringLiteral("徽标"), page), 1, 0);
        auto *badges = new QHBoxLayout;
        badges->setSpacing(8);
        const QList<QPair<QString, Theme::BadgeTone>> tones{{QStringLiteral("原版"), Theme::BadgeTone::Neutral},
            {QStringLiteral("Fabric"), Theme::BadgeTone::Accent}, {QStringLiteral("● 运行中"), Theme::BadgeTone::Ok},
            {QStringLiteral("可更新"), Theme::BadgeTone::Warn}, {QStringLiteral("文件损坏"), Theme::BadgeTone::Danger}};
        for (const auto &[text, tone] : tones) {
            auto *badge = new QLabel(text, page);
            Theme::markBadge(badge, tone);
            badges->addWidget(badge);
        }
        badges->addStretch(1);
        misc->addLayout(badges, 1, 1);
        misc->addWidget(head(QStringLiteral("分段"), page), 2, 0);
        auto *seg = new QWidget(page);
        auto *segLayout = new QHBoxLayout(seg);
        segLayout->setContentsMargins(3, 3, 3, 3);
        segLayout->setSpacing(2);
        QList<QPushButton *> segments;
        for (const QString &text : {QStringLiteral("常态"), QStringLiteral("悬停"), QStringLiteral("按下"),
                                    QStringLiteral("选中"), QStringLiteral("禁用")}) {
            auto *b = new QPushButton(text, seg);
            segments.append(b);
            segLayout->addWidget(b);
        }
        Theme::markSegmented(seg, segments);
        segments[1]->setAttribute(Qt::WA_UnderMouse, true);
        segments[2]->setDown(true);
        segments[3]->setChecked(true);
        segments[4]->setEnabled(false);
        auto *segRow = new QHBoxLayout;
        segRow->addWidget(seg);
        segRow->addStretch(1);
        misc->addLayout(segRow, 2, 1);
        misc->addWidget(head(QStringLiteral("进度"), page), 3, 0);
        auto *bars = new QVBoxLayout;
        bars->setSpacing(10);
        for (const auto &[text, value] : {QPair<QString, int>{QStringLiteral("下载 Fabric 1.21.4 · 128 / 342 个文件    37%"), 37},
                                          QPair<QString, int>{QStringLiteral("正在校验…    不定"), -1},
                                          QPair<QString, int>{QStringLiteral("安装完成    100%"), 100}}) {
            auto *label = new QLabel(text, page);
            bars->addWidget(label);
            auto *bar = new TaskProgressBar(page);
            bar->setFixedHeight(4);
            if (value < 0) bar->setRange(0, 0); else { bar->setRange(0, 100); bar->setValue(value); }
            bars->addWidget(bar);
        }
        misc->addLayout(bars, 3, 1);
        misc->setColumnStretch(1, 1);
        lower->addLayout(misc, 1);
        outer->addLayout(lower);
        outer->addStretch(1);
    }
};

/// 焦点那一列：逐格取真焦点（键盘那一档）后从整窗截那一小块，拼回总图。
/// 设计稿里坐标 / 延迟两页填一份样例结果，让结果面板有东西可看（只摆界面，不联网不读文件）。
inline void fillToolboxSample(ToolboxPage &page, const QString &key) {
    if (key == QStringLiteral("coord")) {
        page.setCoordinates(0, 1024, 72, -384);
        if (auto *button = page.findChild<QPushButton *>(QStringLiteral("coordConvert"))) button->click();
    } else if (key == QStringLiteral("server")) {
        page.setServerAddress(QStringLiteral("play.example.net"));
        ToolboxPage::ServerView view;
        view.ok = true; view.address = QStringLiteral("play.example.net");
        view.motd = QStringLiteral("<span style='color:#55ff55'>示例服务器</span> · 生存 1.21");
        view.version = QStringLiteral("Paper 1.21.4"); view.players = QStringLiteral("7 / 20");
        view.latency = QStringLiteral("26 ms");
        page.setServerView(view);
    }
}

/// #141 的假模型：一直流式吐字、从不收尾，让询问框背后的页面持续在变。
class StreamingAgentClient final : public AgentModelClient {
public:
    using AgentModelClient::AgentModelClient;
    void start(const Agent::ModelRequest &request) override {
        // 只吐一小段、不收尾：页面停在「正在生成…」，对话不会被刷成一长串重复行。
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        QObject::connect(timer, &QTimer::timeout, this, [this, id = request.requestId] {
            emit textDelta(id, QStringLiteral("先看一下最近一次崩溃的日志，确认是哪个模组触发的。\n\n"
                                              "找到原因后，我会先给出修复计划，请你确认后再动手。"));
        });
        timer->start(120);
    }
    void cancel(const QString &) override { qDeleteAll(findChildren<QTimer *>()); }
    void testConnection(const Agent::ModelRequest &) override {}
};

/// r2 智能体页对照（设计稿 r2/png/agent-A-*）：直接往页上灌会话 / 消息 / 状态，不经控制器、不发请求。
/// @p state：chat / empty / noapi / noapi-chat（有对话、API 未配置，#427）/ sys / menu / inst。
inline void seedAgent(AgentPage &page, const QString &state) {
    const QDateTime now = QDateTime::currentDateTime();
    QList<AgentView::SessionMeta> sessions;
    const auto add = [&sessions](const char *id, const QString &title, const QDateTime &at, bool pinned) {
        AgentView::SessionMeta meta;
        meta.id = QString::fromLatin1(id);
        meta.title = title;
        meta.updatedAt = at;
        meta.pinned = pinned;
        sessions.append(meta);
    };
    add("s1", QStringLiteral("光影包开了就闪退"), now.addSecs(-18 * 60), false);
    add("s2", QStringLiteral("1.20.1 Forge 换 Java 21"), now.addDays(-2), true);
    add("s3", QStringLiteral("整合包启动卡在加载界面"), now.addSecs(-2 * 3600), false);
    add("s4", QStringLiteral("服务器连不上：Connection reset by peer"), now.addSecs(-5 * 3600), false);
    add("s5", QStringLiteral("存档备份放哪里比较好"), now.addDays(-3), false);
    add("s6", QStringLiteral("模组冲突排查"), now.addDays(-6), false);
    page.setSessions(sessions);
    const bool noApi = state.startsWith(QStringLiteral("noapi"));
    page.setConfigured(!noApi, noApi ? QStringLiteral("API 未配置") : QString());
    page.setModelLabel(QStringLiteral("deepseek-chat"));
    if (state == QStringLiteral("noapi") || state == QStringLiteral("empty")) {
        page.setCurrentSession(QString());
        page.setInstanceChip(QStringLiteral("机械动力 Create"), false);
        page.showEmptyState(true);
        return;
    }
    page.setCurrentSession(QStringLiteral("s1"));
    page.setInstanceChip(QStringLiteral("机械动力 Create"), true);
    AgentView::Message ask;
    ask.id = QStringLiteral("m1");
    ask.user = true;
    ask.content = QStringLiteral("装了 Iris 和 Complementary 光影，一开光影游戏就闪退，怎么查？");
    AgentView::Message answer;
    answer.id = QStringLiteral("m2");
    answer.content = QStringLiteral(
        "先看最近一次的崩溃报告，它在实例目录的 `crash-reports` 里。常见原因有三个：\n\n"
        "1. **Iris 与 Sodium 版本不配套**：两者要对应同一个 Minecraft 版本；\n"
        "2. **显卡驱动过旧**：光影需要 OpenGL 4.x；\n"
        "3. **内存不足**：光影包至少给 4 GB。\n\n"
        "要我读一下最新的崩溃报告吗？");
    AgentView::Message follow;
    follow.id = QStringLiteral("m3");
    follow.user = true;
    follow.content = QStringLiteral("好，读一下。");
    page.setMessages({ask, answer, follow});
    page.showEmptyState(false);
    if (state == QStringLiteral("sys")) page.showNotice(QStringLiteral("本会话已关联实例：机械动力 Create"));
    else if (state == QStringLiteral("menu")) page.openMoreMenu();
    else if (state == QStringLiteral("inst"))
        page.showInstanceMenu({{QStringLiteral("create"), QStringLiteral("机械动力 Create")},
                               {QStringLiteral("spring"), QStringLiteral("春日生存")},
                               {QStringLiteral("vanilla"), QStringLiteral("原版 1.21.4")}},
                              QStringLiteral("create"));
}

/// #136 批 4：多会话（抽屉可滚）+ 长对话（对话流可滚）+ 长审批卡（> 8 行，无内滚，带展开全文/收起）。
inline void seedAgentBatch4(AgentPage &page, const QString &state) {
    const bool en = qgetenv("WTFML_SHOT_LANG") == "en";
    const auto text = [en](const char *zh, const char *enStr) {
        return QString::fromUtf8(en ? enStr : zh);
    };
    const QDateTime now = QDateTime::currentDateTimeUtc();
    page.closeSessionDrawer(false);
    page.hideApproval();
    QList<AgentView::SessionMeta> sessions;
    for (int i = 0; i < 16; ++i) {
        AgentView::SessionMeta meta;
        meta.id = QStringLiteral("b4-%1").arg(i + 1);
        meta.title = i == 0 ? text("排错会话 #1：模组冲突与日志分析", "Session #1: Mod conflict & log analysis")
                            : text("排错会话 #%1：光影与启动排查", "Session #%1: Shader & launch check").arg(i + 1);
        meta.updatedAt = i < 10 ? now.addSecs(-(i + 1) * 1800) : now.addDays(-(i - 8));
        meta.pinned = (i == 1 || i == 2);
        sessions.append(meta);
    }
    page.setSessions(sessions);
    page.setConfigured(true, text("已连接 · OpenAI 兼容", "Connected · OpenAI-compatible"));
    page.setModelLabel(QStringLiteral("deepseek-chat"));
    page.setCurrentSession(QStringLiteral("b4-1"));
    page.setInstanceChip(text("机械动力 Create", "Create 1.20.1"), true);

    QList<AgentView::Message> messages;
    const int turns = state.startsWith(QStringLiteral("approval")) ? 4 : 7;
    for (int i = 1; i <= turns; ++i) {
        AgentView::Message u;
        u.id = QStringLiteral("b4-u%1").arg(i);
        u.user = true;
        u.content = text("第 %1 轮提问：光影开启后帧率骤降怎么定位？",
                         "Turn %1: How do I diagnose FPS drops after enabling shaders?").arg(i);
        u.status = AgentView::MessageStatus::Complete;
        messages.append(u);

        AgentView::Message a;
        a.id = QStringLiteral("b4-a%1").arg(i);
        a.user = false;
        a.content = text("建议检查 Iris 与 Sodium 版本匹配，并查看 `latest.log` 中的 OpenGL 警告，同时给游戏分配 4~6 GB 内存。",
                         "Check that Iris matches Sodium, inspect OpenGL warnings in `latest.log`, and allocate 4-6 GB RAM.");
        a.status = AgentView::MessageStatus::Complete;
        messages.append(a);
    }
    page.setMessages(messages);
    page.showEmptyState(false);

    if (state.startsWith(QStringLiteral("approval"))) {
        QStringList diff;
        diff << QStringLiteral("--- options.txt (before)")
             << QStringLiteral("+++ options.txt (after)")
             << QStringLiteral("@@ -1,20 +1,20 @@");
        for (int i = 1; i <= 18; ++i) {
            diff << QStringLiteral("- renderOption_%1:false").arg(i)
                 << QStringLiteral("+ renderOption_%1:true").arg(i);
        }
        QJsonObject req{
            {QStringLiteral("approvalId"), QStringLiteral("b4-approval-1")},
            {QStringLiteral("tool"), QStringLiteral("fs.write")},
            {QStringLiteral("displayName"), text("写入配置文件", "Write config file")},
            {QStringLiteral("target"), QStringLiteral("config/sodium-options.json")},
            {QStringLiteral("summary"), text("更新渲染与区块批处理设置（共 18 项变更）",
                                             "Update rendering and chunk batching options (18 changes)")},
            {QStringLiteral("diff"), diff.join(QLatin1Char('\n'))},
            {QStringLiteral("backupHint"), text("写入前自动备份原文件。", "Original file will be backed up before writing.")},
            {QStringLiteral("sessionAllowAvailable"), false},
            {QStringLiteral("egress"),
             QJsonObject{{QStringLiteral("kind"), QStringLiteral("config-file")},
                         {QStringLiteral("reason"), text("逐次确认", "Confirm each write")}}}};
        page.showApproval(req);
        for (int i = 0; i < 4; ++i) QApplication::processEvents();
        if (state == QStringLiteral("approval-expanded")) {
            if (auto *card = page.approvalCard()) {
                if (auto *toggle = card->findChild<QPushButton *>(QStringLiteral("agentApprovalPreviewToggle"))) {
                    toggle->click();
                    for (int i = 0; i < 4; ++i) QApplication::processEvents();
                }
            }
        }
        if (auto *scroll = page.findChild<QScrollArea *>(QStringLiteral("agentMessageScroll"))) {
            for (int i = 0; i < 4; ++i) {
                scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
                QApplication::processEvents();
            }
        }
    } else if (state == QStringLiteral("drawer")) {
        page.openSessionDrawer();
    }
}

inline QImage grabGallery(Gallery &gallery) {
    if (QListWidget *list = gallery.hoverList) {  // 第二行走一遍真的悬停（快捷操作只在悬停时出现）
        const QPoint at = list->visualItemRect(list->item(1)).center();
        QHoverEvent hover(QEvent::HoverMove, at, list->viewport()->mapToGlobal(at), QPoint(-1, -1));
        QApplication::sendEvent(list->viewport(), &hover);
        list->viewport()->repaint();
    }
    QImage image = gallery.grab().toImage();
    QPainter painter(&image);
    const qreal dpr = image.devicePixelRatio();
    for (QWidget *w : std::as_const(gallery.focusCells)) {
        w->setFocus(Qt::TabFocusReason);
        QKeyEvent key(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
        QApplication::sendEvent(w, &key);  // 「键盘在用」那一档只认真按键
        w->setFocus(Qt::TabFocusReason);
        w->setProperty("wtfmlKeyboardFocus", true);
        w->style()->unpolish(w);
        w->style()->polish(w);
        w->update();
        QApplication::processEvents();
        const QRect area = QRect(w->mapTo(&gallery, QPoint(0, 0)), w->size()).adjusted(-4, -4, 4, 4);
        const QImage piece = gallery.grab(area).toImage();
        painter.drawImage(QRectF(QPointF(area.topLeft()), QSizeF(area.size())), piece);
        Q_UNUSED(dpr);
    }
    return image;
}

/// 依次截：三主题主页 1280×800、暗色最小窗口 / 1600×1000、折叠轨、组件总表。
inline void run(QApplication &app, MainWindow &window, const QString &root) {
    struct Shot { QString file; QString theme; QSize size; bool collapsed; int tab = MainWindowUI::homeTabIndex(); QString page = {}; };
    const int manage = MainWindowUI::instancesTabIndex();
    const int download = MainWindowUI::downloadTabIndex();
    const int agent = MainWindowUI::agentTabIndex();
    const int home = MainWindowUI::homeTabIndex();
    static const QList<Shot> shots = [&]() { QList<Shot> r66; QList<Shot> list{
        {QStringLiteral("home-dark.png"), QStringLiteral("dark"), {1280, 800}, false},
        {QStringLiteral("home-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false},
        {QStringLiteral("home-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false},
        {QStringLiteral("home-dark-%1x%2.png").arg(MainWindowPageLayout::kMainWindowMinWidth).arg(MainWindowPageLayout::kMainWindowMinHeight), QStringLiteral("dark"), QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight), false},
        {QStringLiteral("home-dark-1600x1000.png"), QStringLiteral("dark"), {1600, 1000}, false},
        {QStringLiteral("rail-collapsed-dark.png"), QStringLiteral("dark"), {1280, 800}, true},
        {QStringLiteral("manage-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage},
        {QStringLiteral("manage-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, manage},
        {QStringLiteral("manage-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, manage},
        {QStringLiteral("download-dark.png"), QStringLiteral("dark"), {1280, 800}, false, download},
        {QStringLiteral("download-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, download},
        {QStringLiteral("download-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, download},
        // 实例二级页（设计稿 instance-*）：「机械动力 Create」那一份夹具，按页开。
        {QStringLiteral("instance-overview-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("overview")},
        {QStringLiteral("instance-overview-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, manage, QStringLiteral("overview")},
        {QStringLiteral("instance-overview-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, manage, QStringLiteral("overview")},
        {QStringLiteral("instance-launch-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("launch")},
        {QStringLiteral("instance-mods-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("mod")},
        // 智能体页、工具箱（设计稿 agent / toolbox）：页键 toolbox = 目录页，toolbox:<键> = 进那一件工具。
        {QStringLiteral("agent-dark.png"), QStringLiteral("dark"), {1280, 800}, false, agent},
        {QStringLiteral("agent-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, agent},
        {QStringLiteral("agent-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, agent},
        {QStringLiteral("toolbox-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("toolbox")},
        {QStringLiteral("toolbox-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("toolbox")},
        {QStringLiteral("toolbox-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, home, QStringLiteral("toolbox")},
        // 游戏日志窗（独立顶层窗，自绘标题条）：页键 gamelog = 另开一只日志窗、抓它自己。
        {QStringLiteral("gamelog-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("gamelog")},
        {QStringLiteral("gamelog-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("gamelog")},
        {QStringLiteral("gamelog-ocean.png"), QStringLiteral("ocean"), {1280, 800}, false, home, QStringLiteral("gamelog")},
        // 其余独立对话框（ChromeDialog 自绘窄标题条）：页键 dialog:<种类> = 另开一只、抓它自己。
        {QStringLiteral("dialog-report-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("dialog:report")},
        {QStringLiteral("dialog-report-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("dialog:report")},
        {QStringLiteral("dialog-history-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("dialog:history")},
        {QStringLiteral("dialog-history-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("dialog:history")},
        {QStringLiteral("dialog-schematic-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("dialog:schematic")},
        {QStringLiteral("dialog-schematic-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("dialog:schematic")},
        {QStringLiteral("toolbox-download-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("toolbox:download")},
        {QStringLiteral("wizard-step1-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("wizard:0")},
        {QStringLiteral("wizard-step2-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("wizard:1")},
        {QStringLiteral("wizard-step3-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("wizard:2")},
        {QStringLiteral("wizard-step4-dark.png"), QStringLiteral("dark"), {1280, 800}, false, manage, QStringLiteral("wizard:3")},
        {QStringLiteral("dialog-modreview-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("dialog:modreview")},
        {QStringLiteral("dialog-startup-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("dialog:startup")},
        {QStringLiteral("toolbox-page-dark.png"), QStringLiteral("dark"), {1280, 800}, false, home, QStringLiteral("toolbox:anvil")},
        {QStringLiteral("toolbox-page-emerald.png"), QStringLiteral("emerald"), {1280, 800}, false, home, QStringLiteral("toolbox:anvil")},
    };
        // 精修轮逐页自检：启动设置三主题、工具箱其余九页三主题。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("ocean")})
            list.append({QStringLiteral("instance-launch-%1.png").arg(theme), theme, {1280, 800}, false, manage, QStringLiteral("launch")});
        for (const char *key : {"anvil", "text", "coord", "server", "beacon", "brewing", "banner", "trim", "download"})
            for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
                list.append({QStringLiteral("tool-%1-%2.png").arg(QLatin1String(key), theme), theme, {1280, 800}, false, home,
                             QStringLiteral("toolbox:") + QLatin1String(key)});
        // 窗口最外沿样张：真屏抓（带 DWM 圆角与窗外一圈桌面），860 宽让竖屏上四条边都在屏内；WTFML_WINDOW_EDGE=0 再跑一遍出系统默认边对照。
        list.append({QStringLiteral("edge-home-dark.png"), QStringLiteral("dark"), {860, 640}, false, home, QStringLiteral("edge")});
        list.append({QStringLiteral("edge-home-light.png"), QStringLiteral("emerald"), {860, 640}, false, home, QStringLiteral("edge")});
        list.append({QStringLiteral("edge-manage-dark.png"), QStringLiteral("dark"), {860, 640}, false, manage, QStringLiteral("edge")});
        list.append({QStringLiteral("edge-max-dark.png"), QStringLiteral("dark"), {860, 640}, false, home, QStringLiteral("edge:max")});
        list.append({QStringLiteral("edge-home-ocean.png"), QStringLiteral("ocean"), {860, 640}, false, home, QStringLiteral("edge")});
        // 最大化 → 还原 → 拖到屏幕另一处再抓（几何账目在还原后最容易差几像素）。
        list.append({QStringLiteral("edge-restore-dark.png"), QStringLiteral("dark"), {860, 640}, false, home, QStringLiteral("edge:restore")});
        list.append({QStringLiteral("edge-restore-emerald.png"), QStringLiteral("emerald"), {860, 640}, false, home, QStringLiteral("edge:restore")});
        // 主页右上账号胶囊：账号弹层打开的样子（收起的样子看 home-*.png 右上角）。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
            list.append({QStringLiteral("account-menu-%1.png").arg(theme), theme, {1000, 700}, false, home, QStringLiteral("account")});
        // r2 主页方案 A 对照（设计稿 r2/png/home-A-* / home-A-switch-* / home-empty-* / home-acct-rail-*）：
        // 有实例、实例切换弹层打开、没有实例、账号弹层打开（锚点现在是主页右上那颗胶囊）× 暗 / 冰川碧湖 × 两档尺寸。
        for (const char *state : {"home-A", "home-A-switch", "home-empty", "home-acct-rail"})
            for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald")})
                for (const QSize size : {QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight), QSize(1280, 800)})
                    list.append({QStringLiteral("r2-%1-%2-%3x%4.png").arg(QLatin1String(state), theme).arg(size.width()).arg(size.height()),
                                 theme, size, false, home, QStringLiteral("r2:") + QLatin1String(state)});
        // r2 智能体页方案 A 对照（设计稿 r2/png/agent-A-*）：对话、空、未配置 API、系统提示、⋯ 菜单、实例下拉。
        for (const char *state : {"chat", "empty", "noapi", "noapi-chat", "sys", "menu", "inst"})
            for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald")})
                for (const QSize size : {QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight), QSize(1280, 800)})
                    list.append({QStringLiteral("r2-agent-%1-%2-%3x%4.png").arg(QLatin1String(state), theme).arg(size.width()).arg(size.height()),
                                 theme, size, false, agent, QStringLiteral("r2:agent-") + QLatin1String(state)});
        // r66 账号胶囊回主页右上：已登录 / 已登录弹层开 / 未登录 / 未登录弹层开 × 三主题 × 两档尺寸。
        // 未登录那两组排在**整张单子最后**（WTFML_DESIGN_SHOT_FILTER=r66- 只出这一组）：头一张会真的
        // 点弹层里的「退出登录」，之后的样张都是未登录。
        for (const char *state : {"in", "in-open", "out", "out-open"})
            for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
                for (const QSize size : {QSize(1280, 800), QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight)})
                    r66.append({QStringLiteral("r66-%1-%2-%3x%4.png").arg(QLatin1String(state), theme).arg(size.width()).arg(size.height()),
                                theme, size, false, home, QStringLiteral("r66:") + QLatin1String(state)});
        // r68 主页风景 ↔ 磨砂淡变：主页 → 出主页中途 → 设置 → 回主页中途 → 主页 × 四主题 × 两档尺寸
        // （FILTER=r68-）。中途帧 = 淡变停在一半（kHeroFadeMs / 2）的那一刻。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean"), QStringLiteral("system")})
            for (const QSize size : {QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight), QSize(1280, 800)})
                for (const auto &[step, tab] : {std::pair{"1-home", home}, std::pair{"2-out-mid", home},
                                                std::pair{"3-settings", MainWindowUI::settingsTabIndex()},
                                                std::pair{"4-in-mid", MainWindowUI::settingsTabIndex()}, std::pair{"5-home-back", home}})
                    list.append({QStringLiteral("r68-%1-%2x%3-%4.png").arg(theme).arg(size.width()).arg(size.height()).arg(QLatin1String(step)),
                                 theme, size, false, tab, QStringLiteral("r68:") + QLatin1String(step)});
        // #337 下拉框改版：设置页「分配方式」收起 / 展开（当前项「手动分配」+ 指着另一项「自动分配」）
        // × 三主题，960×620 和改版前那张对得上（FILTER=i337- 只出这一组）。
        for (const char *state : {"closed", "open"})
            for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
                list.append({QStringLiteral("i337-combo-%1-%2-960x620.png").arg(QLatin1String(state), theme), theme, {960, 620},
                             false, MainWindowUI::settingsTabIndex(), QStringLiteral("i337:") + QLatin1String(state)});
        // #166 任务中心筛选下拉展开：四项都整段显示、不切字（FILTER=i337- 一起出）。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
            list.append({QStringLiteral("i337-task-filter-open-%1-960x620.png").arg(theme), theme, {960, 620}, false, home,
                         QStringLiteral("i166:open")});
        // 设置页三主题（去硬描边那轮逐页自检用）。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
            list.append({QStringLiteral("settings-%1.png").arg(theme), theme, {1280, 800}, false, MainWindowUI::settingsTabIndex()});
        // r2 字阶 / 手写体收窄对照：五页 × 暗 / 青瓷 × 1280×800（WTFML_DESIGN_SHOT_FILTER=type- 只出这一组）。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald")})
            for (const auto &[page, tab] : {std::pair{"home", home}, std::pair{"settings", MainWindowUI::settingsTabIndex()},
                                            std::pair{"agent", agent}, std::pair{"manage", manage}, std::pair{"download", download}})
                list.append({QStringLiteral("type-%1-%2-1280x800.png").arg(QLatin1String(page), theme), theme, {1280, 800}, false, tab});
        // r2 收尾对照（去竖条 / 去小箭头 / 工具箱字阶）：六页 + 下载树展开 + 实例设置导航 × 暗 / 青瓷（FILTER=final-）。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald")}) {
            for (const auto &[page, tab] : {std::pair{"home", home}, std::pair{"manage", manage}, std::pair{"download", download},
                                            std::pair{"settings", MainWindowUI::settingsTabIndex()}, std::pair{"agent", agent}})
                list.append({QStringLiteral("final-%1-%2-1280x800.png").arg(QLatin1String(page), theme), theme, {1280, 800}, false, tab});
            list.append({QStringLiteral("final-download-expanded-%1-1280x800.png").arg(theme), theme, {1280, 800}, false, download,
                         QStringLiteral("final:expand")});
            list.append({QStringLiteral("final-toolbox-%1-1280x800.png").arg(theme), theme, {1280, 800}, false, home, QStringLiteral("toolbox:server")});
            list.append({QStringLiteral("final-toolbox-text-%1-1280x800.png").arg(theme), theme, {1280, 800}, false, home, QStringLiteral("toolbox:text")});
            list.append({QStringLiteral("final-instance-launch-%1-1280x800.png").arg(theme), theme, {1280, 800}, false, manage, QStringLiteral("launch")});
        }
        // 批量操作（#54）：结构 / 存档页多选之后的样子，最小窗口与拉宽两档。
        for (const char *page : {"structure", "save"})
            for (const QSize &size : {QSize(900, 590), QSize(1400, 800)})
                list.append({QStringLiteral("batch-%1-multi-dark-%2x%3.png").arg(QLatin1String(page)).arg(size.width()).arg(size.height()),
                             QStringLiteral("dark"), size, false, manage, QStringLiteral("multi:%1").arg(QLatin1String(page))});
        // 服务器地址（#68）：默认原文 / 打开「隐藏服务器地址」 / 右键菜单，浅色（青瓷）与深色各一张。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const char *kind : {"plain", "hidden", "menu"})
                list.append({QStringLiteral("server-address-%1-%2-1280x800.png").arg(QLatin1String(kind), theme), theme, {1280, 800}, false, manage,
                             QStringLiteral("srv:") + QLatin1String(kind)});
        // #144 / #136（FILTER=i144-）：实例概览拉到底（删除实例行）浅深各一、深色打开后切浅色看次要字色、删除确认框，960×620。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            list.append({QStringLiteral("i144-bottom-%1.png").arg(theme), theme, {960, 620}, false, manage, QStringLiteral("i144:bottom")});
        list.append({QStringLiteral("i144-lines-dark-to-emerald.png"), QStringLiteral("dark"), {960, 620}, false, manage, QStringLiteral("i144:lines")});
        list.append({QStringLiteral("i144-confirm-emerald.png"), QStringLiteral("emerald"), {960, 620}, false, manage, QStringLiteral("i144:confirm")});
        // #136 批 3（FILTER=i136-）：模组页未选 / 已选、资源包启用与顺序、配置编辑器 / 大纲浮层，960×620。
        // 英文那张另起一趟带 WTFML_SHOT_LANG=en。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const char *state : {"mod", "mod-sel", "pack", "cfg", "cfg-outline"})
                list.append({QStringLiteral("i136-%1-%2-960x620.png").arg(QLatin1String(state), theme), theme, {960, 620}, false, manage,
                             QStringLiteral("i136:") + QLatin1String(state)});
        // 第 58 步（FILTER=i58-）：实例设置子页统一骨架前后对照。每页 960×620 与 1280×800 各一张；
        // 列表页另在 960×620 拍「选中三项」和「空列表」。空列表那张排在前面：它会清掉那一页的夹具文件。
        {
            const QStringList listPages{QStringLiteral("mod"), QStringLiteral("resourcepack"), QStringLiteral("datapack"),
                                        QStringLiteral("shader"), QStringLiteral("save"), QStringLiteral("schematic"),
                                        QStringLiteral("config"), QStringLiteral("screenshots"), QStringLiteral("replay"),
                                        QStringLiteral("structure"), QStringLiteral("logs"), QStringLiteral("crash")};
            const QStringList otherPages{QStringLiteral("server"), QStringLiteral("diagnosis"), QStringLiteral("operationsmenu"),
                                         QStringLiteral("migration"), QStringLiteral("upgrade"), QStringLiteral("worldbackup")};
            const auto add = [&list, &manage](const QString &page, const QString &state, const QSize &size) {
                const QString suffix = state == QStringLiteral("full") ? QString() : QLatin1Char('-') + state;
                list.append({QStringLiteral("i58-%1%2-%3x%4.png").arg(page, suffix).arg(size.width()).arg(size.height()),
                             QStringLiteral("dark"), size, false, manage, QStringLiteral("i58:%1:%2").arg(page, state)});
            };
            for (const QSize &size : {QSize(960, 620), QSize(1280, 800)}) {
                for (const QString &page : listPages + QStringList{QStringLiteral("server")}) add(page, QStringLiteral("empty"), size);
                for (const QString &page : listPages + otherPages) add(page, QStringLiteral("full"), size);
                for (const QString &page : listPages + QStringList{QStringLiteral("server")}) add(page, QStringLiteral("sel"), size);
                // 服务器单选一台（「加入」「编辑」可用）；截图等缩略图全部回来（「full」那张是刚进页的占位块）。
                add(QStringLiteral("server"), QStringLiteral("one"), size);
                add(QStringLiteral("screenshots"), QStringLiteral("thumbs"), size);
            }
        }
        // #136 批 4（FILTER=i136-agent-）：智能体页抽屉关 / 抽屉开 / 长审批卡收起 / 长审批卡展开 × 浅深 × 960×620 与 1280×800。
        for (const QSize &size : {QSize(960, 620), QSize(1280, 800)})
            for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
                for (const char *state : {"closed", "drawer", "approval-collapsed", "approval-expanded"})
                    list.append({QStringLiteral("i136-agent-%1-%2-%3x%4.png")
                                     .arg(QLatin1String(state), theme)
                                     .arg(size.width())
                                     .arg(size.height()),
                                 theme, size, false, agent,
                                 QStringLiteral("i136a:") + QLatin1String(state)});
        // #143（FILTER=i143-）：模组页选中「可更新」并全选 / 同一页全部更新成功后，浅色。
        for (const char *state : {"before", "after"})
            list.append({QStringLiteral("i143-%1-960x620.png").arg(QLatin1String(state)), QStringLiteral("emerald"), {960, 620}, false, manage,
                         QStringLiteral("i143:") + QLatin1String(state)});
        // #183（FILTER=i183-）：模组页全部启用 → 禁用一个：胶囊宽度过渡中（透明着变宽）/ 淡入中 / 终态，浅色。
        for (const char *state : {"width", "fade", "end"})
            list.append({QStringLiteral("i183-%1-960x620.png").arg(QLatin1String(state)), QStringLiteral("emerald"), {960, 620}, false, manage,
                         QStringLiteral("i183:") + QLatin1String(state)});
        // #187（FILTER=i187-）：资源详情页，版本显示名以换行开头的两组单行，标题完整、不被第二行压住。
        list.append({QStringLiteral("i187-detail-960x620.png"), QStringLiteral("emerald"), {960, 620}, false, download,
                     QStringLiteral("i187:detail")});
        // #188（FILTER=i188-）：下载页模组搜索结果，图标未到（占位块）/ 已到（第五条取不到换默认图标），文字不动。
        for (const char *state : {"pending", "loaded"})
            list.append({QStringLiteral("i188-%1-960x620.png").arg(QLatin1String(state)), QStringLiteral("emerald"), {960, 620}, false,
                         download, QStringLiteral("i188:") + QLatin1String(state)});
        // #184（FILTER=i184-）：微软登录卡片 等待态 / 已复制态 / 失败态 × 浅色 / 深色，主页上，960×620。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const char *state : {"wait", "copied", "failed"})
                list.append({QStringLiteral("i184-%1-%2-960x620.png").arg(QLatin1String(state), theme), theme, {960, 620}, false,
                             home, QStringLiteral("i184:") + QLatin1String(state)});
        // 左栏选中项「模组」的字色（旧版主题色，见下面 i143: 那一支），浅色 / 深色。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            list.append({QStringLiteral("i143-nav-mods-%1-960x620.png").arg(theme), theme, {960, 620}, false, manage,
                         QStringLiteral("i143:nav-mods")});
        // #136 收尾（FILTER=i136-tab-）：管理 / 下载 / 设置三个主标签页的左右边距与右缘，960×620。
        for (const auto &[page, tab] : {std::pair{"manage", manage}, std::pair{"download", download},
                                        std::pair{"settings", MainWindowUI::settingsTabIndex()}})
            list.append({QStringLiteral("i136-tab-%1-emerald-960x620.png").arg(QLatin1String(page)), QStringLiteral("emerald"),
                         {960, 620}, false, tab});
        // 下载安装页的加载器树行右缘（同一个 FILTER=i136-）。
        list.append({QStringLiteral("i136-install-emerald-960x620.png"), QStringLiteral("emerald"), {960, 620}, false, download,
                     QStringLiteral("i136p:install")});
        // #194（FILTER=i194-）：主页实例切换弹层，当前实例短名 / 长名各一张，弹层应同宽。
        for (const char *name : {"short", "long"})
            list.append({QStringLiteral("i194-home-picker-%1-emerald-960x620.png").arg(QLatin1String(name)), QStringLiteral("emerald"),
                         {960, 620}, false, home, QStringLiteral("i194:") + QLatin1String(name)});
        // #197（FILTER=i197-）：按钮行放不下换排——补齐框六颗、预设「未保存的修改」四颗（危险统一宽）。
        // 英文另起一趟带 WTFML_SHOT_LANG=en。
        for (const char *box : {"repair", "repair-empty", "preset"})
            list.append({QStringLiteral("i197-%1-emerald-960x620.png").arg(QLatin1String(box)), QStringLiteral("emerald"),
                         {960, 620}, false, home, QStringLiteral("i197:") + QLatin1String(box)});
        // #141（FILTER=i141-）：崩溃 → 询问智能体 → Auto-safe 询问框，框背后智能体还在流式输出。
        list.append({QStringLiteral("i141-autosafe-ask-emerald-960x620.png"), QStringLiteral("emerald"), {960, 620}, false, home,
                     QStringLiteral("i141")});
        // #149（FILTER=i149-）：覆盖页之上打开任务中心、进入详情并点击执行步骤后任务中心保持打开。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            list.append({QStringLiteral("i149-task-center-step-click-%1-960x620.png").arg(theme), theme, {960, 620}, false, manage,
                         QStringLiteral("i149:step-click")});
        // #150（FILTER=i150-）：整合包安装完成弹窗点「查看实例」后跳转到新装实例的实例概览页。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            list.append({QStringLiteral("i150-view-instance-overview-%1-1280x800.png").arg(theme), theme, {1280, 800}, false, download,
                         QStringLiteral("i150:view-instance")});
        // #168（FILTER=i168-）：安装页点「安装」→ 退回版本列表、底部居中「已开始安装」提示 × 三主题 × 两档尺寸。
        for (const QString &theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
            for (const QSize size : {QSize(960, 620), QSize(1280, 800)})
                list.append({QStringLiteral("i168-install-started-%1-%2x%3.png").arg(theme).arg(size.width()).arg(size.height()),
                             theme, size, false, download, QStringLiteral("i168:install")});
        // #178（FILTER=i178-）：默认窗口、分栏模式，右栏详情里有 64 位哈希文件名、取消受阻说明、百分比
        // 和带长说明的运行中步骤 —— 看右侧整列不被裁、百分比露全、竖滑条不压行。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            list.append({QStringLiteral("i178-task-detail-long-name-%1-1024x620.png").arg(theme), theme, {1024, 620}, false, home,
                         QStringLiteral("i178:detail")});
        // #167（FILTER=i167-）：安装页「Fabric API」那一行：未选 Fabric / 选中 Fabric 带默认版 / 点了 × 不安装，浅色与深色。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const QString &state : {QStringLiteral("none"), QStringLiteral("api"), QStringLiteral("declined")})
                list.append({QStringLiteral("i167-fabric-api-%1-%2-960x620.png").arg(state, theme), theme, {960, 620}, false,
                             download, QStringLiteral("i167:") + state});
        // #167 第二批（FILTER=i167-server-）：新建服务端页 Fabric 档的「Fabric API」那一格：默认版 / 选了「不安装」。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const QString &state : {QStringLiteral("api"), QStringLiteral("declined")})
                list.append({QStringLiteral("i167-server-fabric-api-%1-%2-960x620.png").arg(state, theme), theme, {960, 620},
                             false, download, QStringLiteral("i167-server:") + state});
        // #167 第三批（FILTER=i167-upgrade-）：实例更新向导「模组检查」那一步最上面的「Fabric API」：
        // 列表到了（默认安装）/ 取不到（只剩不安装）。向导窗按 960x620 摆。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const QString &state : {QStringLiteral("api"), QStringLiteral("failed")})
                list.append({QStringLiteral("i167-upgrade-%1-%2-960x620.png").arg(state, theme), theme, {960, 620},
                             false, manage, QStringLiteral("i167-upgrade:") + state});
        // #167 第三批返工（FILTER=i167-upgrade-page-）：新版升级页目标栏「加载器版本」下面那一格「Fabric API」：
        // 默认最新正式版 / 选了「不安装」。
        for (const QString &theme : {QStringLiteral("emerald"), QStringLiteral("dark")})
            for (const QString &state : {QStringLiteral("api"), QStringLiteral("declined")})
                list.append({QStringLiteral("i167-upgrade-page-%1-%2-960x620.png").arg(state, theme), theme, {960, 620},
                             false, manage, QStringLiteral("i167-upgrade-page:") + state});
        // 只出名字含这段字的几张（逐页精修时不必每次跑满 56 张）。
        const QString only = qEnvironmentVariable("WTFML_DESIGN_SHOT_FILTER");
        if (!only.isEmpty()) {
            const auto skipped = [&only](const Shot &shot) { return !shot.file.contains(only); };
            list.removeIf(skipped);
            r66.removeIf(skipped);
        }
        list += r66;  // 未登录那组会真的退出登录：放最后
        return list;
    }();
    static int index = 0;
    static QJsonArray report;
    static std::function<void()> step;
    step = [&app, &window, root]() {
        if (index >= shots.size()) {
            Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
            Theme::apply(app);
            auto *gallery = new Gallery;
            gallery->resize(1280, 1100);
            gallery->show();
            gallery->activateWindow();
            QTimer::singleShot(300, gallery, [gallery]() {
                gallery->resize(1280, 1100);
                // 全局 QSS polish 会把 setFixedHeight 钉的最小高度改回去（输入框 23、胶囊 25），这里按钉的那一档再钉一次。
                for (QWidget *w : gallery->findChildren<QWidget *>())
                    if (w->maximumHeight() < QWIDGETSIZE_MAX && w->minimumHeight() < w->maximumHeight())
                        w->setMinimumHeight(w->maximumHeight());
            });
            QTimer::singleShot(900, gallery, [&app, gallery, root]() {
                const bool saved = grabGallery(*gallery).save(root + QStringLiteral("/components-dark-1280x1100.png"));
                QJsonArray cells;
                for (QWidget *w : std::as_const(gallery->focusCells))
                    cells.append(QStringLiteral("%1 %2x%3 min%4 max%5").arg(QString::fromLatin1(w->metaObject()->className()))
                                     .arg(w->width()).arg(w->height()).arg(w->minimumHeight()).arg(w->maximumHeight()));
                report.append(QJsonObject{{"cells", cells}});
                report.append(QJsonObject{{"file", "components-dark-1280x1100.png"}, {"saved", saved},
                                          {"width", gallery->width()}, {"height", gallery->height()}});
                QFile out(root + QStringLiteral("/design-shots.json"));
                const bool ok = out.open(QIODevice::WriteOnly) &&
                                out.write(QJsonDocument(QJsonObject{{"devicePixelRatio", gallery->devicePixelRatioF()},
                                                                    {"shots", report}}).toJson()) > 0;
                app.exit(ok && saved ? 0 : 1);
            });
            return;
        }
        const Shot shot = shots.at(index++);
        GlassPopover::closeAllIn(&window);  // 上一张开着的弹层（再点一次锚点就成了"收起"）
        // r68 中途帧把风景淡变停在了半路：这一张起手先把它走完（落到终值、撤掉「正在淡」标记）。
        if (auto *fade = window.findChild<QVariantAnimation *>(QStringLiteral("glassHeroFade"));
            fade != nullptr && fade->state() != QAbstractAnimation::Stopped)
            fade->setCurrentTime(fade->duration());
        Theme::setSpec(Theme::presetSpec(shot.theme));
        Theme::apply(app);
        window.showNormal();
        window.resize(shot.size);
        window.ui()->getTabWidget()->setCurrentIndex(shot.tab);
        if (auto *bar = window.findChild<TitleBar *>()) bar->setCollapsed(shot.collapsed);
        const bool emptyHome = shot.page == QStringLiteral("r2:home-empty");
        seedHome(window, emptyHome);
        // 竖屏 / 小屏上 Windows 首次会把超出屏宽的窗口夹回屏宽，排完版再要一次尺寸。
        QTimer::singleShot(300, &window, [&window, shot]() { window.resize(shot.size); });
        // 启动后头一张时主窗口自己还会刷一次主页（在线版本列表回来后按隔离目录里的空实例重排），
        // 抓图前再灌一次夹具，再让布局走一拍。
        QTimer::singleShot(700, &window, [&window, emptyHome]() { seedHome(window, emptyHome); });
        QTimer::singleShot(850, &window, [&window, shot]() {
            if (shot.page.startsWith(QStringLiteral("edge"))) {
                // 整窗（连窗外一圈）都得在屏上：竖屏 / 小屏上 1280 宽会伸出屏外。
                if (shot.page == QStringLiteral("edge:max")) window.showMaximized();
                else if (shot.page == QStringLiteral("edge:restore")) {
                    window.showMaximized();
                    QTimer::singleShot(300, &window, [&window] {
                        window.showNormal();
                        window.move(window.screen()->availableGeometry().topLeft() + QPoint(33, 417));
                    });
                } else window.move(window.screen()->availableGeometry().topLeft() + QPoint(60, 60));
                window.raise();
                window.activateWindow();
            } else if (shot.page == QStringLiteral("gamelog")) {
                auto *log = new GameLogWindow(QStringLiteral("春日生存"), nullptr);
                log->setObjectName(QStringLiteral("designShotGameLog"));
                log->appendText(QStringLiteral(
                    "[12:00:01] [main/INFO]: Loading Minecraft 1.21.4 with Fabric Loader 0.16.9\n"
                    "[12:00:02] [main/INFO]: Loading 42 mods\n"
                    "[12:00:03] [main/WARN]: Mod sodium uses a deprecated mixin config\n"
                    "[12:00:05] [Render thread/INFO]: Backend library: LWJGL version 3.3.3\n"
                    "[12:00:07] [Render thread/ERROR]: Failed to load texture minecraft:textures/misc/unknown.png\n"
                    "[12:00:09] [Server thread/INFO]: Preparing spawn area: 84%\n"));
                log->resize(960, 600);
                log->show();
            } else if (shot.page.startsWith(QStringLiteral("dialog:"))) {
                const QString kind = shot.page.section(QLatin1Char(':'), 1);
                QDialog *dialog = nullptr;
                if (kind == QStringLiteral("report")) {
                    auto *report = new UpgradeReportDialog(nullptr);
                    UpgradeReport::Row sodium{QStringLiteral("Sodium"), QStringLiteral("目标版本没有对应构建"),
                                              UpgradeReport::Bucket::Failed, true};
                    UpgradeReport::Row iris{QStringLiteral("Iris Shaders"), QStringLiteral("只找到测试版"),
                                            UpgradeReport::Bucket::Unknown, false};
                    report->setRows({sodium, iris});
                    dialog = report;
                } else if (kind == QStringLiteral("history")) {
                    dialog = new UpgradeHistoryDialog(nullptr);
                } else if (kind == QStringLiteral("modreview")) {
                    Presets::ModInstallPlan plan;
                    Presets::ModInstallRow sodium;
                    sodium.key = QStringLiteral("modrinth:sodium");
                    sodium.title = QStringLiteral("Sodium");
                    sodium.status = Presets::ModInstallStatus::Download;
                    sodium.version.id = QStringLiteral("abc123");
                    sodium.version.versionNumber = QStringLiteral("0.6.0");
                    sodium.file.filename = QStringLiteral("sodium-fabric-0.6.0.jar");
                    sodium.file.size = 1200000;
                    Presets::ModInstallRow iris = sodium;
                    iris.key = QStringLiteral("modrinth:iris");
                    iris.title = QStringLiteral("Iris Shaders");
                    iris.status = Presets::ModInstallStatus::Unknown;
                    iris.file = {};
                    iris.version = {};
                    plan.rows = {sodium, iris};
                    plan.download = 1;
                    plan.unknown = 1;
                    dialog = new PresetModReview(plan, nullptr);
                } else if (kind == QStringLiteral("startup")) {
                    // 照 main.cpp 那扇「启动器已在运行或目录不可用」搭一扇；提示卡下一拍再摆（它是阻塞的），
                    // 抓完图窗一关就把它收掉，嵌套循环随即退出，后面的截图照常走。
                    auto *host = new ChromeDialog(nullptr);
                    host->setWindowTitle(QStringLiteral("启动器已在运行或目录不可用"));
                    host->resize(OverlayHost::promptWidth() + 80, 320 + ChromeDialog::stripHeight());
                    auto *overlay = new OverlayHost(host->body(), host->body());
                    QObject::connect(host, &QDialog::finished, overlay, [overlay] { overlay->dismiss(); });
                    QTimer::singleShot(0, overlay, [overlay] {
                        InlineMessage::information(overlay, QStringLiteral("启动器已在运行或目录不可用"),
                                                   QStringLiteral("另一个启动器正在使用这个游戏目录。"));
                    });
                    dialog = host;
                } else {
                    dialog = new SchematicInfoDialog(QStringLiteral("C:/不存在/城堡.litematic"), nullptr);
                }
                dialog->setObjectName(QStringLiteral("designShotGameLog"));
                dialog->show();
            } else if (shot.page.startsWith(QStringLiteral("wizard:")) || shot.page.startsWith(QStringLiteral("i167-upgrade:"))
                       || shot.page.startsWith(QStringLiteral("i167-upgrade-page:"))) {
                // 实例更新向导（兜底那扇独立窗）：开「机械动力 Create」的「版本升级」页，拿页里那只真向导翻到第 n 步。
                // 翻页、显示放到下面抓图那一拍里同步做（见那边）。
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                                          Q_ARG(QString, QStringLiteral("upgrade")));
            } else if (shot.page.startsWith(QStringLiteral("toolbox"))) {
                if (auto *open = window.findChild<QAbstractButton *>(MainWindowUI::toolboxButtonName())) open->click();
                const QString key = shot.page.section(QLatin1Char(':'), 1);
                bool ok = false;
                const ToolboxPage::Tool tool = ToolboxPage::toolFromKey(key, &ok);
                if (ok) {
                    if (auto *button = window.findChild<QPushButton *>(ToolboxPage::toolCellName(tool))) button->click();
                    if (auto *page = window.findChild<ToolboxPage *>()) fillToolboxSample(*page, key);
                }
            } else if (shot.page == QStringLiteral("r2:home-A-switch")) {
                if (auto *picker = window.findChild<QAbstractButton *>(MainWindowUI::homeCurrentPickerName())) picker->click();
            } else if (shot.page.startsWith(QStringLiteral("i197:"))) {
                // #197：照 ImportController::repairFromReport / PresetControllerEditor 的按钮表摆一个提示框（不走真流程）。
                const auto t = [](const char *context, const char *text) { return QCoreApplication::translate(context, text); };
                QWidget *host = window.ui()->overlay()->openPrompt(false);
                InlineMessageBox *box = nullptr;
                if (shot.page == QStringLiteral("i197:repair")) {
                    box = new InlineMessageBox(MessageKind::Information, t("ImportController", "补齐：%1").arg(QStringLiteral("All the Mods 9")),
                        t("ImportController", "选择缺项，再选择已下载的本地文件。校验通过后放入对应位置，不覆盖已有文件。\n补齐后点击「完成安装」：重新核对核心、加载器及覆盖文件。旧安装没有安装凭据时仍需原包。"),
                        {t("ImportController", "选择文件"), t("ImportController", "批量匹配"), t("ImportController", "文件网页"),
                         t("ImportController", "重新校验"), t("ImportController", "完成安装"), t("ImportController", "关闭")}, 5, -1, host);
                    box->setList({QStringLiteral("Create (create-1.20.1-0.5.1.f.jar)"), QStringLiteral("JEI (jei-1.20.1-forge-15.3.0.4.jar)"),
                                  QStringLiteral("Jade (jade-11.8.0.jar)")}, 0);
                } else if (shot.page == QStringLiteral("i197:repair-empty")) {
                    box = new InlineMessageBox(MessageKind::Information, t("ImportController", "补齐：%1").arg(QStringLiteral("All the Mods 9")),
                        t("ImportController", "没有需要补齐的文件，但安装尚未完成。") + QLatin1Char('\n') +
                            t("ImportController", "原因：%1").arg(QStringLiteral("资源索引 17 核心校验失败")) + QLatin1Char('\n') +
                            t("ImportController", "可先点击「完成安装」重新核对；如仍失败，请使用原整合包重新导入，实例名称仍填「%1」。已下载并通过校验的文件不会重复下载。")
                                .arg(QStringLiteral("atm9")),
                        {t("ImportController", "完成安装"), t("ImportController", "关闭")}, 0, -1, host);
                } else {
                    const QStringList buttons{t("PresetController", "保存为草稿"), t("PresetController", "保存为预设"),
                                              t("PresetController", "不保存"), t("PresetController", "取消")};
                    box = new InlineMessageBox(MessageKind::Question, t("PresetController", "未保存的修改"),
                                               t("PresetController", "当前修改的处理方式"), buttons, 3, 3, host);
                }
                box->setParent(host, Qt::Widget);  // 照 MicrosoftLoginPrompt：先摘掉窗口身份再塞进提示卡
                host->layout()->addWidget(box);
                box->setVisible(true);
            } else if (shot.page.startsWith(QStringLiteral("i194:"))) {
                // #194：当前实例为短名 / 长名时各开一次实例切换弹层，两张弹层同宽，长名那块收省略号不露出。
                auto items = fixtureItems();
                MainWindowUI::HomeQuickItem longItem = items.last();
                longItem.key = QStringLiteral("atm10");
                longItem.name = QStringLiteral("All the Mods 10 - ATM10-2-1.21.1-NeoForge");
                longItem.detail = QStringLiteral("Minecraft 1.21.1 / NeoForge 21.1.77\n上次启动：今天");
                longItem.current = longItem.favorite = false;
                items.append(longItem);
                const bool useLong = shot.page == QStringLiteral("i194:long");
                for (auto &item : items) item.current = item.key == (useLong ? longItem.key : items.first().key);
                window.ui()->setHomeQuickRows({useLong ? items.last() : items.first()}, {}, items);
                QList<MainWindowUI::HomePickerInstance> rows;
                for (int i = 0; i < items.size(); ++i) {
                    MainWindowUI::HomePickerInstance row;
                    row.id = items.at(i).key;
                    row.title = items.at(i).name;
                    row.subtitle = items.at(i).detail.section(QLatin1Char('\n'), 0, 0).section(QStringLiteral(" / "), 0, 0);
                    row.current = items.at(i).current;
                    row.recent = true;
                    row.recentRank = i;
                    rows.append(row);
                }
                // 排版走一拍，锚点那块按新名字定宽之后再开。
                QTimer::singleShot(50, &window, [&window, rows]() { window.ui()->openHomeInstancePicker({}, rows, {}, {}); });
            } else if (shot.page == QStringLiteral("r2:home-acct-rail")) {
                window.ui()->getAccountSkinButton()->click();
            } else if (shot.page.startsWith(QStringLiteral("r2:agent-"))) {
                if (auto *page = window.findChild<AgentPage *>()) seedAgent(*page, shot.page.section(QLatin1Char('-'), 1));
            } else if (shot.page.startsWith(QStringLiteral("r2:"))) {
            } else if (shot.page == QStringLiteral("i136p:install")) {
                window.ui()->getGameStack()->setCurrentIndex(MainWindowUI::downloadGameInstallIndex());
            } else if (shot.page == QStringLiteral("i168:install")) {
                // 走真路径：开安装页 → 点「安装」。提示在点击当下写好、任务下一拍才派发，
                // 紧接着把下载器标成忙，任务停在队列里，一个字节都不下。
                QMetaObject::invokeMethod(&window, "openInstallPage", Q_ARG(QString, QStringLiteral("1.21.4")));
                window.ui()->getInstallNameEdit()->setText(QStringLiteral("新手生存"));
                window.ui()->getInstallButton()->click();
                window.seedDownloadInFlightForTest(true);
            } else if (shot.page.startsWith(QStringLiteral("i167-server:"))) {
                // 走真按钮开「新建服务端」页（不联网）。手写的三版先灌给版本选择器、再切到 Fabric：
                // 同一游戏版本切过去只重摆已有那份、不发请求（ServerVersionPicker::requestFabricApi）。
                auto *download = window.findChild<QPushButton *>(MainWindowUI::downloadNewServerButtonName());
                if (download != nullptr) {
                    download->setProperty("selectedVersion", QStringLiteral("1.21.4"));
                    download->click();
                    download->setProperty("selectedVersion", QVariant());
                }
                auto *page = window.findChild<NewServerPage *>(MainWindowUI::newServerPageName());
                ServerVersionPicker *picker = nullptr;
                if (page != nullptr)
                    for (QObject *child : page->children())
                        if (auto *typed = dynamic_cast<ServerVersionPicker *>(child)) picker = typed;
                if (page != nullptr && picker != nullptr) {
                    QList<ResourceCatalog::VersionEntry> versions;
                    for (const QString &number : {QStringLiteral("0.119.4+1.21.4"), QStringLiteral("0.119.3+1.21.4"),
                                                  QStringLiteral("0.119.2+1.21.4")}) {
                        ResourceCatalog::VersionEntry entry;
                        entry.id = QStringLiteral("shot-") + number;
                        entry.versionNumber = number;
                        entry.versionType = QStringLiteral("release");
                        versions.append(entry);
                    }
                    picker->setFabricApiForTest(QStringLiteral("1.21.4"), ServerVersionPicker::FabricApiState::Ready, versions);
                    if (auto *flavors = page->findChild<QListWidget *>(MainWindowUI::newServerFlavorListName()))
                        for (int i = 0; i < flavors->count(); ++i)
                            if (flavors->item(i)->data(Qt::UserRole).toString() == QStringLiteral("fabric")) flavors->setCurrentRow(i);
                    for (int i = 0; i < 3; ++i) QApplication::processEvents();
                    // 加载器 / 安装器两格的列表走真网络：先摆两版，样张不等网络。
                    page->setVersionChoices(false, {QStringLiteral("0.16.10"), QStringLiteral("0.16.9")});
                    page->setVersionChoices(true, {QStringLiteral("1.0.1"), QStringLiteral("1.0.0")});
                    if (shot.page == QStringLiteral("i167-server:declined")) {
                        if (auto *combo = page->findChild<QComboBox *>(MainWindowUI::newServerFabricApiEditName() +
                                                                       QStringLiteral("Combo")))
                            combo->setCurrentIndex(combo->count() - 1);
                    }
                    // 「Fabric API」那一格在可视区下面，页面停在顶部就拍不到它（#167 #394，两张图曾逐字节相同）。
                    // 等布局摆好，再把这一格滚进视野：api / declined 两态都滚。
                    for (int i = 0; i < 3; ++i) QApplication::processEvents();
                    if (auto *combo = page->findChild<QComboBox *>(MainWindowUI::newServerFabricApiEditName() +
                                                                   QStringLiteral("Combo"))) {
                        for (QWidget *up = combo->parentWidget(); up != nullptr; up = up->parentWidget()) {
                            if (auto *area = qobject_cast<QScrollArea *>(up)) {
                                area->ensureWidgetVisible(combo, 0, 120);
                                break;
                            }
                        }
                        for (int i = 0; i < 3; ++i) QApplication::processEvents();
                    }
                }
            } else if (shot.page.startsWith(QStringLiteral("i167:"))) {
                // 不联网：Modrinth 指到本机一个没人听的端口，并先断开列表回复那条线（连不上的那一下
                // 晚到也改不了样张），手写的三版直接灌进去。线在抓完之后接回去。
                InstallPageController *page = nullptr;
                for (QObject *child : window.findChildren<QObject *>())
                    if (auto *typed = dynamic_cast<InstallPageController *>(child)) page = typed;
                auto *store = window.findChild<ResourceStore *>();
                if (page != nullptr && store != nullptr) {
                    store->setModrinthApiBaseOverride(QStringLiteral("http://127.0.0.1:1"));
                    QObject::disconnect(store, &ResourceStore::versionsFinished, page,
                                        &InstallPageController::onFabricApiVersionsFinished);
                    QMetaObject::invokeMethod(&window, "openInstallPage", Q_ARG(QString, QStringLiteral("1.21.4")));
                    if (shot.page != QStringLiteral("i167:none")) {
                        page->selectLoader(0);
                        QList<ResourceCatalog::VersionEntry> versions;
                        for (const QString &number : {QStringLiteral("0.119.4+1.21.4"), QStringLiteral("0.119.3+1.21.4"),
                                                      QStringLiteral("0.119.2+1.21.4")}) {
                            ResourceCatalog::VersionEntry entry;
                            entry.id = QStringLiteral("shot-") + number;
                            entry.versionNumber = number;
                            entry.versionType = QStringLiteral("release");
                            versions.append(entry);
                        }
                        page->onFabricApiVersionsFinished(FabricApi::requestKey(QStringLiteral("1.21.4")), versions, {});
                        if (shot.page == QStringLiteral("i167:declined")) page->declineFabricApi();
                    }
                }
            } else if (shot.page == QStringLiteral("final:expand")) {
                // 展开态：版本树头一个有孩子的频道展开、选中它下面头一条（看「收起」字与选中淡底）。
                QTreeWidget *tree = window.ui()->getVersionTree();
                for (int i = 0; tree != nullptr && i < tree->topLevelItemCount(); ++i)
                    if (QTreeWidgetItem *top = tree->topLevelItem(i); top->childCount() > 0) {
                        top->setExpanded(true);
                        tree->setCurrentItem(top->child(0));
                        break;
                    }
            } else if (shot.page.startsWith(QStringLiteral("r68:"))) {
                if (shot.page.endsWith(QStringLiteral("-mid"))) {
                    // 开着动效换页，把风景淡变停在一半，再关回动效（换页幕布照常 250 ms 收掉，抓图时已不在）。
                    Anim::setEnabled(true);
                    window.ui()->getTabWidget()->setCurrentIndex(shot.page.contains(QStringLiteral("out"))
                                                                     ? MainWindowUI::settingsTabIndex()
                                                                     : MainWindowUI::homeTabIndex());
                    if (auto *fade = window.findChild<QVariantAnimation *>(QStringLiteral("glassHeroFade"))) {
                        fade->pause();
                        fade->setCurrentTime(Glass::Backdrop::kHeroFadeMs / 2);
                    }
                    Anim::setEnabled(false);
                }
            } else if (shot.page.startsWith(QStringLiteral("r66:"))) {
                QPushButton *pill = window.ui()->getAccountSkinButton();
                const bool open = shot.page.endsWith(QStringLiteral("-open"));
                if (shot.page.startsWith(QStringLiteral("r66:out")) && !AccountStore::activeUuid().isEmpty()) {
                    // 走真路径退出：点胶囊 → 弹层里「退出登录」那一行（动作排到下一轮，见 AccountPopover）。
                    pill->click();
                    if (auto *pop = window.findChild<QWidget *>(MainWindowUI::accountPopoverName()))
                        for (QAbstractButton *row : pop->findChildren<QAbstractButton *>())
                            if (row->accessibleName() == MainWindowUI::accountLogoutText()) row->click();
                    if (open) QTimer::singleShot(300, pill, [pill]() { pill->click(); });
                } else if (open) {
                    pill->click();
                }
            } else if (shot.page == QStringLiteral("account")) {
                // 面板按屏幕可用区夹位置：窗口伸出屏外时它会被夹回来、不再贴着胶囊右沿。
                window.move(window.screen()->availableGeometry().topLeft() + QPoint(60, 60));
                window.ui()->getAccountSkinButton()->click();
            } else if (shot.page.startsWith(QStringLiteral("srv:"))) {
                // 「机械动力 Create」的 servers.dat：一条长域名带端口、一条 IP、一条 IPv6、一条没端口。
                const QString dat = ServerListFile::pathFor(QStringLiteral("create"));
                QFile::remove(dat);
                for (const QPair<QString, QString> &server : {
                         qMakePair(QStringLiteral("长地址服务器"), QStringLiteral("survival.very-long-community-network.example.com:25566")),
                         qMakePair(QStringLiteral("朋友的服"), QStringLiteral("123.45.67.89")),
                         qMakePair(QStringLiteral("IPv6 服务器"), QStringLiteral("[2001:db8::1]:25566")),
                         qMakePair(QStringLiteral("Hypixel"), QStringLiteral("mc.hypixel.net"))})
                    ServerListFile::addEntry(dat, server.first, server.second, nullptr);
                QSettings().setValue(QStringLiteral("Look/HideServerAddress"), shot.page.endsWith(QStringLiteral("hidden")));
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")), Q_ARG(QString, QStringLiteral("server")));
            } else if (shot.page.startsWith(QStringLiteral("multi:"))) {
                // 「机械动力 Create」里摆四个世界、世界里摆四个结构文件，再开对应页。
                const QString saves = AppPaths::versionDir(QStringLiteral("create")) + QStringLiteral("/saves");
                for (const QString world : {QStringLiteral("生存档"), QStringLiteral("Creative Test"), QStringLiteral("红石实验场"), QStringLiteral("Skyblock-2")}) {
                    const QString structures = saves + QLatin1Char('/') + world + QStringLiteral("/generated/minecraft/structures");
                    QDir().mkpath(structures);
                    QFile level(saves + QLatin1Char('/') + world + QStringLiteral("/level.dat"));
                    if (level.open(QIODevice::WriteOnly)) level.write("stub");
                    if (world != QStringLiteral("生存档")) continue;
                    for (const QString name : {QStringLiteral("house"), QStringLiteral("farm-tower"), QStringLiteral("village-hall"), QStringLiteral("bridge")}) {
                        QFile file(structures + QLatin1Char('/') + name + QStringLiteral(".nbt"));
                        if (file.open(QIODevice::WriteOnly)) file.write("stub");
                    }
                }
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                                          Q_ARG(QString, shot.page.section(QLatin1Char(':'), 1)));
            } else if (shot.page.startsWith(QStringLiteral("i58:"))) {
                // 「机械动力 Create」里给各个文件列表页摆一份夹具；空列表那一档先把那一页的目录清空。
                const QString key = shot.page.section(QLatin1Char(':'), 1, 1);
                const bool empty = shot.page.section(QLatin1Char(':'), 2) == QStringLiteral("empty");
                const QString dir = AppPaths::versionDir(QStringLiteral("create"));
                const auto touch = [](const QString &path, const QByteArray &bytes = "stub") {
                    if (QFileInfo::exists(path)) return;
                    QDir().mkpath(QFileInfo(path).absolutePath());
                    QFile file(path);
                    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
                };
                const QHash<QString, QString> roots{
                    {QStringLiteral("mod"), dir + QStringLiteral("/mods")},
                    {QStringLiteral("resourcepack"), dir + QStringLiteral("/resourcepacks")},
                    {QStringLiteral("datapack"), dir + QStringLiteral("/datapacks")},
                    {QStringLiteral("shader"), dir + QStringLiteral("/shaderpacks")},
                    {QStringLiteral("save"), dir + QStringLiteral("/saves")},
                    {QStringLiteral("schematic"), dir + QStringLiteral("/schematics")},
                    {QStringLiteral("config"), dir + QStringLiteral("/config")},
                    {QStringLiteral("screenshots"), dir + QStringLiteral("/screenshots")},
                    {QStringLiteral("replay"), AppPaths::replayRecordingsDir()},
                    {QStringLiteral("logs"), dir + QStringLiteral("/logs")},
                    {QStringLiteral("crash"), AppPaths::crashReportsDir()}};
                for (const char *name : {"create-1.20.1-0.5.1.f.jar", "jei-1.20.1-forge-15.3.0.4.jar", "iris-1.8.1+1.20.1.jar",
                                         "sodium-fabric-0.6.0.jar.disabled", "jade-11.8.0.jar", "waystones-14.1.3.jar"})
                    touch(roots.value(QStringLiteral("mod")) + QLatin1Char('/') + QLatin1String(name));
                for (int i = 1; i <= 5; ++i) {
                    touch(roots.value(QStringLiteral("resourcepack")) + QStringLiteral("/Faithful-32x-%1.zip").arg(i));
                    touch(roots.value(QStringLiteral("datapack")) + QStringLiteral("/terralith-datapack-%1.zip").arg(i));
                    touch(roots.value(QStringLiteral("shader")) + QStringLiteral("/ComplementaryReimagined_r5.%1.zip").arg(i));
                    touch(roots.value(QStringLiteral("schematic")) + QStringLiteral("/redstone-door-%1.litematic").arg(i));
                    touch(roots.value(QStringLiteral("config")) + QStringLiteral("/mod-config-%1.json").arg(i), "{}\n");
                    touch(roots.value(QStringLiteral("replay")) + QStringLiteral("/2026-12-0%1_20.15.33.mcpr").arg(i));
                    touch(roots.value(QStringLiteral("logs")) + QStringLiteral("/2026-12-0%1-1.log.gz").arg(i));
                    touch(roots.value(QStringLiteral("crash")) + QStringLiteral("/crash-2026-12-0%1_21.04.11-client.txt").arg(i));
                    const QString shotPath = roots.value(QStringLiteral("screenshots")) + QStringLiteral("/2026-12-0%1_19.30.12.png").arg(i);
                    if (!QFileInfo::exists(shotPath)) {
                        QDir().mkpath(QFileInfo(shotPath).absolutePath());
                        QImage image(320, 180, QImage::Format_RGB32);
                        image.fill(QColor::fromHsv(40 * i, 120, 200));
                        image.save(shotPath);
                    }
                }
                touch(roots.value(QStringLiteral("logs")) + QStringLiteral("/latest.log"), "[19:30:12] [main/INFO]: Loading\n");
                // 版本 json 带快速加入参数：服务器页「加入」、存档页「加入世界」照 1.20 的真实情形露出来。
                touch(dir + QStringLiteral("/create.json"),
                      R"({"id":"create","arguments":{"game":["--quickPlayMultiplayer","${quickPlayMultiplayer}",)"
                      R"("--quickPlaySingleplayer","${quickPlaySingleplayer}"]}})");
                for (const QString world : {QStringLiteral("生存档"), QStringLiteral("Creative Test"), QStringLiteral("红石实验场")}) {
                    const QString root = roots.value(QStringLiteral("save")) + QLatin1Char('/') + world;
                    touch(root + QStringLiteral("/level.dat"));
                    if (world == QStringLiteral("生存档"))
                        for (const QString name : {QStringLiteral("house"), QStringLiteral("farm-tower"), QStringLiteral("village-hall"), QStringLiteral("bridge")})
                            touch(root + QStringLiteral("/generated/minecraft/structures/") + name + QStringLiteral(".nbt"));
                }
                {
                    // 服务器列表：四台（空列表那一档不写）。
                    const QString dat = ServerListFile::pathFor(QStringLiteral("create"));
                    QFile::remove(dat);
                    if (!(empty && key == QStringLiteral("server")))
                        for (const QPair<QString, QString> &server : {
                                 qMakePair(QStringLiteral("长地址服务器"), QStringLiteral("survival.very-long-community-network.example.com:25566")),
                                 qMakePair(QStringLiteral("朋友的服"), QStringLiteral("123.45.67.89")),
                                 qMakePair(QStringLiteral("IPv6 服务器"), QStringLiteral("[2001:db8::1]:25566")),
                                 qMakePair(QStringLiteral("Hypixel"), QStringLiteral("mc.hypixel.net"))})
                            ServerListFile::addEntry(dat, server.first, server.second, nullptr);
                }
                if (empty) {
                    if (key == QStringLiteral("structure")) {
                        for (const QFileInfo &world : QDir(roots.value(QStringLiteral("save"))).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
                            QDir(world.absoluteFilePath() + QStringLiteral("/generated")).removeRecursively();
                    } else if (roots.contains(key)) {
                        QDir(roots.value(key)).removeRecursively();
                        QDir().mkpath(roots.value(key));
                    }
                }
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")), Q_ARG(QString, key));
            } else if (shot.page.startsWith(QStringLiteral("i136a:"))) {
                if (auto *page = window.findChild<AgentPage *>()) {
                    seedAgentBatch4(*page, shot.page.section(QLatin1Char(':'), 1));
                }
            } else if (shot.page == QStringLiteral("i141")) {
                // askAboutCrash 卡在询问框的嵌套事件循环里，排到下一拍调。步骤同 MainWindow::askAgentAboutCrash。
                QTimer::singleShot(0, &window, [&window]() {
                    AgentController *controller = window.agentController();
                    controller->setModelClientForTest(new StreamingAgentClient(&window));
                    AgentProviderProfile profile;
                    profile.id = QStringLiteral("shot");
                    profile.name = QStringLiteral("示例服务");
                    profile.baseUrl = QStringLiteral("https://api.example.com/v1");
                    profile.model = QStringLiteral("example-model");
                    controller->applyProfileForTest(profile, QStringLiteral("sk-example"));
                    // 临时放开那一问，问完恢复。
                    const QVariant suppressed = qApp->property("wtfml.suppressAgentPrompt");
                    qunsetenv("WTFML_SUPPRESS_AGENT_PROMPT");
                    qApp->setProperty("wtfml.suppressAgentPrompt", false);
                    window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
                    controller->askAboutCrash(QStringLiteral("实例：机械动力 Create\n退出码：0xC0000005（内存访问冲突）"),
                                              QStringLiteral("create"));
                    qApp->setProperty("wtfml.suppressAgentPrompt", suppressed);
                });
            } else if (shot.page.startsWith(QStringLiteral("i136:"))) {
                // 「机械动力 Create」里摆几个模组、资源包和一份配置，开对应页，再按样张走一步真操作。
                const QString dir = AppPaths::versionDir(QStringLiteral("create"));
                const auto touch = [](const QString &path, const QByteArray &bytes) {
                    QDir().mkpath(QFileInfo(path).absolutePath());
                    QFile file(path);
                    if (file.open(QIODevice::WriteOnly)) file.write(bytes);
                };
                for (const char *name : {"create-1.20.1-0.5.1.f.jar", "jei-1.20.1-forge-15.3.0.4.jar", "sodium-fabric-0.6.0.jar.disabled",
                                         "iris-1.8.1+1.20.1.jar", "lithium-fabric-0.11.2.jar", "modmenu-7.2.2.jar.disabled",
                                         "cloth-config-11.1.118.jar", "appleskin-forge-2.5.1.jar", "jade-11.8.0.jar",
                                         "farmers-delight-1.2.4.jar", "journeymap-5.9.18.jar", "waystones-14.1.3.jar"})
                    touch(dir + QStringLiteral("/mods/") + QLatin1String(name), "stub");
                QStringList active{QStringLiteral("\"vanilla\"")};
                for (int i = 0; i < 9; ++i) {
                    const QString pack = QStringLiteral("Faithful-32x-%1.zip").arg(i + 1);
                    touch(dir + QStringLiteral("/resourcepacks/") + pack, "stub");
                    if (i < 4) active.append(QStringLiteral("\"file/%1\"").arg(pack));
                }
                touch(dir + QStringLiteral("/options.txt"), "resourcePacks:[" + active.join(QLatin1Char(',')).toUtf8() + "]\n");
                QString json = QStringLiteral("{\n");
                for (const char *key : {"quality", "leaves", "clouds", "particles", "weather", "fog", "vignette", "entityShadows",
                                        "mipmapLevels", "smoothLighting", "biomeBlend", "renderDistance", "simulationDistance",
                                        "brightness", "fov", "guiScale", "vsync", "maxFps", "chunkBuilderThreads",
                                        "alwaysDeferChunkUpdates", "useBlockFaceCulling", "useFogOcclusion",
                                        "useEntityCulling", "animateOnlyVisibleTextures", "useNoErrorGLContext",
                                        "useLargeBufferUploads", "useSodiumWorldRenderer", "showDebugHud"})
                    json += QStringLiteral("  \"%1\": %2,\n").arg(QLatin1String(key), json.size() % 3 == 0 ? QStringLiteral("true")
                                                                          : json.size() % 3 == 1 ? QString::number(json.size() % 97)
                                                                                                 : QStringLiteral("\"fancy\""));
                json += QStringLiteral("  \"version\": 4\n}\n");
                touch(dir + QStringLiteral("/config/sodium-options.json"), json.toUtf8());
                const QString state = shot.page.section(QLatin1Char(':'), 1);
                const QString key = state.startsWith(QStringLiteral("mod")) ? QStringLiteral("mod")
                                    : state == QStringLiteral("pack")       ? QStringLiteral("resourcepack")
                                                                            : QStringLiteral("config");
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")), Q_ARG(QString, key));
                QTimer::singleShot(350, &window, [&window, state]() {
                    // 上一张的设置页可能还没删掉：只认此刻露着的那一份。
                    InstanceSettingsDialog *dialog = nullptr;
                    for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                        if (one->isVisible()) dialog = one;
                    if (dialog == nullptr) return;
                    if (state == QStringLiteral("mod-sel")) {
                        if (auto *files = dialog->filesPage(QStringLiteral("mod")); files != nullptr && files->list() != nullptr)
                            for (int row = 0; row < 3 && row < files->list()->count(); ++row) files->list()->item(row)->setSelected(true);
                    } else if (state == QStringLiteral("pack")) {
                        if (auto *mode = dialog->findChild<QPushButton *>(QStringLiteral("resourcePackMode"))) mode->click();
                    } else if (state.startsWith(QStringLiteral("cfg"))) {
                        InstanceFilesPage *files = dialog->filesPage(QStringLiteral("config"));
                        for (int row = 0; files != nullptr && files->list() != nullptr && row < files->list()->count(); ++row) {
                            QListWidgetItem *item = files->list()->item(row);
                            if (!item->data(InstanceFilesPage::pathRole()).toString().endsWith(QStringLiteral("sodium-options.json"))) continue;
                            files->list()->setCurrentItem(item);
                            QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
                            QApplication::sendEvent(files->list(), &enter);
                        }
                        if (state == QStringLiteral("cfg-outline"))
                            QTimer::singleShot(200, &window, [editor = QPointer<ConfigFileEditorPage>(dialog->configFilePage())]() {
                                if (editor != nullptr) editor->openIndex();
                            });
                    }
                });
            } else if (shot.page.startsWith(QStringLiteral("i144:"))) {
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")), Q_ARG(QString, QString()));
                QTimer::singleShot(500, &window, [&window, shot]() {
                    // 上一张的设置页可能还没删掉：只认此刻露着的那一份。
                    InstanceSettingsDialog *dialog = nullptr;
                    for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                        if (one->isVisible()) dialog = one;
                    if (dialog == nullptr) return;
                    auto *remove = dialog->findChild<QPushButton *>(InstanceSettingsDialog::overviewDeleteButtonName());
                    auto *last = dialog->findChild<QLabel *>(QStringLiteral("instanceLastLaunch"));
                    if (remove == nullptr || last == nullptr) return;
                    const bool lines = shot.page == QStringLiteral("i144:lines");
                    if (lines) {  // 页面已经按深色建好了，这时换到浅色
                        Theme::setSpec(Theme::presetSpec(QStringLiteral("emerald")));
                        Theme::apply(*static_cast<QApplication *>(QCoreApplication::instance()));
                    }
                    for (auto *area : dialog->findChildren<QScrollArea *>()) {
                        if (!area->isAncestorOf(remove)) continue;
                        QScrollBar *bar = area->verticalScrollBar();
                        bar->setValue(lines ? last->mapTo(area->widget(), QPoint()).y() - 150 : bar->maximum());
                    }
                    QApplication::processEvents();
                    // 审计（窗口坐标）：两颗按钮的右缘（含该像素）与露着的竖滑条 x 范围。
                    const auto winX = [&window](const QWidget *w, int x) { return w->mapTo(&window, QPoint(x, 0)).x(); };
                    QString barText;
                    for (auto *bar : dialog->findChildren<QScrollBar *>())
                        if (bar->orientation() == Qt::Vertical && bar->isVisible())
                            barText += QStringLiteral(" [%1,%2)").arg(winX(bar, 0)).arg(winX(bar, bar->width()));
                    auto *reset = dialog->findChild<QPushButton *>(QStringLiteral("instancePlayTimeReset"));
                    std::fprintf(stdout, "I144 %s deleteRight=%d resetRight=%d bars:%s\n", qPrintable(shot.file),
                                 winX(remove, remove->width()) - 1, reset != nullptr ? winX(reset, reset->width()) - 1 : -1,
                                 qPrintable(barText));
                    std::fflush(stdout);
                    if (shot.page == QStringLiteral("i144:confirm")) QTimer::singleShot(0, remove, &QPushButton::click);
                });
            } else if (shot.page.startsWith(QStringLiteral("i143:"))) {
                const QString mods = AppPaths::versionDir(QStringLiteral("create")) + QStringLiteral("/mods/");
                QDir().mkpath(mods);
                for (const char *name : {"appleskin-forge-2.5.1.jar", "create-1.20.1-0.5.1.f.jar", "iris-1.8.1+1.20.1.jar",
                                         "jade-11.8.0.jar", "jei-1.20.1-forge-15.3.0.4.jar", "journeymap-5.9.18.jar"}) {
                    QFile file(mods + QLatin1String(name));
                    if (file.open(QIODevice::WriteOnly)) file.write("stub");
                }
                const bool navOnly = shot.page.endsWith(QStringLiteral("nav-mods"));
                if (navOnly) {
                    // 主题色和预设默认不一样时左栏选中字色才出过错：用旧版冰川碧湖那支（老设置里存着它）。
                    Theme::Spec spec = Theme::presetSpec(shot.theme);
                    spec.accent = QColor(QStringLiteral("#087A68"));
                    Theme::setSpec(spec);
                    Theme::apply(*qApp);
                }
                // 不带页键打开：带着 "mod" 开会自动联网检查，结果回来会盖掉下面摆的名单。
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")));
                const bool updated = shot.page.endsWith(QStringLiteral("after"));
                QTimer::singleShot(350, &window, [&window, updated, navOnly]() {
                    InstanceSettingsDialog *dialog = nullptr;
                    for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                        if (one->isVisible()) dialog = one;
                    if (dialog == nullptr) return;
                    QObject::disconnect(dialog, &InstanceSettingsDialog::checkUpdatesRequested, nullptr, nullptr);
                    dialog->showPage(QStringLiteral("mod"));
                    InstanceFilesPage *files = dialog->filesPage(QStringLiteral("mod"));
                    if (navOnly || files == nullptr || files->list() == nullptr) return;
                    QStringList updatable;
                    for (int row = 0; row < 3 && row < files->list()->count(); ++row)
                        updatable.append(files->list()->item(row)->data(InstanceFilesPage::pathRole()).toString());
                    dialog->setFileUpdates(updatable, true);
                    files->stateButtonAt(InstanceFilesPage::StateFilter::Update)->click();
                    files->selectionButtonAt(static_cast<int>(InstanceFilesPage::SelectionAction::SelectAll))->click();
                    if (updated) dialog->setFileUpdates({}, true);  // 全部更新成功：收尾递来的就是空名单
                });
            } else if (shot.page.startsWith(QStringLiteral("i183:"))) {
                // 摆一页全部启用的模组（上一张禁用过的先改回来），拍前再禁用第一个（见下面 i183 那一支）。
                const QString mods = AppPaths::versionDir(QStringLiteral("create")) + QStringLiteral("/mods/");
                QDir().mkpath(mods);
                for (const char *name : {"appleskin-forge-2.5.1.jar", "create-1.20.1-0.5.1.f.jar", "iris-1.8.1+1.20.1.jar",
                                         "jade-11.8.0.jar", "jei-1.20.1-forge-15.3.0.4.jar", "journeymap-5.9.18.jar"}) {
                    const QString path = mods + QLatin1String(name);
                    if (QFile::exists(path + InstanceFilesPage::disabledSuffix())) QFile::rename(path + InstanceFilesPage::disabledSuffix(), path);
                    QFile file(path);
                    if (!file.exists() && file.open(QIODevice::WriteOnly)) file.write("stub");
                }
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")));
                QTimer::singleShot(350, &window, [&window]() {
                    for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                        if (one->isVisible()) {
                            QObject::disconnect(one, &InstanceSettingsDialog::checkUpdatesRequested, nullptr, nullptr);
                            one->showPage(QStringLiteral("mod"));
                        }
                });
            } else if (shot.page.startsWith(QStringLiteral("i149:"))) {
                // 在已打开的覆盖页（实例概览）之上打开任务中心，点开任务详情并点击执行流程中的步骤。
                window.ui()->setTaskCenterContent(
                    []() {
                        QList<TaskCenter::Item> items;
                        TaskCenter::Item running;
                        running.key = QStringLiteral("i149-modpack");
                        running.title = QStringLiteral("安装整合包 All the Mods 9");
                        running.detail = QStringLiteral("正在下载模组 128 / 342");
                        running.percent = 37;
                        running.state = TaskCenter::State::Running;
                        running.steps << TaskCenter::Step{QStringLiteral("读取整合包清单"), TaskCenter::StepState::Done, QString(), 100}
                                      << TaskCenter::Step{QStringLiteral("安装加载器 Forge"), TaskCenter::StepState::Done, QString(), 100}
                                      << TaskCenter::Step{QStringLiteral("下载整合包文件"), TaskCenter::StepState::Running,
                                                          QStringLiteral("128 / 342"), 37}
                                      << TaskCenter::Step{QStringLiteral("解压覆盖文件"), TaskCenter::StepState::Pending, QString(), -1};
                        items << running;
                        return items;
                    },
                    nullptr);
                QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                                          Q_ARG(QString, QStringLiteral("overview")));
                QTimer::singleShot(250, &window, [&window]() {
                    if (QPushButton *summary = window.ui()->getTaskSummaryButton()) {
                        summary->click();
                        QApplication::processEvents();
                        if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue())) {
                            if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName())) {
                                openAll->click();
                            }
                        }
                    }
                });
                QTimer::singleShot(450, &window, [&window, shot]() {
                    // 上一张停放过的 workspace 可能尚未销毁：只取当前可见的那一份。
                    QWidget *workspace = nullptr;
                    for (QWidget *candidate : window.findChildren<QWidget *>(QStringLiteral("taskCenterPromptWorkspace"))) {
                        if (candidate->isVisible()) {
                            workspace = candidate;
                            break;
                        }
                    }
                    if (workspace == nullptr) return;
                    if (QWidget *row0 = workspace->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0))) {
                        const QPoint rowLocal = row0->rect().center();
                        QMouseEvent openDetail(QEvent::MouseButtonPress, QPointF(rowLocal),
                                               row0->mapToGlobal(QPointF(rowLocal)), Qt::LeftButton,
                                               Qt::LeftButton, Qt::NoModifier);
                        QApplication::sendEvent(row0, &openDetail);
                        QApplication::processEvents();
                    }
                    QWidget *step = workspace->findChild<QWidget *>(QStringLiteral("taskCenterFlowStepName_0"));
                    if (step != nullptr) {
                        const QPoint local = step->rect().center();
                        QMouseEvent clickStep(QEvent::MouseButtonPress, QPointF(local),
                                              step->mapToGlobal(QPointF(local)), Qt::LeftButton,
                                              Qt::LeftButton, Qt::NoModifier);
                        QApplication::sendEvent(step, &clickStep);
                        QApplication::processEvents();
                    }
                    std::fprintf(stdout, "I149 %s promptOpen=%d workspaceVisible=%d stepVisible=%d\n",
                                 qPrintable(shot.file), window.ui()->overlay()->promptOpen(),
                                 workspace->isVisible(), step != nullptr && step->isVisible());
                    std::fflush(stdout);
                });
            } else if (shot.page.startsWith(QStringLiteral("i178:"))) {
                const QString hash = QStringLiteral("c106e5ef000809049ce7d56e858898255c4f1a2b3c4d5e6f7a8b9c0d1e2f3a4b");
                window.ui()->setTaskCenterContent(
                    [hash]() {
                        TaskCenter::Item running;
                        running.key = QStringLiteral("i178");
                        running.title = QStringLiteral("安装整合包 All the Mods 9 - ATM9-2");
                        running.detail = hash;
                        running.percent = 100;
                        running.bytesText = QStringLiteral("已下载 20.7 MB / 20.7 MB");
                        running.state = TaskCenter::State::Running;
                        running.cancelBlockedReason = QStringLiteral("当前步骤无法安全中止。请在此步骤完成后取消。");
                        running.steps << TaskCenter::Step{QStringLiteral("下载整合包文件"), TaskCenter::StepState::Done, QString(), 100}
                                      << TaskCenter::Step{QStringLiteral("解析清单与检查环境"), TaskCenter::StepState::Done, QString(), 100}
                                      << TaskCenter::Step{QStringLiteral("安装原版与加载器"), TaskCenter::StepState::Running,
                                                          QStringLiteral("正在安装 Forge 47.4.0 与原版 1.20.1"), 100}
                                      << TaskCenter::Step{QStringLiteral("下载模组与清单文件"), TaskCenter::StepState::Pending, QString(), -1}
                                      << TaskCenter::Step{QStringLiteral("解压覆盖文件"), TaskCenter::StepState::Pending, QString(), -1}
                                      << TaskCenter::Step{QStringLiteral("校验文件并完成"), TaskCenter::StepState::Pending, QString(), -1};
                        return QList<TaskCenter::Item>{running};
                    },
                    nullptr);
                QTimer::singleShot(150, &window, [&window]() {
                    if (QPushButton *summary = window.ui()->getTaskSummaryButton()) {
                        summary->click();
                        QApplication::processEvents();
                        if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue()))
                            if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName())) openAll->click();
                    }
                });
                QTimer::singleShot(350, &window, [&window]() {
                    QWidget *panel = nullptr;
                    for (QWidget *candidate : window.findChildren<QWidget *>(MainWindowUI::taskCenterPanelName()))
                        if (candidate->isVisible()) panel = candidate;
                    QWidget *row0 = panel != nullptr ? panel->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0)) : nullptr;
                    if (row0 == nullptr) return;
                    const QPoint local = row0->rect().center();
                    QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), row0->mapToGlobal(QPointF(local)),
                                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(row0, &press);
                    QApplication::processEvents();
                });
            } else if (shot.page.startsWith(QStringLiteral("i150:"))) {
                // 在隔离目录里落地一份新导入的整合包实例，走真实导入收尾弹窗并点「查看实例」。
                const QString id = QStringLiteral("i150-atm9");
                const QString dir = AppPaths::versionDir(id);
                QDir().mkpath(dir);
                if (QFile jar(dir + QLatin1Char('/') + id + QStringLiteral(".jar")); jar.open(QIODevice::WriteOnly))
                    jar.write("stub");
                if (QFile json(dir + QLatin1Char('/') + id + QStringLiteral(".json")); json.open(QIODevice::WriteOnly))
                    json.write("{\"id\":\"i150-atm9\",\"type\":\"release\"}");
                if (QFile meta(dir + QStringLiteral("/wtfml.meta")); meta.open(QIODevice::WriteOnly))
                    meta.write("{\"name\":\"All the Mods 9 - ATM9\",\"realVersion\":\"1.20.1\","
                               "\"loaderName\":\"Forge\",\"loaderVersion\":\"47.3.0\"}");
                QTimer::singleShot(120, &window, [&window]() {
                    if (auto *box = window.ui()->overlay()->findChild<InlineMessageBox *>()) {
                        if (QPushButton *view = box->buttonAt(0)) view->click();
                    }
                });
                window.simulateModpackImportFinishedForTest(
                    id, QStringLiteral("整合包「All the Mods 9」已导入，实例列表中名称为「All the Mods 9 - ATM9」。"));
            } else if (shot.page.startsWith(QStringLiteral("i337:"))) {
                // 「分配方式」那只下拉框：切到它所在的那一类设置，当前值钉成「手动分配」，展开那张再弹开。
                if (auto *combo = window.findChild<QComboBox *>(MainWindowUI::memoryModeComboName())) {
                    QStackedWidget *stack = window.ui()->getSettingsCategoryStack();
                    for (QWidget *w = combo; w != nullptr && stack != nullptr; w = w->parentWidget())
                        if (w->parentWidget() == stack) { stack->setCurrentWidget(w); break; }
                    combo->setCurrentIndex(1);
                    if (shot.page == QStringLiteral("i337:open")) combo->showPopup();
                }
            } else if (shot.page == QStringLiteral("i166:open")) {
                // 任务中心整页打开，右上角筛选下拉弹开（框按工具栏排的宽，比最长那一项窄）。
                // 走真路径开那一页（`MainWindowUI::openTaskCenterPanel()` 是私有的）：
                // 底栏任务摘要 → 浮动面板「全部任务」。
                if (QPushButton *summary = window.ui()->getTaskSummaryButton()) {
                    summary->click();
                    QApplication::processEvents();
                    if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue()))
                        if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName()))
                            openAll->click();
                }
                QTimer::singleShot(450, &window, [&window]() {
                    for (QComboBox *combo : window.findChildren<QComboBox *>(QStringLiteral("taskCenterFilter")))
                        if (combo->isVisible()) { combo->showPopup(); break; }
                });
            } else if (!shot.page.isEmpty()) QMetaObject::invokeMethod(&window, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")), Q_ARG(QString, shot.page));
            else if (shot.tab == MainWindowUI::instancesTabIndex()) hoverInstanceRow(window);
        });
        QTimer::singleShot(shot.page.isEmpty() ? 900 : 1600, &window, [&window, root, shot]() {
            QWidget *log = nullptr;  // 另开的那只独立窗（日志窗 / 对话框）
            for (QWidget *top : QApplication::topLevelWidgets())
                if (top->objectName() == QStringLiteral("designShotGameLog") && top->isVisible()) log = top;
            QWizard *wizard = nullptr;  // 实例更新向导是设置页的孩子：抓完只藏起来，不删（页里的回调还拿着它）
            if (shot.page.startsWith(QStringLiteral("wizard:"))) {
                wizard = window.findChild<QWizard *>(QStringLiteral("instanceUpdateWizard"));
                if (wizard != nullptr) {
                    wizard->restart();
                    for (int i = 0, n = shot.page.section(QLatin1Char(':'), 1).toInt(); i < n; ++i) wizard->next();
                    wizard->show();
                    for (int i = 0; i < 5; ++i) QApplication::processEvents();
                }
            }
            if (shot.page.startsWith(QStringLiteral("i167-upgrade:"))) {
                // 只认此刻露着的那一份设置页里的向导。先停掉真评估（它不再改这张表），再直接摆演示行：
                // 一行新增的「Fabric API」+ 一行要处理的 + 两行正常兼容（收在分组里）。
                InstanceSettingsDialog *dialog = nullptr;
                for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                    if (one->isVisible()) dialog = one;
                auto *update = dialog != nullptr
                    ? dynamic_cast<InstanceUpdateWizard *>(dialog->findChild<QWizard *>(QStringLiteral("instanceUpdateWizard")))
                    : nullptr;
                if (update != nullptr) {
                    wizard = update;
                    emit dialog->stopUpgradeQueryRequested();
                    const bool listed = shot.page.endsWith(QStringLiteral(":api"));
                    const QString version = QStringLiteral("0.119.4+1.21.4");
                    dialog->setUpgradeModChecks({
                        {QStringLiteral("Fabric API"),
                         (listed ? QStringLiteral("平台有目标发行版 ") + version
                                 : QStringLiteral("平台查询失败：无法连接 Modrinth"))
                             + QStringLiteral("\n实例中没有 Fabric API"),
                         QString(), UpgradeAssessment::fabricApiRowKey(),
                         listed ? QStringLiteral("replace") : QStringLiteral("skip"), QString(),
                         listed ? version : QString(), listed ? QStringLiteral("compatible") : QStringLiteral("unknown"),
                         QStringLiteral("add")},
                        {QStringLiteral("Xaero's Minimap"), QStringLiteral("平台未找到目标发行版\n本地声明不支持"),
                         QStringLiteral("fabric.mod.json / depends.minecraft: [\"1.20.x\"]"),
                         QStringLiteral("xaeros-minimap-24.2.0.jar"), QStringLiteral("review"), QString(), QString(),
                         QStringLiteral("incompatible")},
                        {QStringLiteral("Sodium"), QStringLiteral("平台有目标发行版 0.6.5\n本地 Minecraft 声明符合"),
                         QStringLiteral("fabric.mod.json / depends.minecraft: [\">=1.21\"]"),
                         QStringLiteral("sodium-fabric-0.6.0.jar"), QStringLiteral("replace"), QStringLiteral("compatible"),
                         QStringLiteral("0.6.5"), QStringLiteral("compatible")},
                        {QStringLiteral("Mod Menu"), QStringLiteral("平台有目标发行版 13.0.3\n本地 Minecraft 声明符合"),
                         QStringLiteral("fabric.mod.json / depends.minecraft: [\">=1.21\"]"),
                         QStringLiteral("modmenu-11.0.1.jar"), QStringLiteral("replace"), QStringLiteral("compatible"),
                         QStringLiteral("13.0.3"), QStringLiteral("compatible")},
                    }, QStringLiteral("按所选加载器 fabric 检查。 3 个启用模组。"));
                    update->restart();
                    update->setStepReady(0, true);  // 演示：目标那一步当作已选好，翻到「模组检查」
                    update->next();
                    update->resize(shot.size);
                    update->show();
                    for (int i = 0; i < 5; ++i) QApplication::processEvents();
                }
            }
            if (shot.page.startsWith(QStringLiteral("i167-upgrade-page:"))) {
                // 只认此刻露着的那一份设置页里的升级页。先停掉真评估（它不再重摆那一格），再把目标那几颗
                // 下拉只在显示上摆成 Fabric 1.21.4（挡着信号，不触发真检查），最后直接摆演示列表。
                InstanceSettingsDialog *dialog = nullptr;
                for (auto *one : window.findChildren<InstanceSettingsDialog *>())
                    if (one->isVisible()) dialog = one;
                auto *upgradePage = dialog != nullptr ? dialog->findChild<InstanceUpgradePage *>() : nullptr;
                if (upgradePage != nullptr) {
                    emit dialog->stopUpgradeQueryRequested();
                    const auto display = [upgradePage](const QString &name, const QString &value, bool byData) {
                        auto *combo = upgradePage->findChild<QComboBox *>(name);
                        if (combo == nullptr) return;
                        const QSignalBlocker block(combo);
                        int index = byData ? combo->findData(value) : combo->findText(value);
                        if (index < 0 && !byData) {
                            combo->addItem(value);
                            index = combo->count() - 1;
                        }
                        if (index >= 0) combo->setCurrentIndex(index);
                    };
                    display(InstanceUpgradePage::targetVersionName(), QStringLiteral("1.21.4"), false);
                    display(InstanceUpgradePage::targetLoaderName(), QStringLiteral("fabric"), true);
                    display(InstanceUpgradePage::targetLoaderVersionName(), QStringLiteral("0.16.9"), false);
                    const QStringList labels{QStringLiteral("0.120.0-beta.1 ") + MainWindowUI::loaderVersionBetaSubText(),
                                             QStringLiteral("0.119.4"), QStringLiteral("0.119.3")};
                    upgradePage->setFabricApiChoices(true, labels,
                                                     shot.page.endsWith(QStringLiteral(":declined")) ? int(labels.size()) : 1,
                                                     QString());
                    for (int i = 0; i < 5; ++i) QApplication::processEvents();
                }
            }
            if (shot.page == QStringLiteral("srv:menu")) {
                // 右键第 1 行（长地址那条）弹出菜单；菜单是 Qt::Popup，下面和别的浮层一样合成进图。
                // 版本支持快速加入时下方多一颗「加入服务器」，菜单里的「加入」跟着亮。
                if (auto *dialog = window.findChild<InstanceSettingsDialog *>())
                    dialog->setServerJoinText(InstanceSettingsDialog::serverJoinText(), InstanceSettingsDialog::serverJoinTip());
                if (auto *tree = window.findChild<QTreeWidget *>(InstanceSettingsDialog::serverTreeName())) {
                    const QRect cell = tree->visualRect(tree->model()->index(0, 0));
                    const QPoint at = cell.center() - QPoint(cell.width() / 4, 0);
                    QContextMenuEvent event(QContextMenuEvent::Mouse, at, tree->viewport()->mapToGlobal(at));
                    QApplication::sendEvent(tree->viewport(), &event);
                    for (int i = 0; i < 5; ++i) QApplication::processEvents();
                }
            }
            if (shot.page.startsWith(QStringLiteral("multi:"))) {
                // 点「全选」。
                for (auto *all : window.findChildren<QPushButton *>(QStringLiteral("instanceFilesSelectionSelectAll")))
                    if (all->isVisible()) all->click();
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page.startsWith(QStringLiteral("i58:")) && shot.page.endsWith(QStringLiteral(":sel"))) {
                // 选中当前页列表的前三项（改前改后两套代码都认：挑此刻露着、条目最多的那张可多选列表）。
                QListWidget *target = nullptr;
                for (auto *dialog : window.findChildren<InstanceSettingsDialog *>()) {
                    if (!dialog->isVisible()) continue;
                    if (shot.page == QStringLiteral("i58:server:sel") && dialog->serverTree() != nullptr) {
                        QTreeWidget *tree = dialog->serverTree();
                        for (int row : {0, 2})
                            if (auto *item = tree->topLevelItem(row)) item->setSelected(true);
                        continue;
                    }
                    for (auto *list : dialog->findChildren<QListWidget *>())
                        if (list->isVisible() && list->selectionMode() != QAbstractItemView::NoSelection
                            && (target == nullptr || list->count() > target->count()))
                            target = list;
                }
                if (target != nullptr) {
                    for (int row = 0; row < 3 && row < target->count(); ++row)
                        target->selectionModel()->select(target->model()->index(row, 0), QItemSelectionModel::Select);
                }
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page == QStringLiteral("i58:server:one")) {
                for (auto *dialog : window.findChildren<InstanceSettingsDialog *>())
                    if (dialog->isVisible() && dialog->serverTree() != nullptr)
                        if (auto *item = dialog->serverTree()->topLevelItem(1)) item->setSelected(true);
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page == QStringLiteral("i58:screenshots:thumbs")) {
                // 缩略图在线程池里解：等它们全回来再拍。
                for (int i = 0; i < 20; ++i) {
                    QThreadPool::globalInstance()->waitForDone(100);
                    QApplication::processEvents();
                }
            }
            if (shot.page.startsWith(QStringLiteral("i136a:"))) {
                if (auto *page = window.findChild<AgentPage *>()) {
                    const auto winX = [&window](const QWidget *w, int x) { return w->mapTo(&window, QPoint(x, 0)).x(); };
                    QWidget *drawer = page->findChild<QWidget *>(QStringLiteral("agentSidebar"));
                    QWidget *approval = page->approvalCard();
                    int pageBars = 0, drawerBars = 0, approvalBars = 0;
                    QString barText;
                    for (auto *bar : page->findChildren<QScrollBar *>()) {
                        if (bar->orientation() != Qt::Vertical || !bar->isVisible()) continue;
                        const bool inDrawer = drawer != nullptr && (bar == drawer || drawer->isAncestorOf(bar));
                        const bool inApproval = approval != nullptr && (bar == approval || approval->isAncestorOf(bar));
                        if (inDrawer) ++drawerBars;
                        else if (inApproval) ++approvalBars;
                        else ++pageBars;
                        const QWidget *owner = bar->parentWidget() != nullptr ? bar->parentWidget()->parentWidget() : nullptr;
                        barText += QStringLiteral(" %1[%2,%3)%4")
                                       .arg(owner != nullptr ? owner->objectName() : QString())
                                       .arg(winX(bar, 0))
                                       .arg(winX(bar, bar->width()))
                                       .arg(bar->maximum() > 0 ? "*" : "");
                    }
                    int headerRight = -1;
                    if (auto *header = page->findChild<QWidget *>(QStringLiteral("agentChatHeader"))) {
                        for (auto *w : header->findChildren<QWidget *>()) {
                            if (w->isVisible() && (qobject_cast<QAbstractButton *>(w) || qobject_cast<QLabel *>(w))) {
                                headerRight = qMax(headerRight, winX(w, w->width()) - 1);
                            }
                        }
                    }
                    QString drawerText = QStringLiteral("closed");
                    if (drawer != nullptr && drawer->isVisible()) {
                        const QPoint tl = drawer->mapTo(&window, QPoint(0, 0));
                        drawerText = QStringLiteral("x=[%1,%2) y=[%3,%4)")
                                         .arg(tl.x()).arg(tl.x() + drawer->width())
                                         .arg(tl.y()).arg(tl.y() + drawer->height());
                    }
                    QString approvalText = QStringLiteral("none");
                    if (approval != nullptr && approval->isVisible()) {
                        auto *prev = approval->findChild<QPlainTextEdit *>(QStringLiteral("agentEgressPreviewCard"));
                        auto *tog = approval->findChild<QPushButton *>(QStringLiteral("agentApprovalPreviewToggle"));
                        approvalText = QStringLiteral("previewH=%1 toggle=%2 approvalBars=%3")
                                           .arg(prev != nullptr ? prev->height() : -1)
                                           .arg(tog != nullptr && tog->isVisible() ? tog->text() : QStringLiteral("hidden"))
                                           .arg(approvalBars);
                    }
                    std::fprintf(stdout,
                                 "AUDIT_AGENT %s size=%dx%d headerRight=%d pageBars=%d drawerBars=%d approvalBars=%d bars:%s drawer=%s approval=%s\n",
                                 qPrintable(shot.file), window.width(), window.height(), headerRight,
                                 pageBars, drawerBars, approvalBars, qPrintable(barText),
                                 qPrintable(drawerText), qPrintable(approvalText));
                    std::fflush(stdout);
                }
            }
            if (shot.page.startsWith(QStringLiteral("i136:"))) {
                // 数这一页自己露着几条竖滑条（不算外层那张实例设置的滚动区）。
                QWidget *page = nullptr;
                InstanceSettingsDialog *shown = nullptr;
                for (auto *dialog : window.findChildren<InstanceSettingsDialog *>()) {
                    if (!dialog->isVisible()) continue;
                    shown = dialog;
                    if (shot.page.startsWith(QStringLiteral("i136:mod"))) page = dialog->filesPage(QStringLiteral("mod"));
                    else if (shot.page == QStringLiteral("i136:pack")) page = dialog->resourcePackPage();
                    else page = dialog->configFilePage();
                }
                int bars = 0;
                if (page != nullptr)
                    for (auto *bar : page->findChildren<QScrollBar *>())
                        if (bar->orientation() == Qt::Vertical && bar->isVisible()) ++bars;
                std::fprintf(stdout, "I136 %s page=%s visible=%d verticalScrollBars=%d\n", qPrintable(shot.file),
                             page != nullptr ? page->metaObject()->className() : "none", page != nullptr && page->isVisible(), bars);
                // 审计（窗口坐标，右缘含该像素）：整张设置页露着的竖滑条 x 范围、不滚动行 / 滚动内容 / 页眉按钮的右缘。
                const auto winX = [&window](const QWidget *w, int x) { return w->mapTo(&window, QPoint(x, 0)).x(); };
                if (shown != nullptr && page != nullptr) {
                    QString barText;
                    int dialogBars = 0;
                    for (auto *bar : shown->findChildren<QScrollBar *>()) {
                        if (bar->orientation() != Qt::Vertical || !bar->isVisible()) continue;
                        ++dialogBars;
                        const QWidget *owner = bar->parentWidget() != nullptr ? bar->parentWidget()->parentWidget() : nullptr;
                        barText += QStringLiteral(" %1[%2,%3)%4").arg(owner != nullptr ? owner->objectName() : QString())
                                       .arg(winX(bar, 0)).arg(winX(bar, bar->width())).arg(bar->maximum() > 0 ? "*" : "");
                    }
                    const auto inScroll = [page](const QWidget *w) {
                        for (const QWidget *p = w->parentWidget(); p != nullptr && p != page; p = p->parentWidget())
                            if (auto *area = qobject_cast<QAbstractScrollArea *>(p->parentWidget()); area != nullptr && area->viewport() == p)
                                return true;
                        return false;
                    };
                    // 固定行按行分组（竖直范围相交的算同一行），每行取最右侧那个可见按钮 / 输入框的右缘，
                    // 不量行容器：容器对齐了、里面的控件却可能又让了一次。
                    int scrollRight = -1, headerRight = -1;
                    struct Band { int top, bottom, right; };
                    QList<Band> bands;
                    for (auto *w : page->findChildren<QWidget *>()) {
                        if (!w->isVisible() || !(qobject_cast<QAbstractButton *>(w) || qobject_cast<QLineEdit *>(w))) continue;
                        if (qobject_cast<QLineEdit *>(w->parentWidget()) != nullptr) continue;  // 输入框里的清除钮
                        const int right = winX(w, w->width()) - 1;
                        if (inScroll(w)) { scrollRight = qMax(scrollRight, right); continue; }
                        const int top = w->mapTo(&window, QPoint(0, 0)).y(), bottom = top + w->height();
                        bool merged = false;
                        for (Band &band : bands)
                            if (top < band.bottom && bottom > band.top) {
                                band = {qMin(band.top, top), qMax(band.bottom, bottom), qMax(band.right, right)};
                                merged = true;
                                break;
                            }
                        if (!merged) bands.append({top, bottom, right});
                    }
                    std::sort(bands.begin(), bands.end(), [](const Band &a, const Band &b) { return a.top < b.top; });
                    QString fixedText;
                    for (const Band &band : bands) fixedText += QStringLiteral(" y%1-%2=%3").arg(band.top).arg(band.bottom).arg(band.right);
                    QString rowText;
                    for (auto *view : page->findChildren<QAbstractItemView *>()) {
                        if (!view->isVisible() || view->model() == nullptr || view->model()->rowCount() == 0) continue;
                        const QRect cell = view->visualRect(view->model()->index(0, view->model()->columnCount() - 1));
                        const int gap = view->property("wtfmlScrollContentGap").toInt();
                        rowText += QStringLiteral(" %1=%2").arg(view->objectName()).arg(winX(view->viewport(), cell.right() + 1 - gap) - 1);
                    }
                    if (auto *header = shown->findChild<QWidget *>(QStringLiteral("instanceSettingsHeader")))
                        for (auto *w : header->findChildren<QAbstractButton *>())
                            if (w->isVisible()) headerRight = qMax(headerRight, winX(w, w->width()) - 1);
                    std::fprintf(stdout, "AUDIT %s headerRight=%d fixedRows:%s scrollRight=%d rows:%s bars=%d:%s\n",
                                 qPrintable(shot.file), headerRight, qPrintable(fixedText), scrollRight, qPrintable(rowText), dialogBars,
                                 qPrintable(barText));
                    if (auto *outline = window.findChild<QWidget *>(QStringLiteral("configFileOutline")); outline != nullptr && outline->isVisible()) {
                        const QPoint tl = outline->mapTo(&window, QPoint(0, 0));
                        const auto *editor = page->findChild<QPlainTextEdit *>();
                        std::fprintf(stdout, "AUDIT %s outline x=[%d,%d) y=[%d,%d) editorBottom=%d\n", qPrintable(shot.file), tl.x(),
                                     tl.x() + outline->width(), tl.y(), tl.y() + outline->height(),
                                     editor != nullptr ? editor->mapTo(&window, QPoint(0, editor->height())).y() : -1);
                    }
                }
                std::fflush(stdout);
            }
            if (shot.page.startsWith(QStringLiteral("i150:"))) {
                InstanceSettingsDialog *shown = nullptr;
                for (auto *dialog : window.findChildren<InstanceSettingsDialog *>())
                    if (dialog->isVisible()) { shown = dialog; break; }
                std::fprintf(stdout, "I150 %s tab=%d pageOpen=%d overview=%d\n", qPrintable(shot.file),
                             window.ui()->getTabWidget()->currentIndex(), window.ui()->overlay()->pageOpen(),
                             shown != nullptr && shown->currentPageKey() == InstanceSettingsDialog::overviewCategoryKey());
                std::fflush(stdout);
            }
            QComboBox *openCombo = nullptr;  // #337 展开那张：弹层是 Qt::Popup，下面合成进图
            if (shot.page == QStringLiteral("i337:open")) {
                openCombo = window.findChild<QComboBox *>(MainWindowUI::memoryModeComboName());
                if (openCombo != nullptr && openCombo->view() != nullptr) {
                    // 指着另一项（下拉弹层里"选中"跟着指针走）：当前值「手动分配」和"指着的"那一项两档同框。
                    openCombo->view()->setCurrentIndex(openCombo->model()->index(0, openCombo->modelColumn()));
                    for (int i = 0; i < 5; ++i) QApplication::processEvents();
                }
            } else if (shot.page == QStringLiteral("i166:open")) {
                for (QComboBox *combo : window.findChildren<QComboBox *>(QStringLiteral("taskCenterFilter")))
                    if (combo->isVisible()) { openCombo = combo; break; }
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page.startsWith(QStringLiteral("i183:"))) {
                // 开着动效禁用第一个模组：mid 停在过渡一半时拍，end 等过渡走完再拍。
                for (auto *dialog : window.findChildren<InstanceSettingsDialog *>()) {
                    InstanceFilesPage *files = dialog->isVisible() ? dialog->filesPage(QStringLiteral("mod")) : nullptr;
                    if (files == nullptr || files->list() == nullptr || files->list()->count() == 0) continue;
                    const QString first = files->list()->item(0)->data(InstanceFilesPage::pathRole()).toString();
                    QFile::rename(first, first + InstanceFilesPage::disabledSuffix());
                    Anim::setEnabled(true);
                    files->refresh();
                    QEventLoop loop;
                    // 两段各占 expandMs/2：width 停在第一段（透明着变宽）中间，fade 停在第二段（淡入）中间。
                    const int at = shot.page == QStringLiteral("i183:width") ? Anim::expandMs() / 4
                                 : shot.page == QStringLiteral("i183:fade")  ? Anim::expandMs() * 3 / 4
                                                                             : Anim::expandMs() + 250;
                    QTimer::singleShot(at, &loop, &QEventLoop::quit);
                    loop.exec();
                    Anim::setEnabled(false);
                    break;
                }
            }
            if (shot.page.startsWith(QStringLiteral("i184:"))) {
                // 上一张的卡片 / 覆盖层先收掉；打开网页那一发拦成失败（处理函数不存在），拍图不真开浏览器。
                if (auto *previous = window.findChild<MicrosoftLoginPrompt *>()) previous->close();
                window.ui()->overlay()->closeOverlay();
                QDesktopServices::setUrlHandler(QStringLiteral("https"), &window, "wtfmlShotNoBrowser");
                for (int i = 0; i < 3; ++i) QApplication::processEvents();
                if (auto *auth = window.findChild<AuthManager *>()) {
                    QMetaObject::invokeMethod(auth, "deviceCodeReady", Qt::DirectConnection, Q_ARG(QString, QStringLiteral("K7QX-M2PD")),
                                              Q_ARG(QUrl, QUrl(QStringLiteral("https://www.microsoft.com/link"))), Q_ARG(int, 900));
                    auto *prompt = window.findChild<MicrosoftLoginPrompt *>();
                    if (prompt != nullptr && prompt->isOpen() && shot.page == QStringLiteral("i184:copied"))
                        prompt->box()->buttonAt(1)->click();
                    if (shot.page == QStringLiteral("i184:failed"))
                        QMetaObject::invokeMethod(auth, "loginFailed", Qt::DirectConnection,
                                                  Q_ARG(QString, QCoreApplication::translate("AuthManager", "登录代码已过期，请重新登录。")));  // 英文样张也取译文
                }
                // 卡片淡入走完再拍。
                QEventLoop loop;
                QTimer::singleShot(Anim::overlayMs() + 150, &loop, &QEventLoop::quit);
                loop.exec();
            }
            if (shot.page.startsWith(QStringLiteral("i187:")) || shot.page.startsWith(QStringLiteral("i188:"))) {
                // 前一张（i183）留下的实例设置覆盖层先收掉，回到下载页。
                window.ui()->overlay()->closeOverlay();
                window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::downloadTabIndex());
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page == QStringLiteral("i187:detail")) {
                // CurseForge 上 MrCrayfish's Furniture Mod: Refurbished 26.2 的两个文件：显示名以换行开头。
                auto *detail = new ResourceDetailPage(&window);
                ResourceDetail::Header header;
                header.title = QStringLiteral("MrCrayfish's Furniture Mod: Refurbished");
                header.description = QStringLiteral("The next generation of MrCrayfish's Furniture Mod, redesigned from the ground up.");
                detail->setHeader(header);
                detail->setIcon(QPixmap());  // 开页那一刻图还没到：页头摆占位块（#188）
                QList<ResourceDetail::Group> groups;
                for (const QString &loader : {QStringLiteral("Fabric"), QStringLiteral("NeoForge")}) {
                    ResourceDetail::Group group;
                    group.title = loader + QStringLiteral(" 26.2");
                    group.expanded = true;
                    ResourceDetail::Row row;
                    row.key = loader;
                    row.title = QStringLiteral("\nMrCrayfish's Furniture Mod: Refurbished 1.0.25");
                    row.subText = loader + QStringLiteral(", refurbished_furniture-") + loader.toLower()
                                  + QStringLiteral("-26.2-1.0.25.jar, 更新于 4 个月前");
                    group.rows.append(row);
                    groups.append(group);
                }
                detail->setGroups(groups);
                window.ui()->overlay()->showPage(detail, header.title);
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page.startsWith(QStringLiteral("i188:"))) {
                // 下载页模组搜索结果：pending = 图标都还没到（占位块），loaded = 都到了（文字不动）。
                const int modRow = MainWindowUI::downloadCategoryKeys().indexOf(QStringLiteral("mod"));
                if (window.ui()->getDownloadCategoryList() != nullptr && modRow >= 0)
                    window.ui()->getDownloadCategoryList()->setCurrentRow(modRow);
                for (int i = 0; i < 3; ++i) QApplication::processEvents();
                if (QTreeWidget *tree = window.ui()->getDownloadResourceTree(QStringLiteral("mod"))) {
                    LoadingState::finish(tree);
                    tree->clear();
                    const bool loaded = shot.page == QStringLiteral("i188:loaded");
                    const QList<QPair<QString, QString>> hits{
                        {QStringLiteral("Fabric API"), QStringLiteral("modmuss50 / 2.9 亿")},
                        {QStringLiteral("Sodium"), QStringLiteral("jellysquid3 / 2.6 亿")},
                        {QStringLiteral("Iris Shaders"), QStringLiteral("coderbot / 2.0 亿")},
                        {QStringLiteral("Entity Culling"), QStringLiteral("tr7zw / 1.9 亿")},
                        {QStringLiteral("Cloth Config API"), QStringLiteral("shedaniel / 1.9 亿")},
                        {QStringLiteral("FerriteCore"), QStringLiteral("malte0811 / 1.7 亿")}};
                    const int column = MainWindowUI::versionTreeKeyColumn();
                    for (int i = 0; i < hits.size(); ++i) {
                        auto *item = new QTreeWidgetItem(tree);
                        item->setText(column, hits.at(i).first);
                        item->setData(column, MainWindowUI::rowSubTextRole(), hits.at(i).second);
                        new QTreeWidgetItem(item);  // 有孩子才画「展开」
                        item->setData(column, MainWindowUI::rowIconPendingRole(), !loaded);
                        if (loaded) {
                            // 第五条模拟取不到图标：换成默认图标（拼图）。
                            item->setData(column, MainWindowUI::rowIconRole(),
                                          i == 4 ? VersionIcons::puzzleMark(MainWindowUI::resourceTreeIconSize(), Theme::tokens().secondary)
                                                 : VersionIcons::isoBlock(i, MainWindowUI::resourceTreeIconSize()));
                            item->setData(column, MainWindowUI::rowIconArrivedRole(), QDateTime::currentMSecsSinceEpoch() - 60000);
                        }
                    }
                }
                for (int i = 0; i < 5; ++i) QApplication::processEvents();
            }
            if (shot.page == QStringLiteral("i168:install")) {
                // 提示与页头两颗按钮、底部导航的窗口内几何：overlap=1 就是叠上了。
                const auto rectOf = [&window](const char *name) {
                    const auto *w = window.findChild<QWidget *>(QLatin1String(name));
                    return w != nullptr && w->isVisible() ? QRect(w->mapTo(&window, QPoint(0, 0)), w->size()) : QRect();
                };
                const auto text = [](const QRect &r) {
                    return QStringLiteral("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
                };
                const auto *toast = window.findChild<QWidget *>(QStringLiteral("startNoticeToast"));
                const QRect notice = rectOf("startNoticeToast");
                const QRect source = rectOf(MainWindowUI::downloadSourceButtonName().toLatin1().constData());
                const QRect refresh = rectOf(MainWindowUI::downloadHeaderRefreshButtonName().toLatin1().constData());
                const QRect nav = rectOf(MainWindowUI::bottomBarName().toLatin1().constData());
                std::fprintf(stdout, "I168 %s toast=%s source=%s refresh=%s nav=%s overlap=%d text=%s\n",
                             qPrintable(shot.file), qPrintable(text(notice)), qPrintable(text(source)),
                             qPrintable(text(refresh)), qPrintable(text(nav)),
                             notice.intersects(source) || notice.intersects(refresh) || notice.intersects(nav),
                             toast != nullptr ? toast->accessibleName().toUtf8().constData() : "");
                std::fflush(stdout);
            }
            QPixmap shotImage = wizard != nullptr ? wizard->grab() : log != nullptr ? log->grab() : window.grab();
            if (openCombo != nullptr && openCombo->view() != nullptr && openCombo->view()->window()->isVisible()) {
                QWidget *popup = openCombo->view()->window();
                QPainter painter(&shotImage);
                painter.drawPixmap(window.mapFromGlobal(popup->mapToGlobal(QPoint(0, 0))), popup->grab());
                painter.end();
                std::fprintf(stdout, "I337 %s combo=%d,%d %dx%d popup=%d,%d %dx%d\n", qPrintable(shot.file),
                             openCombo->mapToGlobal(QPoint(0, 0)).x(), openCombo->mapToGlobal(QPoint(0, 0)).y(),
                             openCombo->width(), openCombo->height(), popup->x(), popup->y(), popup->width(), popup->height());
                std::fflush(stdout);
                openCombo->hidePopup();
            }
            if (wizard != nullptr) wizard->hide();
            if (shot.page.startsWith(QStringLiteral("edge"))) {
                // 真屏抓：widget.grab() 只有客户区的方角，看不到 DWM 圆角、系统边和窗外的衔接。
                QScreen *screen = window.screen();
                // 最大化只留上面 800 行：要看的是贴屏幕边那一圈有没有线。
                const QRect area = window.isMaximized() ? QRect(screen->geometry().topLeft(), QSize(screen->geometry().width(), 800))
                                                        : window.frameGeometry().adjusted(-24, -24, 24, 24);
                shotImage = screen->grabWindow(0, area.x() - screen->geometry().x(), area.y() - screen->geometry().y(),
                                               area.width(), area.height());
                QJsonObject numbers = frameNumbers(window);
                numbers.insert("file", shot.file);
                numbers.insert("grabArea", QJsonArray{area.x(), area.y(), area.width(), area.height()});
                std::fprintf(stdout, "EDGE %s\n", QJsonDocument(numbers).toJson(QJsonDocument::Compact).constData());
                std::fflush(stdout);
            }
            if (log != nullptr) { log->close(); log->deleteLater(); }
            // 账号下拉面板同理（也是 Qt::Popup）。
            if (auto *panel = window.findChild<QWidget *>(MainWindowUI::bottomBarPanelName()); panel != nullptr && panel->isVisible()) {
                QPainter painter(&shotImage);
                painter.drawPixmap(window.mapFromGlobal(panel->mapToGlobal(QPoint(0, 0))), panel->grab());
                panel->close();
            }
            // 智能体页的 ⋯ 菜单 / 实例下拉同理（Qt::Popup）。
            for (const char *name : {"agentMoreMenu", "agentInstanceMenu", "serverMenu"}) {
                if (auto *menu = window.findChild<QWidget *>(QLatin1String(name)); menu != nullptr && menu->isVisible()) {
                    QPainter painter(&shotImage);
                    painter.drawPixmap(window.mapFromGlobal(menu->mapToGlobal(QPoint(0, 0))), menu->grab());
                    menu->close();
                }
            }
            const bool saved = shotImage.save(root + QLatin1Char('/') + shot.file);
            report.append(QJsonObject{{"file", shot.file}, {"saved", saved}, {"width", window.width()},
                                      {"height", window.height()}, {"dpr", window.devicePixelRatioF()},
                                      {"maxWidth", window.maximumWidth()}, {"screenWidth", window.screen()->availableGeometry().width()},
                                      {"state", int(window.windowState())}});
            if (shot.page == QStringLiteral("i144:confirm")) {
                // 先让提示走「取消」（什么都不删），等它那层事件循环退出，再收底下的设置页。
                window.ui()->overlay()->evict();
                QTimer::singleShot(150, &window, [&window] { window.ui()->overlay()->closeOverlay(); });
            } else if (shot.page == QStringLiteral("i141")) {
                std::fprintf(stdout, "I141 %s promptOpen=%d\n", qPrintable(shot.file), window.ui()->overlay()->promptOpen());
                std::fflush(stdout);
                window.agentController()->cancelForTest();
                window.ui()->overlay()->dismiss();  // 走提示自己的 reject，嵌套循环随即退出
            } else if (!shot.page.isEmpty()) {
                while (window.ui()->overlay()->isOpen()) window.ui()->overlay()->closeOverlay();
            }
            if (shot.page.startsWith(QStringLiteral("i149:"))) {
                for (QWidget *candidate : window.findChildren<QWidget *>(QStringLiteral("taskCenterPromptWorkspace"))) {
                    candidate->deleteLater();
                }
            }
            if (shot.page.startsWith(QStringLiteral("i150:"))) {
                QDir(AppPaths::versionDir(QStringLiteral("i150-atm9"))).removeRecursively();
                window.refreshInstalledVersionsForTest();
            }
            if (shot.page == QStringLiteral("i168:install")) {
                // 排着的这一趟取消并从任务中心清掉，别带进后面的样张。
                if (auto *activity = window.findChild<ActivityCenterController *>()) {
                    for (const Tasks::TaskSnapshot &task : activity->tasks()->active())
                        if (task.targetId == QStringLiteral("新手生存")) activity->tasks()->cancel(task.id);
                    activity->tasks()->clearFinished();
                }
                window.seedDownloadInFlightForTest(false);
                if (auto *toast = window.findChild<QWidget *>(QStringLiteral("startNoticeToast"))) toast->hide();
            }
            if (shot.page.startsWith(QStringLiteral("i167-server:"))) {
                // 收表单回服务端版本列表（reject 不建任何东西）。
                if (auto *page = window.findChild<NewServerPage *>(MainWindowUI::newServerPageName())) page->reject();
            }
            if (shot.page.startsWith(QStringLiteral("i167:"))) {
                InstallPageController *page = nullptr;
                for (QObject *child : window.findChildren<QObject *>())
                    if (auto *typed = dynamic_cast<InstallPageController *>(child)) page = typed;
                if (auto *store = window.findChild<ResourceStore *>(); store != nullptr && page != nullptr) {
                    QObject::connect(store, &ResourceStore::versionsFinished, page,
                                     &InstallPageController::onFabricApiVersionsFinished);
                    store->setModrinthApiBaseOverride(QString());
                    page->backToVersionTree();
                }
            }
            if (shot.page.startsWith(QStringLiteral("toolbox"))) window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
            QTimer::singleShot(shot.page.isEmpty() ? 0 : 300, &window, step);
        });
    };
    QTimer::singleShot(1200, &window, step);
}

}  // namespace DesignShots
