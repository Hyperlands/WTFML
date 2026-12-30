#include "Support.hpp"
#include "support/SettingsIsolation.hpp"

#ifdef Q_OS_LINUX
#include "auth/AuthManager.hpp"
#include <QProcess>

void runFreshMicrosoftLoginTest();

namespace {
void runOfflineWithoutKeyring() {
    const QByteArray unreadable = QByteArrayLiteral("WTFML-PROTECTED-1\nWTFML-GCM-1\n") + QByteArray(64, 'x');
    const QStringList protectedKeys{TokenStore::accountsKey(), TokenStore::microsoftKey(),
                                    TokenStore::minecraftKey()};
    for (const QString &key : protectedKeys) {
        check(TokenStore::writeRaw(key, unreadable), "Seed an unavailable protected account slot");
    }

    check(AccountStore::hasAccountsToUnlock(),
          "Encrypted Microsoft accounts report that interactive recovery is available");
    check(AccountStore::unlockSavedOnlineAccounts().contains(QStringLiteral("D-Bus")),
          "Explicit account recovery reports the missing session bus");

    const QString name = QStringLiteral("LocalSteve");
    const QString uuid = AccountStore::offlineUuidFor(name);
    QString error;
    check(AccountStore::addOffline(name, &error) && AccountStore::activeUuid() == uuid,
          "Offline creation succeeds with inaccessible encrypted storage", error);
    check(AccountStore::addOffline(name) && AccountStore::accounts().size() == 1,
          "The offline list shows one entry without a usable Secret Service");
    check(AccountStore::addOffline(QStringLiteral("LocalAlex")) && AccountStore::activate(uuid),
          "Switch between saved offline accounts without a Secret Service", error);
    AuthManager auth;
    check(auth.playerName() == name && !auth.loggedIn() && auth.loadSavedToken(&error).isEmpty(),
          "A fresh AuthManager loads the selected offline launch identity without exposing a token");
    check(AccountStore::logout() && AccountStore::activeUuid().isEmpty(),
          "Offline logout leaves parked credentials inactive");
    auth.reloadStoredAccount();
    check(!auth.loggedIn() && auth.playerName() != name, "Reload after offline logout clears the identity");
    check(AccountStore::activate(uuid) && AccountStore::remove(uuid) &&
              !AccountStore::contains(uuid) && AccountStore::activeUuid().isEmpty(),
          "Removing the selected offline account leaves the launcher signed out");
    const QJsonObject freshMicrosoft{{QStringLiteral("access_token"), QStringLiteral("fixture-ms")},
                                     {QStringLiteral("refresh_token"), QStringLiteral("fixture-refresh")}};
    const QJsonObject freshMinecraft{{QStringLiteral("access_token"), QStringLiteral("fixture-mc")},
                                     {QStringLiteral("uuid"), QStringLiteral("fixture-uuid")},
                                     {QStringLiteral("name"), QStringLiteral("Fixture")}};
    check(!AccountStore::saveMicrosoftLogin(freshMicrosoft, freshMinecraft, &error) &&
              error.contains(QStringLiteral("D-Bus")),
          "Saving a newly authorized account reports the missing session bus", error);
    for (const QString &key : protectedKeys) {
        check(TokenStore::rawValue(key) == unreadable, "Account actions preserve protected data byte-for-byte");
    }
}
}
#endif
int main(int argc, char **argv) {
 QCoreApplication app(argc, argv);
 int moduleStatus = 0;
 app.setOrganizationName("WTFML-check"); app.setApplicationName("WTFML");
 QTemporaryDir fixture; if (!fixture.isValid()) return 2;
 QSettings::setDefaultFormat(QSettings::IniFormat); QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,fixture.path());
 QSettings::setPath(QSettings::IniFormat,QSettings::SystemScope,fixture.filePath("system-settings"));
 requireIsolatedSettings(fixture.path(), "verify core-accounts");
 const StillIsolatedOnExit stillIsolated("verify core-accounts");  // 退出前复查（#552）
 const QString sandbox=fixture.filePath(".minecraft"); QDir().mkpath(sandbox); AppPaths::setMinecraftDir(sandbox);
 app.setProperty("wtfml.testDefaultMinecraftDir", sandbox);
 app.setProperty("wtfml.testLegacyLauncherPaths", true);
#ifdef Q_OS_LINUX
 if (app.arguments().contains(QStringLiteral("--offline-without-keyring"))) {
     runOfflineWithoutKeyring();
     out() << "offline-without-keyring: " << g_checks-g_failures << "/" << g_checks << "\n";
     return g_failures == 0 ? 0 : 1;
 }
 QProcess offline;
 auto environment = QProcessEnvironment::systemEnvironment();
 environment.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                    QStringLiteral("unix:path=") + fixture.filePath(QStringLiteral("absent-session-bus")));
 offline.setProcessEnvironment(environment);
 offline.setProcessChannelMode(QProcess::MergedChannels);
 offline.start(app.applicationFilePath(), {QStringLiteral("--offline-without-keyring")});
 const bool completed = offline.waitForFinished(10000);
 check(completed && offline.exitStatus() == QProcess::NormalExit && offline.exitCode() == 0,
       "Linux offline accounts work without a Secret Service", QString::fromUtf8(offline.readAll()));
 runFreshMicrosoftLoginTest();
#endif
 const QString metaDir=QStringLiteral(REPO_ROOT_PATH)+"/tests/meta";
    runPlayerSkinTests(sandbox);
    runOfflineSkinTests(sandbox);
    runDefaultSkinTests(sandbox);
    runAccountSkinTests(sandbox);
    runMicrosoftLoginTests();
    runAuthlibTests();
    runSettingsSyncRetryTests();
 out()<<"accounts: "<<g_checks-g_failures<<"/"<<g_checks<<"\n"; return g_failures==0 && moduleStatus==0 ? 0 : 1;
}

