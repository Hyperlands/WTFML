#pragma once
#include "operations/UpgradeModPreflight.hpp"
#include "presets/PresetTypes.hpp"
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantMap>
class InstanceSettingsDialog;
class VersionManager;
class ResourceStore;
class OverlayHost;
namespace InstanceIconLookup { struct Options; }

// Read-only assessment. Owned by the instance page; never installs or changes files.
namespace UpgradeAssessment {
struct PickerTarget {
    QString id;
    QString gameVersion;
    QString loader;
};
struct PickerMismatch {
    bool gameVersion = false;
    bool loader = false;
};
/// 批量读取拖入的模组声明，在后台线程调用。
QHash<QString, PickerMismatch> checkDroppedMods(const QStringList &paths, const QList<PickerTarget> &targets);

/// 模组检查表里「Fabric API」那一行（#167，实例里没有、目标是 Fabric 时才有）的键。
/// 别的行用的是文件名，文件名不会以冒号开头，所以撞不上。
inline QString fabricApiRowKey() { return QStringLiteral(":fabric-api"); }

/// 选了「替换 / 安装」的那几行 → 交给下载阶段的引用（@p info 是 `upgradeModReplacements`）。
/// 新增的那一行（`oldFile` 为空）排第一，带 `lockVersion` 的行锁定预览时那一版：别的替换项把它
/// 当前置带进来时按项目去重，留下的是这一条，版本不变。某一行信息不全回空表，@p badFile 写那一行。
/// @p honorPlanLocks 为假时忽略上一趟预检写回的 `planResolved` 锁（只保留用户 / 评估硬锁）。
QList<Presets::ModReference> replacementReferences(const QStringList &files, const QVariantMap &info,
                                                  QHash<QString, QVariantMap> *selectedByProject,
                                                  QString *badFile, bool honorPlanLocks = true);

/// 把只读预检的终态计划写回预览（按 `平台:项目号` 认），并重画检查表与变更清单。
///
/// 预览这一层自己只按「平台在目标版本下最新那一版」挑；计划层还会按**精确前置锁**（某个父发行版
/// 声明了 `version_id`）改选。两边不一致时下载阶段会把整趟更新回滚，而报告只会说「平台变了」。
/// 以计划为准写回并锁定（`lockVersion`）之后，预览显示的就是最终要下的那一版，下载阶段不再自己挑。
void applyResolvedVersions(InstanceSettingsDialog *dialog,
                           const QList<UpgradeModPreflight::ResolvedMod> &resolved);

struct ServerModSelection {
    bool accepted = false;
    QStringList disable;
    QStringList disabledProjectKeys;
    QStringList replace;
    QVariantMap replacements;
    QByteArray sourceSnapshot;
};

QByteArray serverModSnapshot(const QString &root);
ServerModSelection reviewServerMods(OverlayHost *overlay, ResourceStore *store,
                                    const QString &root, const QString &serverId,
                                    const QString &game, const QString &loader,
                                    const QString &loaderVersion, const QString &javaPath,
                                    const InstanceIconLookup::Options &identity);

void attach(InstanceSettingsDialog *dialog, VersionManager *versions, ResourceStore *store,
            const QString &sourceId, const QString &root, const QString &identityCache);
/// 这一趟检查还没出结果（本地还在读、平台还在问，或者扫描还没开始）。升级页的「正在检查兼容性…」
/// 只认这一问：不拿「表里有没有模组行」去猜 —— 零模组的实例（原版升 Fabric）永远没有模组行。
bool checkPending(const QObject *dialog);
/// 测试用：关掉扫描里按**墙钟**计的预算（嵌套 JAR 10 s、旧 Forge 注解 8 s）。这两步每次都要起一个
/// PowerShell 进程，机器一慢就会超预算、把结果如实标成"无法确认" —— 产品里这是对的，测试里
/// 这就成了"看机器快不快"。按条数计的预算照旧生效。默认开着。
void setWallClockBudgetsForTesting(bool enabled);
}
