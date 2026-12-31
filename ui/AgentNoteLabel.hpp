/**
 * @file AgentNoteLabel.hpp
 * @brief 智能体设置两页（API 与模型设置、搜索服务）共用的说明行：次级墨色，成功 / 出错时换色。
 */

#pragma once

#include "Theme.hpp"

#include <QApplication>
#include <QLabel>
#include <QPalette>
#include <QString>

namespace AgentNoteLabel {

/// 次要说明字（13px、次级墨色），和设置页行下说明同一档。
inline QLabel *caption(QWidget *parent, const QString &name) {
    auto *label = new QLabel(parent);
    label->setObjectName(name);
    label->setWordWrap(true);
    QFont font = label->font();
    font.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
    label->setFont(font);
    label->setProperty(Theme::textRolePropertyName().toUtf8().constData(), Theme::secondaryTextRoleValue());
    return label;
}

enum class Tone { Plain, Ok, Error };

/// 提示行的字色随主题重算。保留普通提示的次级角色，并显式写入本次主题的字色。
inline void applyTone(QLabel *label, Tone tone) {
    Theme::setTextRole(label, tone == Tone::Plain ? Theme::secondaryTextRoleValue() : QString());
    // Qt 6.8 下重新应用样式后，palette(placeholder-text) 可能仍显示上次的错误色。
    const QPalette appPalette = qApp->palette();
    const QColor ink = tone == Tone::Plain ? appPalette.color(QPalette::PlaceholderText)
                     : tone == Tone::Ok ? Theme::okColor(appPalette) : Theme::dangerColor(appPalette);
    QPalette pal = label->palette();
    pal.setColor(QPalette::WindowText, ink);
    label->setPalette(pal);
}

/// 会变色的提示行：换主题时按 `noteTone` 重算。
inline void setTone(QLabel *label, Tone tone) {
    if (!label->property("noteTone").isValid()) {
        Theme::follow(label, [label] { applyTone(label, Tone(label->property("noteTone").toInt())); });
    }
    label->setProperty("noteTone", int(tone));
    applyTone(label, tone);
}

}  // namespace AgentNoteLabel
