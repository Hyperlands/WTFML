#pragma once

#include <QObject>
#include <QVariant>
#include <functional>

namespace TransferApply { struct ModTransferResult; }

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
    static QString applyGameDefaults(const QString &instanceId, const QVariantMap &values);

private:
    void changeGameDefaults(InstanceSettingsDialog &dialog, const QString &targetId, bool keys, bool save);

    void installCompatibleMods(QObject *operation, const QString &sourceId,
                               const QString &sourceDir, const QString &destination,
                               const QStringList &paths, const QString &game, const QString &loader,
                               bool move, const std::function<bool()> &cancelled,
                               const std::function<void(const QString &)> &progress,
                               const std::function<void(const TransferApply::ModTransferResult &)> &done);
    /// 存档页的批量复制 / 删除（世界是文件夹，不走文件批量那一套）。
    void applyWorldBatch(InstanceSettingsDialog &dialog, QString instanceId, const QStringList &paths,
                         bool remove);

    MainWindow *m_owner = nullptr;
};
