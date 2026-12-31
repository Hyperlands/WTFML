/**
 * @file HudMascot.cpp
 * @brief 小方的画法。几何、关键帧与缓动见 .tongxi/209/hud-fix-shots/r3-A/mascot/README.md。
 */

#include "HudMascot.hpp"

#include "Theme.hpp"

#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

namespace HudMascot {
namespace {

constexpr qreal kPi = 3.14159265358979323846;
constexpr qreal kSide = 15.0;
constexpr qreal kFloor = 17.8;       // 身体底边
constexpr qreal kTopFace = 4.2;      // 亮一点的顶面有多高
constexpr qreal kEyeHeight = 3.2;
constexpr qreal kEyeShut = 0.6;
constexpr qreal kEyeLine = 9.2;      // 眼睛中线离身体顶边

/// 右边那只眼睛停着时：中心离身体中线、离身体顶边多远，宽高。左边那只对称。
struct Eye {
    qreal x, y, w, h;
};
/// 四条边落到物理像素上，@p k 是一个单位合多少物理像素。
Eye snapped(const Eye &eye, qreal k) {
    const auto snap = [k](qreal v) { return std::round(v * k) / k; };
    const qreal inset = snap(kSide / 2 - eye.x - eye.w / 2), top = snap(eye.y - eye.h / 2);
    const qreal w = snap(eye.w), h = snap(eye.h);
    return {kSide / 2 - inset - w / 2, top + h / 2, w, h};
}

void paintEye(QPainter &p, qreal x, qreal y, qreal w, qreal h, qreal tilt = 0.0) {
    if (tilt == 0.0) {
        p.drawRoundedRect(QRectF(x - w / 2, y - h / 2, w, h), w / 2, w / 2);
        return;
    }
    p.save();
    p.translate(x, y);
    p.rotate(tilt);
    p.drawRoundedRect(QRectF(-w / 2, -h / 2, w, h), w / 2, w / 2);
    p.restore();
}

/// 深色主题黑 α .35，浅色主题用正文色 α .16。
void drawShadow(QPainter &p, qreal strength, qreal size) {
    QColor shadow = Theme::isDark() ? QColor(0, 0, 0) : Theme::tokens().text;
    shadow.setAlphaF((Theme::isDark() ? 0.35 : 0.16) * strength);
    p.setBrush(shadow);
    const qreal rx = 6.5 * size;
    p.drawEllipse(QRectF(16 - rx, 18.9 - 1.1, 2 * rx, 2.2));
}

/// 身体的主色，和顶面那条亮一点的。
std::pair<QColor, QColor> bodyColors() {
    const QColor accent = Theme::accentShade(Theme::AccentShade::Pure);
    QColor accentHi(accent.red() + (255 - accent.red()) * 3 / 10, accent.green() + (255 - accent.green()) * 3 / 10,
                    accent.blue() + (255 - accent.blue()) * 3 / 10);
    accentHi.setAlpha(accent.alpha());
    return {accent, accentHi};
}

void drawBody(QPainter &p, const QRectF &rect) {
    const auto [accent, accentHi] = bodyColors();
    // 整块亮色，顶边往下一段起盖主色，形成一条亮一点的顶面
    QPainterPath body;
    body.addRoundedRect(rect, kRadius, kRadius);
    QPainterPath lower;
    lower.addRect(QRectF(rect.left() - 8, rect.top() + rect.height() * kTopFace / kSide, rect.width() + 16, rect.height() + 2));
    p.fillPath(body, accentHi);
    p.fillPath(body.intersected(lower), accent);
}

/// 游戏里的身体：两种颜色放在一支渐变里一笔填完，圆角的边不会叠两遍。@p px 是一个物理像素有多大。
void drawCrispBody(QPainter &p, const QRectF &rect, qreal radius, qreal px) {
    const auto [accent, accentHi] = bodyColors();
    const qreal line = std::round(rect.height() * kTopFace / kSide / px) * px / rect.height();
    const qreal half = px / rect.height() / 2;
    QLinearGradient fill(rect.topLeft(), rect.bottomLeft());
    fill.setColorAt(std::max(0.0, line - half), accentHi);
    fill.setColorAt(std::min(1.0, line + half), accent);
    p.setBrush(fill);
    p.drawRoundedRect(rect, radius, radius);
}

/// 在 32 × 20 框的坐标里画一帧。@p k = 0 是 HUD 里那只；大于 0 是游戏里那只，值为一个单位合多少物理像素。
void draw(QPainter &p, qreal ms, Face face, qreal k) {
    const auto seg = [](qreal t, qreal a, qreal b) { return std::clamp((t - a) / (b - a), 0.0, 1.0); };
    const auto sine = [](qreal x) { return 0.5 - 0.5 * std::cos(kPi * x); };  // InOutSine
    const qreal t = ms;
    // 跳：120–620 起跳落下，高 2.5 px；其余时间压扁回弹（保体积）
    const qreal hop = std::sin(kPi * seg(t, 120, 620)) * 2.5;
    qreal sy = 1.0;
    if (t < 120) {
        sy = 1 - 0.10 * std::sin(kPi * seg(t, 0, 120));
    } else if (t >= 620 && t < kLandedMs) {
        sy = 1 - 0.10 * std::sin(kPi * seg(t, 620, kLandedMs));
    } else if (t >= kLandedMs) {
        sy = 1 + 0.02 * std::sin(2 * kPi * seg(t, kLandedMs, kCycleMs));  // 极轻的呼吸
    }
    const qreal sx = 1 + (1 - sy) * 0.8;
    // 眼神：900–1100 往右上看，停到 1800，1800–2000 回正；眨眼：1350–1490
    const qreal gaze = sine(seg(t, kGazeUpMs, kGazeHeldMs)) - sine(seg(t, kGazeBackMs, kGazeLevelMs));
    Eye eye = face == Face::Alert ? Eye{3.0 + 0.2, kEyeLine - 0.4, 3.2, 4.8} : Eye{3.0, kEyeLine, 2.0, kEyeHeight};
    if (k > 0) eye = snapped(eye, k);
    if (face == Face::Plain) eye.h += (kEyeShut - eye.h) * std::sin(kPi * seg(t, kBlinkMs, kBlinkEndMs));

    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    const qreal w = kSide * sx, h = kSide * sy, y0 = kFloor - hop - h;
    const QRectF body(16 - w / 2, y0, w, h);
    if (k > 0) {
        drawCrispBody(p, body, kRadius, 1 / k);
    } else {
        const qreal up = hop / 2.5;  // 影子：跳高时变小变淡
        drawShadow(p, 1 - 0.5 * up, 1 - 0.3 * up);
        drawBody(p, body);
    }
    // 眼睛：两只圆角竖条
    p.setBrush(Theme::tokens().onPrimary);
    for (const int side : {-1, 1}) {
        const qreal x = 16 + side * eye.x + 1.2 * gaze, y = y0 + eye.y * sy - 1.0 * gaze;
        if (face == Face::Sad) paintEye(p, x + side * 0.4, y + 1.0, 1.9, 3.6, side * -32.0);
        else paintEye(p, x, y, eye.w, eye.h);
    }
}

qreal devicePixels(const QPainter &p) { return p.device()->devicePixelRatioF(); }

}  // namespace

QRectF bodyRect() { return {kWidth / 2.0 - kSide / 2, kFloor - kSide, kSide, kSide}; }

void paint(QPainter &p, const QPointF &at, qreal scale, qreal ms) {
    p.save();
    p.translate(at);
    p.scale(scale, scale);
    draw(p, ms, Face::Plain, 0);
    p.restore();
}

QRectF inGameBody(const QRectF &tile, qreal dpr) {
    const qreal side = std::round(tile.width() * kSide / 18.0 * dpr) / dpr;  // 身体约占那块方形的 0.83
    const auto snap = [dpr](qreal v) { return std::round(v * dpr) / dpr; };
    return {snap(tile.center().x() - side / 2), snap(tile.center().y() - side / 2), side, side};
}

void paintInGame(QPainter &p, const QRectF &tile, qreal ms, Face face) {
    const QRectF body = inGameBody(tile, devicePixels(p));
    const qreal scale = body.width() / kSide;
    p.save();
    p.translate(body.topLeft() - bodyRect().topLeft() * scale);
    p.scale(scale, scale);
    draw(p, ms, face, scale * devicePixels(p));
    p.restore();
}

void paintInGameBody(QPainter &p, const QRectF &rect, qreal radius) {
    p.setPen(Qt::NoPen);
    drawCrispBody(p, rect, radius, 1 / devicePixels(p));
}

void paintInGameEyes(QPainter &p, const QRectF &body, qreal open) {
    const qreal scale = body.width() / kSide;
    const Eye eye = snapped({3.0, kEyeLine, 2.0, kEyeHeight}, scale * devicePixels(p));
    p.save();
    p.translate(body.center().x(), body.top());
    p.scale(scale, scale);
    p.setPen(Qt::NoPen);
    p.setBrush(Theme::tokens().onPrimary);
    for (const int side : {-1, 1}) paintEye(p, side * eye.x, eye.y, eye.w, kEyeShut + (eye.h - kEyeShut) * open);
    p.restore();
}

}  // namespace HudMascot
