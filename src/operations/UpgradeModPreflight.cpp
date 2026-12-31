/**
 * @file UpgradeModPreflight.cpp
 * @brief 见头文件：把只读预检的终态计划判成「哪些模组要改选」和可执行的下一步。
 */
#include "UpgradeModPreflight.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QHash>

namespace UpgradeModPreflight {

QString fingerprint(const QString &instanceId, const QString &game, const QString &loader,
                    const QString &loaderVersion, const QStringList &replaceRows,
                    const QStringList &keptRows) {
    // 顺序无关：同一个方案在两次进页之间行序可能不同（分组、刷新），指纹不能跟着变。
    QStringList replace = replaceRows;
    QStringList kept = keptRows;
    replace.sort();
    kept.sort();
    const QString canonical = QStringList{instanceId, game, loader, loaderVersion,
                                          replace.join(QLatin1Char('\n')),
                                          kept.join(QLatin1Char('\n'))}
                                  .join(QLatin1Char('\x1e'));
    return QString::fromLatin1(
        QCryptographicHash::hash(canonical.toUtf8(), QCryptographicHash::Sha1).toHex());
}

Verdict judge(const Presets::ModInstallPlan &plan, const QStringList &replaceRows,
              const QVariantMap &replacements) {
    Verdict verdict;
    // 计划里的行按 `平台:项目号` 认，界面上按行键（文件名）认：先把这张对照表建好。
    QHash<QString, QString> rowKeyByProject;
    for (const QString &rowKey : replaceRows) {
        const QString projectKey =
            replacements.value(rowKey).toMap().value(QStringLiteral("projectKey")).toString();
        if (!projectKey.isEmpty()) rowKeyByProject.insert(projectKey, rowKey);
    }
    // 计划器已经把「必要前置未解决」沿依赖边回传给父行，所以这里只看用户选中的那几行。
    for (const Presets::ModInstallRow &row : plan.rows) {
        if (row.fromDependency || !row.isFailure()) continue;
        const QString rowKey = rowKeyByProject.value(row.key);
        const QVariantMap info = replacements.value(rowKey).toMap();
        BlockedMod blocked;
        blocked.rowKey = rowKey;
        blocked.projectKey = row.key;
        blocked.title = row.title.trimmed().isEmpty()
                            ? info.value(QStringLiteral("title")).toString()
                            : row.title;
        blocked.problem = row.problem;
        blocked.details = row.details;
        // 新增行（实例里本来没有）没有 `oldFile`：它只能改成「不安装」。
        blocked.added = !rowKey.isEmpty() && info.value(QStringLiteral("oldFile")).toString().isEmpty();
        verdict.blocked.append(blocked);
    }
    // 计划给每一根行最终选中的发行版：预览层据此回写并锁定，下载阶段不再自己挑。
    // 用户 / 评估层自己钉死的那一行（带 `lockVersion` 且不是预检写回的）不回写 —— 锁与前置锁
    // 撞上时计划自己会拦下来，不会静默换掉用户挑的那一版。预检写回的那几行（`planResolved`）
    // 下一趟照样回写，否则第二趟预检会把锁定抹掉、预览又回到「平台最新版」。
    for (const Presets::ModInstallRow &row : plan.rows) {
        if (row.fromDependency || row.status != Presets::ModInstallStatus::Download) continue;
        if (row.version.id.isEmpty() || row.file.filename.isEmpty()) continue;
        const QString rowKey = rowKeyByProject.value(row.key);
        if (rowKey.isEmpty()) continue;
        const QVariantMap info = replacements.value(rowKey).toMap();
        if (info.value(QStringLiteral("lockVersion")).toBool()
            && !info.value(QStringLiteral("planResolved")).toBool()) continue;
        ResolvedMod resolved;
        resolved.rowKey = rowKey;
        resolved.projectKey = row.key;
        resolved.title = row.title.trimmed().isEmpty()
                             ? info.value(QStringLiteral("title")).toString()
                             : row.title;
        resolved.versionId = row.version.id;
        resolved.versionNumber = row.version.versionNumber.isEmpty() ? row.version.id
                                                                    : row.version.versionNumber;
        resolved.fileName = row.file.filename;
        resolved.sha1 = row.file.sha1;
        resolved.size = row.file.size;
        resolved.url = row.file.url;
        resolved.pinSources = row.pinSources;
        resolved.previewVersionId = info.value(QStringLiteral("versionId")).toString();
        verdict.resolved.append(resolved);
        if (resolved.previewVersionId.isEmpty() || resolved.previewVersionId == resolved.versionId) {
            continue;
        }
        verdict.notes.append(resolved.pinSources.isEmpty()
            ? QCoreApplication::translate("UpgradeModPreflight",
                                          "「%1」按依赖闭包改用发行版 %2（预览时是 %3）。")
                  .arg(resolved.title, resolved.versionId, resolved.previewVersionId)
            : QCoreApplication::translate("UpgradeModPreflight",
                                          "「%1」按「%2」的精确前置要求改用发行版 %3（预览时是 %4）。")
                  .arg(resolved.title,
                       resolved.pinSources.join(QCoreApplication::translate("UpgradeModPreflight", "、")),
                       resolved.versionId, resolved.previewVersionId));
    }
    verdict.ok = plan.ok && verdict.blocked.isEmpty();
    if (!verdict.ok && verdict.blocked.isEmpty()) {
        verdict.problem = plan.conflicts.isEmpty()
            ? QCoreApplication::translate("UpgradeModPreflight",
                                          "模组方案的必要前置无法解析，且未能定位到具体模组。")
            : plan.conflicts.join(QCoreApplication::translate("UpgradeModPreflight", "；"));
    }
    return verdict;
}

QString nextStepText(const QList<BlockedMod> &blocked) {
    if (blocked.isEmpty()) return {};
    QStringList names;
    bool added = false;
    bool replaced = false;
    for (const BlockedMod &mod : blocked) {
        const QString name = mod.title.trimmed().isEmpty() ? mod.rowKey.trimmed() : mod.title.trimmed();
        if (!name.isEmpty()) {
            names.append(QCoreApplication::translate("UpgradeModPreflight", "「%1」").arg(name));
        }
        added |= mod.added;
        replaced |= !mod.added;
    }
    if (names.isEmpty()) return {};
    QString choice;
    if (replaced && added) {
        choice = QCoreApplication::translate(
            "UpgradeModPreflight", "「保留启用」或「禁用，保留文件」（新增的那一行改为「不安装」）");
    } else if (replaced) {
        choice = QCoreApplication::translate("UpgradeModPreflight", "「保留启用」或「禁用，保留文件」");
    } else {
        choice = QCoreApplication::translate("UpgradeModPreflight", "「不安装」");
    }
    return QCoreApplication::translate("UpgradeModPreflight",
                                      "下一步：把 %1 在模组表里改成 %2，重新检查后再执行更新。")
        .arg(names.join(QCoreApplication::translate("UpgradeModPreflight", "、")), choice);
}

}  // namespace UpgradeModPreflight
