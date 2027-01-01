// 设置页：顶部四个分段页签与单栏表单（最宽 720，居中）。
// 每个分组 = 小标题 + 一层极淡分组底（方案 B）；行 = 左标签右 220px 控件列，内容宽 < 600 时上下叠放；
// 输入失焦或回车即存，右上淡出「已保存」；折叠行用于「高级」和关于页的详细信息。
// 部件在 SettingsPageParts.*；这里只摆控件。
#include "MainWindowUI.hpp"
#include "util/RegionPolicy.hpp"
#include "HomeQuickLimit.hpp"
#include <QCoreApplication>
#include "InputSizing.hpp"

#include "Animations.hpp"
#include "AutoHeight.hpp"
#include "ElidedLabel.hpp"
#include "Glass.hpp"
#include "JvmMemoryHint.hpp"
#include "MemoryControls.hpp"
#include "MemorySlider.hpp"
#include "SettingsPageParts.hpp"
#include "Theme.hpp"
#include "ThemeAdvancedEditor.hpp"
#include "ThemeBackground.hpp"
#include "TitleBar.hpp"

#include <QApplication>
#include <QColor>
#include <QDesktopServices>
#include <QEvent>
#include <QFont>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QAbstractButton>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSlider>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QtGlobal>

#include "MainWindowPageLayout.hpp"
using namespace MainWindowPageLayout;
using SettingsParts::ExpandSection;
using SettingsParts::Placement;
using SettingsParts::RowSpec;
using SettingsParts::SettingsGroup;
using SettingsParts::sliderWithValue;

QWidget *MainWindowUI::setupSettingsTab() {
    QWidget *settingsTab = new ThemeBackground(Theme::Part::PageBackground, tabWidget);
    settingsTab->setObjectName(settingsTabName());
    setupSettingsPage(settingsTab);
    return settingsTab;
}

namespace {

struct SettingsPanel {
    QScrollArea *scroll = nullptr;
    QWidget *form = nullptr;
    QVBoxLayout *layout = nullptr;
};

/// 往堆叠页加一栏：一层滚动区（滚动条走现有动效），里面一块最宽 720、在窗口里居中的表单。
/// 加进去的顺序就是页签的顺序。
SettingsPanel addSettingsPanel(QStackedWidget *stack, const QString &key) {
    SettingsPanel panel;
    panel.scroll = new Theme::GutterScrollArea(stack);
    panel.scroll->setObjectName(MainWindowUI::settingsPanelName(key));
    panel.scroll->setWidgetResizable(true);
    panel.scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    panel.scroll->setFrameShape(QFrame::NoFrame);
    // 两侧留白放在 holder 上、表单本身限宽并居中（页头同样居中，左缘 = 页标题左缘）：窄窗时表单收窄，不会横向溢出。
    auto *holder = new QWidget(panel.scroll);
    holder->setObjectName(QStringLiteral("settingsHolder-") + key);
    auto *holderLayout = new QHBoxLayout(holder);
    holderLayout->setContentsMargins(Theme::pageInsetLeft(), 4, Theme::contentToScrollBarGap(), 40);
    panel.form = new QWidget(holder);
    panel.form->setObjectName(MainWindowUI::settingsFormName(key));
    panel.form->setMaximumWidth(MainWindowUI::settingsFormMaxWidth());
    panel.form->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    // 居中靠两侧弹簧，不靠对齐（带对齐的子项只拿 sizeHint 宽，表单会缩成内容那么窄）。
    holderLayout->addStretch(1);
    holderLayout->addWidget(panel.form, 1000);
    holderLayout->addStretch(1);
    panel.layout = new QVBoxLayout(panel.form);
    panel.layout->setContentsMargins(0, 0, 0, 0);
    panel.layout->setSpacing(22);
    panel.scroll->setWidget(holder);
    stack->addWidget(panel.scroll);
    return panel;
}

SettingsGroup *addGroup(const SettingsPanel &panel, const QString &title) {
    auto *group = new SettingsGroup(title, panel.form);
    panel.layout->addWidget(group);
    return group;
}

SettingsGroup *addFoldedGroup(const SettingsPanel &panel, const QString &title, const QString &key) {
    auto *section = new ExpandSection(title, panel.form);
    section->setObjectName(QStringLiteral("settingsGroup-") + key);
    panel.layout->addWidget(section);
    auto *group = new SettingsGroup(title, section, false);
    section->bodyLayout()->addWidget(group);
    return group;
}

SettingsParts::SettingsRow *addRow(SettingsGroup *group, const QString &label, QWidget *control,
                                   Placement placement = Placement::Column, const QString &help = QString(),
                                   const QString &tip = QString()) {
    return group->addRow(RowSpec{label, help, tip, placement, QString()}, control);
}

/// 开关行：勾选框自己画成 40×22 的开关，标签在左。
SettingsParts::SettingsRow *addSwitch(SettingsGroup *group, QCheckBox *check, const QString &label,
                                      const QString &help = QString(), const QString &tip = QString()) {
    Theme::markSwitch(check);
    check->setAccessibleDescription(help.isEmpty() ? tip : help);  // 给读屏与测试：这一项的按需说明
    return addRow(group, label, check, Placement::Natural, help, tip);
}

/// 按行摆一串控件（无外边距横排）。
QWidget *hbox(QWidget *parent, const QList<QWidget *> &items, int spacing = 8) {
    auto *box = new QWidget(parent);
    auto *layout = new QHBoxLayout(box);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(spacing);
    for (QWidget *item : items) layout->addWidget(item);
    return box;
}

QPushButton *textButton(const QString &text, QWidget *parent) {
    auto *button = new QPushButton(text, parent);
    Theme::markButton(button, Theme::ButtonKind::Ghost);
    QFont font = QApplication::font();  // 按钮用系统字（手写体只留品牌 / 主页大标题 / 页标题 / 空状态）
    font.setPixelSize(Theme::textSize(Theme::TextRole::Body));
    font.setWeight(QFont::Medium);
    button->setFont(font);
    return button;
}

QString updateActionText(MainWindowUI::UpdateAction action) {
    using Action = MainWindowUI::UpdateAction;
    switch (action) {
    case Action::Check: return QCoreApplication::translate("MainWindowSettingsPage", "检查更新");
    case Action::Download: return QCoreApplication::translate("MainWindowSettingsPage", "下载更新");
    case Action::Restart: return QCoreApplication::translate("MainWindowSettingsPage", "立即重启更新");
    case Action::OpenRelease: return QCoreApplication::translate("MainWindowSettingsPage", "打开发布页");
    case Action::None: break;
    }
    return {};
}
QString updateRetryText() { return QCoreApplication::translate("MainWindowSettingsPage", "重试"); }
QString updateHistoryText() { return QCoreApplication::translate("MainWindowSettingsPage", "版本记录"); }

}  // namespace

void MainWindowUI::setupSettingsPage(QWidget *page) {
    auto *pageLayout = new QVBoxLayout(page);
    pageLayout->setContentsMargins(0, 0, Theme::pageInsetRight(), 0);  // 滑条外缘 → 窗口右缘
    pageLayout->setSpacing(0);

    // ---- 页头：标题「设置」 + 5 个分段页签 + 右侧搜索（最宽 720，和表单同宽、同样居中） ----
    auto *header = new QWidget(page);
    header->setObjectName(pageHeaderName(QStringLiteral("settings")));
    auto *headerOuter = new QHBoxLayout(header);
    // 右边让出间隙 + 滚动条：表单在视口里居中，页头这样才和表单对齐。
    headerOuter->setContentsMargins(Theme::pageInsetLeft(), Theme::pageTitleInsetTop(),
                                    Theme::scrollBarGutterInset(), 14);
    auto *headInner = new QWidget(header);
    headInner->setMaximumWidth(settingsFormMaxWidth());
    headInner->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    headerOuter->addStretch(1);
    headerOuter->addWidget(headInner, 1000);
    headerOuter->addStretch(1);
    auto *headLayout = new QHBoxLayout(headInner);
    headLayout->setContentsMargins(0, 0, 0, 0);
    headLayout->setSpacing(20);

    auto *title = new QLabel(settingsPageTitle(), headInner);
    title->setObjectName(pageTitleName(QStringLiteral("settings")));
    markTextRole(title, Theme::pageTitleTextRoleValue());
    Theme::markDisplay(title, Theme::textFont(title->font(), Theme::TextRole::Display));  // 页标题：手写体 Light 26，字距 2
    headLayout->addWidget(title);

    settingsTabs = new SettingsParts::SlidingTabs(headInner);
    settingsTabs->setObjectName(settingsTabsName());
    for (const QString &text : settingsCategoryTexts()) settingsTabs->addTab(text);
    headLayout->addWidget(settingsTabs);
    headLayout->addStretch(1);

    auto *search = makeSearchEdit(headInner, settingsSearchEditName(),
                                  QCoreApplication::translate("MainWindowSettingsPage", "搜索设置"));
    search->setMinimumWidth(120);
    search->setMaximumWidth(240);
    search->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    headLayout->addWidget(search);
    pageLayout->addWidget(header);

    // ---- 页体：四页堆叠，各自一层滚动区 ----
    settingsCategoryStack = new QStackedWidget(page);
    settingsCategoryStack->setObjectName(settingsCategoryStackName());
    pageLayout->addWidget(settingsCategoryStack, 1);
    // 加页顺序 = settingsCategoryKeys() 的顺序 = 页签顺序（ui_check 逐页核）。
    setupSettingsLaunchPanel(settingsCategoryStack);
    setupSettingsLookPanel(settingsCategoryStack);
    setupSettingsDownloadPanel(settingsCategoryStack);
    setupSettingsAboutPanel(settingsCategoryStack);

    QObject::connect(settingsTabs, &SettingsParts::SlidingTabs::currentChanged, settingsCategoryStack,
                     [this](int index) {
                         if (index >= 0 && index < settingsCategoryStack->count())
                             settingsCategoryStack->setCurrentIndex(index);
                     });

    // 「账号与皮肤」窗的入口只在主页右上账号胶囊的浮层里；设置里不再有账户一节。
    // 这颗按钮留作隐藏的兼容入口（MainWindow / 验证工程按名字取它，直通同一个窗）。
    accountSkinSettingsButton = new QPushButton(accountSkinButtonText(), page);
    accountSkinSettingsButton->setObjectName(accountSkinSettingsButtonName());
    accountSkinSettingsButton->hide();

    // ---- 「已保存」：页面右上角；任一设置被用户改过后淡入 ----
    settingsSavedToast = new SettingsParts::SavedToast(page);
    SettingsParts::watchSaved(settingsCategoryStack, [toast = QPointer<SettingsParts::SavedToast>(settingsSavedToast)] {
        if (toast) toast->ping();
    });

    // ---- 搜索：按行名 / 分组名找，切到那一页并滚到那一行 ----
    const auto findSetting = [this](const QString &text) {
        const QString needle = text.trimmed();
        if (needle.isEmpty()) return;
        for (int i = 0; i < settingsCategoryStack->count(); ++i) {
            for (QLabel *label : settingsCategoryStack->widget(i)->findChildren<QLabel *>()) {
                const bool name = label->property("settingsItemLabel").toBool() ||
                                  label->property(Theme::textRolePropertyName().toUtf8().constData()).toString() ==
                                      Theme::sectionTitleTextRoleValue();
                if (!name || !label->text().contains(needle, Qt::CaseInsensitive)) continue;
                showSettingsCategory(settingsCategoryKeys().value(i), label->text());
                return;
            }
        }
    };
    QObject::connect(search, &QLineEdit::textChanged, search, findSetting);
    QObject::connect(search, &QLineEdit::returnPressed, search, [search, findSetting] { findSetting(search->text()); });
    settingsTabs->setCurrentIndex(0);
    settingsCategoryStack->setCurrentIndex(0);
}

bool MainWindowUI::showSettingsCategory(const QString &key, const QString &rowLabel) {
    const int index = settingsCategoryKeys().indexOf(key);
    if (index < 0 || settingsTabs == nullptr || settingsCategoryStack == nullptr) return false;
    settingsTabs->setCurrentIndex(index);
    settingsCategoryStack->setCurrentIndex(index);
    if (rowLabel.isEmpty()) return true;
    auto *scroll = qobject_cast<QScrollArea *>(settingsCategoryStack->widget(index));
    if (scroll == nullptr) return false;
    for (QLabel *label : scroll->findChildren<QLabel *>()) {
        const bool name = label->property("settingsItemLabel").toBool() ||
                          label->property(Theme::textRolePropertyName().toUtf8().constData()).toString() ==
                              Theme::sectionTitleTextRoleValue();
        if (!name || label->text() != rowLabel) continue;
        // 定位到折叠分组内的设置时先打开这一组。
        for (QWidget *w = label->parentWidget(); w != nullptr; w = w->parentWidget()) {
            if (auto *section = qobject_cast<ExpandSection *>(w)) section->setExpanded(true, false);
        }
        QWidget *target = label;
        while (target->parentWidget() != nullptr && !target->property("settingsItemRow").toBool() &&
               target->property("settingsSectionTitle").isNull())
            target = target->parentWidget();
        QTimer::singleShot(0, scroll, [scroll, target] { scroll->ensureWidgetVisible(target, 0, 24); });
        return true;
    }
    return false;
}

void MainWindowUI::setupSettingsLaunchPanel(QStackedWidget *stack) {
    const SettingsPanel panel = addSettingsPanel(stack, QStringLiteral("launch"));
    QWidget *form = panel.form;

    // ---------- 运行时 ----------
    SettingsGroup *runtime = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "运行时"));
    javaVersionCombo = new QComboBox(form);
    javaVersionCombo->setObjectName(javaVersionComboName());
    WheelGuard::install(javaVersionCombo);
    // 全局这一层挑中的 Java 对不上时直接报错，不替用户换也不问；实例层单独钉的 Java 对不上时会弹框问
    // 要不要改用匹配的（开关在「启动前」分组）。下拉框末尾的「Java 管理…」还会打开管理页。
    addRow(runtime, QCoreApplication::translate("MainWindowSettingsPage", "Java 版本"), javaVersionCombo,
           Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "作为默认 Java。实例可单独选择自动匹配或指定路径。"));

    // ---------- 内存 ----------
    SettingsGroup *memory = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "内存"));
    memoryModeCombo = new QComboBox(form);
    memoryModeCombo->setObjectName(memoryModeComboName());
    memoryModeCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "自动分配"), true);
    memoryModeCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "手动分配"), false);
    memoryModeCombo->setCurrentIndex(1);
    WheelGuard::install(memoryModeCombo);
    addRow(memory, QCoreApplication::translate("MainWindowSettingsPage", "分配方式"), memoryModeCombo, Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "实例和服务端选择「跟随全局」时使用此设置。"));
    QLabel *jvmMemoryHint = nullptr;
    {
        // 「最大内存」= 一根条 + 一个数字框（条是主入口，框用来打精确值）。
        auto *box = new QWidget(form);
        auto *boxLayout = new QVBoxLayout(box);
        boxLayout->setContentsMargins(0, 0, 0, 0);
        boxLayout->setSpacing(4);
        auto *line = new QWidget(box);
        auto *lineLayout = new QHBoxLayout(line);
        lineLayout->setContentsMargins(0, 0, 0, 0);
        memoryMaxSlider = new MemorySlider(line);
        memoryMaxSlider->setObjectName(memoryMaxSliderName());
        memoryMaxSpin = new QSpinBox(line);
        memoryMaxSpin->setObjectName(memoryMaxSpinName());
        MemoryControls::addTo(lineLayout, memoryMaxSlider, memoryMaxSpin, memoryLimitMaxMb(),
                              QCoreApplication::translate("MainWindowSettingsPage", "最大内存"));
        boxLayout->addWidget(line);
        // 文字由 MainWindow 填（系统总内存 / 可用 / 当前用量）；先给占位，免得空标签把行高压成 0。
        // 说明可能长到一行放不下：换行显示整句，不用省略号截掉。
        auto *hint = new QLabel(box);
        hint->setText(QCoreApplication::translate("MainWindowSettingsPage", "正在读取系统内存…"));
        hint->setWordWrap(true);
        QFont hintFont = hint->font();
        hintFont.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
        hint->setFont(hintFont);
        markTextRole(hint, Theme::secondaryTextRoleValue());
        hint->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        hint->setObjectName(memoryHintName());
        boxLayout->addWidget(hint);
        memoryHint = hint;
        jvmMemoryHint = JvmMemoryHint::create(box, QStringLiteral("globalJvmMemoryHint"));
        boxLayout->addWidget(jvmMemoryHint);
        addRow(memory, QCoreApplication::translate("MainWindowSettingsPage", "最大内存"), box, Placement::Wide);
    }
    // 「最小内存」（-Xms）不在界面上：值照旧存在设置里（默认 1024 MB，命令行照发）。

    // ---------- 游戏窗口 ----------
    SettingsGroup *windowGroup = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "游戏窗口"));
    gameWindowModeCombo = new QComboBox(form);
    gameWindowModeCombo->setObjectName(gameWindowModeComboName());
    WheelGuard::install(gameWindowModeCombo);
    addRow(windowGroup, QCoreApplication::translate("MainWindowSettingsPage", "窗口模式"), gameWindowModeCombo,
           Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "只作用于游戏窗口，不影响启动器窗口；下次启动游戏生效。"));
    {
        gameWindowWidthSpin = new QSpinBox(form);
        gameWindowWidthSpin->setObjectName(gameWindowWidthSpinName());
        gameWindowWidthSpin->setRange(windowMinWidth(), windowMaxWidth());
        gameWindowWidthSpin->setSingleStep(windowSizeStep());
        gameWindowWidthSpin->setSuffix(QStringLiteral(" px"));
        gameWindowWidthSpin->setFixedWidth(kWindowSizeSpinWidth + 22);
        gameWindowWidthSpin->setToolTip(QCoreApplication::translate("MainWindowSettingsPage", "宽度（像素）"));
        WheelGuard::install(gameWindowWidthSpin);
        gameWindowSizeTimesLabel = new QLabel(QStringLiteral("×"), form);
        gameWindowSizeTimesLabel->setObjectName(gameWindowSizeTimesLabelName());
        gameWindowHeightSpin = new QSpinBox(form);
        gameWindowHeightSpin->setObjectName(gameWindowHeightSpinName());
        gameWindowHeightSpin->setRange(windowMinHeight(), windowMaxHeight());
        gameWindowHeightSpin->setSingleStep(windowSizeStep());
        gameWindowHeightSpin->setSuffix(QStringLiteral(" px"));
        gameWindowHeightSpin->setFixedWidth(kWindowSizeSpinWidth + 22);
        gameWindowHeightSpin->setToolTip(QCoreApplication::translate("MainWindowSettingsPage", "高度（像素）"));
        WheelGuard::install(gameWindowHeightSpin);
        // 「恢复默认」（UI 问题 #11）：回到出厂的那一对 854×480。风格、尺寸照 155 那颗
        // （设置·个性化·外观里的「启动器窗口大小 · 恢复默认」），摆在这一行最右边。
        gameWindowSizeResetButton = new QPushButton(QCoreApplication::translate("MainWindowSettingsPage", "恢复默认"), form);
        gameWindowSizeResetButton->setObjectName(gameWindowSizeResetButtonName());
        Theme::markButton(gameWindowSizeResetButton, Theme::ButtonKind::Neutral);
        // 点一下就把两个框设回默认值。**刻意不挡信号**：这两个框的 valueChanged 就是落盘那条线
        // （MainWindow::onGameWindowSizeChanged），挡掉就成了"框里变了、盘上没变"。
        // 一次点两框会写两趟，值是同一个终态，代价可以接受。
        QObject::connect(gameWindowSizeResetButton, &QPushButton::clicked, gameWindowSizeResetButton, [this] {
            gameWindowWidthSpin->setValue(windowDefaultWidth());
            gameWindowHeightSpin->setValue(windowDefaultHeight());
        });
        // 值一变就重算置灰。窗口模式（最大化）那一侧由 MainWindow 调 syncGameWindowSizeResetButton()。
        const auto syncReset = [this](int) { syncGameWindowSizeResetButton(); };
        QObject::connect(gameWindowWidthSpin, &QSpinBox::valueChanged, gameWindowWidthSpin, syncReset);
        QObject::connect(gameWindowHeightSpin, &QSpinBox::valueChanged, gameWindowHeightSpin, syncReset);
        addRow(windowGroup, QCoreApplication::translate("MainWindowSettingsPage", "窗口大小"),
               hbox(form, {gameWindowWidthSpin, gameWindowSizeTimesLabel, gameWindowHeightSpin,
                           gameWindowSizeResetButton}, kWindowSizeRowSpacing),
               Placement::Natural,
               QCoreApplication::translate("MainWindowSettingsPage", "可直接输入像素数值；游戏可能沿用自身保存的尺寸。"),
               QCoreApplication::translate("MainWindowSettingsPage", "退出全屏后使用此尺寸。"));
        syncGameWindowSizeResetButton();
    }

    // ---------- 运行与日志 ----------
    SettingsGroup *runGroup = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "运行与日志"));
    launcherBehaviourCombo = new QComboBox(form);
    launcherBehaviourCombo->setObjectName(launcherBehaviourComboName());
    WheelGuard::install(launcherBehaviourCombo);
    addRow(runGroup, QCoreApplication::translate("MainWindowSettingsPage", "启动后"), launcherBehaviourCombo, Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "隐藏启动器仅隐藏窗口，游戏不受影响。"));
    gameLogWindowModeCombo = new QComboBox(form);
    gameLogWindowModeCombo->setObjectName(gameLogWindowModeComboName());
    WheelGuard::install(gameLogWindowModeCombo);
    addRow(runGroup, gameLogWindowModeRowText(), gameLogWindowModeCombo, Placement::Column,
           gameLogWindowModeHelpText());
    processPriorityCombo = new QComboBox(form);
    processPriorityCombo->setObjectName(processPriorityComboName());
    WheelGuard::install(processPriorityCombo);
    addRow(runGroup, QCoreApplication::translate("MainWindowSettingsPage", "进程优先级"), processPriorityCombo, Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "提高进程优先级可能影响其他程序。"));

    // ---------- 服务端控制台 ----------
    SettingsGroup *serverConsoleGroup =
        addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "服务端控制台"));
    serverConsoleStyleCombo = new QComboBox(form);
    serverConsoleStyleCombo->setObjectName(serverConsoleStyleComboName());
    WheelGuard::install(serverConsoleStyleCombo);
    addRow(serverConsoleGroup, serverConsoleStyleRowText(), serverConsoleStyleCombo, Placement::Column);
    serverConsoleBehaviorCombo = new QComboBox(form);
    serverConsoleBehaviorCombo->setObjectName(serverConsoleBehaviorComboName());
    WheelGuard::install(serverConsoleBehaviorCombo);
    addRow(serverConsoleGroup, serverConsoleBehaviorRowText(), serverConsoleBehaviorCombo, Placement::Column);

    // ---------- 启动前 ----------
    SettingsGroup *beforeLaunch = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "启动前"));
    javaWarnMismatchCheck = new QCheckBox(javaWarnMismatchRowText(), form);
    javaWarnMismatchCheck->setObjectName(javaWarnMismatchCheckName());
    addSwitch(beforeLaunch, javaWarnMismatchCheck, javaWarnMismatchRowText(),
              QCoreApplication::translate("MainWindowSettingsPage", "停用提醒后，Java 与游戏版本不兼容时仍可能启动失败。"));
    warnDuplicateLaunchCheck = new QCheckBox(warnDuplicateLaunchCheckText(), form);
    warnDuplicateLaunchCheck->setObjectName(warnDuplicateLaunchCheckName());
    addSwitch(beforeLaunch, warnDuplicateLaunchCheck, warnDuplicateLaunchRowText(),
              QCoreApplication::translate("MainWindowSettingsPage", "再次启动同一实例时询问。"));
    warnWorldLossCheck = new QCheckBox(warnWorldLossCheckText(), form);
    warnWorldLossCheck->setObjectName(warnWorldLossCheckName());
    addSwitch(beforeLaunch, warnWorldLossCheck, warnWorldLossRowText(),
              QCoreApplication::translate("MainWindowSettingsPage", "同时运行可能损坏存档。"));

    // ---------- 高级：JVM 参数 ----------
    auto *advanced = new ExpandSection(QCoreApplication::translate("MainWindowSettingsPage", "高级"), form);
    advanced->setObjectName(QStringLiteral("settingsAdvanced-launch"));
    panel.layout->addWidget(advanced);
    SettingsGroup *jvm = new SettingsGroup(QCoreApplication::translate("MainWindowSettingsPage", "JVM 参数"), advanced);
    advanced->bodyLayout()->addWidget(jvm);
    garbageCollectorCombo = new QComboBox(form);
    garbageCollectorCombo->setObjectName(garbageCollectorComboName());
    WheelGuard::install(garbageCollectorCombo);
    addRow(jvm, QCoreApplication::translate("MainWindowSettingsPage", "垃圾回收器"), garbageCollectorCombo,
           Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "ZGC 需要 Java 15 及以上，ShenandoahGC 需要 Java 17 及以上；不支持的版本会跳过。"));
    extraJvmArgsEdit = new QPlainTextEdit(form);
    extraJvmArgsEdit->setObjectName(extraJvmArgsEditName());
    QObject::connect(extraJvmArgsEdit, &QPlainTextEdit::textChanged, jvmMemoryHint,
                     [edit = extraJvmArgsEdit, jvmMemoryHint] {
        JvmMemoryHint::update(jvmMemoryHint, edit->toPlainText(), false);
    });
    extraJvmArgsEdit->setPlaceholderText(QStringLiteral("-XX:+UseG1GC -XX:MaxGCPauseMillis=50"));
    {
        QFont mono(QStringLiteral("Cascadia Mono"));
        mono.setStyleHint(QFont::Monospace);
        mono.setPixelSize(13);
        extraJvmArgsEdit->setFont(mono);
    }
    AutoHeight::install(extraJvmArgsEdit, kJvmArgsEditHeight);  // 随行数撑高，由本页滚动
    // 失焦（或 Ctrl+Enter）即存：边打字边存会把半条参数写进命令行。
    extraJvmArgsCommit = new SettingsParts::CommitOnFocusOut(extraJvmArgsEdit);
    addRow(jvm, QCoreApplication::translate("MainWindowSettingsPage", "全局额外参数"), extraJvmArgsEdit, Placement::Wide,
           QCoreApplication::translate("MainWindowSettingsPage", "实例自定义的额外参数会替换这里的全部参数。追加参数最后生效。"));

    // 「启动包装器」：在 java 前面插一条命令与它的参数（BepInEx / 性能采样器 / 启动脚本
    // 那一类）。空着 = 不插，启动命令与从前逐字一致。
    //
    // 和上面那一格同一个提交时机（失焦 / Ctrl+Enter）：包装参数是**直接拼进命令行**的东西，
    // 半截输进去的一次启动会拿一个拆不开的包装器去起进程。
    launchWrapperEdit = new QLineEdit(form);
    launchWrapperEdit->setObjectName(launchWrapperEditName());
    launchWrapperEdit->setPlaceholderText(QStringLiteral("\"D:/tools/wrapper.exe\" --flag"));
    InputSizing::longValue(launchWrapperEdit, "启动包装器：程序与参数，长度不定");  // i18n-ignore
    launchWrapperCommit = new SettingsParts::CommitOnFocusOut(launchWrapperEdit);
    addRow(jvm, QCoreApplication::translate("MainWindowSettingsPage", "启动包装器"), launchWrapperEdit,
           Placement::Wide,
           QCoreApplication::translate("MainWindowSettingsPage",
                                       "在 Java 命令前插入。含空格的路径要加双引号，留空表示不包装。"));

    SettingsGroup *data = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "启动器数据"));
    exportLauncherLogButton = new QPushButton(QCoreApplication::translate("MainWindowSettingsPage", "导出日志…"), form);
    exportLauncherLogButton->setObjectName(QStringLiteral("exportLauncherLogButton"));
    Theme::markButton(exportLauncherLogButton, Theme::ButtonKind::Accent);
    addRow(data, QCoreApplication::translate("MainWindowSettingsPage", "启动器日志"), exportLauncherLogButton,
           Placement::Natural, QCoreApplication::translate("MainWindowSettingsPage",
               "反馈问题时请附上此文件。"));
    manageStorageButton = new QPushButton(QCoreApplication::translate("MainWindowSettingsPage", "管理存储空间…"), form);
    manageStorageButton->setObjectName(QStringLiteral("manageStorageButton"));
    Theme::markButton(manageStorageButton, Theme::ButtonKind::Accent);
    addRow(data, QCoreApplication::translate("MainWindowSettingsPage", "存储空间"), manageStorageButton,
           Placement::Natural, QCoreApplication::translate("MainWindowSettingsPage", "查看缓存、临时文件与恢复数据的大小，按类别清理。"));
    {
        // 「自动清理旧备份」（#519）：默认开。checked 状态由 MainWindow 灌（值在 LauncherSettings）。
        auto *autoClean = new QCheckBox(
            QCoreApplication::translate("MainWindowSettingsPage", "自动清理旧备份"), form);
        autoClean->setObjectName(QStringLiteral("autoCleanProgramBackupsCheck"));
        addSwitch(data, autoClean, QCoreApplication::translate("MainWindowSettingsPage", "自动清理旧备份"),
                  QCoreApplication::translate("MainWindowSettingsPage",
                                              "启动时删除程序自己创建且超过 7 天的备份（还原前、升级前和智能体操作前的那几份）。"));
        autoCleanProgramBackupsCheck = autoClean;
    }
    firstRunTestButton = new QPushButton(QCoreApplication::translate("MainWindowSettingsPage", "打开测试窗口"), form);
    firstRunTestButton->setObjectName(QStringLiteral("firstRunTestButton"));
    Theme::markButton(firstRunTestButton, Theme::ButtonKind::Accent);
    addRow(data, QCoreApplication::translate("MainWindowSettingsPage", "首次使用测试"), firstRunTestButton,
           Placement::Natural, QCoreApplication::translate("MainWindowSettingsPage", "在独立窗口中使用空白设置、账号和游戏目录。"));
    panel.layout->addStretch(1);
}

void MainWindowUI::setupSettingsLookPanel(QStackedWidget *stack) {
    const SettingsPanel panel = addSettingsPanel(stack, QStringLiteral("look"));
    QWidget *form = panel.form;

    // ---------- 主题 ----------
    // 这里只搭控件。改完立刻生效也立刻落盘（改规格 → 落盘 → Theme::apply()）在 MainWindow::applyThemeSpec()。
    SettingsGroup *theme = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "主题"));
    themePresetCombo = new QComboBox(form);
    themePresetCombo->setObjectName(themePresetComboName());
    for (const QString &id : Theme::presetIds()) themePresetCombo->addItem(Theme::presetName(id), id);
    addRow(theme, themePresetRowText(), themePresetCombo, Placement::Column, QString(),
           QCoreApplication::translate("MainWindowSettingsPage", "可选择固定主题或跟随系统。"));
    {
        // 磨砂：总开关 + 材质（亚克力 / 云母 / 风景底）+ 两条强度。关掉 = 纯色令牌。
        auto *glass = new QCheckBox(QCoreApplication::translate("MainWindowSettingsPage", "磨砂效果"), form);
        glass->setObjectName(glassEffectCheckName());
        glass->setChecked(Glass::mode() != Glass::Mode::Solid);
        addSwitch(theme, glass, QCoreApplication::translate("MainWindowSettingsPage", "磨砂效果"), QCoreApplication::translate("MainWindowSettingsPage", "关闭可降低显卡占用。"));

        auto *materialBox = new QWidget(form);
        auto *materialLayout = new QVBoxLayout(materialBox);
        materialLayout->setContentsMargins(0, 0, 0, 0);
        materialLayout->setSpacing(4);
        auto *material = new QWidget(materialBox);
        material->setObjectName(QStringLiteral("backdropModeSegments"));
        auto *segLayout = new QHBoxLayout(material);
        segLayout->setContentsMargins(3, 3, 3, 3);
        segLayout->setSpacing(2);
        QList<QPushButton *> segments;
        for (Glass::Mode m : {Glass::Mode::Acrylic, Glass::Mode::Mica, Glass::Mode::Scene}) {
            auto *segment = new QPushButton(Glass::modeShortName(m), material);
            segment->setProperty("glassMode", int(m));
            segLayout->addWidget(segment);
            segments.append(segment);
        }
        Theme::markSegmented(material, segments);
        const auto currentMode = [segments]() {
            for (QPushButton *segment : segments)
                if (segment->isChecked()) return Glass::Mode(segment->property("glassMode").toInt());
            return Glass::Mode::Scene;
        };
        bool picked = false;
        for (QPushButton *segment : segments) {
            if (segment->property("glassMode").toInt() == int(Glass::mode())) {
                segment->setChecked(true);
                picked = true;
            }
        }
        if (!picked) segments.last()->setChecked(true);
        material->setEnabled(glass->isChecked());
        auto *reason = new QLabel(materialBox);
        reason->setObjectName(QStringLiteral("backdropFallbackLabel"));
        reason->setWordWrap(true);
        const auto refreshReason = [reason]() {
            QPalette p = reason->palette();
            p.setColor(QPalette::WindowText, p.color(QPalette::PlaceholderText));
            reason->setPalette(p);
            reason->setText(Glass::fallbackReason());
            reason->setVisible(!reason->text().isEmpty());
        };
        const auto apply = [glass, material, currentMode, refreshReason]() {
            material->setEnabled(glass->isChecked());
            Glass::setMode(glass->isChecked() ? currentMode() : Glass::Mode::Solid);
            refreshReason();
        };
        QObject::connect(glass, &QCheckBox::toggled, glass, apply);
        for (QPushButton *segment : segments) QObject::connect(segment, &QPushButton::clicked, segment, apply);
        refreshReason();
        Theme::follow(reason, refreshReason);
        materialLayout->addWidget(material);
        materialLayout->addWidget(reason);
        addRow(theme, QCoreApplication::translate("MainWindowSettingsPage", "材质"), materialBox, Placement::Column, QCoreApplication::translate("MainWindowSettingsPage", "亚克力、云母需 Windows 11。"));
    }
    {
        // 着色 / 模糊强度：拖完才存（拖的过程中不重建）。
        const auto makeStrength = [form](const QString &name, int value, auto setter) {
            auto *slider = new QSlider(Qt::Horizontal, form);
            slider->setObjectName(name);
            slider->setRange(0, 100);
            slider->setValue(value);
            WheelGuard::install(slider);
            QObject::connect(slider, &QSlider::sliderReleased, slider, [slider, setter]() { setter(slider->value()); });
            QObject::connect(slider, &QSlider::valueChanged, slider, [slider, setter](int v) {
                if (!slider->isSliderDown()) setter(v);
            });
            return slider;
        };
        const auto addStrength = [&](const QString &label, const QString &name, int value, auto setter,
                                     const QString &help, const QString &tip) {
            QSlider *slider = makeStrength(name, value, setter);
            auto *valueLabel = new QLabel(themePercentText(value), form);
            valueLabel->setObjectName(name + QStringLiteral("Value"));
            QObject::connect(slider, &QSlider::valueChanged, valueLabel,
                             [valueLabel](int v) { valueLabel->setText(themePercentText(v)); });
            addRow(theme, label, sliderWithValue(slider, valueLabel, form), Placement::Column, help, tip);
        };
        addStrength(QCoreApplication::translate("MainWindowSettingsPage", "着色强度"), QStringLiteral("backdropTintSlider"), Glass::tintStrength(),
                    [](int v) { Glass::setTintStrength(v); }, QCoreApplication::translate("MainWindowSettingsPage", "过淡时自动加深以保证可读。"), QString());
        addStrength(QCoreApplication::translate("MainWindowSettingsPage", "模糊强度"), QStringLiteral("backdropBlurSlider"), Glass::blurStrength(),
                    [](int v) { Glass::setBlurStrength(v); }, QString(), QCoreApplication::translate("MainWindowSettingsPage", "仅风景底可调。"));
    }
    {
        // 主题色（标题栏 / 选中标记 / 主要操作按钮）：色块 + 恢复默认。
        themeAccentButton = new QPushButton(form);
        themeAccentButton->setObjectName(themeAccentButtonName());
        themeAccentButton->setFixedSize(themeSwatchWidth(), themeSwatchHeight());
        Theme::markColorSwatch(themeAccentButton, Theme::current().accent);
        themeAccentResetButton = new QPushButton(themeAccentResetText(), form);
        themeAccentResetButton->setObjectName(themeAccentResetName());
        Theme::markButton(themeAccentResetButton, Theme::ButtonKind::Ghost);
        themeAccentResetButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        addRow(theme, themeAccentRowText(), hbox(form, {themeAccentButton, themeAccentResetButton}, themeSwatchRowSpacing()),
               Placement::Natural);
    }
    {
        themeTextOpacitySlider = new QSlider(Qt::Horizontal, form);
        themeTextOpacitySlider->setObjectName(themeTextOpacitySliderName());
        themeTextOpacitySlider->setRange(0, 100);
        themeTextOpacitySlider->setValue(Theme::current().textOpacity);
        themeTextOpacityPercent = new QLabel(themePercentText(Theme::current().textOpacity), form);
        themeTextOpacityPercent->setObjectName(themeTextOpacityPercentName());
        addRow(theme, themeTextOpacityRowText(), sliderWithValue(themeTextOpacitySlider, themeTextOpacityPercent, form));
    }

    // ---------- 背景图（一块底一组） ----------
    // 挑图那一下不是记用户那个路径：文件会被拷进数据目录。这里只摆控件，收图和落盘在 MainWindow。
    const auto addImageGroup = [&](Theme::Part part, const QString &groupTitle) {
        const QString key = Theme::partKey(part);
        SettingsGroup *group = addGroup(panel, groupTitle);
        ThemeImageRow widgets;
        widgets.partKey = key;
        widgets.choose = new QPushButton(themeImageChooseText(), form);
        widgets.choose->setObjectName(themeImageChooseName(key));
        Theme::markButton(widgets.choose, Theme::ButtonKind::Accent);
        widgets.choose->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        widgets.clear = new QPushButton(themeImageClearText(), form);
        widgets.clear->setObjectName(themeImageClearName(key));
        Theme::markButton(widgets.clear, Theme::ButtonKind::Neutral);
        widgets.clear->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        widgets.state = new ElidedLabel(form);
        widgets.state->setText(themeImageNoneText());
        widgets.state->setObjectName(themeImageStateName(key));
        // 状态那一句和两颗按钮一起站到行的右边：长度封顶，长文件名在这一格里省略号收尾，
        // 全文在悬停提示里（`ThemeSettingsController::refreshImages()` 灌的那一条）。
        widgets.state->setMaximumWidth(themeImageStateWidth());
        auto *imageBox = new QWidget(form);
        auto *imageLayout = new QHBoxLayout(imageBox);
        imageLayout->setContentsMargins(0, 0, 0, 0);
        imageLayout->setSpacing(themeImageRowSpacing());
        imageLayout->addWidget(widgets.state, 0, Qt::AlignVCenter);
        imageLayout->addWidget(widgets.choose, 0, Qt::AlignVCenter);
        imageLayout->addWidget(widgets.clear, 0, Qt::AlignVCenter);
        // 「图片」这一行不给 ⓘ（UI 问题 #21）：原来那颗 i 的悬停内容是「哪几页铺这张图」，
        // 删掉之后那一句也不再传进来（`scope` 参数随之取消）。
        addRow(group, QCoreApplication::translate("MainWindowSettingsPage", "图片"), imageBox, Placement::Natural,
               QCoreApplication::translate("MainWindowSettingsPage", "会复制到启动器数据目录。"));

        widgets.fit = new QComboBox(form);
        widgets.fit->setObjectName(themeImageFitName(key));
        for (int i = 0; i < Theme::imageFitCount(); ++i) {
            const auto fit = static_cast<Theme::ImageFit>(i);
            widgets.fit->addItem(Theme::imageFitName(fit), Theme::imageFitKey(fit));
        }
        addRow(group, QCoreApplication::translate("MainWindowSettingsPage", "显示方式"), widgets.fit);
        widgets.opacity = new QSlider(Qt::Horizontal, form);
        widgets.opacity->setObjectName(themeImageOpacityName(key));
        widgets.opacity->setRange(0, 100);
        widgets.opacity->setValue(100);
        widgets.percent = new QLabel(themeImagePercentText(100), form);
        widgets.percent->setObjectName(themeImagePercentName(key));
        addRow(group, QCoreApplication::translate("MainWindowSettingsPage", "不透明度"), sliderWithValue(widgets.opacity, widgets.percent, form));
        m_themeImageRows.append(widgets);
    };
    addImageGroup(Theme::Part::PageBackground, QCoreApplication::translate("MainWindowSettingsPage", "背景图"));

    // ---------- 外观 ----------
    // NOTE: 「主页标题」那一格没有了（UI 问题 #3）：条上那行字固定是商标 `TitleBar::defaultBrandText()`，
    // 不给用户改，也就不留这一项。
    SettingsGroup *look = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "外观"));
    // 「恢复默认」点了做什么在 MainWindow（要顺手存盘）；置灰跟着窗口大小走（setupUi 末尾那个监视器）。
    windowSizeResetButton = new QPushButton(QCoreApplication::translate("MainWindowSettingsPage", "恢复默认"), form);
    windowSizeResetButton->setObjectName(windowSizeResetButtonName());
    Theme::markButton(windowSizeResetButton, Theme::ButtonKind::Neutral);
    addRow(look, QCoreApplication::translate("MainWindowSettingsPage", "启动器窗口大小"), windowSizeResetButton, Placement::Natural,
           QCoreApplication::translate("MainWindowSettingsPage", "启动时按上次关闭时的大小打开。"),
           QCoreApplication::translate("MainWindowSettingsPage", "默认 %1×%2，最小 %3×%4。")
               .arg(kMainWindowDefaultWidth).arg(kMainWindowDefaultHeight).arg(kMainWindowMinWidth).arg(kMainWindowMinHeight));
    // 「启动时打开」（#432 §2.4）：itemData 是 `Launcher/StartupView` 存的记号 full / hud，选中与落盘在 MainWindow。
    startupViewCombo = new QComboBox(form);
    startupViewCombo->setObjectName(startupViewComboName());
    startupViewCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "完整界面"), QStringLiteral("full"));
    startupViewCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "HUD"), QStringLiteral("hud"));
    WheelGuard::install(startupViewCombo);
    addRow(look, QCoreApplication::translate("MainWindowSettingsPage", "启动时打开"), startupViewCombo, Placement::Column);
    {
        // 切换界面语言后，重启以重建界面控件。
        languageCombo = new QComboBox(form);
        languageCombo->setObjectName(languageComboName());
        languageCombo->addItem(QCoreApplication::translate("MainWindowUI", "跟随系统"),
                               QStringLiteral("system"));
        languageCombo->addItem(QStringLiteral("简体中文"), QStringLiteral("zh_CN"));  // i18n-ignore
        languageCombo->addItem(QStringLiteral("English"), QStringLiteral("en"));
        WheelGuard::install(languageCombo);
        addRow(look, QCoreApplication::translate("MainWindowUI", "语言"), languageCombo,
               Placement::Column);
    }
    {
        auto *colors = new QCheckBox(QCoreApplication::translate("MainWindowSettingsPage", "日志颜色显示"), form);
        colors->setObjectName(QStringLiteral("logColorsCheck"));
        colors->setChecked(QSettings().value(QStringLiteral("Look/LogColors"), true).toBool());
        QObject::connect(colors, &QCheckBox::toggled, colors,
                         [](bool enabled) { QSettings().setValue(QStringLiteral("Look/LogColors"), enabled); });
        addSwitch(look, colors, QCoreApplication::translate("MainWindowSettingsPage", "日志颜色"), QCoreApplication::translate("MainWindowSettingsPage", "对新日志窗口生效。"));
    }
    {
        const QString label = QCoreApplication::translate("MainWindowSettingsPage", "减少动态效果");
        auto *reduce = new QCheckBox(label, form);
        reduce->setObjectName(QStringLiteral("reduceMotionCheck"));
        reduce->setChecked(Anim::reduceMotionSetting());
        QObject::connect(reduce, &QCheckBox::toggled, reduce, &Anim::setReduceMotionSetting);
        addSwitch(look, reduce, label, QCoreApplication::translate(
            "MainWindowSettingsPage", "开关窗口、切换页面和展开内容时跳过过渡动画。"));
    }
    {
        auto *hide = new QCheckBox(QCoreApplication::translate("MainWindowSettingsPage", "隐藏服务器地址"), form);
        hide->setObjectName(QStringLiteral("hideServerAddressCheck"));
        hide->setChecked(QSettings().value(QStringLiteral("Look/HideServerAddress"), false).toBool());
        QObject::connect(hide, &QCheckBox::toggled, hide,
                         [](bool enabled) { QSettings().setValue(QStringLiteral("Look/HideServerAddress"), enabled); });
        addSwitch(look, hide, QCoreApplication::translate("MainWindowSettingsPage", "隐藏服务器地址"),
                  QCoreApplication::translate("MainWindowSettingsPage", "实例设置的服务器列表中，域名只显示每段首字母，IP 只显示前两段。"));
    }
    {
        // 「每日一言」：默认开。checked 状态由 MainWindow 灌（值在 LauncherSettings，
        // 和上面「日志颜色」那种自己落盘的不一样 —— 它还要驱动主页那一行）。
        auto *quote = new QCheckBox(QCoreApplication::translate("MainWindowSettingsPage", "每日一言"), form);
        quote->setObjectName(dailyQuoteCheckName());
        addSwitch(look, quote, QCoreApplication::translate("MainWindowSettingsPage", "每日一言"),
                  QCoreApplication::translate("MainWindowSettingsPage", "每天从 hitokoto 和 "
                                                                        "ZenQuotes（zenquotes.io）获取一句，"
                                                                        "不附带个人信息；关闭后不发起请求。"));
        dailyQuoteCheck = quote;
    }

    // NOTE: 「版本名格式」那一组（自定义名 / 版本名 / 加载器名 / 加载器版本四个开关）在
    // UI 问题 #14 里撤掉了：显示名固定按出厂那一份拼（见 manage/VersionDisplay.hpp）。

    // ---------- 主页快速启动 ----------
    SettingsGroup *quick = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "主页快速启动"));
    const auto addCount = [&](const QString &label, const QString &name, QSpinBox **out) {
        auto *spin = new QSpinBox(form);
        spin->setObjectName(name);
        spin->setRange(0, kHomeQuickMaxCount);
        spin->setSuffix(QCoreApplication::translate("MainWindowSettingsPage", " 个"));
        spin->setSpecialValueText(QCoreApplication::translate("MainWindowSettingsPage", "隐藏"));  // 0 直接显示「隐藏」
        WheelGuard::install(spin);
        // 0–kHomeQuickMaxCount 的小整数：「− 值 +」步进器（值仍在这颗 QSpinBox 上，范围 / valueChanged / 持久化不动）。
        addRow(quick, label, Theme::makeNumberStepper(form, spin, 72), Placement::Natural,
               QCoreApplication::translate("MainWindowSettingsPage", "数量较多时，空间不足的卡片仅显示图标"
                                                                     "和启动按钮。"));
        *out = spin;
    };
    addCount(QCoreApplication::translate("MainWindowSettingsPage", "收藏"), homeFavoriteCountSpinName(), &homeFavoriteCountSpin);
    addCount(QCoreApplication::translate("MainWindowSettingsPage", "上次游玩"), homeRecentCountSpinName(), &homeRecentCountSpin);

    // ---------- 高级：语义色 · 高级配色 · 整份主题 ----------
    auto *advanced = new ExpandSection(QCoreApplication::translate("MainWindowSettingsPage", "高级"), form);
    advanced->setObjectName(QStringLiteral("settingsAdvanced-look"));
    panel.layout->addWidget(advanced);
    SettingsGroup *advancedGroup = new SettingsGroup(QCoreApplication::translate("MainWindowSettingsPage", "主题（高级）"), advanced);
    advanced->bodyLayout()->addWidget(advancedGroup);
    {
        // 语义色（危险 / 警告 / 正常 / 报错）：两行两列，窄窗下形状不变。
        auto *box = new QWidget(form);
        auto *boxLayout = new QHBoxLayout(box);
        boxLayout->setContentsMargins(0, 0, 0, 0);
        boxLayout->setSpacing(themeSwatchGroupSpacing());
        auto *grid = new QWidget(box);
        auto *gridLayout = new QGridLayout(grid);
        gridLayout->setContentsMargins(0, 0, 0, 0);
        gridLayout->setHorizontalSpacing(themeSwatchRowSpacing() * 2);
        gridLayout->setVerticalSpacing(themeSwatchRowSpacing());
        m_themeSemanticButtons.clear();
        for (int i = 0; i < themeSemanticCount(); ++i) {
            auto *swatch = new QPushButton(grid);
            swatch->setObjectName(themeSemanticButtonName(i));
            swatch->setFixedSize(themeSwatchWidth(), themeSwatchHeight());
            // 尺寸那一档要自己挂：应用级样式表的 min-height 会把 setFixedSize 按回去。颜色由 MainWindow 按主题现推。
            Theme::markIconButton(swatch);
            m_themeSemanticButtons.append(swatch);
            auto *label = new QLabel(themeSemanticText(i), grid);
            gridLayout->addWidget(label, i / 2, (i % 2) * 2);
            gridLayout->addWidget(swatch, i / 2, (i % 2) * 2 + 1);
        }
        gridLayout->setColumnStretch(4, 1);
        themeSemanticResetButton = new QPushButton(themeSemanticResetText(), box);
        themeSemanticResetButton->setObjectName(themeSemanticResetName());
        Theme::markButton(themeSemanticResetButton, Theme::ButtonKind::Ghost);
        themeSemanticResetButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        boxLayout->addWidget(grid);
        boxLayout->addWidget(themeSemanticResetButton, 0, Qt::AlignTop);
        boxLayout->addStretch(1);
        addRow(advancedGroup, themeSemanticRowText(), box, Placement::Wide, QString(),
               QCoreApplication::translate("MainWindowSettingsPage", "自定义错误、警告和成功状态的颜色；「跟随预设」恢复主题配色。"));
    }
    m_themeAdvancedEditor = new ThemeAdvancedEditor(form);
    addRow(advancedGroup, QCoreApplication::translate("MainWindowSettingsPage", "高级配色"), m_themeAdvancedEditor, Placement::Wide);
    {
        themeResetAllButton = new QPushButton(themeResetAllText(), form);
        themeResetAllButton->setObjectName(themeResetAllButtonName());
        Theme::markButton(themeResetAllButton, Theme::ButtonKind::Danger);  // 抹掉这一页所有改动，含背景图
        themeExportButton = new QPushButton(themeExportText(), form);
        themeExportButton->setObjectName(themeExportButtonName());
        Theme::markButton(themeExportButton, Theme::ButtonKind::Ghost);
        themeImportButton = new QPushButton(themeImportText(), form);
        themeImportButton->setObjectName(themeImportButtonName());
        Theme::markButton(themeImportButton, Theme::ButtonKind::Accent);
        QWidget *buttons = hbox(form, {themeResetAllButton, themeExportButton, themeImportButton}, themeSwatchRowSpacing());
        static_cast<QHBoxLayout *>(buttons->layout())->addStretch(1);
        for (QPushButton *button : {themeResetAllButton, themeExportButton, themeImportButton})
            button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        addRow(advancedGroup, themeFileRowText(), buttons, Placement::Wide, QCoreApplication::translate("MainWindowSettingsPage", "导出不含图片，仅保存路径。"),
               QCoreApplication::translate("MainWindowSettingsPage", "恢复全部默认包含背景设置。"));
    }

    // Tab 顺序：主题那一段从上到下、从左到右钉住（以后中间插控件，默认顺序会变，这一串不会）。
    {
        QVector<QWidget *> chain;
        chain << themePresetCombo << themeAccentButton << themeAccentResetButton << themeTextOpacitySlider;
        for (QPushButton *swatch : m_themeSemanticButtons) chain << swatch;
        chain << themeSemanticResetButton << themeResetAllButton << themeExportButton << themeImportButton;
        for (int i = 1; i < chain.size(); ++i)
            if (chain.at(i - 1) != nullptr && chain.at(i) != nullptr) QWidget::setTabOrder(chain.at(i - 1), chain.at(i));
    }
    panel.layout->addStretch(1);
}

void MainWindowUI::setupSettingsDownloadPanel(QStackedWidget *stack) {
    const SettingsPanel panel = addSettingsPanel(stack, QStringLiteral("download"));
    QWidget *form = panel.form;

    // ---------- 下载源 ----------
    // 各档位的表在 src/ 里（唯一出处），这里只有框没有项，项和选中档由 MainWindow 灌。
    SettingsGroup *source = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "下载源"));
    downloadSourceCombo = new QComboBox(form);
    downloadSourceCombo->setObjectName(downloadSourceComboName());
    WheelGuard::install(downloadSourceCombo);
    addRow(source, QCoreApplication::translate("MainWindowSettingsPage", "来源"), downloadSourceCombo, Placement::Column,
           RegionPolicy::restricted()
               ? QCoreApplication::translate("MainWindowSettingsPage", "游戏版本使用官方源，模组等资源仍可使用 MCIM 镜像。")
               : QCoreApplication::translate("MainWindowSettingsPage", "优先源速度缓慢时，自动改用另一个源。"),
           RegionPolicy::restricted() ? QString()
               : QCoreApplication::translate("MainWindowSettingsPage", "镜像服务由 BMCLAPI 提供。"));
    downloadConcurrencyCombo = new QComboBox(form);
    downloadConcurrencyCombo->setObjectName(downloadConcurrencyComboName());
    WheelGuard::install(downloadConcurrencyCombo);
    addRow(source, downloadConcurrencyRowText(), downloadConcurrencyCombo, Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "调低可减少限流与超时。"));
    downloadSpeedLimitCombo = new QComboBox(form);
    downloadSpeedLimitCombo->setObjectName(downloadSpeedLimitComboName());
    WheelGuard::install(downloadSpeedLimitCombo);
    addRow(source, downloadSpeedLimitRowText(), downloadSpeedLimitCombo, Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage", "不含工具箱直链下载。"));
    {
        // 代理：三档由 DownloadProxy.hpp 定；手动地址那一格只在「手动」档露出来（开关与回填由 MainWindow 管）。
        auto *box = new QWidget(form);
        auto *boxLayout = new QVBoxLayout(box);
        boxLayout->setContentsMargins(0, 0, 0, 0);
        boxLayout->setSpacing(6);
        downloadProxyCombo = new QComboBox(box);
        downloadProxyCombo->setObjectName(downloadProxyComboName());
        WheelGuard::install(downloadProxyCombo);
        boxLayout->addWidget(downloadProxyCombo);
        downloadProxyManualEdit = new QLineEdit(box);
        downloadProxyManualEdit->setObjectName(downloadProxyManualEditName());
        downloadProxyManualEdit->setPlaceholderText(QStringLiteral("127.0.0.1:7890"));
        downloadProxyManualEdit->setVisible(false);
        boxLayout->addWidget(downloadProxyManualEdit);
        addRow(source, downloadProxyRowText(), box, Placement::Column, QCoreApplication::translate("MainWindowSettingsPage", "对之后发起的请求生效。"));
    }
    const QString directLabel = QCoreApplication::translate("MainWindowSettingsPage", "代理失败时直连下载贴图");
    directTexturesCheck = new QCheckBox(directLabel, form);
    directTexturesCheck->setObjectName(QStringLiteral("directTexturesCheck"));
    addSwitch(source, directTexturesCheck, directLabel,
              QCoreApplication::translate("MainWindowSettingsPage", "仅限官方皮肤和披风。直连会向贴图服务器显示你的出口 IP。"),
              QCoreApplication::translate("MainWindowSettingsPage", "连续两次失败后尝试直连一次。系统 VPN 或 TUN 仍可接管流量。"));
    // CurseForge 官方密钥可留空，所有地区均可使用社区镜像。
    curseForgeApiKeyEdit = new QLineEdit(form);
    curseForgeApiKeyEdit->setObjectName(curseForgeApiKeyEditName());
    InputSizing::longValue(curseForgeApiKeyEdit, QStringLiteral("API 密钥：约 60 个字符，明文显示便于核对"));  // i18n-ignore
    curseForgeApiKeyEdit->setPlaceholderText(curseForgeApiKeyPlaceholder());
    addRow(source, curseForgeApiKeyRowText(), curseForgeApiKeyEdit);

    // ---------- 下载的文件 ----------
    SettingsGroup *files = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "下载的文件"));
    downloadAutoIntoInstanceCheck = new QCheckBox(downloadAutoIntoInstanceCheckText(), form);
    downloadAutoIntoInstanceCheck->setObjectName(downloadAutoIntoInstanceCheckName());
    addSwitch(files, downloadAutoIntoInstanceCheck, downloadAutoIntoInstanceRowText(),
              QCoreApplication::translate("MainWindowSettingsPage", "下载或拖入资源时选择目标实例；关闭后改用系统文件夹选择。"));

    auto *fileFormat = new QComboBox(form);
    fileFormat->setObjectName(QStringLiteral("modFileNameFormatCombo"));
    fileFormat->addItem(QStringLiteral("create-1.21.1-6.0.4.jar"), QStringLiteral("original"));
    fileFormat->addItem(QStringLiteral("【机械动力】 create-1.21.1-6.0.4.jar"), QStringLiteral("corner-brackets")); // i18n-ignore
    fileFormat->addItem(QStringLiteral("[机械动力] create-1.21.1-6.0.4.jar"), QStringLiteral("square-brackets")); // i18n-ignore
    fileFormat->addItem(QStringLiteral("机械动力-create-1.21.1-6.0.4.jar"), QStringLiteral("prefix")); // i18n-ignore
    fileFormat->addItem(QStringLiteral("create-1.21.1-6.0.4-机械动力.jar"), QStringLiteral("suffix")); // i18n-ignore
    const QString fileFormatKey = QStringLiteral("Resource/ModFileNameFormat");
    fileFormat->setCurrentIndex(qMax(0, fileFormat->findData(QSettings().value(fileFormatKey))));
    WheelGuard::install(fileFormat);
    addRow(files, QCoreApplication::translate("MainWindowSettingsPage", "模组文件名格式"), fileFormat, Placement::Wide,
           QCoreApplication::translate("MainWindowSettingsPage", "下载所选模组时使用。找不到中文名时沿用原文件名。"));
    QObject::connect(fileFormat, &QComboBox::currentIndexChanged, fileFormat, [fileFormat, fileFormatKey] {
        QSettings().setValue(fileFormatKey, fileFormat->currentData());
    });

    auto *mode = new QComboBox(form);
    mode->setObjectName(QStringLiteral("modNameModeCombo"));
    mode->addItem(QCoreApplication::translate("MainWindowSettingsPage", "中文名 · 原名（仅搜索结果）"),
                  QStringLiteral("default"));
    mode->addItem(QCoreApplication::translate("MainWindowSettingsPage", "模组原名"), QStringLiteral("original"));
    mode->addItem(QCoreApplication::translate("MainWindowSettingsPage", "中文名"), QStringLiteral("chinese"));
    mode->addItem(QCoreApplication::translate("MainWindowSettingsPage", "中文名（原名）"), QStringLiteral("both"));
    const QString nameModeKey = QStringLiteral("Resource/ModNameMode");
    mode->setCurrentIndex(qMax(0, mode->findData(QSettings().value(nameModeKey))));
    WheelGuard::install(mode);
    const QString nameModeHelp = QCoreApplication::translate(
        "MainWindowSettingsPage", "控制搜索结果、详情页和实例列表中的模组名称。首项在详情页沿用原名，实例列表沿用文件名。");
    mode->setAccessibleDescription(nameModeHelp);
    addRow(files, QCoreApplication::translate("MainWindowSettingsPage", "模组显示名"),
           mode, Placement::Column, nameModeHelp);
    QObject::connect(mode, &QComboBox::currentIndexChanged, mode, [mode, nameModeKey] {
        QSettings().setValue(nameModeKey, mode->currentData());
    });

    SettingsGroup *onDownload = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "下载时"));
    warnMissingDependenciesCheck = new QCheckBox(warnMissingDependenciesCheckText(), form);
    warnMissingDependenciesCheck->setObjectName(warnMissingDependenciesCheckName());
    addSwitch(onDownload, warnMissingDependenciesCheck, warnMissingDependenciesRowText(),
              QCoreApplication::translate("MainWindowSettingsPage", "关闭前置检查后，安装的模组可能因缺少前置而无法运行。"));
    panel.layout->addStretch(1);
}

QString MainWindowUI::aboutQtVersionText() {
    return QString::fromLatin1(qVersion());
}

void MainWindowUI::setupSettingsAboutPanel(QStackedWidget *stack) {
    const SettingsPanel panel = addSettingsPanel(stack, QStringLiteral("about"));
    QWidget *form = panel.form;

    SettingsGroup *app = addGroup(panel, QStringLiteral("WTFML"));
    m_aboutCheckUpdate = textButton(QString(), form);
    m_aboutCheckUpdate->setObjectName(QStringLiteral("aboutCheckUpdate"));
    Theme::markButton(m_aboutCheckUpdate, Theme::ButtonKind::Primary);
    m_aboutReleaseLink = textButton(QString(), form);
    m_aboutReleaseLink->setObjectName(QStringLiteral("aboutReleaseLink"));
    const auto openRelease = [link = m_aboutReleaseLink] { QDesktopServices::openUrl(QUrl(link->toolTip())); };
    QObject::connect(m_aboutReleaseLink, &QPushButton::clicked, m_aboutReleaseLink, openRelease);
    QObject::connect(m_aboutCheckUpdate, &QPushButton::clicked, m_aboutReleaseLink, [this, openRelease] {
        if (m_launcherUpdateAction == UpdateAction::OpenRelease) openRelease();
    });
    // 换状态时按钮区不跳：每颗按钮占一个按最宽文字定死的格子，隐藏时格子还在。
    // 宽度定在格子上：按钮自己的最小宽度会被主题样式表的 min-width 盖掉。
    const auto slot = [form](QPushButton *button, const QStringList &texts) {
        button->ensurePolished();
        int width = 0;
        for (const QString &text : texts) {
            button->setText(text);
            width = qMax(width, button->sizeHint().width());
        }
        QSizePolicy policy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        policy.setRetainSizeWhenHidden(true);
        button->setSizePolicy(policy);
        QWidget *cell = hbox(form, {button});
        cell->setFixedWidth(width);
        return cell;
    };
    QWidget *side = slot(m_aboutReleaseLink, {updateHistoryText(), updateActionText(UpdateAction::OpenRelease)});
    QWidget *primary = slot(m_aboutCheckUpdate,
                            {updateActionText(UpdateAction::Check), updateActionText(UpdateAction::Download),
                             updateActionText(UpdateAction::Restart), updateActionText(UpdateAction::OpenRelease),
                             updateRetryText()});
    app->setHeaderAction(hbox(form, {side, primary}));

    // main.cpp 将构建时的项目版本写入 QApplication。
    auto *version = new QLabel(form);
    version->setObjectName(aboutVersionLabelName());
    const QString applicationVersion = QCoreApplication::applicationVersion().trimmed();
    version->setText(applicationVersion.isEmpty() ? QStringLiteral("—") : applicationVersion);
    version->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QFont versionFont = version->font();
    versionFont.setPixelSize(24);
    versionFont.setWeight(QFont::DemiBold);
    version->setFont(versionFont);
    addRow(app, QCoreApplication::translate("MainWindowSettingsPage", "版本"), version, Placement::Natural);
    m_aboutUpdateStatus = new QLabel(form);
    m_aboutUpdateStatus->setObjectName(QStringLiteral("aboutUpdateStatus"));
    m_aboutUpdateStatus->setWordWrap(true);
    m_aboutUpdateStatus->setTextFormat(Qt::PlainText);
    addRow(app, QCoreApplication::translate("MainWindowSettingsPage", "更新状态"), m_aboutUpdateStatus,
           Placement::Wide);
    m_launcherUpdateModeCombo = new QComboBox(form);
    m_launcherUpdateModeCombo->setObjectName(QStringLiteral("launcherUpdateModeCombo"));
    m_launcherUpdateModeCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "自动更新"),
                                       int(LauncherUpdateMode::Automatic));
    m_launcherUpdateModeCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "仅提示"),
                                       int(LauncherUpdateMode::NotifyOnly));
    m_launcherUpdateModeCombo->addItem(QCoreApplication::translate("MainWindowSettingsPage", "关闭", "启动器更新"),
                                       int(LauncherUpdateMode::Off));
    WheelGuard::install(m_launcherUpdateModeCombo);
    QObject::connect(m_launcherUpdateModeCombo, &QComboBox::currentIndexChanged, m_launcherUpdateModeCombo,
                     [this] { refreshUpdateHint(); });
#ifdef Q_OS_LINUX
    // Linux 只手动检查 AppImage，设置搜索也不应列出无效的自动更新行。
    m_launcherUpdateModeCombo->hide();
#else
    addRow(app, QCoreApplication::translate("MainWindowSettingsPage", "启动器更新"), m_launcherUpdateModeCombo,
           Placement::Column,
           QCoreApplication::translate("MainWindowSettingsPage",
                                       "自动更新会在后台下载新版本，并在退出启动器后替换。"));
#endif
    setLauncherUpdateStatus({});

    const auto linkButton = [&](const QString &text, const QString &name, const QString &address) {
        auto *button = textButton(text, form);
        button->setObjectName(name);
        button->setToolTip(address);
        QObject::connect(button, &QPushButton::clicked, button,
                         [address] { QDesktopServices::openUrl(QUrl(address)); });
        return button;
    };
    SettingsGroup *project = addGroup(panel, QCoreApplication::translate("MainWindowSettingsPage", "项目"));
    auto *source = linkButton(QCoreApplication::translate("MainWindowSettingsPage", "打开仓库"),
                              aboutSourceButtonName(), aboutSourceUrl());
    auto *issues = linkButton(QCoreApplication::translate("MainWindowSettingsPage", "反馈问题"),
                              QStringLiteral("aboutIssuesButton"), aboutSourceUrl() + QStringLiteral("/issues"));
    addRow(project, QStringLiteral("GitHub"), hbox(form, {source, issues}), Placement::Natural);

    // 用户协议：正文是运行时资源（assets/legal/…），由 src/ 那一层读出来经
    // setAboutUserAgreement() 传进来（ui/ 不 include src/）；读到之前这一节不显示。
    m_aboutUserAgreementSection = new ExpandSection(
        QCoreApplication::translate("MainWindowSettingsPage", "用户协议"), form);
    m_aboutUserAgreementSection->setObjectName(aboutUserAgreementSectionName());
    m_aboutUserAgreementSection->hide();
    panel.layout->addWidget(m_aboutUserAgreementSection);
    m_aboutUserAgreement = new QLabel(m_aboutUserAgreementSection->body());
    m_aboutUserAgreement->setObjectName(aboutUserAgreementLabelName());
    m_aboutUserAgreement->setWordWrap(true);
    m_aboutUserAgreement->setTextFormat(Qt::PlainText);
    m_aboutUserAgreement->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_aboutUserAgreementSection->bodyLayout()->addWidget(m_aboutUserAgreement);

    SettingsGroup *runtime = addFoldedGroup(panel,
        QCoreApplication::translate("MainWindowSettingsPage", "运行环境与许可"), QStringLiteral("about-runtime"));
    auto *qtVersion = new QLabel(aboutQtVersionText(), form);
    qtVersion->setObjectName(aboutQtVersionLabelName());
    qtVersion->setTextInteractionFlags(Qt::TextSelectableByMouse);
    addRow(runtime, QCoreApplication::translate("MainWindowSettingsPage", "Qt 版本"), qtVersion,
           Placement::Natural);
    const QString viewLicense = QCoreApplication::translate("MainWindowSettingsPage", "查看许可证");
    addRow(runtime, QCoreApplication::translate("MainWindowSettingsPage", "Qt 许可"),
           linkButton(viewLicense, aboutQtLicenseButtonName(), aboutQtLicenseUrl()), Placement::Natural,
           QCoreApplication::translate("MainWindowSettingsPage", "Qt 6 以 LGPLv3 / GPLv3 提供。"));
    addRow(runtime, QCoreApplication::translate("MainWindowSettingsPage", "许可证"),
           linkButton(viewLicense, aboutLicenseButtonName(), aboutLicenseUrl()), Placement::Natural,
           QCoreApplication::translate("MainWindowSettingsPage", "以 GNU GPL v3 发布。"));
    const QString credit = QCoreApplication::translate("MainWindowSettingsPage", "MC 百科");
    QWidget *encyclopedia = nullptr;
    if (RegionPolicy::restricted()) {
        encyclopedia = new QLabel(credit, form);
    } else {
        encyclopedia = linkButton(credit, QStringLiteral("aboutModNameSource"), QStringLiteral("https://www.mcmod.cn/"));
    }
    auto *nameLicense = linkButton(QStringLiteral("CC BY-NC-SA 3.0"),
        QStringLiteral("aboutModNameLicense"), QStringLiteral("https://creativecommons.org/licenses/by-nc-sa/3.0/"));
    addRow(runtime, QCoreApplication::translate("MainWindowSettingsPage", "模组名称"),
           hbox(form, {encyclopedia, nameLicense}), Placement::Natural);

    auto *people = new ExpandSection(QCoreApplication::translate("MainWindowSettingsPage", "作者与鸣谢"), form);
    people->setObjectName(QStringLiteral("settingsGroup-about-people"));
    panel.layout->addWidget(people);
    const auto personCard = [](QWidget *parent, const QString &account, const QString &help = QString()) {
        const bool author = help.isEmpty();
        auto *card = new QWidget(parent);
        QBoxLayout *layout = author ? static_cast<QBoxLayout *>(new QVBoxLayout(card)) : new QHBoxLayout(card);
        layout->setContentsMargins(0, 2, 0, 2);
        layout->setSpacing(author ? 6 : 12);

        constexpr int side = 36;
        auto *avatar = new QLabel(card);
        avatar->setObjectName(QStringLiteral("aboutAvatar-") + account);
        avatar->setFixedSize(side, side);
        const QPixmap image(QStringLiteral(":/assets/about/%1.png").arg(account));
        const qreal scale = avatar->devicePixelRatioF();
        const int pixels = qRound(side * scale);
        QPixmap circle(pixels, pixels);
        circle.fill(Qt::transparent);
        {
            QPainter painter(&circle);
            painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
            QPainterPath mask;
            mask.addEllipse(QRectF(circle.rect()));
            painter.setClipPath(mask);
            painter.drawPixmap(circle.rect(), image);
        }
        circle.setDevicePixelRatio(scale);
        avatar->setPixmap(circle);
        layout->addWidget(avatar, 0, author ? Qt::AlignHCenter : Qt::AlignVCenter);

        auto *text = new QWidget(card);
        auto *textLayout = new QVBoxLayout(text);
        textLayout->setContentsMargins(0, 0, 0, 0);
        textLayout->setSpacing(2);
        const QString url = aboutPersonUrl(account);
        auto *name = new QLabel(QStringLiteral("<a href=\"%1\">%2</a>")
                                    .arg(url.toHtmlEscaped(), account.toHtmlEscaped()), text);
        name->setObjectName(aboutPersonLabelName(account));
        name->setProperty("settingsItemLabel", true);
        name->setTextFormat(Qt::RichText);
        name->setOpenExternalLinks(true);
        name->setTextInteractionFlags(Qt::TextBrowserInteraction);
        name->setFocusPolicy(Qt::StrongFocus);
        name->setAccessibleName(account);
        name->setToolTip(url);
        textLayout->addWidget(name, 0, author ? Qt::AlignHCenter : Qt::AlignLeft);
        if (!author) {
            auto *detail = new QLabel(help, text);
            detail->setWordWrap(true);
            detail->setFont(Theme::textFont(detail->font(), Theme::TextRole::Caption));
            markTextRole(detail, Theme::secondaryTextRoleValue());
            textLayout->addWidget(detail);
        }
        layout->addWidget(text, author ? 0 : 1);
        return card;
    };

    auto *authors = new SettingsGroup(QCoreApplication::translate("MainWindowSettingsPage", "作者"), people);
    people->bodyLayout()->addWidget(authors);
    auto *authorCards = new QWidget(authors);
    authorCards->setObjectName(QStringLiteral("aboutAuthorCards"));
    auto *authorRow = new QHBoxLayout(authorCards);
    authorRow->setContentsMargins(0, 0, 0, 0);
    authorRow->setSpacing(8);
    for (const QString &account : {QStringLiteral("mydosu"), QStringLiteral("0x7fffff"),
                                   QStringLiteral("LoserKugua"), QStringLiteral("awa108")}) {
        authorRow->addWidget(personCard(authorCards, account), 1);
    }
    addRow(authors, QString(), authorCards, Placement::Wide);

    auto *thanks = new SettingsGroup(QCoreApplication::translate("MainWindowSettingsPage", "鸣谢"), people);
    people->bodyLayout()->addWidget(thanks);
    addRow(thanks, QString(), personCard(thanks, QStringLiteral("bangbang93"),
              QCoreApplication::translate("MainWindowSettingsPage", "BMCLAPI 主要维护者")), Placement::Wide);
    addRow(thanks, QString(), personCard(thanks, QStringLiteral("z0z0r4"),
              QCoreApplication::translate("MainWindowSettingsPage", "MCIM 主要维护者")), Placement::Wide);
    panel.layout->addStretch(1);
}

void MainWindowUI::setLauncherUpdateStatus(const UpdateStatus &status) {
    QString text;
    QString side;  // 左边那颗的文字，空 = 不显示
    bool retry = false;
    UpdateAction action = UpdateAction::Check;
    const QString openRelease = updateActionText(UpdateAction::OpenRelease);
    switch (status.state) {
    case UpdateState::Idle:
        text = QCoreApplication::translate("MainWindowSettingsPage", "尚未检查更新。");
        break;
    case UpdateState::Checking:
        text = QCoreApplication::translate("MainWindowSettingsPage", "正在检查更新…");
        break;
    case UpdateState::UpToDate:
        text = QCoreApplication::translate("MainWindowSettingsPage", "当前已是最新正式版。");
        break;
    case UpdateState::Newer:
        text = QCoreApplication::translate("MainWindowSettingsPage", "当前版本高于最新正式版 %1。").arg(status.version);
        break;
    case UpdateState::Available:
        text = QCoreApplication::translate("MainWindowSettingsPage", "发现新版本 %1。").arg(status.version);
        action = UpdateAction::Download;
        side = updateHistoryText();
        break;
    case UpdateState::Downloading:
        text = status.total > 0
                   ? QCoreApplication::translate("MainWindowSettingsPage", "正在下载新版本 %1（%2%）。")
                         .arg(status.version, QString::number(qBound(qint64(0), status.received * 100 / status.total, qint64(100))))
                   : QCoreApplication::translate("MainWindowSettingsPage", "正在下载新版本 %1。").arg(status.version);
        action = UpdateAction::None;
        break;
    case UpdateState::Ready:
        text = QCoreApplication::translate("MainWindowSettingsPage", "新版本 %1 已就绪，将在退出启动器后替换。")
                   .arg(status.version);
        action = UpdateAction::Restart;
        break;
    case UpdateState::ManualOnly:
        text = QCoreApplication::translate("MainWindowSettingsPage", "发现新版本 %1。").arg(status.version);
        action = UpdateAction::OpenRelease;
        break;
    case UpdateState::Failed:
        // 知道新版本号 = 失败在下载这一段，重试接着下载；不知道就重新检查。
        action = status.version.isEmpty() ? UpdateAction::Check : UpdateAction::Download;
        switch (status.problem) {
        case UpdateProblem::NotPublished:
            text = QCoreApplication::translate("MainWindowSettingsPage", "暂无可用的正式版本。");
            action = UpdateAction::Check;
            break;
        case UpdateProblem::Invalid:
            text = QCoreApplication::translate("MainWindowSettingsPage", "更新文件校验失败，未安装。");
            retry = true;
            side = openRelease;
            break;
        case UpdateProblem::NotWritable:
            text = QCoreApplication::translate("MainWindowSettingsPage", "启动器所在文件夹无法写入，请手动下载新版本。");
            action = UpdateAction::OpenRelease;
            break;
        case UpdateProblem::DiskFull:
            text = QCoreApplication::translate("MainWindowSettingsPage", "磁盘空间不足，无法下载更新。");
            retry = true;
            break;
        case UpdateProblem::SelfCheck:
            text = QCoreApplication::translate("MainWindowSettingsPage", "新版本无法在本机运行，已保留当前版本。");
            action = UpdateAction::OpenRelease;
            break;
        case UpdateProblem::Network:
        case UpdateProblem::None:
            text = QCoreApplication::translate("MainWindowSettingsPage", "无法检查或下载更新，请稍后重试。");
            retry = true;
            side = openRelease;
            break;
        }
        break;
    }
    m_launcherUpdateAction = action;
    m_aboutUpdateStatus->setText(text);
    m_aboutCheckUpdate->setText(retry ? updateRetryText() : updateActionText(action));
    m_aboutCheckUpdate->setEnabled(status.state != UpdateState::Checking);
    m_aboutCheckUpdate->setVisible(action != UpdateAction::None);
    m_aboutReleaseLink->setText(side);
    m_aboutReleaseLink->setVisible(!side.isEmpty());
    const QString releases = aboutSourceUrl() + QStringLiteral("/releases");
    const QString url = status.tag.isEmpty() ? releases : releases + QStringLiteral("/tag/") + status.tag;
    m_aboutReleaseLink->setToolTip(url);
    m_aboutCheckUpdate->setToolTip(action == UpdateAction::OpenRelease ? url : QString());
    if (status.state != UpdateState::Checking && status.state != UpdateState::Downloading) {
        m_settledUpdateStatus = status;
        refreshUpdateHint();
    }
}

void MainWindowUI::setUpdateSeenVersion(const QString &version) {
    m_updateSeenVersion = version;
    refreshUpdateHint();
}

void MainWindowUI::refreshUpdateHint() {
    const auto mode = LauncherUpdateMode(m_launcherUpdateModeCombo->currentData().toInt());
    const UpdateState state = m_settledUpdateStatus.state;
    const bool wanted = state == UpdateState::Available
                            ? mode == LauncherUpdateMode::NotifyOnly
                            : mode != LauncherUpdateMode::Off &&
                                  (state == UpdateState::Failed || state == UpdateState::ManualOnly);
    const QString version = m_settledUpdateStatus.version;
    bar->setUpdateHint(wanted && version != m_updateSeenVersion ? version : QString());
}

void MainWindowUI::setAboutUserAgreement(const QString &text) {
    if (m_aboutUserAgreement != nullptr) m_aboutUserAgreement->setText(text);
    if (m_aboutUserAgreementSection != nullptr) m_aboutUserAgreementSection->setVisible(!text.isEmpty());
}

QPushButton *MainWindowUI::getThemeSemanticButton(int index) const {
    // 和上面同一个路数：越界给 nullptr，调用方自己判空。
    if (index < 0 || index >= m_themeSemanticButtons.size()) {
        return nullptr;
    }
    return m_themeSemanticButtons.at(index);
}

QString MainWindowUI::themeSemanticKey(int index) {
    // 这四串是 `Theme::Spec` 里那四位（以及盘上 `Theme/Accents/<Key>` 那四个后缀）。
    // 认的是**名字**不是下标：以后加一个语义色、或者把顺序动了，这边改一处就够
    // （`specToJson()` / `accentSettingKey()` 那两边照旧）。
    switch (index) {
    case 0:
        return QStringLiteral("danger");
    case 1:
        return QStringLiteral("warning");
    case 2:
        return QStringLiteral("ok");
    case 3:
        return QStringLiteral("errorText");
    default:
        // 越界给空串：`themeSemanticButtonName()` 拿它拼名字，空串拼出来是个别的控件名
        // （不会撞上任何一颗真按钮），调用方按"认不出"处理就行。
        return QString();
    }
}

QString MainWindowUI::themeSemanticText(int index) {
    // 上下文写死 "MainWindowUI"：这个类不是 QObject（没有 tr()），和别的表同一个写法。
    switch (index) {
    case 0:
        return QCoreApplication::translate("MainWindowUI", "危险");
    case 1:
        return QCoreApplication::translate("MainWindowUI", "警告");
    case 2:
        return QCoreApplication::translate("MainWindowUI", "正常");
    case 3:
        return QCoreApplication::translate("MainWindowUI", "错误");
    default:
        return QString();
    }
}


