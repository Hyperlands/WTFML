// T46. 安装页「Fabric API」那一行（#167）：方案第 7.2 节用例 9–15 的真窗口验证。
//
// 整段只用本机夹具：Modrinth 那一侧（`/project/P7dR8mSH/version` 与 `POST /version_files`）由
// `FabricApiFixtureServer` 回，`ResourceStore` 的 Modrinth 根地址指到它（覆盖非空时不改走 MCIM）。
// 安装只验点击那一刻（带不带、日志、排不排队）：下载器标成忙，点完的任务停在队列里，验完就取消，
// 一个文件都不下。
//
// T46.16–T46.20 是第二批：新建服务端页那一行（显隐、默认、不安装、失败 / 为空、创建写记录、修复判重）；
// T46.21 是服务端菜单摆不摆「修复」（附带文件缺着时照样摆）。
// T46.29 是零模组实例升 Fabric 时检查能结束（不一直「正在检查兼容性…」）。
// T46.30–T46.33 是升级页目标栏那一格「Fabric API」：显隐与三种状态、页面上「不安装」、页面上改选
// 版本（和检查表那一行双向同步）、挑的那一版真的被下载。T46.34 是那一格不跳位：重新检查、换到
// 另一个 Fabric 目标时一直露着（「正在获取…」），只在确实要变时才收起。
// T46.22–T46.28 是第三批（方案 B）：实例升级切到 Fabric 时模组检查表里新增的「Fabric API」那一行
// （默认安装、不安装、已有就不加、失败 / 为空 / 停止、非 Fabric 不加、引用排序与锁定、端到端只下锁定那一版）。
//
// 用例 13（预设模组去重）不需要窗口：直接拿 `PresetModInstaller` 对着同一个夹具跑一趟。
#include "Support.hpp"
#include "controllers/DownloadQueueController.hpp"
#include "controllers/InstallPageController.hpp"
#include "controllers/ServerMenuController.hpp"
#include "controllers/UpgradeAssessment.hpp"
#include "download/FabricApi.hpp"
#include "download/ResourceStore.hpp"
#include "controllers/ServerVersionPicker.hpp"
#include "fakejar.hpp"
#include "InstanceSettingsDialog.hpp"
#include "InstanceUpgradePage.hpp"
#include "MainWindowUI.hpp"
#include "manage/VersionManager.hpp"
#include "ListRowDelegate.hpp"
#include "NewServerPage.hpp"
#include "OverlayHost.hpp"
#include "presets/ModInstallPlan.hpp"
#include "presets/PresetModInstaller.hpp"
#include "operations/UpgradeReport.hpp"
#include "server/ServerRegistry.hpp"
#include "VersionTreeDelegate.hpp"

#include <QComboBox>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

namespace {

/// 那几个控制器没有 Q_OBJECT（findChild 的静态断言过不去），按现有写法走 dynamic_cast 找。
template <typename T> T *childOf(QObject &root) {
    for (QObject *child : root.findChildren<QObject *>())
        if (auto *typed = dynamic_cast<T *>(child)) return typed;
    return nullptr;
}

QString sha1Of(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha1).toHex());
}

/// 一条 Modrinth 版本（字段照真回复的形状，只留解析要用的那几个）。
QJsonObject modrinthVersion(const QString &id, const QString &number, const QString &type, const QString &url,
                            const QString &filename, const QString &sha1, qint64 size) {
    return QJsonObject{
        {"id", id}, {"project_id", FabricApi::modrinthProjectId()}, {"name", number},
        {"version_number", number}, {"version_type", type},
        {"game_versions", QJsonArray{"1.21.4"}}, {"loaders", QJsonArray{"fabric"}},
        {"date_published", "2025-01-01T00:00:00Z"}, {"dependencies", QJsonArray{}},
        {"files", QJsonArray{QJsonObject{{"url", url}, {"filename", filename}, {"primary", true}, {"size", size},
                                         {"hashes", QJsonObject{{"sha1", sha1}}}}}}};
}

/// 本机 Modrinth。版本列表按 `mode` 回：正常 / 500 / 空表 / 挂着不回。
class FabricApiFixtureServer {
public:
    enum class Mode { Serve, Error, Empty, Hold };
    bool start() {
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this] { acceptPending(); });
        return m_server.listen(QHostAddress::LocalHost, 0);
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(m_server.serverPort()); }
    void setMode(Mode mode) { m_mode = mode; }
    void setVersionsBody(const QByteArray &body) { m_versions = body; }
    void setHashAnswer(const QByteArray &body) { m_hashAnswer = body; }
    /// 别的路径（文件下载、别的项目的版本列表）原样回 `body`。
    void setPath(const QString &path, const QByteArray &body) { m_paths.insert(path, body); }
    int hits(const QString &path) const { return m_hits.value(path); }

private:
    void acceptPending() {
        while (QTcpSocket *socket = m_server.nextPendingConnection()) {
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] { respond(socket); });
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        }
    }
    void respond(QTcpSocket *socket) {
        const QByteArray input = socket->property("input").toByteArray() + socket->readAll();
        socket->setProperty("input", input);
        const int headerEnd = input.indexOf("\r\n\r\n");
        if (headerEnd < 0 || socket->property("sent").toBool()) return;
        qint64 contentLength = 0;
        for (const QByteArray &line : input.left(headerEnd).split('\n'))
            if (line.toLower().startsWith("content-length:")) contentLength = line.mid(15).trimmed().toLongLong();
        if (input.size() < headerEnd + 4 + contentLength) return;
        socket->setProperty("sent", true);
        const QString path = QString::fromLatin1(input.split(' ').value(1)).section(QLatin1Char('?'), 0, 0);
        m_hits[path] += 1;
        int status = 404;
        QByteArray body;
        if (path == QStringLiteral("/project/%1/version").arg(FabricApi::modrinthProjectId())) {
            if (m_mode == Mode::Hold) return;  // 连接挂着不放：列表停在「正在获取…」
            status = m_mode == Mode::Error ? 500 : 200;
            body = m_mode == Mode::Serve ? m_versions : (m_mode == Mode::Empty ? QByteArray("[]") : QByteArray());
        } else if (input.startsWith("POST /version_files ")) {
            status = 200;
            body = m_hashAnswer.isEmpty() ? QByteArray("{}") : m_hashAnswer;
        } else if (m_paths.contains(path)) {
            status = 200;
            body = m_paths.value(path);
        }
        socket->write("HTTP/1.1 " + QByteArray::number(status) + " Fixture\r\nContent-Length: " +
                      QByteArray::number(body.size()) +
                      "\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n" + body);
        socket->disconnectFromHost();
    }

    QTcpServer m_server;
    Mode m_mode = Mode::Serve;
    QByteArray m_versions;
    QByteArray m_hashAnswer;
    QHash<QString, QByteArray> m_paths;
    QHash<QString, int> m_hits;
};

/// 一直开着的答题器：标题在 `answers` 里就点那一颗，其余不选直接收掉。每一条都记下来。
class FabricApiPromptWatcher {
public:
    explicit FabricApiPromptWatcher(QObject *context) {
        QObject::connect(&m_timer, &QTimer::timeout, context, [this] {
            InlineMessageBox *box = currentPrompt();
            if (box == nullptr) return;
            recordPrompt(box);
            const QString title = g_modalTitle;
            m_shown.append(title);
            clickPromptButton(answers.value(title, 99));
        });
        m_timer.start(20);
    }
    QHash<QString, int> answers;
    qsizetype count() const { return m_shown.size(); }
    QStringList since(qsizetype from) const { return m_shown.mid(from); }

private:
    QStringList m_shown;
    QTimer m_timer;
};

/// 用例 13：预设模组里也有 Fabric API，而实例 mods/ 里已经有安装页带下来的那一份 ⇒ 判为已装，不下第二份。
void runPresetDedupeCase(FabricApiFixtureServer &server) {
    QTemporaryDir scratch;
    check(scratch.isValid(), "T46.13 前提：临时实例目录建出来了");
    if (!scratch.isValid()) return;
    const QString root = scratch.filePath(QStringLiteral("preset-dedupe"));
    const QString mods = root + QStringLiteral("/mods");
    QDir().mkpath(mods);
    const QString filename = QStringLiteral("fabric-api-0.119.4+1.21.4.jar");
    const bool made = makeFakeJar(mods + QLatin1Char('/') + filename,
        {{QStringLiteral("fabric.mod.json"),
          QByteArrayLiteral(R"({"schemaVersion":1,"id":"fabric-api","version":"0.119.4+1.21.4"})")}});
    QFile jar(mods + QLatin1Char('/') + filename);
    const QByteArray jarBytes = made && jar.open(QIODevice::ReadOnly) ? jar.readAll() : QByteArray();
    jar.close();
    check(made && !jarBytes.isEmpty(), "T46.13 前提：mods/ 里摆着安装页带下来的那一份 Fabric API");
    if (jarBytes.isEmpty()) return;

    // 同一版、同一份文件：安装页默认带的就是最新正式版，预设解析出来的也是它。
    const QJsonObject release = modrinthVersion(QStringLiteral("fa-v4"), QStringLiteral("0.119.4+1.21.4"),
        QStringLiteral("release"), server.base() + QStringLiteral("/fa-preset.jar"), filename, sha1Of(jarBytes),
        jarBytes.size());
    server.setMode(FabricApiFixtureServer::Mode::Serve);
    server.setVersionsBody(QJsonDocument(QJsonArray{release}).toJson(QJsonDocument::Compact));
    server.setHashAnswer(QJsonDocument(QJsonObject{{sha1Of(jarBytes), release}}).toJson(QJsonDocument::Compact));

    ResourceStore store;
    store.setModrinthApiBaseOverride(server.base());
    QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
    Presets::ModReference ref;
    ref.platform = QStringLiteral("modrinth");
    ref.projectId = FabricApi::modrinthProjectId();
    ref.name = FabricApi::title();
    Presets::ModInstallStatus reviewed = Presets::ModInstallStatus::Missing;
    bool sawRow = false;
    task->setReviewHandler([&](const Presets::ModInstallPlan &plan,
                               std::function<void(Presets::PresetModInstaller::ReviewDecision)> decide) {
        for (const Presets::ModInstallRow &row : plan.rows) {
            if (row.reference.projectId == FabricApi::modrinthProjectId()) {
                sawRow = true;
                reviewed = row.status;
            }
        }
        Presets::PresetModInstaller::ReviewDecision accept;
        accept.accepted = true;
        decide(accept);
    });
    bool finished = false;
    Presets::PresetModInstaller::Result result;
    const int downloadsBefore = server.hits(QStringLiteral("/fa-preset.jar"));
    task->start({ref}, root, QStringLiteral("1.21.4"), QStringLiteral("fabric"), {}, [] { return false; },
                [&](const Presets::PresetModInstaller::Result &value) { result = value; finished = true; });
    check(pumpUntil([&] { return finished; }, 8000) && result.ok, "T46.13 预设模组那一趟正常收尾",
          result.lines.join(QStringLiteral("; ")));
    check(sawRow && reviewed == Presets::ModInstallStatus::AlreadyInstalled,
          "★ T46.13 预设里的 Fabric API 被盘点判为「已安装」", QString::number(static_cast<int>(reviewed)));
    const QStringList jars = QDir(mods).entryList({QStringLiteral("*.jar")}, QDir::Files);
    check(jars == QStringList{filename} && server.hits(QStringLiteral("/fa-preset.jar")) == downloadsBefore,
          "★ T46.13 装完 mods/ 里只有一个 Fabric API，没有再下一份", jars.join(QStringLiteral(" / ")));
    if (task) delete task.data();
}

QByteArray fileBytes(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// 第三批（方案 B）：实例升级切到 Fabric 时模组检查表里的「Fabric API」那一行。不开主窗口：
/// 直接拿实例设置页挂 `UpgradeAssessment::attach`（产品里也是这么挂的，见 InstanceDialogController）。
void runUpgradeCases(FabricApiFixtureServer &server, const QByteArray &versions) {
    QTemporaryDir scratch;
    check(scratch.isValid(), "T46.22 前提：临时目录建出来了");
    if (!scratch.isValid()) return;
    const QString sourceId = QStringLiteral("UpSource");
    const QString source = AppPaths::versionDir(sourceId);
    const QString mods = source + QStringLiteral("/mods");
    QDir().mkpath(mods);
    QFile meta(source + QStringLiteral("/wtfml.meta"));
    const bool wroteMeta = meta.open(QIODevice::WriteOnly) && meta.write(R"({"realVersion":"1.21.1"})") > 0;
    meta.close();
    check(wroteMeta, "T46.22 前提：来源是原版 1.21.1 实例，mods/ 是空的");

    server.setMode(FabricApiFixtureServer::Mode::Serve);
    server.setVersionsBody(versions);
    const QString listPath = QStringLiteral("/project/%1/version").arg(FabricApi::modrinthProjectId());
    const QString key = UpgradeAssessment::fabricApiRowKey();
    QList<Presets::ModReference> pagePicked;  // T46.32 从真对话框里取出的引用，T46.33 拿去真下载
    {
        VersionManager versionManager;
        ResourceStore store;
        store.setModrinthApiBaseOverride(server.base());
        InstanceSettingsDialog page(sourceId, sourceId, {}, {}, {}, true);
        page.setProperty("modernUpgradeFlow", true);
        page.setProperty("upgradeTargetLoader", QStringLiteral("fabric"));
        page.setTransferTargets(QStringLiteral("upgrade"),
                                {{QStringLiteral("1.21.4"), QStringLiteral("@download:1.21.4")}});
        UpgradeAssessment::attach(&page, &versionManager, &store, sourceId, source,
                                  scratch.filePath(QStringLiteral("identity-cache")));
        page.showPage(QStringLiteral("upgrade"));
        // 新版升级页（产品里由 InstanceUpdateFlow 建在这一页里；这里只要它在对话框底下，
        // 评估层按 findChild 找得到它）。「正在检查」那一格产品里每 300ms 照 checkPending() 摆。
        auto *upgradePage = new InstanceUpgradePage(&page);
        const auto gate = [&] { upgradePage->setCheckPending(UpgradeAssessment::checkPending(&page)); };
        check(UpgradeAssessment::checkPending(&page), "T46.29 还没开始检查时算「正在检查」（不是空表就当查完了）");
        auto *pageApi = upgradePage->findChild<QComboBox *>(InstanceUpgradePage::fabricApiComboName());
        const auto pageShows = [&](const QString &status) {
            return pageApi != nullptr && pageApi->isVisibleTo(upgradePage) && !pageApi->isEnabled()
                && pageApi->currentIndex() < 0 && pageApi->placeholderText() == status;
        };
        const auto pageDefault = [&] {
            return pageApi != nullptr && pageApi->isVisibleTo(upgradePage) && pageApi->isEnabled()
                && pageApi->count() == 4 && pageApi->currentIndex() == 1;
        };
        const auto entryVersion = [&] {
            return page.upgradeModReplacements().value(key).toMap().value(QStringLiteral("versionId")).toString();
        };
        const auto changesText = [&] {
            return page.property("upgradeFileChanges").toStringList().join(QLatin1Char('\n'));
        };
        auto *tree = page.findChild<QTreeWidget *>(QStringLiteral("instanceUpgradeModChecks"));
        auto *target = page.findChild<QComboBox *>(
            InstanceSettingsDialog::transferTargetComboName(QStringLiteral("upgrade")));
        check(tree != nullptr && target != nullptr, "T46.22 前提：升级页的模组检查表和目标下拉都在");
        if (tree == nullptr || target == nullptr) return;
        const auto apiRow = [tree, key]() -> QTreeWidgetItem * {
            for (QTreeWidgetItemIterator it(tree); *it; ++it)
                if ((*it)->data(0, Qt::UserRole).toString() == key) return *it;
            return nullptr;
        };
        const auto apiText = [&] { return apiRow() == nullptr ? QString() : apiRow()->text(1); };
        const auto apiChoice = [&]() -> QComboBox * {
            QTreeWidgetItem *row = apiRow();
            return row == nullptr ? nullptr : qobject_cast<QComboBox *>(tree->itemWidget(row, 3));
        };
        // 本地扫描（后台线程）和平台查询（本机夹具）都收完。扫描由触发那一下同步开始，
        // 所以触发之后立刻等这两格落下就行。
        const auto settle = [&] {
            return pumpUntil([&] {
                return !page.property("upgradeAssessmentReading").toBool()
                    && !page.property("upgradeAssessmentQuerying").toBool();
            }, 60000);
        };
        const auto recheck = [&] {
            emit page.upgradeRecheckRequested();
            return settle();
        };

        // ---- T46.22 原版 → Fabric：第一行「Fabric API」，默认安装、锁定预览那一版 ----
        const int listBefore = server.hits(listPath);
        target->setCurrentIndex(1);
        const bool settled = settle();
        QTreeWidgetItem *row = apiRow();
        QComboBox *choice = apiChoice();
        check(settled && row != nullptr && tree->topLevelItem(0) == row && row->text(0) == FabricApi::title(),
              "★ T46.22 原版实例升级到 Fabric 1.21.4：检查表第一行是「Fabric API」");
        check(apiText().contains(QStringLiteral("平台有目标发行版 0.119.4+1.21.4"))
                  && apiText().contains(QStringLiteral("实例中没有 Fabric API")),
              "★ T46.22 平台状态写默认那一版（最新正式版，跳过 beta），本地状态「实例中没有 Fabric API」",
              apiText());
        check(server.hits(listPath) == listBefore + 1, "T46.22 Fabric API 的列表只问了一次",
              QString::number(server.hits(listPath) - listBefore));
        check(choice != nullptr && choice->count() == 2 && choice->itemText(0) == QStringLiteral("安装")
                  && choice->itemText(1) == MainWindowUI::fabricApiDeclinedText()
                  && choice->itemData(1, Qt::ToolTipRole).toString() == MainWindowUI::fabricApiDeclinedToolTip()
                  && choice->currentIndex() == 0,
              "★ T46.22 处理方式只有「安装」/「不安装」，默认「安装」，「不安装」悬停写依赖说明");
        check(choice != nullptr && choice->currentData().isValid() && page.upgradePendingModCount() == 0,
              "★ T46.22 这一行总有选择：不算待确认，「未确认项全部保留 / 全部禁用」改不到它");
        check(page.upgradeReplaceMods() == QStringList{key} && page.upgradeKeptMods().isEmpty()
                  && tree->property("upgradeModCount").toInt() == 0,
              "T46.22 选「安装」进替换清单；模组数不算这一行",
              page.upgradeReplaceMods().join(QStringLiteral(" / ")));
        const QVariantMap entry = page.upgradeModReplacements().value(key).toMap();
        check(entry.value(QStringLiteral("versionId")).toString() == QStringLiteral("fa-v4")
                  && entry.value(QStringLiteral("lockVersion")).toBool()
                  && entry.value(QStringLiteral("oldFile")).toString().isEmpty()
                  && entry.value(QStringLiteral("fileName")).toString() == QStringLiteral("fabric-api-0.119.4+1.21.4.jar"),
              "★ T46.22 替换信息锁定预览的那一版（fa-v4），没有旧文件");
        const QString changes = page.property("upgradeFileChanges").toStringList().join(QLatin1Char('\n'));
        check(changes.contains(QStringLiteral("新增：mods/fabric-api-0.119.4+1.21.4.jar（Fabric API 0.119.4+1.21.4")),
              "★ T46.22 文件变更清单写「新增：mods/…」", changes);

        // ---- T46.29 零模组（就是这一个实例：原版、mods/ 空）：检查会结束，报告正常、确认可点 ----
        // 原来升级页把「表里没有模组行」当成「还没出结果」，零模组实例永远停在「正在检查兼容性…」。
        gate();
        auto *reportButton = upgradePage->findChild<QPushButton *>(InstanceUpgradePage::reportButtonName());
        auto *pageSummary = upgradePage->findChild<QLabel *>(InstanceUpgradePage::summaryLabelName());
        check(!UpgradeAssessment::checkPending(&page) && reportButton != nullptr && reportButton->isEnabled()
                  && pageSummary != nullptr && !pageSummary->text().contains(QStringLiteral("正在检查兼容性")),
              "★★ T46.29 零模组的原版实例升 Fabric：检查结束，「正在检查兼容性…」消失、「兼容性报告」可点",
              pageSummary != nullptr ? pageSummary->text() : QString());
        const QList<UpgradeReport::Row> reportRows =
            UpgradeReport::fromAssessmentRows(page.property("upgradeModRows").value<QList<QStringList>>());
        check(reportRows.size() == 1 && reportRows.at(0).name == FabricApi::title()
                  && UpgradeReport::unresolvedRequired(reportRows) == 0,
              "★ T46.29 报告里只有「Fabric API」一行，不算必要未决项", QString::number(reportRows.size()));
        // 向导「确认」那一步的判据（InstanceUpdateFlow 的 checksReady）：不在读、不在问、没有待确认项。
        check(!page.property("upgradeAssessmentReading").toBool() && !page.property("upgradeAssessmentQuerying").toBool()
                  && page.upgradePendingModCount() == 0,
              "★ T46.29 不在读、不在问、没有待确认项 ⇒ 向导的确认一步可以点");
        emit page.upgradeRecheckRequested();
        gate();
        check(UpgradeAssessment::checkPending(&page) && reportButton != nullptr && !reportButton->isEnabled(),
              "T46.29 对照：重新检查一开始又回到「正在检查」，报告先不能点");
        check(settle(), "T46.29 重新检查收尾");
        gate();
        check(!UpgradeAssessment::checkPending(&page) && reportButton != nullptr && reportButton->isEnabled(),
              "T46.29 重新检查收完又能点");
        choice = apiChoice();  // 重新检查重建了这张表，旧的那颗下拉已经没了

        // ---- T46.30 升级页目标栏那一格：新的在前、测试版标出来、默认最新正式版、末尾「不安装」 ----
        check(pageDefault()
                  && pageApi->itemText(0) == QStringLiteral("Fabric API 0.120.0-beta.1 ") + MainWindowUI::loaderVersionBetaSubText()
                  && pageApi->itemText(1) == QStringLiteral("Fabric API 0.119.4")
                  && pageApi->itemText(2) == QStringLiteral("Fabric API 0.119.3")
                  && pageApi->itemText(3) == InstanceUpgradePage::fabricApiDeclinedItemText()
                  && pageApi->itemData(3, Qt::ToolTipRole).toString() == MainWindowUI::fabricApiDeclinedToolTip(),
              "★ T46.30 升级页「Fabric API」那一格：用评估层那份列表（没另发请求），默认最新正式版 0.119.4",
              pageApi != nullptr ? pageApi->currentText() : QString());

        // ---- T46.23 不安装 ----
        if (choice != nullptr) choice->setCurrentIndex(1);
        check(choice != nullptr && page.upgradeReplaceMods().isEmpty() && page.upgradeKeptMods().isEmpty()
                  && page.upgradePendingModCount() == 0,
              "★ T46.23 选「不安装」：不进替换清单，也不算保留或待确认");
        check(recheck() && apiChoice() != nullptr && apiChoice()->currentData().toString() == QStringLiteral("skip")
                  && page.upgradeReplaceMods().isEmpty(),
              "T46.23 重新检查以后仍是「不安装」（不被默认值盖回去）");
        page.setProperty("upgradeModOverrides", QVariantMap());

        // ---- T46.24 实例里已经有：改过名的 / 用户禁用了的，都不加 ----
        const QByteArray apiDecl = R"({"schemaVersion":1,"id":"fabric-api","version":"0.100.0+1.21.1"})";
        const int beforePresent = server.hits(listPath);
        const QString renamed = mods + QStringLiteral("/renamed-library.jar");
        check(makeFakeJar(renamed, {{QStringLiteral("fabric.mod.json"), apiDecl}}) && recheck() && apiRow() == nullptr
                  && server.hits(listPath) == beforePresent,
              "★ T46.24 实例里有改过名的 Fabric API（包内 id fabric-api）：不加这一行，也不问列表");
        check(pageApi != nullptr && !pageApi->isVisibleTo(upgradePage), "★ T46.30 实例里已有：升级页那一格也不露");
        QFile::remove(renamed);
        const QString disabled = mods + QStringLiteral("/fabric-api-0.100.0+1.21.1.jar.disabled");
        check(makeFakeJar(disabled, {{QStringLiteral("fabric.mod.json"), apiDecl}}) && recheck() && apiRow() == nullptr
                  && server.hits(listPath) == beforePresent,
              "★ T46.24 用户禁用了的（.jar.disabled）也算已有：不加这一行");
        QFile::remove(disabled);
        check(recheck() && apiRow() != nullptr, "T46.24 对照：拿掉以后那一行回来");

        // ---- T46.25 列表取不到 / 为空 / 停止查询：只剩「不安装」，不挡升级 ----
        const auto onlyDecline = [&] {
            QComboBox *only = apiChoice();
            return only != nullptr && only->count() == 1 && only->currentData().toString() == QStringLiteral("skip")
                && page.upgradeReplaceMods().isEmpty() && !page.upgradeModReplacements().contains(key)
                && page.upgradePendingModCount() == 0;
        };
        server.setMode(FabricApiFixtureServer::Mode::Error);
        check(recheck() && apiText().contains(QStringLiteral("平台查询失败：")) && onlyDecline(),
              "★ T46.25 列表取不到：平台状态「平台查询失败：…」，只剩「不安装」", apiText());
        check(pageShows(MainWindowUI::loaderVersionFailedText()), "★ T46.30 列表取不到：升级页那一格写「列表获取失败」、不可选");
        server.setMode(FabricApiFixtureServer::Mode::Empty);
        check(recheck() && apiText().contains(QStringLiteral("平台未找到目标发行版")) && onlyDecline(),
              "★ T46.25 列表为空：平台状态「平台未找到目标发行版」，只剩「不安装」", apiText());
        check(pageShows(MainWindowUI::loaderVersionUnavailableText()), "★ T46.30 列表为空：升级页那一格写「无可用版本」、不可选");
        server.setMode(FabricApiFixtureServer::Mode::Hold);
        const int beforeHold = server.hits(listPath);
        emit page.upgradeRecheckRequested();
        // 等夹具收到并挂起这一发，避免取消后才把它计入 Quilt 阶段。
        check(pumpUntil([&] { return server.hits(listPath) > beforeHold; }, 10000) &&
                  server.hits(listPath) == beforeHold + 1 &&
                  apiText().contains(QStringLiteral("正在查询平台")) && onlyDecline() &&
                  page.property("upgradeAssessmentQuerying").toBool(),
              "T46.25 夹具已挂起列表请求：「正在查询平台」，暂时只有「不安装」", apiText());
        check(pageShows(MainWindowUI::loaderVersionFetchingText()), "★ T46.30 列表还在路上：升级页那一格写「正在获取…」、不可选");
        emit page.stopUpgradeQueryRequested();
        QApplication::processEvents();
        check(apiText().contains(QStringLiteral("平台查询已停止，结果未确认")) && onlyDecline()
                  && !page.property("upgradeAssessmentQuerying").toBool(),
              "T46.25 停止平台查询：那一格写「平台查询已停止，结果未确认」", apiText());
        check(pageShows(MainWindowUI::loaderVersionFailedText()), "T46.30 停止平台查询：升级页那一格写「列表获取失败」");
        server.setMode(FabricApiFixtureServer::Mode::Serve);

        // ---- T46.26 目标不是 Fabric：不加、不问 ----
        page.setProperty("upgradeTargetLoader", QStringLiteral("quilt"));
        const int beforeQuilt = server.hits(listPath);
        emit page.transferTargetChosen(QStringLiteral("upgrade"), QStringLiteral("@download:1.21.4"));
        check(settle() && apiRow() == nullptr && server.hits(listPath) == beforeQuilt,
              "★ T46.26 目标加载器是 Quilt：不加这一行，也不问列表",
              QStringLiteral("请求计数 %1 → %2；Fabric API 行：%3")
                  .arg(beforeQuilt).arg(server.hits(listPath)).arg(apiText()));
        check(pageApi != nullptr && !pageApi->isVisibleTo(upgradePage), "★ T46.30 目标不是 Fabric：升级页那一格不露");
        page.setProperty("upgradeTargetLoader", QStringLiteral("fabric"));
        emit page.transferTargetChosen(QStringLiteral("upgrade"), QStringLiteral("@download:1.21.4"));
        check(settle() && apiText().contains(QStringLiteral("平台有目标发行版 0.119.4+1.21.4")),
              "T46.26 再选回 Fabric：那一行回来", apiText());
        check(pageDefault(), "T46.30 再选回 Fabric：升级页那一格回来，停在默认那一版");

        // ---- T46.31 在升级页上选「不安装」：检查表那一行跟着变，不进替换清单 ⇒ 下载阶段没有这一项 ----
        if (pageApi != nullptr) pageApi->setCurrentIndex(3);
        QApplication::processEvents();  // 检查表是排队重画的
        QString bad;
        check(apiChoice() != nullptr && apiChoice()->currentData().toString() == QStringLiteral("skip")
                  && page.upgradeReplaceMods().isEmpty() && page.upgradePendingModCount() == 0,
              "★ T46.31 升级页选「不安装」：检查表那一行跟着是「不安装」，不进替换清单");
        check(UpgradeAssessment::replacementReferences(page.upgradeReplaceMods(), page.upgradeModReplacements(),
                                                       nullptr, &bad).isEmpty() && bad.isEmpty()
                  && !changesText().contains(QStringLiteral("新增：")),
              "★ T46.31 不安装 ⇒ 交给下载阶段的引用里没有 Fabric API（不会下），文件变更清单也不写「新增」",
              changesText());

        // ---- T46.32 在升级页上改选 0.119.3：锁定那一版；两边双向同步；重新检查后仍是它 ----
        if (pageApi != nullptr) pageApi->setCurrentIndex(2);
        QApplication::processEvents();
        check(apiChoice() != nullptr && apiChoice()->currentData().toString() == QStringLiteral("replace")
                  && apiText().contains(QStringLiteral("平台有目标发行版 0.119.3+1.21.4"))
                  && entryVersion() == QStringLiteral("fa-v3")
                  && page.upgradeModReplacements().value(key).toMap().value(QStringLiteral("lockVersion")).toBool()
                  && changesText().contains(QStringLiteral("新增：mods/fabric-api-0.119.3+1.21.4.jar")),
              "★ T46.32 升级页改选 0.119.3：检查表那一行跟着「安装」，平台状态写这一版，锁定 fa-v3", apiText());
        if (apiChoice() != nullptr) apiChoice()->setCurrentIndex(1);  // 检查表那一行改「不安装」
        QApplication::processEvents();
        check(pageApi != nullptr && pageApi->currentIndex() == 3 && page.upgradeReplaceMods().isEmpty(),
              "★ T46.32 检查表那一行改「不安装」：升级页那一格跟着到「不安装」");
        if (apiChoice() != nullptr) apiChoice()->setCurrentIndex(0);  // 改回「安装」
        QApplication::processEvents();
        check(pageApi != nullptr && pageApi->currentIndex() == 2 && entryVersion() == QStringLiteral("fa-v3")
                  && page.upgradeReplaceMods() == QStringList{key},
              "★ T46.32 检查表改回「安装」：升级页那一格回到挑的 0.119.3，版本没被默认值盖回去");

        // ---- T46.34 重新检查：那一格一直露着、先是「正在获取…」，收完回到列表，选中项不变 ----
        bool alwaysShown = true;
        const auto sample = [&] { alwaysShown &= pageApi != nullptr && pageApi->isVisibleTo(upgradePage); };
        emit page.upgradeRecheckRequested();
        sample();
        const bool fetchingWhileReading = page.property("upgradeAssessmentReading").toBool()
            && pageShows(MainWindowUI::loaderVersionFetchingText());
        const bool rechecked = pumpUntil([&] { sample(); return !page.property("upgradeAssessmentReading").toBool()
                                                    && !page.property("upgradeAssessmentQuerying").toBool(); }, 60000);
        sample();
        check(fetchingWhileReading, "★ T46.34 重新检查一开始（本地还在读）：那一格照旧露着，写「正在获取…」、不可选",
              pageApi != nullptr ? pageApi->placeholderText() : QString());
        check(rechecked && alwaysShown && pageApi->isEnabled() && pageApi->currentIndex() == 2
                  && entryVersion() == QStringLiteral("fa-v3"),
              "★★ T46.34 重新检查全程没收起（下面的名称框不跳），收完回到列表，仍是挑的 0.119.3",
              pageApi != nullptr ? pageApi->currentText() : QString());
        pagePicked = UpgradeAssessment::replacementReferences(page.upgradeReplaceMods(), page.upgradeModReplacements(),
                                                              nullptr, &bad);
        check(pagePicked.size() == 1 && pagePicked.at(0).versionId == QStringLiteral("fa-v3") && bad.isEmpty(),
              "★ T46.32 交给下载阶段的引用锁定 fa-v3");

        // ---- T46.34 换到另一个 Fabric 目标：一直露着；夹具里没有 1.21.5 的版本 ⇒ 落在「无可用版本」 ----
        alwaysShown = true;
        emit page.transferTargetChosen(QStringLiteral("upgrade"), QStringLiteral("@download:1.21.5"));
        sample();
        const bool fetchingOnSwitch = pageShows(MainWindowUI::loaderVersionFetchingText());
        const bool switched = pumpUntil([&] { sample(); return !page.property("upgradeAssessmentQuerying").toBool(); }, 60000);
        sample();
        check(fetchingOnSwitch && switched && alwaysShown && pageShows(MainWindowUI::loaderVersionUnavailableText()),
              "★ T46.34 换到 Fabric 1.21.5：那一格没收起，先「正在获取…」，再落在「无可用版本」",
              pageApi != nullptr ? pageApi->placeholderText() : QString());
        alwaysShown = true;
        emit page.transferTargetChosen(QStringLiteral("upgrade"), QStringLiteral("@download:1.21.4"));
        const bool back = pumpUntil([&] { sample(); return !page.property("upgradeAssessmentQuerying").toBool(); }, 60000);
        check(back && alwaysShown && pageDefault(),
              "T46.34 换回 1.21.4：一直露着，回到列表；换过游戏版本，挑的那一版清掉、回到默认 0.119.4",
              pageApi != nullptr ? pageApi->currentText() : QString());
    }

    // ---- T46.27 新增项排第一，手动选定的替换项锁版，自动推荐可按前置要求改选。----
    const QString apiId = FabricApi::modrinthProjectId();
    const QVariantMap info{
        {QStringLiteral("parent.jar"), QVariantMap{
            {QStringLiteral("title"), QStringLiteral("Parent")}, {QStringLiteral("oldFile"), QStringLiteral("parent.jar")},
            {QStringLiteral("platform"), QStringLiteral("modrinth")}, {QStringLiteral("projectId"), QStringLiteral("parent-mod")},
            {QStringLiteral("projectKey"), QStringLiteral("modrinth:parent-mod")}, {QStringLiteral("versionId"), QStringLiteral("parent-2")},
            {QStringLiteral("lockVersion"), true}}},
        {key, QVariantMap{
            {QStringLiteral("title"), FabricApi::title()}, {QStringLiteral("oldFile"), QString()},
            {QStringLiteral("platform"), QStringLiteral("modrinth")}, {QStringLiteral("projectId"), apiId},
            {QStringLiteral("projectKey"), QStringLiteral("modrinth:") + apiId},
            {QStringLiteral("versionId"), QStringLiteral("fa-v4")}, {QStringLiteral("lockVersion"), true}}},
    };
    QHash<QString, QVariantMap> selected;
    QString bad;
    const QList<Presets::ModReference> references =
        UpgradeAssessment::replacementReferences({QStringLiteral("parent.jar"), key}, info, &selected, &bad);
    check(bad.isEmpty() && references.size() == 2 && references.at(0).projectId == apiId
              && references.at(0).versionId == QStringLiteral("fa-v4") && references.at(1).projectId == QStringLiteral("parent-mod")
              && references.at(1).versionId == QStringLiteral("parent-2") && selected.size() == 2,
          "★ T46.27 新增的 Fabric API 排第一，手选替换项和新增项都锁定预览版本");
    QVariantMap recommended = info;
    QVariantMap automaticParent = recommended.value(QStringLiteral("parent.jar")).toMap();
    automaticParent.remove(QStringLiteral("lockVersion"));
    recommended.insert(QStringLiteral("parent.jar"), automaticParent);
    const auto automaticRefs = UpgradeAssessment::replacementReferences(
        {QStringLiteral("parent.jar"), key}, recommended, nullptr, &bad, false);
    check(bad.isEmpty() && automaticRefs.size() == 2 && automaticRefs.at(0).versionId == QStringLiteral("fa-v4")
              && automaticRefs.at(1).projectId == QStringLiteral("parent-mod") && automaticRefs.at(1).versionId.isEmpty(),
          "T46.27 自动推荐的替换项不因有预览版本就锁定，保留前置要求的改选空间");
    QVariantMap broken = info;
    broken.insert(QStringLiteral("parent.jar"), QVariantMap{{QStringLiteral("title"), QStringLiteral("Parent")},
                                                             {QStringLiteral("oldFile"), QStringLiteral("parent.jar")}});
    check(UpgradeAssessment::replacementReferences({key, QStringLiteral("parent.jar")}, broken, nullptr, &bad).isEmpty()
              && bad == QStringLiteral("parent.jar"),
          "T46.27 适配信息不完整：整批不开始，指出是哪个文件", bad);

    // 预检传 honorPlanLocks=false 时忽略 planResolved 自锁，仅保留真正硬锁。
    QVariantMap planLockInfo = info;
    planLockInfo.insert(QStringLiteral("parent.jar"), QVariantMap{
        {QStringLiteral("title"), QStringLiteral("Sodium")},
        {QStringLiteral("oldFile"), QStringLiteral("sodium.jar")},
        {QStringLiteral("platform"), QStringLiteral("modrinth")},
        {QStringLiteral("projectId"), QStringLiteral("AANobbMI")},
        {QStringLiteral("projectKey"), QStringLiteral("modrinth:AANobbMI")},
        {QStringLiteral("versionId"), QStringLiteral("xJZxADzI")},
        {QStringLiteral("lockVersion"), true},
        {QStringLiteral("planResolved"), true}});
    bad.clear();
    const QList<Presets::ModReference> preflightRefs =
        UpgradeAssessment::replacementReferences({QStringLiteral("parent.jar"), key},
                                                 planLockInfo, nullptr, &bad, false);
    const QList<Presets::ModReference> executeRefs =
        UpgradeAssessment::replacementReferences({QStringLiteral("parent.jar"), key},
                                                 planLockInfo, nullptr, &bad, true);
    check(bad.isEmpty() && preflightRefs.size() == 2 &&
              preflightRefs.at(0).versionId == QStringLiteral("fa-v4") &&
              preflightRefs.at(1).versionId.isEmpty() &&
              executeRefs.size() == 2 &&
              executeRefs.at(1).versionId == QStringLiteral("xJZxADzI"),
          "T46.27 预检忽略 planResolved 自锁而下载阶段仍保留锁定");

    // ---- T46.28 端到端：父模组要求 Fabric API、列表里 beta 排在前面 ⇒ 只下锁定的 fa-v4 一份 ----
    const QString jars = scratch.filePath(QStringLiteral("jars"));
    QDir().mkpath(jars);
    const bool madeJars =
        makeFakeJar(jars + QStringLiteral("/fa-v4.jar"),
            {{QStringLiteral("fabric.mod.json"), QByteArrayLiteral(R"({"schemaVersion":1,"id":"fabric-api","version":"0.119.4+1.21.4"})")}})
        && makeFakeJar(jars + QStringLiteral("/fa-beta.jar"),
            {{QStringLiteral("fabric.mod.json"), QByteArrayLiteral(R"({"schemaVersion":1,"id":"fabric-api","version":"0.120.0-beta.1+1.21.4"})")}})
        && makeFakeJar(jars + QStringLiteral("/parent.jar"),
            {{QStringLiteral("fabric.mod.json"), QByteArrayLiteral(R"({"schemaVersion":1,"id":"parent","version":"2.0"})")}});
    const QByteArray v4 = fileBytes(jars + QStringLiteral("/fa-v4.jar"));
    const QByteArray beta = fileBytes(jars + QStringLiteral("/fa-beta.jar"));
    const QByteArray parentJar = fileBytes(jars + QStringLiteral("/parent.jar"));
    check(madeJars && !v4.isEmpty() && !beta.isEmpty() && !parentJar.isEmpty(), "T46.28 前提：三个夹具 JAR 做好了");
    const QString v4Name = QStringLiteral("fabric-api-0.119.4+1.21.4.jar");
    server.setVersionsBody(QJsonDocument(QJsonArray{
        modrinthVersion(QStringLiteral("fa-beta"), QStringLiteral("0.120.0-beta.1+1.21.4"), QStringLiteral("beta"),
                        server.base() + QStringLiteral("/fa-beta.jar"),
                        QStringLiteral("fabric-api-0.120.0-beta.1+1.21.4.jar"), sha1Of(beta), beta.size()),
        modrinthVersion(QStringLiteral("fa-v4"), QStringLiteral("0.119.4+1.21.4"), QStringLiteral("release"),
                        server.base() + QStringLiteral("/fa-v4.jar"), v4Name, sha1Of(v4), v4.size()),
    }).toJson(QJsonDocument::Compact));
    QJsonObject parent = modrinthVersion(QStringLiteral("parent-2"), QStringLiteral("2.0"), QStringLiteral("release"),
                                         server.base() + QStringLiteral("/parent.jar"), QStringLiteral("parent-2.0.jar"),
                                         sha1Of(parentJar), parentJar.size());
    parent.insert(QStringLiteral("project_id"), QStringLiteral("parent-mod"));
    parent.insert(QStringLiteral("dependencies"), QJsonArray{QJsonObject{
        {QStringLiteral("project_id"), apiId}, {QStringLiteral("dependency_type"), QStringLiteral("required")}}});
    server.setPath(QStringLiteral("/project/parent-mod/version"),
                   QJsonDocument(QJsonArray{parent}).toJson(QJsonDocument::Compact));
    server.setPath(QStringLiteral("/fa-v4.jar"), v4);
    server.setPath(QStringLiteral("/fa-beta.jar"), beta);
    server.setPath(QStringLiteral("/parent.jar"), parentJar);
    server.setHashAnswer(QByteArray());

    const QString root = scratch.filePath(QStringLiteral("upgrade-e2e"));
    QDir().mkpath(root + QStringLiteral("/mods"));
    ResourceStore store;
    store.setModrinthApiBaseOverride(server.base());
    // 升级流程不挂审阅（InstanceUpdateFlow 不设 review handler），这里也不挂。
    QPointer<Presets::PresetModInstaller> task = new Presets::PresetModInstaller(&store, &store);
    bool finished = false;
    Presets::PresetModInstaller::Result result;
    task->start(references, root, QStringLiteral("1.21.4"), QStringLiteral("fabric"), {}, [] { return false; },
                [&](const Presets::PresetModInstaller::Result &value) { result = value; finished = true; });
    check(pumpUntil([&] { return finished; }, 30000) && result.ok, "T46.28 升级里的模组替换那一趟正常收尾",
          result.lines.join(QStringLiteral("; ")));
    const QStringList installed = QDir(root + QStringLiteral("/mods")).entryList({QStringLiteral("*.jar")}, QDir::Files);
    check(installed == QStringList({v4Name, QStringLiteral("parent-2.0.jar")})
              && server.hits(QStringLiteral("/fa-v4.jar")) == 1 && server.hits(QStringLiteral("/fa-beta.jar")) == 0,
          "★ T46.28 父模组的前置和新增那一行合成一份：mods/ 里只有锁定的 fa-v4，没下 beta",
          installed.join(QStringLiteral(" / ")));
    bool auditLocked = false, parentLocked = false;
    const QJsonObject audit = QJsonDocument::fromJson(fileBytes(root + QStringLiteral("/wtfml.preset-mod-install.json"))).object();
    for (const QJsonValue &file : audit.value(QStringLiteral("plannedFiles")).toArray()) {
        const QJsonObject one = file.toObject();
        if (one.value(QStringLiteral("project")).toString() == QStringLiteral("modrinth:") + apiId)
            auditLocked = one.value(QStringLiteral("versionId")).toString() == QStringLiteral("fa-v4");
        if (one.value(QStringLiteral("project")).toString() == QStringLiteral("modrinth:parent-mod"))
            parentLocked = one.value(QStringLiteral("versionId")).toString() == QStringLiteral("parent-2");
    }
    check(auditLocked, "T46.28 执行记录里 Fabric API 那一项是锁定的 fa-v4");
    check(parentLocked, "T46.28 执行记录里的普通替换项也保持预览版本 parent-2");
    if (task) delete task.data();

    // ---- T46.33 端到端：升级页挑了 0.119.3（T46.32 从真对话框取出的引用）⇒ 下的是 fa-v3，不是默认的 fa-v4 ----
    const bool madeV3 = makeFakeJar(jars + QStringLiteral("/fa-v3.jar"),
        {{QStringLiteral("fabric.mod.json"), QByteArrayLiteral(R"({"schemaVersion":1,"id":"fabric-api","version":"0.119.3+1.21.4"})")}});
    const QByteArray v3 = fileBytes(jars + QStringLiteral("/fa-v3.jar"));
    const QString v3Name = QStringLiteral("fabric-api-0.119.3+1.21.4.jar");
    server.setVersionsBody(QJsonDocument(QJsonArray{
        modrinthVersion(QStringLiteral("fa-beta"), QStringLiteral("0.120.0-beta.1+1.21.4"), QStringLiteral("beta"),
                        server.base() + QStringLiteral("/fa-beta.jar"),
                        QStringLiteral("fabric-api-0.120.0-beta.1+1.21.4.jar"), sha1Of(beta), beta.size()),
        modrinthVersion(QStringLiteral("fa-v4"), QStringLiteral("0.119.4+1.21.4"), QStringLiteral("release"),
                        server.base() + QStringLiteral("/fa-v4.jar"), v4Name, sha1Of(v4), v4.size()),
        modrinthVersion(QStringLiteral("fa-v3"), QStringLiteral("0.119.3+1.21.4"), QStringLiteral("release"),
                        server.base() + QStringLiteral("/fa-v3.jar"), v3Name, sha1Of(v3), v3.size()),
    }).toJson(QJsonDocument::Compact));
    server.setPath(QStringLiteral("/fa-v3.jar"), v3);
    check(madeV3 && !v3.isEmpty() && pagePicked.size() == 1, "T46.33 前提：fa-v3 夹具做好了，手上有 T46.32 的引用");
    const QString pickedRoot = scratch.filePath(QStringLiteral("upgrade-picked"));
    QDir().mkpath(pickedRoot + QStringLiteral("/mods"));
    const int v4Before = server.hits(QStringLiteral("/fa-v4.jar"));
    const int betaBefore = server.hits(QStringLiteral("/fa-beta.jar"));
    QPointer<Presets::PresetModInstaller> pickedTask = new Presets::PresetModInstaller(&store, &store);
    bool pickedDone = false;
    Presets::PresetModInstaller::Result pickedResult;
    pickedTask->start(pagePicked, pickedRoot, QStringLiteral("1.21.4"), QStringLiteral("fabric"), {}, [] { return false; },
                      [&](const Presets::PresetModInstaller::Result &value) { pickedResult = value; pickedDone = true; });
    check(pumpUntil([&] { return pickedDone; }, 30000) && pickedResult.ok, "T46.33 升级页挑的那一版下载那一趟正常收尾",
          pickedResult.lines.join(QStringLiteral("; ")));
    const QStringList pickedInstalled =
        QDir(pickedRoot + QStringLiteral("/mods")).entryList({QStringLiteral("*.jar")}, QDir::Files);
    check(pickedInstalled == QStringList{v3Name} && server.hits(QStringLiteral("/fa-v3.jar")) == 1
              && server.hits(QStringLiteral("/fa-v4.jar")) == v4Before
              && server.hits(QStringLiteral("/fa-beta.jar")) == betaBefore,
          "★ T46.33 升级页改选 0.119.3 ⇒ mods/ 里是锁定的 fa-v3，没下默认的 fa-v4，也没下 beta",
          pickedInstalled.join(QStringLiteral(" / ")));
    if (pickedTask) delete pickedTask.data();
}

}  // namespace

void runFabricApiInstallPageTests() {
    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir sandboxRoot;
    check(sandboxRoot.isValid(), "T46.0 临时数据根目录建出来了");
    if (!sandboxRoot.isValid()) return;
    const QString root = sandboxRoot.path();

    QSettings sandbox;
    const QVariant foldersBefore = sandbox.value(QStringLiteral("Launcher/Folders"));
    const QVariant currentBefore = sandbox.value(QStringLiteral("Launcher/CurrentFolder"));
    const QVariant sourceBefore = sandbox.value(QStringLiteral("Download/Source"));
    sandbox.setValue(QStringLiteral("Launcher/Folders"), QStringList({root}));
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), root);
    sandbox.setValue(QStringLiteral("Download/Source"),
                     LauncherSettings::downloadSourceKey(DownloadSource::Official));
    sandbox.sync();
    AppPaths::setMinecraftDir(root);
    QDir().mkpath(AppPaths::versionsDir());

    FabricApiFixtureServer server;
    const bool serving = server.start();
    check(serving, "T46.0 本机夹具起来了");

    // 版本列表：两条正式版 + 一条更新的 beta（默认要跳过 beta 选 0.119.4）。
    const QString cdn = QStringLiteral("https://cdn.modrinth.com/data/P7dR8mSH/versions/");
    const QByteArray pageVersions = QJsonDocument(QJsonArray{
        modrinthVersion(QStringLiteral("fa-beta"), QStringLiteral("0.120.0-beta.1+1.21.4"), QStringLiteral("beta"),
                        cdn + QStringLiteral("b/fabric-api-0.120.0-beta.1+1.21.4.jar"),
                        QStringLiteral("fabric-api-0.120.0-beta.1+1.21.4.jar"), QString(40, QLatin1Char('b')), 2048),
        modrinthVersion(QStringLiteral("fa-v4"), QStringLiteral("0.119.4+1.21.4"), QStringLiteral("release"),
                        cdn + QStringLiteral("v4/fabric-api-0.119.4+1.21.4.jar"),
                        QStringLiteral("fabric-api-0.119.4+1.21.4.jar"), QString(40, QLatin1Char('4')), 2048),
        modrinthVersion(QStringLiteral("fa-v3"), QStringLiteral("0.119.3+1.21.4"), QStringLiteral("release"),
                        cdn + QStringLiteral("v3/fabric-api-0.119.3+1.21.4.jar"),
                        QStringLiteral("fabric-api-0.119.3+1.21.4.jar"), QString(40, QLatin1Char('3')), 2048),
    }).toJson(QJsonDocument::Compact);

    if (serving) {
        MainWindow window;
        window.show();
        QApplication::processEvents();
        auto *activity = window.findChild<ActivityCenterController *>();
        auto *queue = childOf<DownloadQueueController>(window);
        auto *installPage = childOf<InstallPageController>(window);
        auto *versions = window.findChild<VersionManager *>();
        auto *store = window.findChild<ResourceStore *>();
        QTreeWidget *tree = window.ui()->getLoaderTree();
        QLineEdit *nameEdit = window.ui()->getInstallNameEdit();
        const bool wired = activity != nullptr && queue != nullptr && installPage != nullptr &&
                           versions != nullptr && store != nullptr &&
                           tree != nullptr && nameEdit != nullptr;
        check(wired, "T46.0 任务中心、下载队列、安装页、资源仓库、加载器树、名称框都找得到");
        if (wired) {
            using State = InstallPageController::FabricApiState;
            Tasks::TaskManager *tasks = activity->tasks();
            const QString gameVersion = QStringLiteral("1.21.4");
            const int fabric = 0;
            const int forge = 1;
            const int none = MainWindowUI::modLoaderNoneIndex();
            const int column = MainWindowUI::loaderTreeKeyColumn();
            store->setModrinthApiBaseOverride(server.base());
            server.setVersionsBody(pageVersions);
            FabricApiPromptWatcher answerer(&window);

            // 安装页要真的翻到前面来：× 走视口上的鼠标事件，藏着的树不排布局。
            if (auto *downloadTabs = window.findChild<QTabWidget *>(MainWindowUI::tabWidgetName()))
                downloadTabs->setCurrentIndex(MainWindowUI::downloadTabIndex());
            QApplication::processEvents();

            const auto topRow = [tree, column](int role) -> QTreeWidgetItem * {
                for (int i = 0; i < tree->topLevelItemCount(); ++i)
                    if (tree->topLevelItem(i)->data(column, Qt::UserRole).toInt() == role) return tree->topLevelItem(i);
                return nullptr;
            };
            const auto apiRow = [&] { return topRow(MainWindowUI::installFabricApiRowRole()); };
            const auto subText = [column](QTreeWidgetItem *item) {
                return item != nullptr ? item->data(column, MainWindowUI::rowSubTextRole()).toString() : QString();
            };
            const auto clearable = [column](QTreeWidgetItem *item) {
                return item != nullptr && item->data(column, MainWindowUI::rowClearRole()).toBool();
            };
            const auto childFor = [column](QTreeWidgetItem *row, const QString &versionId) -> QTreeWidgetItem * {
                for (int i = 0; row != nullptr && i < row->childCount(); ++i)
                    if (row->child(i)->data(column, Qt::UserRole).toString() == versionId) return row->child(i);
                return nullptr;
            };
            const auto clickRow = [tree](QTreeWidgetItem *item) {
                if (item == nullptr) return;
                QMetaObject::invokeMethod(tree, "itemClicked", Qt::DirectConnection, Q_ARG(QTreeWidgetItem *, item),
                                          Q_ARG(int, 0));
                QApplication::processEvents();
            };
            // 行尾 × 必须走真的鼠标事件：产品把它接在视口的事件过滤器上。
            const auto clickClear = [tree](QTreeWidgetItem *item) {
                if (item == nullptr) return;
                tree->scrollToItem(item);
                const QPoint pos = VersionTreeDelegate::clearRect(tree->visualItemRect(item)).center();
                QWidget *viewport = tree->viewport();
                const QPointF local(pos);
                const QPointF global(viewport->mapToGlobal(pos));
                QMouseEvent press(QEvent::MouseButtonPress, local, global, Qt::LeftButton, Qt::LeftButton,
                                  Qt::NoModifier);
                QApplication::sendEvent(viewport, &press);
                QMouseEvent release(QEvent::MouseButtonRelease, local, global, Qt::LeftButton, Qt::NoButton,
                                    Qt::NoModifier);
                QApplication::sendEvent(viewport, &release);
                QApplication::processEvents();
            };
            const QString listPath = QStringLiteral("/project/%1/version").arg(FabricApi::modrinthProjectId());
            const auto openWith = [&](FabricApiFixtureServer::Mode mode) {
                server.setMode(mode);
                const int before = server.hits(listPath);
                installPage->openPage(gameVersion);
                // 本节只验 Fabric API。开页还会排入各加载器的外网查询，可能占满四个控制请求名额。
                // 在事件循环首次派发前用空版本取消同类作业，隔离空版本的错误信号。
                {
                    const QSignalBlocker block(versions);
                    for (int i = 0; i < MainWindowUI::modLoaderOptionTexts().size(); ++i) {
                        VersionManager::LoaderKind kind;
                        if (VersionManager::loaderKindFromIndex(i, &kind))
                            versions->requestLoaderVersions({}, kind);
                    }
                }
                const State want = mode == FabricApiFixtureServer::Mode::Hold ? State::Fetching
                    : mode == FabricApiFixtureServer::Mode::Serve ? State::Ready
                    : mode == FabricApiFixtureServer::Mode::Error ? State::Failed : State::Empty;
                return pumpUntil([&] {
                    return server.hits(listPath) > before && installPage->fabricApiState() == want;
                }, 8000);
            };
            const auto taskTargeting = [tasks](const QString &target) {
                for (const Tasks::TaskSnapshot &task : tasks->active())
                    if (task.targetId == target) return task.id;
                return Tasks::invalidTaskId();
            };
            // 点「安装」：下载器标成忙，任务停在队列里；回这一趟写出来的日志、排进去的任务 id。
            struct Click { QStringList log; Tasks::TaskId id = Tasks::invalidTaskId(); };
            const auto clickInstall = [&](const QString &name) {
                window.seedDownloadInFlightForTest(true);
                const qsizetype logBefore = messagesSnapshot().size();
                installPage->installClicked();
                QApplication::processEvents();
                Click click;
                click.log = messagesSnapshot().mid(logBefore);
                click.id = taskTargeting(name);
                return click;
            };
            const auto cancelQueued = [&](Tasks::TaskId id) {
                if (id != Tasks::invalidTaskId()) queue->cancelQueued(id);
                window.seedDownloadInFlightForTest(false);
                QApplication::processEvents();
            };
            const QString withApiLog = QStringLiteral("将同时安装 Fabric API");
            const QString skippedLog = QStringLiteral("实例中已有 Fabric API，未重复安装。");

            // ---- T46.10 显隐与位置：只跟着 Fabric 出现，紧贴 Fabric 行下方 ----
            {
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.10 前提：Fabric API 列表到了");
                QTreeWidgetItem *api = apiRow();
                QTreeWidgetItem *fabricRow = topRow(fabric);
                check(api != nullptr && fabricRow != nullptr &&
                          tree->indexOfTopLevelItem(api) == tree->indexOfTopLevelItem(fabricRow) + 1,
                      "★ T46.10 「Fabric API」那一行排在 Fabric 行正下方");
                check(api != nullptr && api->isHidden(), "★ T46.10 进页时（没选加载器）那一行藏着");
                installPage->selectLoader(fabric);
                check(api != nullptr && !api->isHidden() && api->text(column) == FabricApi::title(),
                      "★ T46.10 选中 Fabric：那一行露出来，左边写「Fabric API」");
                installPage->selectLoader(forge);
                check(api != nullptr && api->isHidden() && subText(api).isEmpty() && !clearable(api),
                      "★ T46.10 换成 Forge：那一行藏起来，不留小字和 ×");
                installPage->selectLoader(fabric);
                installPage->selectLoader(none);
                check(api != nullptr && api->isHidden(), "★ T46.10 退回「不安装（纯原版）」：那一行藏起来");
            }

            // ---- T46.11 默认自动选最新正式版；× 不装；改选一版；取消 Fabric 后回到自动 ----
            {
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.11 前提：Fabric API 列表到了");
                installPage->selectLoader(fabric);
                QTreeWidgetItem *api = apiRow();
                check(subText(api) == QStringLiteral("0.119.4") && clearable(api) &&
                          installPage->fabricApiChoice() != nullptr &&
                          installPage->fabricApiChoice()->id == QStringLiteral("fa-v4"),
                      "★ T46.11 默认带最新正式版（跳过更新的 beta），小字写「0.119.4」、行尾有 ×", subText(api));
                check(api != nullptr && api->childCount() == 3 && childFor(api, QStringLiteral("fa-beta")) != nullptr &&
                          subText(childFor(api, QStringLiteral("fa-beta"))) == MainWindowUI::loaderVersionBetaSubText() &&
                          childFor(api, QStringLiteral("fa-v3")) != nullptr &&
                          childFor(api, QStringLiteral("fa-v3"))->text(column) == QStringLiteral("0.119.3"),
                      "T46.11 底下列着三版（显示去掉「+游戏版本」的版本号，beta 标「测试版」）");
                const bool collapsedBefore = api != nullptr && !api->isExpanded();
                clickClear(api);
                check(subText(api) == MainWindowUI::fabricApiDeclinedText() && !clearable(api) &&
                          api->toolTip(column) == MainWindowUI::fabricApiDeclinedToolTip() &&
                          installPage->fabricApiChoice() == nullptr,
                      "★ T46.11 点 ×（真鼠标）：小字改成「不安装」、× 消失、悬停提示说明依赖", subText(api));
                check(collapsedBefore && api != nullptr && !api->isExpanded() &&
                          installPage->selectedLoader() == fabric,
                      "★ T46.11 点 × 那一下没有顺手展开那一行，Fabric 本身仍选着");
                clickRow(api);
                check(api != nullptr && api->isExpanded(), "T46.11 点那一行：展开版本列表");
                clickRow(childFor(api, QStringLiteral("fa-v3")));
                check(subText(api) == QStringLiteral("0.119.3") && clearable(api) && !api->isExpanded() &&
                          installPage->fabricApiChoice() != nullptr &&
                          installPage->fabricApiChoice()->id == QStringLiteral("fa-v3"),
                      "★ T46.11 改选 0.119.3：重新带上、钉住这一版，列表收起", subText(api));
                installPage->selectLoader(none);
                installPage->selectLoader(fabric);
                check(subText(api) == QStringLiteral("0.119.4") && installPage->fabricApiChoice() != nullptr &&
                          installPage->fabricApiChoice()->id == QStringLiteral("fa-v4"),
                      "★ T46.11 取消 Fabric 再选回来：回到自动（最新正式版）", subText(api));
                clickClear(api);
                installPage->selectLoader(none);
                installPage->selectLoader(fabric);
                check(subText(api) == QStringLiteral("0.119.4") && clearable(api),
                      "★ T46.11 点过 × 之后取消 Fabric 再选回来：也回到自动", subText(api));
                clickClear(api);
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.11 前提：重新进页，列表又到了");
                installPage->selectLoader(fabric);
                check(subText(apiRow()) == QStringLiteral("0.119.4") && clearable(apiRow()),
                      "★ T46.11 重新进安装页：回到自动", subText(apiRow()));
            }

            // ---- T46.15 改选 Fabric API 不改默认名 ----
            {
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.15 前提：Fabric API 列表到了");
                installPage->selectLoader(fabric);
                const QString name = nameEdit->text();
                QTreeWidgetItem *api = apiRow();
                clickRow(api);
                clickRow(childFor(api, QStringLiteral("fa-v3")));
                const QString pinned = nameEdit->text();
                clickClear(api);
                check(!name.isEmpty() && pinned == name && nameEdit->text() == name &&
                          installPage->defaultInstanceName() == name && !name.contains(QStringLiteral("0.119")),
                      "★ T46.15 改选 / 不装 Fabric API：名称框里的默认名不变（Fabric API 不进默认名）",
                      name + QStringLiteral(" → ") + pinned + QStringLiteral(" → ") + nameEdit->text());
            }

            // ---- T46.12 列表失败 / 为空 / 过期回复 ----
            {
                const qsizetype logBefore = messagesSnapshot().size();
                check(openWith(FabricApiFixtureServer::Mode::Error), "T46.12 前提：版本列表回 500");
                installPage->selectLoader(fabric);
                QTreeWidgetItem *api = apiRow();
                check(api != nullptr && !api->isHidden() && subText(api) == MainWindowUI::loaderVersionFailedText() &&
                          api->childCount() == 0 && !clearable(api) && installPage->fabricApiChoice() == nullptr,
                      "★ T46.12 列表取不到：小字「列表获取失败」，没有子条目、没有 ×", subText(api));
                check(countOccurrences(messagesSnapshot().mid(logBefore),
                                       QStringLiteral("未获取到 Fabric API 在 1.21.4 上的版本列表")) == 1,
                      "T46.12 取不到的原因写进日志");
                const QString failedName = QStringLiteral("fa-list-failed");
                nameEdit->setText(failedName);
                const Click click = clickInstall(failedName);
                check(click.id != Tasks::invalidTaskId() && countOccurrences(click.log, withApiLog) == 0,
                      "★ T46.12 列表取不到时点安装：照常排队，不带 Fabric API", click.log.join(QStringLiteral(" / ")));
                cancelQueued(click.id);

                check(openWith(FabricApiFixtureServer::Mode::Empty), "T46.12 前提：版本列表回空表");
                installPage->selectLoader(fabric);
                api = apiRow();
                check(api != nullptr && subText(api) == MainWindowUI::loaderVersionUnavailableText() &&
                          api->childCount() == 0 && !clearable(api) && installPage->fabricApiChoice() == nullptr,
                      "★ T46.12 列表为空：小字「无可用版本」，没有子条目、没有 ×", subText(api));
                const QString emptyName = QStringLiteral("fa-list-empty");
                nameEdit->setText(emptyName);
                const Click emptyClick = clickInstall(emptyName);
                check(emptyClick.id != Tasks::invalidTaskId() && countOccurrences(emptyClick.log, withApiLog) == 0,
                      "★ T46.12 列表为空时点安装：照常排队，不带 Fabric API");
                cancelQueued(emptyClick.id);

                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.12 前提：列表到了");
                installPage->selectLoader(fabric);
                installPage->onFabricApiVersionsFinished(FabricApi::requestKey(QStringLiteral("1.20.1")), {},
                                                         QStringLiteral("stale"));
                installPage->onFabricApiVersionsFinished(QStringLiteral("resource-page-key"), {}, QString());
                check(installPage->fabricApiState() == State::Ready && subText(apiRow()) == QStringLiteral("0.119.4") &&
                          apiRow()->childCount() == 3,
                      "★ T46.12 别的游戏版本 / 别人的钥匙的回复不认：那一行不变", subText(apiRow()));
            }

            // ---- T46.9 已有实例（校验并修复）里已经有 Fabric API：不再带一份 ----
            {
                const QString name = QStringLiteral("fa-repair");
                writeFileAt(AppPaths::versionJsonPath(name), QByteArrayLiteral("{\"id\":\"fa-repair\"}"));
                const QString mods = AppPaths::versionDir(name) + QStringLiteral("/mods");
                QDir().mkpath(mods);
                answerer.answers.insert(QStringLiteral("实例已存在"), 0);

                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.9 前提：列表到了");
                installPage->selectLoader(fabric);
                nameEdit->setText(name);
                qsizetype shownBefore = answerer.count();
                const Click bare = clickInstall(name);
                check(answerer.since(shownBefore).contains(QStringLiteral("实例已存在")) &&
                          bare.id != Tasks::invalidTaskId() && countOccurrences(bare.log, withApiLog) == 1 &&
                          countOccurrences(bare.log, skippedLog) == 0,
                      "T46.9 对照：实例里还没有 Fabric API 时，修复也带上默认那一版",
                      bare.log.join(QStringLiteral(" / ")));
                cancelQueued(bare.id);

                const bool made = makeFakeJar(mods + QStringLiteral("/renamed-api.jar"),
                    {{QStringLiteral("fabric.mod.json"),
                      QByteArrayLiteral(R"({"schemaVersion":1,"id":"fabric-api","version":"0.118.0+1.21.4"})")}});
                check(made, "T46.9 前提：实例 mods/ 里摆一份（改过名的）Fabric API");
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.9 前提：重新进页");
                installPage->selectLoader(fabric);
                nameEdit->setText(name);
                shownBefore = answerer.count();
                const Click repair = clickInstall(name);
                check(answerer.since(shownBefore).contains(QStringLiteral("实例已存在")) &&
                          repair.id != Tasks::invalidTaskId() && countOccurrences(repair.log, skippedLog) == 1 &&
                          countOccurrences(repair.log, withApiLog) == 0,
                      "★ T46.9 实例里已有 Fabric API：修复照常排队，不带第二份，日志写「实例中已有 Fabric API，未重复安装。」",
                      repair.log.join(QStringLiteral(" / ")));
                cancelQueued(repair.id);
                answerer.answers.remove(QStringLiteral("实例已存在"));
                QDir(AppPaths::versionDir(name)).removeRecursively();
            }

            // ---- T46.14 列表还没回来就点安装：问一句；「不安装并继续」照常排队、不带；取消就不排队 ----
            {
                check(openWith(FabricApiFixtureServer::Mode::Hold), "T46.14 前提：版本列表挂着不回");
                installPage->selectLoader(fabric);
                check(subText(apiRow()) == MainWindowUI::loaderVersionFetchingText() && !clearable(apiRow()),
                      "T46.14 列表没到：小字「正在获取…」，没有 ×", subText(apiRow()));
                const QString name = QStringLiteral("fa-pending");
                nameEdit->setText(name);
                answerer.answers.insert(MainWindowUI::fabricApiPendingTitle(), 0);
                qsizetype shownBefore = answerer.count();
                const Click go = clickInstall(name);
                check(answerer.since(shownBefore) == QStringList{MainWindowUI::fabricApiPendingTitle()} &&
                          go.id != Tasks::invalidTaskId() && countOccurrences(go.log, withApiLog) == 0,
                      "★ T46.14 问「Fabric API 列表获取中」，点「不安装并继续」：照常排队，不带 Fabric API",
                      answerer.since(shownBefore).join(QStringLiteral(" / ")));
                cancelQueued(go.id);

                check(window.ui()->getGameStack()->currentIndex() == MainWindowUI::downloadGameTreeIndex(),
                      "T46.14 排进去之后照 #168 收起安装页");
                // 收页之后重新进一次（列表仍挂着不回），再验「取消」那一颗。
                check(openWith(FabricApiFixtureServer::Mode::Hold), "T46.14 前提：重新进页，列表仍挂着");
                installPage->selectLoader(fabric);
                const QString cancelled = QStringLiteral("fa-pending-cancel");
                nameEdit->setText(cancelled);
                answerer.answers.insert(MainWindowUI::fabricApiPendingTitle(), 1);
                shownBefore = answerer.count();
                const Click back = clickInstall(cancelled);
                check(answerer.since(shownBefore) == QStringList{MainWindowUI::fabricApiPendingTitle()} &&
                          back.id == Tasks::invalidTaskId() &&
                          window.ui()->getGameStack()->currentIndex() == MainWindowUI::downloadGameInstallIndex(),
                      "★ T46.14 那一问点「取消」：不排队，留在安装页");
                cancelQueued(back.id);
                answerer.answers.remove(MainWindowUI::fabricApiPendingTitle());
                // 换一个回复方式重新进页：挂着的那一趟按同一把钥匙被换掉（ResourceStore::fetchVersions）。
                check(openWith(FabricApiFixtureServer::Mode::Serve), "T46.14 收尾：重新进页，列表照常到");
            }

            // ---- T46.16–T46.20 新建服务端页的「Fabric API」那一行（#167 第二批）----
            //
            // 同一个夹具：服务端页用自己的请求键（FabricApi::serverRequestKey），不顶掉安装页那一发。
            // 创建 / 修复只验点击那一刻（带不带、写不写记录、日志、排不排队），任务停在队列里就取消。
            installPage->backToVersionTree();
            QApplication::processEvents();
            {
                using ApiState = ServerVersionPicker::FabricApiState;
                auto *download = byObjectName<QPushButton>(&window, MainWindowUI::downloadNewServerButtonName());
                NewServerPage *page = nullptr;
                ServerVersionPicker *picker = nullptr;
                QComboBox *combo = nullptr;
                const auto selectFlavor = [&](const QString &token) {
                    auto *list = page != nullptr ? page->findChild<QListWidget *>(MainWindowUI::newServerFlavorListName())
                                                 : nullptr;
                    for (int i = 0; list != nullptr && i < list->count(); ++i)
                        if (list->item(i)->data(Qt::UserRole).toString() == token) list->setCurrentRow(i);
                    QApplication::processEvents();  // 版本选择器的 refresh 排在下一拍
                    QApplication::processEvents();
                    return page != nullptr && page->flavorToken() == token;
                };
                // 每次开页都先停在原版（同产品），再切到 @p token 那一档。
                const auto openForm = [&](const QString &token) {
                    if (download == nullptr) return false;
                    download->setProperty("selectedVersion", gameVersion);
                    download->click();
                    QApplication::processEvents();
                    page = byObjectName<NewServerPage>(&window, MainWindowUI::newServerPageName());
                    picker = page != nullptr ? childOf<ServerVersionPicker>(*page) : nullptr;
                    combo = page != nullptr ? page->findChild<QComboBox *>(MainWindowUI::newServerFabricApiEditName() +
                                                                          QStringLiteral("Combo"))
                                            : nullptr;
                    return picker != nullptr && combo != nullptr && selectFlavor(token);
                };
                const auto waitApi = [&](ApiState want) {
                    return pumpUntil([&] { return picker != nullptr && picker->fabricApiState() == want; }, 8000);
                };
                const auto refetch = [&](FabricApiFixtureServer::Mode mode) {
                    server.setMode(mode);
                    emit page->versionsRetryRequested();  // 那一行的「刷新」
                    QApplication::processEvents();
                    QApplication::processEvents();
                };
                const auto items = [&] {
                    QStringList shown;
                    for (int i = 0; combo != nullptr && i < combo->count(); ++i) shown.append(combo->itemText(i));
                    return shown;
                };
                const auto choiceId = [&] {
                    const ResourceCatalog::VersionEntry *choice = picker != nullptr ? picker->fabricApiChoice() : nullptr;
                    return choice != nullptr ? choice->id : QString();
                };
                const auto placeholder = [&] {
                    return combo != nullptr ? combo->lineEdit()->placeholderText() : QString();
                };
                const auto taskTitled = [tasks](const QString &title) {
                    for (const Tasks::TaskSnapshot &task : tasks->active())
                        if (task.title == title) return task.id;
                    return Tasks::invalidTaskId();
                };
                const auto setField = [&](const QString &name, const QString &text) {
                    if (auto *edit = page != nullptr ? page->findChild<QLineEdit *>(name) : nullptr) edit->setText(text);
                };
                // 点「创建」：下载器标成忙，安装任务停在队列里。加载器 / 安装器版本在点之前现填
                // （那两格的列表走真网络，回来得早晚不定）。
                const auto create = [&](const QString &id) {
                    setField(MainWindowUI::newServerNameEditName(), id);
                    setField(MainWindowUI::newServerLoaderEditName(), QStringLiteral("0.16.10"));
                    setField(MainWindowUI::newServerInstallerEditName(), QStringLiteral("1.0.1"));
                    window.seedDownloadInFlightForTest(true);
                    const qsizetype logBefore = messagesSnapshot().size();
                    page->accept();
                    QApplication::processEvents();
                    Click click;
                    click.log = messagesSnapshot().mid(logBefore);
                    click.id = taskTitled(QStringLiteral("安装服务端 %1").arg(id));
                    return click;
                };
                const auto recordOf = [](const QString &id) {
                    QList<VersionManager::ResourceFile> files;
                    const QJsonArray rows = ServerRegistry::readMeta(id).instanceFiles;
                    if (!VersionManager::instanceFilesFromJson(rows, &files)) files.clear();
                    return files;
                };
                const QString declined = MainWindowUI::fabricApiDeclinedText();

                // ---- T46.16 显隐与默认：只跟着 Fabric 出现；默认最新正式版，末尾「不安装」----
                const bool opened = openForm(QStringLiteral("vanilla"));
                check(opened, "T46.16 前提：新建服务端页开出来，找得到版本选择器和「Fabric API」那一格");
                if (opened) {
                    check(!combo->isVisibleTo(page) && page->fabricApiIndex() == -1 && !page->fabricApiDeclined(),
                          "T46.16 原版那一档不露「Fabric API」，读回不装");
                    server.setMode(FabricApiFixtureServer::Mode::Serve);
                    selectFlavor(QStringLiteral("fabric"));
                    check(waitApi(ApiState::Ready) && combo->isVisibleTo(page) && combo->isEnabled(),
                          "T46.16 切到 Fabric：露出「Fabric API」，列表到了");
                    check(items() == QStringList({QStringLiteral("0.120.0-beta.1 %1").arg(MainWindowUI::loaderVersionBetaSubText()),
                                                  QStringLiteral("0.119.4"), QStringLiteral("0.119.3"), declined}) &&
                              combo->currentIndex() == 1 && choiceId() == QStringLiteral("fa-v4") &&
                              !page->fabricApiDeclined(),
                          "★ T46.16 下拉框：各版本（测试版标出来）+ 末尾「不安装」，默认最新正式版 0.119.4",
                          items().join(QStringLiteral(" / ")));
                    selectFlavor(QStringLiteral("forge"));
                    check(!combo->isVisibleTo(page) && page->fabricApiIndex() == -1 && !page->fabricApiDeclined(),
                          "T46.16 换到 Forge：那一行收起，读回不装");
                    selectFlavor(QStringLiteral("fabric"));

                    // ---- T46.17 选「不安装」/ 改选别的版本 ----
                    combo->setCurrentIndex(combo->count() - 1);
                    check(page->fabricApiDeclined() && page->fabricApiIndex() == -1 && picker->fabricApiChoice() == nullptr &&
                              combo->toolTip() == MainWindowUI::fabricApiDeclinedToolTip(),
                          "★ T46.17 选「不安装」：读回不装，悬停提示「多数 Fabric 模组依赖 Fabric API。」");
                    combo->setCurrentIndex(2);
                    check(!page->fabricApiDeclined() && choiceId() == QStringLiteral("fa-v3") && combo->toolTip().isEmpty(),
                          "T46.17 改选 0.119.3：读回那一版，提示撤掉");

                    // ---- T46.18 列表获取失败 / 为空；别的请求键的答复不串进来 ----
                    refetch(FabricApiFixtureServer::Mode::Error);
                    check(waitApi(ApiState::Failed) && !combo->isEnabled() &&
                              placeholder() == MainWindowUI::loaderVersionFailedText() &&
                              picker->fabricApiChoice() == nullptr && page->fabricApiIndex() == -1,
                          "★ T46.18 列表获取失败：框点不动，写「列表获取失败」，不带", placeholder());
                    refetch(FabricApiFixtureServer::Mode::Empty);
                    check(waitApi(ApiState::Empty) && !combo->isEnabled() &&
                              placeholder() == MainWindowUI::loaderVersionUnavailableText() &&
                              picker->fabricApiChoice() == nullptr,
                          "★ T46.18 没有可用版本：框点不动，写「无可用版本」，不带", placeholder());
                    refetch(FabricApiFixtureServer::Mode::Serve);
                    check(waitApi(ApiState::Ready) && choiceId() == QStringLiteral("fa-v4"),
                          "T46.18 点「刷新」后列表照常到，回到默认那一版");
                    emit store->versionsFinished(FabricApi::serverRequestKey(QStringLiteral("1.20.1")), {},
                                                 QStringLiteral("stale"));
                    emit store->versionsFinished(FabricApi::requestKey(gameVersion), {}, QStringLiteral("install page"));
                    QApplication::processEvents();
                    check(picker->fabricApiState() == ApiState::Ready && choiceId() == QStringLiteral("fa-v4"),
                          "T46.18 别的游戏版本、安装页那一发的答复不串进这一页");

                    // ---- T46.19 创建：选的那一版写进服务端记录；「不安装」不写；列表没到先问一句 ----
                    const QString withApi = QStringLiteral("fa-srv");
                    const Click made = create(withApi);
                    const QList<VersionManager::ResourceFile> saved = recordOf(withApi);
                    check(saved.size() == 1 && saved.first().filename == QStringLiteral("fabric-api-0.119.4+1.21.4.jar") &&
                              saved.first().sha1 == QString(40, QLatin1Char('4')),
                          "★ T46.19 建服务端：默认那一版写进服务端记录（instanceFiles）",
                          QString::number(saved.size()));
                    check(made.id != Tasks::invalidTaskId() &&
                              countOccurrences(made.log, QStringLiteral("将同时安装 Fabric API 0.119.4。")) == 1,
                          "★ T46.19 安装照常排队，日志写「将同时安装 Fabric API 0.119.4。」",
                          made.log.join(QStringLiteral(" / ")));
                    cancelQueued(made.id);

                    const QString without = QStringLiteral("fa-srv-none");
                    check(openForm(QStringLiteral("fabric")) && waitApi(ApiState::Ready), "T46.19 前提：再开一次页");
                    combo->setCurrentIndex(combo->count() - 1);
                    const Click bare = create(without);
                    check(bare.id != Tasks::invalidTaskId() && countOccurrences(bare.log, withApiLog) == 0 &&
                              ServerRegistry::readMeta(without).instanceFiles.isEmpty(),
                          "★ T46.19 选了「不安装」：照常排队，不带、不写记录、不写日志",
                          bare.log.join(QStringLiteral(" / ")));
                    cancelQueued(bare.id);
                    check(openForm(QStringLiteral("fabric")) && picker->fabricApiState() == ApiState::Ready &&
                              combo->currentIndex() == 1 && choiceId() == QStringLiteral("fa-v4"),
                          "★ T46.19 再开一次页：回到默认那一版，不留上一个服务端选的「不安装」");

                    refetch(FabricApiFixtureServer::Mode::Hold);
                    check(picker->fabricApiState() == ApiState::Fetching && !combo->isEnabled() &&
                              placeholder() == MainWindowUI::loaderVersionFetchingText(),
                          "T46.19 前提：列表挂着不回，框里写「正在获取…」", placeholder());
                    const QString pending = MainWindowUI::fabricApiPendingTitle();
                    answerer.answers.insert(pending, 0);
                    qsizetype shownBefore = answerer.count();
                    const QString skipped = QStringLiteral("fa-srv-pending");
                    const Click go = create(skipped);
                    check(answerer.since(shownBefore) == QStringList{pending} && go.id != Tasks::invalidTaskId() &&
                              countOccurrences(go.log, withApiLog) == 0 &&
                              ServerRegistry::readMeta(skipped).instanceFiles.isEmpty(),
                          "★ T46.19 列表没到就点创建：问「Fabric API 列表获取中」，「不安装并继续」照常建、不带",
                          answerer.since(shownBefore).join(QStringLiteral(" / ")));
                    cancelQueued(go.id);
                    check(openForm(QStringLiteral("fabric")) && picker->fabricApiState() == ApiState::Fetching,
                          "T46.19 前提：再开一次页，列表仍挂着");
                    answerer.answers.insert(pending, 1);
                    shownBefore = answerer.count();
                    const QString cancelled = QStringLiteral("fa-srv-cancel");
                    const Click back = create(cancelled);
                    check(answerer.since(shownBefore) == QStringList{pending} && back.id == Tasks::invalidTaskId() &&
                              !QFileInfo::exists(AppPaths::serverDir(cancelled)),
                          "★ T46.19 那一问点「取消」：不建服务端、不排队，留在这一页");
                    cancelQueued(back.id);
                    answerer.answers.remove(pending);
                    refetch(FabricApiFixtureServer::Mode::Serve);
                    check(waitApi(ApiState::Ready), "T46.19 收尾：点「刷新」，列表照常到");
                    page->reject();
                    QApplication::processEvents();

                    // ---- T46.20 修复：读回记录、按 mods/ 判重 ----
                    // 走那一行行尾的「修复」（未装好的服务端点它就是安装，同 T45.9）。
                    auto *serverChip = byObjectName<QPushButton>(
                        &window, MainWindowUI::instanceModeButtonName(MainWindowUI::InstanceMode::Server));
                    auto *clientChip = byObjectName<QPushButton>(
                        &window, MainWindowUI::instanceModeButtonName(MainWindowUI::InstanceMode::Client));
                    auto *serverTree = byObjectName<QTreeWidget>(&window, MainWindowUI::serverListName());
                    auto *rowDelegate =
                        serverTree != nullptr ? qobject_cast<ListRowDelegate *>(serverTree->itemDelegate()) : nullptr;
                    if (serverChip != nullptr) serverChip->click();
                    QApplication::processEvents();
                    const auto repair = [&](const QString &id) {
                        Click click;
                        QModelIndex index;  // 每次现取：安装会重建服务端列表
                        for (int i = 0; serverTree != nullptr && i < serverTree->topLevelItemCount(); ++i)
                            if (serverTree->topLevelItem(i)->data(0, Qt::UserRole).toString() == id)
                                index = serverTree->model()->index(i, 0);
                        if (!index.isValid() || rowDelegate == nullptr) return click;
                        window.seedDownloadInFlightForTest(true);
                        const qsizetype logBefore = messagesSnapshot().size();
                        emit rowDelegate->actionTriggered(index, ListRowDelegate::Action::Launch);
                        QApplication::processEvents();
                        click.log = messagesSnapshot().mid(logBefore);
                        click.id = taskTitled(QStringLiteral("安装服务端 %1").arg(id));
                        return click;
                    };
                    const auto putApiJar = [](const QString &id) {
                        const QString mods = AppPaths::serverDir(id) + QStringLiteral("/mods");
                        QDir().mkpath(mods);
                        QFile jar(mods + QStringLiteral("/fabric-api-0.118.0+1.21.4.jar"));
                        return jar.open(QIODevice::WriteOnly) && jar.write("jar") == 3;
                    };

                    const Click plain = repair(withApi);
                    check(plain.id != Tasks::invalidTaskId() && countOccurrences(plain.log, skippedLog) == 0,
                          "T46.20 对照：mods/ 里还没有 Fabric API 时，修复照常排队（带记录里那一版）",
                          plain.log.join(QStringLiteral(" / ")));
                    cancelQueued(plain.id);

                    check(putApiJar(withApi) && putApiJar(without), "T46.20 前提：两个服务端的 mods/ 里都摆一份 Fabric API");
                    const Click dedupe = repair(withApi);
                    check(dedupe.id != Tasks::invalidTaskId() && countOccurrences(dedupe.log, skippedLog) == 1,
                          "★ T46.20 修复读回记录、mods/ 里已有 Fabric API：照常排队，不带第二份，"
                          "日志写「实例中已有 Fabric API，未重复安装。」",
                          dedupe.log.join(QStringLiteral(" / ")));
                    cancelQueued(dedupe.id);

                    const Click none = repair(without);
                    check(none.id != Tasks::invalidTaskId() && countOccurrences(none.log, skippedLog) == 0,
                          "★ T46.20 当初选了「不安装」的服务端：记录里没有，修复不带、不判重",
                          none.log.join(QStringLiteral(" / ")));
                    cancelQueued(none.id);

                    // 记录被改坏（文件名带路径）⇒ 读回不过闸，只修服务端本身。
                    ServerModel::Info tampered = ServerRegistry::readMeta(withApi);
                    QJsonArray rows = tampered.instanceFiles;
                    if (!rows.isEmpty()) {
                        QJsonObject row = rows.first().toObject();
                        row.insert(QStringLiteral("filename"), QStringLiteral("../evil.jar"));
                        rows[0] = row;
                    }
                    tampered.instanceFiles = rows;
                    QString writeProblem;
                    check(!rows.isEmpty() && ServerRegistry::writeMeta(withApi, tampered, &writeProblem),
                          "T46.20 前提：把记录改坏", writeProblem);
                    const Click guarded = repair(withApi);
                    check(guarded.id != Tasks::invalidTaskId() && countOccurrences(guarded.log, skippedLog) == 0,
                          "★ T46.20 记录被改坏：读回不过闸，修复只修服务端本身",
                          guarded.log.join(QStringLiteral(" / ")));
                    cancelQueued(guarded.id);

                    // ---- T46.21 菜单摆不摆「修复」（ServerMenuController::showsRepair，showFor 用的就是它）----
                    // 装好 = 根目录有 fabric-server-launch.jar（ServerRegistry::describe 的判据）。
                    tampered.instanceFiles = VersionManager::instanceFilesToJson(saved);
                    check(ServerRegistry::writeMeta(withApi, tampered, &writeProblem),
                          "T46.21 前提：把记录改回默认那一版", writeProblem);
                    check(ServerMenuController::showsRepair(withApi),
                          "★ T46.21 服务端没装好：照旧摆「修复」");
                    const auto markInstalled = [](const QString &id) {
                        QFile launch(AppPaths::serverDir(id) + QStringLiteral("/fabric-server-launch.jar"));
                        return launch.open(QIODevice::WriteOnly) && launch.write("jar") == 3;
                    };
                    const QString modsDir = AppPaths::serverDir(withApi) + QStringLiteral("/mods/");
                    const QString otherApi = modsDir + QStringLiteral("fabric-api-0.118.0+1.21.4.jar");
                    check(markInstalled(withApi) && markInstalled(without) &&
                              ServerRegistry::describe(withApi).installed && QFileInfo::exists(otherApi) &&
                              !QFileInfo::exists(modsDir + saved.value(0).filename),
                          "T46.21 前提：两个服务端都装好；mods/ 里只有另一版 Fabric API，记录里那一版不在");
                    check(!ServerMenuController::showsRepair(withApi),
                          "★ T46.21 装好了、记录里那一版不在，但 mods/ 里另有 fabric-api*.jar：不摆「修复」");
                    check(QFile::rename(otherApi, otherApi + QStringLiteral(".disabled")) &&
                              !ServerMenuController::showsRepair(withApi),
                          "★ T46.21 另一版是 .jar.disabled 也算有：不摆「修复」");
                    check(QFile::remove(otherApi + QStringLiteral(".disabled")) &&
                              ServerMenuController::showsRepair(withApi),
                          "★ T46.21 装好了、记录里的附带文件在 mods/ 里缺着：摆「修复」");
                    check(ServerRegistry::readMeta(without).instanceFiles.isEmpty() &&
                              !ServerMenuController::showsRepair(without),
                          "★ T46.21 装好了、记录里没有附带文件：不摆「修复」");
                    QFile::remove(AppPaths::serverDir(withApi) + QStringLiteral("/fabric-server-launch.jar"));
                    QFile::remove(AppPaths::serverDir(without) + QStringLiteral("/fabric-server-launch.jar"));
                    if (clientChip != nullptr) clientChip->click();
                    QApplication::processEvents();
                }
                if (download != nullptr) download->setProperty("selectedVersion", QVariant());
            }

            installPage->backToVersionTree();
            if (window.ui()->overlay()->isOpen()) window.ui()->overlay()->closeOverlay();
            store->setModrinthApiBaseOverride(QString());
            QApplication::processEvents();
        }
    }

    // ---- T46.13 预设模组里也有 Fabric API：盘点判为已装，不下第二份 ----
    if (serving) runPresetDedupeCase(server);

    // ---- T46.22–T46.28 实例升级切到 Fabric：模组检查表里新增的「Fabric API」那一行 ----
    if (serving) runUpgradeCases(server, pageVersions);

    sandbox.setValue(QStringLiteral("Launcher/Folders"), foldersBefore);
    sandbox.setValue(QStringLiteral("Launcher/CurrentFolder"), currentBefore);
    sandbox.setValue(QStringLiteral("Download/Source"), sourceBefore);
    sandbox.sync();
    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "T46 收尾：数据根目录换回来了");
}
