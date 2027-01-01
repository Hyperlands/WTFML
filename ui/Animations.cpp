/**
 * @file Animations.cpp
 * @brief `Animations.hpp` 那一套的实现。规矩（不许有元素超出 / 几何一个像素都不动）写在头文件里。
 */

#include "Animations.hpp"
#include "Glass.hpp"

#include <QAbstractAnimation>
#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QAbstractScrollArea>
#include <QApplication>
#include <QCheckBox>
#include <QColor>
#include <QDebug>
#include <QEasingCurve>
#include <QElapsedTimer>
#include <QEvent>
#include <QGraphicsEffect>
#include <QImage>
#include <QKeyEvent>
#include <QLayout>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPersistentModelIndex>
#include <QPixmap>
#include <QPointer>
#include <QProgressBar>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QSharedPointer>
#include <QSettings>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTimer>
#include <QTransform>
#include <QTreeView>
#include <QVariant>
#include <QVariantAnimation>
#include <QWheelEvent>
#include <QWidget>

#include <cmath>
#include <functional>
#include <memory>

namespace {

/// 我们自己装的那个效果叫什么。别人（将来）在同一个控件上装过别的效果时，靠这个名字认出来
/// 那是"不是我们的"，然后**一个字节都不碰**。
constexpr const char kEffectName[] = "wtfmlAnimEffect";
/// 换页那块幕布叫什么（见 `PageCurtain`）。认它就是"我们自己那一块"。
constexpr const char kCurtainName[] = "wtfmlPageCurtain";
/// 树节点展开/收起自绘幕布与控制器名字。
constexpr const char kTreeExpandCurtainName[] = "wtfmlTreeExpandCurtain";
constexpr const char kTreeExpandAnimatorName[] = "wtfmlTreeExpandAnimator";
constexpr const char kTreeExpandMark[] = "wtfmlExpansionAnimated";
/// 事件过滤器装没装过的那一位（挂在 QApplication 自己身上，所以不用静态变量）。
constexpr const char kFilterMark[] = "wtfmlAnimPressFilter";
/// 滚动条那一份过滤器装没装过的那一位（同上）。
constexpr const char kScrollFilterMark[] = "wtfmlAnimScrollFilter";
/// 动画采样定时器的名字；同一控件重启动画时据此停止上一发。
constexpr const char kStepperName[] = "wtfmlAnimStepper";
/// 进度条上那一位"上一趟见到的 `maximum()`"（见 `Anim::smoothProgress()`）。
/// 记在**进度条自己身上**：这一层没有实例、也不该为进度条另立一张表（那张表还得管生灭）。
constexpr const char kProgressMaxMark[] = "wtfmlAnimProgressMax";

bool g_enabled = true;

Anim::MotionEvents &motionEvents() {
    static Anim::MotionEvents events;
    return events;
}

/**
 * 动效用的那一个 `QGraphicsEffect`：把控件**渲染好的那一张图**贴回来，贴上之前可以
 * 整体确定不透明度（淡入淡出）、整体压暗一档（按下）。
 *
 * 【为什么是"贴一张图"而不是改控件自己】
 *
 * 因为改不了：底下的颜色是样式表画的、按下的那一档也是，而"动画"要的是**每一帧都不一样**。
 * 渲染成图之后，"这一帧是什么样"就完全攥在这一层手里了，控件自己（几何、布局、样式表、
 * 调色板）**一个字节都不动** —— "不许有元素超出"于是变成结构上做不到，
 * 而不是靠分寸拿捏。
 *
 * NOTE: 这一层**只管"淡"和"压暗"**（换页那一位在 `PageCurtain` 里，包括"抬"与
 * "定住的那一张"）。
 */
class AnimEffect : public QGraphicsEffect {
public:
    explicit AnimEffect(QWidget *target = nullptr) : m_target(target) {
        // 默认 m_opacity == 1.0（按钮按下只动 m_scrim）：先关掉 QGraphicsEffect 的离屏拦截，
        // 改由事件过滤器在控件原生绘制完成后补一层圆角压暗，避免 125%/150% 分数缩放下
        // sourcePixmap 从 (0,0) 重栅格化导致文字/图标偏移 1 物理像素，也避免 QWidget::render
        // 调 drawSource() 漏绘。真正需要整块淡入/淡出（m_opacity < 1）时再开启效果。
        setEnabled(false);
        if (m_target != nullptr) {
            m_target->installEventFilter(this);
        }
    }

    qreal opacity() const { return m_opacity; }
    void setOpacity(qreal value) {
        if (qFuzzyCompare(m_opacity, value)) {
            return;
        }
        m_opacity = value;
        const bool needEffect = m_opacity < 0.999;
        if (isEnabled() != needEffect) {
            setEnabled(needEffect);
        }
        if (needEffect) {
            update();
        } else if (m_target != nullptr) {
            m_target->update();
        }
    }

    qreal scrim() const { return m_scrim; }
    void setScrim(qreal value) {
        if (qFuzzyCompare(m_scrim, value)) {
            return;
        }
        m_scrim = value;
        if (isEnabled()) {
            update();
        } else if (m_target != nullptr) {
            m_target->update();
        }
    }

    /// 这一条就是"不许有元素超出"的那一句：效果的有效范围**就是源矩形自己**
    /// （默认实现也是这么返回的，这里明写出来，免得将来有人"顺手"给它加个外扩）。
    QRectF boundingRectFor(const QRectF &sourceRect) const override { return sourceRect; }

protected:
    bool eventFilter(QObject *obj, QEvent *event) override {
        if (obj != m_target || event->type() != QEvent::Paint || isEnabled() || m_scrim <= 0.0) {
            return QGraphicsEffect::eventFilter(obj, event);
        }
        if (m_paintingScrim) {
            return false;
        }
        m_paintingScrim = true;
        QCoreApplication::sendEvent(m_target, event);
        m_paintingScrim = false;
        paintPressScrim();
        return true;
    }

    void draw(QPainter *painter) override {
        QPoint offset;
        const QPixmap source = sourcePixmap(Qt::DeviceCoordinates, &offset,
                                            QGraphicsEffect::PadToEffectiveBoundingRect);
        if (source.isNull()) {
            return;
        }

        QPixmap out = source;
        if (m_scrim > 0.0) {
            // 压暗一档：只动**已经有内容**的那些像素（SourceAtop 连 alpha 一起保住），
            // 所以圆角、透明边这些不会被刷成一块方块。
            QPainter tint(&out);
            tint.setCompositionMode(QPainter::CompositionMode_SourceAtop);
            QColor ink(0, 0, 0);
            ink.setAlphaF(qBound(0.0, m_scrim, 1.0));
            tint.fillRect(out.rect(), ink);
        }

        painter->setWorldTransform(QTransform());
        // 两把尺子必须分清楚：**画笔这一层一律逻辑像素，`source` 的像素矩形一律设备
        // 像素**。混着用的话，真帧里内容会被推到 1.5 倍的位置上。
        const qreal dpr = source.devicePixelRatio() > 0.0 ? source.devicePixelRatio() : 1.0;
        const QRectF widgetRect(offset, QSizeF(source.size()) / dpr);
        // 再上一道保险：不管上面那些数怎么算错，都画不到源矩形之外去。
        painter->setClipRect(widgetRect, Qt::IntersectClip);
        // NOTE: 底下垫底色那一层在 `PageCurtain` 里（那一层照旧垫 —— 起手那几帧是
        // 半透明的，不垫的话不透明子控件视口那一块屏幕上留的是上一帧的像素）。剩下这三发
        // （按下 / 滚动条 / 覆盖层）都是**盖在已经画好的界面**上的，不垫。
        painter->setOpacity(qBound(0.0, m_opacity, 1.0));
        painter->drawPixmap(offset, out);
    }

private:
    void paintPressScrim() {
        if (m_target == nullptr || m_scrim <= 0.0 ||
            qobject_cast<QCheckBox *>(m_target) != nullptr ||
            qobject_cast<QRadioButton *>(m_target) != nullptr ||
            m_target->objectName() == QLatin1String("titleBarLogo")) {
            return;
        }
        QPainter painter(m_target);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setPen(Qt::NoPen);
        QColor ink(0, 0, 0);
        ink.setAlphaF(qBound(0.0, m_scrim, 1.0));
        painter.setBrush(ink);
        const QString name = m_target->objectName();
        const bool flatCaption = name == QLatin1String("titleBarHud") ||
                                 name == QLatin1String("titleBarMinimize") ||
                                 name == QLatin1String("titleBarMaximize") ||
                                 name == QLatin1String("titleBarClose");
        const bool isSegment = m_target->property("wtfmlSegment").toBool();
        const bool isStdPush = qobject_cast<QPushButton *>(m_target) != nullptr && !isSegment;
        const QRectF box = isStdPush
            ? QRectF(m_target->rect()).adjusted(1.0, 1.0, -1.0, -1.0)
            : QRectF(m_target->rect());
        const QVariant customRadius = m_target->property("wtfmlRingRadius");
        const qreal radius = flatCaption
            ? 0.0
            : (customRadius.isValid()
                   ? customRadius.toReal()
                   : qMin<qreal>(10.0, qMin(box.width(), box.height()) / 2.0));
        if (radius > 0.0) {
            painter.drawRoundedRect(box, radius, radius);
        } else {
            painter.fillRect(box, ink);
        }
    }

    QPointer<QWidget> m_target;
    qreal m_opacity = 1.0;
    qreal m_scrim = 0.0;
    bool m_paintingScrim = false;
};

/// 这个控件上是不是我们的效果；是就返回它，不是（或没有）返回空。
AnimEffect *ourEffect(QWidget *widget) {
    if (widget == nullptr) {
        return nullptr;
    }
    QGraphicsEffect *current = widget->graphicsEffect();
    if (current == nullptr || current->objectName() != QLatin1String(kEffectName)) {
        return nullptr;
    }
    return static_cast<AnimEffect *>(current);
}

/// 确保这个控件上挂着的是我们的效果（已经挂着就复用）。
AnimEffect *ensureEffect(QWidget *widget) {
    if (widget == nullptr) {
        return nullptr;
    }
    if (AnimEffect *existing = ourEffect(widget)) {
        return existing;
    }
    if (widget->graphicsEffect() != nullptr) {
        // 别人装的效果：不动它，这一发就算了（宁可不动画，也不能把别人的效果顶掉）。
        return nullptr;
    }
    auto *effect = new AnimEffect(widget);
    effect->setObjectName(QLatin1String(kEffectName));
    widget->setGraphicsEffect(effect);
    QObject::connect(&motionEvents(), &Anim::MotionEvents::reduced, effect, [effect] {
        effect->setScrim(0.0);
    });
    return effect;
}

/// 动画跑完之后把效果摘掉（`setGraphicsEffect(nullptr)` 会把上一个删掉）。存在过的那一
/// 段时间里，这个控件每画一次都要先渲进一张图，摘掉之后就跟没装过一样。
void dropEffect(QWidget *widget) {
    if (AnimEffect *effect = ourEffect(widget)) {
        Q_UNUSED(effect);
        widget->setGraphicsEffect(nullptr);
    }
}

/**
 * 换页那一发用的那块**幕布**。
 *
 * 【为什么不接着用 `QGraphicsEffect`】
 *
 * 挂在控件上的效果**只重画控件自己那一层**。它身上的**子控件**（列表 / 树的视口这类
 * 不透明控件）那一块**停在起手那一帧**：页面自己画的文字每一拍都在动，而子控件里的
 * 那些行整整一发一动不动地停在起手位置和起手浓淡 —— 也就是说那一块屏幕显示的是
 * **这一发第一帧的合成结果**，跑完之后效果一摘才"啪"地对齐，看着就是瞬移。
 *
 * 换 `repaint()`（同步整块重画）、把抬的量按整块走（不分"框 / 内容"）、只淡不抬，
 * 三种都不行 —— 子控件那一块**照样定住**（只淡不抬那一版里它站的位置是对的、
 * 浓淡仍然是死的）。这一层里的病因不在我们的
 * `draw()`（那里画的每一帧都真的上屏了），在 Qt 的效果管线本身。
 *
 * 【修法：不用效果，自己盖一块普通控件】
 *
 * 幕布是一块**普通的 `QWidget`**，自己 `paintEvent` 把"起手照的那一张图"按
 * `shift` / `opacity` 画出来。普通控件走的是 Qt 平时的绘制路径（`update()` → 攒脏区 →
 * 重画），**没有效果管线那一层**，所以每一帧整块都是新的。
 *
 * 【它怎么做到"抬的是内容、框一个像素都不动"】
 *
 * 幕布的**几何就是那一块内容自己的矩形**（`liftTarget()` 算出来的），一个像素都不多 ——
 * 外框（选项卡那张卡片、列表那圈框）长在幕布**外面**，这一发从头到尾没碰过它。
 * 这也是"不许有元素超出"的结构保证：`paintEvent` 里还自己钉了一道 `setClipRect`。
 *
 * 【淡的仍然是"一张定住的图"】
 *
 * 起手照一次，之后每一帧都拿那一张 —— 理由见 `pageAppear()`：换页那一刻
 * 常是"内容还在往里灌"的时候，现照现淡的话这一发淡的每一帧都不是同一张画面。尺寸变了
 * 才重照。
 */
/// 生成与 @p target 同 DPR 的透明 ARGB32_Premultiplied 画布。
/// 当 @p originInWindow 非零时，按目标在顶层窗口里的设备坐标跨度 `[floor(dev), ceil(dev + size*dpr)]`
/// 分配画布，保证渲染时的亚像素相位与真屏绘制完全一致，避免 125%/150% 分数缩放下收尾跳 1px。
QImage blankImageFor(const QWidget *target, const QSize &size, const QPointF &phaseOffset = QPointF()) {
    if (target == nullptr || size.isEmpty()) return {};
    const qreal dpr = target->devicePixelRatioF();
    const int pixelW = qMax(1, int(std::ceil((phaseOffset.x() + size.width()) * dpr)));
    const int pixelH = qMax(1, int(std::ceil((phaseOffset.y() + size.height()) * dpr)));
    QImage image(QSize(pixelW, pixelH), QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(dpr);
    image.fill(Qt::transparent);
    return image;
}

/// 计算 @p target 左上角在顶层窗口中的亚像素相位偏移（逻辑像素，范围 `[0, 1/dpr)`）。
/// 渲染快照前 `painter.translate(phase)`、贴回窗口时画在 `-phase`，可把快照左上角钉在整设备像素上，
/// 同时让快照内每个字形与图标的设备坐标与真屏实绘完全重合。
QPointF windowPhaseOffsetOf(const QWidget *target) {
    if (target == nullptr) return QPointF();
    const qreal dpr = target->devicePixelRatioF();
    if (dpr <= 1.0) return QPointF();
    const QWidget *win = target->window();
    if (win == nullptr || win == target) return QPointF();
    const QPoint winPos = target->mapTo(win, QPoint(0, 0));
    const qreal devX = winPos.x() * dpr;
    const qreal devY = winPos.y() * dpr;
    const qreal fracX = devX - std::floor(devX);
    const qreal fracY = devY - std::floor(devY);
    return QPointF(fracX > 1e-4 ? fracX / dpr : 0.0,
                   fracY > 1e-4 ? fracY / dpr : 0.0);
}

/// 渲染 @p target 的局部区域 @p localArea 底下那层真实的底（从顶层窗口一路到它父亲，每一层
/// 只画自己那一笔，含整窗磨砂的半透明着色层与真实 alpha）。若 @p includeSelfBackground 为真
/// 且 `target->autoFillBackground()` 开启（如未走透明主题的独立控件），再补一层它自己的底色；
/// 透明树视口绝不刷 `palette().base()`，避免在磨砂/深色底上闪白。
QImage underlayRegionOf(QWidget *target, const QRect &localArea, bool includeSelfBackground = false,
                        const QPointF &phaseOffset = QPointF()) {
    if (target == nullptr || localArea.isEmpty()) return {};
    QImage plate = blankImageFor(target, localArea.size(), phaseOffset);
    if (plate.isNull()) return {};
    QList<QWidget *> chain;
    for (QWidget *w = target->parentWidget(); w != nullptr; w = w->parentWidget()) {
        chain.prepend(w);
        if (w->isWindow()) break;
    }
    QPainter painter(&plate);
    if (!phaseOffset.isNull()) painter.translate(phaseOffset);
    QWidget *top = chain.isEmpty() ? target : chain.first();
    if (top != nullptr && top->isWindow() &&
        !top->testAttribute(Qt::WA_TranslucentBackground) &&
        !top->testAttribute(Qt::WA_NoSystemBackground)) {
        painter.fillRect(QRect(QPoint(0, 0), localArea.size()), top->palette().brush(QPalette::Window));
    }
    for (QWidget *w : std::as_const(chain)) {
        const QRect area(target->mapTo(w, localArea.topLeft()), localArea.size());
        w->render(&painter, QPoint(), QRegion(area), QWidget::RenderFlags());
    }
    if (includeSelfBackground && target->autoFillBackground()) {
        painter.fillRect(QRect(QPoint(0, 0), localArea.size()),
                         target->palette().brush(target->backgroundRole()));
    }
    return plate;
}

class PageCurtain : public QWidget {
public:
    explicit PageCurtain(QWidget *parent) : QWidget(parent) {
        setObjectName(QLatin1String(kCurtainName));
        // 它只是一层"画上去的膜"：不吃鼠标、不吃键盘、不参与布局、不抢焦点。
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

    /// 摆好位置、照一张新的、露头。`target` = 要抬的那一块（`liftTarget()` 算的）。
    /// `underlay`：先把这一块**换页前后都不变的那层底**（祖先们自己画的那一笔，含整窗磨砂）
    /// 原样写回去盖住正在长出来的新页面（换页用）；false = 只画内容，底下照常透出来（浮层淡出用）。
    quint64 start(QWidget *target, bool underlay) {
        ++m_generation;
        m_target = target;
        m_underlay = underlay;
        // 有底板时每一帧都把整块像素（连 alpha）写满，不必每帧重画下面被盖住的整页。
        setAttribute(Qt::WA_OpaquePaintEvent, underlay);
        m_content = QImage();   // 这一发重新照一张
        m_plate = QImage();
        m_finalBlend = 0.0;
        m_snapshotRect = QRect();
        m_phaseOffset = QPointF();
        // 主页风景正在淡入 / 淡出（`Glass::Backdrop`）：底板里就有那一层，风景每变一拍就跟着重拍一次。
        // 挂在风景自己的信号上而不是幕布的节拍上 —— 幕布那一拍可能先走，拍到的是上一拍的风景，
        // 整块比四周慢一拍（亚克力 / 云母下没有糊风景垫着，看得出一个暗框）。内容那张照旧定住。
        QObject::disconnect(m_heroLink);
        Glass::Backdrop *backdrop = underlay ? window()->findChild<Glass::Backdrop *>() : nullptr;
        if (backdrop != nullptr)
            m_heroLink = connect(backdrop, &Glass::Backdrop::heroOpacityChanged, this, [this]() {
                if (m_target == nullptr || m_grabbing || !isVisible()) return;
                m_plate = underlayOf(m_target, m_phaseOffset);
                update();
            });
        // 摆位置和照这一张都在 ensureSnapshot() 里；照这一张**必须**在 paintEvent 外面（理由见类头上 那一段）。
        ensureSnapshot();
        show();
        raise();
        return m_generation;
    }

    // 只复用幕布控件。下次动画会重拍，保留上一页的两张快照没有用途。
    void finish() {
        QObject::disconnect(m_heroLink);
        m_target.clear();
        m_content = {};
        m_plate = {};
        hide();
    }

    void finishIfCurrent(quint64 generation) {
        // 收尾排在下一轮事件循环。连续切页时，新动画可能已经复用了同一块幕布。
        if (generation == m_generation) finish();
    }

    /// 这一帧长什么样。`shift` = 内容往下挪多少（逻辑像素），`opacity` = 整块多不透。
    void setFrame(qreal shift, qreal opacity, qreal finalBlend = 0.0) {
        m_shift = shift;
        m_opacity = opacity;
        m_finalBlend = finalBlend;
        // 收尾时让窗口先绘制真实页面，保留屏幕像素位置和底板透明度。
        setAttribute(Qt::WA_OpaquePaintEvent, m_underlay && m_finalBlend <= 0.0);
        // 目标中间挪了位置或改了尺寸（第一拍迟到、摆版还没落定的那一下）就在这儿跟过去补照：
        // 每一拍都在 paint 外面，是唯一安全的补照时机。没变时它只是一句比较，一个像素都不抓。
        ensureSnapshot();
        update();   // ★ 普通控件，这一句就是"这一帧真的会重画"的唯一出处
    }

protected:
    void paintEvent(QPaintEvent *) override {
        if (m_target == nullptr || m_grabbing || m_finalBlend >= 1.0) {
            return;
        }
        // NOTE: 幕布和它照的那一块都是 `parentWidget()` 的孩子（幕布是**兄弟**，不是祖先）
        // —— 所以这里量位置问的是 `parentWidget()`，不是 `this`（问 `this` 的话
        // Qt 会报 `QWidget::mapTo(): parent must be in parent hierarchy` 然后返回一个
        // 没人认的坐标，症状是整块幕布一个像素都不画）。
        QWidget *host = parentWidget();
        if (host == nullptr) {
            return;
        }
        const QRect inHost(m_target->mapTo(host, QPoint(0, 0)), m_target->size());
        const QRect inMe = rect();
        if (inHost.isEmpty() || inMe.isEmpty()) {
            return;
        }
        // 「淡的是一张定住的图」：快照已经由 `ensureSnapshot()` 在 paint 外面照好了。
        // 这里**绝不**抓图 —— 在这一摞栈上 `grab()` 会把正在画的这块幕布也重画一遍
        // （递归重绘）。
        QPainter painter(this);
        // `setGeometry()` 已经把幕布搬到了 inHost；QPainter 用的是幕布**自己的**坐标，
        // 这里必须从 (0, 0) 画。再用 inHost 会把目标相对父层的偏移重复加一次，幕布左上会
        // 留出一块透明区域，动画时正好透出后面的灰色窗口。
        // 「不许有元素超出」：画之前先把范围收到这一格（挪下去的那一条也不会跑出去）。
        painter.setClipRect(inMe, Qt::IntersectClip);
        // 底板用 Source 连 alpha 一起写回：整窗磨砂（亚克力 / 云母）在窗口里只是一层半透明着色，
        // 这里写回去的就是那一层，DWM 的系统背板全程照常透上来 —— 不铺任何不透明底
        // （以前铺 `QPalette::Base` + 一张按风景底画的 QPixmap，真机上换页那 250ms 整块变实心）。
        // 「抬」这一位按**逻辑像素**说；落到屏幕上再吸到**整设备像素**上
        // （150% 缩放下 1 逻辑 px = 1.5 设备 px —— 不吸的话内容每一拍都停在半像素上，
        // 文字会发虚）。
        const qreal dpr = m_content.devicePixelRatio() > 0.0 ? m_content.devicePixelRatio() : 1.0;
        const qreal shift = qRound(m_shift * dpr) / dpr;
        const qreal opacity = qBound(0.0, m_opacity, 1.0);
        const QPointF drawOrigin = QPointF(inMe.topLeft()) - m_phaseOffset;
        if (m_finalBlend > 0.0 && !m_plate.isNull()) {
            // 先合成幕布这一帧，再按剩余比例混合到窗口实绘。Source 插值会同时混合 alpha。
            QImage frame = m_plate.copy();
            {
                QPainter framePainter(&frame);
                framePainter.setOpacity(opacity);
                framePainter.drawImage(QPointF(0.0, shift), m_content);
            }
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.setOpacity(1.0 - m_finalBlend);
            painter.drawImage(drawOrigin, frame);
            return;
        }
        if (m_underlay && !m_plate.isNull()) {
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.drawImage(drawOrigin, m_plate);
            painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }
        painter.setOpacity(opacity);
        painter.drawImage(drawOrigin + QPointF(0.0, shift), m_content);
    }

private:
    /// 照那一张"起手定住"的图。**只能在 paintEvent 外面调**（在里面抓 = 抓到自己，
    /// 见类头上那一段）。
    void ensureSnapshot() {
        if (m_target == nullptr || parentWidget() == nullptr) {
            return;
        }
        // 幕布跟着目标走：开窗浮入（riseIn）是首帧一画完就起的，那时业务数据还在往里灌，
        // 目标随后会被布局挪位、改尺寸（#171：立绘幕布停在旧框里，旧底板盖住挪过去的真控件）。
        const QRect at(m_target->mapTo(parentWidget(), QPoint(0, 0)), m_target->size());
        const QPointF phase = windowPhaseOffsetOf(m_target);
        if (!m_content.isNull() && m_snapshotRect == at && m_phaseOffset == phase) {
            return;   // 已经照好了（位置、尺寸和亚像素相位都没变），一个字节都不碰。
        }
        if (at.isEmpty()) {
            return;
        }
        setGeometry(at);
        m_phaseOffset = phase;
        // NOTE: 照进 **QImage**，不用 `grab()`（QPixmap）：`Glass::Backdrop` 认"往 QPixmap 里画"
        // 为截图、按风景底画一张不透明的图（DWM 那层拍不进位图）；往 QImage 里画它走屏上那条路，
        // 只写半透明着色层 —— 照出来的就是屏上那一块真实的像素（连 alpha）。
        // 也不带 `DrawWindowBackground`：带上它 Qt 会给照的那一块补一层 `QPalette::Window`。
        // 幕布自己可能就在照的那一块里，照相时让自己一个像素都不画（`m_grabbing` 那道早退）。
        m_grabbing = true;
        QElapsedTimer captureClock;
        captureClock.start();
        m_content = blankImage(m_target, m_phaseOffset);
        {
            QPainter painter(&m_content);
            if (!m_phaseOffset.isNull()) painter.translate(m_phaseOffset);
            m_target->render(&painter, QPoint(), QRegion(m_target->rect()), QWidget::DrawChildren);
        }
        m_plate = m_underlay ? underlayOf(m_target, m_phaseOffset) : QImage();
        if (captureClock.elapsed() > 32)
            qInfo() << "[UI timing] slow page snapshot" << m_target->metaObject()->className()
                    << m_target->size() << captureClock.elapsed() << "ms";
        m_snapshotRect = at;
        m_grabbing = false;
    }

    static QImage blankImage(const QWidget *target, const QPointF &phaseOffset) {
        return blankImageFor(target, target != nullptr ? target->size() : QSize(), phaseOffset);
    }

    static QImage underlayOf(QWidget *target, const QPointF &phaseOffset) {
        return target != nullptr ? underlayRegionOf(target, target->rect(), false, phaseOffset) : QImage();
    }

    quint64 m_generation = 0;
    QPointer<QWidget> m_target;   ///< 要抬的那一块（照它、也按它的尺寸定位）。
    QImage m_content;             ///< 起手照的那一张内容（定住，不含底）。
    QImage m_plate;               ///< 它底下那层底（含整窗磨砂的着色层，连 alpha）。
    QRect m_snapshotRect;         ///< 照那一张时目标在父控件里的矩形（变了就跟过去重照）。
    QPointF m_phaseOffset;        ///< 目标在顶层窗口中的亚像素相位（对齐 125%/150% 设备像素网格）。
    bool m_underlay = false;
    qreal m_shift = 0.0;
    qreal m_opacity = 1.0;
    qreal m_finalBlend = 0.0;
    bool m_grabbing = false;      ///< 正在照那一张（照的时候自己别画）。
    QMetaObject::Connection m_heroLink;   ///< 风景淡变 → 重拍底板（见 `start()`）。
};

/// 定时器只决定采样频率，动画进度始终按真实经过的时间推进。
struct StepRun {
    QPointer<QVariantAnimation> animation;
    QElapsedTimer clock;
    qint64 manualStart = 0;
};

/// 只给测试：手动时钟（`Anim::setManualClockForTest`）。开着时步进器不自己触发，
/// 由 `Anim::advanceForTest` 推时间并逐个采样，逐帧断言不再受机器负载影响。
bool g_manualClock = false;
qint64 g_manualNow = 0;
QList<QPair<QPointer<QTimer>, std::function<void()>>> g_manualRuns;

/**
 * 跑一发进度动画，每一帧交给 `apply()` 去摆那个效果 / 那块幕布上的几个数。
 *
 * `apply` 收到的是**已经映射好的值**（`from` → `to`，走 `OutCubic`），不是 0→1。
 *
 * `owner`：这一发动画和步进器挂在谁身上（效果的拥有者那几发就是效果自己；换页那几发是
 * 那块幕布）。同一个 `owner` 上又进来一发时，上一发会被停掉。
 * `repaintTarget`：每一拍推完之后要 `update()` 的那一块（效果那几发就是挂着效果的那个
 * 控件；换页那几发是幕布自己）。
 * `finish`：跑完做的那一下（可能为空 = 不收尾）。
 *
 * `stepMs`：大于 0 时按指定周期采样真实经过时间；0 时使用 Qt 的动画时钟。
 * 两条路径都以 `ms` 为时长，界面繁忙时跳过过期帧，不延长整段动画。
 *
 * **没有 `delayMs` 这种"起手先干等一段"的参数**：换页那一发也无需干等，
 * 起手直接淡，理由见 `Animations.hpp` 里 `appearMs()` 上面那段。
 */
void runProgress(QObject *owner, QWidget *repaintTarget, qreal from, qreal to, int ms, int stepMs,
                 const std::function<void()> &finish, const std::function<void(qreal)> &apply) {
    if (owner == nullptr) {
        return;
    }
    // 同一个控件上又进来一发（连点两下、连切两页）：把上一发停掉。不停的话两个动画会
    // 交叉着写同一组数，看着像"抖"。
    const QList<QVariantAnimation *> running = owner->findChildren<QVariantAnimation *>();
    for (QVariantAnimation *old : running) {
        old->stop();
        old->deleteLater();
    }
    const QList<QTimer *> stepping = owner->findChildren<QTimer *>(QLatin1String(kStepperName));
    for (QTimer *old : stepping) {
        old->stop();
        old->deleteLater();
    }

    // 前一段排队的完成回调可能在用户关闭动效之后才启动下一段。
    if (!Anim::enabled()) {
        const QPointer<QObject> guard(owner);
        apply(to);
        if (finish && guard) QTimer::singleShot(0, guard.data(), finish);
        return;
    }
    auto *animation = new QVariantAnimation(owner);
    animation->setDuration(qMax(1, ms));
    animation->setStartValue(from);
    animation->setEndValue(to);
    animation->setEasingCurve(QEasingCurve::OutCubic);
    // 每一拍推完之后让那一块自己重画一遍。效果那几发这儿只叫得动"控件自己"那一层
    // （子控件那一块要等它自己脏了才画 —— 这正是换页那一发不能用效果的原因，见
    // `PageCurtain` 那段）；幕布是一块普通控件，这一句就是"整块都新"。
    QObject::connect(animation, &QVariantAnimation::valueChanged, owner,
                     [apply, w = QPointer<QWidget>(repaintTarget)](const QVariant &value) {
                         apply(value.toReal());
                         if (w != nullptr) {
                             w->update();
                         }
                     });

    // NOTE: 收尾那一下**不能**在 `finished` 里直接做：那一刻我们是站在动画自己的信号里，
    // 而动画是 `owner` 的孩子 —— 删父亲等于把这个正在发信号的动画也删了。
    // 挪到下一轮做。
    const auto finishLater = [owner, finish]() {
        if (!finish) {
            return;
        }
        QTimer::singleShot(0, owner, [finish]() { finish(); });
    };

    if (stepMs <= 0) {
        Anim::finishOnDisable(animation);
        if (finish) {
            QObject::connect(animation, &QVariantAnimation::finished, owner,
                             [finishLater]() { finishLater(); });
        }
        animation->start(QAbstractAnimation::DeleteWhenStopped);
        return;
    }

    // 不能按 timeout 次数计步：主线程忙时 Qt 会合并定时器事件，
    // 等够固定拍数会把短动画拖成长时间停顿。迟到的采样直接追到当前时间。
    auto state = QSharedPointer<StepRun>::create();
    state->animation = animation;
    auto *stepper = new QTimer(owner);
    stepper->setObjectName(QLatin1String(kStepperName));
    stepper->setTimerType(Qt::PreciseTimer);
    stepper->setInterval(stepMs);
    const auto tick = [state, stepper, finishLater]() {
        QVariantAnimation *animation = state->animation.data();
        if (animation == nullptr) {
            stepper->stop();
            stepper->deleteLater();
            return;
        }
        const qint64 elapsed = g_manualClock ? g_manualNow - state->manualStart : state->clock.elapsed();
        const int duration = animation->duration();
        const int current = Anim::enabled() ? int(qMin(elapsed, qint64(duration))) : duration;
        animation->setCurrentTime(current);
        // valueChanged 可重入；应用这一帧时若页面已销毁，不再访问其定时器。
        if (state->animation.isNull()) return;
        if (current < duration) return;
        stepper->stop();
        stepper->deleteLater();
        finishLater();
        animation->deleteLater();
    };
    QObject::connect(stepper, &QTimer::timeout, owner, tick);
    QObject::connect(&motionEvents(), &Anim::MotionEvents::reduced, stepper, [stepper, tick] {
        if (stepper->isActive()) tick();
    });
    state->clock.start();
    if (g_manualClock) {
        // 定时器照样起（被同一 owner 上的下一发停掉时据 isActive 作废），但间隔长到不会自己触发。
        state->manualStart = g_manualNow;
        g_manualRuns.append({QPointer<QTimer>(stepper), tick});
        stepper->start(3600 * 1000);
        return;
    }
    stepper->start();
}

/// 这个控件（或它上面几层父控件里最近的那一个）是不是一颗按钮。
QAbstractButton *buttonUnder(QWidget *widget) {
    for (QWidget *w = widget; w != nullptr; w = w->parentWidget()) {
        if (auto *button = qobject_cast<QAbstractButton *>(w)) {
            return button;
        }
    }
    return nullptr;
}

/// 按住：压暗 `pressDepthPercent()` 那么一档。
void pressDown(QAbstractButton *button) {
    AnimEffect *effect = ensureEffect(button);
    if (effect == nullptr) {
        return;
    }
    const qreal target = Anim::pressDepthPercent() / 100.0;
    if (effect->scrim() >= target - 0.001) {
        return;  // 已经暗到那儿了（按住不放的时候会重复发按下事件）
    }
    runProgress(effect, button, effect->scrim(), target, Anim::pressInMs(), /*stepMs=*/0,
                /*finish=*/nullptr, [effect](qreal value) { effect->setScrim(Anim::enabled() ? value : 0.0); });
}

/// 松手：弹回原样，然后把这层效果摘掉。
void pressUp(QAbstractButton *button) {
    AnimEffect *effect = ourEffect(button);
    if (effect == nullptr) {
        return;
    }
    runProgress(effect, button, effect->scrim(), 0.0, Anim::pressOutMs(), /*stepMs=*/0,
                [w = QPointer<QWidget>(button)]() { dropEffect(w); },
                [effect](qreal value) { effect->setScrim(value); });
}

/// 输入框内嵌的图标按钮（QLineEditIconButton：下拉箭头、清除 ×、搜索放大镜等）及显式标记
/// `wtfmlNoPressScrim` 的行尾图标钮（如密码显隐眼睛）不叠圆角压暗层，仅保留悬停反馈。
bool skipPressAnimation(const QAbstractButton *button) {
    if (button == nullptr) {
        return true;
    }
    if (button->property("wtfmlNoPressScrim").toBool()) {
        return true;
    }
    if (qobject_cast<const QLineEdit *>(button->parentWidget()) != nullptr) {
        return true;
    }
    return false;
}

/**
 * 挂在 `QApplication` 上的那个事件过滤器：谁被按下去就动谁。
 *
 * NOTE: 它**从不吞事件**（永远返回 `false`）—— 这一层只是"顺便看一眼"，按钮自己该怎么
 * 响应还怎么响应。
 */
class PressFilter : public QObject {
public:
    explicit PressFilter(QObject *parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (!Anim::enabled()) {
            return false;
        }
        const QEvent::Type type = event->type();
        const bool down = (type == QEvent::MouseButtonPress || type == QEvent::KeyPress);
        const bool up = (type == QEvent::MouseButtonRelease || type == QEvent::KeyRelease);
        if (!down && !up) {
            return false;
        }

        auto *widget = qobject_cast<QWidget *>(watched);
        if (widget == nullptr) {
            return false;
        }
        QAbstractButton *button = buttonUnder(widget);
        if (button == nullptr || !button->isEnabled() || !button->isVisible() ||
            skipPressAnimation(button)) {
            return false;
        }

        if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonRelease) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() != Qt::LeftButton) {
                return false;
            }
        } else {
            // 键盘只看空格和回车（Qt 上"按下去会画成按下"的就是这两个键）。
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->isAutoRepeat()) {
                return false;
            }
            if (key->key() != Qt::Key_Space && key->key() != Qt::Key_Return && key->key() != Qt::Key_Enter) {
                return false;
            }
        }

        if (down) {
            pressDown(button);
        } else {
            pressUp(button);
        }
        return false;
    }
};

/**
 * 挂在 `QApplication` 上的另一个事件过滤器：**滚动条一露面就淡进来**。
 *
 * 滚动条不能是瞬间蹦出来的。滚动条是按需出现的
 * （内容不够长它就不在），Qt 出现的那一下是硬切 —— 页面在淡，它"啪"地跳出来。
 *
 * NOTE: 和按下那一份一样，它**从不吞事件**（`Show` 本来也不归谁"处理"）。
 */
class ScrollBarFilter : public QObject {
public:
    explicit ScrollBarFilter(QObject *parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Show || !Anim::enabled()) {
            return false;
        }
        // NOTE: 这个过滤器会看到**每一个**控件的 `Show`（窗口一露头，里面所有子控件都会走
        // 一趟）—— 所以这一句 `qobject_cast` 就是它的全部开销，其余一律原样放行。
        auto *bar = qobject_cast<QScrollBar *>(watched);
        if (bar == nullptr) {
            return false;
        }
        Anim::scrollBarAppear(bar);
        return false;
    }
};

/**
 * 「这一块抬起来的时候，**抬的到底是哪一块**」—— `pageAppear()` 用它（整段理由见那儿）。
 *
 * 规矩一句话：**自己有那圈外框的控件，抬它里面那一块**。那圈外框是屏幕上一个**不动的**
 * 参照物（换页前后它都在原地），让它跟着往下挪，看着就是"框瞬移"；里面的内容是新上来的，
 * 往下挪再滑上去才像一次转场。
 *
 * * `QTabWidget`（顶上那四颗导航翻出来的内容区）⇒ `currentWidget()`：用户看到的那圈
 * 卡片和外框**是选项卡自己画的**，页面是它里面那一块（`ThemeBackground` 一个像素都不画）。
 * * `QAbstractScrollArea`（列表 / 树 / 滚动区 —— 它们自带那圈 `#b9b9b9` 的框）⇒ `viewport()`：
 * 框、表头、滚动条都长在视口**外面**，抬视口就正好是"内容抬、框不动"。
 * * 别的（下载页/设置页里那些光板一页、实例设置那一列页表）⇒ 就是它自己：那些块没有单独
 * 画的框，整块抬也成立。
 */
QWidget *liftTarget(QWidget *widget) {
    if (widget == nullptr) {
        return nullptr;
    }
    if (auto *tabs = qobject_cast<QTabWidget *>(widget)) {
        if (QWidget *page = tabs->currentWidget()) {
            return page;
        }
    }
    if (auto *area = qobject_cast<QAbstractScrollArea *>(widget)) {
        if (QWidget *view = area->viewport()) {
            return view;
        }
    }
    return widget;
}

/// 窗口里 `area` 那一块屏上真实的样子（连 alpha）。照进 QImage 而不是 `grab()`：
/// `Glass::Backdrop` 往 QPixmap 里画时当成截图、按不透明风景底画，屏上（亚克力 / 云母）只是一层半透明着色。
QImage compositeOf(QWidget *window, const QRect &area) {
    const qreal dpr = window->devicePixelRatioF();
    QImage image(area.size() * dpr, QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(dpr);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    if (!window->testAttribute(Qt::WA_TranslucentBackground) && !window->testAttribute(Qt::WA_NoSystemBackground))
        painter.fillRect(QRect(QPoint(0, 0), area.size()), window->palette().brush(QPalette::Window));
    window->render(&painter, QPoint(), QRegion(area), QWidget::DrawChildren);
    return image;
}

struct LayoutLayers {
    QImage base;
    QImage content;
    bool split = false;
};

/// 采集整窗布局切换所需的两层快照：
/// - `split == false`：整块拍进 `base`（兼容无局部区域的普通控件）。
/// - `split == true`：`base` 为整窗背景（含 `Glass::Backdrop` 真实 alpha）+ `contentRegion` 之外的
///   外围子控件（左导航栏、顶部标题条），原位不动；`content` 为 `contentRegion` 内的透明前景
///   （若顶部有全屏覆盖层且 `wtfmlUsesBackdropBase == true`，跳过其底下被遮住的选项卡且不重复画底）。
LayoutLayers captureLayoutLayers(QWidget *surface, const QRect &contentRegion, bool splitRegion) {
    LayoutLayers out;
    out.split = splitRegion;
    if (surface == nullptr || surface->size().isEmpty()) return out;
    if (!splitRegion) {
        QWidget *window = surface->window();
        out.base = compositeOf(window, QRect(surface->mapTo(window, QPoint(0, 0)), surface->size()));
        return out;
    }

    out.base = underlayRegionOf(surface, surface->rect(), false);
    if (!out.base.isNull()) {
        QPainter basePainter(&out.base);
        // `surface` 自身那一笔（例如 `Glass::Backdrop` 的整窗磨砂 / 风景层）。
        surface->render(&basePainter, QPoint(), QRegion(surface->rect()), QWidget::RenderFlags());
        for (QObject *obj : surface->children()) {
            auto *child = qobject_cast<QWidget *>(obj);
            if (child == nullptr || !child->isVisible() || child->isWindow()) continue;
            if (child->objectName() == QLatin1String("wtfmlLayoutCurtain")) continue;
            if (!child->geometry().isEmpty() && contentRegion.contains(child->geometry())) continue;
            child->render(&basePainter, child->geometry().topLeft(), QRegion(), QWidget::DrawChildren);
        }
    }

    out.content = blankImageFor(surface, contentRegion.size());
    if (!out.content.isNull()) {
        QList<QWidget *> regionChildren;
        int topBackdropCover = -1;
        for (QObject *obj : surface->children()) {
            auto *child = qobject_cast<QWidget *>(obj);
            if (child == nullptr || !child->isVisible() || child->isWindow()) continue;
            if (child->objectName() == QLatin1String("wtfmlLayoutCurtain")) continue;
            if (child->geometry().isEmpty() || !contentRegion.contains(child->geometry())) continue;
            if (child->property("wtfmlUsesBackdropBase").toBool()) {
                topBackdropCover = int(regionChildren.size());
            }
            regionChildren.append(child);
        }
        QPainter contentPainter(&out.content);
        const int start = topBackdropCover >= 0 ? topBackdropCover : 0;
        for (int i = start; i < regionChildren.size(); ++i) {
            QWidget *child = regionChildren.at(i);
            if (child->property("wtfmlUsesBackdropBase").toBool()) {
                for (QObject *gcObj : child->children()) {
                    auto *gc = qobject_cast<QWidget *>(gcObj);
                    if (gc == nullptr || !gc->isVisible() || gc->isWindow()) continue;
                    const QPoint offset = gc->mapTo(surface, QPoint(0, 0)) - contentRegion.topLeft();
                    gc->render(&contentPainter, offset, QRegion(), QWidget::DrawChildren);
                }
            } else {
                const QPoint offset = child->geometry().topLeft() - contentRegion.topLeft();
                child->render(&contentPainter, offset, QRegion(), QWidget::DrawChildren);
            }
        }
    }
    return out;
}

// 布局切换只绘制两个稳定状态，避免在每帧重排列表或缩放文字。
// 当 `contentRegion` 是 `surface` 的真子区时，幕布铺满整个 `surface`：底板与外围导航/顶条
// 全窗原位同步插值（零直边、按钮零位移），只有 `contentRegion` 内的前景做微抬淡入淡出。
class LayoutCurtain : public QWidget {
public:
    LayoutCurtain(QWidget *surface, const QRect &contentRegion, const LayoutLayers &before,
                  bool expanding)
        : QWidget(surface), m_before(before), m_contentRegion(contentRegion), m_expanding(expanding) {
        setObjectName(QStringLiteral("wtfmlLayoutCurtain"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setFocusPolicy(Qt::NoFocus);
        setGeometry(surface->rect());
        surface->installEventFilter(this);
    }
    void frame(qreal progress) { m_progress = progress; update(); }
    void captureDestination(const std::function<LayoutLayers()> &capture) {
        // 保持幕布可见，仅在离屏抓图时跳过自身，避免抓进旧快照。
        m_capturing = true;
        // 不透明控件会让 QWidget::render() 连它底下那块一起扣掉：抓图这一下先摘掉，否则终点是空的。
        setAttribute(Qt::WA_OpaquePaintEvent, false);
        m_after = capture();
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        m_capturing = false;
    }
    /// 连点折返时导出当前视觉帧对应的两层快照，作为下一段动画的起点。
    LayoutLayers currentLayers() const {
        if (m_after.base.isNull() || m_progress <= 0.0) return m_before;
        if (m_progress >= 1.0) return m_after;
        LayoutLayers out;
        out.split = m_before.split;
        out.base = m_before.base;
        if (!out.base.isNull()) {
            QPainter p(&out.base);
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.setOpacity(m_progress);
            p.drawImage(0, 0, m_after.base);
        }
        if (m_before.split) {
            out.content = blankImageFor(this, m_contentRegion.size());
            if (!out.content.isNull()) {
                QPainter p(&out.content);
                p.setCompositionMode(QPainter::CompositionMode_SourceOver);
                if (!m_before.content.isNull()) {
                    p.setOpacity(1.0 - m_progress);
                    p.drawImage(0, 0, m_before.content);
                }
                if (!m_after.content.isNull()) {
                    p.setOpacity(m_progress);
                    p.drawImage(0, 0, m_after.content);
                }
            }
        }
        return out;
    }

protected:
    bool eventFilter(QObject *, QEvent *event) override {
        if (event->type() == QEvent::Hide || event->type() == QEvent::Resize) {
            hide();
            for (auto *timer : findChildren<QTimer *>()) timer->stop();
            for (auto *animation : findChildren<QVariantAnimation *>()) animation->stop();
            deleteLater();
        }
        return false;
    }
    void paintEvent(QPaintEvent *) override {
        if (m_capturing) return;
        QPainter painter(this);
        painter.setClipRect(rect());
        if (!m_before.split) {
            // 非分区模式：两张都连 alpha 照，Source 写回再按进度插值过去。
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.drawImage(0, 0, m_before.base);
            if (!m_after.base.isNull() && m_progress > 0.0) {
                painter.setOpacity(m_progress);
                const qreal dpr = qMax(qreal(1), m_after.base.devicePixelRatio());
                const qreal shift = qRound((m_expanding ? 1 : -1) * Anim::pageRiseDistance() *
                                           (1.0 - m_progress) * dpr) / dpr;
                painter.drawImage(QPointF(0.0, shift), m_after.base);
            }
            return;
        }
        // 分区模式：
        // 1) 整窗底板 + 顶条 + 左导航栏：以同一个 m_progress 原位线性插值（含 alpha），
        //    确保内容区边界内外背景亮度连续无直边，且导航栏与标题栏按钮不位移。
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.drawImage(0, 0, m_before.base);
        if (!m_after.base.isNull() && m_progress > 0.0) {
            painter.setOpacity(m_progress);
            painter.drawImage(0, 0, m_after.base);
        }
        // 2) 内容区透明前景：只在 contentRegion 内交叉淡化 + 微抬，绝不波及外围或错位背景。
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        painter.setClipRect(m_contentRegion, Qt::IntersectClip);
        const qreal outOpacity = qBound(0.0, 1.0 - m_progress, 1.0);
        if (!m_before.content.isNull() && outOpacity > 0.0) {
            painter.setOpacity(outOpacity);
            painter.drawImage(m_contentRegion.topLeft(), m_before.content);
        }
        if (!m_after.content.isNull() && m_progress > 0.0) {
            painter.setOpacity(qBound(0.0, m_progress, 1.0));
            const qreal dpr = qMax(qreal(1), m_after.content.devicePixelRatio());
            const qreal shift = qRound((m_expanding ? 1 : -1) * Anim::pageRiseDistance() *
                                       (1.0 - m_progress) * dpr) / dpr;
            painter.drawImage(QPointF(m_contentRegion.topLeft()) + QPointF(0.0, shift), m_after.content);
        }
    }

private:
    LayoutLayers m_before, m_after;
    QRect m_contentRegion;
    bool m_expanding;
    bool m_capturing = false;
    qreal m_progress = 0;
};

// ---------------------------------------------------------------------------
// 树节点自绘展开 / 收起动效（替代会刷 palette().base() 露白底的 QTreeView::setAnimated）
// ---------------------------------------------------------------------------

bool isDescendantOf(const QModelIndex &candidate, const QModelIndex &ancestor) {
    for (QModelIndex p = candidate.parent(); p.isValid(); p = p.parent()) {
        if (p == ancestor) return true;
    }
    return false;
}

int visibleDescendantSpan(const QTreeView *view, const QModelIndex &parent, int maxSpan) {
    if (view == nullptr || !parent.isValid() || maxSpan <= 0) return 0;
    const QRect parentRect = view->visualRect(parent);
    if (parentRect.isEmpty()) return 0;
    const int anchorY = parentRect.bottom() + 1;
    int bottom = anchorY;
    QModelIndex cur = view->indexBelow(parent);
    while (cur.isValid() && isDescendantOf(cur, parent)) {
        const QRect r = view->visualRect(cur);
        if (!r.isEmpty()) bottom = qMax(bottom, r.bottom() + 1);
        if (bottom - anchorY >= maxSpan) return maxSpan;
        cur = view->indexBelow(cur);
    }
    return qBound(0, bottom - anchorY, maxSpan);
}

/// 仅把 `view->viewport()` 中 `area` 内的树行画进透明底 QImage，绝不刷 `palette().base()`。
QImage captureTreeRows(QTreeView *view, const QRect &area) {
    if (view == nullptr || view->viewport() == nullptr || area.isEmpty()) return {};
    QWidget *vp = view->viewport();
    const QRect clipped = area.intersected(vp->rect());
    if (clipped.isEmpty()) return {};
    QImage out = blankImageFor(vp, clipped.size());
    if (out.isNull()) return {};
    const bool hadAutoFill = vp->autoFillBackground();
    if (hadAutoFill) vp->setAutoFillBackground(false);
    {
        QPainter p(&out);
        vp->render(&p, QPoint(), QRegion(clipped), QWidget::DrawChildren);
    }
    if (hadAutoFill) vp->setAutoFillBackground(true);
    return out;
}

class TreeExpandCurtain : public QWidget {
public:
    explicit TreeExpandCurtain(QWidget *viewport) : QWidget(viewport) {
        setObjectName(QLatin1String(kTreeExpandCurtainName));
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setFocusPolicy(Qt::NoFocus);
        hide();
    }

    void setCapturing(bool on) {
        m_capturing = on;
        // 不透明控件会让 QWidget::render(DrawChildren) 把它底下那块树行扣掉：截图期间摘掉，
        // 否则展开时子行截成空图，幕布揭开的是空白、收尾才一下子冒出来（#399）。
        setAttribute(Qt::WA_OpaquePaintEvent, !on);
    }
    bool isSettling() const { return m_settling; }
    void setSettling(bool on) { m_settling = on; }

    void prepareDrawer(const QRect &geom, const QImage &plate, const QImage &children,
                       const QImage &below, int fromReveal, int toReveal) {
        m_crossfade = false;
        m_plate = plate;
        m_children = children;
        m_below = below;
        m_fromReveal = fromReveal;
        m_toReveal = toReveal;
        m_progress = 0.0;
        setGeometry(geom);
        show();
        raise();
        update();
    }

    void prepareCrossfade(const QRect &geom, const QImage &plate, const QImage &before,
                          const QImage &after) {
        m_crossfade = true;
        m_plate = plate;
        m_children = before;
        m_below = after;
        m_fromReveal = 0;
        m_toReveal = 0;
        m_progress = 0.0;
        setGeometry(geom);
        show();
        raise();
        update();
    }

    void setProgress(qreal progress) {
        if (!Anim::enabled()) {
            stopAndHide();
            return;
        }
        m_progress = qBound(0.0, progress, 1.0);
        update();
    }

    void stopAndHide() {
        for (auto *anim : findChildren<QVariantAnimation *>()) {
            anim->stop();
            anim->deleteLater();
        }
        for (auto *timer : findChildren<QTimer *>()) {
            timer->stop();
            timer->deleteLater();
        }
        m_settling = false;
        m_plate = {};
        m_children = {};
        m_below = {};
        hide();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        if (m_capturing) return;
        QPainter painter(this);
        painter.setClipRect(rect());
        if (!m_plate.isNull()) {
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            painter.drawImage(0, 0, m_plate);
        }
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        if (m_crossfade) {
            if (!m_children.isNull() && m_progress < 1.0) {
                painter.setOpacity(1.0 - m_progress);
                painter.drawImage(0, 0, m_children);
            }
            if (!m_below.isNull() && m_progress > 0.0) {
                painter.setOpacity(m_progress);
                painter.drawImage(0, 0, m_below);
            }
            return;
        }

        const qreal dpr = qMax(qreal(1.0), devicePixelRatioF());
        const qreal rawReveal = m_fromReveal + (m_toReveal - m_fromReveal) * m_progress;
        const qreal reveal = qBound(0.0, qRound(rawReveal * dpr) / dpr, qreal(height()));
        const bool expanding = m_toReveal >= m_fromReveal;
        const qreal span = qAbs(qreal(m_toReveal - m_fromReveal));
        const qreal maxSlide = qMin(qreal(8.0), span * 0.12);

        if (reveal > 0.0 && !m_children.isNull()) {
            painter.save();
            painter.setClipRect(QRectF(0.0, 0.0, width(), reveal));
            const qreal alpha = expanding ? (m_fromReveal > 0 ? 1.0 : (0.25 + 0.75 * m_progress))
                                          : qBound(0.0, 1.0 - m_progress * 0.85, 1.0);
            const qreal rawSlide = expanding ? (-maxSlide * (1.0 - m_progress))
                                             : (-maxSlide * m_progress);
            const qreal slide = m_fromReveal > 0 && expanding ? 0.0 : (qRound(rawSlide * dpr) / dpr);
            painter.setOpacity(alpha);
            painter.drawImage(QPointF(0.0, slide), m_children);
            painter.restore();
        }
        if (reveal < height() && !m_below.isNull()) {
            painter.save();
            painter.setClipRect(QRectF(0.0, reveal, width(), height() - reveal));
            painter.drawImage(QPointF(0.0, reveal), m_below);
            painter.restore();
        }
    }

private:
    QImage m_plate;
    QImage m_children;
    QImage m_below;
    int m_fromReveal = 0;
    int m_toReveal = 0;
    qreal m_progress = 0.0;
    bool m_crossfade = false;
    bool m_capturing = false;
    bool m_settling = false;
};

class TreeExpansionAnimator : public QObject {
public:
    explicit TreeExpansionAnimator(QTreeView *view) : QObject(view), m_view(view) {
        setObjectName(QLatin1String(kTreeExpandAnimatorName));
        view->setProperty(kTreeExpandMark, true);
        // 彻底关闭 Qt 原生展开动画：Qt 6.10 的 QTreeViewPrivate::renderTreeToPixmapForAnimation
        // 会用 palette().base() 刷底，在透明磨砂树上闪白底，且时长/曲线不可定制、会吞点击。
        view->setAnimated(false);

        connect(view, &QTreeView::expanded, this, [this](const QModelIndex &index) { onExpanded(index); });
        connect(view, &QTreeView::collapsed, this, [this](const QModelIndex &index) { onCollapsed(index); });
        if (QScrollBar *bar = view->verticalScrollBar()) {
            connect(bar, &QScrollBar::valueChanged, this, [this](int) {
                if (!m_probing && m_curtain != nullptr && m_curtain->isVisible() && !m_curtain->isSettling()) {
                    cancelActive();
                }
            });
        }
        if (QWidget *vp = view->viewport()) {
            vp->installEventFilter(this);
        }
        wireModel();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (m_view != nullptr && watched == m_view->viewport()) {
            if (event->type() == QEvent::Hide) {
                cancelActive();
            } else if (event->type() == QEvent::Resize) {
                if (m_curtain != nullptr && m_curtain->isVisible() && !m_curtain->isSettling()) {
                    cancelActive();
                }
            }
        }
        return false;
    }

private:
    void wireModel() {
        if (m_view == nullptr) return;
        QAbstractItemModel *model = m_view->model();
        if (model == m_model) return;
        for (const auto &conn : std::as_const(m_modelConns)) QObject::disconnect(conn);
        m_modelConns.clear();
        m_model = model;
        if (model == nullptr) return;

        m_modelConns << connect(model, &QAbstractItemModel::modelReset, this, [this] {
            if (!m_probing) cancelActive();
        });
        m_modelConns << connect(model, &QAbstractItemModel::layoutChanged, this,
                                [this](const QList<QPersistentModelIndex> &, QAbstractItemModel::LayoutChangeHint) {
                                    if (!m_probing) cancelActive();
                                });
        const auto onRowsMutating = [this](const QModelIndex &parent, int, int) {
            handleLazyMutation(parent);
        };
        m_modelConns << connect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this, onRowsMutating);
        m_modelConns << connect(model, &QAbstractItemModel::rowsAboutToBeInserted, this, onRowsMutating);
    }

    TreeExpandCurtain *ensureCurtain() {
        if (m_view == nullptr || m_view->viewport() == nullptr) return nullptr;
        if (m_curtain == nullptr) {
            m_curtain = new TreeExpandCurtain(m_view->viewport());
        }
        return m_curtain;
    }

    auto finishFor(quint64 generation) {
        // 和换页相同，上一轮的延迟收尾不能清掉下一轮的快照。
        return [self = QPointer<TreeExpansionAnimator>(this), generation] {
            if (self && self->m_generation == generation && self->m_curtain) self->m_curtain->stopAndHide();
        };
    }

    void cancelActive() {
        ++m_generation;
        m_lazyPending = false;
        m_lazyParent = QPersistentModelIndex();
        m_lazyBeforeBelow = QImage();
        if (m_curtain != nullptr) m_curtain->stopAndHide();
    }

    bool canAnimateNow() const {
        return !m_probing && Anim::enabled() && m_view != nullptr && m_view->isVisible() &&
               m_view->updatesEnabled() && m_view->viewport() != nullptr &&
               !m_view->viewport()->size().isEmpty();
    }

    /// 同一轮事件里第二次收到 expanded / collapsed 时判定为程序批量操作：
    /// 立刻取消上一发并跳过本轮剩余切换，不探、不截图，等 `singleShot(0)` 复位标记。
    bool beginToggleTurn() {
        if (m_batchSuppress) return false;
        if (m_seenToggleInTurn) {
            m_batchSuppress = true;
            cancelActive();
            return false;
        }
        m_seenToggleInTurn = true;
        QTimer::singleShot(0, this, [this] {
            m_seenToggleInTurn = false;
            m_batchSuppress = false;
        });
        return true;
    }

    /// 懒加载续展：已展开节点（如资源树第 2 层）的占位行被替换为真实版本行时，
    /// 合并同一事件轮里的删/插，从旧子行高度平滑揭开到新子行高度。
    void handleLazyMutation(const QModelIndex &parent) {
        if (m_batchSuppress || !canAnimateNow() || !parent.isValid() || !m_view->isExpanded(parent)) return;
        if (m_curtain != nullptr && m_curtain->isVisible()) {
            // 正在为同一父节点结算展开（同轮刚插入占位行）时，让展开结算自己吸收。
            if (m_curtain->isSettling()) return;
            cancelActive();
        }
        if (m_lazyPending) return;
        QWidget *vp = m_view->viewport();
        const QRect parentRect = m_view->visualRect(parent);
        if (parentRect.isEmpty() || parentRect.bottom() < 0 || parentRect.top() >= vp->height()) return;
        const int anchorY = parentRect.bottom() + 1;
        const int remH = vp->height() - anchorY;
        if (remH <= 0) return;

        const int oldSpan = visibleDescendantSpan(m_view, parent, remH);
        const QRect belowRect(0, anchorY + oldSpan, vp->width(), qMax(0, remH - oldSpan));
        m_lazyPending = true;
        m_lazyParent = QPersistentModelIndex(parent);
        m_lazyAnchorY = anchorY;
        m_lazyOldSpan = oldSpan;
        m_lazyBeforeBelow = belowRect.isEmpty() ? QImage() : captureTreeRows(m_view, belowRect);
        const quint64 gen = ++m_generation;

        QTimer::singleShot(0, this, [this, gen] {
            if (gen != m_generation || !m_lazyPending) return;
            m_lazyPending = false;
            const QModelIndex idx = m_lazyParent;
            const int savedAnchorY = m_lazyAnchorY;
            const int savedOldSpan = m_lazyOldSpan;
            const QImage below = m_lazyBeforeBelow;
            m_lazyParent = QPersistentModelIndex();
            m_lazyBeforeBelow = QImage();
            if (!canAnimateNow() || !idx.isValid() || !m_view->isExpanded(idx)) return;
            QWidget *nowVp = m_view->viewport();
            const QRect nowRect = m_view->visualRect(idx);
            if (nowRect.isEmpty() || nowRect.bottom() + 1 != savedAnchorY) return;
            const int nowRemH = nowVp->height() - savedAnchorY;
            if (nowRemH <= 0) return;
            const int newSpan = visibleDescendantSpan(m_view, idx, nowRemH);
            if (newSpan <= savedOldSpan) return;

            TreeExpandCurtain *curtain = ensureCurtain();
            if (curtain == nullptr) return;
            const QRect curtainRect(0, savedAnchorY, nowVp->width(), nowRemH);
            const QImage plate = underlayRegionOf(nowVp, curtainRect, true);
            const QImage children = captureTreeRows(m_view, QRect(0, savedAnchorY, nowVp->width(), newSpan));
            curtain->setSettling(false);
            curtain->prepareDrawer(curtainRect, plate, children, below, savedOldSpan, newSpan);
            runProgress(curtain, curtain, 0.0, 1.0, Anim::expandMs(), 0, finishFor(gen),
                        [c = QPointer<TreeExpandCurtain>(curtain)](qreal t) {
                            if (c != nullptr) c->setProgress(t);
                        });
        });
    }

    void onExpanded(const QModelIndex &index) {
        wireModel();
        if (!canAnimateNow() || !index.isValid()) return;
        if (!beginToggleTurn()) return;
        cancelActive();

        QWidget *vp = m_view->viewport();
        const QRect expandedRect = m_view->visualRect(index);
        if (expandedRect.isEmpty() || expandedRect.bottom() < 0 || expandedRect.top() >= vp->height()) return;
        const int anchorY = expandedRect.bottom() + 1;
        const int remH = vp->height() - anchorY;
        if (remH <= 0) return;

        // 同步临时收起一次以拍下「展开前紧贴组头下方的行」（不经过事件循环，屏幕上不闪烁）。
        m_probing = true;
        QScrollBar *bar = m_view->verticalScrollBar();
        const int savedScroll = bar != nullptr ? bar->value() : 0;
        QImage beforeBelow;
        {
            const QSignalBlocker viewBlock(m_view);
            const QSignalBlocker barBlock(bar);
            m_view->setExpanded(index, false);
            if (bar != nullptr) bar->setValue(savedScroll);
            beforeBelow = captureTreeRows(m_view, QRect(0, anchorY, vp->width(), remH));
            m_view->setExpanded(index, true);
            if (bar != nullptr) bar->setValue(savedScroll);
        }
        m_probing = false;

        TreeExpandCurtain *curtain = ensureCurtain();
        if (curtain == nullptr) return;
        const QRect initRect(0, anchorY, vp->width(), remH);
        curtain->setSettling(true);
        curtain->prepareDrawer(initRect, underlayRegionOf(vp, initRect, true), QImage(), beforeBelow, 0, 0);

        const QPersistentModelIndex persist(index);
        const quint64 gen = ++m_generation;
        // 延迟到本轮事件末尾，让同轮的 `itemExpanded` 槽（如 `fitLoaderTreeHeight`、懒加载插入占位行）先完成。
        QTimer::singleShot(0, this, [this, persist, anchorY, beforeBelow, gen] {
            if (gen != m_generation || m_curtain == nullptr) return;
            if (!canAnimateNow() || !persist.isValid() || !m_view->isExpanded(persist)) {
                m_curtain->stopAndHide();
                return;
            }
            QWidget *nowVp = m_view->viewport();
            const QRect nowRect = m_view->visualRect(persist);
            const int nowAnchorY = nowRect.bottom() + 1;
            const int nowRemH = nowVp->height() - nowAnchorY;
            if (nowRect.isEmpty() || nowAnchorY != anchorY || nowRemH <= 0) {
                m_curtain->stopAndHide();
                return;
            }
            const int delta = visibleDescendantSpan(m_view, persist, nowRemH);
            if (delta <= 0) {
                m_curtain->stopAndHide();
                return;
            }
            m_curtain->setCapturing(true);
            const QRect curtainRect(0, nowAnchorY, nowVp->width(), nowRemH);
            const QImage plate = underlayRegionOf(nowVp, curtainRect, true);
            const QImage children = captureTreeRows(m_view, QRect(0, nowAnchorY, nowVp->width(), delta));
            m_curtain->setCapturing(false);
            m_curtain->setSettling(false);
            m_curtain->prepareDrawer(curtainRect, plate, children, beforeBelow, 0, delta);
            runProgress(m_curtain, m_curtain, 0.0, 1.0, Anim::expandMs(), 0, finishFor(gen),
                        [c = QPointer<TreeExpandCurtain>(m_curtain)](qreal t) {
                            if (c != nullptr) c->setProgress(t);
                        });
        });
    }

    void onCollapsed(const QModelIndex &index) {
        wireModel();
        if (!canAnimateNow() || !index.isValid()) return;
        if (!beginToggleTurn()) return;
        cancelActive();

        QWidget *vp = m_view->viewport();
        const QRect afterRect = m_view->visualRect(index);
        if (afterRect.isEmpty() || afterRect.bottom() < 0 || afterRect.top() >= vp->height()) return;
        const int anchorY = afterRect.bottom() + 1;
        const int remH = vp->height() - anchorY;

        QScrollBar *bar = m_view->verticalScrollBar();
        const int afterScroll = bar != nullptr ? bar->value() : 0;
        const QImage afterBelow = remH > 0 ? captureTreeRows(m_view, QRect(0, anchorY, vp->width(), remH)) : QImage();
        const QImage afterFull = captureTreeRows(m_view, vp->rect());

        m_probing = true;
        QRect beforeRect;
        int delta = 0;
        QImage children;
        QImage beforeFull;
        {
            const QSignalBlocker viewBlock(m_view);
            const QSignalBlocker barBlock(bar);
            m_view->setExpanded(index, true);
            if (bar != nullptr) bar->setValue(afterScroll);
            beforeRect = m_view->visualRect(index);
            if (beforeRect == afterRect && remH > 0) {
                delta = visibleDescendantSpan(m_view, index, remH);
                if (delta > 0) children = captureTreeRows(m_view, QRect(0, anchorY, vp->width(), delta));
            } else {
                beforeFull = captureTreeRows(m_view, vp->rect());
            }
            m_view->setExpanded(index, false);
            if (bar != nullptr) bar->setValue(afterScroll);
        }
        m_probing = false;

        const bool crossfade = (beforeRect != afterRect);
        if (!crossfade && (delta <= 0 || remH <= 0)) return;

        TreeExpandCurtain *curtain = ensureCurtain();
        if (curtain == nullptr) return;
        curtain->setSettling(true);
        if (crossfade) {
            curtain->prepareCrossfade(vp->rect(), underlayRegionOf(vp, vp->rect(), true), beforeFull, afterFull);
        } else {
            const QRect initRect(0, anchorY, vp->width(), remH);
            curtain->prepareDrawer(initRect, underlayRegionOf(vp, initRect, true), children, afterBelow, delta, 0);
        }

        const QPersistentModelIndex persist(index);
        const quint64 gen = ++m_generation;
        QTimer::singleShot(0, this, [this, persist, anchorY, crossfade, delta, children, beforeFull, gen] {
            if (gen != m_generation || m_curtain == nullptr) return;
            if (!canAnimateNow() || !persist.isValid() || m_view->isExpanded(persist)) {
                m_curtain->stopAndHide();
                return;
            }
            QWidget *nowVp = m_view->viewport();
            m_curtain->setCapturing(true);
            if (crossfade) {
                const QRect full = nowVp->rect();
                const QImage plate = underlayRegionOf(nowVp, full, true);
                const QImage nowFull = captureTreeRows(m_view, full);
                m_curtain->setCapturing(false);
                m_curtain->setSettling(false);
                m_curtain->prepareCrossfade(full, plate, beforeFull, nowFull);
            } else {
                const QRect nowRect = m_view->visualRect(persist);
                const int nowAnchorY = nowRect.bottom() + 1;
                const int nowRemH = nowVp->height() - nowAnchorY;
                if (nowRect.isEmpty() || nowAnchorY != anchorY || nowRemH <= 0) {
                    m_curtain->setCapturing(false);
                    m_curtain->stopAndHide();
                    return;
                }
                const int clampedDelta = qMin(delta, nowRemH);
                const QRect curtainRect(0, nowAnchorY, nowVp->width(), nowRemH);
                const QImage plate = underlayRegionOf(nowVp, curtainRect, true);
                const QImage nowBelow = captureTreeRows(m_view, curtainRect);
                m_curtain->setCapturing(false);
                m_curtain->setSettling(false);
                m_curtain->prepareDrawer(curtainRect, plate, children, nowBelow, clampedDelta, 0);
            }
            runProgress(m_curtain, m_curtain, 0.0, 1.0, Anim::collapseMs(), 0, finishFor(gen),
                        [c = QPointer<TreeExpandCurtain>(m_curtain)](qreal t) {
                            if (c != nullptr) c->setProgress(t);
                        });
        });
    }

    QPointer<QTreeView> m_view;
    QPointer<QAbstractItemModel> m_model;
    QList<QMetaObject::Connection> m_modelConns;
    QPointer<TreeExpandCurtain> m_curtain;
    bool m_probing = false;
    bool m_seenToggleInTurn = false;
    bool m_batchSuppress = false;
    bool m_lazyPending = false;
    QPersistentModelIndex m_lazyParent;
    int m_lazyAnchorY = 0;
    int m_lazyOldSpan = 0;
    QImage m_lazyBeforeBelow;
    quint64 m_generation = 0;
};

}  // namespace

namespace Anim {

bool enabled() { return g_enabled; }

void setEnabled(bool on) {
    if (g_enabled == on) return;
    g_enabled = on;
    if (!on) emit motionEvents().reduced();
}

bool reduceMotionSetting() {
    return QSettings().value(QStringLiteral("Look/ReduceMotion"), false).toBool();
}

void setReduceMotionSetting(bool reduced) {
    QSettings().setValue(QStringLiteral("Look/ReduceMotion"), reduced);
    setEnabled(!reduced);
}

void finishOnDisable(QAbstractAnimation *animation) {
    QObject::connect(&motionEvents(), &MotionEvents::reduced, animation, [animation] {
        if (animation->state() != QAbstractAnimation::Running || animation->totalDuration() < 0) return;
        animation->setCurrentTime(animation->direction() == QAbstractAnimation::Forward
                                      ? animation->totalDuration() : 0);
    });
}

void setManualClockForTest(bool on) {
    g_manualClock = on;
    g_manualNow = 0;
    g_manualRuns.clear();
}

void advanceForTest(int ms) {
    g_manualNow += ms;
    const auto runs = g_manualRuns;
    for (const auto &run : runs)
        if (run.first != nullptr && run.first->isActive()) run.second();
    g_manualRuns.removeIf([](const auto &run) { return run.first == nullptr || !run.first->isActive(); });
    // 跑完一段的收尾挂在 0 ms 定时器上（见 runProgress），接下一段要在这里让它落地。
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
}

bool installPressAnimation(QApplication &app) {
    if (app.property(kFilterMark).toBool()) {
        return true;
    }
    app.setProperty(kFilterMark, true);
    app.installEventFilter(new PressFilter(&app));
    return true;
}

bool installScrollBarAnimation(QApplication &app) {
    if (app.property(kScrollFilterMark).toBool()) {
        return true;
    }
    app.setProperty(kScrollFilterMark, true);
    app.installEventFilter(new ScrollBarFilter(&app));
    return true;
}

void scrollBarAppear(QWidget *bar) {
    if (bar == nullptr || !enabled()) {
        return;
    }
    AnimEffect *effect = ensureEffect(bar);
    if (effect == nullptr) {
        return;
    }
    // 和 `overlayAppear()` 是同一条路（**只淡、不抬**）：滚动条就贴在它自己那一格里，
    // "往下挪着画"没有任何意义，只会让它看着离开自己那条边线。
    effect->setOpacity(0.0);
    // 与页面转场共用真实时钟，迟到的绘制不会延长滚动条的淡入。
    runProgress(effect, bar, 0.0, 1.0, scrollBarMs(), stepMs(),
                [w = QPointer<QWidget>(bar)]() { dropEffect(w); },
                [effect](qreal progress) { effect->setOpacity(progress); });
}

void pageAppear(QWidget *widget, bool blendFinalFrame) {
    if (widget == nullptr || !enabled()) {
        return;
    }
    // 「抬的是**内容**、框一个像素都不动」。
    //
    // 为什么框不能参与：这一发如果是**整块**（连它自己那圈外框）一起往下挪着画，而其中
    // 有些控件（内容区那个 `QTabWidget` 的卡片、实例列表那棵树）**是换页前后都在的
    // 同一块** —— 那圈外框就会起手先跳下去十几像素、再滑回原处，看着就是"框瞬移"。
    // 所以框压根不参与：盖上去的那块幕布**就是内容自己的矩形**（见 `liftTarget()`），
    // 外框长在幕布外面，这一发从头到尾碰都没碰过它。
    //
    // 为什么用普通控件而不是 `QGraphicsEffect`：效果器挂在整块上时，真机上子控件那一块
    // **定在起手那一帧**（完整理由写在 `PageCurtain` 那个类上）。幕布是**一块普通控件**
    // 盖在上面，`paintEvent` 自己画 —— 普通控件走 Qt 平时的绘制路径，每一帧整块
    // 都是新的，那一类"定住"从根上没有了。
    QWidget *lift = liftTarget(widget);
    if (lift == nullptr) {
        lift = widget;
    }
    // 页面快照会定住子控件。滚动条随整页淡入，避免快照收起时突然露出真实滚动条。
    for (auto *bar : lift->findChildren<QScrollBar *>()) {
        if (bar->isVisible()) dropEffect(bar);
    }
    // 外层那层幕布先收掉：换页这一层是**嵌套**的，进整页时外层那一发定住的是"换页之前
    // 那一张"。里面这一发一开，外层那张就已经过时了 —— 不收掉的话，外面那一发的剩余时长里
    // 屏幕上一直是上一页的残影（用户报过：首次进设置切标签，先闪一下旧页才进去）。
    for (QWidget *ancestor = widget->parentWidget(); ancestor != nullptr;
         ancestor = ancestor->parentWidget()) {
        finishPageAppear(ancestor);
        if (ancestor->isWindow()) {
            break;
        }
    }
    // NOTE: `PageCurtain` 没有 `Q_OBJECT`（这一层不需要信号槽、也不需要 moc），所以这里
    // 够不到它的类型：按**名字**找回来再 `static_cast` —— 那个名字只有这一处会写。
    PageCurtain *curtain = nullptr;
    if (QWidget *existing = widget->findChild<QWidget *>(QLatin1String(kCurtainName))) {
        curtain = static_cast<PageCurtain *>(existing);
        // 同一拍里第二次叫（栈的默认换页 + 某处还留着的手动接线）：这一发刚起、一帧没走，不重起。
        for (const QVariantAnimation *running : curtain->findChildren<QVariantAnimation *>())
            if (running->state() == QAbstractAnimation::Running && running->currentTime() == 0) return;
    } else {
        curtain = new PageCurtain(widget);
    }
    const qreal rise = pageRiseDistance();
    const qreal from = pageStartOpacity();
    const auto generation = curtain->start(lift, true);
    // 第一帧就摆到"还没进来"的样子：`pageStartOpacity()` 那么透 + 往下 `rise` 那么多
    // （幕布里是整块往下挪着画，所以多出来的那一条在**上面**、被裁掉的是下面那一条）。
    curtain->setFrame(rise, from);
    // NOTE: 收尾只是**收起来**，不删 —— 同一个控件上下一次换页接着用这一块（省一次生灭，
    // 也躲开"上一发还在跑、下一发就来了"那一下的悬空指针）。
    // Page transitions follow elapsed time: dropped frames must not stretch a
    // 250 ms transition into a visible stall while a large list is laid out.
    runProgress(curtain, curtain, 0.0, 1.0, appearMs(), 0,
                [c = QPointer<PageCurtain>(curtain), generation]() {
                    if (c != nullptr) c->finishIfCurrent(generation);
                },
                [curtain, rise, from, blendFinalFrame](qreal t) {
                    // Movement uses ease-out; a gentler opacity ramp keeps the fade visible
                    // instead of becoming opaque in the first few movement frames.
                    constexpr qreal blendStart = 0.94;
                    const qreal finalBlend = blendFinalFrame
                        ? qBound(0.0, (t - blendStart) / (1.0 - blendStart), 1.0) : 0.0;
                    curtain->setFrame(rise * (1.0 - t), from + (1.0 - from) * t * t, finalBlend);
                });
}

void finishPageAppear(QWidget *widget) {
    if (widget == nullptr) return;
    auto *curtain = dynamic_cast<PageCurtain *>(
        widget->findChild<QWidget *>(QLatin1String(kCurtainName), Qt::FindDirectChildrenOnly));
    if (curtain == nullptr) return;
    for (QVariantAnimation *running : curtain->findChildren<QVariantAnimation *>()) {
        running->stop();
        running->deleteLater();
    }
    for (QTimer *stepping : curtain->findChildren<QTimer *>(QLatin1String(kStepperName))) {
        stepping->stop();
        stepping->deleteLater();
    }
    curtain->finish();
}


void vanishWidget(QWidget *widget, const std::function<void()> &done) {
    const auto finish = [done] { if (done) done(); };
    if (widget == nullptr || !enabled() || !widget->isVisible()) { finish(); return; }
    QWidget *host = widget->parentWidget();
    if (host == nullptr) { finish(); return; }
    auto *curtain = new PageCurtain(host);
    curtain->start(widget, false);
    curtain->setFrame(0.0, 1.0);
    widget->hide();
    const qreal rise = pageRiseDistance();
    runProgress(curtain, curtain, 0.0, 1.0, exitMs(), 0,
                [curtain, finish]() {
                    curtain->hide();
                    curtain->deleteLater();
                    finish();
                },
                [curtain, rise](qreal t) { curtain->setFrame(rise * t, 1.0 - t); });
}

void riseIn(QWidget *widget, int delayMs, int ms, qreal rise, const std::function<void()> &done) {
    QWidget *host = widget != nullptr ? widget->parentWidget() : nullptr;
    if (widget == nullptr) return;
    widget->show();
    if (host == nullptr || !enabled()) {
        if (done) done();
        return;
    }
    auto *curtain = new PageCurtain(host);
    curtain->start(widget, true);
    curtain->setFrame(rise, 0.0);
    // 一条线性时钟走完「等 + 浮」：等的那一段也每帧 setFrame，底板跟着雾重拍。
    auto *run = new QVariantAnimation(curtain);
    finishOnDisable(run);
    const int total = qMax(1, delayMs + ms);
    run->setDuration(total);
    run->setStartValue(0.0);
    run->setEndValue(1.0);
    QEasingCurve lift(QEasingCurve::OutBack);
    lift.setOvershoot(1.2);  // 约 6% 过冲：18 px 上浮多走 1 px 再落回，看得出「落定」，不弹
    const QEasingCurve fade(QEasingCurve::OutQuad);
    QObject::connect(run, &QVariantAnimation::valueChanged, curtain, [=](const QVariant &value) {
        const qreal local = qBound(0.0, (value.toReal() * total - delayMs) / qMax(1, ms), 1.0);
        curtain->setFrame(rise * (1.0 - lift.valueForProgress(local)), fade.valueForProgress(qMin(1.0, local / 0.7)));
    });
    QObject::connect(run, &QVariantAnimation::finished, curtain, [c = QPointer<QWidget>(curtain), done]() {
        QTimer::singleShot(0, [c, done]() {
            if (c != nullptr) { c->hide(); c->deleteLater(); }
            if (done) done();
        });
    });
    run->start(QAbstractAnimation::DeleteWhenStopped);
}

namespace {
/// 关程序那一层：起手照三张（风景层 / 纯磨砂 / 内容层），之后每帧只 blit。不透明控件，整窗只重画它自己。
class FogCloseCurtain : public QWidget {
public:
    explicit FogCloseCurtain(QWidget *window) : QWidget(window) {
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setFocusPolicy(Qt::NoFocus);
        setGeometry(window->rect());
        const qreal dpr = window->devicePixelRatioF();
        const auto blank = [&]() {
            QImage image(window->size() * dpr, QImage::Format_ARGB32_Premultiplied);
            image.setDevicePixelRatio(dpr);
            image.fill(Qt::transparent);
            return image;
        };
        m_scene = blank();
        m_frost = blank();
        m_content = blank();
        Glass::Backdrop *backdrop = Glass::Backdrop::of(window->findChild<Glass::Backdrop *>());
        if (backdrop != nullptr) {
            QPainter scene(&m_scene);
            backdrop->paintBase(scene, this, false, true);
            QPainter frost(&m_frost);
            backdrop->paintBase(frost, this, false, false);
        } else {
            m_scene.fill(window->palette().color(QPalette::Window));
            m_frost = m_scene;
        }
        // 内容层：底那一层自己的一笔不要，只要铺在它上面的孩子（导航轨、页面、窗口按钮）和窗口级浮层。
        QPainter content(&m_content);
        QList<QWidget *> layers;
        if (backdrop != nullptr) layers += backdrop->findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
        for (QWidget *child : window->findChildren<QWidget *>(Qt::FindDirectChildrenOnly))
            if (child != backdrop && child != this) layers += child;
        for (QWidget *child : std::as_const(layers)) {
            if (!child->isVisible() || child->isWindow()) continue;
            child->render(&content, child->mapTo(window, QPoint(0, 0)), QRegion(), QWidget::DrawChildren);
        }
    }
    void setProgress(qreal t) { m_t = t; update(); }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        // Source 连 alpha 写：亚克力 / 云母下这几张都是半透明着色，DWM 背板照常透上来，和换页幕布同一个写法。
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.drawImage(0, 0, m_scene);
        painter.setOpacity(m_t);            // Source + 不透明度 = 按 t 线性插值到纯磨砂（含 alpha）
        painter.drawImage(0, 0, m_frost);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        const qreal ink = 1.0 - qMin(1.0, m_t * 1.25);  // 内容先走完（80% 处没了），最后一截只剩雾在合
        if (ink > 0.0) {
            painter.setOpacity(ink);
            const qreal dpr = m_content.devicePixelRatio();
            painter.drawImage(QPointF(0.0, qRound(m_sink * m_t * dpr) / dpr), m_content);
        }
    }

public:
    qreal m_sink = 0.0;

private:
    QImage m_scene, m_frost, m_content;
    qreal m_t = 0.0;
};
}  // namespace

void fogClose(QWidget *window, int ms, qreal sink, const std::function<void()> &done) {
    if (window == nullptr || !enabled()) {
        if (done) done();
        return;
    }
    QElapsedTimer clock;
    clock.start();
    auto *curtain = new FogCloseCurtain(window);
    curtain->m_sink = sink;
    curtain->show();
    curtain->raise();
    qInfo() << "[UI timing] fog close snapshot" << clock.elapsed() << "ms";
    auto *run = new QVariantAnimation(curtain);
    finishOnDisable(run);
    run->setDuration(qMax(1, ms));
    run->setStartValue(0.0);
    run->setEndValue(1.0);
    run->setEasingCurve(QEasingCurve::OutQuad);  // 一按就动，尾巴收住
    QObject::connect(run, &QVariantAnimation::valueChanged, curtain,
                     [curtain](const QVariant &value) { curtain->setProgress(value.toReal()); });
    QObject::connect(run, &QVariantAnimation::finished, curtain, [curtain, done]() {
        curtain->setProgress(1.0);
        curtain->repaint();  // 最后一帧（只剩磨砂）同步上屏，再交给系统藏窗
        QTimer::singleShot(0, curtain, [curtain, done]() {
            curtain->deleteLater();
            if (done) done();
        });
    });
    run->start(QAbstractAnimation::DeleteWhenStopped);
}

void cancelLayoutTransition(QWidget *surface) {
    if (surface == nullptr) return;
    for (auto *old : surface->findChildren<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"), Qt::FindDirectChildrenOnly))
        delete old;
}

void layoutTransition(QWidget *surface, const std::function<void()> &change,
                      bool expanding, const QRect &region) {
    if (!change) return;
    if (surface == nullptr) { change(); return; }
    QPointer<QWidget> guard(surface);
    const QRect fullArea = surface->rect();
    const QRect contentRegion = (region.isEmpty() ? fullArea : region).intersected(fullArea);
    const bool splitRegion = !contentRegion.isEmpty() && contentRegion != fullArea;
    const bool animate = enabled() && surface->isVisible() && !fullArea.isEmpty() && !contentRegion.isEmpty();
    const auto capture = [surface, contentRegion, splitRegion]() {
        return captureLayoutLayers(surface, contentRegion, splitRegion);
    };
    const auto clearNestedPageCurtains = [](QWidget *root) {
        if (root == nullptr) return;
        for (QWidget *ancestor = root; ancestor != nullptr; ancestor = ancestor->parentWidget()) {
            for (auto *old : ancestor->findChildren<QWidget *>(QLatin1String(kCurtainName), Qt::FindDirectChildrenOnly))
                delete old;
        }
        for (auto *old : root->findChildren<QWidget *>(QLatin1String(kCurtainName)))
            delete old;
    };
    const auto snapBackdrop = [](QWidget *root) {
        if (root == nullptr) return;
        Glass::Backdrop *backdrop = qobject_cast<Glass::Backdrop *>(root);
        if (backdrop == nullptr) backdrop = Glass::Backdrop::of(root);
        if (backdrop == nullptr && root->window() != nullptr)
            backdrop = root->window()->findChild<Glass::Backdrop *>();
        if (backdrop != nullptr) backdrop->snapHeroToTarget();
    };

    // 连点折返时从当前视觉帧起步，再移除旧幕布；旧动画不会晚到一步覆盖新状态。
    LayoutLayers before;
    if (animate) {
        LayoutCurtain *running = nullptr;
        for (QWidget *w : surface->findChildren<QWidget *>(QStringLiteral("wtfmlLayoutCurtain"),
                                                          Qt::FindDirectChildrenOnly)) {
            if (!w->isHidden()) {
                running = static_cast<LayoutCurtain *>(w);
                break;
            }
        }
        before = (running != nullptr) ? running->currentLayers() : capture();
    }
    cancelLayoutTransition(surface);
    // 主选项卡刚切换时可能仍有旧的换页快照，不能把它当作新布局的终点。
    clearNestedPageCurtains(surface);
    // 先整窗遮住旧画面，再切换真实布局；延迟到下一轮事件后采集稳定终点。
    QPointer<LayoutCurtain> curtain;
    if (animate) {
        curtain = new LayoutCurtain(surface, contentRegion, before, expanding);
        curtain->show();
        curtain->raise();
    }
    change();
    if (!guard) return;
    // `change()` 内部（如 `OverlayHost::closeOverlay()`）可能顺带起了一发 `pageAppear()`；
    // 它会把终点快照盖成半透明起手帧，必须清掉，并把整窗背景直接落到终值由本幕布统一过渡。
    if (curtain) {
        clearNestedPageCurtains(guard);
        snapBackdrop(guard);
    }
    // openPage() 会 raise 覆盖层，动画快照必须重新位于它上方。
    if (curtain && !curtain->isHidden()) curtain->raise();
    if (surface->layout()) surface->layout()->activate();
    for (auto *child : surface->findChildren<QWidget *>())
        if (child->isVisible() && child->layout()) child->layout()->activate();
    if (!curtain) return;
    const int durationMs = expanding ? panelMs() : exitMs();
    QTimer::singleShot(0, curtain, [guard, curtain, contentRegion, capture, clearNestedPageCurtains,
                                    snapBackdrop, durationMs]() {
        if (!guard || !curtain) return;
        if (!enabled() || !guard->isVisible() || curtain->isHidden() ||
            !guard->rect().contains(contentRegion)) {
            curtain->hide();
            curtain->deleteLater();
            return;
        }
        if (guard->layout()) guard->layout()->activate();
        // 终点快照必须等 change() 之后排队的布局/润色都跑完再照。只 activate 顶层布局不够：
        // 新露出来的列表控件（滚动条、行高、按钮换字后的宽度）会再排一两轮，
        // 照早了动画结束时真实布局还会跳一下（"最后瞬移"）。
        QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::PolishRequest);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::UpdateRequest);
        clearNestedPageCurtains(guard);
        snapBackdrop(guard);
        if (guard->layout()) guard->layout()->activate();
        for (auto *child : guard->findChildren<QWidget *>()) {
            if (child->isVisible() && child->layout() != nullptr) child->layout()->activate();
        }
        guard->update();
        curtain->raise();
        curtain->captureDestination(capture);
        runProgress(curtain, curtain, 0, 1, durationMs, 0,
                    [curtain]() { if (curtain) { curtain->hide(); curtain->deleteLater(); } },
                    [curtain](qreal progress) { if (curtain) curtain->frame(progress); });
    });
}

void clearOpacityEffect(QWidget *widget) { dropEffect(widget); }

void overlayAppear(QWidget *widget) {
    if (widget == nullptr || !enabled()) {
        return;
    }
    AnimEffect *effect = ensureEffect(widget);
    if (effect == nullptr) {
        return;
    }
    effect->setOpacity(0.0);
    // 覆盖层从全透明淡入；按真实经过时间收尾，避免建页的忙碌拖长转场。
    runProgress(effect, widget, 0.0, 1.0, overlayMs(), stepMs(),
                [w = QPointer<QWidget>(widget)]() { dropEffect(w); },
                [effect](qreal progress) { effect->setOpacity(progress); });
}

void animateExpansion(QTreeView *view) {
    if (view == nullptr) {
        return;
    }
    // 幂等：每棵树只挂一个自绘展开/收起动效控制器，并始终关掉 Qt 自带会刷 `palette().base()` 的动画。
    view->setAnimated(false);
    if (view->findChild<QObject *>(QLatin1String(kTreeExpandAnimatorName), Qt::FindDirectChildrenOnly) == nullptr) {
        new TreeExpansionAnimator(view);
    }
}

bool hasExpansionAnimation(const QTreeView *view) {
    return view != nullptr && view->property(kTreeExpandMark).toBool();
}

void slideUp(QWidget *window, const QPoint &target) {
    if (window == nullptr) {
        return;
    }
    if (!enabled()) {
        window->move(target);
        return;
    }
    const QPoint start = target + QPoint(0, panelSlideDistance());
    window->move(start);
    auto *animation = new QPropertyAnimation(window, "pos", window);
    finishOnDisable(animation);
    animation->setDuration(panelMs());
    animation->setStartValue(start);
    animation->setEndValue(target);
    // 小面板与整页转场共用 OutCubic，避免进入动作使用不同的收尾节奏。
    // 它是"一小块面板弹出来"，要的是干脆利落 —— 16 px 走完就该能点上面的东西了。
    // 收尾圆滑在这儿的代价是"最后 1~2 px 还在慢慢挪"。
    animation->setEasingCurve(QEasingCurve::OutCubic);
    // 兜底：跑完一定落到算好的那个点上（中途被打断、被拖动这些情况也算）。
    QObject::connect(animation, &QPropertyAnimation::finished, window,
                     [w = QPointer<QWidget>(window), target]() {
                         if (w != nullptr) {
                             w->move(target);
                         }
                     });
    animation->start(QAbstractAnimation::DeleteWhenStopped);
}

/// 往下弹的那一档（主页右上那张账号卡片那块面板）：从落点上面 `panelSlideDistance()`
/// 滑下来。**和 `slideUp()` 是同一条动效的两头** —— 时长、缓动、收尾兜底全都一样，
/// 只有起手位在另一边（调用方见 MainWindowUI 里 BottomPanel 的弹出那一段）。
void slideDown(QWidget *window, const QPoint &target) {
    if (window == nullptr) {
        return;
    }
    if (!enabled()) {
        window->move(target);
        return;
    }
    const QPoint start = target - QPoint(0, panelSlideDistance());
    window->move(start);
    auto *animation = new QPropertyAnimation(window, "pos", window);
    finishOnDisable(animation);
    animation->setDuration(panelMs());
    animation->setStartValue(start);
    animation->setEndValue(target);
    // NOTE: 缓动曲线和 `slideUp()` 一致（那一发的理由写在它那儿）：面板弹出来要干脆，
    // 16 px 走完就该能点上面的东西。
    animation->setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(animation, &QPropertyAnimation::finished, window,
                     [w = QPointer<QWidget>(window), target]() {
                         if (w != nullptr) {
                             w->move(target);
                         }
                     });
    animation->start(QAbstractAnimation::DeleteWhenStopped);
}

void rowAppear(QWidget *row) {
    if (row == nullptr || !enabled()) {
        return;
    }
    AnimEffect *effect = ensureEffect(row);
    if (effect == nullptr) {
        return;
    }
    // 起手全透明，与滚动条共用按真实时间推进的淡入。
    effect->setOpacity(0.0);
    runProgress(effect, row, 0.0, 1.0, rowAppearMs(), stepMs(),
                [w = QPointer<QWidget>(row)]() { dropEffect(w); },
                [effect](qreal progress) { effect->setOpacity(progress); });
}

void fitWidth(QAbstractButton *button, bool visible, const QString &text) {
    if (button == nullptr) return;
    static constexpr char kGen[] = "wtfmlFitWidthGen";  // 非 0 = 有一发在跑；过期的回调凭它作废
    static constexpr char kOpacity[] = "wtfmlFitWidthOpacity";  // 此刻的不透明度（测试读）
    const bool animating = button->property(kGen).toInt() != 0;
    const bool shown = !button->isHidden();
    const QString oldText = button->text();
    if (!animating && shown == visible && oldText == text) return;
    button->setText(text);
    const int target = visible ? button->sizeHint().width() : 0;
    button->setText(oldText);
    static int generation = 0;
    const int gen = ++generation;
    button->setProperty(kGen, gen);
    const auto settle = [gen, text](QAbstractButton *w, bool on) {
        if (w == nullptr || w->property(kGen).toInt() != gen) return;
        w->setProperty(kGen, 0);
        w->setProperty(kOpacity, QVariant());
        w->setText(text);
        w->setMinimumWidth(0);
        w->setMaximumWidth(QWIDGETSIZE_MAX);
        dropEffect(w);
        w->setVisible(on);
    };
    QWidget *parent = button->parentWidget();
    AnimEffect *effect = enabled() && parent != nullptr && parent->isVisible() ? ensureEffect(button) : nullptr;
    if (effect == nullptr) {
        settle(button, visible);
        return;
    }
    // 规则「放大先让位、缩小先收字」：任何一帧都不出现被裁的字。
    // 出现 = 透明着长宽度 → 宽度到位再淡入；消失 = 先淡出 → 再收宽度；只换条数 = 变宽先长宽再换字、
    // 变窄先换字再收宽。连点折返从此刻的宽度与不透明度起步，不跳。
    const int width = shown ? button->width() : 0;
    const qreal opacity = !shown ? 0.0 : animating ? effect->opacity() : 1.0;
    enum class Kind { Fade, Width, Text };
    struct Step { Kind kind; qreal to; };
    QList<Step> steps;
    if (visible) {
        if (!animating && shown && width != target) {
            if (target > width) steps << Step{Kind::Width, qreal(target)} << Step{Kind::Text, 0};
            else steps << Step{Kind::Text, 0} << Step{Kind::Width, qreal(target)};
        } else if (width != target) {
            if (opacity > 0.0) steps << Step{Kind::Fade, 0.0};
            steps << Step{Kind::Text, 0} << Step{Kind::Width, qreal(target)} << Step{Kind::Fade, 1.0};
        } else {
            steps << Step{Kind::Text, 0};
            if (opacity < 1.0) steps << Step{Kind::Fade, 1.0};
        }
    } else {
        if (opacity > 0.0) steps << Step{Kind::Fade, 0.0};
        if (width > 0) steps << Step{Kind::Width, 0.0};
    }
    int animated = 0;
    for (const Step &step : std::as_const(steps)) animated += step.kind != Kind::Text;
    // 两段分走原来一段的时长，手感不变慢。
    const int stepDuration = qMax(1, (visible ? expandMs() : collapseMs()) / qMax(1, animated));
    effect->setOpacity(opacity);
    button->setProperty(kOpacity, opacity);
    button->setFixedWidth(width);
    button->show();
    const QPointer<QAbstractButton> guard(button);
    auto run = std::make_shared<std::function<void(int)>>();
    *run = [guard, effect, steps, text, visible, gen, settle, stepDuration,
            weak = std::weak_ptr<std::function<void(int)>>(run)](int index) {
        if (guard == nullptr || guard->property(kGen).toInt() != gen) return;
        while (index < steps.size() && steps.at(index).kind == Kind::Text) {
            guard->setText(text);
            ++index;
        }
        if (!enabled() || index >= steps.size()) {
            settle(guard, visible);
            return;
        }
        const Step step = steps.at(index);
        const qreal from = step.kind == Kind::Fade ? effect->opacity() : qreal(guard->width());
        runProgress(effect, guard, 0.0, 1.0, stepDuration, stepMs(),
                    [next = weak.lock(), index]() { if (next) (*next)(index + 1); },
                    [guard, effect, step, from, gen](qreal t) {
                        if (guard == nullptr || guard->property(kGen).toInt() != gen) return;
                        const qreal value = from + (step.to - from) * t;
                        if (step.kind == Kind::Fade) {
                            effect->setOpacity(value);
                            guard->setProperty(kOpacity, value);
                        } else {
                            guard->setFixedWidth(qRound(value));
                            // 外层布局本来要等排队的 LayoutRequest 才跟上，这一刻同排的兄弟（「全部」那颗）会先被
                            // 内层挤窄、裁字；同步排一遍，让同一帧里整排都按新宽度摆好。
                            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                        }
                    });
    };
    (*run)(0);
}

void smoothProgress(QProgressBar *bar, int value) {
    if (bar == nullptr) {
        return;
    }
    // 上一趟见到的那个总量（含"第一次调用"：`isValid()` 为假时按"变了"处理 ⇒ 原地落实）。
    const QVariant remembered = bar->property(kProgressMaxMark);
    const int previousMaximum = remembered.isValid() ? remembered.toInt() : -1;
    const int maximum = bar->maximum();
    bar->setProperty(kProgressMaxMark, maximum);
    // 四条"如实更新"的路（规矩写在头文件那一段）：
    // · 总量变了（换了一批 / 从不确定态换回来 / 复位成 0–100）；
    // · 真进度倒退（重试、跳过校验那种情报不能被动画盖住）；
    // · 已经等于目标了（没什么好追的）；
    // · 这一格现在停在 0（"还回来"那一路：启动借走时被钳回 0，记下的总量却没变过
    // ⇒ 不拦的话用户看到的是下载在重头爬，见头文件那一段）；
    // 以及动效关着的时候。
    if (!enabled() || maximum != previousMaximum || value <= bar->value() || bar->value() <= 0) {
        bar->setValue(value);
        return;
    }
    // 追值**不走效果器**：进度条要动的是它自己的那个数，不是"贴一张图"。
    // 几何照旧一个像素都不动（这一层那条硬要求管着每一条路）。
    runProgress(bar, bar, qreal(bar->value()), qreal(value), progressMs(), stepMs(),
                // 收尾再钉一次：`qRound()` 那一串中间值可能停在 value-1 上。
                [b = QPointer<QProgressBar>(bar), value]() {
                    // 关闭过渡已同步写到终值，排队的收尾不能覆盖新到的进度。
                    if (b != nullptr && enabled()) {
                        b->setValue(value);
                    }
                },
                [b = QPointer<QProgressBar>(bar)](qreal current) {
                    if (b != nullptr) {
                        b->setValue(qRound(current));
                    }
                });
}

namespace {

/// 给任意 `QScrollBar` 做平滑滚到目标值的控制器（挂在 bar 身上，按 objectName 复用）。
class BarSmoothScroller final : public QObject {
public:
    explicit BarSmoothScroller(QScrollBar *bar) : QObject(bar), m_bar(bar) {
        setObjectName(QStringLiteral("wtfmlSmoothBarScroller"));
        finishOnDisable(&m_ease);
        m_ease.setEasingCurve(QEasingCurve::OutCubic);
        QObject::connect(&m_ease, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
            if (m_bar.isNull()) return;
            m_driving = true;
            m_bar->setValue(qRound(value.toReal()));
            m_driving = false;
        });
        QObject::connect(bar, &QScrollBar::valueChanged, this, [this] {
            if (!m_driving) m_ease.stop();
        });
        QObject::connect(bar, &QScrollBar::sliderPressed, &m_ease, &QVariantAnimation::stop);
        QObject::connect(bar, &QScrollBar::rangeChanged, this, [this](int minimum, int maximum) {
            if (m_ease.state() != QAbstractAnimation::Running) return;
            const int clamped = qBound(minimum, m_target, maximum);
            if (clamped != m_target) {
                m_target = clamped;
                m_ease.setEndValue(qreal(clamped));
            }
        });
    }

    void scrollTo(int target, int durationMs) {
        if (m_bar.isNull()) return;
        const int clamped = qBound(m_bar->minimum(), target, m_bar->maximum());
        const int current = m_bar->value();
        m_ease.stop();
        m_target = clamped;
        if (clamped == current) return;
        if (!enabled() || durationMs <= 0) {
            m_driving = true;
            m_bar->setValue(clamped);
            m_driving = false;
            return;
        }
        m_ease.setDuration(durationMs);
        m_ease.setStartValue(qreal(current));
        m_ease.setEndValue(qreal(clamped));
        m_ease.start();
    }

private:
    QPointer<QScrollBar> m_bar;
    QVariantAnimation m_ease;
    int m_target = 0;
    bool m_driving = false;
};

/// `installSmoothWheel()` 挂在视口与滚动区上的过滤器（同时支持竖向滚动与横向条的竖滚轮转横滚）。
class SmoothWheel : public QObject {
public:
    SmoothWheel(QAbstractScrollArea *area, int lineStepPx, bool forceHorizontal = false)
        : QObject(area), m_area(area), m_vbar(area->verticalScrollBar()),
          m_hbar(area->horizontalScrollBar()), m_lineStep(lineStepPx),
          m_forceHorizontal(forceHorizontal) {
        setObjectName(QStringLiteral("wtfmlSmoothWheel"));
        m_ease.setDuration(wheelEaseMs());
        finishOnDisable(&m_ease);
        m_ease.setEasingCurve(QEasingCurve::OutCubic);
        QObject::connect(&m_ease, &QVariantAnimation::valueChanged, this, [this](const QVariant &value) {
            if (m_activeBar.isNull()) return;
            m_driving = true;
            m_activeBar->setValue(qRound(value.toReal()));
            m_driving = false;
        });
        const auto watchBar = [this](QScrollBar *bar) {
            if (bar == nullptr) return;
            // 别人（拖滑条、键盘、scrollTo、贴底跟随）改了滚动值：缓动让位，不和它抢。
            QObject::connect(bar, &QScrollBar::valueChanged, this, [this, bar] {
                if (!m_driving && m_activeBar == bar) m_ease.stop();
            });
            QObject::connect(bar, &QScrollBar::sliderPressed, this, [this, bar] {
                if (m_activeBar == bar) m_ease.stop();
            });
            // 正朝底滚时内容变长（日志 / 对话流式追加）：目标跟到新的底，落地仍贴底；范围缩了就收回来。
            QObject::connect(bar, &QScrollBar::rangeChanged, this, [this, bar](int, int maximum) {
                if (m_activeBar != bar || m_ease.state() != QAbstractAnimation::Running) return;
                if (m_toEnd || m_target > maximum) {
                    m_target = maximum;
                    m_ease.setEndValue(qreal(maximum));
                }
            });
        };
        watchBar(m_vbar);
        watchBar(m_hbar);
        area->viewport()->installEventFilter(this);
        area->installEventFilter(this);
    }

    void setLineStep(int lineStepPx) { m_lineStep = lineStepPx; }
    void setForceHorizontal(bool on) { m_forceHorizontal = on; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() != QEvent::Wheel || m_area.isNull()) return false;
        auto *wheel = static_cast<QWheelEvent *>(event);
        const bool horizontalOnly =
            m_forceHorizontal || (m_area->verticalScrollBarPolicy() == Qt::ScrollBarAlwaysOff &&
                                  m_area->horizontalScrollBarPolicy() != Qt::ScrollBarAlwaysOff);
        if (watched == m_area.data()) {
            // 横向条到头交回外层时：拦住 QAbstractScrollArea::wheelEvent 把竖滚轮转投给 hbar 吃掉，
            // 同时显式 ignore() 让事件继续冒泡给外层滚动页面。
            if (horizontalOnly && wheel->pixelDelta().isNull() && wheel->modifiers() == Qt::NoModifier) {
                wheel->ignore();
                return true;
            }
            return false;
        }
        if (watched != m_area->viewport()) return false;
        // 触控板跟手、组合键（Ctrl 缩放之类）交回 Qt 自己。
        if (!wheel->pixelDelta().isNull() || wheel->modifiers() != Qt::NoModifier) {
            return false;
        }
        QScrollBar *bar = nullptr;
        int rawAngle = 0;
        if (horizontalOnly) {
            bar = m_hbar.data();
            rawAngle = wheel->angleDelta().x() != 0 ? wheel->angleDelta().x() : wheel->angleDelta().y();
        } else {
            if (wheel->angleDelta().y() == 0 ||
                m_area->verticalScrollBarPolicy() == Qt::ScrollBarAlwaysOff) {
                return false;
            }
            bar = m_vbar.data();
            rawAngle = wheel->angleDelta().y();
        }
        if (bar == nullptr || rawAngle == 0) return false;
        const int minimum = bar->minimum();
        const int maximum = bar->maximum();
        if (maximum <= minimum) return false;  // 没有可滚的：照 Qt 原样交给外层
        const int line = m_lineStep > 0 ? m_lineStep : qMax(1, bar->singleStep());
        const int notch = QApplication::wheelScrollLines() * line;
        const int delta = -qRound(rawAngle * notch / 120.0);
        if (delta == 0) return false;
        const bool sameBar = m_activeBar == bar;
        const bool running = sameBar && m_ease.state() == QAbstractAnimation::Running;
        const int value = bar->value();
        const int from = running ? m_target : value;  // 快滚：在上一格的目标上续接
        const int target = qBound(minimum, from + delta, maximum);
        if (target == from) {
            // 这个方向上一格也滚不动了：还在朝这头走的缓动接着走（这一格算它的）；
            // 已经停在顶 / 底 / 左 / 右尽头，就别吞 —— 交给外层（嵌在页面里的列表或横向条滚到头，外层页面接着滚）。
            const bool headingThisWay = running && (m_target - value) * delta > 0;
            if (headingThisWay) {
                wheel->accept();
                return true;
            }
            if (horizontalOnly) {
                // 横向条到头时直接 ignore() 并截断 QAbstractScrollArea 内部转发给 hbar 的默认处理，
                // 让未接受的滚轮事件继续冒泡给外层竖向滚动页面。
                wheel->ignore();
                return true;
            }
            return false;
        }
        wheel->accept();
        m_ease.stop();
        m_activeBar = bar;
        m_target = target;
        m_toEnd = target == maximum;
        if (!enabled()) {
            m_driving = true;
            bar->setValue(target);  // 动效关着一步到位
            m_driving = false;
            return true;
        }
        m_ease.setStartValue(qreal(value));
        m_ease.setEndValue(qreal(target));
        m_ease.start();
        return true;
    }

private:
    QPointer<QAbstractScrollArea> m_area;
    QPointer<QScrollBar> m_vbar;
    QPointer<QScrollBar> m_hbar;
    QPointer<QScrollBar> m_activeBar;
    int m_lineStep;          ///< 一行多少像素；0 = 事件发生时取滑条的 singleStep
    bool m_forceHorizontal = false;
    int m_target = 0;
    bool m_toEnd = false;    ///< 这一段是滚到底的
    bool m_driving = false;  ///< 正在由缓动写滚动值（别把自己当成"别人改了"）
    QVariantAnimation m_ease;
};

}  // namespace

void installSmoothWheel(QAbstractScrollArea *area, int lineStepPx) {
    if (area == nullptr || area->viewport() == nullptr ||
        (area->verticalScrollBar() == nullptr && area->horizontalScrollBar() == nullptr)) {
        return;
    }
    // 已经装过：只按这一次的显式步长改（下拉弹层要 30，比全局入口晚到）。
    if (auto *existing = area->findChild<QObject *>(QStringLiteral("wtfmlSmoothWheel"),
                                                    Qt::FindDirectChildrenOnly)) {
        if (lineStepPx > 0) static_cast<SmoothWheel *>(existing)->setLineStep(lineStepPx);
        return;
    }
    new SmoothWheel(area, lineStepPx);
}

void installSmoothHorizontalWheel(QAbstractScrollArea *area, int lineStepPx) {
    if (area == nullptr || area->viewport() == nullptr || area->horizontalScrollBar() == nullptr) {
        return;
    }
    if (auto *existing = area->findChild<QObject *>(QStringLiteral("wtfmlSmoothWheel"),
                                                    Qt::FindDirectChildrenOnly)) {
        auto *wheel = static_cast<SmoothWheel *>(existing);
        wheel->setForceHorizontal(true);
        if (lineStepPx > 0) wheel->setLineStep(lineStepPx);
        return;
    }
    new SmoothWheel(area, lineStepPx, /*forceHorizontal=*/true);
}

void smoothScrollTo(QScrollBar *bar, int target, int durationMs) {
    if (bar == nullptr) return;
    auto *scroller = dynamic_cast<BarSmoothScroller *>(
        bar->findChild<QObject *>(QStringLiteral("wtfmlSmoothBarScroller"),
                                  Qt::FindDirectChildrenOnly));
    if (scroller == nullptr) scroller = new BarSmoothScroller(bar);
    scroller->scrollTo(target, durationMs);
}

}  // namespace Anim
