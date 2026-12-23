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
constexpr auto kEngineId = "Multiplayer/EngineId";
constexpr auto kEncryption = "Multiplayer/EnableEncryption";
constexpr auto kPortRange = "Multiplayer/LocalMapPortRange";
constexpr auto kSubnet = "Multiplayer/VirtualSubnet";
constexpr auto kIpv6Punch = "Multiplayer/EnableIpv6Punch";
constexpr auto kLogLevel = "Multiplayer/LogLevel";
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

bool looksLikeSubnet(const QString &subnet) {
    static const QRegularExpression pattern(
        QStringLiteral("^\\d{1,3}(\\.\\d{1,3}){3}/(\\d{1,2})$"));
    return pattern.match(subnet).hasMatch();
}

bool looksLikeDiscoveryNode(const QString &node) {
    if (node == QStringLiteral("auto")) return true;
    return node.startsWith(QStringLiteral("https://")) || node.startsWith(QStringLiteral("http://"));
}

}  // namespace

QStringList MultiplayerConfigStore::knownLogLevels() {
    return {QStringLiteral("error"), QStringLiteral("warn"), QStringLiteral("info"),
            QStringLiteral("debug")};
}

QStringList MultiplayerConfigStore::knownAccessModes() {
    return {QStringLiteral("code"), QStringLiteral("approval")};
}

void MultiplayerConfigStore::load() {
    QSettings settings;
    m_config.defaultAccessMode =
        settings.value(QString::fromLatin1(kAccessMode), m_config.defaultAccessMode).toString();
    m_config.defaultMaxPlayers =
        settings.value(QString::fromLatin1(kMaxPlayers), m_config.defaultMaxPlayers).toInt();
    m_config.autoCloseOnGameExit =
        settings.value(QString::fromLatin1(kAutoClose), m_config.autoCloseOnGameExit).toBool();
    m_config.engineId = settings.value(QString::fromLatin1(kEngineId), m_config.engineId).toString();
    m_config.enableEncryption =
        settings.value(QString::fromLatin1(kEncryption), m_config.enableEncryption).toBool();
    m_config.localMapPortRange =
        settings.value(QString::fromLatin1(kPortRange), m_config.localMapPortRange).toString();
    m_config.virtualSubnet =
        settings.value(QString::fromLatin1(kSubnet), m_config.virtualSubnet).toString();
    m_config.enableIpv6Punch =
        settings.value(QString::fromLatin1(kIpv6Punch), m_config.enableIpv6Punch).toBool();
    m_config.logLevel = settings.value(QString::fromLatin1(kLogLevel), m_config.logLevel).toString();
    m_config.discoveryNode =
        settings.value(QString::fromLatin1(kDiscoveryNode), m_config.discoveryNode).toString();
    normalize(&m_config);
}

void MultiplayerConfigStore::save() const {
    QSettings settings;
    settings.setValue(QString::fromLatin1(kAccessMode), m_config.defaultAccessMode);
    settings.setValue(QString::fromLatin1(kMaxPlayers), m_config.defaultMaxPlayers);
    settings.setValue(QString::fromLatin1(kAutoClose), m_config.autoCloseOnGameExit);
    settings.setValue(QString::fromLatin1(kEngineId), m_config.engineId);
    settings.setValue(QString::fromLatin1(kEncryption), m_config.enableEncryption);
    settings.setValue(QString::fromLatin1(kPortRange), m_config.localMapPortRange);
    settings.setValue(QString::fromLatin1(kSubnet), m_config.virtualSubnet);
    settings.setValue(QString::fromLatin1(kIpv6Punch), m_config.enableIpv6Punch);
    settings.setValue(QString::fromLatin1(kLogLevel), m_config.logLevel);
    settings.setValue(QString::fromLatin1(kDiscoveryNode), m_config.discoveryNode);
}

void MultiplayerConfigStore::set(const MultiplayerConfig &config) {
    m_config = config;
    normalize(&m_config);
}

bool MultiplayerConfigStore::normalize(MultiplayerConfig *config) {
    if (config == nullptr) return false;
    bool changed = false;
    if (!knownAccessModes().contains(config->defaultAccessMode)) {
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
    if (!looksLikeSubnet(config->virtualSubnet)) {
        config->virtualSubnet = QStringLiteral("10.144.0.0/24");
        changed = true;
    }
    if (!knownLogLevels().contains(config->logLevel)) {
        config->logLevel = QStringLiteral("info");
        changed = true;
    }
    if (!looksLikeDiscoveryNode(config->discoveryNode)) {
        config->discoveryNode = QStringLiteral("auto");
        changed = true;
    }
    if (config->engineId.isEmpty()) {
        config->engineId = QStringLiteral("easytier");
        changed = true;
    }
    return changed;
}

}  // namespace Network
