/**
 * @file MainWindowLaunchJava.cpp
 * @brief 这次启动用哪个 Java、给多少内存：不匹配时问用户，自动档现算一份。
 *
 * 【为什么单独一个翻译单元】
 *
 * 这一片的主语是"这一次启动的 Java 与内存"：`askAboutJavaMismatch()` 在实例要求的版本
 * 与手头那个 Java 对不上时问一句（用哪颗、还是取消），`resolveMemoryForLaunch()` 决定
 * xms/xmx 从哪儿来，实例设置、预检和脚本也使用相同的估算。
 *
 * 【两条纪律（原来就在注释里，原样跟着搬）】
 *
 * - 实例要"自动"时**现算一份给这次启动用**，全局那份一个字节都不动 —— 实例 A 开着自动，
 *   不能让全局内存配置跟着变（跨作用域污染）。
 * - 算出来的数**不写回 meta**：写回去下次读出来就成了"自定义 + 一个用户没填过的数"。
 *
 * 【判据不在这一层】
 *
 * 建议值在 `GlobalJavaSettings::suggestXmxMb()` / `suggestXmsMb()`，机器内存读数在
 * `SystemMemory::read()`，实例 meta 在 `VersionManager`，对话框在 `ui/JavaMismatchDialog`。
 */

#include "MainWindow.hpp"

#include "../ui/JavaMismatchDialog.hpp"
#include "../ui/MainWindowUI.hpp"
#include "../ui/OverlayHost.hpp"
#include "JvmMemoryArgs.hpp"
#include "manage/InstanceFiles.hpp"
#include "manage/ModpackImport.hpp"
#include "manage/VersionManager.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include "util/AppPaths.hpp"
#include "util/MemoryBudget.hpp"
#include "util/SystemMemory.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QTabWidget>

MainWindow::JavaMismatchAnswer MainWindow::askAboutJavaMismatch(
    const QString &versionId, const JavaSettingsOverride &override, int expectedMajor) {
    // ① 谁在钉 Java：实例自己那一条（`override.javaPath`），或者"跟随全局"时全局那份被钉住
    //    （`autoSelectJava()` 关着）。全局开着自动挑选时不拦 —— 那一档的本意就是"按版本要求
    //    自己挑一个匹配的"，挑不到会落到「Java 运行时缺失」那条硬错误上。
    //
    //    这条守卫以前只认实例钉的那种：全局手动档对不上时，`ensureJavaForVersion()` 直接
    //    失败，最后在 LaunchController 里只弹一句「Java 版本不匹配」的硬错误 —— 同一个问题
    //    两条路（实例钉的弹三岔口框、全局钉的只报错），现在都走这一个框，只是正文说明
    //    Java 来自哪一层。
    const bool instanceOwnsPath = override.javaPath.has_value();
    const QString pinnedPath = instanceOwnsPath ? *override.javaPath : m_javaSettings->javaPath();
    if (override.usesAutomaticJava(m_javaSettings->autoSelectJava())) {
        return JavaMismatchAnswer::NotAsked;
    }
    if (pinnedPath.trimmed().isEmpty()) {
        return JavaMismatchAnswer::NotAsked;
    }

    // ② 全局总闸关着，③ 或者这个实例表过态"以后别再问了"。
    // 两条的语义**一样**，都是"别问了，照他钉的那个启动" —— 返回 KeepInstanceJava
    // 正是那个意思（它唯一的作用就是把 allowMismatchedPath 打开）。这里不能返回
    // NotAsked：那条路会落到手动档的硬错误上（路径不匹配就 fail()），也就是说，
    // 用户关了提醒之后反而**再也启动不了**这个实例 —— 一个纯负作用的开关。
    if (!m_javaSettings->warnVersionMismatch() ||
        m_versionManager->skipJavaVersionWarning(versionId)) {
        return JavaMismatchAnswer::KeepInstanceJava;
    }

    // ④ 那条路径到底是不是另一个主版本。探不出主版本（-1）时**不问** —— 那是"路径
    // 不存在/认不出来"，和"版本不符"是两件事，它继续落到现有的「Java 运行时缺失」
    // 硬错误那条路上。主版本相同当然更不用问。
    QString actualVersionText;
    const int actualMajor = GlobalJavaSettings::probeJavaMajorVersion(pinnedPath, &actualVersionText);
    if (actualMajor <= 0 || actualMajor == expectedMajor) {
        return JavaMismatchAnswer::NotAsked;
    }

    // 内容区中间那一块（也就是「像 java 设置这种小弹窗」），不是独立窗口。
    // 关掉 / 按 Esc / 点外面都**不动 `choice`**，它的初值就是 Abort
    // （见那个对话框的 .cpp 末尾）。
    JavaMismatchDialog dialog(instanceDisplayName(versionId), expectedMajor, actualMajor,
                              actualVersionText, pinnedPath, nullptr, /*global=*/!instanceOwnsPath);
    m_ui->overlay()->execPrompt(&dialog, false);
    const JavaMismatchDialog::Choice choice = dialog.choice();

    if (choice == JavaMismatchDialog::Choice::Abort) {
        appendLog(instanceOwnsPath
                      ? tr("已取消启动：「%1」指定的是 Java %2，而此版本要求 Java %3。")
                            .arg(instanceDisplayName(versionId))
                            .arg(actualMajor)
                            .arg(expectedMajor)
                      : tr("已取消启动：全局设置的 Java 是 %2，而此版本要求 Java %3。")
                            .arg(actualMajor)
                            .arg(expectedMajor));
        return JavaMismatchAnswer::AbortLaunch;
    }

    // 「不再提醒此实例」是用户刚点下的一下**表态**，立刻落盘才对得上他的意思
    // （等他下次想起来去「实例设置…」里关，那个框会一直问下去）。
    //
    // NOTE: 写失败**只记日志、不拦启动**。这是全程唯一一处"错误不弹窗"：存不下一个
    // 偏好和"这次启动能不能跑"是两件事，不该因为它把用户刚授权的启动掐掉；
    // 而它自己的后果（下次还问一句）是无害的、也是看得见的。
    //
    // NOTE: 勾选框是**独立于选了哪条路**的一句表态（它的字面意思就是这样），所以
    // 「改用匹配的 Java」那一次也照写不误 —— 要是以后给这个实例钉了个
    // 对不上的 Java，"别问了"这句话仍然算数。
    if (dialog.dontRemindAgain()) {
        QString error;
        if (!m_versionManager->updateVersionMeta(
                versionId, {{VersionManager::skipJavaVersionWarningField(), QJsonValue(true)}},
                &error)) {
            appendLog(tr("无法保存「不再提醒」设置：%1").arg(error));
        } else {
            appendLog(tr("「%1」将不再提醒 Java 版本不符。").arg(instanceDisplayName(versionId)));
        }
    }

    return choice == JavaMismatchDialog::Choice::UseMatchingJava
               ? JavaMismatchAnswer::UseMatchingJava
               : JavaMismatchAnswer::KeepInstanceJava;
}

int MainWindow::requiredJavaMajor(const QString &versionId, const QJsonObject &versionJson) {
    if (versionJson.isEmpty()) return -1;
    const int declared = versionJson.value(QStringLiteral("javaVersion")).toObject()
                             .value(QStringLiteral("majorVersion")).toInt();
    if (declared <= 0) return 21;
    // 有些旧包仍声明 Java 8，但替换过的主类要求更高。只在旧版本读取 class 头。
    if (declared > 8) return declared;
    return qMax(declared, InstanceFiles::mainClassJavaMajor(
        versionId, versionJson.value(QStringLiteral("mainClass")).toString()));
}

int MainWindow::instanceModCount(const QString &versionId) const {
    const QString modsDir = instanceFileDirs(versionId).value(QStringLiteral("mod"));
    if (modsDir.isEmpty()) {
        return 0;
    }
    return QDir(modsDir).entryList({QStringLiteral("*.jar")}, QDir::Files, QDir::NoSort).size();
}

JavaSettingsOverride MainWindow::javaOverrideForLaunch(const QString &versionId) const {
    return javaOverrideFromJson(m_versionManager->versionMeta(versionId));
}

void MainWindow::openMemorySettings(const QString &versionId, bool independent) {
    if (independent) {
        openInstanceSettings(versionId, QStringLiteral("launch"));
        return;
    }
    if (QTabWidget *tabs = m_ui->getTabWidget()) {
        tabs->setCurrentIndex(MainWindowUI::settingsTabIndex());
    }
    // 设置页自己还分四栏（「游戏 / 个性化 / 下载 / 关于」），外层选项卡切过去之后停在哪一栏
    // 是用户上次看的那一栏 —— 停在「关于」时这一发就落不到内存那一行。页内那一层也切到
    // 「游戏」，并把「最大内存」那一行滚进视野。
    m_ui->showSettingsCategory(QStringLiteral("launch"),
                               QCoreApplication::translate("MainWindowSettingsPage", "最大内存"));
    refreshMemoryUi();
}

LaunchMemoryPlan MainWindow::resolveMemoryForLaunch(const QString &versionId, EffectiveJavaSettings &io,
                                                     const JavaSettingsOverride &override) const {
    LaunchMemoryPlan plan;
    const auto usage = SystemMemory::read();
    plan.totalMb = usage.totalMb;
    plan.availableMb = MemoryBudget::availablePhysicalMb(usage);
    const auto flags = JvmMemoryArgs::parse(JvmMemoryArgs::split(io.extraJvmArgs)
                                            + m_versionManager->versionJvmArgs(versionId));
    plan.customMax = flags.hasXmx;
    plan.customMin = flags.hasXms;
    const QString gameDir = AppPaths::versionDir(versionId);
    auto hints = MemoryBudget::modpackHints(gameDir, plan.totalMb);
    if (hints.recommendedMb <= 0) {
        const int imported = ModpackImport::readRecommendedMemoryMb(gameDir);
        if (imported <= MemoryBudget::maximumDeclaredPackHeapMb) hints.recommendedMb = imported;
    }
    plan.minimumMb = hints.minimumMb;
    plan.declaredRecommendedMb = hints.recommendedMb;
    const int mods = instanceModCount(versionId);
    plan.recommendedMb = GlobalJavaSettings::recommendedPackXmxMb(
        plan.totalMb, mods, hints.recommendedMb, hints.minimumMb);
    plan.suggestedMb = GlobalJavaSettings::suggestXmxMb(
        plan.totalMb, plan.availableMb, mods, hints.recommendedMb, hints.minimumMb);

    // 只有从未配置过的出厂值可以按整合包建议自动调整。显式手动档始终保留。
    const bool untouched = !override.autoMemory && !override.xmx && !override.xms
                           && io.xmx == m_javaSettings->xmx() && io.xms == m_javaSettings->xms()
                           && m_javaSettings->usesDefaultMemory();
    if (io.autoMemory || (untouched && plan.recommendedMb > 0)) {
        io.autoMemory = true;
        io.xmx = plan.suggestedMb;
        io.xms = GlobalJavaSettings::suggestXmsMb(io.xmx);
    }
    plan.automatic = io.autoMemory;
    if (flags.hasXmx) {
        io.autoMemory = false;
        if (flags.xmxMb > 0) io.xmx = flags.xmxMb;
    }
    if (flags.xmsMb > 0) io.xms = flags.xmsMb;
    else if (!flags.hasXms) io.xms = qMin(io.xms, io.xmx);
    return plan;
}
