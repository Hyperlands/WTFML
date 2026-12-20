/**
 * @file NetworkSettings.cpp
 * @brief 联机设置的 QSettings 读写。
 */

#include "NetworkSettings.hpp"

#include <QSettings>

namespace Network {
namespace {

constexpr auto kEnabled = "Network/Enabled";
constexpr auto kP2pOnly = "Network/P2pOnly";
constexpr auto kMaxPeers = "Network/MaxPeers";
constexpr auto kInviteTtl = "Network/InviteTtlMinutes";
constexpr auto kDefaultPeers = "Network/DefaultPeers";
constexpr auto kPinnedVersion = "Network/PinnedRuntimeVersion";

constexpr int kMinPeers = 2;
constexpr int kMaxPeersLimit = 32;
constexpr int kMinTtl = 5;
constexpr int kMaxTtl = 24 * 60;

/// 默认发现节点：和陶瓦内置的一样，只用于互相发现（节点说明写明禁中转）。
QStringList defaultDiscoveryNodes() {
    return {QStringLiteral("https://etnode.zkitefly.eu.org/node1"),
            QStringLiteral("https://etnode.zkitefly.eu.org/node2")};
}

}  // namespace

void NetworkSettings::load() {
    QSettings settings;
    m_enabled = settings.value(QString::fromLatin1(kEnabled), m_enabled).toBool();
    m_p2pOnly = settings.value(QString::fromLatin1(kP2pOnly), m_p2pOnly).toBool();
    m_maxPeers = qBound(kMinPeers, settings.value(QString::fromLatin1(kMaxPeers), m_maxPeers).toInt(),
                        kMaxPeersLimit);
    m_inviteTtlMinutes = qBound(kMinTtl,
                                settings.value(QString::fromLatin1(kInviteTtl), m_inviteTtlMinutes).toInt(),
                                kMaxTtl);
    m_defaultPeers = settings.value(QString::fromLatin1(kDefaultPeers), defaultDiscoveryNodes()).toStringList();
    m_pinnedRuntimeVersion =
        settings.value(QString::fromLatin1(kPinnedVersion), m_pinnedRuntimeVersion).toString();
}

void NetworkSettings::setEnabled(bool value) {
    m_enabled = value;
    QSettings().setValue(QString::fromLatin1(kEnabled), value);
}

void NetworkSettings::setP2pOnly(bool value) {
    m_p2pOnly = value;
    QSettings().setValue(QString::fromLatin1(kP2pOnly), value);
}

void NetworkSettings::setMaxPeers(int value) {
    m_maxPeers = qBound(kMinPeers, value, kMaxPeersLimit);
    QSettings().setValue(QString::fromLatin1(kMaxPeers), m_maxPeers);
}

void NetworkSettings::setInviteTtlMinutes(int value) {
    m_inviteTtlMinutes = qBound(kMinTtl, value, kMaxTtl);
    QSettings().setValue(QString::fromLatin1(kInviteTtl), m_inviteTtlMinutes);
}

void NetworkSettings::setDefaultPeers(const QStringList &peers) {
    m_defaultPeers = peers;
    QSettings().setValue(QString::fromLatin1(kDefaultPeers), peers);
}

void NetworkSettings::setPinnedRuntimeVersion(const QString &version) {
    m_pinnedRuntimeVersion = version.trimmed();
    QSettings().setValue(QString::fromLatin1(kPinnedVersion), m_pinnedRuntimeVersion);
}

PolicyOptions NetworkSettings::policy() const {
    PolicyOptions options;
    options.p2pOnly = m_p2pOnly;
    options.maxPeers = m_maxPeers;
    return options;
}

}  // namespace Network
