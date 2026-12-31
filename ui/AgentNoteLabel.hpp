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

/// 提示行的字色：平常是次级墨色（走样式表），成功、出错另写调色板。换主题时照当前这一档重算。
inline void applyTone(QLabel *label, Tone tone) {
    if (tone == Tone::Plain) {
        // 上一句写死的颜色先清掉，再挂回角色；本来就是次级墨色时不能清，那是样式表算好的。
        if (label->property(Theme::textRolePropertyName().toUtf8().constData()).isNull()) label->setPalette(QPalette());
        Theme::setTextRole(label, Theme::secondaryTextRoleValue());
        return;
    }
    Theme::setTextRole(label, QString());
    QPalette pal = label->palette();
    pal.setColor(QPalette::WindowText, tone == Tone::Ok ? Theme::okColor(qApp->palette()) : Theme::dangerColor(qApp->palette()));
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
