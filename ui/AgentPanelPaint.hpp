/**
 * @file AgentPanelPaint.hpp
 * @brief 智能体页的"软面板"：比底稍亮一层的圆角面，四边不描线（UI 7d）。
 */
#pragma once

#include "Theme.hpp"

#include <QPainter>
#include <QWidget>

inline void paintAgentSoftPanel(QWidget *widget, qreal radius = 12) {
    QPainter p(widget);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(255, 255, 255, Theme::isDark() ? 16 : 120));
    p.drawRoundedRect(QRectF(widget->rect()), radius, radius);
}
