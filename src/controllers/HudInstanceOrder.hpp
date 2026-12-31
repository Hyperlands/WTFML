/**
 * @file HudInstanceOrder.hpp
 * @brief HUD 小窗实例列表的排序：当前实例 → 收藏 → 最近启动 → 其余。
 *
 * 【为什么单独一层】
 *
 * HUD 列表和主页「切换实例」弹层用的是同一个数据源（`currentFolderInstancePickerRows()`），
 * 但 HUD 只显示一列、按"最可能想开的排在前面"摆。这条次序要是写在主窗口里，验证工程
 * 驱动不了它；写成纯函数以后 `tests/core_modules/HudInstanceOrderTests.cpp` 直接钉。
 *
 * 【为什么不 include `ui/MainWindowUI.hpp`】
 *
 * 行类型 `MainWindowUI::HomePickerInstance` 定义在那个一千多行的界面头里，为了一个排序
 * 把整份界面拖进核心测试不划算，所以按行类型展开成模板：只要四个字段
 * `current` / `favorite` / `recentRank` / `title`。
 */
#pragma once

#include <QCollator>
#include <QList>
#include <QLocale>
#include <QString>

#include <algorithm>

namespace HudInstanceOrder {

namespace detail {

/// 数字段按整数比较。C locale 或 Qt 无 ICU 时使用逐字符比较的后备路径。
inline bool nameLess(const QString &left, const QString &right, QCollator &collator,
                     bool numericCollation) {
    if (!numericCollation) {
        const auto digit = [](QChar ch) { return ch >= QLatin1Char('0') && ch <= QLatin1Char('9'); };
        const auto digits = [&digit](QStringView &value) {
            qsizetype end = 0;
            while (end < value.size() && digit(value[end])) ++end;
            QStringView run = value.first(end);
            value = value.sliced(end);
            while (run.size() > 1 && run.front() == QLatin1Char('0')) run = run.sliced(1);
            return run;
        };
        QStringView a(left);
        QStringView b(right);
        while (!a.isEmpty() && !b.isEmpty()) {
            if (digit(a.front()) && digit(b.front())) {
                const auto leftRun = digits(a);
                const auto rightRun = digits(b);
                if (leftRun.size() != rightRun.size()) return leftRun.size() < rightRun.size();
                const int order = leftRun.compare(rightRun);
                if (order != 0) return order < 0;
            } else {
                if (a.front() != b.front()) return a.front() < b.front();
                a = a.sliced(1);
                b = b.sliced(1);
            }
        }
        if (a.isEmpty() != b.isEmpty()) return a.isEmpty();
        return left < right;
    }
    const int compared = collator.compare(left, right);
    if (compared != 0) {
        return compared < 0;
    }
    return left < right;
}

}  // namespace detail

/**
 * @brief 把一份实例行按 HUD 要的次序摆好。
 *
 * 分段：当前实例 → 收藏 → 最近启动过的 → 其余。每一行只出现一次 —— 当前实例同时是收藏、
 * 收藏同时是最近启动过的，都只进前面那一段。收藏与"其余"两段按名称排；
 * 「最近启动」那一段按 `recentRank` 升序（0 = 最近一次），名次相同保持输入次序。
 *
 * @param rows 行类型只要带 `current`（bool）、`favorite`（bool）、
 *             `recentRank`（int，-1 = 没启动过）、`title`（QString）四个字段。
 *             `MainWindowUI::HomePickerInstance` 就是其中之一。
 */
template <typename Row>
QList<Row> sorted(const QList<Row> &rows) {
    QList<Row> current;
    QList<Row> favorites;
    QList<Row> recent;
    QList<Row> rest;
    for (const Row &row : rows) {
        if (row.current) {
            current.append(row);
        } else if (row.favorite) {
            favorites.append(row);
        } else if (row.recentRank >= 0) {
            recent.append(row);
        } else {
            rest.append(row);
        }
    }

    const QLocale locale;
    // Qt 的 C locale 不支持数字排序。语言环境为 C 时仍按数字段比较版本号。
    QCollator collator(locale == QLocale::c() ? QLocale(QLocale::English) : locale);
    collator.setNumericMode(true);
    const bool numericCollation = collator.compare(QStringLiteral("2"), QStringLiteral("10")) < 0;
    const auto byName = [&collator, numericCollation](const Row &left, const Row &right) {
        return detail::nameLess(left.title, right.title, collator, numericCollation);
    };
    // 当前实例那一段正常只有一行；输入里真出现两个 current 时也给它一个确定次序。
    std::stable_sort(current.begin(), current.end(), byName);
    std::stable_sort(favorites.begin(), favorites.end(), byName);
    std::stable_sort(rest.begin(), rest.end(), byName);
    std::stable_sort(recent.begin(), recent.end(),
                     [](const Row &left, const Row &right) {
                         return left.recentRank < right.recentRank;
                     });

    QList<Row> out;
    out.reserve(rows.size());
    out += current;
    out += favorites;
    out += recent;
    out += rest;
    return out;
}

}  // namespace HudInstanceOrder
