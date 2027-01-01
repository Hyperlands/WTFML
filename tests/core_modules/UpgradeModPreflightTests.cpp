/**
 * @file UpgradeModPreflightTests.cpp
 * @brief 实例更新只读依赖预检的判据（#469）：指纹、哪些模组要改选、下一步怎么写。
 */
#include "Support.hpp"

#include "operations/ModDeclarations.hpp"
#include "operations/UpgradeModPreflight.hpp"
#include "util/ZipUtil.hpp"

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
        sodiumInfo.insert(QStringLiteral("fileName"), QStringLiteral("preview.jar"));
        sodiumInfo.insert(QStringLiteral("sha1"), QString(40, QLatin1Char('f')));
        sodiumInfo.insert(QStringLiteral("size"), 111);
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
        sodiumInfo.insert(QStringLiteral("lockVersion"), true);
        check(!UpgradeModPreflight::judge(plan, {QStringLiteral("[钠] sodium.jar")},
            {{QStringLiteral("[钠] sodium.jar"), sodiumInfo}}).ok,
              "UPF6 不能按前置要求覆盖用户明确锁定的版本");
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
        plan.rows.first().version.id = QStringLiteral("ptevCkYt");
        plan.rows.first().file.filename = QStringLiteral("newer.jar");
        const auto released = UpgradeModPreflight::judge(
            plan, {QStringLiteral("[钠] sodium.jar")}, {{QStringLiteral("[钠] sodium.jar"), info}});
        check(released.ok && released.resolved.size() == 1 &&
                  released.resolved.first().versionId == QStringLiteral("ptevCkYt"),
              "UPF9 去掉要求旧版的前置后可解除先前的自动锁定");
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

    {
        ResourceCatalog::VersionEntry release;
        release.id = QStringLiteral("alpha");
        release.gameVersions = {QStringLiteral("1.21.4")};
        release.loaders = {QStringLiteral("fabric")};
        ResourceCatalog::FileEntry file;
        file.url = QStringLiteral("https://example.invalid/a.jar");
        file.filename = QStringLiteral("a.jar");
        file.sha1 = QString(40, QLatin1Char('a'));
        file.size = 100;
        release.files.append(file);
        const QString game = release.gameVersions.first();
        const QString loader = release.loaders.first();
        check(UpgradeModPreflight::matchesRelease(release, game, loader) &&
              !UpgradeModPreflight::matchesRelease(release, game, {}) &&
              !UpgradeModPreflight::matchesRelease(release, game, QStringLiteral("forge")) &&
              !UpgradeModPreflight::matchesRelease(release, QStringLiteral("1.21"), loader),
              "UPF10 批量与逐项查询使用同一个游戏版本与加载器条件");
        release.files.first().filename = QStringLiteral("../a.jar");
        check(!UpgradeModPreflight::matchesRelease(release, game, loader), "UPF10 拒绝越界文件名");
        auto info = makeReplacement(QStringLiteral("modrinth:a"), file.filename, QStringLiteral("A"));
        info.insert(QStringLiteral("versionId"), release.id);
        info.insert(QStringLiteral("fileName"), file.filename);
        info.insert(QStringLiteral("size"), file.size);
        info.insert(QStringLiteral("sha1"), file.sha1);
        const auto fingerprint = [&]() {
            return UpgradeModPreflight::fingerprint(QStringLiteral("src"), game, loader, {}, {file.filename},
                                                    {}, {{file.filename, info}});
        };
        const QString first = fingerprint();
        info.insert(QStringLiteral("versionId"), QStringLiteral("beta"));
        const QString second = fingerprint();
        info.insert(QStringLiteral("sha1"), QString(40, QLatin1Char('b')));
        check(first != second && second != fingerprint(), "UPF10 更换发行版或同名文件内容时不复用旧预检");
        Presets::ModInstallPlan plan;
        plan.ok = true;
        auto row = makeRow(QStringLiteral("modrinth:a"), QStringLiteral("A"), Presets::ModInstallStatus::Download);
        row.file = file;
        row.version.id = release.id;
        plan.rows.append(row);
        const auto verdict = [&]() {
            return UpgradeModPreflight::judge(plan, {file.filename}, {{file.filename, info}});
        };
        check(!verdict().ok, "UPF10 拒绝与预览不符的下载");
        info.insert(QStringLiteral("versionId"), release.id);
        check(!verdict().ok, "UPF10 同一发行版的散列变化时不放行");
        info.insert(QStringLiteral("sha1"), file.sha1);
        check(verdict().ok, "UPF10 放行与预览一致的下载");
        const auto unlocked = fingerprint();
        info.insert(QStringLiteral("lockVersion"), true);
        check(unlocked != fingerprint(), "UPF10 同版本手动锁定与自动选择不共用预检结果");
        info.insert(QStringLiteral("planResolved"), true);
        check(unlocked == fingerprint(), "UPF10 同版本自动写回不触发再次预检");
        plan.rows.clear();
        check(!verdict().ok, "UPF10 计划漏掉已选项目时不放行");
    }
    {
        ModDeclarations::Declaration declaration;
        const QByteArray quilt = R"({"quilt_loader":{"depends":[{"id":"minecraft","versions":"1.21"},
            {"id":"lib","versions":">=1"},{"id":"optional","optional":true}],
            "breaks":["blocked"],"provides":["alias"],"jars":["nested.jar"]}})";
        check(ModDeclarations::parseEntry(QStringLiteral("quilt.mod.json"), quilt, &declaration) &&
              declaration.game.toString() == QStringLiteral("1.21") &&
              declaration.requiredDependencies.size() == 1 &&
              declaration.breaksById.contains(QStringLiteral("blocked")) &&
              declaration.providedIds.contains(QStringLiteral("alias")) &&
              declaration.nestedJarEntries.contains(QStringLiteral("nested.jar")),
              "UPF11 Quilt 读取 quilt_loader 下的声明并忽略可选前置");
        const QByteArray forge = R"toml([[dependencies.test]]
modId="server_lib"
mandatory=true
versionRange="[1,)"
side="SERVER"
[[dependencies.test]]
modId="common_lib"
mandatory=true
versionRange="[1,)"
side="BOTH"
)toml";
        ModDeclarations::parseEntry(QStringLiteral("META-INF/mods.toml"), forge, &declaration,
                                    nullptr, nullptr, ModDeclarations::RuntimeSide::Client);
        check(declaration.requiredDependencies.size() == 1 &&
              declaration.requiredDependencies.first().id == QStringLiteral("common_lib"),
              "UPF11 Forge 的服务端专用依赖不拦客户端");
    }
    {
        QTemporaryDir root;
        QString issue;
        const QString loader = QStringLiteral("fabric");
        const QString source = root.filePath(QStringLiteral("fabric.mod.json"));
        const QString main = root.filePath(QStringLiteral("mods/main.jar"));
        const QString lib = root.filePath(QStringLiteral("mods/lib.jar"));
        const auto jar = [&](const QString &path, const QByteArray &json) {
            writeFileAt(source, json);
            return ZipUtil::createZip(path, {{QStringLiteral("fabric.mod.json"), source}}, &issue);
        };
        const auto valid = [&]() { return UpgradeModPreflight::validateCandidate(root.path(), loader, &issue); };
        const QString disabled = lib + QStringLiteral(".disabled");
        const bool made = root.isValid() &&
            jar(main, R"({"id":"main","version":"1","depends":{"alias":">=2"},"breaks":{"bad":"*"}})") &&
            jar(disabled, R"({"id":"lib","version":"2","provides":["alias"]})");
        check(made, "UPF12 在临时副本写入本地声明", issue);
        if (!made) return;
        check(!valid() && issue.contains(QStringLiteral("alias")), "UPF12 禁用文件不满足前置", issue);
        check(QFile::rename(disabled, lib) && valid(), "UPF12 已启用的别名可满足前置", issue);
        check(jar(root.filePath(QStringLiteral("mods/bad.jar")), R"({"id":"bad","version":"3"})") &&
              !valid() && issue.contains(QStringLiteral("bad")), "UPF12 识别明确的 breaks", issue);
        check(QFile::copy(main, root.filePath(QStringLiteral("mods/duplicate.jar"))) &&
              !valid() && issue.contains(QStringLiteral("duplicate.jar")) && issue.contains(QStringLiteral("main.jar")),
              "UPF12 两个已启用顶层文件重复时提供两份文件名", issue);
    }
    {
        Presets::ModInstallRequest request;
        request.gameVersion = QStringLiteral("26.3");
        request.loader = QStringLiteral("fabric");
        QVariantMap replacements;
        const auto add = [&](const QString &name, const QString &project, const QString &release) {
            Presets::ModResolveInput input;
            auto &ref = input.reference;
            ref.name = name;
            ref.platform = QStringLiteral("modrinth");
            ref.projectId = project;
            ref.versionId = release;
            input.queried = true;
            ResourceCatalog::VersionEntry version;
            version.id = release;
            version.projectId = project;
            version.gameVersions = {request.gameVersion};
            version.loaders = {request.loader};
            version.dependencyMetadataKnown = true;
            const QString file = name + QStringLiteral(".jar");
            version.files.append(ResourceCatalog::FileEntry{QStringLiteral("https://example.invalid/") + file,
                                                            file, 123, QString(40, QLatin1Char('a')), true, {}});
            input.versions.append(version);
            request.references.append(input);
            auto info = makeReplacement(ref.key(), file, name);
            info.insert(QStringLiteral("platform"), ref.platform);
            info.insert(QStringLiteral("projectId"), project);
            info.insert(QStringLiteral("versionId"), release);
            replacements.insert(file, info);
            return file;
        };
        const auto iris = add(QStringLiteral("Iris"), QStringLiteral("YL57xq9U"), QStringLiteral("Iris263A"));
        const auto sodium = add(QStringLiteral("Sodium"), QStringLiteral("AANobbMI"), QStringLiteral("WpLMZKBh"));
        const ResourceCatalog::Dependency pin{QStringLiteral("AANobbMI"), QStringLiteral("tFcTKXDx"),
                                              QStringLiteral("required")};
        request.references.first().versions.first().dependencies = {pin};
        const auto failed = Presets::planModInstall(request);
        check(!failed.ok && failed.rows.size() == 2 && !failed.rows.first().version.dependencies.isEmpty(),
              "UPF13 Fabric 26.3 的 Iris 与 Sodium 精确版本冲突保留依赖声明");
        if (failed.rows.size() != 2 || failed.rows.first().version.dependencies.isEmpty()) return;
        auto plan = failed;
        auto selected = replacements.keys();
        const auto suggest = [&]() {
            return UpgradeModPreflight::versionConflicts(plan, selected, replacements);
        };
        plan.conflicts.clear();
        plan.rows.first().problem.clear();
        const auto suggestions = suggest();
        check(suggestions.size() == 1 && suggestions.first().rowKey == sodium &&
              suggestions.first().projectKey == QStringLiteral("modrinth:AANobbMI") &&
              suggestions.first().versionId == pin.versionId &&
              suggestions.first().requiredBy == QStringList{QStringLiteral("Iris")} &&
              plan.rows.last().version.id == QStringLiteral("WpLMZKBh"),
              "UPF13 不解析报错文字，只建议手动把 Sodium 0.9.4 换到 Iris 要求的 0.9.3");
        plan.rows.first().reference.versionId.clear();
        check(suggest().size() == 1, "UPF13 未锁定的父项与预览一致时仍可建议替换已锁定前置");

        auto &dep = plan.rows.first().version.dependencies.first();
        dep.projectId.clear();
        check(suggest().isEmpty(), "UPF13 只给发行版号时等待项目反查");
        dep.projectId = pin.projectId;
        check(suggest().size() == 1, "UPF13 反查补齐项目号后可以建议");
        for (const auto &type : {QStringLiteral("optional"), QStringLiteral("embedded"),
                                 QStringLiteral("incompatible")}) {
            dep.type = type;
            check(suggest().isEmpty(), "UPF13 只接受必要前置", type);
        }
        dep.type = pin.type;
        dep.versionId = QStringLiteral("WpLMZKBh");
        check(suggest().isEmpty(), "UPF13 已经匹配的版本无须改选");
        dep.versionId = QStringLiteral("../bad");
        check(suggest().isEmpty(), "UPF13 不提供非法发行版号");
        dep.versionId = QStringLiteral("Iris263A");
        check(suggest().isEmpty(), "UPF13 同一发行版号归属不同项目时不建议");

        plan = failed;
        selected = {iris};
        check(suggest().isEmpty(), "UPF14 不建议更改保留或禁用的文件");
        selected = {iris, sodium, sodium};
        check(suggest().isEmpty(), "UPF14 已选项目重复时不猜行键");
        selected = {iris, sodium};
        plan.rows.last().fromDependency = true;
        check(suggest().isEmpty(), "UPF14 不改自动加入的前置");
        plan = failed;
        const auto original = replacements.value(sodium).toMap();
        for (const auto &field : {QStringLiteral("platform"), QStringLiteral("projectId"), QStringLiteral("versionId")}) {
            auto stale = original;
            stale.insert(field, QStringLiteral("different"));
            replacements.insert(sodium, stale);
            check(suggest().isEmpty(), "UPF14 平台、项目或所选版本与计划不符时不建议", field);
        }
        auto added = original;
        added.insert(QStringLiteral("oldFile"), QString());
        replacements.insert(sodium, added);
        check(suggest().size() == 1, "UPF14 用户选中的新增项也能改选");

        add(QStringLiteral("Other"), QStringLiteral("OtherMod"), QStringLiteral("Other263"));
        request.references.last().versions.first().dependencies = {pin, pin};
        selected = replacements.keys();
        plan = Presets::planModInstall(request);
        const auto combined = suggest();
        check(combined.size() == 1 && combined.first().requiredBy ==
              QStringList{QStringLiteral("Iris"), QStringLiteral("Other")},
              "UPF15 多个项目要求相同发行版时合并来源并去重");
        request.references.last().versions.first().dependencies.last().versionId = QStringLiteral("OtherPin");
        plan = Presets::planModInstall(request);
        check(suggest().isEmpty(), "UPF15 同一项目存在互斥的精确要求时不推荐任一版本");
    }
}
