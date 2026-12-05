#include "Support.hpp"
#include "support/SettingsIsolation.hpp"
int main(int argc, char **argv) {
 if (argc == 2 && QByteArrayView(argv[1]) == "-version") return 1;  // Java 探测失败夹具
 QCoreApplication app(argc, argv);
 int moduleStatus = 0;
 app.setOrganizationName("WTFML-check"); app.setApplicationName("WTFML");
 QTemporaryDir fixture; if (!fixture.isValid()) return 2;
 QSettings::setDefaultFormat(QSettings::IniFormat); QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,fixture.path());
 QSettings::setPath(QSettings::IniFormat,QSettings::SystemScope,fixture.filePath("system-settings"));
 requireIsolatedSettings(fixture.path(), "verify core-java");
 const StillIsolatedOnExit stillIsolated("verify core-java");  // 退出前复查（#552）
 const QString sandbox=fixture.filePath(".minecraft"); QDir().mkpath(sandbox); AppPaths::setMinecraftDir(sandbox);
 app.setProperty("wtfml.testDefaultMinecraftDir", sandbox);
 const QString metaDir=QStringLiteral(REPO_ROOT_PATH)+"/tests/meta";
    moduleStatus |= runMemorySuggestionTests(sandbox);
    runEffectiveJavaSettingsTests(sandbox);
    runJavaWarnMismatchTests(sandbox);
    runJavaReleaseParseTests();
    runJavaCommonLocationsScanTests();
    runAsciiAliasTests();
 out()<<"java: "<<g_checks-g_failures<<"/"<<g_checks<<"\n"; return g_failures==0 && moduleStatus==0 ? 0 : 1;
}

