#include "Support.hpp"
#include "support/SettingsIsolation.hpp"
int main(int argc, char **argv) {
 QCoreApplication app(argc, argv);
 int moduleStatus = 0;
 app.setOrganizationName("WTFML-check"); app.setApplicationName("WTFML");
 QTemporaryDir fixture; if (!fixture.isValid()) return 2;
 QSettings::setDefaultFormat(QSettings::IniFormat); QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,fixture.path());
 QSettings::setPath(QSettings::IniFormat,QSettings::SystemScope,fixture.filePath("system-settings"));
 requireIsolatedSettings(fixture.path(), "verify core-launch");
 const StillIsolatedOnExit stillIsolated("verify core-launch");  // 退出前复查（#552）
 const QString sandbox=fixture.filePath(".minecraft"); QDir().mkpath(sandbox); AppPaths::setMinecraftDir(sandbox);
 app.setProperty("wtfml.testDefaultMinecraftDir", sandbox);
 app.setProperty("wtfml.testLegacyLauncherPaths", true);
 const QString metaDir=QStringLiteral(REPO_ROOT_PATH)+"/tests/meta";
    runLaunchOptionsTests(sandbox);
    runProcessPathLimitTests();
    runQuickPlayTests(metaDir);
    runErrorReportTests();
    runLaunchScriptExportTests();
    runLaunchWrapperTests(sandbox);
    runNativesMarkerTests();
    runGameExitDiagnosisTests();
    runLaunchHistoryTests();
    runStartupDiagnosisTests();
    runStorageAvailabilityTests();
    runElevationTests();
    runHudInstanceOrderTests();
    runBridgeModTests();
 out()<<"launch: "<<g_checks-g_failures<<"/"<<g_checks<<"\n"; return g_failures==0 && moduleStatus==0 ? 0 : 1;
}

