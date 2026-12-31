/**
 * @file CompanionDialogForm.hpp
 * @brief 客户端和服务端共用的配套副本预览。扫描、安装和复制由调用方处理。
 */
#pragma once
#include "ChromeDialog.hpp"
#include "Theme.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

class CompanionDialogForm : public ChromeDialog {
    Q_DECLARE_TR_FUNCTIONS(CompanionDialog)
public:
    CompanionDialogForm(QWidget *parent, bool server, const QString &id, const QString &game,
                        const QString &flavor, const QString &version) : ChromeDialog(parent) {
        setWindowTitle(server ? tr("生成配套服务端") : tr("生成配套客户端"));
        setObjectName(QStringLiteral("companionDialog"));
        resize(700, 570);
        auto *layout = new QVBoxLayout(body());
        layout->setContentsMargins(20, 16, 20, 16);
        layout->setSpacing(10);
        const auto addText = [layout](const QString &text) {
            auto *label = new QLabel(text);
            label->setTextFormat(Qt::PlainText);
            label->setWordWrap(true);
            layout->addWidget(label);
            return label;
        };
        addText(tr("原实例「%1」会保留。新副本使用 Minecraft %2 · %3 %4。")
                    .arg(id, game, flavor, version));
        auto *form = new QFormLayout;
        layout->addLayout(form);
        name = new QLineEdit;
        name->setObjectName(QStringLiteral("companionName"));
        form->addRow(tr("副本名称"), name);
        world = new QComboBox;
        world->setObjectName(QStringLiteral("companionWorld"));
        world->addItem(tr("不复制存档"));
        form->addRow(tr("存档"), world);
        config = new QCheckBox(tr("复制常用模组配置（跳过疑似含凭据的文件）"));
        Theme::markSwitch(config);
        config->setObjectName(QStringLiteral("companionConfig"));
        config->setEnabled(false);
        layout->addWidget(config);
        count = addText(tr("正在识别模组和存档…"));
        tree = new QTreeWidget;
        tree->setObjectName(QStringLiteral("companionMods"));
        tree->setRootIsDecorated(false);
        tree->setUniformRowHeights(true);
        tree->setColumnCount(3);
        tree->setHeaderLabels({tr("模组文件"), tr("建议"), tr("判断依据")});
        tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        tree->setColumnWidth(2, 245);
        layout->addWidget(tree, 1);
        review = new QCheckBox(tr("只看待确认项"));
        Theme::markSwitch(review);
        connect(review, &QCheckBox::toggled, this, [this](bool only) {
            for (int i = 0; i < tree->topLevelItemCount(); ++i) {
                auto *item = tree->topLevelItem(i);
                item->setHidden(only && !item->data(0, Qt::UserRole).toBool());
            }
        });
        review->setEnabled(false);
        layout->addWidget(review);
        addText(tr("已禁用和仅适用于另一端的模组会跳过。待确认项默认不复制，请核对模组依赖。"));
        status = addText({});
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        start = buttons->addButton(tr("创建副本"), QDialogButtonBox::AcceptRole);
        start->setObjectName(QStringLiteral("companionCreate"));
        Theme::markButton(start, Theme::ButtonKind::Primary);
        Theme::markButton(buttons->button(QDialogButtonBox::Cancel), Theme::ButtonKind::Neutral);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        layout->addWidget(buttons);
    }

protected:
    QCheckBox *review = nullptr;
    QLineEdit *name = nullptr;
    QComboBox *world = nullptr;
    QCheckBox *config = nullptr;
    QTreeWidget *tree = nullptr;
    QLabel *status = nullptr;
    QLabel *count = nullptr;
    QPushButton *start = nullptr;
};
