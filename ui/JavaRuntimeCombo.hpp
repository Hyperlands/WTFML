/**
 * @file JavaRuntimeCombo.hpp
 * @brief 客户端和服务端共用的 Java 选择框。列表标明主版本，编辑框只保存路径。
 */
#pragma once

#include <QComboBox>
#include <QDir>
#include <QLineEdit>
#include <QMap>
#include <QSignalBlocker>

namespace JavaRuntimeCombo {
inline constexpr int Follow = 0;
inline constexpr int Automatic = 1;

// 前两项固定，发现的每个运行时以完整路径为值，最后一项允许输入未扫描到的路径。
inline void select(QComboBox *combo, const QString &path, bool automatic) {
    const QSignalBlocker block(combo);
    int index = automatic ? Automatic : Follow;
    if (!path.isEmpty()) {
        index = combo->findData(QDir::fromNativeSeparators(path));
        if (index < 0) index = combo->count() - 1;
    }
    combo->setCurrentIndex(index);
}

inline void applyChoice(QComboBox *combo, QLineEdit *edit, const QString &global) {
    if (combo->currentIndex() != combo->count() - 1) {
        edit->setText(combo->currentData().toString());
        edit->setCursorPosition(0);
    }
    edit->setPlaceholderText(combo->currentIndex() == Automatic ? combo->itemText(Automatic) : global);
}

inline void fill(QComboBox *combo, const QLineEdit *edit, const QMap<int, QStringList> &choices,
                 const QString &follow, const QString &automatic, const QString &custom) {
    // 扫描返回时用户可能正在输入。只替换下拉项，不碰编辑框的文字、选区或光标。
    const bool wasAutomatic = combo->currentIndex() == Automatic;
    const bool wasManual = combo->currentIndex() > Automatic;
    const QSignalBlocker block(combo);
    combo->clear();
    combo->addItem(follow);
    combo->addItem(automatic);
    for (auto it = choices.cend(); it != choices.cbegin();) {
        --it;
        int number = 0;
        for (const QString &path : it.value()) {
            QString label = QStringLiteral("Java %1").arg(it.key());
            if (it.value().size() > 1) label += QStringLiteral(" · %1").arg(++number);
            combo->addItem(label, QDir::fromNativeSeparators(path));
            combo->setItemData(combo->count() - 1, QDir::toNativeSeparators(path), Qt::ToolTipRole);
        }
    }
    combo->addItem(custom);
    if (wasManual && edit->text().isEmpty()) combo->setCurrentIndex(combo->count() - 1);
    else select(combo, edit->text(), wasAutomatic);
}
}  // namespace JavaRuntimeCombo
