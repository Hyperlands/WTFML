#pragma once
// 全局、实例和服务端启动设置共用的最大内存滑条与输入框。
// 调用方保留手动值，自动分配的估算只用于展示。
#include "MainWindowPageLayout.hpp"
#include "MemorySlider.hpp"

#include <QHBoxLayout>
#include <QSignalBlocker>
#include <QSpinBox>

namespace MemoryControls {

inline void setLimit(MemorySlider *slider, int capMb) {
    const int minimum = MainWindowUI::memoryMaxMinMb();
    capMb = qMax(minimum, capMb);
    if (slider->minimumMb() == minimum && slider->maximumMb() == capMb) return;
    const QSignalBlocker block(slider);
    slider->setRangeMb(minimum, capMb);
}

inline void addTo(QHBoxLayout *row, MemorySlider *slider, QSpinBox *spin, int capMb, const QString &name) {
    row->setSpacing(12);
    setLimit(slider, capMb);
    slider->setAccessibleName(name);
    slider->setMinimumWidth(0);
    WheelGuard::install(slider);
    row->addWidget(slider, 1);
    spin->setRange(slider->minimumMb(), slider->maximumMb());
    spin->setAccessibleName(name);
    spin->setSingleStep(MainWindowUI::memoryStepMb());
    spin->setSuffix(QStringLiteral(" MB"));
    spin->setFixedWidth(MainWindowPageLayout::kMemorySpinWidth);
    WheelGuard::install(spin);
    row->addWidget(spin);
}

inline void display(MemorySlider *slider, QSpinBox *spin, int mb, bool automatic, bool editable) {
    const QSignalBlocker blockSlider(slider);
    const QSignalBlocker blockSpin(spin);
    // 旧值或脚本可能来自另一台电脑。保留精确数值，滑条仍以本机内存为上限。
    const int shown = mb > 0 ? mb : slider->minimumMb();
    const int minimum = qMin(shown, slider->minimumMb());
    const int maximum = qMax(shown, slider->maximumMb());
    if (spin->minimum() != minimum || spin->maximum() != maximum) spin->setRange(minimum, maximum);
    if (spin->value() != shown) spin->setValue(shown);
    slider->setValueMb(shown);
    if (automatic) {
        if (slider->autoValueMb() != shown) slider->setAutoValueMb(shown);
    } else {
        slider->clearAutoValue();
    }
    slider->setEnabled(editable);
    spin->setEnabled(editable);
}

}  // namespace MemoryControls
