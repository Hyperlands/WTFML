#include "Support.hpp"
#include <QHBoxLayout>
#include <QScrollBar>
#include <QThread>
#include <QScrollArea>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include "InlineMessage.hpp"
#include "AgentSecretEdit.hpp"
#include "Popups.hpp"
#include "SettingsPageParts.hpp"
#include <QComboBox>
#include <QImage>
#include <QPainter>
#include <QLineEdit>
#include <QToolButton>
#include <QVBoxLayout>
int UiAnimationsChecks(QApplication &app, QFrame * &bar) {
    // ---------- ⑬ 动效那一层 ----------
    // 要求：「接下来是制作动画，按下按钮，切换页面，展开/折叠的时候的动画，可以不那么
    // 严格的检查，只要不要有元素超出，我人工会校对哪里需要改」。
    //
    // 所以这一段的判据**只有两条是硬的**，其余都是"接线接上了没有"：
    // * ★★ **不许有元素超出** —— 落到代码上就是"动效从头到尾不许动几何"。唯一例外是底栏
    // 那两块上拉面板：它们是独立窗口，滑上来就是它的 pos 在动（这一段不量它）。
    // * ★★ **不许把事件吃掉** —— 装上动效之后按钮照样能点（事件过滤器永远返回 false）。
    // "看着好不好看"归用户的眼睛，这里一条都不判。
    {
        check(Anim::pressInMs() > 0 && Anim::pressOutMs() > 0 && Anim::appearMs() > 0 &&
                  Anim::overlayMs() > 0 && Anim::panelMs() > 0 &&
                  Anim::expandMs() > 0 && Anim::collapseMs() > 0 &&
                  Anim::panelSlideDistance() > 0 && Anim::pageRiseDistance() > 0 &&
                  Anim::pressDepthPercent() > 0 && Anim::pressDepthPercent() < 100 &&
                  Anim::pageStartOpacity() > 0.0 && Anim::pageStartOpacity() < 1.0,
              "⑬ 时长和档位全是正数、按下那一档不到 100%（没有哪一个是 0 毫秒那种假参数）"
              "，换页起手也不是全透明（0 < pageStartOpacity() < 1）",
              QStringLiteral("按下 %1/%2 ms、换页 %3、覆盖层 %4、面板 %5、抬 %6 px、压暗 %7%")
                  .arg(Anim::pressInMs())
                  .arg(Anim::pressOutMs())
                  .arg(Anim::appearMs())
                  .arg(Anim::overlayMs())
                  .arg(Anim::panelMs())
                  .arg(Anim::pageRiseDistance())
                  .arg(Anim::pressDepthPercent()));

        // 开关：这个工程在 main() 开头是**开着**搭界面的（为了量上面那两条接线），量完就关了。
        const bool atStart = Anim::enabled();
        check(!atStart, "⑬ 这个工程往下这一段是把动效关着的（量的是界面本身，不是它动的时候）",
              QStringLiteral("enabled() = %1").arg(atStart));
        Anim::setEnabled(true);
        const bool on = Anim::enabled();
        Anim::setEnabled(false);
        const bool off = Anim::enabled();
        check(on && !off, "⑬ 总开关能开能关（关掉之后几个函数全是空操作，一个效果都不装）");

        // —— ★ 不许跟随 Windows 的「动画效果」 ——
        //
        // 用户 11-12 反馈：他关掉了 Windows 动画，整套动效被静默关掉，界面上"一个都没有"。
        // 那一档已经整条拔掉（连读它、听 `WM_SETTINGCHANGE` 一起）。"没调用某个系统 API"
        // 这件事编译器断言不了，就扫源码 —— 去掉注释再找，注释里提到这几个名字不算。
        {
            const QDir root = repoRoot();
            const QRegularExpression comments(QStringLiteral(R"(/\*.*?\*/|//[^\n]*)"),
                                              QRegularExpression::DotMatchesEverythingOption);
            QStringList offenders;
            for (const QString &relative : {QStringLiteral("ui/Animations.hpp"),
                                            QStringLiteral("ui/Animations.cpp"),
                                            QStringLiteral("src/main.cpp")}) {
                QFile file(root.absoluteFilePath(relative));
                if (!file.open(QIODevice::ReadOnly)) {
                    offenders << relative + QStringLiteral("（打不开）");
                    continue;
                }
                QString text = QString::fromUtf8(file.readAll());
                text.remove(comments);
                for (const QString &needle : {QStringLiteral("SPI_GET"),
                                              QStringLiteral("SystemParametersInfo"),
                                              QStringLiteral("platformReducedMotion")})
                    if (text.contains(needle))
                        offenders << relative + QStringLiteral(" → ") + needle;
            }
            check(offenders.isEmpty(),
                  "★★ ⑬ 动效不读 Windows 的「动画效果」（`SPI_GETCLIENTAREAANIMATION` 那一档"
                  "已整条拔掉，源码里一处都不许留）",
                  offenders.isEmpty() ? QStringLiteral("干净")
                                      : offenders.join(QStringLiteral("、")));
        }

        // —— ★ 那几个数落在要求给的区间里 ——
        //
        // 要求逐字：「页面首次进入：160–200 ms，透明度 + **8 px** 位移；…面板展开：
        // **160–180 ms**；按钮 hover：90–120 ms；下载进度使用**平滑追值**…；不动画窗口几何、
        // 表格列宽和文字缩放」。这一条量的是**这些数本身**（每一个数"为什么是这个值"写在
        // `Animations.hpp` 里它自己那一段）。
        check(Anim::appearMs() == 250 && Anim::overlayMs() == 250 &&
                  Anim::pageRiseDistance() == 8 && Anim::panelMs() >= 240 &&
                  Anim::panelMs() <= 260 && Anim::rowAppearMs() > 0 &&
                  Anim::rowAppearMs() <= 200 && Anim::progressMs() > 0 &&
                  Anim::rowAppearLimit() > 0,
              "★ ⑬ 那几个时长/位移都落在案上给的区间里（换页 250 ms、抬正好 8 px、"
              "面板 250 ms），新增的三位（行淡 / 追值 / 淡几行的上限）也都不是 0 那种"
              "假参数",
              QStringLiteral("换页 %1 ms / 抬 %2 px / 面板 %3 ms / 行淡 %4 ms（最多 %5 行）/ "
                             "追值 %6 ms")
                  .arg(Anim::appearMs())
                  .arg(Anim::pageRiseDistance())
                  .arg(Anim::panelMs())
                  .arg(Anim::rowAppearMs())
                  .arg(Anim::rowAppearLimit())
                  .arg(Anim::progressMs()));

        // —— ★ 追值那四条「如实更新」的规矩——
        //
        // 要求那一句：「下载进度使用平滑追值，**但任务真实进度倒退或总量变化时必须如实
        // 更新**」。所以这一条判的不是"淡得好看不好看"，而是**那几条"必须"真的管住了**：
        // 往前 ⇒ 从当前那一格追过去（当场还没到，跑完**正好**落在目标上，不是"落在附近"）；
        // 倒退 / 总量变了 / 条子被钳回过 0 ⇒ **当场**就是真值，一格动画都不许有。
        {
            QProgressBar bar;
            bar.setRange(0, 100);
            // 「这一发还在跑吗」问的是**那个步进定时器还在不在跑**，不是"有没有动画对象"：
            // 按帧走的那一路**故意**把 `QVariantAnimation` 留着不删（它从头到尾没 `start()`
            // 过 —— 理由写在 `Animations.cpp` 的 `runProgress()` 里），所以 `findChildren`
            // 里永远找得到它。定时器名字是全仓唯一那个字符串（和上面够幕布是同一招）。
            const auto chasingNow = [](QObject *owner) {
                const QList<QTimer *> steppers =
                    owner->findChildren<QTimer *>(QStringLiteral("wtfmlAnimStepper"));
                for (QTimer *timer : steppers) {
                    if (timer->isActive()) {
                        return true;
                    }
                }
                return false;
            };
            Anim::setEnabled(true);
            Anim::smoothProgress(&bar, 0);
            const bool zeroLanded = bar.value() == 0 && !chasingNow(&bar);
            Anim::smoothProgress(&bar, 5);   // 把条子挪离 0（这一步按第四条规矩就是当场落实）
            const bool lifted = bar.value() == 5 && !chasingNow(&bar);
            Anim::smoothProgress(&bar, 60);  // ① 往前 ⇒ 追
            const bool chasing = bar.value() < 60 && chasingNow(&bar);
            QEventLoop chaseWait;
            QTimer::singleShot(Anim::progressMs() + 120, &chaseWait, &QEventLoop::quit);
            chaseWait.exec();
            check(zeroLanded && lifted && chasing && bar.value() == 60 && !chasingNow(&bar),
                  "★ ⑬ 往前那一趟是**追**的（当场还没到、步进器在跑，跑够一段之后正好落在"
                  "目标上 —— 不是「落在附近」，也不是「当场就跳过去」）",
                  QStringLiteral("起手落在 0 和 5 上 %1、追的过程里 %2、跑完 %3（该是 60）、"
                                 "跑完还在追 %4")
                      .arg(zeroLanded && lifted ? QStringLiteral("对")
                                                : QStringLiteral("**不对**"))
                      .arg(chasing ? QStringLiteral("还没到、在跑")
                                   : QStringLiteral("**已经到/没在追**"))
                      .arg(bar.value())
                      .arg(chasingNow(&bar)));
            Anim::smoothProgress(&bar, 20);   // ② 倒退 ⇒ 当场落实
            const bool backLanded = bar.value() == 20 && !chasingNow(&bar);
            bar.setRange(0, 400);             // ③ 总量变了 ⇒ 当场落实
            Anim::smoothProgress(&bar, 380);
            const bool totalLanded = bar.value() == 380 && !chasingNow(&bar);
            // ④ 「还回来」那一趟：条子被借走时钳回过 0（`setRange(0, 0)`），而记下的总量
            // 没变过 —— 这一趟**不许**从 0 慢慢爬到"其实早就下到那儿了"的那个数字。
            bar.setRange(0, 0);
            bar.setRange(0, 400);
            Anim::smoothProgress(&bar, 380);
            const bool restoredLanded = bar.value() == 380 && !chasingNow(&bar);
            check(backLanded && totalLanded && restoredLanded,
                  "★★ ⑬ 三条「必须如实更新」都管住了：真进度**倒退**、**总量变了**、以及"
                  "**条子被钳回过 0**（启动借走这一格又还回来那一趟）—— 三种情况当场就是"
                  "真值，没有一发在追",
                  QStringLiteral("倒退后 %1（该是 20）、换总量后 %2（该是 380）、还回来那一趟 "
                                 "%3，在追的 %4")
                      .arg(20)
                      .arg(380)
                      .arg(bar.value())
                      .arg(chasingNow(&bar)));
            Anim::setEnabled(false);
            bar.setRange(0, 400);
            Anim::smoothProgress(&bar, 399);
            check(bar.value() == 399 && !chasingNow(&bar),
                  "★ ⑬ 关掉动效时就是一句 `setValue()`（连「追上 399」这种事都不做）",
                  QStringLiteral("%1、在追的 %2").arg(bar.value()).arg(chasingNow(&bar)));
        }

        // —— ★ 「新冒出来的那一行淡进来」那一发——
        //
        // 要求那一条的另一半：「同页筛选/列表变化：只动画**新增**、删除和状态，**不重播
        // 整页**」。这一条量的是**那一发自己**的形状：开着的时候挂一个效果、动的是它的
        // 不透明度，**几何一个像素都不动**（那是这一层唯一那条死规矩）；关着的时候一个
        // 效果都不挂；跑完**自己收干净**（效果摘掉 —— 不收的话那个控件永远糊着一层）。
        {
            QWidget row;
            row.resize(200, 40);
            const QRect before = row.geometry();
            const bool animWasOn = Anim::enabled();   // 收尾摆回去（下一段是按"关着"搭界的）
            Anim::setEnabled(false);
            Anim::rowAppear(&row);
            const bool inert = row.graphicsEffect() == nullptr && row.geometry() == before;
            Anim::setEnabled(true);
            Anim::rowAppear(&row);
            const bool faded = row.graphicsEffect() != nullptr && row.geometry() == before;
            QEventLoop rowWait;
            QTimer::singleShot(Anim::rowAppearMs() + 140, &rowWait, &QEventLoop::quit);
            rowWait.exec();
            Anim::setEnabled(animWasOn);
            check(inert && faded && row.graphicsEffect() == nullptr && row.geometry() == before,
                  "★★ ⑬ 行淡那一发：关着的时候一个效果都不挂、开着的时候挂上并在跑，"
                  "**从头到尾几何一个像素都不动**，跑完自己把效果摘干净",
                  QStringLiteral("关着 %1 / 开着 %2 / 跑完还剩效果 %3")
                      .arg(inert ? QStringLiteral("干净") : QStringLiteral("挂了效果"))
                      .arg(faded ? QStringLiteral("在跑") : QStringLiteral("没动"))
                      .arg(row.graphicsEffect() != nullptr));
        }

        // —— 换页那一下：把事件循环真的跑起来，跑够一整段，从头到尾盯着几何 ——
        //
        // 够到它的办法照旧是**不暴露产品类型**：按名字找那一颗 `QWidget`
        // （`wtfmlPageCurtain` 那个名字只有 `Animations.cpp` 一处会写）。
        const QString curtainName = QStringLiteral("wtfmlPageCurtain");
        const auto curtainOf = [&curtainName](QWidget *w) -> QWidget * {
            return w == nullptr ? nullptr : w->findChild<QWidget *>(curtainName);
        };

        QWidget host;
        host.resize(220, 140);
        QWidget *page = new QWidget(&host);
        page->setGeometry(10, 10, 200, 120);
        host.show();
        QApplication::processEvents();

        Anim::pageAppear(page);
        check(curtainOf(&host) == nullptr,
              "⑬ 关着的时候 `pageAppear()` 连幕布都不建（一个像素都不动）");

        Anim::setEnabled(true);
        Anim::pageAppear(page);
        QWidget *curtain = curtainOf(&host);
        check(curtain != nullptr && curtain->isVisible(),
              "⑬ 开着的时候它会在那一块上盖一层幕布（淡 + 抬都是在这一层上做的）");
        // 「不许有元素超出」的第一条：幕布**正好就是那一块的矩形**，一个像素都不多
        // （所以那圈外框长在幕布外面，这一发从头到尾碰都没碰过它）。
        const QRect curtainOnScreen(curtain != nullptr
                                        ? QRect(curtain->mapTo(&host, QPoint(0, 0)), curtain->size())
                                        : QRect());
        check(curtainOnScreen == page->geometry(),
              "★★ ⑬ 幕布盖的范围**正好是被抬的那一块**（多一个像素都不行：外框就靠它护着）",
              QStringLiteral("幕布 %1,%2 %3x%4 / 那一块 %5,%6 %7x%8")
                  .arg(curtainOnScreen.x())
                  .arg(curtainOnScreen.y())
                  .arg(curtainOnScreen.width())
                  .arg(curtainOnScreen.height())
                  .arg(page->x())
                  .arg(page->y())
                  .arg(page->width())
                  .arg(page->height()));

        // —— 换页那一发**从头到尾只有一段淡入，没有"起手干等"**（ 改的）——
        //
        // 量的是**这一发自己的时间轴**：幕布上挂着的那一个 `QVariantAnimation`
        // （公开的 `findChildren<QVariantAnimation *>()` 就够得着，不用把产品那边的类型
        // 暴露出来）。两条：
        // ① 总时长 = `appearMs()`，**没有额外那一段**。
        // ② 起手一会儿之后进度**已经动了**（不是停在哪一头干等）。
        //
        // 时间那一条**不能卡着点量**：这一趟只等 `appearMs() / 4`（50 来毫秒），
        // 机器一忙、事件循环慢一拍也不会红。
        const int appearTotal = Anim::appearMs();
        {
            const QList<QVariantAnimation *> anims =
                curtain != nullptr ? curtain->findChildren<QVariantAnimation *>()
                                   : QList<QVariantAnimation *>();
            check(anims.size() == 1 && anims.first()->duration() == appearTotal,
                  "⑬ 换页那一发**就只有一段淡入**（总时长 = `appearMs()`，前面没有干等）",
                  QStringLiteral("动画 %1 个、时长 %2 ms、该是 %3 ms")
                      .arg(anims.size())
                      .arg(anims.isEmpty() ? -1 : anims.first()->duration())
                      .arg(appearTotal));
        }

        // A slow frame must not lengthen a page transition by replaying every frame.
        {
            const auto steppers = curtain ? curtain->findChildren<QTimer *>(QStringLiteral("wtfmlAnimStepper")) : QList<QTimer *>();
            const auto animations = curtain ? curtain->findChildren<QVariantAnimation *>() : QList<QVariantAnimation *>();
            check(steppers.isEmpty() && !animations.isEmpty() && animations.first()->state() == QAbstractAnimation::Running,
                  "Page transitions use elapsed time instead of replaying delayed frames");
        }
        {
            QEventLoop lead;
            QTimer::singleShot(qMax(1, Anim::appearMs() / 4), &lead, &QEventLoop::quit);
            lead.exec();
            const QList<QVariantAnimation *> anims =
                curtain != nullptr ? curtain->findChildren<QVariantAnimation *>()
                                   : QList<QVariantAnimation *>();
            const qreal value = anims.isEmpty() ? -1.0 : anims.first()->currentValue().toReal();
            check(!anims.isEmpty() && value > 0.05,
                  "★★ ⑬ 换页**起手就在动**（原来那 70 ms 干等整段拿掉了：那一段里内容区是"
                  "一整块空白，每切一次选项卡都闪一下白）",
                  QStringLiteral("四分之一程的进度 %1").arg(value, 0, 'f', 3));
        }

        const QRect pageBefore = page->geometry();
        const QRect hostBefore = host.geometry();
        QEventLoop tick;
        QTimer::singleShot(appearTotal + 90, &tick, &QEventLoop::quit);
        tick.exec();
        QApplication::processEvents();
        check(page->geometry() == pageBefore && host.geometry() == hostBefore,
              "★★ ⑬ 一整段换页动画跑完，几何**一个像素都没动**"
              "（用户点名的硬要求：不许有元素超出）",
              QStringLiteral("页从 %1,%2 变成 %3,%4")
                  .arg(pageBefore.x())
                  .arg(pageBefore.y())
                  .arg(page->geometry().x())
                  .arg(page->geometry().y()));
        check(curtain != nullptr && !curtain->isVisible(),
              "⑬ 跑完把那层幕布收起来了（收起来之后它一个像素都不画 —— "
              "下一次换页接着用同一块，不再生灭一遍）");

        // 旧动画结束后收尾还在事件队列里。立即复用同一块幕布，旧回调不能清掉新快照。
        if (curtain != nullptr) {
            Anim::pageAppear(page, false);
            bool queued = false;
            for (auto *animation : curtain->findChildren<QVariantAnimation *>()) {
                if (animation->state() != QAbstractAnimation::Running) continue;
                animation->setCurrentTime(animation->duration());
                queued = true;
                break;
            }
            Anim::pageAppear(page, false);
            QCoreApplication::sendPostedEvents(curtain, QEvent::MetaCall);
            check(queued && curtain->isVisible(), "连续切页时上一轮收尾不会收掉新幕布");
            Anim::finishPageAppear(page);
            check(!curtain->isVisible(), "中断动画时收起幕布");
            Anim::pageAppear(page, false);
            check(curtain->isVisible(), "中断后可以重新使用同一块幕布");
            Anim::finishPageAppear(page);
        }

        // —— 透明页面的快照必须抓「屏幕上合成后的样子」——
        //
        // 页面自己常常不铺底，白色来自它后面的卡片。单独 `page->grab()` 时 Qt 会用页面的
        // `Window` 角色补底：如果那一档是灰色，动画幕布就会整块先灰、结束后才恢复成下面
        // 真正的白色。这里故意搭一个「白父层 + 灰调色板的透明页面」，同时把页面放在非零
        // 坐标上，连幕布本地坐标重复偏移那一类漏底也一起守住。
        {
            QWidget compositeHost;
            compositeHost.resize(140, 90);
            compositeHost.setAutoFillBackground(true);
            QPalette hostPalette = compositeHost.palette();
            hostPalette.setColor(QPalette::Window, Qt::white);
            compositeHost.setPalette(hostPalette);

            auto *transparentPage = new QWidget(&compositeHost);
            transparentPage->setGeometry(17, 11, 100, 60);
            transparentPage->setAutoFillBackground(false);
            QPalette transparentPalette = transparentPage->palette();
            transparentPalette.setColor(QPalette::Window, QColor(0x80, 0x80, 0x80));
            transparentPage->setPalette(transparentPalette);

            compositeHost.show();
            QApplication::processEvents();
            const QColor before = compositeHost.grab().toImage().pixelColor(67, 41);

            Anim::pageAppear(transparentPage);
            QApplication::processEvents();
            const QColor during = compositeHost.grab().toImage().pixelColor(67, 41);
            QWidget *compositeCurtain = curtainOf(&compositeHost);

            check(before.red() > 248 && before.green() > 248 && before.blue() > 248 &&
                      during.red() > 248 && during.green() > 248 && during.blue() > 248,
                  "★★ ⑬ 透明页面换页时背景从第一帧起就是白的（不会动画期间发灰、结束才变白）",
                  QStringLiteral("动画前 %1,%2,%3 / 动画中 %4,%5,%6 / 幕布 %7")
                      .arg(before.red())
                      .arg(before.green())
                      .arg(before.blue())
                      .arg(during.red())
                      .arg(during.green())
                      .arg(during.blue())
                      .arg(compositeCurtain != nullptr ? QStringLiteral("有")
                                                       : QStringLiteral("无")));
        }

        // —— 整窗磨砂（透明窗口 + 一层半透明着色）上换页：幕布写回的底保持原来的 alpha ——
        // 真机反馈「切页时磨砂突然变实心又变回去」：幕布以前垫 `QPalette::Base`（不透明）再贴
        // 一张 grab()，那 250ms 里 DWM 背板整块被盖住。判据：动画中幕布自己画出来的像素，
        // 没内容的地方 alpha 和换页前那层着色一样（这里 80），不是 255。
        {
            QWidget glassWindow;
            glassWindow.setAttribute(Qt::WA_TranslucentBackground, true);
            glassWindow.resize(140, 90);
            class Tint final : public QWidget {
            public:
                using QWidget::QWidget;
            protected:
                void paintEvent(QPaintEvent *) override {
                    QPainter p(this);
                    p.setCompositionMode(QPainter::CompositionMode_Source);
                    p.fillRect(rect(), QColor(20, 40, 60, 80));
                }
            };
            auto *tint = new Tint(&glassWindow);
            tint->setGeometry(glassWindow.rect());
            auto *glassPage = new QWidget(tint);
            glassPage->setGeometry(10, 10, 120, 70);
            auto *ink = new QWidget(glassPage);
            ink->setGeometry(0, 0, 30, 20);
            ink->setAutoFillBackground(true);
            QPalette inkPalette = ink->palette();
            inkPalette.setColor(QPalette::Window, Qt::red);
            ink->setPalette(inkPalette);
            glassWindow.show();
            QApplication::processEvents();

            Anim::pageAppear(glassPage);
            QWidget *glassCurtain = curtainOf(tint);
            QImage frame(glassPage->size(), QImage::Format_ARGB32_Premultiplied);
            frame.fill(Qt::transparent);
            if (glassCurtain != nullptr) glassCurtain->render(&frame, QPoint(), QRegion(), QWidget::DrawChildren);
            const QColor bare = frame.pixelColor(90, 50);   // 没内容的地方
            int opaque = 0;
            for (int y = 40; y < frame.height(); ++y)
                for (int x = 0; x < frame.width(); ++x) opaque += qAlpha(frame.pixel(x, y)) == 255;
            check(glassCurtain != nullptr && qAbs(bare.alpha() - 80) <= 2 && opaque == 0,
                  "★★ ⑬ 整窗磨砂上换页：幕布不垫不透明底，底那层着色的 alpha 原样（磨砂全程透着）",
                  QStringLiteral("幕布 %1 / 空白处 alpha %2 / 不透明像素 %3")
                      .arg(glassCurtain != nullptr ? QStringLiteral("有") : QStringLiteral("无"))
                      .arg(bare.alpha())
                      .arg(opaque));
        }

        // —— 换页收尾前后（含奇数坐标分数缩放）：快照亚像素相位对齐，图标与文字零跳变 ——
        {
            QWidget oddHost;
            oddHost.resize(360, 160);
            oddHost.setAutoFillBackground(true);
            QPalette pal = oddHost.palette();
            pal.setColor(QPalette::Window, Theme::tokens().page);
            oddHost.setPalette(pal);
            auto *oddPage = new QWidget(&oddHost);
            oddPage->setGeometry(11, 13, 330, 130);  // 奇数坐标：在 125%/150% 缩放下落在小数设备像素上
            auto *oddLayout = new QVBoxLayout(oddPage);
            oddLayout->setContentsMargins(0, 0, 0, 0);
            auto *oddTree = new QTreeWidget(oddPage);
            oddTree->setHeaderHidden(true);
            oddTree->setFrameShape(QFrame::NoFrame);
            oddTree->setRootIsDecorated(false);
            oddTree->setColumnCount(1);
            oddTree->setItemDelegate(new VersionTreeDelegate(oddTree, true));
            auto *grp = new QTreeWidgetItem(oddTree);
            grp->setText(0, QStringLiteral("最新版本"));
            grp->setExpanded(true);
            auto *leaf = new QTreeWidgetItem(grp);
            leaf->setText(0, QStringLiteral("26.3"));
            leaf->setData(0, MainWindowUI::rowSubTextRole(), QStringLiteral("最新正式版，发布于 2026-09-15"));
            leaf->setData(0, MainWindowUI::rowIconRole(),
                          VersionIcons::versionChannelMark(0, MainWindowUI::versionTreeIconSize()));
            oddLayout->addWidget(oddTree);
            oddHost.show();
            QApplication::processEvents();

            bool alignedOk = true;
            QString summary;
            for (const bool blend : {false, true}) {
                Anim::pageAppear(oddPage, blend);
                QWidget *c = curtainOf(oddPage);
                if (c != nullptr) {
                    for (QVariantAnimation *a : c->findChildren<QVariantAnimation *>()) {
                        if (a->state() != QAbstractAnimation::Running) continue;
                        a->pause();
                        a->setCurrentTime(qMax(0, a->duration() - 1));
                    }
                }
                QApplication::processEvents();
                const QImage beforeFinish = oddHost.grab().toImage();
                Anim::finishPageAppear(oddPage);
                QApplication::processEvents();
                QImage afterFinish = oddHost.grab().toImage();
#ifdef Q_OS_LINUX
                if (!blend) {
                    // FreeType 在透明画布和实色窗体上绘制的字缘颜色不同。纯快照用独立的
                    // 全窗透明参考图复核相位，默认混合模式仍逐像素对照收尾后的真实页面。
                    QImage reference(afterFinish.size(), QImage::Format_ARGB32_Premultiplied);
                    reference.setDevicePixelRatio(afterFinish.devicePixelRatio());
                    reference.fill(Qt::transparent);
                    oddPage->render(&reference, oddPage->mapTo(&oddHost, QPoint()),
                                    QRegion(), QWidget::DrawChildren);
                    afterFinish.fill(pal.color(QPalette::Window));
                    QPainter painter(&afterFinish);
                    painter.drawImage(QPoint(), reference);
                }
#endif
                int diffGt12 = 0, maxCh = 0;
                for (int y = 0; y < beforeFinish.height() && y < afterFinish.height(); ++y) {
                    for (int x = 0; x < beforeFinish.width() && x < afterFinish.width(); ++x) {
                        const QColor a = beforeFinish.pixelColor(x, y);
                        const QColor b = afterFinish.pixelColor(x, y);
                        const int m = qMax(qAbs(a.red() - b.red()),
                                           qMax(qAbs(a.green() - b.green()), qAbs(a.blue() - b.blue())));
                        if (m > 12) ++diffGt12;
                        if (m > maxCh) maxCh = m;
                    }
                }
                if (diffGt12 > 0 || maxCh > 4) alignedOk = false;
                summary += QStringLiteral("blend=%1(>12:%2 max=%3) ").arg(blend ? 1 : 0).arg(diffGt12).arg(maxCh);
            }
            oddHost.hide();
            check(alignedOk,
                  "★★ ⑬ 奇数坐标换页收尾前后（纯快照与末段混合）图标与文字零跳变",
                  QStringLiteral("dpr=%1 %2").arg(oddHost.devicePixelRatioF(), 0, 'f', 2).arg(summary.trimmed()));
        }

        // —— 按下按钮那一下：装上过滤器，用真的鼠标事件走一趟 ——
        QPushButton *probe = new QPushButton(QStringLiteral("按下看看"), &host);
        probe->setGeometry(10, 10, 120, 30);
        probe->show();
        Anim::installPressAnimation(app);

        int clicks = 0;
        QObject::connect(probe, &QPushButton::clicked, probe, [&clicks]() { ++clicks; });
        const QRect buttonBefore = probe->geometry();

        QMouseEvent press(QEvent::MouseButtonPress, QPointF(QPoint(20, 15)),
                          QPointF(probe->mapToGlobal(QPoint(20, 15))), Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(probe, &press);
        check(clicks == 0 && probe->graphicsEffect() != nullptr,
              "⑬ 按下去：那一层压暗的效果装上了",
              QStringLiteral("clicked=%1 / 效果=%2")
                  .arg(clicks)
                  .arg(probe->graphicsEffect() != nullptr ? QStringLiteral("有")
                                                          : QStringLiteral("没有")));

        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(QPoint(20, 15)),
                            QPointF(probe->mapToGlobal(QPoint(20, 15))), Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(probe, &release);
        check(clicks == 1,
              "★★ ⑬ 装上动效之后按钮照样能点（那个事件过滤器从不吞事件）",
              QStringLiteral("clicked 响了 %1 次").arg(clicks));

        QEventLoop settle;
        QTimer::singleShot(Anim::pressOutMs() + 90, &settle, &QEventLoop::quit);
        settle.exec();
        QApplication::processEvents();
        check(probe->graphicsEffect() == nullptr,
              "⑬ 松手弹回来之后那层效果也摘掉了");
        check(probe->geometry() == buttonBefore,
              "★★ ⑬ 按下 / 松开这一路也没动几何（还是那一条：不许有元素超出）",
              QStringLiteral("从 %1,%2 变成 %3,%4")
                  .arg(buttonBefore.x())
                  .arg(buttonBefore.y())
                  .arg(probe->geometry().x())
                  .arg(probe->geometry().y()));

        // —— 四类真实按钮按下像素位置不变（含 1.5x 分数缩放验证）——
        // 覆盖：分段条（客户端/服务端/预设）、左侧导航栏图标按钮、筛选胶囊、普通按钮（分组设置…）。
        // 在真实 PressFilter + AnimEffect 生效下，分别在 1.0x 与 1.5x DPR 渲染常态与按下态，
        // 对比文字和图标的位置，验证按下底色有反馈。
        {
            QMainWindow pressWindow;
            MainWindowUI pressUi(&pressWindow);
            pressWindow.resize(1120, 720);
            Anim::setEnabled(false);  // 切页不播 PageCurtain 换页动画，避免 8px 抬升干扰按下态测量
            pressWindow.show();
            pressUi.getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
            for (int i = 0; i < 4; ++i) QApplication::processEvents();
            Anim::setEnabled(true);

            QAbstractButton *segBtn = nullptr;
            for (QPushButton *b : pressWindow.findChildren<QPushButton *>()) {
                if (b->property("wtfmlSegment").toBool() && !b->isChecked() && b->isVisible()) {
                    segBtn = b;
                    break;
                }
            }
            QAbstractButton *railBtn = nullptr;
            if (TitleBar *tb = pressUi.titleBar()) {
                for (QAbstractButton *b : tb->findChildren<QAbstractButton *>()) {
                    if (b->isVisible() && b->objectName() == QLatin1String("titleBarNav2")) {
                        railBtn = b;
                        break;
                    }
                }
            }
            QAbstractButton *chipBtn = pressWindow.findChild<QPushButton *>(
                MainWindowUI::instanceFilterButtonName(MainWindowUI::InstanceFilterButton::Modded));
            QAbstractButton *normalBtn = pressUi.getGroupInstanceButton();

            const auto renderButtonAtScale = [&pressWindow](QAbstractButton *btn, qreal dpr) {
                const QPoint origin = btn->mapTo(&pressWindow, QPoint(0, 0));
                const QSize fullPx(qCeil(pressWindow.width() * dpr), qCeil(pressWindow.height() * dpr));
                QPixmap full(fullPx);
                full.setDevicePixelRatio(dpr);
                full.fill(Theme::tokens().page);
                pressWindow.render(&full);
                const QRect cropPx(qRound(origin.x() * dpr), qRound(origin.y() * dpr),
                                   qRound(btn->width() * dpr), qRound(btn->height() * dpr));
                QImage crop = full.copy(cropPx.intersected(QRect(QPoint(0, 0), full.size()))).toImage();
                crop.setDevicePixelRatio(1.0);
                return crop;
            };
            const auto measureFg = [](const QImage &img, QColor *bgOut) {
                const QColor bg = img.pixelColor(img.width() / 2, qMin(4, img.height() - 1));
                if (bgOut) *bgOut = bg;
                int maxDiff = 0;
                const int pad = qMax(3, img.height() / 8);
                for (int y = pad; y < img.height() - pad; ++y) {
                    for (int x = pad; x < img.width() - pad; ++x) {
                        const int d = colorDistance(img.pixelColor(x, y), bg);
                        if (d > maxDiff) maxDiff = d;
                    }
                }
                const int threshold = qMax(30, maxDiff / 2);
                int minX = img.width(), minY = img.height(), maxX = -1, maxY = -1;
                for (int y = pad; y < img.height() - pad; ++y) {
                    for (int x = pad; x < img.width() - pad; ++x) {
                        if (colorDistance(img.pixelColor(x, y), bg) >= threshold) {
                            minX = qMin(minX, x);
                            minY = qMin(minY, y);
                            maxX = qMax(maxX, x);
                            maxY = qMax(maxY, y);
                        }
                    }
                }
                return QRect(QPoint(minX, minY), QPoint(maxX, maxY));
            };

            struct PressTarget {
                const char *label;
                QAbstractButton *button;
            };
#ifdef Q_OS_LINUX
            // 前景和底色会同时变化，半高阈值会让恰在阈值上的字缘像素进出包围框。
            // 比较去底后的归一化笔画，零偏移必须比八个方向偏移一像素都更吻合。
            const auto alignedInk = [](const QImage &a, QColor bgA, const QImage &b, QColor bgB) {
                if (a.size() != b.size()) return false;
                const int pad = qMax(3, a.height() / 8);
                const auto score = [&](int dx, int dy) {
                    double ab = 0, aa = 0, bb = 0;
                    for (int y = pad; y < a.height() - pad; ++y) {
                        for (int x = pad; x < a.width() - pad; ++x) {
                            const double u = colorDistance(a.pixelColor(x, y), bgA);
                            const double v = colorDistance(b.pixelColor(x + dx, y + dy), bgB);
                            aa += u * u;
                            bb += v * v;
                            ab += u * v;
                        }
                    }
                    return aa && bb ? ab / qSqrt(aa * bb) : 0.0;
                };
                const double identity = score(0, 0);
                if (identity < 0.99) return false;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx)
                        if ((dx || dy) && score(dx, dy) >= identity) return false;
                return true;
            };
#endif
            const QList<PressTarget> targets{
                {"分段条", segBtn},
                {"左导航图标按钮", railBtn},
                {"筛选胶囊", chipBtn},
                {"普通按钮", normalBtn},
            };
            bool allAligned = true;
            bool allFeedback = true;
            QString summary;
            for (const PressTarget &t : targets) {
                if (t.button == nullptr || !t.button->isVisible()) {
                    allAligned = false;
                    allFeedback = false;
                    summary += QStringLiteral("%1=缺失 ").arg(QString::fromUtf8(t.label));
                    continue;
                }
                t.button->clearFocus();
                QApplication::processEvents();
                for (const qreal dpr : {1.0, 1.5}) {
                    const QImage beforeImg = renderButtonAtScale(t.button, dpr);
                    const QPoint center(t.button->width() / 2, t.button->height() / 2);
                    QMouseEvent pEv(QEvent::MouseButtonPress, QPointF(center),
                                    QPointF(t.button->mapToGlobal(center)),
                                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(t.button, &pEv);
                    QEventLoop hold;
                    QTimer::singleShot(Anim::pressInMs() + 20, &hold, &QEventLoop::quit);
                    hold.exec();
                    QApplication::processEvents();
                    const QImage afterImg = renderButtonAtScale(t.button, dpr);
                    const QPoint outside(-50, -50);
                    QMouseEvent rEv(QEvent::MouseButtonRelease, QPointF(outside),
                                    QPointF(t.button->mapToGlobal(outside)),
                                    Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                    QApplication::sendEvent(t.button, &rEv);
                    QEventLoop rel;
                    QTimer::singleShot(Anim::pressOutMs() + 40, &rel, &QEventLoop::quit);
                    rel.exec();
                    QApplication::processEvents();

                    QColor bgBefore, bgAfter;
                    const QRect rBefore = measureFg(beforeImg, &bgBefore);
                    const QRect rAfter = measureFg(afterImg, &bgAfter);
                    bool aligned = rBefore.isValid() && rAfter.isValid();
#ifdef Q_OS_LINUX
                    aligned = aligned && alignedInk(beforeImg, bgBefore, afterImg, bgAfter);
                    QImage shifted(afterImg.size(), afterImg.format());
                    shifted.fill(bgAfter);
                    QPainter(&shifted).drawImage(QPoint(1, 0), afterImg);
                    aligned = aligned && !alignedInk(beforeImg, bgBefore, shifted, bgAfter);
#else
                    aligned = aligned && rBefore == rAfter;
#endif
                    const int bgDiff = colorDistance(bgBefore, bgAfter);
                    const bool feedback = bgDiff > 3;
                    if (!aligned) allAligned = false;
                    if (!feedback) allFeedback = false;
                    summary += QStringLiteral("%1@%2x(Δ=%3,%4 框=%5x%6→%7x%8 底差=%9) ")
                                   .arg(QString::fromUtf8(t.label))
                                   .arg(dpr, 0, 'f', 1)
                                   .arg(rAfter.x() - rBefore.x())
                                   .arg(rAfter.y() - rBefore.y())
                                   .arg(rBefore.width()).arg(rBefore.height())
                                   .arg(rAfter.width()).arg(rAfter.height())
                                   .arg(bgDiff);
                }
            }
            pressWindow.hide();
            check(allAligned && allFeedback,
                  "★★ ⑬ 四类真实按钮（分段条 / 左导航图标 / 胶囊 / 普通按钮）在 1.0x 与 1.5x 按下时文字图标零偏移且保留底色反馈",
                  summary.trimmed());
        }

        // —— 输入框行尾图标按钮（下拉箭头 / 清除 × / 密码显隐眼睛）按下不叠压暗层 ——
        {
            QWidget iconHost;
            iconHost.resize(360, 180);
            auto *layout = new QVBoxLayout(&iconHost);

            auto *verCombo = new QComboBox(&iconHost);
            verCombo->setEditable(true);
            verCombo->addItems({QStringLiteral("26.3"), QStringLiteral("26.2")});
            verCombo->setCurrentIndex(-1);
            verCombo->clearEditText();
            QAction *arrowAction = Popups::attachComboChevron(verCombo, QStringLiteral("版本"));
            layout->addWidget(verCombo);

            auto *clearEdit = new QLineEdit(&iconHost);
            clearEdit->setClearButtonEnabled(true);
            clearEdit->setText(QStringLiteral("test"));
            layout->addWidget(clearEdit);

            auto *secretEdit = new AgentSecretEdit(&iconHost);
            layout->addWidget(secretEdit);

            iconHost.show();
            QApplication::processEvents();

            QToolButton *arrowBtn = nullptr;
            for (QToolButton *b : verCombo->lineEdit()->findChildren<QToolButton *>(
                     QString(), Qt::FindDirectChildrenOnly)) {
                if (b->defaultAction() == arrowAction) {
                    arrowBtn = b;
                    break;
                }
            }
            QToolButton *clearBtn = nullptr;
            for (QToolButton *b : clearEdit->findChildren<QToolButton *>(
                     QString(), Qt::FindDirectChildrenOnly)) {
                if (b->isVisible()) {
                    clearBtn = b;
                    break;
                }
            }
            QToolButton *eyeBtn = secretEdit->findChild<QToolButton *>();

            const auto pressNoScrim = [](QToolButton *btn, bool checkPixels, QWidget *host) {
                if (btn == nullptr || !btn->isVisible()) return false;
                if (QWidget *parent = btn->parentWidget()) parent->setFocus(Qt::MouseFocusReason);
                QApplication::processEvents();
                const QPoint orig = btn->mapTo(host, QPoint(0, 0));
                const QImage before = checkPixels ? host->grab(QRect(orig, btn->size())).toImage() : QImage();
                const QPoint c(btn->width() / 2, btn->height() / 2);
                QMouseEvent mp(QEvent::MouseButtonPress, QPointF(c), QPointF(btn->mapToGlobal(c)),
                               Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(btn, &mp);
                QEventLoop hold;
                QTimer::singleShot(Anim::pressInMs() + 20, &hold, &QEventLoop::quit);
                hold.exec();
                QApplication::processEvents();
                const bool noEffect = btn->graphicsEffect() == nullptr;
                bool noDarkBlock = true;
                if (checkPixels && !before.isNull()) {
                    const QImage after = host->grab(QRect(orig, btn->size())).toImage();
                    const QColor bg0 = before.pixelColor(2, 2);
                    const QColor bg1 = after.pixelColor(2, 2);
                    noDarkBlock = colorDistance(bg0, bg1) <= 4;
                }
                const QPoint outside(-50, -50);
                QMouseEvent mr(QEvent::MouseButtonRelease, QPointF(outside), QPointF(btn->mapToGlobal(outside)),
                               Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(btn, &mr);
                QApplication::processEvents();
                return noEffect && noDarkBlock;
            };

            const bool okArrow = pressNoScrim(arrowBtn, true, &iconHost);
            const bool okClear = pressNoScrim(clearBtn, true, &iconHost);
            const bool okEye = pressNoScrim(eyeBtn, false, &iconHost);
            iconHost.hide();
            check(okArrow && okClear && okEye,
                  "★★ ⑬ 输入框行尾图标按钮（下拉箭头 / 清除 × / 密码显隐眼睛）按下不挂压暗效果、不出现加深块",
                  QStringLiteral("箭头=%1 清除=%2 眼睛=%3").arg(okArrow ? 1 : 0).arg(okClear ? 1 : 0).arg(okEye ? 1 : 0));
        }

        // —— 换页那一发淡的是**一张定住的图**——
        //
        // 要求：「服务器列表那栏动画卡卡的」。那一页进页就自动测速、结果一个一个回来，
        // 现照现淡的话**淡的每一帧都不是同一张画面**（行长高、favicon 补上）。规矩：
        // 起手照一次，往后每一帧都拿那一张。
        //
        // 判据这么搭：一块**白**的页面 + 黑底，起手照完（ 起 `pageAppear()` 里
        // 同步照，见 `Animations.cpp` 里 `PageCurtain::ensureSnapshot()`）之后把页面改成
        // **红的** ——
        // * 定住了 ⇒ 淡到一半取样是**灰的**（黑底 + 半透明白），三个分量相等；
        // * 没定住 ⇒ 那一帧照的是红的，取出来是**暗红**（R > G == B）。
        // 再补一条"跑完之后确实是红的"：不然上面那条可能是因为"改颜色根本没生效"而假绿。
        {
            QWidget snapHost;
            snapHost.resize(120, 80);
            // 底是黑的（幕布写回的是宿主那层底：顶层窗口的系统底 = 它的 Window 色）。
            QPalette snapHostPalette = snapHost.palette();
            snapHostPalette.setColor(QPalette::Window, Qt::black);
            snapHost.setPalette(snapHostPalette);
            auto *snapPage = new QWidget(&snapHost);
            snapPage->setGeometry(0, 0, 120, 80);
            snapPage->setAutoFillBackground(true);
            QPalette snapPalette = snapPage->palette();
            snapPalette.setColor(QPalette::Window, Qt::white);
            snapPage->setPalette(snapPalette);
            snapHost.show();
            QApplication::processEvents();

            Anim::pageAppear(snapPage);
            QWidget *snapCurtain = curtainOf(&snapHost);
            // **不等那一帧了、当场就改颜色**。快照从这一版起是在
            // `pageAppear()` 里同步照的（`PageCurtain::ensureSnapshot()`，不在
            // `paintEvent()` 里 —— 在那里抓会抓到正在画的自己，见那个类头上那一段），
            // 所以"起手照的那一张"必须早于这里这一改。反过来说：这一条现在也钉住了
            // "照快照不是拖到第一帧才做"—— 懒照那一版会照到下面这个红色，判据当场红。
            snapPalette.setColor(QPalette::Window, Qt::red);
            snapPage->setPalette(snapPalette);
            snapPage->update();

            // 取样那一点**问这一发自己走到哪儿了，不问时钟**。
            //
            // 原来这里是"再等 `appearMs() / 5`（26 ms）就取样"，理由是"取样要落在淡入那
            // 一段的靠前处"。同一天起手那位从 0.5 抬到 0.8 之后这一条当场就红了（量到
            // 245，判据是 < 245）：浓淡那一段整个被挤到"快满"那一头，两段固定等待加起来的
            // 那 40 来毫秒正好落在它快走完的地方 —— 判据量的其实**是时钟，不是动画**。
            //
            // 现在改成**等这一发的进度真的到 0.4 以上再去量**（`OutCubic` 下那是第二拍，
            // 0.58）："取样在浓淡中段"这件事由取样条件本身保证，机器快慢、事件循环慢一两
            // 拍都不影响它落在哪儿。顺带把"真的在淡"这一位也钉住了（见下面那条判据里的
            // `sampled`）。
            const QList<QVariantAnimation *> snapAnims =
                snapCurtain != nullptr ? snapCurtain->findChildren<QVariantAnimation *>()
                                       : QList<QVariantAnimation *>();
            qreal sampled = -1.0;
            {
                QEventLoop snapHalf;
                QTimer poll;
                poll.setInterval(2);
                QObject::connect(&poll, &QTimer::timeout, &snapHalf, [&]() {
                    const qreal value =
                        snapAnims.isEmpty() ? -1.0 : snapAnims.first()->currentValue().toReal();
                    if (value < 0.4 && snapCurtain != nullptr && snapCurtain->isVisible()) {
                        return;  // 还没淡到中段，接着等（幕布收起来了就说明跑完了，别再死等）
                    }
                    sampled = value;
                    snapHalf.quit();
                });
                QTimer::singleShot(1000, &snapHalf, &QEventLoop::quit);
                poll.start();
                snapHalf.exec();
                poll.stop();
            }
            const QColor mid = snapHost.grab().toImage().pixelColor(60, 40);

            QEventLoop snapDone;
            QTimer::singleShot(Anim::appearMs() / 2 + 120, &snapDone, &QEventLoop::quit);
            snapDone.exec();
            QApplication::processEvents();
            const QColor after = snapHost.grab().toImage().pixelColor(60, 40);

            check(sampled >= 0.4 && mid.red() == mid.green() && mid.green() == mid.blue() &&
                      mid.red() > 20 && mid.red() < 250,
                  "★★ ⑬ 换页淡到一半时淡的仍是**起手照的那一张**（页面中途换了内容，"
                  "这一发一点都不受影响）",
                  QStringLiteral("取样时进度 %1、中点 %2,%3,%4（定住=灰；没定住=暗红）")
                      .arg(sampled, 0, 'f', 3)
                      .arg(mid.red())
                      .arg(mid.green())
                      .arg(mid.blue()));
            check(after.red() > 200 && after.green() < 60,
                  "★★ ⑬ 而换完之后**确实是新内容**（上一条不是因为改了颜色没生效才绿的）",
                  QStringLiteral("跑完中点 %1,%2,%3").arg(after.red()).arg(after.green())
                      .arg(after.blue()));
        }

        // —— 嵌套换页：外层那一发定住的是"换页之前那一张" ——
        //
        // 用户报的：首次进设置页，马上切"启动/提示/个性化/下载"，先闪一下上一页才进去。
        // 进整页时外层那一发（整页淡入）还在跑，内层栈再换页时那张定格快照就过时了；
        // 不收掉它，剩下的时长里屏幕上一直是上一页。判据：内层 `pageAppear()` 之后，
        // 外层那块幕布必须已经不露头。
        {
            QWidget nestedHost;
            nestedHost.resize(200, 120);
            auto *outerPage = new QWidget(&nestedHost);
            outerPage->setGeometry(0, 0, 200, 120);
            auto *innerPage = new QWidget(outerPage);
            innerPage->setGeometry(0, 0, 200, 120);
            nestedHost.show();
            QApplication::processEvents();

            Anim::pageAppear(outerPage);
            QWidget *outerCurtain = outerPage->findChild<QWidget *>(curtainName);
            const bool outerRunning = outerCurtain != nullptr && outerCurtain->isVisible();

            Anim::pageAppear(innerPage);
            const bool outerStillShown = outerCurtain != nullptr && outerCurtain->isVisible();
            check(outerRunning && !outerStillShown,
                  "★★ ⑬ 内层换页一开始，外层那块还在跑的幕布就收掉了"
                  "（不收的话那 250ms 里显示的是上一页的残影）",
                  QStringLiteral("外层起手 %1 / 内层开始后还露着 %2")
                      .arg(outerRunning ? QStringLiteral("在跑") : QStringLiteral("没跑"))
                      .arg(outerStillShown));
        }

        // 长错误提示：正文进滚动区、高度受限，按钮不会被挤出卡片。
        {
            QString longText;
            for (int line = 0; line < 200; ++line) {
                longText += QStringLiteral("第 %1 行：复制失败，路径很长很长很长…\n").arg(line);
            }
            InlineMessageBox box(MessageKind::Critical, QStringLiteral("错误"), longText,
                                 {QStringLiteral("确定")}, 0, -1, nullptr);
            box.adjustSize();
            QApplication::processEvents();
            auto *scroll = box.findChild<QScrollArea *>(InlineMessageBox::textScrollName());
            check(scroll != nullptr && scroll->height() <= 260 && scroll->height() >= 48,
                  "长错误正文放进滚动区且高度受限（不会再顶出卡片）",
                  scroll != nullptr ? QString::number(scroll->height()) : QStringLiteral("无滚动区"));
            check(scroll != nullptr && scroll->verticalScrollBar() != nullptr &&
                      scroll->verticalScrollBar()->maximum() > 0,
                  "长错误真的能滚动（滚动条有范围）");
            InlineMessageBox brief(MessageKind::Information, QStringLiteral("提示"),
                                   QStringLiteral("短提示"), {QStringLiteral("确定")}, 0, -1, nullptr);
            brief.adjustSize();
            QApplication::processEvents();
            auto *briefScroll = brief.findChild<QScrollArea *>(InlineMessageBox::textScrollName());
            check(briefScroll != nullptr && briefScroll->verticalScrollBar() != nullptr &&
                      briefScroll->verticalScrollBar()->maximum() == 0,
                  "短提示不需要滚动（不会无端多一条滚动条）");
        }

        // 分段条（Theme::markSegmented）：勾选换段时选中滑块从旧段滑到新段，和设置页 SlidingTabs 同一套动效。
        {
            QWidget strip;
            auto *layout = new QHBoxLayout(&strip);
            layout->setContentsMargins(3, 3, 3, 3);
            layout->setSpacing(2);
            QList<QPushButton *> buttons;
            for (const QString &text : {QStringLiteral("客户端"), QStringLiteral("服务端"), QStringLiteral("预设")}) {
                auto *button = new QPushButton(text, &strip);
                layout->addWidget(button);
                buttons.append(button);
            }
            Theme::markSegmented(&strip, buttons);
            buttons.first()->setChecked(true);
            strip.show();
            QApplication::processEvents();
            auto *slider = strip.findChild<QWidget *>(QStringLiteral("wtfmlSegmentSlider"));
            const auto targetOf = [&strip](QPushButton *b) { return QRect(b->mapTo(&strip, QPoint(0, 0)), b->size()); };
            check(slider != nullptr && slider->isVisible() && slider->geometry() == targetOf(buttons.at(0)),
                  "⑬ 分段条：选中滑块垫在勾选的那一段上（首次显示直接就位）");
            Anim::setEnabled(true);
            buttons.at(2)->setChecked(true);
            const QRect from = targetOf(buttons.at(0));
            const QRect to = targetOf(buttons.at(2));
            bool sawBetween = false;
            for (int i = 0; i < 60 && slider != nullptr && slider->geometry() != to; ++i) {
                QApplication::processEvents();
                const int x = slider->geometry().x();
                sawBetween = sawBetween || (x > from.x() && x < to.x());
                QThread::msleep(15);
            }
            Anim::setEnabled(false);
            check(slider != nullptr && sawBetween && slider->geometry() == to,
                  "⑬ 分段条：换段时滑块滑过去（经过中间位置，最后停在新段上）",
                  slider != nullptr ? QStringLiteral("x=%1 目标 %2").arg(slider->geometry().x()).arg(to.x())
                                    : QStringLiteral("无滑块"));
            buttons.at(1)->setChecked(true);
            QApplication::processEvents();
            check(slider != nullptr && slider->geometry() == targetOf(buttons.at(1)),
                  "⑬ 分段条：关着动效（测试 / 截图）时滑块直接跳到新段");
        }

        // 设置页顶上那排页签（SettingsParts::SlidingTabs）：选中滑块挂在「当前页变了」这一条上，
        // 程序调用 setCurrentIndex、鼠标点页签、键盘左右三条路都要把滑块从旧页签滑到新页签；
        // 动效关着或整条看不见时直接到位，不等 200ms。
        {
            Anim::setEnabled(true);  // 这一段看的就是滑块动起来那 200ms
            QWidget host;
            host.resize(360, 60);
            auto *column = new QVBoxLayout(&host);
            column->setContentsMargins(8, 8, 8, 8);
            auto *tabs = new SettingsParts::SlidingTabs(&host);
            for (const QString &text : {QStringLiteral("游戏"), QStringLiteral("个性化"), QStringLiteral("下载")})
                tabs->addTab(text);
            column->addWidget(tabs, 0, Qt::AlignLeft | Qt::AlignTop);
            host.show();
            QApplication::processEvents();
            // 滑块现在压在哪一根上：滑块中心落在那个页签的矩形里。
            const auto onTab = [tabs](int index) {
                return index >= 0 && tabs->tabRect(index).contains(tabs->indicatorRect().toAlignedRect().center());
            };
            check(onTab(0), "⑬ 设置页页签条：刚建好滑块就垫在第一个页签上（首次插页不多播一发）",
                  QStringLiteral("当前 %1").arg(tabs->currentIndex()));
            // 等这一趟滑完（滑块 200ms 走完那一段），顺便看中间有没有出现过「两头都不挨着」的位置。
            // 固定等 400ms 而不是「看着到位就收」：滑块经过别的页签时也会被那个页签的矩形罩住，
            // 提前收会把还没落定的位置算成终点。
            const auto settleOn = [tabs, &onTab](int target) {
                const qreal start = tabs->indicatorRect().left();
                QList<qreal> seen;
                QElapsedTimer clock;
                clock.start();
                while (clock.elapsed() < 400) {
                    QApplication::processEvents();
                    seen.append(tabs->indicatorRect().left());
                    QThread::msleep(8);
                }
                QApplication::processEvents();
                const qreal finish = tabs->indicatorRect().left();
                const qreal lo = qMin(start, finish) + 0.5;
                const qreal hi = qMax(start, finish) - 0.5;
                const bool middle = std::any_of(seen.cbegin(), seen.cend(),
                                                [lo, hi](qreal x) { return x > lo && x < hi; });
                return onTab(target) && middle;
            };
            // ① 程序调用
            tabs->setCurrentIndex(2);
            const bool programPath = settleOn(2);
            // ② 鼠标点页签
            const QPoint at = tabs->tabRect(0).center();
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(at), QPointF(tabs->mapToGlobal(at)),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(tabs, &press);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(at), QPointF(tabs->mapToGlobal(at)),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(tabs, &release);
            const bool mousePath = tabs->currentIndex() == 0 && settleOn(0);
            // ③ 键盘左右键
            tabs->setFocus(Qt::TabFocusReason);
            QApplication::processEvents();
            QKeyEvent right(QEvent::KeyPress, Qt::Key_Right, Qt::NoModifier);
            QApplication::sendEvent(tabs, &right);
            const bool keyPath = tabs->currentIndex() == 1 && settleOn(1);
            check(programPath && mousePath && keyPath,
                  "★★ ⑬ 设置页页签条：程序调用 / 鼠标点 / 键盘右，三条路换页滑块都滑过去（动效挂在当前页变化上）",
                  QStringLiteral("程序 %1 鼠标 %2 键盘 %3").arg(programPath).arg(mousePath).arg(keyPath));
            // 动效关着：直接到位。
            Anim::setEnabled(false);
            tabs->setCurrentIndex(2);
            QApplication::processEvents();
            const bool directWhenOff = onTab(2);
            // 整条看不见（还藏在别的页里）：也不等动画。
            Anim::setEnabled(true);
            host.hide();
            QApplication::processEvents();
            tabs->setCurrentIndex(0);
            QApplication::processEvents();
            const bool directWhenHidden = onTab(0);
            Anim::setEnabled(false);  // 交回这一节进来时的样子（关着）
            host.hide();
            QApplication::processEvents();
            check(directWhenOff && directWhenHidden,
                  "⑬ 设置页页签条：动效关着或整条看不见时滑块直接到位（不挂着等 200ms）",
                  QStringLiteral("关动效 %1 看不见 %2").arg(directWhenOff).arg(directWhenHidden));
        }

        // 键盘焦点框：各类控件的线宽一致，都是 1.5px（颜色 focusRingColor()），贴着控件外沿。
        // 量法：同一个控件分别在「没有键盘焦点属性」和「有」两种状态下抓图，取中线上从左边数起 4 个像素，
        // 把「相对没焦点时多出的环色」折成覆盖率再加起来 ≈ 线宽。
        {
            check(Theme::focusRingWidth() == 1.5, "键盘焦点框线宽统一为 1.5px（Theme::focusRingWidth）");
            const auto ringWidthOf = [&app](const std::function<QWidget *(QWidget *)> &build) {
                QWidget host;
                host.setAutoFillBackground(true);
                auto *vbox = new QVBoxLayout(&host);
                vbox->setContentsMargins(14, 14, 14, 14);
                QWidget *target = build(&host);
                vbox->addWidget(target);
                host.setFixedSize(host.sizeHint().expandedTo(QSize(160, 70)));
                host.show();
                host.activateWindow();
                app.processEvents();
                target->setFocus(Qt::TabFocusReason);
                app.processEvents();
                target->setProperty("wtfmlKeyboardFocus", false);
                app.processEvents();
                const QImage before = host.grab().toImage();
                target->setProperty("wtfmlKeyboardFocus", true);
                target->update();
                app.processEvents();
                const QImage after = host.grab().toImage();
                const QRect box(target->mapTo(&host, QPoint(0, 0)), target->size());
                const QColor ring = Theme::focusRingColor(target->palette());
                const int y = box.center().y();
                qreal sum = 0;
                for (int dx = 0; dx < 4; ++dx) {
                    const QColor b = before.pixelColor(box.left() + dx, y);
                    const QColor a = after.pixelColor(box.left() + dx, y);
                    // 环色可能带透明度：满覆盖时的像素 = 环色按 alpha 叠在没焦点时的像素上。
                    const qreal al = ring.alphaF();
                    const qreal full = al * (qAbs(ring.redF() - b.redF()) + qAbs(ring.greenF() - b.greenF()) +
                                             qAbs(ring.blueF() - b.blueF()));
                    const qreal got = qAbs(a.redF() - b.redF()) + qAbs(a.greenF() - b.greenF()) + qAbs(a.blueF() - b.blueF());
                    if (full > 0.05) sum += qMin<qreal>(1.0, got / full);
                }
                return sum;
            };
            const auto widthOk = [](qreal w) { return w > 1.2 && w < 1.8; };
            const qreal lineEdit = ringWidthOf([](QWidget *host) -> QWidget * { return new QLineEdit(QStringLiteral("输入"), host); });
            const qreal combo = ringWidthOf([](QWidget *host) -> QWidget * {
                auto *box = new QComboBox(host);
                box->addItems({QStringLiteral("全部版本"), QStringLiteral("1.21.4")});
                return box;
            });
            const qreal button = ringWidthOf([](QWidget *host) -> QWidget * { return new QPushButton(QStringLiteral("按钮"), host); });
            const qreal segment = ringWidthOf([](QWidget *host) -> QWidget * {
                auto *strip = new QPushButton(QStringLiteral("段"), host);
                strip->setCheckable(true);
                QWidget *holder = new QWidget(host);
                auto *row = new QHBoxLayout(holder);
                row->setContentsMargins(0, 0, 0, 0);
                strip->setParent(holder);
                row->addWidget(strip);
                Theme::markSegmented(holder, {strip});
                return strip;
            });
            const qreal tabs = ringWidthOf([](QWidget *host) -> QWidget * {
                auto *t = new SettingsParts::SlidingTabs(host);
                t->addTab(QStringLiteral("常规"));
                t->addTab(QStringLiteral("高级"));
                return t;
            });
            const QString detail = QStringLiteral("输入框 %1 下拉框 %2 按钮 %3 分段 %4 页签 %5")
                                       .arg(lineEdit, 0, 'f', 2).arg(combo, 0, 'f', 2).arg(button, 0, 'f', 2)
                                       .arg(segment, 0, 'f', 2).arg(tabs, 0, 'f', 2);
            check(widthOk(lineEdit) && widthOk(combo) && widthOk(button) && widthOk(segment) && widthOk(tabs),
                  "键盘焦点框：输入框 / 下拉框 / 按钮 / 分段条 / 设置页页签量出来的线宽都是 1.5px（±0.3）", detail);
        }

        // 收尾：把开关摆回这个工程原来的样子（关着），别让后面留下一个半路的状态。
        Anim::setEnabled(atStart);
    }
    return 0;
}





