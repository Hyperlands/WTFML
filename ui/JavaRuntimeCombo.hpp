/**
 * @file JavaRuntimeCombo.hpp
 * @brief 客户端和服务端共用的 Java 选择框。列表标明主版本，编辑框只保存路径。
 */
#pragma once

#include "ElidedLabel.hpp"
#include "SettingsPageParts.hpp"
#include <QComboBox>
#include <QDir>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QMap>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace JavaRuntimeCombo {
inline constexpr int Follow = 0;
inline constexpr int Automatic = 1;

// 选择和显示各占一列。手动输入单独占下一行，长路径不挤压版本选择框和浏览按钮。
inline QLabel *addPathControls(QVBoxLayout *column, QHBoxLayout *row, QComboBox *combo,
                               QLineEdit *edit, QPushButton *browse) {
    combo->setFixedWidth(SettingsParts::kControlColumn);
    auto *summary = new ElidedLabel;
    summary->setObjectName(combo->objectName() + QStringLiteral("PathSummary"));
    summary->setTextFormat(Qt::PlainText);
    summary->setElideMode(Qt::ElideMiddle);
    summary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row->addWidget(summary, 1);
    auto *editor = new QWidget;
    auto *line = new QHBoxLayout(editor);
    line->setContentsMargins(0, 0, 0, 0);
    line->addWidget(edit, 1);
    line->addWidget(browse);
    column->addWidget(editor);
    editor->hide();
    return summary;
}

inline void showChoice(QComboBox *combo, QLineEdit *edit, QLabel *summary, const QString &global) {
    const bool custom = combo->currentIndex() == combo->count() - 1;
    edit->parentWidget()->setVisible(custom);
    const QString value = combo->currentIndex() == Follow ? global
                          : custom ? QString() : combo->currentData().toString();
    summary->setText(QDir::toNativeSeparators(value));
    summary->setToolTip(summary->text());
}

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
    const bool editing = combo->count() > 0 && combo->currentIndex() == combo->count() - 1 &&
                         (edit->text().isEmpty() || edit->hasFocus());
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
    if (editing) combo->setCurrentIndex(combo->count() - 1);
    else select(combo, edit->text(), wasAutomatic);
}
}  // namespace JavaRuntimeCombo
