#pragma once
#include <QRect>
#include <QSize>
#include <algorithm>

namespace PopupPlacement {
// Work entirely in logical screen coordinates, including negative-origin monitors.
// Prefers above the anchor; preferBelow = true flips the preference (the HUD panel that hangs under its bar).
inline QRect around(const QRect &anchor, QSize size, QRect available, bool preferBelow = false, int gap = 6) {
    available.adjust(8, 8, -8, -8);
    if (available.isEmpty()) return QRect(anchor.topLeft(), size);
    size.setWidth(qBound(1, size.width(), available.width()));
    size.setHeight(qBound(1, size.height(), available.height()));
    const int above = anchor.top() - gap - size.height();
    const int below = anchor.bottom() + 1 + gap;
    int y = above;
    if (preferBelow) {
        y = below;
        if (below + size.height() - 1 > available.bottom()
            && (above >= available.top() || anchor.top() - available.top() > available.bottom() - below)) y = above;
    } else if (above < available.top()) {
        if (below + size.height() - 1 <= available.bottom()
            || available.bottom() - below > anchor.top() - available.top()) y = below;
    }
    return QRect(QPoint(std::clamp(anchor.left(), available.left(), available.right() - size.width() + 1),
        std::clamp(y, available.top(), available.bottom() - size.height() + 1)), size);
}
}
