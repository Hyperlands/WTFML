/**
 * @file UpdateGlyph.hpp
 * @brief 更新按钮与文件列表共用的空心上箭头及底线。
 */
#pragma once

#include <QIcon>
#include <QHash>
#include <QPainter>
#include <QPainterPath>

namespace UpdateGlyph {
/// 直接在 @p rect 里按矢量画（不经位图缩放）：和字一样大的小箭头用这个，线不会糊。
/// 线宽至少 1.5px，格子再小笔画也清楚。
inline void paint(QPainter *painter, const QRect &rect, const QColor &color) {
    if (rect.isEmpty()) return;
    const qreal scale = rect.width() / 24.0;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->translate(rect.topLeft());
    painter->scale(scale, scale);
    painter->setPen(QPen(color, qMax<qreal>(2.0, 1.5 / scale), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    QPainterPath path;
    path.moveTo(12, 2);
    path.lineTo(22, 12); path.lineTo(16, 12); path.lineTo(16, 19);
    path.lineTo(8, 19); path.lineTo(8, 12); path.lineTo(2, 12);
    path.closeSubpath();
    path.moveTo(8, 23); path.lineTo(16, 23);
    painter->drawPath(path);
    painter->restore();
}

inline QIcon icon(const QColor &color) {
    static QHash<QRgb, QIcon> cache;
    const QRgb key = color.rgba();
    const auto found = cache.constFind(key);
    if (found != cache.cend()) return found.value();
    QPixmap pixmap(72, 72);
    pixmap.setDevicePixelRatio(3);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    paint(&painter, QRect(0, 0, 24, 24), color);
    painter.end();
    const QIcon result(pixmap);
    if (cache.size() >= 64) cache.clear();
    cache.insert(key, result);
    return result;
}
} // namespace UpdateGlyph
