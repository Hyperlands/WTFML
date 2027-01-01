#include "Support.hpp"
#include "TextMarks.hpp"
#include "ActivityPopover.hpp"
#include "MainWindowPageLayout.hpp"
#include "TaskVisuals.hpp"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointer>
int UiTaskCenterChecks(QMainWindow &window, MainWindowUI &ui, QTabWidget * &tabs) {

    {
        // 这一节量的是任务中心这颗入口按钮：中间那格写哪句话由**任务账本**
        // 决定（`Tasks::collapsedSummary()`，纯规则在 verify 的 AL/AM 两节量；"同步等待
        // 压在上面"那条在 mw_check 量）。界面这一头量的是这颗按钮**本身**：它是任务中心
        // 的入口，点一下往上弹那块面板。
        QPushButton *cell = ui.getTaskSummaryButton();
        check(cell != nullptr && cell->isVisible() && cell->isEnabled(),
              "I2 中间那格是一颗**亮着的**、能点的按钮（不再整格藏起来）");

        // 「正在启动 <显示名>…」这句话仍然只有**一个**出处：startGame() 之前底栏那一句
        // 和进程起来之后的 updateBottomBar() 都用它，两处各写一遍
        // 就会出现"文字在启动的那一瞬间跳一下"（ui_shot 那张 02-launching.png 也引它）。
        check(MainWindowUI::launchingStatusText(QStringLiteral("26.2")) ==
                  QStringLiteral("正在启动 26.2…"),
              "启动状态显示实例名称，并以省略号结尾",
              MainWindowUI::launchingStatusText(QStringLiteral("26.2")));
        check(MainWindowUI::launchingStatusText(QStringLiteral("26.2")) !=
                  MainWindowUI::launchingStatusText(QStringLiteral("1.20.1")),
              "显示名不一样，那句话就不一样（不是写死的常量）");

        if (cell != nullptr) {
            // 喂一份假内容：一件在跑 + 一件已完成（真数据是 MainWindow 的事，那几条在
            // mw_check 量 —— ui/ 不许 include src/，见 ui/TaskCenterPanel.hpp 文件头）。
            int clearCalls = 0;
            ui.setTaskCenterContent(
                []() {
                    QList<TaskCenter::Item> items;
                    TaskCenter::Item running;
                    running.key = QStringLiteral("7");
                    running.title = QStringLiteral("正在下载 26.2");
                    running.detail = QStringLiteral("已下载 3 / 9 个文件");
                    running.percent = -1;  // 测不出百分比 ⇒ 不确定态
                    running.state = TaskCenter::State::Running;
                    TaskCenter::Step step;
                    step.name = QStringLiteral("校验文件");
                    step.state = TaskCenter::StepState::Done;
                    running.steps << step;
                    items << running;
                    TaskCenter::Item done;
                    done.key = QStringLiteral("6");
                    done.title = QStringLiteral("安装 Fabric");
                    done.state = TaskCenter::State::Succeeded;
                    done.finishedAt = QDateTime::currentDateTime();
                    items << done;
                    return items;
                },
                [&clearCalls]() { ++clearCalls; });
            // 记号必须是**默认界面字体里真有的那几格**：`✓` / `✗` / `⚠` 那一档不在里面，
            // 第一次画出来之前 Qt 要先把整条字体回退链建起来 —— 本机实测 277 ms，
            // 而它落在"那一页第一次画出来的那一帧"上（见 `ui/TextMarks.hpp` 头注释）。
            // 这一条不是美学检查：把记号改回 `✓` 会让任务中心第一次打开时卡一下。
            check(TextMarks::done() == QStringLiteral("√") && TextMarks::failed() == QStringLiteral("×")
                      && TextMarks::warning() == QStringLiteral("※")
                      && TextMarks::checked() == QStringLiteral("■")
                      && TextMarks::unchecked() == QStringLiteral("□"),
                  "I1 TextMarks 那五格还是主字体里有的字（别改回 ✓ / ✗ / ⚠ / ☑ / ☐）",
                  TextMarks::done() + TextMarks::failed() + TextMarks::warning()
                      + TextMarks::checked() + TextMarks::unchecked());
            check(TaskCenter::terminalMark(TaskCenter::State::Succeeded) == TextMarks::done()
                      && TaskCenter::terminalMark(TaskCenter::State::Failed) == TextMarks::failed()
                      && TaskCenter::terminalMark(TaskCenter::State::Cancelled) == QStringLiteral("—")
                      && TaskCenter::terminalMark(TaskCenter::State::Interrupted) == QStringLiteral("!"),
                  "I2 四种终态各有自己的记号（取消/中断不冒充成功）");
            // 收尾时还停在「正在跑」的那一步：面板行 / 详情页 / 复制文本三处都走
            // `stepForTask()`。取消不能被画成 ●（任务已经结束、里面还有东西在跑）。
            {
                TaskCenter::Step runningStep;
                runningStep.name = QStringLiteral("复制文件");
                runningStep.state = TaskCenter::StepState::Running;
                const TaskCenter::Step cancelledStep =
                    TaskCenter::stepForTask(TaskCenter::State::Cancelled, runningStep);
                const TaskCenter::Step interruptedStep =
                    TaskCenter::stepForTask(TaskCenter::State::Interrupted, runningStep);
                const TaskCenter::Step succeededStep =
                    TaskCenter::stepForTask(TaskCenter::State::Succeeded, runningStep);
                const TaskCenter::Step activeStep =
                    TaskCenter::stepForTask(TaskCenter::State::Running, runningStep);
                check(cancelledStep.state == TaskCenter::StepState::Pending &&
                          cancelledStep.note == QStringLiteral("已取消") &&
                          interruptedStep.state == TaskCenter::StepState::Failed &&
                          interruptedStep.note == QStringLiteral("已中断") &&
                          succeededStep.state == TaskCenter::StepState::Done &&
                          activeStep.state == TaskCenter::StepState::Running,
                      "I2 终态任务里停在 Running 的那一步跟着收尾改写；活动中的任务照旧",
                      QStringLiteral("取消 %1/%2 · 中断 %3/%4 · 成功 %5 · 运行中 %6")
                          .arg(int(cancelledStep.state)).arg(cancelledStep.note)
                          .arg(int(interruptedStep.state)).arg(interruptedStep.note)
                          .arg(int(succeededStep.state)).arg(int(activeStep.state)));
            }
            check(MainWindowUI::taskSummaryText(QStringLiteral("任务"),
                                                TaskCenter::State::Cancelled)
                          .endsWith(MainWindowUI::taskSummaryCancelledSuffix())
                      && MainWindowUI::taskSummaryText(QStringLiteral("任务"),
                                                       TaskCenter::State::Interrupted)
                             .endsWith(MainWindowUI::taskSummaryInterruptedSuffix()),
                  "I2 底栏能分别写出已取消和已中断");
            cell->click();
            QApplication::processEvents();
            // 设计稿 panels-tasks：点任务摘要先弹浮动面板（窗口里的一张卡片，贴在摘要上方）。
            auto *popover = window.findChild<QFrame *>(ActivityPopover::objectNameValue());
            check(popover != nullptr && popover->isVisible() && !popover->isWindow() &&
                      popover->width() == ActivityPopover::kWidth &&
                      popover->mapToGlobal(QPoint(0, popover->height())).y() <= cell->mapToGlobal(QPoint(0, 0)).y() &&
                      popover->geometry().top() >= 0,
                  "★ I2 点一下中间那格，弹出 400 宽的任务中心浮动面板，贴在任务摘要上方、整块在窗口里",
                  popover ? QStringLiteral("%1×%2 @%3,%4").arg(popover->width()).arg(popover->height())
                                .arg(popover->x()).arg(popover->y()) : QStringLiteral("没弹"));
            check(popover != nullptr &&
                      popover->findChild<QWidget *>(ActivityPopover::partName(QStringLiteral("Row"), QStringLiteral("7"))) &&
                      popover->findChild<QWidget *>(ActivityPopover::partName(QStringLiteral("Row"), QStringLiteral("6"))),
                  "I2 浮动面板摆出了正在跑的那件和已结束的那件");
            cell->click();
            QApplication::processEvents();
            {
                auto *again = window.findChild<QFrame *>(ActivityPopover::objectNameValue());
                check(again == nullptr || !again->isVisible(), "I2 再点一次中间那格，浮动面板收起");
            }
            QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            cell->click();
            QApplication::processEvents();
            popover = window.findChild<QFrame *>(ActivityPopover::objectNameValue());
            if (auto *openAll = popover ? popover->findChild<QPushButton *>(ActivityPopover::openAllButtonName()) : nullptr)
                openAll->click();
            QApplication::processEvents();
            QWidget *panel = window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName());
            check(panel != nullptr && panel->isVisible(),
                  "I2 浮动面板里点「全部任务」，打开了完整任务中心工作区");
            if (panel != nullptr) {
                check(!panel->isWindow() && ui.overlay() != nullptr
                          && ui.overlay()->pageOpen(),
                      "I2 任务中心是主窗口内容区中的完整页面，不是独立 Popup");
                QTabBar *topTabs = ui.getTabWidget() != nullptr ? ui.getTabWidget()->tabBar()
                                                                 : nullptr;
                check(topTabs != nullptr
                          && panel->mapToGlobal(QPoint(0, 0)).y()
                                 > topTabs->mapToGlobal(topTabs->rect().bottomLeft()).y(),
                      "I2 任务中心从顶端四个主选项卡下方开始，不覆盖导航按钮");
                QTabWidget *tabs = ui.getTabWidget();
                const int ownerTab = tabs != nullptr ? tabs->currentIndex() : -1;
                const int otherTab = tabs != nullptr && tabs->count() > 1
                                         ? (ownerTab + 1) % tabs->count()
                                         : -1;
                if (tabs != nullptr && otherTab >= 0) {
                    tabs->setCurrentIndex(otherTab);
                    check(!panel->isVisible(),
                          "I2 切到其它主页面时任务中心停放，不盖住新页面");
                    tabs->setCurrentIndex(ownerTab);
                    check(panel->isVisible() && ui.overlay()->graphicsEffect() == nullptr,
                          "I2 切回时任务中心立即恢复，不用灰色覆盖层淡入");
                    QWidget *curtain =
                        tabs->findChild<QWidget *>(QStringLiteral("wtfmlPageCurtain"));
                    check(curtain == nullptr || !curtain->isVisible(),
                          "I2 任务中心停放期间切主页面不显示灰色换页幕布");
                }
                check(panel->findChild<QWidget *>(QStringLiteral("taskCenterRunningPane")) == nullptr
                          && window.findChild<QPushButton *>(QStringLiteral("taskCenterRunningCollapse")) == nullptr
                          && panel->findChild<QWidget *>(QStringLiteral("taskCenterTaskList")) !=
                                 nullptr
                          && panel->findChild<QWidget *>(QStringLiteral("taskCenterDetailPane")) !=
                                 nullptr,
                      "I2 任务中心只有任务列表 / 上下文详情两列，运行中的进程不在这里（看轨底入口）");
                // 行按**行号**找得回来（名字由 taskCenterPanelRowName() 给），两栏接着数：
                // 第 0 行是「当前工作」那件、第 1 行是「已完成」那件。
                QLabel *title0 =
                    panel->findChild<QLabel *>(MainWindowUI::taskCenterPanelRowTitleName(0));
                QLabel *title1 =
                    panel->findChild<QLabel *>(MainWindowUI::taskCenterPanelRowTitleName(1));
                check(title0 != nullptr && title0->text() == QStringLiteral("正在下载 26.2") &&
                          title1 != nullptr && title1->text() == QStringLiteral("安装 Fabric"),
                      "I2 两栏各画了一行（在跑的那件在前、已完成的那件在后）",
                      (title0 != nullptr ? title0->text() : QStringLiteral("<没找到>")) +
                          QStringLiteral(" / ") +
                          (title1 != nullptr ? title1->text() : QStringLiteral("<没找到>")));
                // 认一行靠那一行的 key（**不是行号**）：属性名走唯一出处。
                QWidget *rowWidget0 =
                    panel->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
                check(rowWidget0 != nullptr &&
                          rowWidget0->property(MainWindowUI::taskCenterPanelRowKeyProperty())
                                  .toString() == QStringLiteral("7"),
                      "I2 每一行挂着自己是谁（taskCenterPanelRowKeyProperty() = 任务号）",
                      rowWidget0 != nullptr
                          ? rowWidget0->property(MainWindowUI::taskCenterPanelRowKeyProperty())
                                .toString()
                          : QStringLiteral("<没找到>"));
                // 百分比测不出时**不摆那根条**（不编一个假百分比出来）。
                // 这一行里那点信息由下面那句小字说（"已下载 3 / 9 个文件"）。
                // NOTE: 不确定态（range 0..0）是**底栏那一整格**的写法（"有东西在跑但说不清
                // 到哪了"），不是面板里每一行的 —— 一行一行都摆一根空转的条，面板
                // 一去几条就是几根在那儿空转。
                auto *bar0 =
                    panel->findChild<QProgressBar *>(MainWindowUI::taskCenterPanelRowBarName(0));
                auto *detail0 =
                    panel->findChild<QLabel *>(MainWindowUI::taskCenterPanelRowDetailName(0));
                check(bar0 == nullptr, "I2 测不出百分比那一行**不摆**那根条（不编一个假百分比出来）",
                      bar0 != nullptr
                          ? QStringLiteral("还是摆了 %1..%2").arg(bar0->minimum()).arg(bar0->maximum())
                          : QStringLiteral("<没找到>"));
                check(detail0 != nullptr &&
                          detail0->text() == QStringLiteral("已下载 3 / 9 个文件"),
                      "I2 那一行的进度改由小字那句说（「已下载 3 / 9 个文件」）",
                      detail0 != nullptr ? detail0->text() : QStringLiteral("<没找到>"));
                // 「清除已完成」那颗按钮：有处理器才出现，点了要回一声。
                // 它挂在**页标题行**（面板把 `headerActions()` 交给
                // `OverlayHost::setPageHeaderWidget()`），打开这一页时已不在面板子树里。
                auto *clear = window.findChild<QPushButton *>(
                    MainWindowUI::taskCenterPanelClearButtonName());
                check(clear != nullptr,
                      "I2 有一件已完成 ⇒ 面板标题行里有那颗「清除已完成」");
                auto *title = ui.overlay()->findChild<QLabel *>(OverlayHost::overlayTitleLabelName());
                QWidget *crumb = title != nullptr ? title->parentWidget() : nullptr;
                // 输入框外高 inputHeight、按钮外高 actionHeight，两者看得见的底（inputFillHeight）上下齐平。
                int fillTop = -1;
                for (const QString &name : {QStringLiteral("taskCenterFilter"), QStringLiteral("taskCenterSearch"),
                                            MainWindowUI::taskCenterPanelClearButtonName()}) {
                    auto *control = window.findChild<QWidget *>(name);
                    const int top = control != nullptr && crumb != nullptr ? control->mapTo(crumb, QPoint(0, 0)).y() : -1;
                    const int want = qobject_cast<QPushButton *>(control) != nullptr ? Theme::actionHeight()
                                                                                     : Theme::inputHeight();
                    const int controlFillTop = top + (want - Theme::inputFillHeight()) / 2;
                    check(top >= 0 && control->height() == want && top + control->height() <= crumb->height() &&
                              (fillTop < 0 || controlFillTop == fillTop),
                          "I2 页头控件按各自那一档高、可见底上下齐平，且完整落在面包屑行内", name);
                    fillTop = controlFillTop;
                }
                if (clear != nullptr) {
                    clear->click();
                    QApplication::processEvents();
                    check(clearCalls == 1, "I2 点「清除已完成」把话带回了调用方（一次）",
                          QStringLiteral("回来 %1 次").arg(clearCalls));
                }
                // 行尾那颗「取消」（行内快捷动作）：
                // 只有**能力位说可以**、而且外面挂了处理器时才长。上面那件在跑的那一行
                // 没设 `capabilities.cancel` ⇒ 那一行行尾什么都不长；挂上处理器也不长。
                auto *cancel0 = panel->findChild<QPushButton *>(
                    MainWindowUI::taskCenterPanelRowCancelName(0));
                check(cancel0 == nullptr,
                      "I2 能力位说不能取消的行，行尾**不长**那颗「取消」",
                      cancel0 != nullptr ? cancel0->text() : QStringLiteral("<没找到>"));
                if (tabs != nullptr && otherTab >= 0 && ui.titleBar() != nullptr) {
                    auto *otherNav = ui.titleBar()->navButton(otherTab);
                    auto *ownerNav = ui.titleBar()->navButton(ownerTab);
                    if (otherNav != nullptr && ownerNav != nullptr) {
                        otherNav->click();
                        QApplication::processEvents();
                        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                        check(tabs->currentIndex() == otherTab && ui.overlay() != nullptr
                                  && !ui.overlay()->isOpen()
                                  && window.findChild<QWidget *>(
                                         MainWindowUI::taskCenterPanelName()) == nullptr,
                              "I2 点顶上别的选项卡 = 任务中心被收起（不再占着覆盖层那一位）");
                        ownerNav->click();
                        QApplication::processEvents();
                        check(ui.overlay() != nullptr && !ui.overlay()->isOpen()
                                  && window.findChild<QWidget *>(
                                         MainWindowUI::taskCenterPanelName()) == nullptr,
                              "I2 再点回原来那一页，任务中心不会自己又摊开");
                    }
                }
                ui.overlay()->dismiss();
                QApplication::processEvents();
                QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
            // 收尾：那个假 provider 捕的是这一节里的局部量，用完就卸掉（留着的话，后面
            // 哪一节再点开面板就是拿着悬空引用在跑）。
            ui.setTaskCenterContent(nullptr, nullptr);
            check(window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName()) == nullptr,
                  "I2 关闭之后那块面板被删掉了（不留着一块看不见的面板）");
        }
    }
    {
        // ---------- I2b 浮动面板本身：三段、队列上下移 / 移除、清除、重试、Esc 与点外面收起 ----------
        QWidget host;
        host.resize(900, 700);
        auto *anchor = new QPushButton(QStringLiteral("任务"), &host);
        anchor->setGeometry(20, 640, 160, 40);
        auto *outside = new QPushButton(QStringLiteral("别处"), &host);
        outside->setGeometry(600, 20, 100, 30);
        host.show();
        QList<QPair<QString, TaskCenter::RowAction>> actions;
        QStringList activatedKeys;
        int clears = 0;
        ActivityPopover::Handlers handlers;
        handlers.rowActivated = [&activatedKeys](const QString &key) { activatedKeys.append(key); };
        handlers.items = [] {
            QList<TaskCenter::Item> items;
            TaskCenter::Item run;
            run.key = QStringLiteral("r");
            run.title = QStringLiteral("安装 Fabric 1.21.4");
            run.percent = 37;
            run.state = TaskCenter::State::Running;
            run.steps << TaskCenter::Step{QStringLiteral("下载版本清单"), TaskCenter::StepState::Done, QString()}
                      << TaskCenter::Step{QStringLiteral("下载库文件"), TaskCenter::StepState::Running,
                                          QStringLiteral("128 / 342")};
            items << run;
            for (int i = 0; i < 2; ++i) {
                TaskCenter::Item q;
                q.key = QStringLiteral("q%1").arg(i);
                q.title = QStringLiteral("排队 %1").arg(i);
                q.state = TaskCenter::State::Queued;
                q.queueGroup = QStringLiteral("dl");
                q.queueOrder = i;
                q.capabilities.cancel = true;
                items << q;
            }
            TaskCenter::Item failed;
            failed.key = QStringLiteral("f");
            failed.title = QStringLiteral("下载光影包");
            failed.state = TaskCenter::State::Failed;
            failed.errorSummary = QStringLiteral("校验失败");
            failed.capabilities.retry = true;
            failed.finishedAt = QDateTime::currentDateTime();
            items << failed;
            TaskCenter::Item cancelled;
            cancelled.key = QStringLiteral("c");
            cancelled.title = QStringLiteral("启动 1.21.4");
            cancelled.state = TaskCenter::State::Cancelled;
            cancelled.finishedAt = QDateTime::currentDateTime();
            items << cancelled;
            return items;
        };
        handlers.rowAction = [&actions](const QString &key, TaskCenter::RowAction a) { actions.append({key, a}); };
        handlers.clearFinished = [&clears] { ++clears; };
        auto *pop = new ActivityPopover(anchor, handlers);
        pop->show();
        pop->refresh();
        QApplication::processEvents();
        const auto part = [&pop](const char *name, const char *key) {
            return pop->findChild<QPushButton *>(
                ActivityPopover::partName(QString::fromLatin1(name), QString::fromLatin1(key)));
        };
        check(pop->geometry().bottom() < anchor->y() && pop->x() == anchor->x() &&
                  pop->width() == ActivityPopover::kWidth,
              "★ I2b 浮动面板贴在锚点上方、左沿对齐、400 宽",
              QStringLiteral("%1,%2 %3×%4").arg(pop->x()).arg(pop->y()).arg(pop->width()).arg(pop->height()));
        // 开着时 refresh 重建：新行要当场算进高度，不能塌成只剩标题行（曾经 68px）。
        check(pop->height() > 200, "★ I2b 开着时重建，面板高度跟着内容走", QString::number(pop->height()));
        check(part("MoveUp", "q0") && !part("MoveUp", "q0")->isEnabled() && part("MoveDown", "q0")->isEnabled() &&
                  part("MoveUp", "q1") && part("MoveUp", "q1")->isEnabled() && !part("MoveDown", "q1")->isEnabled() &&
                  part("Remove", "q1") && !part("MoveUp", "r") && part("Retry", "f"),
              "★ I2b 等待中那几行有上移 / 下移 / 移除（队首不能再上、队尾不能再下）；正在跑的不排队；失败的有「重试」");
        {
            // #417：已取消的任务在底栏弹层里用灰色取消图标，不冒充失败的红叉，
            // 且图标外框与完成图标同样大小（不再画成小方块）。
            const TaskVisuals::Glyph cancelledGlyph =
                TaskVisuals::stateGlyph(TaskCenter::State::Cancelled, pop->palette());
            auto *cancelledIcon = pop->findChild<QLabel *>(
                ActivityPopover::partName(QStringLiteral("State"), QStringLiteral("c")));
            check(cancelledGlyph.name == QStringLiteral("cancelc") && cancelledIcon != nullptr &&
                      cancelledIcon->pixmap().toImage() ==
                          VersionIcons::line(cancelledGlyph.name, 18, cancelledGlyph.color).toImage(),
                  "★ I2b 已取消的任务显示灰色取消图标，不显示故障红叉",
                  cancelledGlyph.name);
            const auto inkBounds = [](const QImage &image) {
                QRect bounds;
                for (int y = 0; y < image.height(); ++y) {
                    for (int x = 0; x < image.width(); ++x) {
                        if (qAlpha(image.pixel(x, y)) != 0) {
                            const QRect pixel(x, y, 1, 1);
                            bounds = bounds.isNull() ? pixel : bounds.united(pixel);
                        }
                    }
                }
                return bounds;
            };
            const QRect cancelBox = inkBounds(
                VersionIcons::line(QStringLiteral("cancelc"), 18, Qt::black).toImage());
            const QRect doneBox = inkBounds(
                VersionIcons::line(QStringLiteral("okc"), 18, Qt::black).toImage());
            check(!cancelBox.isEmpty() && !doneBox.isEmpty() &&
                      qAbs(cancelBox.width() - doneBox.width()) <= 2 &&
                      qAbs(cancelBox.height() - doneBox.height()) <= 2 &&
                      qAbs(cancelBox.center().x() - doneBox.center().x()) <= 1 &&
                      qAbs(cancelBox.center().y() - doneBox.center().y()) <= 1,
                  "★★ I2b 取消图标与完成图标同尺寸、同中心（不再缩小）",
                  QStringLiteral("cancel %1x%2 / done %3x%4")
                      .arg(cancelBox.width()).arg(cancelBox.height())
                      .arg(doneBox.width()).arg(doneBox.height()));
        }
        if (part("MoveDown", "q0")) part("MoveDown", "q0")->click();
        if (part("Remove", "q1")) part("Remove", "q1")->click();
        if (part("Retry", "f")) part("Retry", "f")->click();
        check(actions.size() == 3 && actions.at(0) == qMakePair(QStringLiteral("q0"), TaskCenter::RowAction::MoveDown) &&
                  actions.at(1) == qMakePair(QStringLiteral("q1"), TaskCenter::RowAction::Cancel) &&
                  actions.at(2) == qMakePair(QStringLiteral("f"), TaskCenter::RowAction::Retry) && clears == 0,
              "★ I2b 下移 / 移除 / 重试各自转成对应的动作，一次一发",
              QString::number(actions.size()) + QStringLiteral(" / clear ") + QString::number(clears));
        // 下载进度可能在按下和下一轮派发之间重建整行。固定这一顺序，避免靠计时碰运气。
        const auto pressTask = [](QWidget *target) {
            check(target != nullptr, "I2b 找到待点击的任务控件");
            if (!target) return;
            const QPointF local(target->rect().center());
            QMouseEvent press(QEvent::MouseButtonPress, local, target->mapToGlobal(local),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(target, &press);
        };
        for (const QString &name : {QStringLiteral("Bar"), QStringLiteral("Row")}) {
            QPointer<ActivityPopover> opened(pop);
            QPointer<QWidget> target = pop->findChild<QWidget *>(
                ActivityPopover::partName(name, QStringLiteral("r")));
            pressTask(target);
            if (opened) opened->refresh();
            check(opened && target.isNull() && activatedKeys.isEmpty(),
                  "I2b 点击后旧任务行已重建，仍等下一轮派发", name);
            QApplication::processEvents();
            check(activatedKeys == QStringList{QStringLiteral("r")} && (!opened || !opened->isVisible()),
                  "I2b 进度刷新后仍只打开一次点中的任务", name);
            if (opened) opened->close();
            QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            activatedKeys.clear();
            pop = new ActivityPopover(anchor, handlers);
            pop->show();
            QApplication::processEvents();
        }
        // 每次关闭都可能在派发事件时销毁面板，不能重用前一轮的裸指针。
        QPointer<ActivityPopover> escPanel(pop);
        const bool wasVisible = escPanel && escPanel->isVisible();
        if (wasVisible) {
            pressTask(escPanel->findChild<QWidget *>(ActivityPopover::partName(QStringLiteral("Row"), QStringLiteral("r"))));
        }
        QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        if (escPanel) QApplication::sendEvent(escPanel.data(), &esc);
        QApplication::processEvents();
        check(wasVisible && (!escPanel || !escPanel->isVisible()) && activatedKeys.isEmpty(),
              "I2b Esc 收起浮动面板，取消尚未派发的任务点击");
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        pop = new ActivityPopover(anchor, handlers);
        pop->show();
        QApplication::processEvents();
        QPointer<ActivityPopover> watch(pop);
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(5, 5), outside->mapToGlobal(QPointF(5, 5)),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(outside, &press);
        QApplication::processEvents();
        check(watch.isNull() || !watch->isVisible(), "I2b 点在面板外面就收起");
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        pop = new ActivityPopover(anchor, handlers);
        pop->show();
        pop->refresh();
        watch = pop;
        if (auto *clear = pop->findChild<QPushButton *>(ActivityPopover::clearButtonName())) clear->click();
        check(clears == 1 && (!watch || !watch->isVisible()),
              "I2b 浮层的清除入口只请求一次确认，并在确认期间让出焦点");
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    {
        // ---------- #350 下载中浮动面板不抖：文件名 / 计数 / 步骤注记 / 百分比怎么换，面板 geometry 都不变 ----------
        QWidget host;
        host.resize(900, 700);
        auto *anchor = new QPushButton(QStringLiteral("任务"), &host);
        anchor->setGeometry(20, 640, 160, 40);
        host.show();
        int percent = 5;
        QString detail = QStringLiteral("正在准备下载…");
        QString note = QStringLiteral("1 / 3");
        ActivityPopover::Handlers handlers;
        handlers.items = [&] {
            TaskCenter::Item run;
            run.key = QStringLiteral("j");
            run.title = QStringLiteral("安装整合包 Sodium Plus");
            run.percent = percent;
            run.detail = detail;
            run.state = TaskCenter::State::Running;
            run.transfer = true;  // 整合包导入：小字会在一行 / 两行之间换
            run.steps << TaskCenter::Step{QStringLiteral("下载整合包文件"), TaskCenter::StepState::Done, QString()}
                      << TaskCenter::Step{QStringLiteral("下载模组与清单文件"), TaskCenter::StepState::Running, note}
                      << TaskCenter::Step{QStringLiteral("解压覆盖文件"), TaskCenter::StepState::Pending, QString()};
            return QList<TaskCenter::Item>{run};
        };
        auto *pop = new ActivityPopover(anchor, handlers);
        pop->show();
        pop->refresh();
        QApplication::processEvents();
        const QRect shortGeometry = pop->geometry();
        percent = 100;
        detail = QStringLiteral("已下载 1054 / 1083 个文件，失败 12\n"
                                "ViaFabricPlus-5.1.2-fabric-1.21.4-very-long-build-name-with-extra-suffix.jar");
        note = QStringLiteral("正在下载整合包清单文件（共 1083 个，其中 12 个来自 CurseForge 镜像）\n第二行");
        pop->refresh();
        QApplication::processEvents();
        const QRect longGeometry = pop->geometry();
        percent = 40;
        detail = QStringLiteral("已下载 54 / 83 个文件\nA.jar");
        note = QString();
        pop->refresh();
        QApplication::processEvents();
        const QRect midGeometry = pop->geometry();
        const auto text = [](const QRect &r) {
            return QStringLiteral("%1,%2 %3×%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
        };
        check(shortGeometry == longGeometry && longGeometry == midGeometry,
              "★ #350 文件名 / 计数 / 步骤注记 / 百分比长短差很多时，浮动面板位置与尺寸不变（不抖）",
              text(shortGeometry) + QStringLiteral(" / ") + text(longGeometry) + QStringLiteral(" / ") + text(midGeometry));
        check(pop->findChild<QLabel *>(ActivityPopover::partName(QStringLiteral("DetailMore"), QStringLiteral("j"))) != nullptr,
              "#350 按批下文件的任务小字固定两行（第二行文件名那一格一直在）");
        pop->close();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    {
        // ---------- #350 从来只有一行小字的任务：不留空的第二行，换字时面板也不动 ----------
        QWidget host;
        host.resize(900, 700);
        auto *anchor = new QPushButton(QStringLiteral("任务"), &host);
        anchor->setGeometry(20, 640, 160, 40);
        host.show();
        QString detail = QStringLiteral("正在启动…");
        ActivityPopover::Handlers handlers;
        handlers.items = [&] {
            TaskCenter::Item run;
            run.key = QStringLiteral("l");
            run.title = QStringLiteral("启动 1.21.4");
            run.detail = detail;
            run.state = TaskCenter::State::Running;
            return QList<TaskCenter::Item>{run};
        };
        auto *pop = new ActivityPopover(anchor, handlers);
        pop->show();
        pop->refresh();
        QApplication::processEvents();
        const QRect before = pop->geometry();
        detail = QStringLiteral("正在等待游戏窗口出现，Java 进程已启动并加载了 312 个模组（这一句故意写得很长很长很长）");
        pop->refresh();
        QApplication::processEvents();
        auto *line = pop->findChild<QLabel *>(ActivityPopover::partName(QStringLiteral("Detail"), QStringLiteral("l")));
        check(line != nullptr && line->height() == line->fontMetrics().height() &&
                  pop->findChild<QLabel *>(ActivityPopover::partName(QStringLiteral("DetailMore"), QStringLiteral("l"))) == nullptr,
              "#350 只有一行小字的任务：小字单行，没有空白的第二行");
        check(pop->geometry() == before, "#350 只有一行小字的任务换成长句时面板也不动",
              QStringLiteral("%1 → %2").arg(before.height()).arg(pop->geometry().height()));
        pop->close();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    {
        // ---------- #350 整页任务中心：进行中下载任务的说明长短、字节行有无数据怎么换，行高不变、下面的行不挪 ----------
        QString detail = QStringLiteral("正在准备下载…");
        QString bytes;
        const auto provider = [&] {
            TaskCenter::Item run;
            run.key = QStringLiteral("r");
            run.title = QStringLiteral("安装整合包 Sodium Plus");
            run.detail = detail;
            run.bytesText = bytes;
            run.percent = 40;
            run.transfer = true;
            run.state = TaskCenter::State::Running;
            TaskCenter::Item done;
            done.key = QStringLiteral("d");
            done.title = QStringLiteral("下载光影包");
            done.detail = QStringLiteral("已完成");
            done.state = TaskCenter::State::Succeeded;
            done.finishedAt = QDateTime::currentDateTime();
            return QList<TaskCenter::Item>{run, done};
        };
        TaskCenterPanel panel(nullptr, provider, {}, {}, nullptr, true);
        panel.resize(1000, 500);
        panel.showEmbedded();
        QApplication::processEvents();
        const auto measure = [&panel] {
            QWidget *first = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0));
            QWidget *second = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(1));
            return first == nullptr || second == nullptr
                       ? QPoint(-1, -1)
                       : QPoint(first->height(), second->mapTo(&panel, QPoint(0, 0)).y());
        };
        const QPoint shortLayout = measure();
        detail = QStringLiteral("已下载 1054 / 1083 个文件，失败 12\n"
                                "ViaFabricPlus-5.1.2-fabric-1.21.4-very-long-build-name-with-extra-suffix.jar");
        bytes = QStringLiteral("已下载 123.4 MB / 456.7 MB / 12.3 MB/s");
        panel.refresh();
        QApplication::processEvents();
        const QPoint longLayout = measure();
        detail = QStringLiteral("正在解析清单与检查环境，这一句写得很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长"
                                "很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长很长");
        bytes.clear();
        panel.refresh();
        QApplication::processEvents();
        const QPoint wrapLayout = measure();
        check(shortLayout.x() > 0 && shortLayout == longLayout && longLayout == wrapLayout,
              "★ #350 整页任务中心：进行中任务的说明长短、字节行有无数据怎么换，这一行高度不变、下一行不挪",
              QStringLiteral("行高 / 下一行 y：%1,%2 → %3,%4 → %5,%6")
                  .arg(shortLayout.x()).arg(shortLayout.y())
                  .arg(longLayout.x()).arg(longLayout.y())
                  .arg(wrapLayout.x()).arg(wrapLayout.y()));
        panel.resize(600, 500);
        panel.revealTask(QStringLiteral("r"));
        QApplication::processEvents();
        auto *content = panel.findChild<QWidget *>(QStringLiteral("taskCenterDetailContent"));
        auto *back = panel.findChild<QPushButton *>(QStringLiteral("taskCenterCompactBack"));
        check(content && content->isVisible() && content->property("taskKey").toString() == QStringLiteral("r") &&
                  back && back->isVisible(),
              "I2b 单栏从任务小窗跳转后直接显示对应详情和返回按钮");
        panel.hide();
    }
    {
        // ---------- 失败的任务：右栏底下那颗「更多…」恒定在，里面有「转到智能体」 ----------
        // 这一项**一个能力位都不给** —— 盘上读回来的历史就是这样（见 src/tasks/TaskHistory.hpp）。
        // 判据只看状态：失败的任务那一排里恒定收着「转到智能体」，所以关掉启动器再开它还在。
        const auto provider = [] {
            TaskCenter::Item failed;
            failed.key = QStringLiteral("f1");
            failed.title = QStringLiteral("下载光影包");
            failed.state = TaskCenter::State::Failed;
            failed.errorSummary = QStringLiteral("校验失败");
            failed.finishedAt = QDateTime::currentDateTime();
            return QList<TaskCenter::Item>{failed};
        };
        TaskCenterPanel panel(nullptr, provider, {}, {}, nullptr, true);
        QList<QPair<QString, TaskCenter::RowAction>> actions;
        panel.setRowActionHandler([&actions](const QString &key, TaskCenter::RowAction action) {
            actions.append({key, action});
        });
        panel.resize(1000, 500);
        panel.showEmbedded();
        QApplication::processEvents();
        if (QWidget *row = panel.findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0))) {
            const QPoint local = row->rect().center();
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(local),
                              row->mapToGlobal(QPointF(local)), Qt::LeftButton, Qt::LeftButton,
                              Qt::NoModifier);
            QApplication::sendEvent(row, &press);
            QApplication::processEvents();
        }
        auto *more = panel.findChild<QPushButton *>(QStringLiteral("taskCenterDetailMore"));
        auto *goAgent = panel.findChild<QPushButton *>(QStringLiteral("taskCenterDetailGoToAgent"));
        auto *menu = panel.findChild<QMenu *>(QStringLiteral("taskCenterDetailMoreMenu"));
        check(more != nullptr && more->isVisible() && goAgent != nullptr && !goAgent->isVisible() &&
                  menu != nullptr,
              "★★ 失败的任务：右栏底下那颗「更多…」在（一个能力位都没有时也在），「转到智能体」收在里面",
              more != nullptr ? QStringLiteral("更多… 可见=%1").arg(more->isVisible())
                              : QStringLiteral("<没找到>"));
        QAction *entry = nullptr;
        if (menu != nullptr) {
            for (QAction *action : menu->actions()) {
                if (action->text() == QStringLiteral("转到智能体")) entry = action;
            }
        }
        check(entry != nullptr, "★★ 「更多…」菜单里有「转到智能体」这一项");
        if (entry != nullptr) {
            entry->trigger();
            QApplication::processEvents();
        }
        check(actions.contains(qMakePair(QStringLiteral("f1"), TaskCenter::RowAction::GoToAgent)),
              "★★ 点「转到智能体」把「哪一项、哪一个动作」带出去",
              QStringLiteral("回来 %1 发").arg(actions.size()));
        panel.hide();
    }
    {
        // ---------- #149 任务中心叠在覆盖页之上时，点击详情里的执行步骤不能把任务中心关掉 ----------
        ui.setTaskCenterContent(
            []() {
                QList<TaskCenter::Item> items;
                TaskCenter::Item running;
                running.key = QStringLiteral("i149");
                running.title = QStringLiteral("安装整合包 ATM9");
                running.detail = QStringLiteral("已下载 128 / 342 个文件");
                running.percent = 37;
                running.state = TaskCenter::State::Running;
                running.steps << TaskCenter::Step{QStringLiteral("读取整合包清单"), TaskCenter::StepState::Done, QString(), 100}
                              << TaskCenter::Step{QStringLiteral("下载整合包文件"), TaskCenter::StepState::Running,
                                                  QStringLiteral("128 / 342"), 37};
                items << running;
                return items;
            },
            nullptr);
        QWidget *underPage = ui.overlay() != nullptr
                                 ? ui.overlay()->openPage(QStringLiteral("资源详情"))
                                 : nullptr;
        QApplication::processEvents();
        check(underPage != nullptr && ui.overlay()->pageOpen(),
              "#149 前提：覆盖层先开着一页（任务中心会作为全尺寸提示层叠在上面）");
        if (underPage != nullptr) {
            int promptDismissals = 0;
            const QMetaObject::Connection spy = QObject::connect(
                ui.overlay(), &OverlayHost::promptDismissed, ui.overlay(),
                [&promptDismissals] { ++promptDismissals; });
            if (QPushButton *summary = ui.getTaskSummaryButton()) {
                summary->click();
                QApplication::processEvents();
                if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue())) {
                    if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName())) {
                        openAll->click();
                    }
                }
            }
            QApplication::processEvents();
            QWidget *workspace = window.findChild<QWidget *>(QStringLiteral("taskCenterPromptWorkspace"));
            check(workspace != nullptr && workspace->isVisible() && ui.overlay()->promptOpen(),
                  "#149 任务中心作为全尺寸提示层叠在覆盖页之上打开");
            if (workspace != nullptr) {
                if (QWidget *row0 = workspace->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0))) {
                    // 点在**进度条**上：这是最容易被子控件接走 press 的位置。
                    QWidget *target = row0->findChild<QWidget *>(
                        MainWindowUI::taskCenterPanelRowBarName(0));
                    if (target == nullptr) target = row0;
                    const QPoint targetLocal = target->rect().center();
                    QMouseEvent openDetail(QEvent::MouseButtonPress, QPointF(targetLocal),
                                           target->mapToGlobal(QPointF(targetLocal)), Qt::LeftButton,
                                           Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(target, &openDetail);
                    QApplication::processEvents();
                }
                QWidget *stepLabel = workspace->findChild<QWidget *>(QStringLiteral("taskCenterFlowStepName_0"));
                QWidget *stepRow = workspace->findChild<QWidget *>(QStringLiteral("taskCenterFlowStep_0"));
                check(stepLabel != nullptr && stepLabel->isVisible() && stepRow != nullptr && stepRow->isVisible(),
                      "#149 详情页展示出执行流程步骤");
                if (stepLabel != nullptr) {
                    const QPoint stepLocal = stepLabel->rect().center();
                    QMouseEvent clickStep(QEvent::MouseButtonPress, QPointF(stepLocal),
                                          stepLabel->mapToGlobal(QPointF(stepLocal)), Qt::LeftButton,
                                          Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(stepLabel, &clickStep);
                    QApplication::processEvents();
                    check(promptDismissals == 0 && ui.overlay()->promptOpen() && workspace->isVisible(),
                          "★ #149 点击任务中心详情中的步骤，不触发外部点击关闭，任务中心保持打开",
                          QStringLiteral("dismiss=%1 promptOpen=%2 visible=%3")
                              .arg(promptDismissals)
                              .arg(ui.overlay()->promptOpen())
                              .arg(workspace->isVisible()));
                }
                // 同时验证：非全尺寸提示卡片内点标签不会误关，点卡片外仍能正常关闭。
                ui.overlay()->dismiss();
                QApplication::processEvents();
                QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                check(promptDismissals == 1 && ui.overlay()->pageOpen(),
                      "#149 主动关闭任务中心后回到原本的覆盖页");
            }
            QObject::disconnect(spy);
            ui.overlay()->closeOverlay();
            QApplication::processEvents();
            QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        ui.setTaskCenterContent(nullptr, nullptr);
    }
    {
        // ---------- #178 默认窗口、分栏模式：右栏详情的宽度永远跟着右栏，长串撑不宽它 ----------
        // 现场照 0x7fffff 那张图摆：当前文件名是 64 位十六进制、带「取消受阻」说明、带百分比、
        // 执行流程里有一步在跑且说明较长。改坏的样子：整栏被那串哈希撑宽，右侧一整列被裁、
        // 百分比看不见、行内进度条伸出栏外、竖滑条压在行上。
        const QSize oldSize = window.size();
        window.resize(MainWindowPageLayout::kMainWindowDefaultWidth, MainWindowPageLayout::kMainWindowDefaultHeight);
        QApplication::processEvents();
        const QString hash = QStringLiteral("c106e5ef000809049ce7d56e858898255c4f1a2b3c4d5e6f7a8b9c0d1e2f3a4b");
        ui.setTaskCenterContent(
            [hash]() {
                TaskCenter::Item running;
                running.key = QStringLiteral("i178");
                running.title = QStringLiteral("安装整合包 All the Mods 9 - ATM9-2");
                running.detail = hash;
                running.percent = 100;
                running.bytesText = QStringLiteral("已下载 20.7 MB / 20.7 MB");
                running.state = TaskCenter::State::Running;
                running.cancelBlockedReason = QStringLiteral("当前步骤无法安全中止。请在此步骤完成后取消。");
                running.steps << TaskCenter::Step{QStringLiteral("下载整合包文件"), TaskCenter::StepState::Done, QString(), 100}
                              << TaskCenter::Step{QStringLiteral("安装原版与加载器"), TaskCenter::StepState::Running,
                                                  QStringLiteral("正在安装 Forge 47.4.0 与原版 1.20.1，并写入 ") + hash + QStringLiteral(".jar"), 100}
                              << TaskCenter::Step{QStringLiteral("校验文件并完成"), TaskCenter::StepState::Pending, QString(), -1};
                return QList<TaskCenter::Item>{running};
            },
            nullptr);
        if (QPushButton *summary = ui.getTaskSummaryButton()) {
            summary->click();
            QApplication::processEvents();
            if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue()))
                if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName())) openAll->click();
        }
        QApplication::processEvents();
        QWidget *panel = window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName());
        if (panel != nullptr) {
            if (QWidget *row0 = panel->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0))) {
                const QPoint local = row0->rect().center();
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), row0->mapToGlobal(QPointF(local)),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(row0, &press);
                QApplication::processEvents();
            }
        }
        QWidget *list = panel != nullptr ? panel->findChild<QWidget *>(QStringLiteral("taskCenterTaskList")) : nullptr;
        QWidget *content = panel != nullptr ? panel->findChild<QWidget *>(QStringLiteral("taskCenterDetailContent")) : nullptr;
        QWidget *viewport = content != nullptr ? content->parentWidget() : nullptr;
        auto *scroll = viewport != nullptr ? qobject_cast<QScrollArea *>(viewport->parentWidget()) : nullptr;
        check(list != nullptr && list->isVisible() && content != nullptr && content->isVisible()
                  && content->property("taskKey").toString() == QStringLiteral("i178"),
              "#178 前提：默认窗口下任务中心是分栏模式，右栏开着这件任务的详情",
              QStringLiteral("窗口 %1×%2").arg(window.width()).arg(window.height()));
        if (content != nullptr && viewport != nullptr && scroll != nullptr) {
            const int edge = viewport->width();
            const int barLeft = scroll->verticalScrollBar()->mapTo(scroll, QPoint(0, 0)).x();
            QStringList over;
            if (content->width() > edge) over << QStringLiteral("内容区 %1 > 视口 %2").arg(content->width()).arg(edge);
            for (QWidget *child : content->findChildren<QWidget *>()) {
                if (!child->isVisible() || child->width() <= 0) continue;
                const int right = child->mapTo(viewport, QPoint(child->width(), 0)).x();
                const int rightInScroll = child->mapTo(scroll, QPoint(child->width(), 0)).x();
                if (right > edge || rightInScroll > barLeft)
                    over << QStringLiteral("%1 右缘 %2（视口 %3、竖条左缘 %4）")
                                .arg(child->objectName().isEmpty() ? QString::fromLatin1(child->metaObject()->className()) : child->objectName())
                                .arg(right).arg(edge).arg(barLeft);
            }
            check(over.isEmpty(), "★ #178 详情栏里每个可见控件的右缘都不超过视口、不进竖滑条那一格（长哈希撑不宽这一栏）",
                  over.join(QStringLiteral("；")));
            auto *percent = content->findChild<QLabel *>(QStringLiteral("taskCenterDetailPercent"));
            check(percent != nullptr && percent->isVisible() && percent->width() > 0
                      && percent->width() >= percent->fontMetrics().horizontalAdvance(percent->text()),
                  "★ #178 详情进度条右边的百分比完整露出（宽度够画下整个数）",
                  percent != nullptr ? QStringLiteral("宽 %1 / 需要 %2").arg(percent->width())
                                           .arg(percent->fontMetrics().horizontalAdvance(percent->text()))
                                     : QStringLiteral("<没找到>"));
            auto *detail = content->findChild<QLabel *>(QStringLiteral("taskCenterDetailText"));
            check(detail != nullptr && detail->text() == hash && detail->toolTip() == hash
                      && detail->property("elideMode").toInt() == int(Qt::ElideMiddle)
                      && detail->height() < 2 * detail->fontMetrics().lineSpacing(),
                  "★ #178 没有断点的文件名单行、中间省略，悬停提示是全文",
                  detail != nullptr ? QStringLiteral("elide=%1 高 %2 提示=%3").arg(detail->property("elideMode").toInt())
                                          .arg(detail->height()).arg(detail->toolTip())
                                    : QStringLiteral("<没找到>"));
            auto *stepName = content->findChild<QWidget *>(QStringLiteral("taskCenterFlowStepName_1"));
            auto *stepNote = content->findChild<QLabel *>(QStringLiteral("taskCenterFlowStepNote_1"));
            check(stepName != nullptr && stepNote != nullptr && stepNote->height() > stepNote->fontMetrics().lineSpacing(),
                  "#178 运行中那一步的长说明在栏内折行（不是一整行伸出去）",
                  stepNote != nullptr ? QString::number(stepNote->height()) : QStringLiteral("<没找到>"));
        }
        if (ui.overlay() != nullptr) ui.overlay()->closeOverlay();
        // closeOverlay() 不走「返回」那条路，面板不会被删：留着的话后面 findChild 先找到这块藏起来的旧面板（I6）。
        if (panel != nullptr) panel->deleteLater();
        QApplication::processEvents();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        ui.setTaskCenterContent(nullptr, nullptr);
        window.resize(oldSize);
        QApplication::processEvents();
    }

    // ---------- #401 右栏详情里的 '\n' 是强制换行：每条「资源名：原因」各占一行 ----------
    {
        const QSize oldSize = window.size();
        window.resize(MainWindowPageLayout::kMainWindowDefaultWidth, MainWindowPageLayout::kMainWindowDefaultHeight);
        QApplication::processEvents();
        const QStringList names{QStringLiteral("Sodium"), QStringLiteral("Iris"), QStringLiteral("Lithium")};
        ui.setTaskCenterContent(
            [names]() {
                TaskCenter::Item check401;
                check401.key = QStringLiteral("i401");
                check401.title = QStringLiteral("检查资源更新");
                check401.detail = names.at(0) + QStringLiteral("：已是最新\n") + names.at(1) +
                                  QStringLiteral("：网络错误\n") + names.at(2) + QStringLiteral("：已跳过");
                check401.state = TaskCenter::State::Running;
                return QList<TaskCenter::Item>{check401};
            },
            nullptr);
        if (QPushButton *summary = ui.getTaskSummaryButton()) {
            summary->click();
            QApplication::processEvents();
            if (auto *pop = window.findChild<QFrame *>(ActivityPopover::objectNameValue()))
                if (auto *openAll = pop->findChild<QPushButton *>(ActivityPopover::openAllButtonName())) openAll->click();
        }
        QApplication::processEvents();
        QWidget *panel = window.findChild<QWidget *>(MainWindowUI::taskCenterPanelName());
        if (panel != nullptr) {
            if (QWidget *row0 = panel->findChild<QWidget *>(MainWindowUI::taskCenterPanelRowName(0))) {
                const QPoint local = row0->rect().center();
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(local), row0->mapToGlobal(QPointF(local)),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(row0, &press);
                QApplication::processEvents();
            }
        }
        QWidget *content = panel != nullptr ? panel->findChild<QWidget *>(QStringLiteral("taskCenterDetailContent")) : nullptr;
        auto *detail = content != nullptr ? content->findChild<QLabel *>(QStringLiteral("taskCenterDetailText")) : nullptr;
        const QStringList shown = detail != nullptr ? detail->property("shownLines").toStringList() : QStringList();
        bool eachStarts = shown.size() >= names.size();
        for (int i = 0; eachStarts && i < names.size(); ++i) eachStarts = shown.at(i).startsWith(names.at(i));
        check(detail != nullptr && eachStarts && detail->height() >= 3 * detail->fontMetrics().lineSpacing(),
              "★ #401 右栏详情多行原文照原样分行：至少 3 行，每行以对应资源名开头",
              QStringLiteral("排出 %1 行：%2；高 %3").arg(shown.size()).arg(shown.join(QStringLiteral(" | ")))
                  .arg(detail != nullptr ? detail->height() : -1));
        if (ui.overlay() != nullptr) ui.overlay()->closeOverlay();
        if (panel != nullptr) panel->deleteLater();
        QApplication::processEvents();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        ui.setTaskCenterContent(nullptr, nullptr);
        window.resize(oldSize);
        QApplication::processEvents();
    }
 return 0;
}


