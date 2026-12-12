#pragma once

#include <QObject>
#include <QVariant>

class InstanceSettingsDialog;
class MainWindow;

// Owns the construction and signal wiring of the large instance-settings page.
// MainWindow keeps a compatibility entry point while this controller coordinates
// the page's domain controllers and file-management actions.
class InstanceDialogController final : public QObject {
    Q_OBJECT
public:
    explicit InstanceDialogController(MainWindow *owner);
    void open(const QString &versionId, const QString &pageKey);

    static QVariantMap gameDefaults(bool keys);
    static bool editGameDefaults(bool keys, const QVariantMap &edits);
    static QString applyGameDefaults(const QString &instanceId, const QVariantMap &values);

signals:
    void gameDefaultsCaptured(bool keys);

private:
    void changeGameDefaults(InstanceSettingsDialog &dialog, const QString &targetId, bool keys, bool save);

    /// 存档页的批量复制 / 删除（世界是文件夹，不走文件批量那一套）。
    void applyWorldBatch(InstanceSettingsDialog &dialog, QString instanceId, const QStringList &paths,
                         bool remove);
    /// 跨版本 / 加载器复制或移动时，给选中的模组在目标实例里下载匹配版本。
    ///
    /// 身份反查、版本查询、依赖补齐和落盘都复用 `Presets::PresetModInstaller`；这里只做
    /// 三件事：把选中的文件换算成平台引用、按目标实例的版本/加载器启动安装器、成功后按
    /// `move` 删除已经真正落进目标的那些来源文件。找不到匹配版本的那几条不改盘。
    void startModAutoDownload(const QString &sourceId, const QString &destId,
                              const QString &destLabel, const QStringList &paths, bool move,
                              InstanceSettingsDialog *dialog);

    MainWindow *m_owner = nullptr;
};
