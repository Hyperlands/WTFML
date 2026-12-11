#include "Support.hpp"
#include "HomeQuickLimit.hpp"
// 主页实例带的收起 / 展开：开合 → 设置里的 Home/QuickCollapsed 跟着变；两个数量的上限按新张数夹紧。
// 点选中的页签开合由 ui_check 的 ui-refresh 测；这里只管落盘。
int MwHomeQuickCollapseChecks(MainWindow &window) {
    check(!LauncherSettings().homeQuickCollapsed(), "收起状态默认是展开");
    // 出厂默认：两项数量都是 0 = 设置页显示「隐藏」，主页实例带默认不摆卡片。
    // 先把盘上那两项清掉，读到的才是真正没存过的默认档。
    {
        QSettings raw;
        raw.remove(QStringLiteral("Home/FavoriteCount"));
        raw.remove(QStringLiteral("Home/RecentCount"));
    }
    check(LauncherSettings().homeFavoriteCount() == 0 && LauncherSettings().homeRecentCount() == 0,
          "收藏 / 上次游玩的数量出厂默认是 0（显示「隐藏」）",
          QStringLiteral("%1 / %2")
              .arg(LauncherSettings().homeFavoriteCount())
              .arg(LauncherSettings().homeRecentCount()));
    window.ui()->setHomeQuickCollapsed(true);
    QApplication::processEvents();
    check(LauncherSettings().homeQuickCollapsed(), "收起后，设置里记着「已收起」（另起一个读盘者读到的）");
    window.ui()->setHomeQuickCollapsed(false);
    QApplication::processEvents();
    check(!LauncherSettings().homeQuickCollapsed(), "再点一次展开，设置里的状态跟着回去");

    {
        LauncherSettings seed;
        seed.setHomeFavoriteCount(99);
        seed.setHomeRecentCount(99);
    }
    check(LauncherSettings().homeFavoriteCount() == kHomeQuickMaxCount &&
              LauncherSettings().homeRecentCount() == kHomeQuickMaxCount,
          "收藏 / 上次游玩的数量按上限夹紧",
          QString::number(LauncherSettings().homeFavoriteCount()));
    {
        QSettings raw;
        raw.setValue(QStringLiteral("Home/FavoriteCount"), 5);
        raw.setValue(QStringLiteral("Home/RecentCount"), 5);
    }
    check(LauncherSettings().homeFavoriteCount() == kHomeQuickMaxCount &&
              LauncherSettings().homeRecentCount() == kHomeQuickMaxCount,
          "旧版存过的 5 读回来变成新的上限");
    return 0;
}
