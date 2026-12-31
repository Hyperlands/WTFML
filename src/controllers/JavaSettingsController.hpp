#pragma once

#include <QMap>
#include <QObject>
#include <QString>

#include <functional>

class GlobalJavaSettings;
class JavaManageDialog;
class JavaRuntimeController;
class MainWindowUI;
class QTimer;
class QWidget;

class JavaSettingsController final : public QObject {
    Q_OBJECT

public:
    struct Host {
        std::function<void(const QString &)> log;
        /// 可选扫描提供方，在工作线程执行；必须只捕获可独立存活的值。
        std::function<QMap<int, QString>(const QString &)> scanJava = {};
        /// 下拉框末尾的「Java 管理…」入口；走主窗口的「等覆盖层空闲再开」路径。
        std::function<void()> openManage = {};
        /// 主页「已安装版本」里选中的那个实例的显示名（没选 = 空串）。设置页的内存那一行
        /// 管的就是它，句末要写清这一点。
        std::function<QString()> boundInstanceName = {};
    };

    JavaSettingsController(MainWindowUI *ui, GlobalJavaSettings *settings,
                           JavaRuntimeController *runtime, QWidget *dialogParent, Host host,
                           QObject *parent = nullptr);

    void openManagePage();
    void resetDiscovery();
    void refreshList();
    void refreshMemory();
    void updatePathLabel();
    void useAuto();
    void useRuntime(int major);
    /// 登记只更新候选，选用时才修改全局模式。
    void addJava(const QString &path);
    void removeJava(const QString &path);
    /// 添加一个额外的 Java 扫描目录并立刻持久化；目录不存在或已在列表里返回 false。
    bool addScanDir(const QString &path);
    void clearScanDirs();
    void detect();
    void download(int major);
    void downloadAllMissing();
    void setWarnMismatchFromUi();
    void commitMemoryFromSpin();
    void syncMemorySlider();
    void setMemoryModeFromUi();
    void applyMemoryLimits(qint64 totalMb);
    bool clampXmsToXmx(int xmxMb);
    void applyDetected(const QMap<int, QString> &versions);
    bool discoveryPending() const { return m_discoveryPending; }

signals:
    void discoveryFinished();

private:
    void browseManualJava();
    /// 按扫描结果重建「Java 版本」下拉框；末尾保留管理页入口。
    void refreshVersionCombo();
    void onJavaVersionComboChanged(int index);
    /// 「添加扫描目录…」那一颗：开系统选目录框，选完交给 `addScanDir()`。
    void browseScanDir();
    void usePath(const QString &path);
    void scanInventory(bool refresh = false);
    void queueDiscovery(std::function<QMap<int, QString>()> scan);
    void pushRows();
    void log(const QString &message) const;
    bool memoryPageVisible() const;

    MainWindowUI *m_ui = nullptr;
    GlobalJavaSettings *m_settings = nullptr;
    JavaRuntimeController *m_runtime = nullptr;
    QWidget *m_dialogParent = nullptr;
    Host m_host;
    JavaManageDialog *m_page = nullptr;
    QTimer *m_memoryRefreshTimer = nullptr;
    bool m_scanned = false;
    bool m_discoveryPending = false;
    quint64 m_discoveryGeneration = 0;
    QMap<int, QString> m_versions;
    bool m_adding = false;
};
