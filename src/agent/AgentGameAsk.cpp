/**
 * @file AgentGameAsk.cpp
 * @brief 游戏内提问的现场行（见 .hpp）。
 */

#include "AgentGameAsk.hpp"

#include <QJsonValue>
#include <QStringList>

#include <initializer_list>

namespace {

/// 第一次出现的非空字符串：模组与 `game.context` 的字段名不完全一样（`minecraft` /
/// `minecraftVersion` / `version` 都是版本），这里按顺序取第一个有的。
QString firstString(const QJsonObject &object, std::initializer_list<const char *> keys) {
    for (const char *key : keys) {
        const QString value = object.value(QString::fromLatin1(key)).toString().trimmed();
        if (!value.isEmpty()) return value;
    }
    return {};
}

}  // namespace

QString AgentGameAsk::contextLine(const QJsonObject &context) {
    if (context.isEmpty()) return {};
    QStringList parts;
    const QString minecraft = firstString(context, {"minecraft", "minecraftVersion", "version"});
    if (!minecraft.isEmpty()) parts.append(QStringLiteral("minecraft=%1").arg(minecraft));
    const QString loader = firstString(context, {"loader"});
    if (!loader.isEmpty()) {
        const QString loaderVersion = firstString(context, {"loaderVersion"});
        parts.append(loaderVersion.isEmpty()
                         ? QStringLiteral("loader=%1").arg(loader)
                         : QStringLiteral("loader=%1 %2").arg(loader, loaderVersion));
    }
    const QString dimension = firstString(context, {"dimension"});
    if (!dimension.isEmpty()) parts.append(QStringLiteral("dimension=%1").arg(dimension));
    const QJsonObject held = context.value(QStringLiteral("heldItem")).toObject();
    const QString heldId = held.value(QStringLiteral("id")).toString().trimmed();
    if (!heldId.isEmpty()) {
        const QString heldName = held.value(QStringLiteral("name")).toString().trimmed();
        const int count = held.value(QStringLiteral("count")).toInt(1);
        QString text = heldName.isEmpty()
                           ? heldId
                           : QStringLiteral("%1 (%2)").arg(heldId, heldName);
        if (count > 1) text += QStringLiteral(" x%1").arg(count);
        parts.append(QStringLiteral("held=%1").arg(text));
    }
    const QJsonValue multiplayer = context.value(QStringLiteral("multiplayer"));
    if (multiplayer.isBool()) {
        parts.append(QStringLiteral("multiplayer=%1")
                         .arg(multiplayer.toBool() ? QStringLiteral("true")
                                                   : QStringLiteral("false")));
    }
    const QJsonObject viewing = context.value(QStringLiteral("viewingStep")).toObject();
    if (!viewing.isEmpty()) {
        parts.append(QStringLiteral("viewing step %1: %2")
                         .arg(viewing.value(QStringLiteral("number")).toInt())
                         .arg(viewing.value(QStringLiteral("title")).toString().simplified()));
    }
    if (parts.isEmpty()) return {};
    // 固定英文、不走翻译：只进 `modelContext`，不进用户气泡。
    return QStringLiteral("In-game context reported by the game: %1.")
        .arg(parts.join(QStringLiteral(", ")));
}
