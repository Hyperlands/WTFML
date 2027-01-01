#include "Support.hpp"
int MwJavaPreferencesChecks(const bool settingsWired, MainWindow &window, QComboBox * &javaVersionCombo, QCheckBox * &javaWarn, QComboBox * &memoryMode, QLabel * &memoryHint, QSpinBox * &maxSpin, QComboBox * &behaviourCombo, QComboBox * &sourceCombo, QPlainTextEdit * &jvmEdit, MemorySlider * &maxSlider) {
    if (settingsWired) {
        GlobalJavaSettings javaProbe;   // 同一份沙盒 ini 的另一个读者
        LauncherSettings settingsProbe;

        // ---- Java 版本 ----
        check(javaVersionCombo != nullptr &&
                  byObjectName<QPushButton>(&window, QStringLiteral("javaManageButton")) == nullptr,
              "设置页只有一个 Java 版本下拉框，右上角那颗重复的「Java 管理…」按钮已删除");
        check(javaVersionCombo->itemText(0) == QStringLiteral("自动选择") &&
                  javaVersionCombo->currentIndex() == 0,
              "默认选中「自动选择」", javaVersionCombo->currentText());
        const int browseIndex = javaVersionCombo->findData(QStringLiteral("__browse__"));
        const int manageIndex = javaVersionCombo->findData(QStringLiteral("__manage__"));
        check(browseIndex > 0 && browseIndex < manageIndex &&
                  manageIndex == javaVersionCombo->count() - 1,
              "全局 Java 下拉框保留手动指定路径和末尾的「Java 管理…」入口");
        check(javaVersionCombo->isEnabled(), "Java 版本下拉框开窗时可用");
        check(javaProbe.warnVersionMismatch(), "盘上记的是「提醒」（默认值）");
        check(javaWarn->isChecked(), "开窗时「实例指定的 Java 版本不符时提醒」是勾上的");
        {
            // 反过来：盘上关掉之后，开窗必须是**不勾**（证明上面那条不是硬编码）
            GlobalJavaSettings off;
            off.setWarnVersionMismatch(false);
            MainWindow wOff;
            wOff.show();
            QApplication::processEvents();
            QCheckBox *warnOff =
                byObjectName<QCheckBox>(&wOff, MainWindowUI::javaWarnMismatchCheckName());
            check(warnOff != nullptr && !warnOff->isChecked(),
                  "盘上关掉之后，新窗口里那个勾选框是没勾的（界面显示的就是盘上存的）");
            off.setWarnVersionMismatch(true);
        }

        // ---- 内存：一根条 + 一个数字框 + 自动/手动下拉框 ----
        // 开窗默认是盘上那个档位（新配置 = 手动档）：条和数字框能改，显示的就是盘上
        // 那个数。下面既断言"和盘上一致"，也断言几条与机器无关的不变量 —— 具体给多少
        // MB 随盘上变，这里刻意不写死。自动档那一路在 M 节单独量。
        check(memoryMode->count() == 2 &&
                  memoryMode->itemText(0) == QStringLiteral("自动分配") &&
                  memoryMode->itemText(1) == QStringLiteral("手动分配"),
              "「内存分配」最右边那颗下拉框只有自动分配 / 手动分配两项",
              QString("%1 项").arg(memoryMode->count()));
        check(!memoryMode->currentData().toBool(),
              "没存过时默认是手动分配（老用户的行为不变）");
        check(maxSpin->isEnabled() && maxSlider->isEnabled(),
              "手动档下条和数字框开窗就是能改的");
        {
            // NOTE: 条里的 value() 是**第几格**（见 MemorySlider.hpp），不是 MB —— 要拿它
            // 和数字框比，得先按同一张档位表换算回来。那张表是产品那个纯函数给的
            // （`valueSteps`），测试里不另写一份：另写一份只能证明"我抄对了"。
            const QList<int> steps = MemorySlider::valueSteps(256, maxSpin->maximum());
            const auto sliderMb = [&steps](QSlider *slider) {
                return steps.value(slider->value(), -1);
            };
            const SystemMemory::Usage usage = SystemMemory::read();
            check(usage.totalMb > 0, "这一条要能读到本机物理内存（读不到就只好退回内置上限）",
                  QString::number(usage.totalMb));
            if (usage.totalMb > 0) {
                check(qint64(maxSpin->maximum()) <= usage.totalMb,
                      "「最大内存」的上限收在本机物理内存上（不含超出）",
                      QString("上限 %1 MB / 物理 %2 MB")
                          .arg(maxSpin->maximum())
                          .arg(usage.totalMb));
                check(maxSpin->maximum() % 256 == 0,
                      "上限往下取到 256 那一档（条上的档位就是这个步长，不然拖到头和打得进去的数不一样）",
                      QString::number(maxSpin->maximum()));
                check(steps.constLast() == maxSpin->maximum() &&
                          steps.constFirst() == maxSpin->minimum(),
                      "条的两头就是数字框的上下限（两件东西说的是同一个数）",
                      QString("条 %1..%2 / 框 %3..%4")
                          .arg(steps.constFirst()).arg(steps.constLast())
                          .arg(maxSpin->minimum()).arg(maxSpin->maximum()));
                check(sliderMb(maxSlider) == maxSpin->value(),
                      "开窗灌值之后条和数字框停在同一个数上",
                      QString("条 %1 / 框 %2").arg(sliderMb(maxSlider)).arg(maxSpin->value()));
            }
        }
        check(!javaProbe.autoMemory(), "盘上记的是手动档（默认档）");
        // 手动档下开窗**不重算**这个数 ⇒ 界面和盘上必须是逐位相同的同一个数。
        check(maxSpin->value() == javaProbe.xmx(),
              "手动档下最大内存框显示的就是盘上存的那一个数（开窗不重算）",
              QString("界面 %1，盘上 %2").arg(maxSpin->value()).arg(javaProbe.xmx()));
        check(maxSpin->value() >= maxSpin->minimum() && maxSpin->value() <= maxSpin->maximum() &&
                  maxSpin->value() % 256 == 0,
              "最大内存在框自己的范围内，且是 256 的整数倍（条的档位就是这个步长）",
              QString::number(maxSpin->value()));
        // 「最小内存」那一格从界面上撤掉了，但**它照样发给 JVM** ⇒ 两条
        // 不变量得换个地方钉：① 盘上那对必须是自洽的（Xms 是 Xmx 四分之一那一档，
        // 而且绝不超过 Xmx —— JVM 会拒绝相反的组合）；② 它现在多少**在界面上看得到**
        // （「分配方式」那一行那句说明的最后一句），否则"启动器到底给了多少 -Xms"
        // 在整个界面上一个字都找不到。
        check(javaProbe.xms() == GlobalJavaSettings::suggestXmsMb(javaProbe.xmx()),
              "盘上那对是自洽的：最小内存就是最大内存四分之一那一档",
              QString("%1/%2").arg(javaProbe.xms()).arg(javaProbe.xmx()));
        check(javaProbe.xms() <= javaProbe.xmx(),
              "最小内存不会超过最大内存（JVM 会拒绝这种组合）",
              QString("%1/%2").arg(javaProbe.xms()).arg(javaProbe.xmx()));
        check(memoryHint->text().contains(QStringLiteral("系统总内存")) &&
                  memoryHint->text().contains(QStringLiteral("可用")),
              "手动档说明文字讲清了这台机器有多少内存", memoryHint->text());
        check(memoryHint->text().contains(QStringLiteral("最小内存由启动器设为")),
              "说明文字把撤掉的那一项说全了（它还是发给 JVM 的）", memoryHint->text());
        check(!memoryHint->text().contains(QStringLiteral("不用管")) &&
                  !memoryHint->text().contains(QStringLiteral("拖着改")),
              "手动档说明文字是一句平实的话，不带口语", memoryHint->text());

        // ---- 启动后 ----
        check(behaviourCombo->count() == 4 &&
                  behaviourCombo->currentData().toInt() == int(settingsProbe.launcherBehaviour()),
              "「启动后」四条档位，选中的那条就是盘上的档位",
              QString("count=%1 data=%2")
                  .arg(behaviourCombo->count())
                  .arg(behaviourCombo->currentData().toInt()));
        // 默认必须是「不变」：用户刚打开启动器就被它自己收起来，是最招人烦的一种默认值。
        check(behaviourCombo->currentData().toInt() == int(LauncherBehaviour::Unchanged),
              "没存过时是「不变」",
              QString::number(behaviourCombo->currentData().toInt()));

        // ---- 下载源 ----
        check(sourceCombo->count() == 2 &&
                  sourceCombo->currentData().toInt() == int(settingsProbe.downloadSource()),
              "「下载源」两条，选中的那条就是盘上的源",
              QString("count=%1 data=%2")
                  .arg(sourceCombo->count())
                  .arg(sourceCombo->currentData().toInt()));
        // 默认必须是官方源：镜像源是第三方服务，不能替用户默认选它。
        check(sourceCombo->currentData().toInt() == int(DownloadSource::Official),
              "没存过时是官方源", QString::number(sourceCombo->currentData().toInt()));

        // ---- JVM 参数 / 垃圾回收器 ----
        check(jvmEdit->toPlainText() == javaProbe.extraJvmArgs(),
              "JVM 参数框的正文就是盘上那串", jvmEdit->toPlainText());
        if (QComboBox *gcCombo =
                byObjectName<QComboBox>(&window, MainWindowUI::garbageCollectorComboName())) {
            check(gcCombo->count() == javaGarbageCollectorKeys().size() &&
                      gcCombo->currentData().toString() == javaProbe.garbageCollector(),
                  "「垃圾回收器」下拉框条目齐全，选中的就是盘上那一档",
                  QString("count=%1 data=%2").arg(gcCombo->count()).arg(gcCombo->currentData().toString()));
            check(gcCombo->currentData().toString() == QStringLiteral("g1"),
                  "没存过时默认 G1GC（和加这个选择器之前的默认参数一致）");
            const int zgcIndex = gcCombo->findData(QStringLiteral("zgc"));
            if (zgcIndex >= 0) gcCombo->setCurrentIndex(zgcIndex);
            QApplication::processEvents();
            GlobalJavaSettings afterGc;
            check(zgcIndex >= 0 && afterGc.garbageCollector() == QStringLiteral("zgc"),
                  "改下拉框立刻落盘为 zgc", afterGc.garbageCollector());
            const int g1Index = gcCombo->findData(QStringLiteral("g1"));
            if (g1Index >= 0) gcCombo->setCurrentIndex(g1Index);
            QApplication::processEvents();
        } else {
            check(false, "「垃圾回收器」下拉框按 objectName 找得到");
        }

        // ---- 游戏窗口大小「恢复默认」（UI 问题 #11）----
        // 置灰与"点一下回到 854×480"的界面那一半在 ui_check 的 Z2 里；这里验的是**落盘**：
        // 点完之后盘上那两格就是出厂默认，而且按钮自己灰回去。
        {
            auto *widthSpin = byObjectName<QSpinBox>(&window, MainWindowUI::gameWindowWidthSpinName());
            auto *heightSpin = byObjectName<QSpinBox>(&window, MainWindowUI::gameWindowHeightSpinName());
            auto *resetButton =
                byObjectName<QPushButton>(&window, MainWindowUI::gameWindowSizeResetButtonName());
            check(widthSpin != nullptr && heightSpin != nullptr && resetButton != nullptr,
                  "★ I11 启动页「窗口大小」那一行找得到「恢复默认」");
            if (widthSpin != nullptr && heightSpin != nullptr && resetButton != nullptr) {
                widthSpin->setValue(1280);
                heightSpin->setValue(720);
                QApplication::processEvents();
                {
                    LauncherSettings afterEdit;  // 重新读一遍盘
                    check(afterEdit.gameWindowWidth() == 1280 && afterEdit.gameWindowHeight() == 720,
                          "I11 改两个框照旧立刻落盘",
                          QString("%1×%2").arg(afterEdit.gameWindowWidth()).arg(afterEdit.gameWindowHeight()));
                }
                check(resetButton->isEnabled(), "★ I11 不是默认值时「恢复默认」可点");
                resetButton->click();
                QApplication::processEvents();
                {
                    LauncherSettings afterReset;
                    check(afterReset.gameWindowWidth() == 854 && afterReset.gameWindowHeight() == 480,
                          "★★ I11 点「恢复默认」之后盘上是 854×480",
                          QString("%1×%2").arg(afterReset.gameWindowWidth()).arg(afterReset.gameWindowHeight()));
                }
                check(widthSpin->value() == 854 && heightSpin->value() == 480 && !resetButton->isEnabled(),
                      "★ I11 两个框回到 854×480，按钮自己置灰",
                      QString("%1×%2 enabled=%3").arg(widthSpin->value()).arg(heightSpin->value())
                          .arg(resetButton->isEnabled() ? 1 : 0));
                // 窗口模式 = 最大化：那一行整行不参与启动，按钮跟着灰（改了值也不该亮回来）。
                auto *modeCombo = byObjectName<QComboBox>(&window, MainWindowUI::gameWindowModeComboName());
                const int maximizedRow =
                    modeCombo != nullptr ? modeCombo->findData(int(GameWindowMode::Maximized)) : -1;
                if (maximizedRow >= 0) {
                    modeCombo->setCurrentIndex(maximizedRow);
                    widthSpin->setValue(1280);
                    QApplication::processEvents();
                    check(!resetButton->isEnabled(),
                          "★ I11 「最大化」时那一行灰着，「恢复默认」也就灰着");
                    // 收回小窗档，别把后面几节留在"最大化"上；值也放回默认。
                    modeCombo->setCurrentIndex(modeCombo->findData(int(GameWindowMode::Windowed)));
                    widthSpin->setValue(854);
                    heightSpin->setValue(480);
                    QApplication::processEvents();
                }
            }
        }

        // ---- 「版本名格式」那一组已经不在了（UI 问题 #14）----
        {
            check(window.findChild<QCheckBox *>(QStringLiteral("versionNameCustomCheck")) == nullptr &&
                      window.findChild<QCheckBox *>(QStringLiteral("versionNameRealCheck")) == nullptr &&
                      window.findChild<QCheckBox *>(QStringLiteral("versionNameLoaderCheck")) == nullptr &&
                      window.findChild<QCheckBox *>(
                          QStringLiteral("versionNameLoaderVersionCheck")) == nullptr,
                  "★ 设置页里没有「版本名格式」那四个勾选框了");
        }

        // ---- 「设置」页在选项卡里的下标 ----
        // MainWindow::onMainTabChanged() 拿这个常量当"第一次切到设置页才扫 Java"的判据。
        // 它和真实下标对不上时，那条懒加载要么永不触发（设置页里的 Java 列表永远是空的），
        // 要么每次切页都触发一遍 —— 两种都不会报错，只会让人觉得"这启动器有点卡"。
        QTabWidget *tabs = window.findChild<QTabWidget *>(MainWindowUI::tabWidgetName());
        QWidget *settingsTab = window.findChild<QWidget *>(MainWindowUI::settingsTabName());
        check(tabs != nullptr && settingsTab != nullptr &&
                  tabs->indexOf(settingsTab) == MainWindowUI::settingsTabIndex(),
              "settingsTabIndex() 说的就是「设置」页真实的下标",
              tabs == nullptr ? QStringLiteral("<没有选项卡>")
                              : QString::number(tabs->indexOf(settingsTab)));

        // ---- 切到设置页那一下的懒加载 ----
        // 切过去会跑一次 scanLocalJavaVersions()（要逐份认主版本，所以带节流），结果进
        // MainWindow 里那份 m_localJavaVersions。★ 它**不往界面上摆任何东西**了（那个
        // 组合框没有了），所以这一节能验的只剩"切过去这一下不出事、说明文字照旧"。真正
        // 读那份扫描结果的是「Java 管理」那一页（T26 那一节整套验过）。
        if (tabs != nullptr) {
            tabs->setCurrentIndex(MainWindowUI::settingsTabIndex());
            QApplication::processEvents();
            check(javaVersionCombo->currentText().contains(QStringLiteral("自动")),
                  "切过去扫完之后，下拉框仍停在「自动选择」（扫盘不该顺手改设置）",
                  javaVersionCombo->currentText());
            // 切回主页：底栏右下角是按"当前在不在主页"算的，别把窗口丢在别的页上，
            // 后面的节（以及将来加在后面的节）才好有个确定的起点。
            tabs->setCurrentIndex(MainWindowUI::homeTabIndex());
            QApplication::processEvents();
        }
    }
    return 0;
}


