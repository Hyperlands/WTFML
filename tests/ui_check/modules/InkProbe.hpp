/**
 * @file InkProbe.hpp
 * @brief 量控件真正画出来的字色：样式表在绘制时才定色，只看调色板会漏掉「写了却没生效」。
 */

#pragma once

#include <QColor>
#include <QImage>
#include <QString>
#include <QWidget>

/// 实际画出来的字色：只画控件本身（不铺底）到透明图上，取最不透明的那个像素（抗锯齿边上半透明，笔画中间才是原色）。
inline QColor inkOf(QWidget *w) {
    QImage canvas(w->size(), QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);
    w->render(&canvas, QPoint(), QRegion(), QWidget::DrawChildren);
    const QImage img = canvas.convertToFormat(QImage::Format_ARGB32);
    QRgb best = 0;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            if (qAlpha(img.pixel(x, y)) > qAlpha(best)) best = img.pixel(x, y);
    return QColor::fromRgba(best);
}

inline bool sameColor(const QColor &a, const QColor &b) {
    return qAbs(a.red() - b.red()) <= 16 && qAbs(a.green() - b.green()) <= 16 && qAbs(a.blue() - b.blue()) <= 16;
}

inline QString rgbText(const QColor &c) { return QStringLiteral("(%1,%2,%3)").arg(c.red()).arg(c.green()).arg(c.blue()); }
