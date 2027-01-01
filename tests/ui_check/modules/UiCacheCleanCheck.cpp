#include "Support.hpp"

#include "MainWindowUI.hpp"
#include "StoragePage.hpp"
#include "operations/LauncherCacheJanitor.hpp"
#include "settings/LauncherSettings.hpp"

#include <QCheckBox>
#include <QMainWindow>
#include <QSet>

// 设置「启动器数据」那一组（#519）：
// 1. 存储空间页的普通清理和恢复数据分组，只有选中的类别需要确认。
// 2. 新加的「自动清理旧备份」开关：摆在哪、是不是那一套开关的样子、默认开、存得下来。
//
// 真正弹框那一半在 MainWindow（要覆盖层与后台扫描），这一层只钉「怎么分堆」和「摆出来的是什么」。
int UiCacheCleanCheck() {
    using LauncherCacheJanitor::Category;
    using LauncherCacheJanitor::Item;
    using LauncherCacheJanitor::PromptPlan;

    // ---------- 分堆：一堆问一次 ----------
    QList<Item> items;
    const auto add = [&items](Category category, bool reclaimable, const QString &id, qint64 bytes) {
        Item item;
        item.category = category;
        item.id = id;
        item.path = QStringLiteral("/x/") + id;
        item.bytes = bytes;
        item.reclaimable = reclaimable;
        if (!reclaimable) item.reason = QStringLiteral("原因");
        items.append(item);
    };
    add(Category::AgentWorkspace, true, QStringLiteral("ws"), 10);
    add(Category::StaleStaging, true, QStringLiteral("staging"), 20);
    add(Category::OldReport, true, QStringLiteral("report"), 30);
    add(Category::InstanceSnapshot, true, QStringLiteral("snapshot-user"), 40);
    add(Category::InstanceSnapshot, true, QStringLiteral("snapshot-auto"), 50);
    add(Category::AgentFilesBackup, true, QStringLiteral("files-1"), 60);
    add(Category::AgentFilesBackup, true, QStringLiteral("files-2"), 70);
    add(Category::UpgradeRollback, true, QStringLiteral("rollback"), 80);
    add(Category::InstanceSnapshot, false, QStringLiteral("snapshot-blocked"), 90);
    add(Category::AgentFilesBackup, false, QStringLiteral("files-blocked"), 100);
    add(Category::OldReport, false, QStringLiteral("report-blocked"), 110);

    const PromptPlan plan = LauncherCacheJanitor::planForPrompt(items);
    check(plan.safe.size() == 3 && plan.snapshots.size() == 2 && plan.filesBackups.size() == 2 &&
              plan.rollback.size() == 1,
          "清理缓存：可回收的按类别分成四堆（工作区 / 暂存 / 报告、实例快照、智能体文件备份、升级回滚数据）",
          QStringLiteral("%1/%2/%3/%4")
              .arg(plan.safe.size()).arg(plan.snapshots.size())
              .arg(plan.filesBackups.size()).arg(plan.rollback.size()));
    bool pure = true;
    for (const Item &item : plan.safe) {
        pure = pure && (item.category == Category::AgentWorkspace ||
                        item.category == Category::StaleStaging ||
                        item.category == Category::OldReport);
    }
    for (const Item &item : plan.snapshots) pure = pure && item.category == Category::InstanceSnapshot;
    for (const Item &item : plan.filesBackups) pure = pure && item.category == Category::AgentFilesBackup;
    for (const Item &item : plan.rollback) pure = pure && item.category == Category::UpgradeRollback;
    check(pure, "清理缓存：每一堆里只有自己那一类（两类备份各问各的，不混进别的堆）");

    const QList<QList<Item>> order = plan.order();
    check(order.size() == 4 && order.at(0).size() == 3 && order.at(1).size() == 2 &&
              order.at(2).size() == 2 && order.at(3).size() == 1 &&
              order.at(1).constFirst().id == QStringLiteral("snapshot-user") &&
              order.at(2).constFirst().id == QStringLiteral("files-1"),
          "清理缓存：行的次序是 工作区 / 暂存 / 报告 → 实例快照 → 智能体文件备份 → 升级回滚数据");

    check(plan.skipped.size() == 2 && plan.skipped.at(0).id == QStringLiteral("snapshot-blocked") &&
              plan.skipped.at(1).id == QStringLiteral("files-blocked") &&
              !plan.skipped.at(0).reason.isEmpty(),
          "清理缓存：两类备份里没被认出的那几份单独进「未清理」并带原因，别的类别的不进");

    const PromptPlan empty = LauncherCacheJanitor::planForPrompt({});
    check(empty.order().size() == 4 && empty.skipped.isEmpty(),
          "清理缓存：一样都没有时四堆都是空的");

    // ---------- 两个新类别有名字，且和旧的不重样 ----------
    {
        const QStringList labels{LauncherCacheJanitor::categoryLabel(Category::AgentWorkspace),
                                 LauncherCacheJanitor::categoryLabel(Category::UpgradeRollback),
                                 LauncherCacheJanitor::categoryLabel(Category::StaleStaging),
                                 LauncherCacheJanitor::categoryLabel(Category::OldReport),
                                 LauncherCacheJanitor::categoryLabel(Category::InstanceSnapshot),
                                 LauncherCacheJanitor::categoryLabel(Category::AgentFilesBackup)};
        check(!labels.contains(QString()) && QSet<QString>(labels.begin(), labels.end()).size() == 6,
              "清理缓存：六个类别各有各的名字", labels.join(QLatin1Char('|')));
    }

    {
        StoragePage page(QStringLiteral("game"));
        page.setUsage(StoragePage::Temporary, 1, QStringLiteral("128 MB"));
        page.setUsage(StoragePage::Snapshots, 0, QStringLiteral("0 B"));
        check(page.rows[StoragePage::Temporary].action->isEnabled() &&
                  !page.rows[StoragePage::Snapshots].action->isEnabled() &&
                  !page.rows[StoragePage::Files].action->isEnabled() &&
                  !page.rows[StoragePage::Rollback].action->isEnabled(),
              "临时文件的清理入口与三类恢复数据互相独立");
        page.setUsage(StoragePage::Rollback, 1, QStringLiteral("1 GB"));
        page.setBusy(QStringLiteral("…"));
        check(!page.refresh->isEnabled() && !page.rows[StoragePage::Temporary].action->isEnabled() &&
                  !page.rows[StoragePage::Rollback].action->isEnabled(),
              "重新统计或清理中不允许使用上一份清单");
    }

    // ---------- 「自动清理旧备份」那一行 ----------
    {
        QMainWindow window;
        MainWindowUI ui(&window);
        window.resize(1280, 800);
        window.show();
        QApplication::processEvents();
        ui.getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
        QApplication::processEvents();
        QWidget *settingsPage = ui.getTabWidget()->widget(MainWindowUI::settingsTabIndex());

        QCheckBox *autoClean = ui.getAutoCleanProgramBackupsCheck();
        check(autoClean != nullptr &&
                  autoClean->objectName() == QStringLiteral("autoCleanProgramBackupsCheck"),
              "启动器数据：那一组里有「自动清理旧备份」这个勾选框");
        check(autoClean != nullptr && settingsPage != nullptr && autoClean->isVisibleTo(settingsPage),
              "启动器数据：停在设置页时它看得见");
        check(autoClean != nullptr && autoClean->property("wtfmlSwitch").toBool() &&
                  autoClean->width() == 40 && autoClean->height() == 22,
              "启动器数据：它画成那一套开关的样子（不是 Qt 默认的勾选框）");
        check(autoClean != nullptr &&
                  autoClean->accessibleDescription().contains(QStringLiteral("7 天")),
              "启动器数据：说明里写清了「超过 7 天」这个条件",
              autoClean != nullptr ? autoClean->accessibleDescription() : QString());
        check(autoClean != nullptr && !autoClean->isChecked(),
              "启动器数据：控件自己默认不勾（勾不勾由 MainWindow 灌盘上那一份）");
    }

    // ---------- 默认开、存得下来 ----------
    {
        LauncherSettings settings;
        check(settings.autoCleanProgramBackups(),
              "自动清理旧备份：出厂默认开（程序自己做的旧备份启动时清）");
        settings.setAutoCleanProgramBackups(false);
        LauncherSettings reloaded;
        check(!settings.autoCleanProgramBackups() && !reloaded.autoCleanProgramBackups(),
              "自动清理旧备份：关掉立刻落盘，重开读回来还是关");
        settings.setAutoCleanProgramBackups(true);
        LauncherSettings reloadedAgain;
        check(settings.autoCleanProgramBackups() && reloadedAgain.autoCleanProgramBackups(),
              "自动清理旧备份：再打开同样落盘，重开读回来是开");
    }
    return 0;
}
