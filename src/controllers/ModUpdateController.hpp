/**
 * @file ModUpdateController.hpp
 * @brief 实例模组的更新提示策略与按批次撤销。界面只从当前实例发起操作。
 */
#pragma once

#include "manage/UpdatePolicy.hpp"
#include <QPointer>

#include <QCoreApplication>
#include <QObject>
#include <QString>
#include <QStringList>

class MainWindow;
class InstanceSettingsDialog;

class ModUpdateController final : public QObject {
    Q_DECLARE_TR_FUNCTIONS(ModUpdateController)
public:
    explicit ModUpdateController(MainWindow *owner);

    bool undo(QString instanceId, QPointer<InstanceSettingsDialog> page);
    void setIgnored(const QString &instanceId, const QString &path, bool ignored);
    void setPinned(const QString &instanceId, const QString &path, bool pinned);
    void rebuildOutdatedPaths(const QString &instanceId);
    bool dropChangedPins(const QString &instanceId, QHash<QString, QString> observed);

    /// 那一本账写回盘（`<exe>/WTFML/wtfml.updates`）。写不成**只写日志**：用户按的是一颗
    /// "以后别提示我"，弹一个"存不进去"的框除了让他分心以外没有下一步可做。
    bool savePolicy();

    /// 那一本账的**唯一读者入口**（主窗口那份 `InstanceUpdateCheckController` 收尾时要清
    /// 过期固定，`rebuildOutdatedPaths()` 也要读它）。
    UpdatePolicy::Store &policy() { return m_policy; }

private:
    MainWindow &m_owner;
    /// 「忽略某一版」「固定某一版」那一本账。**启动时读一次、改了就写**（见 `savePolicy()`）
    /// —— 和那几份会话缓存不一样，这两档说的是"以后"，必须落盘。
    UpdatePolicy::Store m_policy;
};
