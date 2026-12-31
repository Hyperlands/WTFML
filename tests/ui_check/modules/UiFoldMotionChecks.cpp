// 折叠行开合的逐帧量法：真点标题行，开着动效，跑真事件循环，每 16ms 采一帧
// 「标题行的全局 y、滚动条值、滚动范围、body 高」，并记下标题行每一次真正被画出来时的 y。
// 判据：标题行每一帧、每一次绘制都在原位（展开 / 收起），body 高度确有过渡，终态显隐正确。
// 覆盖设置页两处「高级」（ExpandSection，滚到顶 / 滚到底 × 两种窗宽）和另外三处折叠：
// 世界设置的存档文件框、主题细分颜色、实例设置·启动的高级选项。
// 参数 `--frames`：把逐帧数据整表印出来（调查用）。
#include "Support.hpp"
#include "AgentSettingsPage.hpp"
#include "MainWindowPageLayout.hpp"
#include "ResourceDetailPage.hpp"
#include "SettingsPageParts.hpp"
#include "ThemeAdvancedEditor.hpp"
#include "VersionIcons.hpp"
#include "VersionTreeDelegate.hpp"
#include "WorldSettingsPage.hpp"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QEventLoop>
#include <QImage>
#include <QMouseEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QStackedWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

#include <functional>

namespace {

struct Frame {
    int ms = 0;
    int y = 0;
    int scroll = 0;
    int range = 0;
    int bodyH = 0;
};

void click(QWidget *w) {
    const QPoint p = w->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, p, w->mapToGlobal(p), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(w, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, p, w->mapToGlobal(p), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(w, &release);
}

void wait(int ms) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

/// 标题行每次真正被画出来时它在屏幕上的 y。
class PaintLog : public QObject {
public:
    PaintLog(QWidget *toggle, const QElapsedTimer &clock) : QObject(toggle), m_toggle(toggle), m_clock(clock) {
        toggle->installEventFilter(this);
    }
    struct Paint {
        int ms;
        int y;
    };
    QList<Paint> paints;
    /// 每次标题行被画出来时调用（调查出图用：拍下当时整窗的样子）。
    std::function<void(int ms)> onPaint;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == m_toggle && event->type() == QEvent::Paint && !m_inHook) {
            const int ms = static_cast<int>(m_clock.elapsed());
            paints.append({ms, m_toggle->mapToGlobal(QPoint(0, 0)).y()});
            if (onPaint) {
                m_inHook = true;  // grab() 会再画一遍标题行
                onPaint(ms);
                m_inHook = false;
            }
        }
        return false;
    }

private:
    QWidget *m_toggle;
    const QElapsedTimer &m_clock;
    bool m_inHook = false;
};

struct Run {
    QList<Frame> frames;
    QList<PaintLog::Paint> paints;
};

/// 点一下标题行，之后跑真事件循环 `ms` 毫秒，每 16ms 采一帧（第 0 帧是点之前）。
Run clickAndRecord(QWidget *toggle, QWidget *body, QScrollArea *scroll, int ms = 360,
                   const std::function<void(int)> &onPaint = {}) {
    Run run;
    QElapsedTimer clock;
    clock.start();
    PaintLog log(toggle, clock);
    log.onPaint = onPaint;
    const auto sample = [&] {
        Frame f;
        f.ms = static_cast<int>(clock.elapsed());
        f.y = toggle->mapToGlobal(QPoint(0, 0)).y();
        f.scroll = scroll != nullptr ? scroll->verticalScrollBar()->value() : 0;
        f.range = scroll != nullptr ? scroll->verticalScrollBar()->maximum() : 0;
        f.bodyH = body->isVisible() ? body->height() : 0;
        run.frames.append(f);
    };
    wait(20);
    clock.restart();
    log.paints.clear();
    sample();
    click(toggle);
    while (clock.elapsed() < ms) {
        wait(16);
        sample();
    }
    run.paints = log.paints;
    return run;
}

/// 点开再点收，逐次判：
/// - 折叠区展开后若超出所在 QScrollArea 视口底边：滚动区自动平滑下滑把展开内容露出来（标题单调上移、无下跳抖动），
///   终态要么整块底边在视口内、要么比视口高时标题靠视口上沿；
/// - 展开后本就在视口内（或无滚动区）时：不滚、标题行每一帧都在原位；
/// - 收起时无向下抖动，body 高度确有过渡、终态显隐正确。
void checkFold(const QString &tag, QWidget *toggle, QWidget *body, QScrollArea *scroll, bool dump) {
    for (const bool open : {true, false}) {
        const Run run = clickAndRecord(toggle, body, scroll, 420);
        if (dump) {
            std::printf("--- %s %s\n", qUtf8Printable(tag), open ? "open" : "close");
            for (const Frame &f : run.frames)
                std::printf("  t=%3d y=%d scroll=%d/%d bodyH=%d\n", f.ms, f.y, f.scroll, f.range, f.bodyH);
            for (const auto &paint : run.paints) std::printf("  paint t=%3d y=%d\n", paint.ms, paint.y);
        }
        int minY = run.frames.first().y;
        int maxY = minY;
        int maxBody = 0;
        int mid = 0;
        for (const Frame &f : run.frames) {
            minY = qMin(minY, f.y);
            maxY = qMax(maxY, f.y);
            maxBody = qMax(maxBody, f.bodyH);
        }
        for (const Frame &f : run.frames)
            if (f.bodyH > 0 && f.bodyH < maxBody) ++mid;
        for (const auto &paint : run.paints) {
            minY = qMin(minY, paint.y);
            maxY = qMax(maxY, paint.y);
        }
        const QString what = QStringLiteral("%1 %2").arg(tag, open ? QStringLiteral("展开") : QStringLiteral("收起"));
        check(body->isVisible() == open, what + QStringLiteral("：终态显隐正确"));
        check(mid >= 2, what + QStringLiteral("：body 高度有过渡（不是一步到位）"), QStringLiteral("过渡帧 %1").arg(mid));

        const int startScroll = run.frames.first().scroll;
        const int endScroll = run.frames.last().scroll;
        if (open && scroll != nullptr && endScroll > startScroll) {
            // 展开时页面自动往上滑（滚动值增大、标题 y 单调不增，不允许上下抖动）。
            bool monotonic = true;
            for (int i = 1; i < run.frames.size(); ++i) {
                if (run.frames.at(i).y > run.frames.at(i - 1).y + 1) monotonic = false;
            }
            check(monotonic, what + QStringLiteral("：自动上滑露出内容时标题单调上移不抖动"),
                  QStringLiteral("scroll %1 -> %2, y 在 %3..%4").arg(startScroll).arg(endScroll).arg(minY).arg(maxY));
            QWidget *vp = scroll->viewport();
            const int vpTop = vp->mapToGlobal(QPoint(0, 0)).y();
            const int vpBottom = vpTop + vp->height();
            const int headerTop = toggle->mapToGlobal(QPoint(0, 0)).y();
            const int bodyBottom = body->mapToGlobal(QPoint(0, body->height())).y();
            const bool revealedAll = bodyBottom <= vpBottom + 2;
            const bool headerAtTop = headerTop <= vpTop + 28 && headerTop >= vpTop - 2;
            const bool atScrollEnd = scroll->verticalScrollBar()->value() >= scroll->verticalScrollBar()->maximum() - 1;
            check(revealedAll || headerAtTop || atScrollEnd,
                  what + QStringLiteral("：展开完成后内容露进视口（过长时标题顶到上沿）"),
                  QStringLiteral("vp %1..%2 / headerTop=%3 bodyBottom=%4 scroll=%5/%6")
                      .arg(vpTop).arg(vpBottom).arg(headerTop).arg(bodyBottom)
                      .arg(scroll->verticalScrollBar()->value()).arg(scroll->verticalScrollBar()->maximum()));
        } else if (!open && scroll != nullptr && endScroll < startScroll) {
            // 收起时若滚动条位于底端附近，随着内容缩短滚动上限回落，标题单调下移归位、无反向抖动。
            bool monotonic = true;
            for (int i = 1; i < run.frames.size(); ++i) {
                if (run.frames.at(i).y < run.frames.at(i - 1).y - 1) monotonic = false;
            }
            check(monotonic, what + QStringLiteral("：收起回落时标题单调归位不抖动"),
                  QStringLiteral("scroll %1 -> %2, y 在 %3..%4").arg(startScroll).arg(endScroll).arg(minY).arg(maxY));
        } else {
            check(minY == maxY, what + QStringLiteral("：标题行每一帧（含真画出来的）都在原位"),
                  QStringLiteral("y 在 %1..%2").arg(minY).arg(maxY));
        }
    }
}

/// 折叠卡片和只有一行的设置分组是同一副样子：标题常规字重，高度、圆角、底色（`Theme::groupFill()`）都一样，
/// 外圈不描线。拿一个真的单行分组摆成同样大小，比四边、四角和行内几个点的底色。
void checkFoldCardLook(const QString &what, QWidget *card) {
    card->ensurePolished();
    check(card->font().pixelSize() == Theme::textSize(Theme::TextRole::Body),
          what + QStringLiteral("：卡片标题字号与同级设置行一致（14px）"),
          QStringLiteral("pixelSize %1").arg(card->font().pixelSize()));
    check(card->font().weight() == QFont::Normal, what + QStringLiteral("：卡片标题常规字重（400，不加粗）"),
          QStringLiteral("weight %1").arg(int(card->font().weight())));
    // 不带 DrawWindowBackground（captureWidgetOn 就是这样抓的）：屏幕上没有那一层。
    const QImage image = captureWidgetOn(card, Qt::transparent);
    QWidget host;
    auto *hostLayout = new QVBoxLayout(&host);
    hostLayout->setContentsMargins(0, 0, 0, 0);
    auto *group = new SettingsParts::SettingsGroup(QString(), &host, false);
    auto *row = group->addRow({QString(), {}, {}, SettingsParts::Placement::Natural, {}}, new QWidget(&host));
    hostLayout->addWidget(group);
    host.resize(card->width(), 52);
    host.ensurePolished();
    hostLayout->activate();
    row->resize(card->size());
    const QImage reference = captureWidgetOn(row, Qt::transparent);
    check(card->height() == row->minimumHeight(), what + QStringLiteral("：和单行的设置行一样高"),
          QStringLiteral("%1 / %2").arg(card->height()).arg(row->minimumHeight()));
    const int w = image.width(), h = image.height();
    QStringList off;
    for (const QPoint p : {QPoint(w / 2, 0), QPoint(w / 2, h - 1), QPoint(0, h / 2), QPoint(w - 1, h / 2), QPoint(w / 2, 5),
                           QPoint(3, 3), QPoint(5, 5), QPoint(w - 4, 3), QPoint(3, h - 4), QPoint(w - 4, h - 4)}) {
        const int got = image.pixelColor(p).alpha(), want = reference.pixelColor(p).alpha();
        if (qAbs(got - want) > 2) off << QStringLiteral("(%1,%2) %3/%4").arg(p.x()).arg(p.y()).arg(got).arg(want);
    }
    check(off.isEmpty() && qAbs(image.pixelColor(w / 2, 5).alpha() - Theme::groupFill(0.0).alpha()) <= 2,
          what + QStringLiteral("：底色、圆角、四边和设置行一样，外圈没有描线（%1）")
                     .arg(Theme::isDark() ? QStringLiteral("深色") : QStringLiteral("浅色")),
          off.join(QStringLiteral("  ")));
}

/// 「高级」卡片悬停是渐变（和设置行同一套），不是一下子跳到悬停值：
/// 进入当刻还是常态底，等过渡走完才是悬停底；离开后渐回常态。
void checkFoldCardHover(const QString &what, QWidget *card) {
    const auto alphaNow = [card] {
        const QImage image = captureWidget(card);
        return image.pixelColor(image.width() / 2, 5).alpha();
    };
    const int base = Theme::groupFill(0.0).alpha();
    const int lit = Theme::groupFill(1.0).alpha();
    const QPointF p(card->width() / 2.0, 5);
    QEnterEvent enter(p, card->mapTo(card->window(), p), card->mapToGlobal(p));
    QApplication::sendEvent(card, &enter);
    const int atEnter = alphaNow();
    wait(260);
    const int afterEnter = alphaNow();
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(card, &leave);
    wait(320);
    const int afterLeave = alphaNow();
    check(qAbs(atEnter - base) <= 2 && qAbs(afterEnter - lit) <= 2 && qAbs(afterLeave - base) <= 2,
          what + QStringLiteral("：悬停底色渐变到设置行那份悬停值、离开后渐回常态"),
          QStringLiteral("进入当刻 %1 / 走完 %2（应 %3）/ 离开后 %4（应 %5）")
              .arg(atEnter).arg(afterEnter).arg(lit).arg(afterLeave).arg(base));
}

/// 折叠行标题靠左：渲染出来，取标题区最左一列墨的 x（居中的话会落在行的中段）。
/// 单独成卡片的左边留 14；摆在设置行里面的（@p pad = 0）和那一行的标题对齐。
void checkFoldTitleLeft(const QString &what, QWidget *row, int pad = 14) {
    if (row == nullptr) {
        check(false, what + QStringLiteral("：找到折叠行"));
        return;
    }
    row->ensurePolished();
    const QImage image = captureWidgetOn(row, QApplication::palette().color(QPalette::Window));
    const QColor ground = image.pixelColor(image.width() / 2, image.height() / 2);
    int left = -1;
    for (int x = 0; x < image.width() - 5 && left < 0; ++x) {
        for (int y = image.height() / 4; y < image.height() * 3 / 4; ++y) {
            const QColor c = image.pixelColor(x, y);
            if (qAbs(c.red() - ground.red()) + qAbs(c.green() - ground.green()) + qAbs(c.blue() - ground.blue()) > 60) {
                left = x;
                break;
            }
        }
    }
    check(left >= pad - 2 && left <= pad + 8, what + QStringLiteral("：标题靠左（左内边距 %1）").arg(pad),
          QStringLiteral("墨左缘 x=%1，行宽 %2").arg(left).arg(image.width()));
}

/// 开关动效：点一下圆点滑过去（途中位置、轨道颜色都是中间值），连点从当前位置折返；程序摆的值、
/// 没显示的控件、动效关着时直接到位。
void checkSwitchMotion(const QString &what, QAbstractButton *button) {
    SwitchMotion *motion = switchMotionOf(button);
    if (motion == nullptr) {
        check(false, what + QStringLiteral("：接了共用的开关动效"));
        return;
    }
    const auto track = [button] { return captureWidgetOn(button, Theme::tokens().page).pixelColor(button->width() / 2, 1); };
    button->setChecked(false);
    const QColor off = track();
    button->setChecked(true);
    const QColor on = track();
    check(motion->position() == 1.0 && !motion->sliding(), what + QStringLiteral("：程序摆初值直接到位，不播"));
    {
        const QSignalBlocker blocker(button);
        button->setChecked(false);
    }
    track();
    check(motion->position() == 0.0 && !motion->sliding(), what + QStringLiteral("：挡着信号摆的值也直接到位"));

    button->click();
    check(button->isChecked() && motion->sliding() && motion->position() < 0.2, what + QStringLiteral("：点一下从原来那头起步"),
          QString::number(motion->position()));
    QElapsedTimer clock;
    clock.start();
    while (motion->position() < 0.35 && clock.elapsed() < 1000) wait(4);
    const qreal mid = motion->position();
    const QColor between = track();
    check(mid > 0.0 && mid < 1.0 && colorDistance(between, off) > 12 && colorDistance(between, on) > 12,
          what + QStringLiteral("：途中位置和轨道颜色都是中间值"),
          QStringLiteral("位置 %1，关 %2 / 途中 %3 / 开 %4").arg(mid).arg(off.name(), between.name(), on.name()));
    const qreal before = motion->position();
    button->click();
    const qreal turned = motion->position();
    qreal highest = turned;
    clock.restart();
    while (motion->sliding() && clock.elapsed() < 1000) {
        wait(4);
        highest = qMax(highest, motion->position());
    }
    check(qAbs(turned - before) < 0.01 && highest <= before + 0.01 && motion->position() == 0.0 && !button->isChecked(),
          what + QStringLiteral("：途中再点从当前位置折返，不跳"),
          QStringLiteral("%1 → %2，最高 %3，落在 %4").arg(before).arg(turned).arg(highest).arg(motion->position()));

    button->hide();
    button->click();
    check(motion->position() == 1.0 && !motion->sliding(), what + QStringLiteral("：没显示时直接到位"));
    button->show();
    Anim::setEnabled(false);
    button->click();
    check(motion->position() == 0.0 && !motion->sliding(), what + QStringLiteral("：动效关着直接到位"));
    Anim::setEnabled(true);
}

/// 两类控件途中每个位置画出来一个样，整枚哪儿都点得到。
void checkSwitches() {
    QWidget host;
    host.resize(200, 80);
    auto *toggle = new ToggleSwitch(&host);
    toggle->setGeometry(QRect(QPoint(10, 10), toggle->sizeHint()));
    auto *box = new QCheckBox(&host);  // 不写字也要整枚可点（工具箱「记住输入」就是这样）
    Theme::markSwitch(box);
    box->move(10, 45);
    host.show();
    wait(30);
    checkSwitchMotion(QStringLiteral("ToggleSwitch"), toggle);
    checkSwitchMotion(QStringLiteral("QCheckBox 开关"), box);
    for (const bool on : {false, true}) {
        toggle->setChecked(on);
        box->setChecked(on);
        check(captureWidgetOn(toggle, Theme::tokens().page) == captureWidgetOn(box, Theme::tokens().page),
              QStringLiteral("两类开关画出来逐像素相同（%1）").arg(on ? QStringLiteral("开") : QStringLiteral("关")));
    }
    for (const int x : {4, 20, 36}) {
        const bool was = box->isChecked();
        const QPointF at(x, 11);
        QMouseEvent press(QEvent::MouseButtonPress, at, box->mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, at, box->mapToGlobal(at), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(box, &press);
        QApplication::sendEvent(box, &release);
        check(box->isChecked() != was, QStringLiteral("QCheckBox 开关：点 x=%1 处能切换").arg(x));
    }
}

} // namespace

int UiFoldMotionChecks(QApplication &app) {
    const bool dump = app.arguments().contains(QStringLiteral("--frames"));
    Anim::setEnabled(true);
    Theme::apply(app);  // 折叠行靠左写在应用级样式表里
    checkSwitches();
    {
        AgentSettingsPage agent;
        agent.resize(820, 560);
        agent.show();
        wait(50);
        auto *section = agent.findChild<SettingsParts::ExpandSection *>(QStringLiteral("agentAdvancedGroup"));
        checkFoldTitleLeft(QStringLiteral("API 与模型设置「高级」"), section != nullptr ? section->header() : nullptr);
    }
    {
        QMainWindow window;
        MainWindowUI ui(&window);
        window.show();
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
        QWidget *page = ui.getTabWidget()->widget(MainWindowUI::settingsTabIndex());
        auto *tabs = ui.getSettingsTabs();
        const QStringList keys = MainWindowUI::settingsCategoryKeys();
        const QList<QPair<QString, QStringList>> alwaysVisible{
            {QStringLiteral("launch"), {MainWindowUI::gameLogWindowModeComboName(), MainWindowUI::javaWarnMismatchCheckName(),
                                        QStringLiteral("clearLauncherCacheButton")}},
            {QStringLiteral("look"), {MainWindowUI::homeFavoriteCountSpinName()}},
            {QStringLiteral("download"), {MainWindowUI::warnMissingDependenciesCheckName()}},
        };
        for (const auto &[key, names] : alwaysVisible) {
            ui.showSettingsCategory(key);
            for (const QString &name : names) {
                auto *control = page->findChild<QWidget *>(name);
                check(control && control->isVisible(), QStringLiteral("%1 页常规设置 %2 直接显示").arg(key, name));
            }
        }
        check(ui.showSettingsCategory(QStringLiteral("launch"), MainWindowUI::gameLogWindowModeRowText()),
              QStringLiteral("仍可定位到游戏日志窗口"));

        for (const QString &name : {QStringLiteral("settingsGroup-about-runtime"),
                                    QStringLiteral("settingsGroup-about-people")}) {
            auto *section = page->findChild<SettingsParts::ExpandSection *>(name);
            check(section && section->body()->isHidden(), QStringLiteral("%1 默认折叠").arg(name));
        }
        for (const QSize size : {QSize(1280, 800), QSize(MainWindowPageLayout::kMainWindowMinWidth, MainWindowPageLayout::kMainWindowMinHeight)}) {
            window.resize(size);
            ui.showSettingsCategory(QStringLiteral("about"));
            auto *credits = page->findChild<SettingsParts::ExpandSection *>(QStringLiteral("settingsGroup-about-people"));
            auto *authors = page->findChild<QWidget *>(QStringLiteral("aboutAuthorCards"));
            if (credits && authors) {
                credits->setExpanded(true, false);
                wait(60);
                QRect previous;
                for (const QString &account : {QStringLiteral("mydosu"), QStringLiteral("0x7fffff"), QStringLiteral("LoserKugua"),
                                                QStringLiteral("awa108"), QStringLiteral("z0z0r4"), QStringLiteral("bangbang93")}) {
                    auto *avatar = credits->findChild<QLabel *>(QStringLiteral("aboutAvatar-") + account);
                    auto *name = credits->findChild<QLabel *>(MainWindowUI::aboutPersonLabelName(account));
                    check(avatar && avatar->isVisible() && !avatar->pixmap().isNull() &&
                              !QPixmap(QStringLiteral(":/assets/about/%1.png").arg(account)).isNull() &&
                              name && name->openExternalLinks() && name->toolTip() == MainWindowUI::aboutPersonUrl(account),
                          QStringLiteral("%1 有本地头像和 GitHub 链接").arg(account));
                    if (!avatar || !authors->isAncestorOf(avatar)) continue;
                    const QRect box(avatar->mapTo(authors, QPoint()), avatar->size());
                    check(authors->rect().contains(box) &&
                              (previous.isNull() || (box.top() == previous.top() && box.left() > previous.right())),
                          QStringLiteral("%1px：作者 %2 与其他作者同排").arg(size.width()).arg(account));
                    previous = box;
                }
                for (const auto &[account, role] : QList<QPair<QString, QString>>{
                         {QStringLiteral("bangbang93"), QStringLiteral("BMCLAPI 主要维护者")},
                         {QStringLiteral("z0z0r4"), QStringLiteral("MCIM 主要维护者")}}) {
                    auto *name = credits->findChild<QLabel *>(MainWindowUI::aboutPersonLabelName(account));
                    bool found = false;
                    if (name)
                        for (auto *label : name->parentWidget()->findChildren<QLabel *>())
                            found |= label->text() == role;
                    check(found, QStringLiteral("%1 的鸣谢标注为 %2").arg(account, role));
                }
                if (const QString shotDir = qEnvironmentVariable("WTFML_FOLD_SHOTS"); !shotDir.isEmpty()) {
                    QDir().mkpath(shotDir);
                    wait(300);  // 设置页切换动画结束后再抓实际展开内容。
                    if (auto *scroll = qobject_cast<QScrollArea *>(ui.getSettingsCategoryStack()->currentWidget()))
                        scroll->ensureWidgetVisible(credits, 0, 12);
                    wait(40);
                    window.grab().save(QDir(shotDir).filePath(QStringLiteral("about-credits-%1.png").arg(size.width())));
                }
                credits->setExpanded(false, false);
            } else {
                check(false, QStringLiteral("关于页存在作者与鸣谢和作者行"));
            }
            for (const QString &key : {QStringLiteral("launch"), QStringLiteral("look")}) {
                const int index = keys.indexOf(key);
                tabs->setCurrentIndex(index);
                wait(300);  // 换页动效
                auto *scroll = qobject_cast<QScrollArea *>(ui.getSettingsCategoryStack()->widget(index));
                auto *section = page->findChild<SettingsParts::ExpandSection *>(QStringLiteral("settingsAdvanced-%1").arg(key));
                if (scroll == nullptr || section == nullptr) {
                    check(false, QStringLiteral("%1 页有「高级」折叠").arg(key));
                    continue;
                }
                check(section->body()->isHidden(), QStringLiteral("%1 页「高级」默认折叠").arg(key));
                check(section->header()->property("wtfmlFoldCard").toBool(),
                      QStringLiteral("%1 页「高级」是卡片式折叠行（不再是一条透明正文）").arg(key));
                checkFoldCardLook(QStringLiteral("%1 页「高级」").arg(key), section->header());
                checkFoldTitleLeft(QStringLiteral("%1 页「高级」").arg(key), section->header());
                for (const bool atBottom : {false, true}) {
                    scroll->verticalScrollBar()->setValue(atBottom ? scroll->verticalScrollBar()->maximum() : 0);
                    wait(20);
                    const int beforeAtBottom = scroll->verticalScrollBar()->value();
                    if (atBottom && key == QLatin1String("look")) {
                        // 个性化页滚到底时「高级」贴在视口底边，展开后必须自动上滑露出内容。
                        const Run openRun = clickAndRecord(section->header(), section->body(), scroll, 420);
                        check(openRun.frames.last().scroll > beforeAtBottom,
                              QStringLiteral("%1×%2 设置·%3 滚到底展开：自动上滑露出展开内容")
                                  .arg(size.width()).arg(size.height()).arg(key),
                              QStringLiteral("scroll %1 -> %2").arg(beforeAtBottom).arg(openRun.frames.last().scroll));
                        clickAndRecord(section->header(), section->body(), scroll, 420);
                        scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
                        wait(20);
                    }
                    checkFold(QStringLiteral("%1×%2 设置·%3 %4")
                                  .arg(size.width())
                                  .arg(size.height())
                                  .arg(key, atBottom ? QStringLiteral("滚到底") : QStringLiteral("在顶")),
                              section->header(), section->body(), scroll, dump);
                }
            }
        }
    }
    if (const QString shotDir = qEnvironmentVariable("WTFML_FOLD_SHOTS"); !shotDir.isEmpty()) {
        // 逐帧拼图用：设置·启动，滚到底，点「高级」展开，标题行每被画出来一次就拍一张整窗（最多 8 张，间隔 ≥ 14ms）。
        QDir().mkpath(shotDir);
        QMainWindow window;
        MainWindowUI ui(&window);
        window.resize(1280, 800);
        window.show();
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
        const int index = MainWindowUI::settingsCategoryKeys().indexOf(QStringLiteral("launch"));
        ui.getSettingsTabs()->setCurrentIndex(index);
        wait(300);
        auto *scroll = qobject_cast<QScrollArea *>(ui.getSettingsCategoryStack()->widget(index));
        auto *section = window.findChild<SettingsParts::ExpandSection *>(QStringLiteral("settingsAdvanced-launch"));
        if (scroll != nullptr && section != nullptr) {
            scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
            wait(20);
            int shots = 0;
            int lastMs = -100;
            clickAndRecord(section->header(), section->body(), scroll, 220, [&](int ms) {
                if (shots >= 8 || ms - lastMs < 14) return;
                lastMs = ms;
                window.grab().save(QDir(shotDir).filePath(QStringLiteral("frame-%1.png").arg(shots++, 2, 10, QLatin1Char('0'))));
            });
        }
    }
    {
        // 主题细分颜色：放进一个滚动区，下面留足空白（展开后内容比视口高）。
        QScrollArea scroll;
        scroll.setWidgetResizable(true);
        auto *holder = new QWidget;
        auto *layout = new QVBoxLayout(holder);
        auto *editor = new ThemeAdvancedEditor(holder);
        layout->addWidget(editor);
        layout->addStretch(1);
        scroll.setWidget(holder);
        scroll.resize(640, 360);
        scroll.show();
        wait(50);
        auto *toggle = editor->findChild<QWidget *>(QStringLiteral("themeAdvancedToggle"));
        auto *body = editor->findChild<QWidget *>(QStringLiteral("themeAdvancedBody"));
        check(toggle != nullptr && body != nullptr, QStringLiteral("主题细分颜色：有折叠行和折叠体"));
        checkFoldTitleLeft(QStringLiteral("主题细分颜色"), toggle, 0);
        if (toggle != nullptr && body != nullptr) checkFold(QStringLiteral("主题细分颜色"), toggle, body, &scroll, dump);
    }
    {
        WorldSettingsPage world;
        world.resize(820, 560);
        world.show();
        wait(50);
        checkFoldCardLook(QStringLiteral("世界设置·存档文件"), world.fileToggle());
        checkFoldTitleLeft(QStringLiteral("世界设置·存档文件"), world.fileToggle());
        checkFold(QStringLiteral("世界设置·存档文件"), world.fileToggle(), world.fileBody(), nullptr, dump);
    }
    {
        InstanceSettingsDialog::GlobalValues global;
        InstanceSettingsDialog dialog(QStringLiteral("1.20.1"), QStringLiteral("1.20.1-Forge"),
                                      InstanceSettingsDialog::Override(), global, QStringList(), false);
        dialog.resize(820, 560);
        dialog.show();
        dialog.showPage(InstanceSettingsDialog::launchCategoryKey());
        wait(300);
        auto *toggle = dialog.findChild<QWidget *>(InstanceSettingsDialog::advancedToggleName());
        auto *body = dialog.findChild<QWidget *>(InstanceSettingsDialog::advancedBoxName());
        check(toggle != nullptr && body != nullptr, QStringLiteral("实例设置·启动：有折叠行和折叠体"));
        check(toggle != nullptr && toggle->property("wtfmlFoldCard").toBool(),
              QStringLiteral("实例设置·启动「高级选项」也是卡片式折叠行"));
        if (toggle != nullptr) checkFoldCardLook(QStringLiteral("实例设置·启动「高级选项」"), toggle);
        checkFoldTitleLeft(QStringLiteral("实例设置·启动「高级选项」"), toggle);
        if (toggle != nullptr) checkFoldCardHover(QStringLiteral("实例设置·启动「高级选项」"), toggle);
        if (toggle != nullptr && body != nullptr)
            checkFold(QStringLiteral("实例设置·启动·高级选项"), toggle, body, nullptr, dump);
    }

    // ---- 树展开 / 收起：行尾字不跳、深色下无白底、顺滑过渡、动效关一步到位、懒加载不卡 ----
    {
        const Theme::Spec savedSpec = Theme::current();
        Theme::setSpec(Theme::presetSpec(QStringLiteral("dark")));
        Theme::apply(app);

        // 扫描图像中是否存在 20x20 连续近白块（Qt 原生 renderTreeToPixmapForAnimation 刷 palette().base() 会在深色底上产生亮块；
        // 深色主题正文笔画很细，不会形成实心 20x20 近白块）。
        const auto hasNearWhiteBlock = [](const QImage &src) {
            const int block = 20;
            if (src.width() < block || src.height() < block) return false;
            const QImage img = (src.format() == QImage::Format_RGB32 ||
                                src.format() == QImage::Format_ARGB32 ||
                                src.format() == QImage::Format_ARGB32_Premultiplied)
                                   ? src
                                   : src.convertToFormat(QImage::Format_ARGB32);
            for (int y = 0; y + block <= img.height(); y += 6) {
                for (int x = 0; x + block <= img.width(); x += 6) {
                    int nearWhite = 0;
                    for (int dy = 0; dy < block; ++dy) {
                        const auto *line = reinterpret_cast<const QRgb *>(img.constScanLine(y + dy));
                        for (int dx = 0; dx < block; ++dx) {
                            const QRgb px = line[x + dx];
                            if (qRed(px) >= 225 && qGreen(px) >= 225 && qBlue(px) >= 225) ++nearWhite;
                        }
                    }
                    if (nearWhite * 5 >= block * block * 4) return true;
                }
            }
            return false;
        };

        const auto grabViewport = [](QWidget &win, QWidget *vp) {
            const QImage shot = win.grab().toImage();
            const qreal dpr = qMax(qreal(1.0), shot.devicePixelRatio());
            const QPoint topLeft = vp->mapTo(&win, QPoint(0, 0));
            const QRect devRect(qRound(topLeft.x() * dpr), qRound(topLeft.y() * dpr),
                                qRound(vp->width() * dpr), qRound(vp->height() * dpr));
            return shot.copy(devRect.intersected(shot.rect()));
        };

        QMainWindow win;
        MainWindowUI ui(&win);
        win.resize(1040, 640);
        win.show();
        wait(60);

        // 1) 资源详情页版本分组：有无滚动条行尾「展开 / 收起」x 不变 + 深色下展开/收起过渡无白底 + 动效关一步到位
        {
            ResourceDetailPage detail;
            ResourceDetail::Header hdr;
            hdr.title = QStringLiteral("Better MC [FABRIC]");
            detail.setHeader(hdr);
            ResourceDetail::Group g1;
            g1.title = QStringLiteral("Fabric 1.20.1");
            g1.expanded = false;
            for (int i = 0; i < 16; ++i) {
                ResourceDetail::Row r;
                r.key = QStringLiteral("v%1").arg(i);
                r.title = QStringLiteral("v%1").arg(40 - i);
                r.subText = QStringLiteral("Fabric, BMC2 1.20.1");
                r.channel = 0;
                g1.rows.append(r);
            }
            ResourceDetail::Group g2;
            g2.title = QStringLiteral("Fabric 1.21.1");
            g2.expanded = false;
            ResourceDetail::Row r2;
            r2.key = QStringLiteral("v21");
            r2.title = QStringLiteral("v1");
            r2.subText = QStringLiteral("Fabric 1.21.1");
            g2.rows.append(r2);
            detail.setGroups({g1, g2});

            Anim::setEnabled(false);
            ui.overlay()->showPage(&detail, hdr.title);
            wait(40);
            QTreeWidget *list = detail.versionList();
            QTreeWidgetItem *group0 = list != nullptr ? list->topLevelItem(0) : nullptr;
            check(list != nullptr && group0 != nullptr && Anim::hasExpansionAnimation(list) && !list->isAnimated(),
                  QStringLiteral("资源详情页版本树：已挂载自绘展开动效并关闭 Qt 原生动画"));
            if (list != nullptr && group0 != nullptr) {
                const bool idleBefore = list->verticalScrollBar()->maximum() <= list->verticalScrollBar()->minimum();
                const int xCollapsed = VersionTreeDelegate::arrowRect(list->visualItemRect(group0)).x();
                group0->setExpanded(true);
                QApplication::processEvents();
                const bool scrollableAfter = list->verticalScrollBar()->maximum() > list->verticalScrollBar()->minimum();
                const int xExpanded = VersionTreeDelegate::arrowRect(list->visualItemRect(group0)).x();
                auto *offCurtain = list->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                check(offCurtain == nullptr || !offCurtain->isVisible(),
                      QStringLiteral("资源详情页版本树：动效关时展开一步到位，不建展开幕布"));
                check(idleBefore && scrollableAfter && xCollapsed == xExpanded,
                      QStringLiteral("资源详情页版本树：收起无滚动条与展开出滚动条时，行尾「展开/收起」x 坐标严格不变"),
                      QStringLiteral("idleBefore=%1 scrollableAfter=%2 x: %3 -> %4")
                          .arg(idleBefore ? 1 : 0).arg(scrollableAfter ? 1 : 0).arg(xCollapsed).arg(xExpanded));

                // 深色主题开动效：收起 → 展开 → 收起，各采多帧验证过渡存在且无近白块。
                group0->setExpanded(false);
                QApplication::processEvents();
                Anim::setEnabled(true);
                for (const bool open : {true, false}) {
                    int curtainFrames = 0;
                    int whiteFrames = 0;
                    group0->setExpanded(open);
                    QElapsedTimer clock;
                    clock.start();
                    while (clock.elapsed() < 340) {
                        wait(14);
                        auto *curtain = list->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                        if (curtain != nullptr && curtain->isVisible()) {
                            ++curtainFrames;
                            if (hasNearWhiteBlock(grabViewport(win, list->viewport()))) ++whiteFrames;
                        } else if (clock.elapsed() > 60) {
                            break;
                        }
                    }
                    auto *afterCurtain = list->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                    const QString dir = open ? QStringLiteral("展开") : QStringLiteral("收起");
                    check(curtainFrames >= 2,
                          QStringLiteral("资源详情页版本树 %1：存在平滑过渡中间帧").arg(dir),
                          QStringLiteral("采样到 %1 帧").arg(curtainFrames));
                    check(whiteFrames == 0,
                          QStringLiteral("资源详情页版本树 %1：深色主题过渡帧内不出现大块近白底").arg(dir),
                          QStringLiteral("白块帧 %1").arg(whiteFrames));
                    check(group0->isExpanded() == open && (afterCurtain == nullptr || !afterCurtain->isVisible()),
                          QStringLiteral("资源详情页版本树 %1：终态正确且展开幕布收起").arg(dir));
                }
                Anim::setEnabled(false);
            }
            ui.overlay()->closeOverlay();
            wait(30);
        }

        // 1b) 资源详情页只剩一个版本组（#399）：组头下方没有别的行，点开也要有幕布按进度揭开，不能一步到位。
        {
            ResourceDetailPage detail;
            ResourceDetail::Header hdr;
            hdr.title = QStringLiteral("Zombie Invade 100 Days");
            detail.setHeader(hdr);
            ResourceDetail::Group g;
            g.title = QStringLiteral("Forge 1.20.1");
            g.expanded = false;
            for (int i = 0; i < 5; ++i) {
                ResourceDetail::Row r;
                r.key = QStringLiteral("s%1").arg(i);
                r.title = QStringLiteral("v%1").arg(5 - i);
                r.subText = QStringLiteral("Forge 1.20.1");
                g.rows.append(r);
            }
            detail.setGroups({g});
            Anim::setEnabled(false);
            ui.overlay()->showPage(&detail, hdr.title);
            wait(40);
            QTreeWidget *list = detail.versionList();
            QTreeWidgetItem *only = list != nullptr ? list->topLevelItem(0) : nullptr;
            if (list != nullptr && only != nullptr) {
                Anim::setEnabled(true);
                int curtainFrames = 0;
                QImage firstShot;
                QImage lastShot;
                only->setExpanded(true);
                QElapsedTimer clock;
                clock.start();
                while (clock.elapsed() < 340) {
                    wait(14);
                    auto *curtain = list->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                    if (curtain != nullptr && curtain->isVisible()) {
                        ++curtainFrames;
                        const QImage shot = grabViewport(win, list->viewport());
                        if (firstShot.isNull()) firstShot = shot;
                        lastShot = shot;
                    } else if (clock.elapsed() > 60) {
                        break;
                    }
                }
                auto *afterCurtain = list->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                check(curtainFrames >= 2 && !firstShot.isNull() && firstShot != lastShot,
                      QStringLiteral("资源详情页只有一个版本组：展开时幕布出现并按进度揭开，不一步到位"),
                      QStringLiteral("幕布帧 %1，首末帧%2").arg(curtainFrames).arg(firstShot != lastShot ? "不同" : "相同"));
                check(only->isExpanded() && (afterCurtain == nullptr || !afterCurtain->isVisible()),
                      QStringLiteral("资源详情页只有一个版本组：展开终态正确且幕布收起"));
                Anim::setEnabled(false);
            }
            ui.overlay()->closeOverlay();
            wait(30);
        }

        // 1c) #187 CurseForge 有的文件显示名以 '\n' 开头（MrCrayfish's Furniture Mod: Refurbished 1.0.25）：
        // 同一个标题带不带开头换行，画出来的标题墨迹上缘、高度都要一样（不被推低、不被裁掉下半截），且与小字分开。
        {
            ResourceDetailPage detail;
            ResourceDetail::Header hdr;
            hdr.title = QStringLiteral("MrCrayfish's Furniture Mod: Refurbished");
            detail.setHeader(hdr);
            ResourceDetail::Group g;
            g.title = QStringLiteral("Fabric 26.2");
            g.expanded = true;
            const QString name = QStringLiteral("MrCrayfish's Furniture Mod: Refurbished 1.0.25");
            for (const QString &title : {QStringLiteral("\n") + name, name}) {
                ResourceDetail::Row r;
                r.key = title;
                r.title = title;
                r.subText = QStringLiteral("Fabric, refurbished_furniture-fabric-26.2-1.0.25.jar, 更新于 4 个月前");
                g.rows.append(r);
            }
            detail.setGroups({g});
            Anim::setEnabled(false);
            ui.overlay()->showPage(&detail, hdr.title);
            wait(40);
            QTreeWidget *list = detail.versionList();
            QTreeWidgetItem *grp = list != nullptr ? list->topLevelItem(0) : nullptr;
            if (grp != nullptr && grp->childCount() == 2) {
                const QImage shot = grabViewport(win, list->viewport());
                const qreal dpr = qMax(qreal(1.0), shot.devicePixelRatio());
                // 一行里文字那一列的墨迹：逐像素行比对同一行最右边的底色，返回各段 [上, 下)。
                const auto bands = [&](const QRect &row) {
                    QList<QPair<int, int>> out;
                    int start = -1;
                    for (int y = qRound(row.top() * dpr); y < qRound((row.bottom() + 1) * dpr) && y < shot.height(); ++y) {
                        const QColor bg = shot.pixelColor(qMin(shot.width() - 1, qRound((row.right() - 20) * dpr)), y);
                        bool ink = false;
                        for (int x = qRound((row.left() + 120) * dpr); x < qRound((row.left() + 380) * dpr) && x < shot.width(); ++x) {
                            const QColor c = shot.pixelColor(x, y);
                            if (qAbs(c.lightness() - bg.lightness()) > 60) { ink = true; break; }
                        }
                        if (ink && start < 0) start = y;
                        if (!ink && start >= 0) { out.append({start, y}); start = -1; }
                    }
                    if (start >= 0) out.append({start, qRound((row.bottom() + 1) * dpr)});
                    return out;
                };
                const QRect rowA = list->visualItemRect(grp->child(0));
                const QRect rowB = list->visualItemRect(grp->child(1));
                const auto a = bands(rowA);
                const auto b = bands(rowB);
                const bool same = a.size() == 2 && b.size() == 2
                    && a.at(0).first - qRound(rowA.top() * dpr) == b.at(0).first - qRound(rowB.top() * dpr)
                    && a.at(0).second - a.at(0).first == b.at(0).second - b.at(0).first;
                check(same, "★ #187 标题以换行开头的版本行：标题完整可见、位置与高度和正常标题一致，与第二行小字分开不重叠",
                      QStringLiteral("带换行 %1 段，首段 %2–%3；正常 %4 段，首段 %5–%6")
                          .arg(a.size()).arg(a.isEmpty() ? -1 : a.at(0).first - qRound(rowA.top() * dpr))
                          .arg(a.isEmpty() ? -1 : a.at(0).second - qRound(rowA.top() * dpr))
                          .arg(b.size()).arg(b.isEmpty() ? -1 : b.at(0).first - qRound(rowB.top() * dpr))
                          .arg(b.isEmpty() ? -1 : b.at(0).second - qRound(rowB.top() * dpr)));
            } else {
                check(false, "#187 前提：版本组展开且有两行");
            }
            ui.overlay()->closeOverlay();
            wait(30);
        }

        // 2) 下载页版本树 & 资源树（含懒加载）：行尾 x 不跳 + 懒加载延迟插行不卡住
        {
            Anim::setEnabled(false);
            ui.getTabWidget()->setCurrentIndex(MainWindowUI::downloadTabIndex());
            wait(30);
            if (QTreeWidget *vtree = ui.getVersionTree()) {
                vtree->clear();
                auto *cat = new QTreeWidgetItem(vtree);
                cat->setText(0, QStringLiteral("正式版"));
                for (int i = 0; i < 20; ++i) {
                    auto *v = new QTreeWidgetItem(cat);
                    v->setText(0, QStringLiteral("1.20.%1").arg(i));
                }
                cat->setExpanded(false);
                QApplication::processEvents();
                const int xBefore = VersionTreeDelegate::arrowRect(vtree->visualItemRect(cat)).x();
                cat->setExpanded(true);
                QApplication::processEvents();
                const int xAfter = VersionTreeDelegate::arrowRect(vtree->visualItemRect(cat)).x();
                check(xBefore == xAfter,
                      QStringLiteral("下载页版本树：展开出现纵向滚动条前后，行尾「展开/收起」x 坐标不变"),
                      QStringLiteral("x: %1 -> %2").arg(xBefore).arg(xAfter));

                // 同一轮事件里批量展开 10 个组：跳过批量动画（本轮结束后无幕布），但全部组均已展开且行尾不跳；
                // 下一轮再单独切换一个组，展开/收起幕布恢复生效。
                vtree->clear();
                for (int g = 0; g < 10; ++g) {
                    auto *grp = new QTreeWidgetItem(vtree);
                    grp->setText(0, QStringLiteral("分组 %1").arg(g));
                    for (int k = 0; k < 3; ++k) {
                        auto *child = new QTreeWidgetItem(grp);
                        child->setText(0, QStringLiteral("1.%1.%2").arg(g).arg(k));
                    }
                    grp->setExpanded(false);
                }
                QApplication::processEvents();
                QTreeWidgetItem *firstGroup = vtree->topLevelItem(0);
                const int batchXBefore = VersionTreeDelegate::arrowRect(vtree->visualItemRect(firstGroup)).x();
                Anim::setEnabled(true);
                for (int g = 0; g < 10; ++g) {
                    vtree->topLevelItem(g)->setExpanded(true);
                }
                wait(30);
                auto *batchCurtain = vtree->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                int expandedCount = 0;
                for (int g = 0; g < 10; ++g) {
                    if (vtree->topLevelItem(g)->isExpanded()) ++expandedCount;
                }
                const int batchXAfter = VersionTreeDelegate::arrowRect(vtree->visualItemRect(firstGroup)).x();
                check(batchCurtain == nullptr || !batchCurtain->isVisible(),
                      QStringLiteral("下载页版本树：同一轮批量展开 10 组后幕布不可见（不逐组截屏播动画）"));
                check(expandedCount == 10 && batchXBefore == batchXAfter,
                      QStringLiteral("下载页版本树：批量展开 10 组全部生效且行尾「展开/收起」x 不变"),
                      QStringLiteral("expanded=%1 x: %2 -> %3").arg(expandedCount).arg(batchXBefore).arg(batchXAfter));

                vtree->scrollToItem(firstGroup);
                QApplication::processEvents();
                firstGroup->setExpanded(false);
                wait(14);
                auto *singleCurtain = vtree->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                const bool singleAnimated = singleCurtain != nullptr && singleCurtain->isVisible();
                wait(260);
                check(singleAnimated,
                      QStringLiteral("下载页版本树：批量展开结束后再单独收起/展开一个组，动效幕布仍正常生效"));
                Anim::setEnabled(false);
            }

            if (QTreeWidget *rtree = ui.getDownloadResourceTree(QStringLiteral("mod"))) {
                const int modRow = MainWindowUI::downloadCategoryKeys().indexOf(QStringLiteral("mod"));
                if (modRow >= 0 && ui.getDownloadCategoryList() != nullptr) {
                    ui.getDownloadCategoryList()->setCurrentRow(modRow);
                }
                wait(30);
                rtree->clear();
                auto *res = new QTreeWidgetItem(rtree);
                res->setText(0, QStringLiteral("Sodium"));
                auto *mc1 = new QTreeWidgetItem(res);
                mc1->setText(0, QStringLiteral("1.21.1"));
                auto *mc2 = new QTreeWidgetItem(res);
                mc2->setText(0, QStringLiteral("1.20.1"));
                res->setExpanded(true);
                QApplication::processEvents();

                const int xBefore = VersionTreeDelegate::arrowRect(rtree->visualItemRect(mc1)).x();
                Anim::setEnabled(true);
                // 模拟第 2 层懒加载：先以 0 子行展开、同轮插入占位行，延迟 50ms 后替换为 12 条版本行。
                mc1->setExpanded(true);
                auto *loading = new QTreeWidgetItem(mc1);
                loading->setText(0, QStringLiteral("正在获取…"));
                wait(50);
                while (mc1->childCount() > 0) delete mc1->takeChild(0);
                for (int i = 0; i < 12; ++i) {
                    auto *file = new QTreeWidgetItem(mc1);
                    file->setText(0, QStringLiteral("sodium-0.6.%1.jar").arg(i));
                }
                wait(360);
                auto *afterCurtain = rtree->viewport()->findChild<QWidget *>(QStringLiteral("wtfmlTreeExpandCurtain"));
                const int xAfter = VersionTreeDelegate::arrowRect(rtree->visualItemRect(mc1)).x();
                check(mc1->isExpanded() && mc1->childCount() == 12 &&
                          (afterCurtain == nullptr || !afterCurtain->isVisible()),
                      QStringLiteral("下载页资源树第 2 层懒加载：子行晚到不卡住，终态完整且幕布收起"));
                check(xBefore == xAfter,
                      QStringLiteral("下载页资源树：懒加载撑出纵向滚动条后，行尾「展开/收起」x 坐标不变"),
                      QStringLiteral("x: %1 -> %2").arg(xBefore).arg(xAfter));

                // #188 网络图标未到 / 已到 / 失败（换默认图标）三种状态下，标题文字的 x 相同（图标位一直留着）。
                Anim::setEnabled(false);
                QTreeWidget hitTree;  // 与下载页资源树同配置：同一个委托、资源行那一档
                hitTree.setHeaderHidden(true);
                hitTree.setRootIsDecorated(false);
                auto *hitDelegate = new VersionTreeDelegate(&hitTree, /*leafArrow=*/true, MainWindowUI::resourceTreeIconSize());
                hitDelegate->setResourceRows(true);
                hitTree.setItemDelegate(hitDelegate);
                hitTree.resize(520, 260);
                hitTree.show();
                QTreeWidget *rtree188 = &hitTree;
                QPixmap green(MainWindowUI::resourceTreeIconSize(), MainWindowUI::resourceTreeIconSize());
                green.fill(QColor(0, 200, 0));
                const qint64 longAgo = QDateTime::currentMSecsSinceEpoch() - 60000;
                for (int state = 0; state < 3; ++state) {
                    auto *hit = new QTreeWidgetItem(rtree188);
                    hit->setText(0, QStringLiteral("Fabric API"));
                    hit->setData(0, MainWindowUI::rowIconPendingRole(), state == 0);
                    if (state > 0) {
                        hit->setData(0, MainWindowUI::rowIconRole(),
                                     state == 1 ? green : VersionIcons::puzzleMark(MainWindowUI::resourceTreeIconSize(),
                                                                                   QColor(0, 0, 230)));
                        hit->setData(0, MainWindowUI::rowIconArrivedRole(), longAgo);
                    }
                }
                QApplication::processEvents();
                const QImage shot = rtree188->viewport()->grab().toImage();
                const qreal dpr = qMax(qreal(1.0), shot.devicePixelRatio());
                QList<int> textX;
                for (int i = 0; i < 3; ++i) {
                    const QRect row = rtree188->visualItemRect(rtree188->topLevelItem(i));
                    // 正文 = 与这一行底色明度差大、几乎不带颜色的像素（测试里的两种图标是高饱和的绿和蓝，占位块是浅色块）。
                    int minX = -1;
                    for (int y = qRound(row.top() * dpr); y <= qRound(row.bottom() * dpr) && y < shot.height(); ++y) {
                        const QColor bg = shot.pixelColor(shot.width() - 2, y);
                        for (int x = 0; x < shot.width() && (minX < 0 || x < minX); ++x) {
                            const QColor c = shot.pixelColor(x, y);
                            if (qAbs(c.lightness() - bg.lightness()) > 90 && c.hslSaturation() < 60) { minX = x; break; }
                        }
                    }
                    textX << minX;
                }
                check(textX.at(0) > 0 && textX.at(0) == textX.at(1) && textX.at(1) == textX.at(2),
                      "★ #188 网络图标未到 / 已到 / 失败三种状态下，资源行标题文字的 x 坐标相同",
                      QStringLiteral("未到 %1，已到 %2，失败 %3").arg(textX.at(0)).arg(textX.at(1)).arg(textX.at(2)));
                hitTree.hide();
            }
        }

        Theme::setSpec(savedSpec);
        Theme::apply(app);
        Anim::setEnabled(true);
    }
    return 0;
}
