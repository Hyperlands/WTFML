/**
 * @file JvmMemoryHint.hpp
 * @brief 全局和实例内存设置都要显示实际覆盖内存的参数来源，避免把其他 JVM 参数带进提示。
 */
#pragma once

#include "JvmMemoryArgs.hpp"
#include "Theme.hpp"

#include <QCoreApplication>
#include <QFont>
#include <QLabel>
#include <QVariant>

namespace JvmMemoryHint {

inline QLabel *create(QWidget *parent, const QString &name) {
    auto *label = new QLabel(parent);
    label->setObjectName(name);
    label->setWordWrap(true);
    label->setTextFormat(Qt::PlainText);
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto font = label->font();
    font.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
    label->setFont(font);
    label->setProperty(Theme::textRolePropertyName().toUtf8().constData(), Theme::secondaryTextRoleValue());
    label->hide();
    return label;
}

inline void update(QLabel *label, const QString &extra, bool custom, const QStringList &append = {}) {
    // 追加参数一行就是一项，不能再按空格拆。最大和初始内存各自取最后一次指定的值。
    const auto base = JvmMemoryArgs::parse(JvmMemoryArgs::split(extra));
    const auto tail = JvmMemoryArgs::parse(append);
    const auto source = [custom](bool appended) {
        if (appended) return QCoreApplication::translate("JvmMemoryHint", "追加 JVM 参数");
        return custom ? QCoreApplication::translate("JvmMemoryHint", "实例额外参数")
                      : QCoreApplication::translate("JvmMemoryHint", "全局额外参数");
    };
    QStringList lines;
    if (base.hasXmx || tail.hasXmx) {
        const int mb = tail.hasXmx ? tail.xmxMb : base.xmxMb;
        lines << (mb > 0
            ? QCoreApplication::translate("JvmMemoryHint", "最大内存（-Xmx）优先采用%1中的 %2 MB。").arg(source(tail.hasXmx)).arg(mb)
            : QCoreApplication::translate("JvmMemoryHint", "最大内存（-Xmx）由%1指定，请检查参数值。").arg(source(tail.hasXmx)));
    }
    if (base.hasXms || tail.hasXms) {
        const int mb = tail.hasXms ? tail.xmsMb : base.xmsMb;
        lines << (mb > 0
            ? QCoreApplication::translate("JvmMemoryHint", "初始内存（-Xms）优先采用%1中的 %2 MB。").arg(source(tail.hasXms)).arg(mb)
            : QCoreApplication::translate("JvmMemoryHint", "初始内存（-Xms）由%1指定，请检查参数值。").arg(source(tail.hasXms)));
    }
    label->setText(lines.join(QLatin1Char('\n')));
    label->setVisible(!lines.isEmpty());
}

}  // namespace JvmMemoryHint
