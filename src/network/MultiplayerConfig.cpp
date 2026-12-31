/**
 * @file MultiplayerConfig.cpp
 * @brief 联机设置读写与取值修正。
 */

#include "MultiplayerConfig.hpp"

#include <QRegularExpression>
#include <QSettings>

namespace Network {
namespace {

constexpr auto kAccessMode = "Multiplayer/DefaultAccessMode";
constexpr auto kMaxPlayers = "Multiplayer/DefaultMaxPlayers";
constexpr auto kAutoClose = "Multiplayer/AutoCloseOnGameExit";
constexpr auto kBroadcastWorldName = "Multiplayer/BroadcastWorldName";
constexpr auto kPortRange = "Multiplayer/LocalMapPortRange";
constexpr auto kDiscoveryNode = "Multiplayer/DiscoveryNode";

bool looksLikePortRange(const QString &range) {
    static const QRegularExpression pattern(QStringLiteral("^\\d{2,5}-\\d{2,5}$"));
    if (!pattern.match(range).hasMatch()) return false;
    const auto parts = range.split(QLatin1Char('-'));
    if (parts.size() != 2) return false;
    const int first = parts.at(0).toInt();
    const int last = parts.at(1).toInt();
    return first > 0 && first <= 65535 && last >= first && last <= 65535;
}

bool looksLikeDiscoveryNode(const QString &node) {
    if (node == QStringLiteral("auto")) return true;
    return node.startsWith(QStringLiteral("https://")) || node.startsWith(QStringLiteral("http://"));
}

}  // namespace

QStringList MultiplayerConfig::discoveryNodes() const {
    if (discoveryNode != QStringLiteral("auto")) return {discoveryNode};
    // 与陶瓦相同的公共节点：两边至少要有同一个节点才能互相发现。
    return {QStringLiteral("https://etnode.zkitefly.eu.org/node1"),
            QStringLiteral("https://etnode.zkitefly.eu.org/node2")};
}

std::pair<quint16, quint16> MultiplayerConfig::localPortRange() const {
    if (!looksLikePortRange(localMapPortRange)) return {25565, 25665};
    const auto parts = localMapPortRange.split(QLatin1Char('-'));
    return {parts.at(0).toUShort(), parts.at(1).toUShort()};
}

void MultiplayerConfigStore::load() {
    QSettings settings;
    m_config.defaultAccessMode =
        settings.value(QString::fromLatin1(kAccessMode), m_config.defaultAccessMode).toString();
    m_config.defaultMaxPlayers =
        settings.value(QString::fromLatin1(kMaxPlayers), m_config.defaultMaxPlayers).toInt();
    m_config.broadcastWorldName = settings.value(QString::fromLatin1(kBroadcastWorldName), false).toBool();
    m_config.autoCloseOnGameExit =
        settings.value(QString::fromLatin1(kAutoClose), m_config.autoCloseOnGameExit).toBool();
    m_config.localMapPortRange =
        settings.value(QString::fromLatin1(kPortRange), m_config.localMapPortRange).toString();
    m_config.discoveryNode =
        settings.value(QString::fromLatin1(kDiscoveryNode), m_config.discoveryNode).toString();
    normalize(&m_config);
}

void MultiplayerConfigStore::save() const {
    QSettings settings;
    settings.setValue(QString::fromLatin1(kAccessMode), m_config.defaultAccessMode);
    settings.setValue(QString::fromLatin1(kMaxPlayers), m_config.defaultMaxPlayers);
    settings.setValue(QString::fromLatin1(kBroadcastWorldName), m_config.broadcastWorldName);
    settings.setValue(QString::fromLatin1(kAutoClose), m_config.autoCloseOnGameExit);
    settings.setValue(QString::fromLatin1(kPortRange), m_config.localMapPortRange);
    settings.setValue(QString::fromLatin1(kDiscoveryNode), m_config.discoveryNode);
}

void MultiplayerConfigStore::set(const MultiplayerConfig &config) {
    m_config = config;
    normalize(&m_config);
}

bool MultiplayerConfigStore::normalize(MultiplayerConfig *config) {
    if (config == nullptr) return false;
    bool changed = false;
    if (config->defaultAccessMode != QStringLiteral("code") &&
        config->defaultAccessMode != QStringLiteral("approval")) {
        config->defaultAccessMode = QStringLiteral("code");
        changed = true;
    }
    if (config->defaultMaxPlayers < 2 || config->defaultMaxPlayers > 32) {
        config->defaultMaxPlayers = qBound(2, config->defaultMaxPlayers, 32);
        changed = true;
    }
    if (!looksLikePortRange(config->localMapPortRange)) {
        config->localMapPortRange = QStringLiteral("25565-25665");
        changed = true;
    }
    if (!looksLikeDiscoveryNode(config->discoveryNode)) {
        config->discoveryNode = QStringLiteral("auto");
        changed = true;
    }
    return changed;
}

}  // namespace Network
