#include "controllers/JavaSettingsController.hpp"
#include <QCoreApplication>

#include "controllers/JavaRuntimeController.hpp"
#include "InlineMessage.hpp"
#include "JavaManageDialog.hpp"
#include "MainWindowUI.hpp"
#include "MemorySlider.hpp"
#include "OverlayHost.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/SystemMemory.hpp"
#include "util/AppPaths.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <functional>
#include <utility>

namespace {
QString memoryText(qint64 mb) {
    if (mb <= 0) return JavaSettingsController::tr("未知");
    if (mb >= 1024) return QStringLiteral("%1 GB").arg(QString::number(double(mb) / 1024.0, 'f', 1));
    return QStringLiteral("%1 MB").arg(mb);
}
}

JavaSettingsController::JavaSettingsController(MainWindowUI *ui, GlobalJavaSettings *settings,
                                               JavaRuntimeController *runtime,
                                               QWidget *dialogParent, Host host, QObject *parent)
    : QObject(parent), m_ui(ui), m_settings(settings), m_runtime(runtime),
      m_dialogParent(dialogParent), m_host(std::move(host)) {
    if (QComboBox *combo = m_ui->getJavaVersionCombo()) {
        connect(combo, &QComboBox::currentIndexChanged, this,
                &JavaSettingsController::onJavaVersionComboChanged);
    }
    connect(runtime, &JavaRuntimeController::busyChanged, this, [this](bool busy) {
        if (m_page != nullptr) m_page->setBusy(busy);
    });
    connect(runtime, &JavaRuntimeController::statusChanged, this,
            [this](const QString &message) { log(message); });
    connect(runtime, &JavaRuntimeController::detectionFinished, this,
            [this](const JavaRuntimeController::Inventory &inventory) {
        ++m_discoveryGeneration;
        m_discoveryPending = false;
        m_scanned = true;
        m_versions.clear();
        for (auto it = inventory.paths.cbegin(); it != inventory.paths.cend(); ++it)
            m_versions.insert(it.key(), it.value().value(0));
        if (m_page) {
            m_page->setInventory(inventory.paths, inventory.details, inventory.added);
            m_page->setSelection(m_settings->autoSelectJava(), m_settings->javaPath());
        }
        refreshVersionCombo();
        emit discoveryFinished();
    });
    connect(runtime, &JavaRuntimeController::runtimeFinished, this,
            [this](int major, bool ok, const QString &path, bool batch) {
        if (ok) {
            log(tr("Java %1 运行时已安装：%2").arg(major).arg(QDir::toNativeSeparators(path)));
        } else {
            log(tr("Java %1 运行时下载失败").arg(major));
            if (!batch && m_page != nullptr && m_page->isVisible())
                InlineMessage::warning(m_ui->overlay(), tr("Java 运行时下载失败"),
                    tr("Java %1 运行时下载失败。\n请重试，或在安装 Java 后选择「检测已有 Java」。"
                       "也可在实例设置中指定 Java。")
                        .arg(major));
        }
    });
    connect(runtime, &JavaRuntimeController::downloadSequenceFinished, this,
            [this](bool batch, int okCount, int failCount, bool cancelled) {
        if (m_page) scanInventory();
        if (cancelled) log(tr("Java 下载队列已停止；当前下载完成后未继续下载下一项。"));
        if (batch && failCount > 0 && m_page != nullptr && m_page->isVisible())
            InlineMessage::warning(m_ui->overlay(), tr("部分 Java 下载失败"),
                tr("已下载 %1 个 Java 运行时，%2 个下载失败。\n请重试，或手动安装后选择「检测已有 Java」。")
                    .arg(okCount).arg(failCount));
    });

    // 自动分配要"随系统可用内存更新"：设置页露着的时候每 2 秒重读一次并刷新展示。
    // 只在自动档 + 设置页可见时跑（见 refreshMemory() 末尾）—— 手动档下读系统内存
    // 没有任何意义，页不在眼前时更新也没人看。
    m_memoryRefreshTimer = new QTimer(this);
    m_memoryRefreshTimer->setInterval(2000);
    connect(m_memoryRefreshTimer, &QTimer::timeout, this, [this]() {
        if (!m_settings->autoMemory() || !memoryPageVisible()) {
            m_memoryRefreshTimer->stop();
            return;
        }
        refreshMemory();
    });
}

bool JavaSettingsController::memoryPageVisible() const {
    QTabWidget *tabs = m_ui->getTabWidget();
    QComboBox *mode = m_ui->getMemoryModeCombo();
    return tabs != nullptr && mode != nullptr &&
           tabs->currentIndex() == MainWindowUI::settingsTabIndex() && mode->isVisible();
}

void JavaSettingsController::log(const QString &message) const {
    if (m_host.log) m_host.log(message);
}

void JavaSettingsController::openManagePage() {
    OverlayHost *overlay = m_ui->overlay();
    if (overlay == nullptr) return;
    if (m_page == nullptr) {
        m_page = new JavaManageDialog(m_dialogParent);
        connect(m_page, &JavaManageDialog::downloadRequested, this,
                &JavaSettingsController::download);
        connect(m_page, &JavaManageDialog::downloadAllMissingRequested, this,
                &JavaSettingsController::downloadAllMissing);
        connect(m_page, &JavaManageDialog::detectRequested, this, &JavaSettingsController::detect);
        connect(m_page, &JavaManageDialog::useAutoRequested, this, &JavaSettingsController::useAuto);
        connect(m_page, &JavaManageDialog::useRuntimeRequested, this,
                &JavaSettingsController::useRuntime);
        connect(m_page, &JavaManageDialog::usePathRequested, this, &JavaSettingsController::usePath);
        connect(m_page, &JavaManageDialog::removeRequested, this, &JavaSettingsController::removeJava);
        connect(m_page, &JavaManageDialog::manualPathRequested, this,
                &JavaSettingsController::browseManualJava);
        connect(m_page, &JavaManageDialog::addScanDirRequested, this,
                &JavaSettingsController::browseScanDir);
        connect(m_page, &JavaManageDialog::clearScanDirsRequested, this,
                &JavaSettingsController::clearScanDirs);
        connect(m_page, &JavaManageDialog::downloadSourceChanged, this,
                [this](const QString &source) {
                    m_settings->setJavaDownloadSource(source);
                    m_settings->save();
                });
        connect(m_page, &QDialog::rejected, m_runtime,
                &JavaRuntimeController::cancelAfterCurrent);
    }
    pushRows();
    m_page->setBusy(m_runtime->isBusy() || m_adding);
    if (!m_adding) scanInventory();
    const int settingsTab = MainWindowUI::settingsTabIndex();
    if (QTabWidget *tabs = m_ui->getTabWidget(); settingsTab >= 0 && settingsTab < tabs->count())
        tabs->setCurrentIndex(settingsTab);
    // 非阻塞开页（见 `OverlayHost::showPage()`）：这一页后面没有一行代码要等它收掉；
    // 页上那一发 `rejected` 照旧接在 `cancelAfterCurrent` 上（返回箭头也是 reject）。
    if (!overlay->showPage(m_page, m_page->titleText(), settingsTab)) {
        log(tr("无法打开 Java 管理页：界面已被另一页占用。"));
    }
}

void JavaSettingsController::resetDiscovery() {
    ++m_discoveryGeneration;
    m_discoveryPending = false;
    m_scanned = false;
    m_versions.clear();
}

void JavaSettingsController::refreshList() {
    if (m_scanned) return;
    m_scanned = true;
    const QString root = AppPaths::javaDir();
    const auto provider = m_host.scanJava;
    queueDiscovery([root, provider] {
        if (provider) return provider(root);
        return root == AppPaths::javaDir() ? GlobalJavaSettings::scanLocalJavaVersions()
                                           : GlobalJavaSettings::scanLocalJavaVersions(root);
    });
}

void JavaSettingsController::applyDetected(const QMap<int, QString> &versions) {
    // 显式检测/下载结果优先于先前自动扫描；自定义 Java 探测也不放回 GUI 线程。
    m_scanned = true;
    const QString pinned = m_settings->javaPath();
    if (pinned.isEmpty() || versions.values().contains(pinned)) {
        ++m_discoveryGeneration;
        m_discoveryPending = false;
        m_versions = versions;
        pushRows();
        emit discoveryFinished();
        return;
    }
    queueDiscovery([versions] { return versions; });
}

void JavaSettingsController::queueDiscovery(std::function<QMap<int, QString>()> scan) {
    const quint64 generation = ++m_discoveryGeneration;
    const QString root = AppPaths::javaDir();
    const QString gameRoot = AppPaths::minecraftDir();
    const QString pinned = m_settings->javaPath();
    m_discoveryPending = true;
    auto *watcher = new QFutureWatcher<QMap<int, QString>>(this);
    connect(watcher, &QFutureWatcher<QMap<int, QString>>::finished, this,
            [this, watcher, generation, root, gameRoot, pinned] {
        const auto versions = watcher->result();
        watcher->deleteLater();
        if (generation != m_discoveryGeneration) return;
        m_discoveryPending = false;
        if (root != AppPaths::javaDir() || gameRoot != AppPaths::minecraftDir() ||
            pinned != m_settings->javaPath()) {
            m_scanned = false;
            refreshList();
            return;
        }
        m_versions = versions;
        pushRows();
        emit discoveryFinished();
    });
    // 手动档下钉的可能是一条扫描压根不认识的路径（另一个盘上的 JDK）。它必须占住自己
    // 主版本那一行 —— 否则同一主版本里"扫描认得的那一条"会显示成正在用的，而实际上
    // 盘上钉的是另一条。自动档照旧：宁可显示扫描结果，也不拿"上次用过"那条冒充。
    const bool manualPinned = !m_settings->autoSelectJava();
    watcher->setFuture(QtConcurrent::run([scan = std::move(scan), pinned, manualPinned] {
        auto versions = scan();
        if (!pinned.isEmpty() && !versions.values().contains(pinned)) {
            const int major = GlobalJavaSettings::probeJavaMajorVersion(pinned);
            if (major > 0 && (manualPinned || !versions.contains(major)))
                versions.insert(major, pinned);
        }
        return versions;
    }));
}

void JavaSettingsController::pushRows() {
    refreshVersionCombo();
    if (m_page == nullptr) return;
    for (int major : JavaManageDialog::managedMajors())
        m_page->setRuntime(major, m_versions.value(major));
    m_page->setExtraScanDirs(m_settings->extraJavaScanDirs());
    m_page->setDownloadSource(m_settings->javaDownloadSource());
    m_page->setSelection(m_settings->autoSelectJava(), m_settings->javaPath());
}

void JavaSettingsController::refreshVersionCombo() {
    QComboBox *combo = m_ui->getJavaVersionCombo();
    if (combo == nullptr) return;
    QSignalBlocker blocker(combo);
    combo->clear();
    combo->addItem(tr("自动选择"), QStringLiteral("__auto__"));

    const auto addMajor = [this, combo](int major) {
        const QString path = m_versions.value(major).trimmed();
        if (path.isEmpty()) return;
        const int index = combo->count();
        combo->addItem(tr("Java %1").arg(major), path);
        combo->setItemData(index, path, Qt::ToolTipRole);
    };
    QList<int> majors = JavaManageDialog::managedMajors();
    for (int major : majors) addMajor(major);
    // 管理页固定列出五个主版本；扫描到别的版本时也让它能在这里被选中，顺序仍从新到旧。
    QList<int> extra = m_versions.keys();
    std::sort(extra.begin(), extra.end(), std::greater<int>());
    for (int major : extra)
        if (!majors.contains(major)) addMajor(major);

    const QString current = m_settings->javaPath().trimmed();
    if (!m_settings->autoSelectJava()) {
        int currentIndex = current.isEmpty() ? -1 : combo->findData(current);
        if (currentIndex < 0) {
            currentIndex = combo->count();
            combo->addItem(tr("手动指定"), current);
            if (!current.isEmpty()) combo->setItemData(currentIndex, current, Qt::ToolTipRole);
        }
        combo->addItem(tr("Java 管理…"), QStringLiteral("__manage__"));
        combo->setCurrentIndex(currentIndex);
    } else {
        combo->addItem(tr("Java 管理…"), QStringLiteral("__manage__"));
        combo->setCurrentIndex(0);
    }
}

void JavaSettingsController::onJavaVersionComboChanged(int index) {
    QComboBox *combo = m_ui->getJavaVersionCombo();
    if (combo == nullptr || index < 0) return;
    const QString data = combo->itemData(index).toString();
    if (data == QLatin1String("__manage__")) {
        refreshVersionCombo();
        if (m_host.openManage) m_host.openManage();
        else openManagePage();
        return;
    }
    if (data == QLatin1String("__auto__")) useAuto();
    else usePath(data);
}

void JavaSettingsController::updatePathLabel() {
    refreshVersionCombo();
}

void JavaSettingsController::useAuto() {
    m_settings->setAutoSelectJava(true);
    m_settings->save();
    updatePathLabel();
    pushRows();
}

void JavaSettingsController::useRuntime(int major) {
    usePath(m_versions.value(major));
}

void JavaSettingsController::usePath(const QString &path) {
    if (path.isEmpty() || (m_page != nullptr && m_page->isBusy())) return;
    m_settings->setAutoSelectJava(false);
    m_settings->setJavaPath(path);
    m_settings->save();
    updatePathLabel();
    pushRows();
}

void JavaSettingsController::browseManualJava() {
    if (m_page == nullptr) return;
    const QString current = m_settings->javaPath();
    // 从正在用的那一份旁边开始找：用户多半就是把启动器带的运行时换成隔壁装的那份。
    const QString startDir = current.isEmpty() ? QString() : QFileInfo(current).absolutePath();
    const QString path = QFileDialog::getOpenFileName(
        m_dialogParent, tr("选择 java.exe"), startDir,
        tr("Java 可执行文件 (java.exe);;所有文件 (*)"));
    if (!path.isEmpty()) addJava(path);
}

void JavaSettingsController::addJava(const QString &path) {
    const QFileInfo info(path.trimmed());
    if (info.fileName().isEmpty() || m_adding || m_runtime->isBusy()) return;
    // Linux 的 Java 可执行文件叫 `java`，Windows 叫 `java.exe`。
#ifdef Q_OS_LINUX
    const QString javaExecName = QStringLiteral("java");
#else
    const QString javaExecName = QStringLiteral("java.exe");
#endif
    if (!info.isFile() || info.fileName().compare(javaExecName, Qt::CaseInsensitive)) {
        log(tr("未找到手动指定的 Java：%1").arg(QDir::toNativeSeparators(info.filePath())));
        InlineMessage::warning(
            m_ui->overlay(), tr("未选择 java.exe"),
            tr("请选择 Java 安装目录 bin 文件夹中的 java.exe。\n%1")
                .arg(QDir::toNativeSeparators(info.filePath())));
        return;
    }
    // 绝对路径：盘上记的、行里画的、以后启动比对的都是它（用户从框里选回来的通常
    // 已经是绝对路径，这一句是给测试和粘进来的相对路径兜底）。
    const QString absolute = info.absoluteFilePath();
    // 认主版本可能要真跑一次 `java -version`（最多 5 秒），所以先进后台；日志里留一句，
    // 免得那几秒里用户以为这一下没反应。
    log(tr("正在识别 Java 主版本：%1").arg(QDir::toNativeSeparators(absolute)));
    m_adding = true;
    if (m_page) m_page->setBusy(true);
    auto *watcher = new QFutureWatcher<QPair<int, QString>>(this);
    connect(watcher, &QFutureWatcher<QPair<int, QString>>::finished, this,
            [this, watcher, absolute] {
                watcher->deleteLater();
                m_adding = false;
                if (m_page) m_page->setBusy(m_runtime->isBusy());
                const int major = watcher->result().first;
                if (major <= 0) {
                    log(tr("无法识别 Java 主版本：%1")
                            .arg(QDir::toNativeSeparators(absolute)));
                    InlineMessage::warning(
                        m_ui->overlay(), tr("Java 不可用"),
                        tr("无法识别 %1 的 Java 主版本。\n请从 Java 安装目录的 bin 文件夹中选择可运行的 java.exe。")
                            .arg(QDir::toNativeSeparators(absolute)));
                    return;
                }
                const QString path = watcher->result().second;
                if (!GlobalJavaSettings::setJavaRegistered(path, true)) {
                    InlineMessage::warning(m_ui->overlay(), tr("无法添加 Java"), tr("无法保存 Java 列表。"));
                    return;
                }
                log(tr("已添加 Java %1：%2").arg(major).arg(QDir::toNativeSeparators(path)));
                scanInventory();
            });
    watcher->setFuture(QtConcurrent::run([absolute] {
        const QString path = QFileInfo(absolute).canonicalFilePath();
        return qMakePair(GlobalJavaSettings::probeJavaMajorVersion(path), path);
    }));
}

bool JavaSettingsController::addScanDir(const QString &path) {
    const QFileInfo info(path.trimmed());
    if (!info.exists() || !info.isDir()) {
        log(tr("未找到扫描目录：%1").arg(QDir::toNativeSeparators(info.filePath())));
        return false;
    }
    if (!m_settings->addExtraJavaScanDir(info.absoluteFilePath())) {
        log(tr("该扫描目录已存在或无法添加：%1").arg(QDir::toNativeSeparators(info.filePath())));
        return false;
    }
    m_settings->save();
    log(tr("已添加 Java 扫描目录：%1").arg(QDir::toNativeSeparators(info.absoluteFilePath())));
    pushRows();
    if (m_page != nullptr) scanInventory(true);
    return true;
}

void JavaSettingsController::clearScanDirs() {
    if (m_settings->extraJavaScanDirs().isEmpty()) return;
    m_settings->clearExtraJavaScanDirs();
    m_settings->save();
    log(tr("已清除额外的 Java 扫描目录。"));
    pushRows();
    if (m_page != nullptr) scanInventory(true);
}

void JavaSettingsController::browseScanDir() {
    if (m_page == nullptr) return;
    const QString current = m_settings->javaPath();
    const QString startDir = current.isEmpty() ? QString() : QFileInfo(current).absolutePath();
    const QString path = QFileDialog::getExistingDirectory(
        m_dialogParent, tr("选择要扫描的 Java 目录"), startDir);
    if (!path.isEmpty()) addScanDir(path);
}

void JavaSettingsController::removeJava(const QString &path) {
    if (m_adding || m_runtime->isBusy() ||
        !GlobalJavaSettings::addedJavaPaths().contains(path, Qt::CaseInsensitive)) return;
    if (!GlobalJavaSettings::setJavaRegistered(path, false)) {
        InlineMessage::warning(m_ui->overlay(), tr("无法移除 Java"), tr("无法保存 Java 列表。"));
        return;
    }
    // 清掉自动模式记住的路径，否则下一次启动还会优先尝试刚移除的 Java。
    if (QDir::fromNativeSeparators(m_settings->javaPath()).compare(path, Qt::CaseInsensitive) == 0) {
        m_settings->setJavaPath({});
        m_settings->setAutoSelectJava(true);
        m_settings->save();
        updatePathLabel();
    }
    scanInventory();
}

void JavaSettingsController::scanInventory(bool refresh) {
    if (m_runtime->isBusy() || m_adding) return;
    ++m_discoveryGeneration;
    m_discoveryPending = false;
    m_runtime->detectInstalled(m_settings->autoSelectJava() ? QString() : m_settings->javaPath(), refresh);
}

void JavaSettingsController::detect() { if (m_page) scanInventory(true); }
void JavaSettingsController::download(int major) {
    if (m_page == nullptr || major <= 0) return;
    m_runtime->downloadRuntime(major, m_page->downloadSource());
}

void JavaSettingsController::downloadAllMissing() {
    if (m_page == nullptr) return;
    const QString source = m_page->downloadSource();
    QList<int> missing;
    for (int major : JavaManageDialog::managedMajors()) {
        if (m_versions.value(major).isEmpty() &&
            JavaManageDialog::downloadSourceSupportsMajor(source, major)) {
            missing.append(major);
        }
    }
    m_runtime->downloadMissing(missing, source);
}

void JavaSettingsController::applyMemoryLimits(qint64 totalMb) {
    const int cap = MainWindowUI::memoryCapForTotalMb(totalMb);
    const int min = MainWindowUI::memoryMaxMinMb();
    const QSignalBlocker blockSpin(m_ui->getMemoryMaxSpin());
    const QSignalBlocker blockSlider(m_ui->getMemoryMaxSlider());
    m_ui->getMemoryMaxSpin()->setRange(min, cap);
    m_ui->getMemoryMaxSlider()->setRangeMb(min, cap);
}

bool JavaSettingsController::clampXmsToXmx(int xmx) {
    if (m_settings->xms() <= xmx) return false;
    m_settings->setXms(xmx);
    return true;
}

void JavaSettingsController::setMemoryModeFromUi() {
    QComboBox *mode = m_ui->getMemoryModeCombo();
    if (mode == nullptr) return;
    const bool wantAuto = mode->currentData().toBool();
    if (wantAuto == m_settings->autoMemory()) {
        refreshMemory();
        return;
    }
    if (wantAuto) {
        // 这一句里面把当前 Xmx/Xms 记成"上次手动档的现场"并落盘。之后 refreshMemory()
        // 才按系统内存重算 —— 顺序不能反，反了记下的就是自动值。
        m_settings->setAutoMemory(true);
    } else {
        m_settings->restoreManualMemory();
    }
    refreshMemory();
}

void JavaSettingsController::refreshMemory() {
    const bool autoMode = m_settings->autoMemory();
    const int beforeXmx = m_settings->xmx();
    const int beforeXms = m_settings->xms();

    // 自动档：**现算**（`refreshSuggestedMemory()` 会读系统内存并改写 Xmx/Xms）；
    // 手动档：只读一次系统内存写说明，**一个数字都不许动**。
    const SystemMemory::Usage usage =
        autoMode ? m_settings->refreshSuggestedMemory() : SystemMemory::read();
    applyMemoryLimits(usage.totalMb);

    const int cap = m_ui->getMemoryMaxSpin()->maximum();
    int xmx = m_settings->xmx();
    if (xmx > cap) {
        log(tr("内存：%1 %2 MB 超过本机物理内存上限，已降为 %3 MB。")
                .arg(autoMode ? tr("自动给出的最大内存") : tr("已保存的最大内存"))
                .arg(xmx)
                .arg(cap));
        m_settings->setXmx(cap);
        xmx = cap;
    }
    if (clampXmsToXmx(xmx)) {
        log(tr("内存：最小内存不能超过最大内存，已同步降为 %1 MB。").arg(xmx));
    }
    if (m_settings->xmx() != beforeXmx || m_settings->xms() != beforeXms) {
        // 自动值变了才落盘（定时器每 2 秒跑一次，不能每趟都写注册表）。
        m_settings->save();
    }

    const QSignalBlocker blockSpin(m_ui->getMemoryMaxSpin());
    const QSignalBlocker blockSlider(m_ui->getMemoryMaxSlider());
    const QSignalBlocker blockMode(m_ui->getMemoryModeCombo());
    if (QComboBox *mode = m_ui->getMemoryModeCombo()) {
        const int index = mode->findData(autoMode);
        if (index >= 0) mode->setCurrentIndex(index);
    }
    m_ui->getMemoryMaxSpin()->setValue(xmx);
    m_ui->getMemoryMaxSpin()->setEnabled(!autoMode);
    m_ui->getMemoryMaxSlider()->setEnabled(!autoMode);
    if (autoMode) {
        // 把手落在**自动值**（= 虚条的头）上。停在"上次手动档"那个位置的话，自动值比它小
        // 时圆圈就浮在一段没填的轨道上，看着像圆圈跟条脱开了（用户报的就是这个）。上次手动
        // 的值写在下面那句说明里（"切回手动分配会恢复 N MB"）。
        m_ui->getMemoryMaxSlider()->setValueMb(xmx);
        m_ui->getMemoryMaxSlider()->setAutoValueMb(xmx);
    } else {
        m_ui->getMemoryMaxSlider()->clearAutoValue();
        m_ui->getMemoryMaxSlider()->setValueMb(xmx);
    }

    QString hint;
    if (autoMode) {
        if (usage.totalMb <= 0) {
            hint = tr("无法读取系统内存，自动分配暂用 %1 MB。切回「手动分配」可恢复之前设置的 %2 MB。")
                       .arg(xmx)
                       .arg(m_settings->manualXmx());
        } else {
            hint = tr("系统总内存为 %1，当前可用 %2。自动分配最大 %3 MB、最小 %4 MB，随可用内存变化。切回「手动分配」可恢复之前设置的 %5 MB。")
                       .arg(memoryText(usage.totalMb), memoryText(usage.availableMb))
                       .arg(xmx)
                       .arg(m_settings->xms())
                       .arg(m_settings->manualXmx());
        }
    } else if (usage.totalMb <= 0) {
        hint = tr("无法读取系统内存，请在右侧直接填写数值。");
    } else {
        hint = tr("系统总内存 %1，当前可用 %2；最小内存由启动器设为 %3 MB。")
                   .arg(memoryText(usage.totalMb), memoryText(usage.availableMb))
                   .arg(m_settings->xms());
    }
    // 这一行管的是主页选中的那个实例；没被选中的实例用它们自己在「实例设置 → 启动」里定的
    // 分配方式与最大内存（见 MainWindow::memoryFollowsSettings()）。
    if (m_host.boundInstanceName) {
        const QString name = m_host.boundInstanceName();
        if (!name.isEmpty()) {
            hint += QLatin1Char('\n') +
                    tr("主页选中「%1」时按这里走；其他实例按各自「启动设置」里的分配方式与最大内存。")
                        .arg(name);
        }
    }
    m_ui->getMemoryHint()->setText(hint);

    // 自动档在设置页露着的时候才需要每 2 秒刷新一次；其他情况立刻停掉。
    if (autoMode && memoryPageVisible()) {
        m_memoryRefreshTimer->start();
    } else {
        m_memoryRefreshTimer->stop();
    }
}

void JavaSettingsController::setWarnMismatchFromUi() {
    const bool warn = m_ui->getJavaWarnMismatchCheck()->isChecked();
    m_settings->setWarnVersionMismatch(warn);
    log(warn ? tr("实例指定的 Java 版本不符时：会提醒。")
             : tr("实例指定的 Java 版本不符时：不再提醒，直接按它指定的 Java 启动。"));
}

void JavaSettingsController::commitMemoryFromSpin() {
    // 自动档下这两个控件是禁用的，值由 refreshMemory() 写；万一有谁绕过程序改了信号，
    // 也不能把自动算出来的值当成用户手填的写回盘。
    if (m_settings->autoMemory()) return;
    const int value = m_ui->getMemoryMaxSpin()->value();
    if (m_ui->getMemoryMaxSlider()->valueMb() != value) {
        const QSignalBlocker block(m_ui->getMemoryMaxSlider());
        m_ui->getMemoryMaxSlider()->setValueMb(value);
    }
    m_settings->setXmx(value);
    clampXmsToXmx(value);
    m_settings->save();
    refreshMemory();
}

void JavaSettingsController::syncMemorySlider() {
    if (m_settings->autoMemory()) return;
    const int value = m_ui->getMemoryMaxSlider()->valueMb();
    if (m_ui->getMemoryMaxSpin()->value() != value) {
        const QSignalBlocker block(m_ui->getMemoryMaxSpin());
        m_ui->getMemoryMaxSpin()->setValue(value);
    }
    if (!m_ui->getMemoryMaxSlider()->isSliderDown()) commitMemoryFromSpin();
}
