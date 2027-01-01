/**
 * @file StoragePage.hpp
 * @brief 存储空间页。每一行只操作自己这一类，恢复数据没有批量清理入口。
 */
#pragma once

#include "SettingsPageParts.hpp"
#include "Theme.hpp"

#include <QCoreApplication>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

class StoragePage final : public QDialog {
    Q_DECLARE_TR_FUNCTIONS(StoragePage)
public:
    enum Kind { Appearance, Temporary, Snapshots, Files, Rollback, Count };
    struct Row {
        QLabel *size;
        QPushButton *action;
    };

    explicit StoragePage(const QString &folder) {
        setObjectName(QStringLiteral("storagePage"));
        auto *root = new QHBoxLayout(this);
        root->setContentsMargins(0, 4, 0, 20);
        auto *body = new QWidget(this);
        body->setMaximumWidth(SettingsParts::kFormMaxWidth);
        root->addStretch(1);
        root->addWidget(body, 1000);
        root->addStretch(1);
        auto *form = new QVBoxLayout(body);
        form->setContentsMargins(0, 0, 0, 0);
        form->setSpacing(16);
        auto *path = new QLabel(body);
        path->setTextFormat(Qt::PlainText);
        path->setWordWrap(true);
        path->setText(tr("游戏目录 · %1").arg(folder));
        form->addWidget(path);
        auto *common = new SettingsParts::SettingsGroup(tr("缓存和临时文件"), body);
        form->addWidget(common);
        refresh = new QPushButton(tr("重新统计"), common);
        Theme::markButton(refresh, Theme::ButtonKind::Ghost);
        common->setHeaderAction(refresh);
        const auto add = [this](SettingsParts::SettingsGroup *group, Kind kind, const QString &key,
                                const QString &title, const QString &help) {
            auto *box = new QWidget(group);
            auto *line = new QHBoxLayout(box);
            line->setContentsMargins(0, 0, 0, 0);
            line->setSpacing(12);
            auto &row = rows[kind];
            row.size = new QLabel(box);
            row.size->setObjectName(key + QStringLiteral("Size"));
            line->addWidget(row.size);
            const bool recovery = kind >= Snapshots;
            row.action = new QPushButton(recovery ? tr("删除…") : tr("清理…"), box);
            row.action->setObjectName(key);
            row.action->setAccessibleName(tr("%1 · %2").arg(title, row.action->text()));
            Theme::markButton(row.action, recovery ? Theme::ButtonKind::Danger : Theme::ButtonKind::Neutral);
            line->addWidget(row.action);
            group->addRow({title, help, {}, SettingsParts::Placement::Natural, {}}, box);
        };
        add(common, Appearance, QStringLiteral("storageAppearance"), tr("外观、图标和服务器状态"),
            tr("保留手动导入的皮肤。联网外观缓存由启动器共用。"));
        add(common, Temporary, QStringLiteral("storageTemporary"), tr("临时文件和旧报告"),
            tr("已结束的智能体工作区副本、过期暂存和旧操作报告。"));
        breakdown = new QPlainTextEdit(body);
        breakdown->setObjectName(QStringLiteral("storageTemporaryBreakdown"));
        breakdown->setAccessibleName(tr("临时文件和旧报告"));
        breakdown->setReadOnly(true);
        form->addWidget(breakdown);
        auto *recovery = new SettingsParts::SettingsGroup(tr("恢复数据"), body);
        form->addWidget(recovery);
        add(recovery, Snapshots, QStringLiteral("storageSnapshots"), tr("实例快照"),
            tr("删除后无法还原这些快照。世界备份会保留。"));
        add(recovery, Files, QStringLiteral("storageFiles"), tr("智能体文件备份"),
            tr("删除后无法撤销对应的文件修改。"));
        add(recovery, Rollback, QStringLiteral("storageRollback"), tr("升级回滚数据"),
            tr("删除后无法回滚对应的实例升级。"));
        skipped = new QPushButton(body);
        Theme::markButton(skipped, Theme::ButtonKind::Ghost);
        form->addWidget(skipped, 0, Qt::AlignLeft);
        status = new QLabel(body);
        status->setTextFormat(Qt::PlainText);
        status->setWordWrap(true);
        form->addWidget(status);
        form->addStretch(1);
        setBusy(tr("正在统计可清理的空间…"));
    }

    void setBusy(const QString &message) {
        status->setText(message);
        refresh->setEnabled(false);
        breakdown->hide();
        skipped->hide();
        for (const Row &row : rows) {
            row.action->setEnabled(false);
            row.size->setText(QStringLiteral("…"));
        }
    }

    void setUsage(Kind kind, qsizetype count, const QString &size) {
        const Row &row = rows[kind];
        row.size->setText(count ? tr("%1 项 · %2").arg(count).arg(size) : tr("无可清理项"));
        row.action->setEnabled(count > 0);
        row.action->setAccessibleDescription(row.size->text());
    }

    Row rows[Count]{};
    QPlainTextEdit *breakdown;
    QPushButton *refresh;
    QPushButton *skipped;
    QLabel *status;
};
