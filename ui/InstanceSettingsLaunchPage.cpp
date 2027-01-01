/**
 * @file InstanceSettingsLaunchPage.cpp
 * @brief 「实例设置」右栏「启动」那一栏（Java 路径 / 内存 / 窗口 / 高级选项 / 两颗按钮）。
 *
 * 类是同一个类（`InstanceSettingsDialog`），这一摊按"一页一摊"分 TU，理由见
 * `InstanceSettingsDialogInternals.hpp` 文件头。下面那几个宽度是**这一栏独有**的，
 * 所以留在这一份里；三栏共用的按钮排布工具在那个头文件里。
 */

#include "InstanceSettingsDialog.hpp"
#include "../src/launcher/InstanceGameArguments.hpp"
#include "InputSizing.hpp"
#include "ResourcePackPage.hpp"
#include "JavaRuntimeCombo.hpp"
#include "JvmMemoryHint.hpp"

#include "Animations.hpp"
#include "AutoHeight.hpp"
#include "SettingsPageParts.hpp"
#include "Theme.hpp"   // 浮层的底色（Theme::Part::Panel）

#include <QAbstractItemView>  // eventFilter()：那两件导航控件共同的兜底（focusInEvent 替人挑第一条）
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>   // 左栏那一列的宽度（见 navListWidth()）
#include <QGuiApplication>
#include <QMimeData>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSize>
#include <QUrl>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStyleOptionViewItem>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>
#include <QDirIterator>
#include <QSet>
#include <QImageReader>
#include <QVBoxLayout>
#include <utility>
#include <algorithm>
#include <functional>

#include "ConfigFileEditorPage.hpp"
#include "InstanceFilesPage.hpp"
#include "MainWindowUI.hpp"
#include "MemoryControls.hpp"
#include "VersionIcons.hpp"
// 第 1 格那个世界设置。头文件那边已经 include 了它（进参是个嵌套类型），
// 这一句是给"这一份 .cpp 自己用得上它的完整定义"留的。
#include "WorldSettingsPage.hpp"
#include "VersionTreeDelegate.hpp"

/// 「窗口大小」那一行**两个**数字框各自的宽度。比上面那个窄：这一行右边那两个框是并排的，
/// 每个都 120 就得 240 + 那个 × + 档位下拉框，整行会被挤出门外；而这里填的是四位像素数，
/// 80 已经能把「7680」连框一起摆下。
constexpr int kWindowSizeSpinWidth = 80;
/// 追加参数那一行的输入高度（三四行够放几条常见参数）。
constexpr int kAppendJvmArgsHeight = 76;

#include "InstanceSettingsDialogInternals.hpp"

using namespace InstanceSettingsDialogInternals;

/// 「启动」那一栏（Java 路径 / 内存 / 窗口 / 高级选项 / 两颗按钮）。
void InstanceSettingsDialog::setupLaunchPage(const GlobalValues &global, const QStringList &appendJvmArgs,
                                             bool warnJavaMismatch,
                                             const QList<WindowModeChoice> &windowModes) {
    // ---------- 启动（Java 选项 / 内存 / 高级选项）----------
    QGridLayout *grid = addForm(launchCategoryKey(), addPage(launchCategoryKey()));
    // 名字在左（定宽一列，见 addTitledRow()）、控件在右吃满。
    grid->setColumnStretch(0, 0);
    grid->setColumnStretch(1, 1);
    int row = 0;

    // 这一句解释的是**这几项**的属性（「跟随全局 / 自定义」），所以它摆在「启动」栏里、
    // 紧挨着那五项，而不是整页顶上 —— 摆在顶上会让「文件管理」那几栏也像有这么一对档位。
    grid->parentWidget()->setToolTip(tr("「跟随全局」使用全局设置，「自定义」仅用于本实例。"));

    // ---------- Java 路径 ----------
    {
        QWidget *cell = addOverrideRow(grid, row, javaPathField(), tr("Java 路径"),
                                       tr("输入路径或浏览本机的 Java 可执行文件，清空路径可恢复跟随全局。"));
        row += 2;
        auto *choiceRow = choiceRowOf(javaPathField());
        m_javaRuntimeCombo = m_choiceCombos.value(javaPathField());
        m_javaRuntimeCombo->setAccessibleName(tr("选择本机 Java"));
        m_javaRuntimeCombo->setToolTip(tr("正在检测 Java…"));
        m_javaPathEdit = new QLineEdit(cell);
        m_javaPathEdit->setObjectName(javaPathEditName());
        m_javaPathEdit->setAccessibleName(tr("Java 路径"));
        InputSizing::longValue(m_javaPathEdit, "java.exe 路径：深度不定");  // i18n-ignore
        JavaRuntimeCombo::fill(m_javaRuntimeCombo, m_javaPathEdit, {}, followText(), tr("自动选择"), customText());
        connect(m_javaRuntimeCombo, &QComboBox::currentIndexChanged, this, [this] {
            JavaRuntimeCombo::applyChoice(m_javaRuntimeCombo, m_javaPathEdit,
                                          m_global.autoJava ? tr("自动选择") : m_global.javaPath);
            JavaRuntimeCombo::showChoice(m_javaRuntimeCombo, m_javaPathEdit, m_javaSummary,
                                         m_global.autoJava ? tr("自动选择") : m_global.javaPath);
            if (m_javaRuntimeCombo->currentIndex() == m_javaRuntimeCombo->count() - 1) {
                m_javaPathEdit->setPlaceholderText(tr("输入或浏览 Java 路径"));
                m_javaPathEdit->setFocus();
                m_javaPathEdit->selectAll();
            }
            notifyEdited();
        });
        connect(m_javaPathEdit, &QLineEdit::textEdited, this, [this](const QString &text) {
            // 输入过程中允许暂时清空或与已知路径相同，不能因此收起编辑框。
            if (m_javaRuntimeCombo->currentIndex() == m_javaRuntimeCombo->count() - 1) return;
            JavaRuntimeCombo::select(m_javaRuntimeCombo, text.trimmed(), false);
            if (m_javaRuntimeCombo->currentIndex() == JavaRuntimeCombo::Follow)
                m_javaPathEdit->setPlaceholderText(m_global.autoJava ? tr("自动选择") : m_global.javaPath);
            refreshHints();
        });
        auto *browse = new QPushButton(tr("浏览…"), cell);
        Theme::markButton(browse, Theme::ButtonKind::Neutral);
        browse->setObjectName(browseJavaButtonName());
        connect(browse, &QPushButton::clicked, this, [this]() {
            const QString path = QFileDialog::getOpenFileName(
                this, tr("选择 Java 可执行文件"), m_javaPathEdit->text());
            if (path.isEmpty()) return;
            m_javaPathEdit->setText(path);
            m_javaPathEdit->setCursorPosition(0);
            JavaRuntimeCombo::select(m_javaRuntimeCombo, path, false);
            JavaRuntimeCombo::showChoice(m_javaRuntimeCombo, m_javaPathEdit, m_javaSummary,
                                         m_global.autoJava ? tr("自动选择") : m_global.javaPath);
            refreshHints();
            notifyEdited();
        });
        m_javaSummary = JavaRuntimeCombo::addPathControls(qobject_cast<QVBoxLayout *>(cell->layout()),
                                                         choiceRow, m_javaRuntimeCombo, m_javaPathEdit, browse);
        QTimer::singleShot(0, this, &InstanceSettingsDialog::javaRuntimeChoicesRequested);
    }

    // ---------- 分配方式 / 内存：最大 / 最小 ----------
    {
        // 分配方式：三档一颗下拉框（没有「跟随全局 / 自定义」那一对 —— 它自己就是那一对）。
        QVBoxLayout *cellLayout = nullptr;
        QWidget *cell = addTitledRow(grid, row, tr("内存分配"), this, &cellLayout);
        row += 2;
        m_memoryModeCombo = new QComboBox(cell);
        m_memoryModeCombo->setObjectName(memoryModeComboName());
        m_memoryModeCombo->setAccessibleName(tr("内存分配"));
        m_memoryModeCombo->setFixedWidth(SettingsParts::kControlColumn);
        // 三项的**顺序就是下标**：`memoryModeFollowIndex()` / `memoryModeAutoIndex()` /
        // `memoryModeManualIndex()`。那三个函数是档位的唯一出处，这里只是把它们摆成
        // `addItem()` 的先后。
        m_memoryModeCombo->addItem(memoryModeFollowText());
        m_memoryModeCombo->addItem(memoryModeAutoText());
        m_memoryModeCombo->addItem(memoryModeManualText());
        // 下拉框也吃滚轮（在三项之间来回跳），而这一格上的滚轮多半是"想滚这一页"。
        WheelGuard::install(m_memoryModeCombo);
        cellLayout->addWidget(m_memoryModeCombo);
        cell->setToolTip(tr("「跟随全局」用设置页那一份；「自动分配」按系统内存现算；「手动分配」用「最大内存」那一行。"));
        m_memoryModeHint = JvmMemoryHint::create(cell, memoryModeHintName());
        cellLayout->addWidget(m_memoryModeHint);
        connect(m_memoryModeCombo, &QComboBox::currentIndexChanged, this, [this](int mode) {
            m_memoryModeChanged = true;
            if (mode == memoryModeManualIndex() && !m_manualMemoryMb) {
                m_manualMemoryMb = qBound(m_memoryMaxSlider->minimumMb(), m_memoryMaxSpin->value(),
                                          m_memoryMaxSlider->maximumMb());
            }
            refreshHints();
        });
    }
    {
        QVBoxLayout *cellLayout = nullptr;
        QWidget *cell = addTitledRow(grid, row, tr("最大内存"), this, &cellLayout);
        row += 2;
        auto *line = new QWidget(cell);
        line->setObjectName(choiceRowName(xmxField()));
        auto *choiceRow = new QHBoxLayout(line);
        choiceRow->setContentsMargins(0, 0, 0, 0);
        cellLayout->addWidget(line);
        const int memoryCapMb = m_global.memoryCapMb > 0 ? m_global.memoryCapMb
                                                         : MainWindowUI::memoryLimitMaxMb();
        m_memoryMaxSlider = new MemorySlider(line);
        m_memoryMaxSlider->setObjectName(memoryMaxSliderName());
        m_memoryMaxSpin = new QSpinBox(line);
        m_memoryMaxSpin->setObjectName(memoryMaxSpinName());
        MemoryControls::addTo(choiceRow, m_memoryMaxSlider, m_memoryMaxSpin, memoryCapMb, tr("最大内存"));
        m_memoryHint = new QLabel(cell);
        m_memoryHint->setObjectName(followHintName(xmxField()));
        m_memoryHint->setWordWrap(true);
        m_memoryHint->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        auto font = m_memoryHint->font();
        font.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
        m_memoryHint->setFont(font);
        m_memoryHint->setProperty(Theme::textRolePropertyName().toUtf8().constData(), Theme::secondaryTextRoleValue());
        cellLayout->addWidget(m_memoryHint);

        connect(m_memoryMaxSlider, &QSlider::valueChanged, this, [this]() {
            if (memoryModeIndex() != memoryModeManualIndex()) return;
            m_manualMemoryMb = m_memoryMaxSlider->valueMb();
            refreshMemoryControls();
        });
        connect(m_memoryMaxSpin, &QSpinBox::valueChanged, this, [this](int mb) {
            if (memoryModeIndex() != memoryModeManualIndex()) return;
            m_manualMemoryMb = mb;
            refreshMemoryControls();
        });

        // 「改了就写」这一页是**每一发都写盘**的（判据在 `ui/InstanceSettingsSignature` 那一层），
        // 所以拖动中那几十发不能每一发都写一次 —— 和设置页同一个拆法：
        // - 拖动中：只跟着走数字（上面那条同步线），落盘等松手；
        // - 不是拖动中（键盘、滚轮、点滑槽跳一格）：一次就是一格，立刻报"值变了"。
        // 上面那条同步线用的是**挡了信号**的 setValue，所以 watchEditors() 按类型接的那条
        // 线在拖动时一发都不响 —— 报"值变了"这件事得由条自己说。
        connect(m_memoryMaxSlider, &QSlider::valueChanged, this, [this]() {
            if (!m_memoryMaxSlider->isSliderDown()) {
                notifyEdited();
            }
        });
        connect(m_memoryMaxSlider, &QSlider::sliderReleased, this,
                [this]() { notifyEdited(); });
    }
    {
        // 这一整行**不显示**：xms 按默认值走。对象照旧建、照旧跟着盘上的值走 —— 收起来的
        // 是"给人改"这一件事，不是替用户删掉某个实例上已经存过的那份覆盖：那条覆盖照样由
        // override() 透传回去（见 override() 里那段）。整行 hide() 而不是不建，也是为了让
        // 验证工程还能按 objectName 把它找回来 —— "这一项查得到、但看不见"正是现在的意思。
        const int titleRow = row;   // 标题在 addTitledRow() 里就摆在 (row, 0) 这一格上
        QWidget *cell = addOverrideRow(grid, row, xmsField(), tr("最小内存"),
                                       tr("当前实例的初始内存。"));
        row += 2;
        m_xmsFollowCell = cell;
        auto *choiceRow = choiceRowOf(xmsField());
        m_memoryMinSpin = new QSpinBox(cell);
        m_memoryMinSpin->setObjectName(memoryMinSpinName());
        m_memoryMinSpin->setRange(MainWindowUI::memoryMinMinMb(), MainWindowUI::memoryLimitMaxMb());
        m_memoryMinSpin->setSingleStep(MainWindowUI::memoryStepMb());
        m_memoryMinSpin->setSuffix(QStringLiteral(" MB"));
        // 同上：滚轮防护（见 MainWindowUI.hpp 里的 WheelGuard）。
        WheelGuard::install(m_memoryMinSpin);
        m_memoryMinSpin->setFixedWidth(MainWindowPageLayout::kMemorySpinWidth);
        choiceRow->addWidget(m_memoryMinSpin);
        // 连**标题**一起藏。只藏下面那一格的话，表上会留下孤零零一个「最小内存」（底下
        // 空一块），看着像界面坏了 —— 藏的是"这一行"，不是"这一行里的控件"。
        // 标题是 addTitledRow() 摆在 (titleRow, 0) 上那个 QLabel；QGridLayout 对藏起来的
        // 控件不算高度，所以这两下一做，那一行就整个塌掉、不留空隙。
        if (QLayoutItem *titleItem = grid->itemAtPosition(titleRow, 0)) {
            if (QWidget *title = titleItem->widget()) {
                title->hide();
            }
        }
        cell->hide();
    }
    // NOTE: 「分配方式」那一行在上面（自动 / 手动 / 跟随全局），这一页只管最大内存那个拖动的。


    // ---------- 窗口模式 / 窗口大小 ----------
    //
    // 这两行是「游戏的启动参数 小窗/最大化/全屏 以及游戏分辨率 放到设置和实例设置里面」
    // 的**实例设置那一半**（全局那一半在设置页「启动」栏，见 MainWindowUI）。
    // 和上面几项同一个形状：能「跟随全局」，也能给这一个实例钉一份 —— 绝大多数实例是跟随。
    //
    // NOTE: 档位那几项**由调用方灌**（windowModes 参数），这一页只认「标签 + 代号」那一对。
    // 理由见 .hpp 里 WindowModeChoice 那一段（ui/ 不许 include src/，档位那个枚举
    // 和那三个代号串的唯一出处都在 src/）。
    // NOTE: 三个串（两个键名 + 那三个代号）在这一页里**一个字都不重写**：键名是上面那三个
    // Field() 函数，代号是调用方喂进来的。这正是这条分层规矩要保住的性质。
    if (!windowModes.isEmpty()) {
        QWidget *cell = addOverrideRow(grid, row, windowModeField(), tr("窗口模式"),
                                       tr("当前实例启动时的窗口模式。"));
        row += 2;
        auto *choiceRow = choiceRowOf(windowModeField());
        m_windowModeCombo = new QComboBox(cell);
        m_windowModeCombo->setObjectName(windowModeComboName());
        // 下拉框也吃滚轮（在选项之间来回跳），而且没有焦点时改完看不出来 —— 见 WheelGuard。
        WheelGuard::install(m_windowModeCombo);
        for (const WindowModeChoice &choice : windowModes) {
            m_windowModeCombo->addItem(choice.label, choice.token);
        }
        // 换档位**也要发 `settingsEdited()`** —— 这一页是「改了就写」，而按类型接的那几条
        // 线（QAbstractButton / QLineEdit / QSpinBox / QPlainTextEdit）**一条都接不到
        // QComboBox**，漏了它的症状很具体 —— 用户把这行切到「自定义」（那一发是档位那格
        // 发的，写盘了），再从下拉框里换一档 ⇒ **盘上还是老那一档**，而他看着屏幕上写着
        // 「全屏」。下次动别的开关才会顺带写进去，也就是"改了有时候生效"。
        // 下面灌值那一段是 setCurrentIndex + QSignalBlocker，不会把"打开这一页"当成一次编辑。
        // NOTE: 「跟随全局」那句提示不用跟着重刷 —— 它写的是**全局**那一档，和这一格选了
        // 什么无关（见 refreshHints()）。
        // NOTE: `watchEditors()` 里那一循环把这一页上**所有** `QComboBox` 一次接上（含这个
        // 和那七格档位），这一格不用单独接。那条"容易在测试里被盖住"的教训原样有效 ——
        // mw_check 的 T20.11b 仍然把换档位摆成那一页上最后一个动作。
        choiceRow->addWidget(m_windowModeCombo, 0, Qt::AlignLeft);
    }
    {
        // 分辨率：**一行两个数字框**（宽 × 高）。它和「窗口模式」是两行、各有一个档位
        // 下拉框，但那两个数本身是一对 —— override() 那边要么两个一起收、要么两个都不收
        // （见 .hpp 里那段）。
        QWidget *cell = addOverrideRow(grid, row, windowWidthField(), tr("窗口大小"),
                                       tr("窗口尺寸，单位为像素。"));
        row += 2;
        auto *choiceRow = choiceRowOf(windowWidthField());
        m_windowWidthSpin = new QSpinBox(cell);
        m_windowWidthSpin->setObjectName(windowWidthSpinName());
        m_windowWidthSpin->setRange(MainWindowUI::windowMinWidth(), MainWindowUI::windowMaxWidth());
        m_windowWidthSpin->setSingleStep(MainWindowUI::windowSizeStep());
        m_windowWidthSpin->setMinimumWidth(kWindowSizeSpinWidth);
        WheelGuard::install(m_windowWidthSpin);
        choiceRow->addWidget(m_windowWidthSpin, 0, Qt::AlignLeft);

        auto *times = new QLabel(QStringLiteral("×"), cell);
        times->setObjectName(windowSizeTimesName());
        choiceRow->addWidget(times);

        m_windowHeightSpin = new QSpinBox(cell);
        m_windowHeightSpin->setObjectName(windowHeightSpinName());
        m_windowHeightSpin->setRange(MainWindowUI::windowMinHeight(),
                                     MainWindowUI::windowMaxHeight());
        m_windowHeightSpin->setSingleStep(MainWindowUI::windowSizeStep());
        m_windowHeightSpin->setMinimumWidth(kWindowSizeSpinWidth);
        WheelGuard::install(m_windowHeightSpin);
        choiceRow->addWidget(m_windowHeightSpin, 0, Qt::AlignLeft);
        choiceRow->addStretch(1);
        // 顶上那句「跟随全局（当前 854×480）」要写全局那一份，从构造函数给的那份值里取。
        // **只在调用方给了正数时才记**：`<= 0` 是"调用方没给"的哨兵（见 .hpp 里
        // GlobalValues 那一段），那时那句话里不写尺寸。
        if (global.windowWidth > 0 && global.windowHeight > 0) {
            m_globalWindowWidth = global.windowWidth;
            m_globalWindowHeight = global.windowHeight;
        }
    }

    // ---------- 高级选项（默认折叠） ----------
    {
        // 折叠行：整行一颗按钮，右边「展开 / 收起」，不放 ▸ 方框钮（8 号反馈）。
        m_advancedToggle = Theme::makeFoldRow(this, advancedToggleText());
        m_advancedToggle->setObjectName(advancedToggleName());
        // 和设置页「高级」同一套卡片外观（见 SettingsPageParts::ExpandSection）。
        Theme::markFoldCard(m_advancedToggle);
        m_advancedToggle->setChecked(false);
        // 默认折叠。里面几项都是"改错了游戏直接起不来"的东西，一打开对话框就摆在
        // 眼前等于诱导用户去动它。
        grid->addWidget(m_advancedToggle, row++, 0, 1, 2);

        m_advancedBox = new QWidget(this);
        m_advancedBox->setObjectName(advancedBoxName());
        auto *advancedGrid = new QGridLayout(m_advancedBox);
        advancedGrid->setContentsMargins(16, 0, 0, 0);
        advancedGrid->setHorizontalSpacing(12);
        advancedGrid->setVerticalSpacing(10);
        advancedGrid->setColumnStretch(0, 0);
        advancedGrid->setColumnStretch(1, 1);
        m_advancedBox->setHidden(true);
        grid->addWidget(m_advancedBox, row++, 0, 1, 2);

        // 开合动效与设置页「高级」同一份（200ms、每帧排完版面）；窗口缩回去等动画落定后再做。
        auto *advancedMotion = new SettingsParts::FoldMotion(m_advancedBox, /*fillsSpace=*/false, m_advancedToggle);
        // 追加游戏参数后内容可能超过视口。展开时保持标题在原位，下面的选项可在本页滚动查看。
        advancedMotion->setAutoScrollEnabled(false);
        connect(m_advancedToggle, &QAbstractButton::toggled, this, [this, advancedMotion](bool expanded) {
            // 展开前这个窗有多高：折回时按它还原（用户自己拉过的也算数 —— 记的是"展开
            // 那一刻"的高度，不是构造时那个 820x560）。
            if (expanded) {
                m_heightBeforeAdvanced = height();
            }
            advancedMotion->setOpen(expanded);
        });
        connect(advancedMotion, &SettingsParts::FoldMotion::settled, this, [this](bool expanded) {
            // 折回之后得让窗口**缩回去**：Qt 只在"窗口比内容还小"时把它撑大（展开那一下
            // 就是它干的），内容变少时它一动不动 —— 不补这一句，展开一次再收起，底下就
            // 永远留着那一截空白。
            //
            // NOTE: 必须**晚一拍**再缩，而且缩之前得把布局那一串**推一遍**。这一下
            // `setHidden()` 只是把"重算布局"排进事件队列，此刻这个窗的最小高度还是
            // 展开着的那个数，当场 `resize()` 会被它钳回去 —— 看着像"修了但没生效"。
            // 排一发 0 毫秒的还不够：这一页套了**好几级**布局（表格 → 表单 → 那一页 →
            // 堆叠页 → 两栏 → 整页），一级算完才把下一级的 LayoutRequest 排进去，最小
            // 高度要**两拍**才降回来。所以这儿不数拍子，而是**由内到外把每一级的布局
            // `activate()` 一遍**再缩 —— 收敛是当场问出来的，跟套了几级无关。
            // 收尾那一发挂在 this 上，窗先没了就不会再响。
            if (!expanded) {
                QTimer::singleShot(0, this, [this] {
                    if (m_heightBeforeAdvanced <= 0) {
                        return;
                    }
                    // 由内到外（m_advancedBox 一路往上到 this）：每一级自己重算一次。
                    for (QWidget *widget = m_advancedBox; widget != nullptr;
                         widget = widget->parentWidget()) {
                        if (widget->layout() != nullptr) {
                            widget->layout()->activate();
                        }
                        if (widget == this) {
                            break;
                        }
                    }
                    // 只动高、不动宽：宽度是用户自己拉的（那几个"比分组对话框宽一点"的
                    // 起点），那一块藏在下面，跟宽度没有关系。
                    resize(width(), m_heightBeforeAdvanced);
                });
            }
        });

        // 高级选项里这三行也照「上一行设置名称，下一行设置选项」排（**这一栏整个**都是
        // 这个排法，不只是上面那四项）——所以 `advancedRow` 一律 `+= 2`。
        int advancedRow = 0;
        {
            QWidget *cell =
                addOverrideRow(advancedGrid, advancedRow, extraJvmArgsField(), tr("额外 JVM 参数"),
                               tr("替代全局参数，以空格分隔。"));
            advancedRow += 2;
            auto *choiceRow = choiceRowOf(extraJvmArgsField());
            m_extraJvmArgsEdit = new QLineEdit(cell);
            m_extraJvmArgsEdit->setObjectName(extraJvmArgsEditName());
            InputSizing::longValue(m_extraJvmArgsEdit, "JVM 参数：一串参数，长度不定");  // i18n-ignore
            m_extraJvmArgsEdit->setPlaceholderText(QStringLiteral("-XX:+UseG1GC"));
            choiceRow->addWidget(m_extraJvmArgsEdit, 1);
        }
        {
            // 启动包装器：在 java 前面插一条命令与它的参数。有档位、可跟随全局 ——
            // 和上面那一格同一个形状。
            //
            // NOTE: 这一格的「自定义」+ 空串是**有意义的覆盖**（这个实例明确不要包装器，
            // 全局配了它也不要）。所以 `override()` 里不能照 javaPath 那条"空的就当你没填"
            // 处理 —— 那会让"关掉全局包装器"变成一个做不到的动作。
            QWidget *cell =
                addOverrideRow(advancedGrid, advancedRow, launchWrapperField(), tr("启动包装器"),
                               tr("在 Java 命令前插入，留空表示不包装。"));
            advancedRow += 2;
            auto *choiceRow = choiceRowOf(launchWrapperField());
            m_launchWrapperEdit = new QLineEdit(cell);
            m_launchWrapperEdit->setObjectName(launchWrapperEditName());
            InputSizing::longValue(m_launchWrapperEdit, "启动包装器：程序与参数，长度不定");  // i18n-ignore
            m_launchWrapperEdit->setPlaceholderText(QStringLiteral("\"D:/tools/wrapper.exe\" --flag"));
            m_launchWrapperEdit->setToolTip(
                tr("含空格的路径要加双引号；参数里不能带双引号。留空表示不包装。"));
            choiceRow->addWidget(m_launchWrapperEdit, 1);
        }
        {
            // 追加参数**没有**「跟随全局 / 自定义」那一对按钮：它不是覆盖层的一项，
            // meta 里也没有对应的全局值可以跟随 —— 全局那一份是 extraJvmArgs，两个是
            // 不同的东西（一个取代、一个追加）。
            QVBoxLayout *cellLayout = nullptr;
            QWidget *cell =
                addTitledRow(advancedGrid, advancedRow, tr("追加 JVM 参数"), m_advancedBox, &cellLayout);
            advancedRow += 2;
            m_appendJvmArgsEdit = new QPlainTextEdit(cell);
            m_appendJvmArgsEdit->setObjectName(appendJvmArgsEditName());
            m_appendJvmArgsEdit->setPlainText(appendJvmArgs.join(QLatin1Char('\n')));
            AutoHeight::install(m_appendJvmArgsEdit, kAppendJvmArgsHeight);  // 随行数撑高，由本页滚动
            cellLayout->addWidget(m_appendJvmArgsEdit);
            cell->setToolTip(appendJvmArgsHint());
        }
        {
            QVBoxLayout *cellLayout = nullptr;
            QWidget *cell = addTitledRow(advancedGrid, advancedRow, tr("追加游戏参数"),
                                         m_advancedBox, &cellLayout);
            advancedRow += 2;
            m_gameArgsEdit = new QPlainTextEdit(cell);
            m_gameArgsEdit->setObjectName(gameArgsEditName());
            m_gameArgsEdit->setAccessibleName(tr("追加游戏参数"));
            m_gameArgsEdit->setTabChangesFocus(true);
            m_gameArgsEdit->setPlaceholderText(QStringLiteral("--disableChat\n--disableMultiplayer"));
            m_gameArgsEdit->setPlainText(m_currentOverride.gameArgs.join(QLatin1Char('\n')));
            AutoHeight::install(m_gameArgsEdit, kAppendJvmArgsHeight);
            cellLayout->addWidget(m_gameArgsEdit);
            m_gameArgsHint = new QLabel(cell);
            m_gameArgsHint->setObjectName(QStringLiteral("instanceGameArgsHint"));
            m_gameArgsHint->setWordWrap(true);
            cellLayout->addWidget(m_gameArgsHint);
            m_gameArgsEdit->installEventFilter(this);
            connect(m_gameArgsEdit, &QPlainTextEdit::textChanged, this, [this] { updateGameArgs(false); });
            updateGameArgs(false);
        }
        {
            // 提醒开关。和上面那行一样：**不是覆盖层的一项**（没有「跟随全局 / 自定义」
            // 那个档位下拉框），它写的是 meta 里的另一个键，由 MainWindow 合并写进去。
            //
            // 放在「高级选项」里而不是摆在五项旁边：它不是一个"值"，摆在那五行之间会让人
            // 以为它也能跟随全局。藏在这里的代价是"关了之后不好找回来"，所以启动时那个
            // 对话框的正文里点名说了它在哪。
            QVBoxLayout *cellLayout = nullptr;
            QWidget *cell = addTitledRow(advancedGrid, advancedRow, tr("版本提醒"), m_advancedBox,
                                         &cellLayout);
            advancedRow += 2;
            m_warnJavaMismatchCheck = new QCheckBox(tr("Java 版本与版本要求不符时提醒"), cell);
            m_warnJavaMismatchCheck->setObjectName(warnJavaMismatchCheckName());
            m_warnJavaMismatchCheck->setChecked(warnJavaMismatch);
            Theme::markSwitch(m_warnJavaMismatchCheck);
            auto *line = new QHBoxLayout;
            line->setSpacing(10);
            line->addWidget(m_warnJavaMismatchCheck);
            line->addWidget(new QLabel(m_warnJavaMismatchCheck->text(), cell));
            line->addStretch(1);
            cellLayout->addLayout(line);
            m_warnJavaMismatchCheck->setToolTip(tr("关闭后使用指定 Java，不再提示版本不符。"));
        }
    }

    // ---------- 导出启动脚本 / 补全版本文件（两颗按钮并排一行）----------
    //
    // 这两件是**动作**，不是设置项：它们不改 wtfml.meta 里的任何一格，所以没有
    // 「跟随全局 / 自定义」那一格档位 —— 和上面「追加参数」「版本提醒」同一个形状
    // （那两个也不是覆盖层的一项）。
    //
    // 按钮文本**直接就是设置名称**（「导出启动脚本」「补全版本文件」并排一行）⇒ 这一对
    // **没有行名**（按钮上那几个字就是名字），两句解释挪去 tooltip + 底下那一行合起来的
    // 说明。
    //
    // NOTE: 说明**不能只放 tooltip**：「导出的那份里带着登录令牌，别发给别人」是一句安全
    // 警告，而 tooltip 得悬停才看得见（理由见 .hpp 里 actionsHint() 那段）。
    // NOTE: 摆在「高级选项」**之后**：这一页从上到下是"这个实例拿什么启动"（Java、内存、
    // 额外参数），两件动作是收尾。而且高级选项默认折叠着，所以打开这一页看到的
    // 顺序是 Java 路径 → 最大内存 → 最小内存 → 两件动作。
    {
        auto [cell, column] = makeZeroColumn(this);

        auto *pairGrid = newActionGrid();
        auto *exportScript = new QPushButton(exportScriptText(), cell);
        exportScript->setObjectName(exportScriptButtonName());
        Theme::markButton(exportScript, Theme::ButtonKind::Neutral);
        exportScript->setToolTip(exportScriptHint());
        connect(exportScript, &QPushButton::clicked, this, [this]() {
            // 默认文件名用**这个实例的目录名**（= 构造时那个 instanceId）：它一定是合法
            // 文件名（建/改名那一关挡过非法字符），而显示名不一定。目录也顺带兜一层底。
            QString dir = QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
            if (dir.isEmpty()) {
                dir = QDir::homePath();
            }
            const QString suggested =
                dir + QLatin1Char('/') + m_instanceId + QStringLiteral(".bat");
            // 开的是 **Windows 自己的保存框**（和上面「浏览…」选 java.exe 同一档：全项目
            // 就剩这几处独立窗，理由见 MainWindow.cpp 里 onAddFolderClicked() 上面那段）。
            // 那个框上的「取消」= 什么都不做（**不是"取消这一页的设置"** —— 这一页没有
            // 那种东西，改过的值早就写进盘里了，见文件头那一段）。
            const QString picked = QFileDialog::getSaveFileName(
                this, exportScriptText(), suggested, tr("批处理文件 (*.bat)"));
            if (picked.isEmpty()) {
                return;
            }
            // 真正"写什么"在 MainWindow 里：这一层够不着 authManager / versionManager
            // （ui/ 不 include src/ 下的头）。见 .hpp 里那个信号的说明。
            emit exportLaunchScriptRequested(picked);
        });
        auto *repair = new QPushButton(repairFilesText(), cell);
        repair->setObjectName(repairFilesButtonName());
        repair->setToolTip(repairFilesHint());
        // 只报"用户想干这件事"：能不能开始（有没有下载在跑 / 这个实例装没装）由
        // MainWindow 说了算，它才知道。**不问路径**，所以这一层没什么可问的了。
        connect(repair, &QPushButton::clicked, this, &InstanceSettingsDialog::repairFilesRequested);
        // 补全文件只在维护页保留入口，启动设置里没有它。
        repair->hide();
        layoutActionButtons(pairGrid, {exportScript});
        column->addLayout(pairGrid);

        cell->setToolTip(actionsHint());
        grid->addWidget(cell, row++, 0, 1, 2);
    }

}


void InstanceSettingsDialog::updateGameArgs(bool save) {
    const auto parsed = InstanceGameArguments::parse(m_gameArgsEdit->toPlainText().split(QLatin1Char('\n')));
    if (parsed.invalidLine != 0) {
        m_gameArgsHint->setText(parsed.reserved
            ? tr("第 %1 行由启动器管理。请移除该行，原有设置仍生效。").arg(parsed.invalidLine)
            : tr("第 %1 行格式有误。每行写 --选项 或 --选项 值，原有设置仍生效。").arg(parsed.invalidLine));
        return;
    }
    m_gameArgsHint->setText(tr("每行写 --选项 或 --选项 值，值可含空格。离开输入框或按 Ctrl+Enter 保存，清空可恢复默认。"));
    if (save && parsed.lines != m_currentOverride.gameArgs) {
        m_currentOverride.gameArgs = parsed.lines;
        notifyEdited();
    }
}

void InstanceSettingsDialog::setJavaRuntimeChoices(const QMap<int, QStringList> &choices) {
    if (!m_javaRuntimeCombo) return;
    JavaRuntimeCombo::fill(m_javaRuntimeCombo, m_javaPathEdit, choices, followText(), tr("自动选择"), customText());
    JavaRuntimeCombo::showChoice(m_javaRuntimeCombo, m_javaPathEdit, m_javaSummary,
                                 m_global.autoJava ? tr("自动选择") : m_global.javaPath);
    m_javaRuntimeCombo->setToolTip(!choices.isEmpty() ? tr("选择本机 Java") : tr("未检测到本机 Java"));
}

/// 启动页在首次打开时建，控件就位后再灌保存的值。
void InstanceSettingsDialog::applyLaunchValues(const Override &current, const GlobalValues &global) {
    // 这一位先立起来：下面 `refreshHints()` 有一道"页还没建就别碰控件"的闸。
    m_launchPageBuilt = true;
    // ---------- 灌值 ----------
    // 跟随时只提示全局选择，不能把全局 Java 的当前路径写成实例覆盖。
    m_javaPathEdit->setText(current.javaPath.value_or(QString()));
    JavaRuntimeCombo::select(m_javaRuntimeCombo, m_javaPathEdit->text(), current.autoJava);
    JavaRuntimeCombo::showChoice(m_javaRuntimeCombo, m_javaPathEdit, m_javaSummary,
                                 global.autoJava ? tr("自动选择") : global.javaPath);
    m_javaPathEdit->setPlaceholderText(current.autoJava || global.autoJava ? tr("自动选择") : global.javaPath);
    m_javaPathEdit->setCursorPosition(0);

    // 旧记录只设 Xmx 时，启动器按手动分配处理。换档前仍保留原记录的字段组合。
    m_manualMemoryMb = current.xmx;
    m_memoryModeChanged = false;
    {
        const QSignalBlocker blockMode(m_memoryModeCombo);
        m_memoryModeCombo->setCurrentIndex(current.autoMemory.value_or(false) ? memoryModeAutoIndex()
            : current.autoMemory.has_value() || current.xmx.has_value() ? memoryModeManualIndex()
                                                                      : memoryModeFollowIndex());
    }

    setChoiceCustom(xmsField(), current.xms.has_value());
    m_memoryMinSpin->setValue(current.xms.value_or(global.xms));

    // 跟随时只读并显示实际采用的全局值。切回「自定义」时恢复本次编辑的草稿，包括空串。
    const auto bindOverride = [this](const QString &field, QLineEdit *edit,
                                     const std::optional<QString> &value, const QString &inherited) {
        setChoiceCustom(field, value.has_value());
        edit->setText(value.value_or(inherited));
        edit->setCursorPosition(0);
        edit->setReadOnly(!value.has_value());
        connect(m_choiceCombos.value(field), &QComboBox::currentIndexChanged, edit,
                [edit, inherited, draft = edit->text()](int index) mutable {
            const bool custom = index == choiceCustomIndex();
            if (!custom) draft = edit->text();
            edit->setReadOnly(!custom);
            const QSignalBlocker block(edit);
            edit->setText(custom ? draft : inherited);
            edit->setCursorPosition(0);
        });
    };
    bindOverride(extraJvmArgsField(), m_extraJvmArgsEdit, current.extraJvmArgs, global.extraJvmArgs);
    bindOverride(launchWrapperField(), m_launchWrapperEdit, current.launchWrapper, global.launchWrapper);

    // 额外参数可能替换整组全局参数。即使文字没变，切换档位时也要更新来源说明。
    const auto updateJvmHint = [this] {
        const bool custom = isCustomChoice(extraJvmArgsField());
        JvmMemoryHint::update(m_memoryModeHint, custom ? m_extraJvmArgsEdit->text() : m_global.extraJvmArgs,
                              custom, appendJvmArgs());
    };
    connect(m_choiceCombos.value(extraJvmArgsField()), &QComboBox::currentIndexChanged, this, updateJvmHint);
    connect(m_extraJvmArgsEdit, &QLineEdit::textChanged, this, updateJvmHint);
    connect(m_appendJvmArgsEdit, &QPlainTextEdit::textChanged, this, updateJvmHint);
    updateJvmHint();

    // ---------- 窗口模式 / 窗口大小 ----------
    if (m_windowModeCombo != nullptr) {
        // 档位：有覆盖就用覆盖那一档、没有就摆**全局那一档**（那一档这时是禁用的，摆出来的
        // 意义是"你跟随的是这一档"）。认不出来的代号（手改过 meta、或者别处写进去的名字）
        // 就退回第 0 项 —— 和 `GlobalValues::windowModeLabel` 那边同一个态度：看不懂的值
        // 不猜它是什么档，摆最保守的那一档（调用方喂进来的第 0 项就是「小窗」，见
        // MainWindow 构造这张表的地方）。
        const QString token = current.windowMode.value_or(global.windowMode);
        const int index = m_windowModeCombo->findData(token);
        {
            // 挡信号：这一发是**灌值**不是用户改的（和上面那条注释同一个理由 —— 不挡的话
            // 打开这一页本身就等于替用户写一次盘，见 notifyEdited() 那条路）。
            const QSignalBlocker block(m_windowModeCombo);
            m_windowModeCombo->setCurrentIndex(index >= 0 ? index : 0);
        }
        setChoiceCustom(windowModeField(), current.windowMode.has_value());
        const int inherited = qMax(0, m_windowModeCombo->findData(global.windowMode));
        connect(m_choiceCombos.value(windowModeField()), &QComboBox::currentIndexChanged, this,
                [this, inherited, draft = m_windowModeCombo->currentIndex()](int choice) mutable {
            const QSignalBlocker block(m_windowModeCombo);
            if (choice == choiceFollowIndex()) draft = m_windowModeCombo->currentIndex();
            m_windowModeCombo->setCurrentIndex(choice == choiceCustomIndex() ? draft : inherited);
        });
    }
    if (m_windowWidthSpin != nullptr) {
        // 分辨率那两格：**以窗口宽那一格有没有值为准**（它们是同一个决定的两半，见 .hpp
        // 里 override() 那段），值本身各自取覆盖或全局那一份。
        setChoiceCustom(windowWidthField(), current.windowWidth.has_value());
        m_windowWidthSpin->setValue(current.windowWidth.value_or(global.windowWidth));
        m_windowHeightSpin->setValue(current.windowHeight.value_or(global.windowHeight));
        const QSize inherited(global.windowWidth, global.windowHeight);
        const QSize initial(m_windowWidthSpin->value(), m_windowHeightSpin->value());
        connect(m_choiceCombos.value(windowWidthField()), &QComboBox::currentIndexChanged, this,
                [this, inherited, draft = initial](int choice) mutable {
            if (choice == choiceFollowIndex()) draft = QSize(m_windowWidthSpin->value(), m_windowHeightSpin->value());
            const QSize shown = choice == choiceCustomIndex() ? draft : inherited;
            const QSignalBlocker blockWidth(m_windowWidthSpin);
            const QSignalBlocker blockHeight(m_windowHeightSpin);
            m_windowWidthSpin->setValue(shown.width());
            m_windowHeightSpin->setValue(shown.height());
        });
    }

    // 每一行下面那句话要等值灌完才刷（它写的是"当前是什么"）。
    //
    // NOTE: 上面那一串是 `setChoiceCustom()`，它**自己挡着信号**（档位下拉框的
    // `currentIndexChanged` 既接 refreshHints 也接写盘那条线，灌值的时候一条都不该
    // 响）—— 所以这一发是这个函数里**唯一**一次算提示的时机，不是"再刷一遍"。
    refreshHints();
}
