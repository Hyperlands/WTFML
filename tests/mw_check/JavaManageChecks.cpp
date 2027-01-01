#include "JavaManageChecks.hpp"

#include "JavaManageDialog.hpp"
#include "settings/GlobalJavaSettings.hpp"
#include <QAction>
#include <QComboBox>
#include <QFile>
#include <QDir>
#include <QLabel>
#include <QPushButton>
#include <QTemporaryDir>
#include <cstdio>

int runJavaManageChecks() {
    int failures = 0;
    const auto check = [&](bool ok, const char *name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };
    JavaManageDialog page;
    check(JavaManageDialog::managedMajors() == QList<int>{25, 21, 17, 11, 8},
          "managed majors include Java 11 in descending order");
    int downloaded = 0, selected = 0;
    QObject::connect(&page, &JavaManageDialog::downloadRequested, &page, [&](int major) { downloaded = major; });
    QObject::connect(&page, &JavaManageDialog::useRuntimeRequested, &page, [&](int major) { selected = major; });
    for (int major : JavaManageDialog::managedMajors()) {
        auto *download = page.findChild<QPushButton *>(JavaManageDialog::rowButtonName(major));
        auto *use = page.findChild<QPushButton *>(JavaManageDialog::useButtonName(major));
        auto *label = page.findChild<QLabel *>(JavaManageDialog::rowLabelName(major));
        check(download && use && label, "each managed major has its own controls");
        if (!download || !use || !label) continue;
        check(!page.isInstalled(major) && use->isHidden(), "missing runtime cannot be selected");
        download->click();
        check(downloaded == major, "download action forwards the exact major");
        const QString path = QStringLiteral("C:/runtime/%1/bin/java.exe").arg(major);
        page.setRuntime(major, path);
        page.setSelection(false, path);
        check(page.isInstalled(major) && !use->isHidden() && label->text().contains(JavaManageDialog::usedMarkText()),
              "installed runtime can be selected and marked current");
        page.setSelection(true, {});
        use->click();
        check(selected == major, "selection forwards the exact major");
        page.setBusy(true);
        check(!download->isEnabled() && !use->isEnabled(), "busy state also protects additional majors");
        page.setBusy(false);
    }
    check(!page.hasMissing(), "all managed runtimes satisfy download-all state");
    page.setRuntime(11, {});
    check(page.hasMissing() && !page.isInstalled(11), "removing Java 11 makes batch download available");

    const QString external = QStringLiteral("C:/jdk16/bin/java.exe");
    const QString gone = QStringLiteral("C:/missing/bin/java.exe");
    page.setInventory({{16, {external}}}, {{external, QStringLiteral("16.0.1 · Test · amd64")}}, {external, gone});
    QString selectedPath, removedPath;
    QObject::connect(&page, &JavaManageDialog::usePathRequested, &page, [&](QString path) { selectedPath = path; });
    QObject::connect(&page, &JavaManageDialog::removeRequested, &page, [&](QString path) { removedPath = path; });
    for (auto *button : page.findChildren<QPushButton *>()) {
        if (button->isHidden()) continue;
        if (button->objectName() == QStringLiteral("javaUsePathButton")) {
            check(button->property("javaPath") == external, "missing registration cannot be selected");
            button->click();
        } else if (button->objectName() == QStringLiteral("javaRemoveButton") &&
                   button->property("javaPath") == gone) {
            button->click();
        }
    }
    check(selectedPath == external && removedPath == gone, "additional major selectable and missing path removable");

    // 「添加 Java…」只请求打开文件选择框。
    int manualRequests = 0;
    QObject::connect(&page, &JavaManageDialog::manualPathRequested, &page,
                     [&manualRequests] { ++manualRequests; });
    auto *manual = page.findChild<QPushButton *>(JavaManageDialog::manualButtonName());
    auto *specify = page.findChild<QPushButton *>(JavaManageDialog::specifyButtonName());
    int specifyRequests = 0;
    QObject::connect(&page, &JavaManageDialog::specifyPathRequested, &page,
                     [&specifyRequests] { ++specifyRequests; });
    check(manual != nullptr && manual->text() == JavaManageDialog::manualText(),
          "manual java picker button exists with its own text");
    if (manual != nullptr) manual->click();
    check(manualRequests == 1 && specifyRequests == 0, "adding a Java only requests registration");
    if (specify) specify->click();
    check(specify && specifyRequests == 1 && manualRequests == 1,
          "specifying a Java requests both registration and selection");
    page.setBusy(true);
    check(manual && specify && !manual->isEnabled() && !specify->isEnabled(),
          "busy state disables both Java pickers");
    page.setBusy(false);
    const auto longPath = QStringLiteral("/opt/") + QStringLiteral("vendor/").repeated(40)
                        + QStringLiteral("jdk21/bin/java");
    page.setRuntime(21, longPath);
    auto *pathLabel = page.findChild<QLabel *>(JavaManageDialog::rowLabelName(21));
    check(pathLabel && !pathLabel->wordWrap() && pathLabel->property("elideMode").toInt() == Qt::ElideMiddle &&
              pathLabel->text().contains(longPath) && pathLabel->toolTip() == QDir::toNativeSeparators(longPath) &&
              !pathLabel->actions().isEmpty() && pathLabel->actions().first()->data().toString() == pathLabel->toolTip(),
          "long paths retain both ends and the complete path on hover");

    // 扫描目录：两颗按钮只发信号，目录行用 setExtraScanDirs 摆出来。
    int addScanRequests = 0, clearScanRequests = 0;
    QObject::connect(&page, &JavaManageDialog::addScanDirRequested, &page,
                     [&addScanRequests] { ++addScanRequests; });
    QObject::connect(&page, &JavaManageDialog::clearScanDirsRequested, &page,
                     [&clearScanRequests] { ++clearScanRequests; });
    auto *addScan = page.findChild<QPushButton *>(JavaManageDialog::addScanDirButtonName());
    auto *clearScan = page.findChild<QPushButton *>(JavaManageDialog::clearScanDirsButtonName());
    auto *scanLabel = page.findChild<QLabel *>(JavaManageDialog::scanDirsLabelName());
    check(addScan != nullptr && addScan->text() == JavaManageDialog::addScanDirText() &&
              clearScan != nullptr && clearScan->text() == JavaManageDialog::clearScanDirsText(),
          "scan directory buttons exist with their own texts");
    check(clearScan == nullptr || clearScan->isHidden(),
          "clear scan directory button hidden while no extra directory");
    if (addScan != nullptr) addScan->click();
    check(addScanRequests == 1, "add scan directory forwards one request");
    page.setExtraScanDirs({QStringLiteral("C:/Java")});
    check(scanLabel != nullptr && !scanLabel->isHidden() &&
              scanLabel->text().contains(QStringLiteral("C:/Java")) &&
              clearScan != nullptr && !clearScan->isHidden(),
          "extra scan directory is displayed with its clear button");
    if (clearScan != nullptr) clearScan->click();
    check(clearScanRequests == 1, "clear scan directories forwards one request");
    page.setBusy(true);
    check(addScan == nullptr || !addScan->isEnabled(), "busy state disables add scan directory");
    check(clearScan == nullptr || !clearScan->isEnabled(),
          "busy state disables clear scan directories");
    page.setBusy(false);

    // 下载来源：四条、默认 Adoptium；GraalVM 不支持 8/11，对应行的下载钮要灰。
    check(JavaManageDialog::downloadSourceKeys() ==
              QStringList({QStringLiteral("adoptium"), QStringLiteral("zulu"),
                           QStringLiteral("graalvm-ce"), QStringLiteral("graalvm-ee")}),
          "download sources list Adoptium, Zulu, GraalVM CE and GraalVM EE");
    check(page.downloadSource() == QStringLiteral("adoptium"),
          "default download source is Adoptium");
    auto *sourceCombo = page.findChild<QComboBox *>(JavaManageDialog::downloadSourceComboName());
    check(sourceCombo != nullptr && sourceCombo->count() == 4,
          "download source combo shows all four sources");
    page.setDownloadSource(QStringLiteral("graalvm-ce"));
    auto *row17 = page.findChild<QPushButton *>(JavaManageDialog::rowButtonName(17));
    auto *row8 = page.findChild<QPushButton *>(JavaManageDialog::rowButtonName(8));
    check(page.downloadSource() == QStringLiteral("graalvm-ce") &&
              row17 != nullptr && row17->isEnabled() && row8 != nullptr && !row8->isEnabled(),
          "GraalVM CE enables 17/21/25 rows and disables 8/11 rows");
    page.setDownloadSource(QStringLiteral("adoptium"));
    auto *row11 = page.findChild<QPushButton *>(JavaManageDialog::rowButtonName(11));
    check(row8 != nullptr && row11 != nullptr && row8->isEnabled() && row11->isEnabled(),
          "switching back to Adoptium re-enables 8/11 rows");
    QTemporaryDir fixture;
    check(fixture.isValid(), "runtime version fixture available");
    if (fixture.isValid()) {
        for (int major : {11, 16}) {
            const QString root = fixture.path() + QStringLiteral("/%1").arg(major);
            QDir().mkpath(root + QStringLiteral("/bin"));
            QFile exe(root + QStringLiteral("/bin/java.exe"));
            QFile release(root + QStringLiteral("/release"));
            const bool ready = exe.open(QIODevice::WriteOnly) && release.open(QIODevice::WriteOnly);
            if (ready) release.write(QStringLiteral("JAVA_VERSION=\"%1.0.1\"\n").arg(major).toUtf8());
            exe.close(); release.close();
            check(ready && GlobalJavaSettings::probeJavaMajorVersion(exe.fileName()) == major,
                  "local runtime metadata recognizes the additional exact major");
        }
    }
    return failures ? 1 : 0;
}
