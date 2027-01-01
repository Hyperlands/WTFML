/**
 * @file UpgradeModPreflightTests.cpp
 * @brief 实例更新只读依赖预检的判据（#469）：指纹、哪些模组要改选、下一步怎么写。
 */
#include "Support.hpp"

#include "operations/UpgradeModPreflight.hpp"

namespace {

Presets::ModInstallRow makeRow(const QString &key, const QString &title,
                               Presets::ModInstallStatus status, bool fromDependency = false) {
    Presets::ModInstallRow row;
    row.key = key;
    row.title = title;
    row.required = true;
    row.fromDependency = fromDependency;
    row.status = status;
    return row;
}

QVariantMap makeReplacement(const QString &projectKey, const QString &oldFile, const QString &title) {
    return QVariantMap{{QStringLiteral("projectKey"), projectKey},
                       {QStringLiteral("oldFile"), oldFile},
                       {QStringLiteral("title"), title}};
}

/// 计划里一条「要下」的行：发行版与主文件都齐了。
Presets::ModInstallRow makeDownloadRow(const QString &key, const QString &title,
                                       const QString &versionId, const QString &fileName) {
    Presets::ModInstallRow row = makeRow(key, title, Presets::ModInstallStatus::Download);
    row.version.id = versionId;
    row.version.versionNumber = versionId;
    row.file.filename = fileName;
    row.file.sha1 = QStringLiteral("62a70961a5b3e06938e06ab5f2dc4c5a51cf3323");
    row.file.size = 1885572;
    row.file.url = QStringLiteral("https://cdn.example.invalid/") + fileName;
    return row;
}

}  // namespace

void runUpgradeModPreflightTests() {
    // ---- 指纹：同一实例 + 同一目标 + 同一模组选择 ----
    {
        const QStringList replace{QStringLiteral("a.jar"), QStringLiteral("b.jar")};
        const QStringList kept{QStringLiteral("c.jar")};
        const QString first = UpgradeModPreflight::fingerprint(
            QStringLiteral("src"), QStringLiteral("1.21.4"), QStringLiteral("fabric"),
            QStringLiteral("0.16.0"), replace, kept);
        const QString second = UpgradeModPreflight::fingerprint(
            QStringLiteral("src"), QStringLiteral("1.21.4"), QStringLiteral("fabric"),
            QStringLiteral("0.16.0"), {QStringLiteral("b.jar"), QStringLiteral("a.jar")}, kept);
        check(first.size() == 40 && first == second, "UPF1 行序不影响指纹", first);
        check(UpgradeModPreflight::fingerprint(QStringLiteral("src"), QStringLiteral("1.21.5"),
                                               QStringLiteral("fabric"), QStringLiteral("0.16.0"),
                                               replace, kept) != first,
              "UPF1 换了目标游戏版本就是另一份方案");
        check(UpgradeModPreflight::fingerprint(QStringLiteral("src"), QStringLiteral("1.21.4"),
                                               QStringLiteral("fabric"), QStringLiteral("0.16.1"),
                                               replace, kept) != first,
              "UPF1 换了加载器版本就是另一份方案");
        check(UpgradeModPreflight::fingerprint(QStringLiteral("src"), QStringLiteral("1.21.4"),
                                               QStringLiteral("fabric"), QStringLiteral("0.16.0"),
                                               {QStringLiteral("a.jar")}, kept) != first,
              "UPF1 改了一行的选择就是另一份方案");
        check(UpgradeModPreflight::fingerprint(QStringLiteral("other"), QStringLiteral("1.21.4"),
                                               QStringLiteral("fabric"), QStringLiteral("0.16.0"),
                                               replace, kept) != first,
              "UPF1 换了实例就是另一份方案");
    }

    // ---- 方案解得开：不拦 ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = true;
        plan.rows.append(makeRow(QStringLiteral("modrinth:sodium"), QStringLiteral("Sodium"),
                                 Presets::ModInstallStatus::Download));
        const QVariantMap replacements{
            {QStringLiteral("sodium.jar"),
             makeReplacement(QStringLiteral("modrinth:sodium"), QStringLiteral("sodium.jar"),
                             QStringLiteral("Sodium"))}};
        const auto verdict = UpgradeModPreflight::judge(plan, {QStringLiteral("sodium.jar")}, replacements);
        check(verdict.ok && verdict.blocked.isEmpty() && verdict.problem.isEmpty(),
              "UPF2 方案解得开时不拦任何模组");
        check(UpgradeModPreflight::nextStepText(verdict.blocked).isEmpty(),
              "UPF2 没有被拦下的模组时不写下一步");
    }

    // ---- 必要前置解不开：点名到模组，下一步可执行 ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = false;
        Presets::ModInstallRow parent = makeRow(QStringLiteral("modrinth:zoomify"),
                                               QStringLiteral("Zoomify"),
                                               Presets::ModInstallStatus::Unknown);
        parent.problem = QStringLiteral("必要前置「Some Library」未解决：版本列表中无匹配「1.21.4 fabric」的发行版。");
        plan.rows.append(parent);
        // 依赖展开出来的那一行不单独拦：用户改的是他选中的那一行。
        Presets::ModInstallRow child = makeRow(QStringLiteral("modrinth:lib"), QStringLiteral("Some Library"),
                                               Presets::ModInstallStatus::Missing, true);
        child.problem = QStringLiteral("版本列表中无匹配「1.21.4 fabric」的发行版。");
        plan.rows.append(child);
        const QVariantMap replacements{
            {QStringLiteral("zoomify.jar"),
             makeReplacement(QStringLiteral("modrinth:zoomify"), QStringLiteral("zoomify.jar"),
                             QStringLiteral("Zoomify"))}};
        const auto verdict = UpgradeModPreflight::judge(plan, {QStringLiteral("zoomify.jar")}, replacements);
        check(!verdict.ok && verdict.blocked.size() == 1 && verdict.problem.isEmpty(),
              "UPF3 只拦用户选中的那一行", QString::number(verdict.blocked.size()));
        const auto &blocked = verdict.blocked.first();
        check(blocked.rowKey == QStringLiteral("zoomify.jar") && !blocked.added
                  && blocked.title == QStringLiteral("Zoomify")
                  && blocked.problem.contains(QStringLiteral("Some Library")),
              "UPF3 被拦下的那一行带着文件名、名字与原因", blocked.problem);
        const QString next = UpgradeModPreflight::nextStepText(verdict.blocked);
        check(next.contains(QStringLiteral("Zoomify")) && next.contains(QStringLiteral("保留启用"))
                  && next.contains(QStringLiteral("禁用，保留文件")),
              "UPF3 下一步点名到模组并给出两种改选", next);
    }

    // ---- 新增的那一行（实例里本来没有）：只能改「不安装」 ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = false;
        Presets::ModInstallRow row = makeRow(QStringLiteral("modrinth:fabric-api"),
                                             QStringLiteral("Fabric API"),
                                             Presets::ModInstallStatus::Missing);
        row.problem = QStringLiteral("平台未提供可用版本。");
        plan.rows.append(row);
        const QVariantMap replacements{
            {QStringLiteral(":fabric-api"),
             makeReplacement(QStringLiteral("modrinth:fabric-api"), QString(),
                             QStringLiteral("Fabric API"))}};
        const auto verdict = UpgradeModPreflight::judge(plan, {QStringLiteral(":fabric-api")}, replacements);
        check(verdict.blocked.size() == 1 && verdict.blocked.first().added,
              "UPF4 新增行按「不安装」那一档拦", verdict.blocked.first().rowKey);
        const QString next = UpgradeModPreflight::nextStepText(verdict.blocked);
        check(next.contains(QStringLiteral("不安装")) && !next.contains(QStringLiteral("保留启用")),
              "UPF4 新增行的下一步只给「不安装」", next);
    }

    // ---- 拦不到具体某一行的失败：仍然不放行，原因写进 problem ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = false;
        plan.conflicts.append(QStringLiteral("「A」与「B」不能同时安装。"));
        plan.rows.append(makeRow(QStringLiteral("modrinth:a"), QStringLiteral("A"),
                                 Presets::ModInstallStatus::Download));
        const QVariantMap replacements{
            {QStringLiteral("a.jar"),
             makeReplacement(QStringLiteral("modrinth:a"), QStringLiteral("a.jar"),
                             QStringLiteral("A"))}};
        const auto verdict = UpgradeModPreflight::judge(plan, {QStringLiteral("a.jar")}, replacements);
        check(!verdict.ok && verdict.blocked.isEmpty() && verdict.problem.contains(QStringLiteral("不能同时安装")),
              "UPF5 计划级冲突不放行，且原因写在 problem 里", verdict.problem);
    }

    // ---- 预览与计划挑了不同的发行版：以计划为准回写（精确前置锁） ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = true;
        Presets::ModInstallRow sodium = makeDownloadRow(
            QStringLiteral("modrinth:AANobbMI"), QStringLiteral("Sodium"),
            QStringLiteral("xJZxADzI"), QStringLiteral("sodium-fabric-0.9.2+mc26.2.jar"));
        sodium.pinnedVersionId = QStringLiteral("xJZxADzI");
        sodium.pinSources = QStringList{QStringLiteral("Iris（modrinth:YL57xq9U）")};
        plan.rows.append(sodium);
        plan.rows.append(makeDownloadRow(QStringLiteral("modrinth:YL57xq9U"), QStringLiteral("Iris"),
                                         QStringLiteral("gxZWWnKH"),
                                         QStringLiteral("iris-fabric-1.11.4+mc26.2.jar")));

        QVariantMap sodiumInfo = makeReplacement(QStringLiteral("modrinth:AANobbMI"),
                                                 QStringLiteral("[钠] sodium.jar"),
                                                 QStringLiteral("Sodium"));
        sodiumInfo.insert(QStringLiteral("versionId"), QStringLiteral("ptevCkYt"));
        QVariantMap irisInfo = makeReplacement(QStringLiteral("modrinth:YL57xq9U"),
                                               QStringLiteral("iris.jar"), QStringLiteral("Iris"));
        irisInfo.insert(QStringLiteral("versionId"), QStringLiteral("gxZWWnKH"));
        const QVariantMap replacements{{QStringLiteral("[钠] sodium.jar"), sodiumInfo},
                                      {QStringLiteral("iris.jar"), irisInfo}};

        const auto verdict = UpgradeModPreflight::judge(
            plan, {QStringLiteral("[钠] sodium.jar"), QStringLiteral("iris.jar")}, replacements);
        check(verdict.ok && verdict.resolved.size() == 2,
              "UPF6 每一根行都回写计划选中的发行版", QString::number(verdict.resolved.size()));
        const auto &first = verdict.resolved.first();
        check(first.rowKey == QStringLiteral("[钠] sodium.jar")
                  && first.projectKey == QStringLiteral("modrinth:AANobbMI")
                  && first.versionId == QStringLiteral("xJZxADzI")
                  && first.previewVersionId == QStringLiteral("ptevCkYt")
                  && first.fileName == QStringLiteral("sodium-fabric-0.9.2+mc26.2.jar")
                  && first.sha1 == QStringLiteral("62a70961a5b3e06938e06ab5f2dc4c5a51cf3323")
                  && first.size == 1885572
                  && first.pinSources.size() == 1,
              "UPF6 回写的是计划那一版，并带着预览原先那一版与锁的来源");
        check(verdict.notes.size() == 1 && verdict.notes.first().contains(QStringLiteral("Iris"))
                  && verdict.notes.first().contains(QStringLiteral("xJZxADzI")),
              "UPF6 被前置锁改选的行要说一声", verdict.notes.value(0));
    }

    // ---- 预览里已经锁死的那一行（`lockVersion`）不回写 ----
    {
        const QString apiRowKey = QStringLiteral(":fabric-api");   // = UpgradeAssessment::fabricApiRowKey()
        Presets::ModInstallPlan plan;
        plan.ok = true;
        plan.rows.append(makeDownloadRow(QStringLiteral("modrinth:P7dR8mSH"),
                                         QStringLiteral("Fabric API"),
                                         QStringLiteral("DObWGuFb"),
                                         QStringLiteral("fabric-api-0.161.2+26.2.jar")));
        QVariantMap info = makeReplacement(QStringLiteral("modrinth:P7dR8mSH"), QString(),
                                           QStringLiteral("Fabric API"));
        info.insert(QStringLiteral("versionId"), QStringLiteral("DObWGuFb"));
        info.insert(QStringLiteral("lockVersion"), true);
        const auto verdict = UpgradeModPreflight::judge(plan, {apiRowKey}, {{apiRowKey, info}});
        check(verdict.ok && verdict.resolved.isEmpty() && verdict.notes.isEmpty(),
              "UPF7 用户 / 评估层钉死的那一行不被预检改写");
    }

    // ---- 预检上一趟写回的那一行（`planResolved`）下一趟照样回写，否则锁定会被抹掉 ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = true;
        plan.rows.append(makeDownloadRow(QStringLiteral("modrinth:AANobbMI"), QStringLiteral("Sodium"),
                                         QStringLiteral("xJZxADzI"),
                                         QStringLiteral("sodium-fabric-0.9.2+mc26.2.jar")));
        QVariantMap info = makeReplacement(QStringLiteral("modrinth:AANobbMI"),
                                           QStringLiteral("[钠] sodium.jar"), QStringLiteral("Sodium"));
        info.insert(QStringLiteral("versionId"), QStringLiteral("xJZxADzI"));
        info.insert(QStringLiteral("lockVersion"), true);
        info.insert(QStringLiteral("planResolved"), true);
        const auto verdict = UpgradeModPreflight::judge(
            plan, {QStringLiteral("[钠] sodium.jar")}, {{QStringLiteral("[钠] sodium.jar"), info}});
        check(verdict.ok && verdict.resolved.size() == 1 && verdict.notes.isEmpty(),
              "UPF9 预检写回的锁定在下一趟预检里保持，不退回平台最新版");
    }

    // ---- 失败行与前置行不回写 ----
    {
        Presets::ModInstallPlan plan;
        plan.ok = false;
        Presets::ModInstallRow blocked = makeRow(QStringLiteral("modrinth:zoomify"),
                                                 QStringLiteral("Zoomify"),
                                                 Presets::ModInstallStatus::Unknown);
        blocked.problem = QStringLiteral("必要前置未解决。");
        plan.rows.append(blocked);
        plan.rows.append(makeDownloadRow(QStringLiteral("modrinth:lib"), QStringLiteral("Some Library"),
                                         QStringLiteral("lib-1"), QStringLiteral("lib.jar")));
        const QVariantMap replacements{
            {QStringLiteral("zoomify.jar"),
             makeReplacement(QStringLiteral("modrinth:zoomify"), QStringLiteral("zoomify.jar"),
                             QStringLiteral("Zoomify"))}};
        const auto verdict = UpgradeModPreflight::judge(plan, {QStringLiteral("zoomify.jar")}, replacements);
        check(!verdict.ok && verdict.resolved.isEmpty(),
              "UPF8 失败行与前置行不写回预览");
    }
}
