/**
 * @file JavaManageDialog.cpp
 * @brief 实现「Java 管理」页：主版本列表与自动选择。
 * @note 版本列表由 managedMajors() 提供，下载/选用动作只发信号。
 */

#include "JavaManageDialog.hpp"
#include "ElidedLabel.hpp"
#include "FlowLayout.hpp"
#include "JavaPathRules.hpp"
#include <QCoreApplication>
#include "Theme.hpp"   // 「重新检测」那一颗的身份（一般性）

#include <QAction>
#include <QClipboard>
#include <QComboBox>
#include <QGuiApplication>
#include <QFont>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPalette>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <utility>

namespace {

/// 独立开出来时的大小。**内嵌到覆盖层里时它不作数**（那一层给的是整个内容区的宽度，
/// 见 OverlayHost::showPage）—— 和 InstanceSettingsDialog 同一个道理：这一句只为
/// 了验证工程能把这个框单独摆出来看。
constexpr int kDialogWidth = 780;
constexpr int kDialogHeight = 440;

/// 那一行说明的字号/配色。和 MainWindowUI 的 addDynamicHint() **同一个形状**
/// （小一号 + PlaceholderText 那档墨色），但那一个是那个文件的匿名 namespace 里的，
/// 跨不过来 —— 与其为了三个属性去动它的可见性，不如在这儿照抄一遍。
void applyHintStyle(QLabel *hint) {
    hint->setWordWrap(true);
    QFont hintFont = hint->font();
    hintFont = Theme::textFont(hintFont, Theme::TextRole::Caption);
    hint->setFont(hintFont);
    QPalette hintPalette = hint->palette();
    hintPalette.setColor(QPalette::WindowText, hintPalette.color(QPalette::PlaceholderText));
    hint->setPalette(hintPalette);
}

}  // namespace

QList<int> JavaManageDialog::managedMajors() {
    return {25, 21, 17, 11, 8};
}

QString JavaManageDialog::rowLabelText(int major) {
    return QCoreApplication::translate("JavaManageDialog", "Java %1：").arg(major);
}

QString JavaManageDialog::pathText(const QString &javaPath) {
    const QString trimmed = javaPath.trimmed();
    return trimmed.isEmpty() ? QCoreApplication::translate("JavaManageDialog", "缺失") : trimmed;
}

QString JavaManageDialog::rowText(int major, const QString &javaPath) {
    return rowLabelText(major) + pathText(javaPath);
}

QString JavaManageDialog::rowButtonText(bool installed) {
    return installed ? QCoreApplication::translate("JavaManageDialog", "重新下载") : QCoreApplication::translate("JavaManageDialog", "下载");
}

QString JavaManageDialog::downloadAllText() {
    return QCoreApplication::translate("JavaManageDialog", "下载所有缺少的 Java");
}

QString JavaManageDialog::detectText() {
    return QCoreApplication::translate("JavaManageDialog", "检测已有 Java");
}

QString JavaManageDialog::manualText() {
    return QCoreApplication::translate("JavaManageDialog", "添加 Java…");
}

QString JavaManageDialog::addScanDirText() {
    return QCoreApplication::translate("JavaManageDialog", "添加扫描目录…");
}

QString JavaManageDialog::clearScanDirsText() {
    return QCoreApplication::translate("JavaManageDialog", "清除扫描目录");
}

QStringList JavaManageDialog::downloadSourceKeys() {
    return {QStringLiteral("adoptium"), QStringLiteral("zulu"), QStringLiteral("graalvm-ce"),
            QStringLiteral("graalvm-ee")};
}

QString JavaManageDialog::downloadSourceText(const QString &key) {
    if (key == QLatin1String("zulu"))
        return QCoreApplication::translate("JavaManageDialog", "Azul Zulu");
    if (key == QLatin1String("graalvm-ce"))
        return QCoreApplication::translate("JavaManageDialog", "GraalVM CE");
    if (key == QLatin1String("graalvm-ee"))
        return QCoreApplication::translate("JavaManageDialog", "Oracle GraalVM（EE）");
    return QCoreApplication::translate("JavaManageDialog", "Temurin（Adoptium）");
}

bool JavaManageDialog::downloadSourceSupportsMajor(const QString &key, int major) {
    if (major <= 0) return false;
    if (key == QLatin1String("graalvm-ce") || key == QLatin1String("graalvm-ee")) {
        return major == 17 || major == 21 || major == 25;
    }
    return key == QLatin1String("adoptium") || key == QLatin1String("zulu");
}

QString JavaManageDialog::autoRowText() {
    return QCoreApplication::translate("JavaManageDialog", "自动（按版本选择）");
}

QString JavaManageDialog::useButtonText() {
    return QCoreApplication::translate("JavaManageDialog", "选用");
}

QString JavaManageDialog::usedMarkText() {
    return QCoreApplication::translate("JavaManageDialog", "（当前）");
}

QString JavaManageDialog::hintText() {
    return QCoreApplication::translate("JavaManageDialog", "「指定 Java」会同时添加并全局选用。「添加 Java」只登记路径，移除登记时保留文件。下载的 Java 保存在启动器目录的 WTFML 文件夹。");
}

QString JavaManageDialog::titleText() const {
    return QCoreApplication::translate("JavaManageDialog", "Java 管理");
}

JavaManageDialog::JavaManageDialog(QWidget *parent) : QDialog(parent) {
    setWindowTitle(titleText());
    // 「确定」都没有：这一页不是"填一张表然后提交"，每一颗按钮点下去就各自去做事，
    // 左上角那颗返回箭头只是关掉这一页（OverlayHost::showPage 接的就是它）。
    resize(kDialogWidth, kDialogHeight);

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(12, 12, 12, 12);
    outer->setSpacing(10);

    // 选用和登记放在列表前。即使检测到很多同版运行时，手动指定也不必滚到底。
    auto *pick = new FlowLayout;
    m_specify = new QPushButton(tr("指定 Java…"), this);
    m_specify->setObjectName(specifyButtonName());
    m_specify->setAutoDefault(false);
    m_specify->setToolTip(tr("选择本机的 Java 可执行文件，验证后设为全局默认。"));
    Theme::markButton(m_specify, Theme::ButtonKind::Accent);
    connect(m_specify, &QPushButton::clicked, this, &JavaManageDialog::specifyPathRequested);
    pick->addWidget(m_specify);
    m_manual = new QPushButton(manualText(), this);
    m_manual->setObjectName(manualButtonName());
    Theme::markButton(m_manual, Theme::ButtonKind::Neutral);
    m_manual->setAutoDefault(false);
    m_manual->setToolTip(tr("登记本机的 Java 可执行文件，保留当前选择。"));
    pick->addWidget(m_manual);
    outer->addLayout(pick);
    auto *hint = new QLabel(hintText(), this);
    hint->setObjectName(hintLabelName());
    applyHintStyle(hint);
    outer->addWidget(hint);

    m_grid = new QGridLayout;
    auto *grid = m_grid;
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(8);
    // 文字列吸收剩余宽度。选用、下载和移除各占固定列，缺失动作不会让其他按钮错位。
    grid->setColumnStretch(0, 1);
    grid->setColumnStretch(1, 0);
    grid->setColumnStretch(2, 0);

    // ---------- 顶上那一行：自动（按版本挑选） ----------
    // 它没有"下载"（自动那一档不是一份运行时，没什么可下的），所以只有「选用」。
    // NOTE: 它占的是同一个网格，下面各行的两颗按钮和它在一条竖线上。
    // "每一行的『选用』都在同一列"是这一页看起来整齐的全部原因。
    m_autoLabel = new QLabel(this);
    m_autoLabel->setObjectName(autoLabelName());
    m_autoLabel->setWordWrap(true);
    grid->addWidget(m_autoLabel, 0, 0);

    m_autoUse = new QPushButton(useButtonText(), this);
    m_autoUse->setObjectName(autoUseButtonName());
    Theme::markButton(m_autoUse, Theme::ButtonKind::Neutral);
    m_autoUse->setAutoDefault(false);
    m_autoUse->setToolTip(QCoreApplication::translate("JavaManageDialog", "不固定 Java，启动时按版本要求自动选择。"));
    grid->addWidget(m_autoUse, 0, 1, Qt::AlignVCenter);
    connect(m_autoUse, &QPushButton::clicked, this, &JavaManageDialog::useAutoRequested);

    int row = 1;
    for (int major : managedMajors()) {
        const Row entry = createRow(major, true);
        placeRow(entry, row);
        m_rows.insert(major, entry);
        ++row;
    }
    outer->addLayout(grid);

    auto *sourceRow = new FlowLayout;
    m_sourceLabel = new QLabel(QCoreApplication::translate("JavaManageDialog", "下载来源"), this);
    m_sourceCombo = new QComboBox(this);
    m_sourceCombo->setObjectName(downloadSourceComboName());
    for (const QString &key : downloadSourceKeys()) {
        m_sourceCombo->addItem(downloadSourceText(key), key);
    }
    m_sourceCombo->setToolTip(QCoreApplication::translate(
        "JavaManageDialog", "GraalVM CE / EE 只提供 Java 17、21、25；ZGC 与 ShenandoahGC 需要新版 Java。"));
    sourceRow->addWidget(m_sourceLabel);
    sourceRow->addWidget(m_sourceCombo);
    outer->addLayout(sourceRow);
    connect(m_sourceCombo, &QComboBox::currentIndexChanged, this, [this] {
        refreshRowAvailability();
        refreshDownloadAllState();
        emit downloadSourceChanged(downloadSource());
    });

    auto *actions = new FlowLayout;
    m_downloadAll = new QPushButton(downloadAllText(), this);
    m_downloadAll->setObjectName(downloadAllButtonName());
    Theme::markButton(m_downloadAll, Theme::ButtonKind::Neutral);
    m_downloadAll->setAutoDefault(false);
    m_downloadAll->setToolTip(
        QCoreApplication::translate("JavaManageDialog", "一次下载上方标记为「缺失」的全部 Java，"
                                                        "已有的保持不变。"));
    m_detect = new QPushButton(detectText(), this);
    m_detect->setObjectName(detectButtonName());
    Theme::markButton(m_detect, Theme::ButtonKind::Neutral);
    m_detect->setAutoDefault(false);
    m_detect->setToolTip(QCoreApplication::translate("JavaManageDialog", "重新扫描本机已安装的 Java。"));
    m_addScanDir = new QPushButton(addScanDirText(), this);
    m_addScanDir->setObjectName(addScanDirButtonName());
    Theme::markButton(m_addScanDir, Theme::ButtonKind::Neutral);
    m_addScanDir->setAutoDefault(false);
    m_addScanDir->setToolTip(QCoreApplication::translate("JavaManageDialog", "选择要递归扫描 Java 的目录。"));
    m_clearScanDirs = new QPushButton(clearScanDirsText(), this);
    m_clearScanDirs->setObjectName(clearScanDirsButtonName());
    Theme::markButton(m_clearScanDirs, Theme::ButtonKind::Neutral);
    m_clearScanDirs->setAutoDefault(false);
    m_clearScanDirs->setVisible(false);
    sourceRow->addWidget(m_downloadAll);
    actions->addWidget(m_detect);
    actions->addWidget(m_addScanDir);
    actions->addWidget(m_clearScanDirs);
    outer->addLayout(actions);
    m_scanDirsLabel = new QLabel(this);
    m_scanDirsLabel->setObjectName(scanDirsLabelName());
    m_scanDirsLabel->setTextFormat(Qt::PlainText);
    applyHintStyle(m_scanDirsLabel);
    m_scanDirsLabel->setVisible(false);
    outer->addWidget(m_scanDirsLabel);

    // 收尾的弹簧：多出来的高度全归它（见上面那段 ★）。
    outer->addStretch(1);

    connect(m_downloadAll, &QPushButton::clicked, this,
            &JavaManageDialog::downloadAllMissingRequested);
    connect(m_detect, &QPushButton::clicked, this, &JavaManageDialog::detectRequested);
    connect(m_manual, &QPushButton::clicked, this, &JavaManageDialog::manualPathRequested);
    connect(m_addScanDir, &QPushButton::clicked, this, &JavaManageDialog::addScanDirRequested);
    connect(m_clearScanDirs, &QPushButton::clicked, this, &JavaManageDialog::clearScanDirsRequested);

    // 各行先按“没装”显示，控制器打开页面后会灌入扫描结果。
    //
    // 这一轮**必须排在所有控件都建出来之后**：`setRuntime()` 会顺着
    // `refreshDownloadAllState()` 去够底下那一排按钮，而那一排是**行循环之后**才摆上来的
    // —— 循环里调它，够到的是个空指针。
    for (int major : managedMajors()) {
        setRuntime(major, QString());
    }

    refreshDownloadAllState();
    refreshUsedMarks();
}

JavaManageDialog::Row JavaManageDialog::createRow(int major, bool primary) {
    Row entry;
    entry.major = major;
    entry.description = new QWidget(this);
    auto *column = new QVBoxLayout(entry.description);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(2);
    auto *path = new ElidedLabel(entry.description);
    path->setElideMode(Qt::ElideMiddle);
    path->setContextMenuPolicy(Qt::ActionsContextMenu);
    entry.copyPath = path->addAction(tr("复制路径"));
    connect(entry.copyPath, &QAction::triggered, path, [copy = entry.copyPath] {
        const QString fullPath = copy->data().toString();
        if (!fullPath.isEmpty()) QGuiApplication::clipboard()->setText(fullPath);
    });
    entry.label = path;
    entry.details = new QLabel(entry.description);
    applyHintStyle(entry.details);
    entry.details->hide();
    for (auto *label : {entry.label, entry.details}) {
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(label == entry.details);
        if (label == entry.details) label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        column->addWidget(label);
    }
    entry.use = new QPushButton(useButtonText(), this);
    entry.use->setAutoDefault(false);
    Theme::markButton(entry.use, Theme::ButtonKind::Neutral);
    entry.remove = new QPushButton(tr("移除"), this);
    entry.remove->setAutoDefault(false);
    entry.remove->setObjectName(QStringLiteral("javaRemoveButton"));
    entry.remove->setToolTip(tr("仅移除手动记录。移除正在选用的 Java 后，全局设置将恢复自动选择。"));
    entry.remove->hide();
    Theme::markButton(entry.remove, Theme::ButtonKind::Ghost);
    connect(entry.remove, &QPushButton::clicked, this, [this, button = entry.remove] {
        emit removeRequested(button->property("javaPath").toString());
    });
    if (primary) {
        entry.label->setObjectName(rowLabelName(major));
        entry.use->setObjectName(useButtonName(major));
        connect(entry.use, &QPushButton::clicked, this, [this, major] { emit useRuntimeRequested(major); });
        entry.button = new QPushButton(this);
        entry.button->setObjectName(rowButtonName(major));
        Theme::markButton(entry.button, Theme::ButtonKind::Ghost);
        entry.button->setAutoDefault(false);
        connect(entry.button, &QPushButton::clicked, this, [this, major] { emit downloadRequested(major); });
    } else {
        entry.use->setObjectName(QStringLiteral("javaUsePathButton"));
        connect(entry.use, &QPushButton::clicked, this, [this, button = entry.use] {
            emit usePathRequested(button->property("javaPath").toString());
        });
    }
    return entry;
}

void JavaManageDialog::placeRow(const Row &entry, int index) {
    m_grid->addWidget(entry.description, index, 0);
    m_grid->addWidget(entry.use, index, 1, Qt::AlignVCenter);
    if (entry.button) m_grid->addWidget(entry.button, index, 2, Qt::AlignVCenter);
    m_grid->addWidget(entry.remove, index, 3, Qt::AlignVCenter);
}

void JavaManageDialog::setInventory(const QMap<int, QStringList> &paths,
                                    const QMap<QString, QString> &details, const QStringList &added) {
    // 保留固定下载按钮，只有额外路径会随扫描结果增减。
    for (const auto &entry : std::as_const(m_extraRows)) {
        for (QWidget *widget : {entry.description, static_cast<QWidget *>(entry.use),
                                static_cast<QWidget *>(entry.remove)}) {
            m_grid->removeWidget(widget);
            widget->hide();
            widget->deleteLater();
        }
    }
    m_extraRows.clear();
    auto groups = paths;
    for (int major : managedMajors()) {
        if (groups[major].isEmpty()) groups[major].append(QString());
    }
    for (const auto &path : added) {
        if (!details.contains(path)) groups[0].append(path);
    }
    int row = 1;
    auto it = groups.cend();
    while (it != groups.cbegin()) {
        --it;
        const int major = it.key();
        bool primary = m_rows.contains(major);
        for (const auto &path : it.value()) {
            if (primary) setRuntime(major, path);
            Row &entry = primary ? m_rows[major] : m_extraRows.emplaceBack(createRow(major, false));
            entry.path = path;
            entry.installed = major > 0 && !path.isEmpty();
            entry.details->setText(major ? details.value(path) : tr("不可用，请检查文件路径。"));
            entry.details->setVisible(!entry.details->text().isEmpty());
            entry.use->setVisible(entry.installed);
            entry.use->setProperty("javaPath", path);
            entry.remove->setProperty("javaPath", path);
            entry.remove->setVisible(added.contains(path, JavaPathRules::sensitivity));
            placeRow(entry, row++);
            primary = false;
        }
    }
    refreshUsedMarks();
}

void JavaManageDialog::setRuntime(int major, const QString &javaPath) {
    auto it = m_rows.find(major);
    if (it == m_rows.end()) {
        // 不在固定管理列表中，忽略而不是临时加行。
        return;
    }
    Row &entry = it.value();
    entry.path = javaPath.trimmed();
    entry.installed = !entry.path.isEmpty();
    entry.button->setText(rowButtonText(entry.installed));
    // 说明里那句"点下去会发生什么"由 refreshRowAvailability() 按下载来源与状态写：
    // 该来源不提供这一档时写明原因，否则写清是覆盖现有的那份还是新装一份。
    refreshRowAvailability();
    // 「选用」在没装的那几行上是**藏起来**的，不是画灰 —— 灰按钮的位置上写着一个
    // "现在不能按"，而这一行压根没有可选的路径，那不是"暂时不行"，是"还没有"。
    // （这也是这一层别处的取向：挪不动的那一侧不画。）
    entry.use->setVisible(entry.installed);
    refreshUsedMarks();
    refreshDownloadAllState();
}

void JavaManageDialog::setSelection(bool autoSelect, const QString &javaPath) {
    m_autoSelect = autoSelect;
    m_selectedPath = javaPath.trimmed();
    refreshUsedMarks();
}

void JavaManageDialog::setExtraScanDirs(const QStringList &dirs) {
    const bool has = !dirs.isEmpty();
    if (m_scanDirsLabel != nullptr) {
        m_scanDirsLabel->setText(
            QCoreApplication::translate("JavaManageDialog", "额外扫描目录：%1")
                .arg(dirs.join(QStringLiteral("; "))));
        m_scanDirsLabel->setVisible(has);
    }
    if (m_clearScanDirs != nullptr) {
        m_clearScanDirs->setVisible(has);
        m_clearScanDirs->setEnabled(!m_busy && has);
    }
}

QString JavaManageDialog::downloadSource() const {
    return m_sourceCombo != nullptr ? m_sourceCombo->currentData().toString()
                                    : QStringLiteral("adoptium");
}

void JavaManageDialog::setDownloadSource(const QString &key) {
    if (m_sourceCombo == nullptr) return;
    const int index = m_sourceCombo->findData(key);
    const QSignalBlocker block(m_sourceCombo);
    m_sourceCombo->setCurrentIndex(index >= 0 ? index : 0);
    refreshRowAvailability();
    refreshDownloadAllState();
}

bool JavaManageDialog::isInstalled(int major) const {
    const auto it = m_rows.constFind(major);
    return it != m_rows.constEnd() && it.value().installed;
}

bool JavaManageDialog::hasMissing() const {
    for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it) {
        if (!it.value().installed) {
            return true;
        }
    }
    return false;
}

void JavaManageDialog::setBusy(bool busy) {
    m_busy = busy;
    for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it) {
        it.value().use->setEnabled(!busy);
    }
    m_detect->setEnabled(!busy);
    m_specify->setEnabled(!busy);
    if (m_manual != nullptr) m_manual->setEnabled(!busy);
    if (m_addScanDir != nullptr) m_addScanDir->setEnabled(!busy);
    if (m_clearScanDirs != nullptr) m_clearScanDirs->setEnabled(!busy && !m_clearScanDirs->isHidden());
    if (m_sourceCombo != nullptr) m_sourceCombo->setEnabled(!busy);
    refreshRowAvailability();
    refreshUsedMarks();
    refreshDownloadAllState();
}

bool JavaManageDialog::hasDownloadableMissing() const {
    const QString source = downloadSource();
    for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it) {
        if (!it.value().installed && downloadSourceSupportsMajor(source, it.key())) return true;
    }
    return false;
}

void JavaManageDialog::refreshRowAvailability() {
    const QString source = downloadSource();
    for (auto it = m_rows.begin(); it != m_rows.end(); ++it) {
        Row &entry = it.value();
        const int major = it.key();
        const bool supported = downloadSourceSupportsMajor(source, major);
        entry.button->setEnabled(!m_busy && supported);
        if (!supported) {
            entry.button->setToolTip(QCoreApplication::translate(
                "JavaManageDialog", "该下载来源不提供 Java %1。").arg(major));
        } else {
            entry.button->setToolTip(
                entry.installed
                    ? QCoreApplication::translate("JavaManageDialog", "重新下载 Java %1 并替换已安装的版本。").arg(major)
                    : QCoreApplication::translate("JavaManageDialog", "下载并安装 Java %1。").arg(major));
        }
    }
}

void JavaManageDialog::refreshDownloadAllState() {
    // 忙的时候一律禁掉（理由见 .hpp）；闲的时候只在**真有能下载的缺项**才亮 ——
    // 一个都不缺时那颗按钮点下去什么都不会发生，留着它可点就是让用户白点一下。
    m_downloadAll->setEnabled(!m_busy && hasDownloadableMissing());
}

void JavaManageDialog::refreshUsedMarks() {
    // 手动档按**路径**认行（见 .hpp：钉的可能是这一页压根不管的一份 Java，那时
    // 一条都不带记号，这是实话）。
    const bool autoUsed = m_autoSelect;
    m_autoLabel->setText(autoRowText() + (autoUsed ? usedMarkText() : QString()));
    // 正在用的那一条，它那颗「选用」是灰的：再点一次什么都不会变。**画灰而不是藏**
    // —— 这一条确实存在、也确实选得动，只是现在已经是它了（和"没装"那种不一样）。
    m_autoUse->setEnabled(!m_busy && !autoUsed);

    const auto update = [this](const Row &entry) {
        const bool used = !m_autoSelect && entry.path.compare(m_selectedPath, JavaPathRules::sensitivity) == 0
                          && !entry.path.isEmpty();
        const QString text = entry.major ? rowText(entry.major, entry.path) : entry.path;
        entry.label->setText(text + (used ? usedMarkText() : QString()));
        const QString nativePath = QDir::toNativeSeparators(entry.path);
        entry.label->setToolTip(nativePath);
        entry.copyPath->setData(nativePath);
        entry.copyPath->setEnabled(!entry.path.isEmpty());
        entry.use->setEnabled(!m_busy && entry.installed && !used);
        entry.remove->setEnabled(!m_busy);
    };
    for (const auto &entry : std::as_const(m_rows)) update(entry);
    for (const auto &entry : std::as_const(m_extraRows)) update(entry);
}
