/**
 * @file MultiplayerParts.hpp
 * @brief 联机页几处共用的小部件与文字工具：步骤标记、状态徽章、着色文字。只给 `Multiplayer*.cpp` 用。
 */
#pragma once

#include "AgentPageParts.hpp"
#include "Theme.hpp"
#include "network/MultiplayerSession.hpp"

#include <QCoreApplication>
#include <QLabel>
#include <QWidget>

#include <functional>

class QVariantAnimation;

namespace MultiplayerParts {

/// 步骤前面的标记：等待 = 空心圈，进行中 = 呼吸的实心点，完成 = 勾，失败 = 叉。
class StepMark final : public QWidget {
public:
    enum class Mark { Pending, Active, Done, Failed };
    explicit StepMark(QWidget *parent);
    void setMark(Mark mark);
    Mark mark() const { return m_mark; }

protected:
    void paintEvent(QPaintEvent *) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void syncPulse();
    Mark m_mark = Mark::Pending;
    QVariantAnimation *m_pulse = nullptr;
};

/// 7px 状态点。
class StatusDot final : public QWidget {
public:
    explicit StatusDot(QWidget *parent);
    void setTone(Theme::BadgeTone tone);

protected:
    void paintEvent(QPaintEvent *) override;

private:
    Theme::BadgeTone m_tone = Theme::BadgeTone::Neutral;
};

/// 会换颜色的徽章：样子同 Theme::markBadge，那一个登记后不能换档。
class ToneBadge final : public QLabel {
public:
    explicit ToneBadge(QWidget *parent);
    void show(const QString &text, Theme::BadgeTone tone);

private:
    void apply();
    Theme::BadgeTone m_tone = Theme::BadgeTone::Neutral;
};

/// 语义色当字色用时的取值。
QColor toneInk(Theme::BadgeTone tone);
/// 字色跟主题走。
void tint(QWidget *widget, std::function<QColor()> ink);
QLabel *label(QWidget *parent, const QString &text, int px = 14, int weight = QFont::Normal);
QLabel *caption(QWidget *parent, const QString &text = QString());
QFont monoFont(int px, int weight = QFont::Normal);

QString memberName(const QString &name);
/// 连接方式：直连 / 已连接 / 连接中 / 已断开；自己写「本机」。
QString linkText(Network::LinkMode link);
QString latencyText(qint64 ms);

}  // namespace MultiplayerParts
