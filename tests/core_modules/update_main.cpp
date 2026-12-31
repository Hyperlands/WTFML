#include "Support.hpp"
#include "support/SettingsIsolation.hpp"
#include "update/UpdateInstall.hpp"
#include <cstring>
int main(int argc, char **argv) {
 // 自检用例拿本程序冒充「新版启动器」：行为由环境变量定。
 if (argc == 2 && std::strcmp(argv[1], Update::kSelfCheckArgument) == 0) {
  if (qEnvironmentVariableIsSet("WTFML_UPDATE_TEST_HANG")) QThread::sleep(20);
  std::fputs(qgetenv("WTFML_UPDATE_TEST_VERSION").constData(), stdout);
  return qEnvironmentVariableIntValue("WTFML_UPDATE_TEST_EXIT");
 }
 QCoreApplication app(argc, argv);
 int moduleStatus = 0;
 app.setOrganizationName("WTFML-check"); app.setApplicationName("WTFML");
 QTemporaryDir fixture; if (!fixture.isValid()) return 2;
 QSettings::setDefaultFormat(QSettings::IniFormat); QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,fixture.path());
 QSettings::setPath(QSettings::IniFormat,QSettings::SystemScope,fixture.filePath("system-settings"));
 requireIsolatedSettings(fixture.path(), "verify core-update");
 const StillIsolatedOnExit stillIsolated("verify core-update");  // 退出前复查（#552）
 const QString sandbox=fixture.filePath(".minecraft"); QDir().mkpath(sandbox); AppPaths::setMinecraftDir(sandbox);
 app.setProperty("wtfml.testDefaultMinecraftDir", sandbox);
 app.setProperty("wtfml.testLegacyLauncherPaths", true);
    runLauncherUpdateTests();
 out()<<"update: "<<g_checks-g_failures<<"/"<<g_checks<<"\n"; return g_failures==0 && moduleStatus==0 ? 0 : 1;
}
