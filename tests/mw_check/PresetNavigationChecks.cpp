#include "modules/Support.hpp"
#include "controllers/PresetController.hpp"
#include "PresetEditorPage.hpp"
#include "PresetManagePage.hpp"
#include "presets/PresetCatalog.hpp"
#include "presets/PresetManifestLoader.hpp"
#include "presets/PresetPreviewLoader.hpp"
#include "presets/PresetStore.hpp"
#include "util/AppPaths.hpp"

#include <QApplication>
#include <cstdio>
#include <QComboBox>
#include <QDialog>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>

namespace {

/// 一份**已验证能用**的假预览：不碰盘、不联网，只回答"这份计划长这样"。
Presets::PreviewSnapshot fakePreview(const Presets::PreviewRequest &request) {
    Presets::PreviewSnapshot result;
    result.ok = true;
    result.plan.ok = true;
    Presets::ApplyPlanRow row;
    row.kind = Presets::SectionKind::VanillaOptions;
    row.count = 1;
    row.title = request.instanceId;
    result.plan.rows.append(row);
    return result;
}

Presets::ManifestSnapshot fakeManifest(const QString &, const QString &id) {
    Presets::ManifestSnapshot result;
    result.ok = true;
    result.manifest.id = id;
    result.manifest.name = id;
    result.manifest.category = Presets::PresetCategory::GameSettings;
    Presets::PresetSection section;
    section.id = Presets::sectionIdFor(Presets::SectionKind::VanillaOptions);
    section.kind = Presets::SectionKind::VanillaOptions;
    section.items.append(QJsonObject{{QStringLiteral("key"), QStringLiteral("fov")},
                                     {QStringLiteral("value"), QStringLiteral("0.5")}});
    result.manifest.sections.append(section);
    return result;
}

} // namespace

/**
 * 预设编辑器来回走：概览 ⇄ 模组 / 资源包，以及「← 返回」（#332）。
 *
 * 【这一节量什么】
 *
 * 用户报的三条：在预设概览页点左边「游戏设置 / 内容管理」下的某一行退不出去、在模组页
 * 点一下卡死或闪退、点左上角「返回」也会卡死。这三条的共同点是**离开一件正在自救的
 * 事**：左栏那一下先调 `PresetEditorPage::reject()`（= 控制器那条"要不要保存"的检查），
 * 然后**无条件**接着改栈 / 收页；而 `reject()` 里那条检查是**同步等保存**的
 * （`leaveEditor()` 里那个 `QEventLoop`）。于是：
 *
 * - 用户在「要不要保存」上点「取消」⇒ `leaveEditor()` 返回 false，可左栏那一下已经
 *   决定"要走了"：它接着 `setCurrentIndex(下一页)` / `showDetailLayer(false)`；
 * - 保存失败（名字空着、目录写不进去）也一样；
 * - 而这条路是**在编辑器自己的槽里**跑的，栈已经换过、`m_embeddedEditor` 还指着它 ——
 *   下一次再点左栏，那个已经不在栈里的编辑器又被 `reject()` 一次，`leaveEditor()`
 *   再拦一次……界面上就是"点了没反应 / 反应一半"。
 *
 * 所以这里钉的是**语义**而不是某一次点击：离开被拒绝时，左栏停在原处、编辑器还在、
 * 编辑内容一个字节没丢；离开成功时编辑器真的收掉、页面回到列表 / 目标页。
 */
int runPresetNavigationChecks() {
    int failures = 0;
    const auto note = [&failures](bool ok, const QString &what, const QString &detail = QString()) {
        // 和同一套件里别的节同一个格式（`PASS <一句话>` / `FAIL <一句话> [细节]`）。
        std::printf("%s %s%s\n", ok ? "PASS" : "FAIL", what.toUtf8().constData(),
                    !ok && !detail.isEmpty() ? (" [" + detail + "]").toUtf8().constData() : "");
        if (!ok) ++failures;
    };

    if (PresetController::presetsRoot().isEmpty()) {
        note(false, "PN0 预设根目录可用");
        return failures;
    }

    QTemporaryDir fixture;
    note(fixture.isValid(), "PN0 临时数据根目录");
    if (!fixture.isValid()) {
        return failures;
    }
    const auto previousDefault = qApp->property("wtfml.testDefaultMinecraftDir");
    qApp->setProperty("wtfml.testDefaultMinecraftDir", fixture.path());

    const auto built = Presets::create(PresetController::presetsRoot(), "Navigation test");
    note(!built.id.isEmpty(), "PN0 夹具：盘上先有一份能打开的预设");
    if (built.id.isEmpty()) {
        qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
        return failures;
    }

    // 一个**没有任何异步**的宿主：目录、清单、预览都由调用方给，页面自己一条也不读盘。
    // 这是为了把这一节量的东西和"读盘快慢"分开 —— #332 那三条都不是"慢"，是"卡住"。
    QWidget host;
    host.resize(1280, 800);
    host.show();
    PresetController::Host callbacks;
    // 目录里**真的有一份**：空白目录会让列表一行都没有，于是"当前选中的是哪一份"一直是
    // 空 —— 而左栏那几行会不会被摆成不可选，判据正是它（见 PresetManagePage::refreshActions）。
    // 那样这一节量到的就不是用户那一手，而是"没有选中任何预设"的另一种状态。
    auto catalogSnapshot = std::make_shared<Presets::CatalogSnapshot>();
    {
        Presets::PresetSummary summary;
        summary.id = built.id;
        summary.name = QStringLiteral("Navigation test");
        summary.category = Presets::PresetCategory::GameSettings;
        summary.sectionCount = 1;
        catalogSnapshot->presets.append(summary);
    }
    callbacks.readCatalog = [catalogSnapshot](const QString &root) {
        auto snapshot = *catalogSnapshot;
        snapshot.root = root;
        return snapshot;
    };
    callbacks.readManifest = fakeManifest;
    callbacks.readPreview = fakePreview;
    PresetController controller(nullptr, &host, callbacks);
    controller.open();
    QApplication::processEvents();

    auto *page = host.findChild<PresetManagePage *>();
    note(page != nullptr, "PN0 预设管理页建出来了");
    if (page == nullptr) {
        qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
        return failures;
    }
    page->setInstances({{QStringLiteral("one"), QStringLiteral("one"), false}});

    // 「要不要保存」的答案由这一节摆：3 = 取消（留在原地），2 = 不保存。
    int choice = 3;
    int prompts = 0;
    controller.setEditorPrompt([&](const QString &, const QString &, const QStringList &,
                                   int) {
        ++prompts;
        return choice;
    });

    auto *nav = page->findChild<QTreeWidget *>(QStringLiteral("presetDetailNav"));
    auto *detailPages = page->findChild<QStackedWidget *>(QStringLiteral("presetDetailPages"));
    note(nav != nullptr && detailPages != nullptr, "PN0 详情左栏与右栏栈都在");
    if (nav == nullptr || detailPages == nullptr) {
        qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
        return failures;
    }

    // 「编辑器还在不在」的判据是**页面自己那一格**（`m_embeddedEditor`），不是"画没画
    // 在屏幕上"：详情左栏一换页，右栏那一格就被 `QStackedWidget` 藏起来了 —— 藏起来不
    // 等于收掉。用户报的"退不出去 / 闪退"全是**这一格有没有被正确摘掉**的问题。
    const auto editorOpen = [page]() { return page->hasEmbeddedEditor(); };
    // 「现在开着的是哪一份编辑器」= 右栏栈**当前那一页**是不是编辑器。不能用
    // "找一个没隐藏的 presetEditorPage"：详情页栈里会同时留着上一份（它只是被换下去了），
    // 而 `isHidden()` 对"不在栈里那一页"也一样是 false —— 那样挑到的可能是旧的那一份。
    const auto visibleEditor = [detailPages]() -> PresetEditorPage * {
        QWidget *current = detailPages ? detailPages->currentWidget() : nullptr;
        if (current == nullptr || current->objectName() != QLatin1String("presetEditorPage")) {
            return nullptr;
        }
        // `PresetEditorPage` 没有 Q_OBJECT（它只发两个 std::function，不需要），
        // 按 objectName 认出来之后直接 static_cast。
        return static_cast<PresetEditorPage *>(current);
    };
    // 一次"点左栏某一行"的完整动作（真发信号，而不是直接调内部函数）：用户点的是那一行。
    const auto clickNavigation = [](QTreeWidget *nav, QTreeWidgetItem *item) {
        if (nav == nullptr || item == nullptr) {
            return;
        }
        nav->setCurrentItem(item);
    };


    controller.openEditor(built.id, false, 0);
    auto *editor = visibleEditor();
    note(editor != nullptr, "PN1 打开概览那一页就有编辑器（不是另开一个窗）");
    if (editor == nullptr) {
        qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
        return failures;
    }
    auto *nameEdit = editor->findChild<QLineEdit *>(QStringLiteral("presetEditorName"));
    note(nameEdit != nullptr, "PN1 编辑器里有名称框");
    if (nameEdit != nullptr) {
        nameEdit->setText(QStringLiteral("改了一半的名字"));
    }
    note(editor->isDirty(), "PN1 改了名字 ⇒ 编辑器是脏的");

    QTreeWidgetItem *modSection = nav->topLevelItem(1) ? nav->topLevelItem(1)->child(0) : nullptr;
    note(modSection != nullptr, "PN1 左栏有「模组」那一行");

    QTreeWidgetItem *applyPage = nav->topLevelItem(2) ? nav->topLevelItem(2)->child(1) : nullptr;
    note(applyPage != nullptr, "PN1 左栏有「应用到实例」那一行");
    if (applyPage == nullptr) {
        qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
        return failures;
    }

    // ---------- PN2 「要不要保存」上点取消：左栏停在原处、编辑器还在 ----------
    {
        choice = 3;
        prompts = 0;
        clickNavigation(nav, applyPage);
        QApplication::processEvents();
        note(prompts == 1, "PN2 走「应用到实例」那一条要经过离开检查（问了一次）",
             QStringLiteral("prompts=%1").arg(prompts));
        note(editorOpen() && editor->isDirty(),
             "PN2 取消离开之后编辑器还在、改动还在（不退出去、也不悄悄丢掉）");
        note(nav->currentItem() == nav->topLevelItem(0),
             "PN2 左栏停在「概览」那一行 —— 不是停在被点的那一行（不然界面说的和实际做的是两件事）",
             nav->currentItem() ? nav->currentItem()->text(0) : QStringLiteral("<空>"));
    }

    // ---------- PN3 第二下（不保存）真的收掉，而且当场翻到被点的那一页 ----------
    //
    // NOTE: 上一段结束时左栏**还没有**摆回去 —— 那一下是排在下一轮事件循环里的
    // （见 `PresetManagePage` 那里"为什么必须晚一拍"那段）。这里先把那一拍走完，
    // 否则"再点同一行"连信号都不会发（当前项没变），量到的就不是用户那一手。
    QApplication::processEvents();
    {
        choice = 2;
        prompts = 0;
        QElapsedTimer clock;
        clock.start();
        clickNavigation(nav, applyPage);
        QApplication::processEvents();
        // "卡死"在这一层能看到的形状是"一条同步等待没有出口"：`leaveEditor()` 只在
        // 保存那条路上转事件循环，而"不保存"根本不进保存。所以这里量两件事：它会
        // 返回（上面那一句已经返回了），以及那一页真的收掉了。
        note(!editorOpen(), "PN3 选「不保存」之后编辑器收掉了（同一次点击里就完成，不用再点一下）");
        note(prompts == 1, "PN3 只问了一次（不是每换一行就再问一遍）",
             QStringLiteral("prompts=%1").arg(prompts));
        note(clock.elapsed() < 4000, "PN3 这一下没有卡住（4 秒以内返回）",
             QStringLiteral("%1 ms").arg(clock.elapsed()));
        note(detailPages->currentIndex() == 2,
             "PN3 收掉编辑器之后右栏翻到被点的那一页（「应用到实例」是第 2 页）",
             QStringLiteral("index=%1").arg(detailPages->currentIndex()));
        note(nav->currentItem() == applyPage,
             "PN3 左栏停在用户点的那一行（不是被弹回去）",
             nav->currentItem() ? nav->currentItem()->text(0) : QStringLiteral("<空>"));
    }

    // 上一段收尾之后控制器还要把列表 / 详情读一遍，读盘期间这一页是 busy 的（左栏那些
    // 行被置成不可选）。等它收尾再点 —— 那才是用户能点的时刻。
    {
        QElapsedTimer wait;
        wait.start();
        while ((controller.catalogLoading() || controller.detailsLoading() || page->isBusy()) &&
               wait.elapsed() < 4000) {
            QApplication::processEvents();
            QThread::msleep(1);
        }
        QApplication::processEvents();
        note(!page->isBusy(), "PN2b 前提：上一段的读盘收尾了（左栏那几行可以点）");
    }

    // ---------- PN2b 编辑器里点左栏某个**节**：只换页，不问、不丢改动 ----------
    //
    // 左栏那几行分两类，语义不一样（`currentItemChanged` 里那两支）：
    // - 带 `kEditorSectionRole` 的（模组 / 资源包…）= **编辑器内部换页**，
    //   编辑器还在，所以不该问"要不要保存"、更不该把改动丢掉；
    // - 带 `kDetailPageRole` 的（从实例提取 / 应用到实例）= **离开编辑器**，那两条走
    //   PN2 / PN3 已经量过的离开检查。
    //
    // 用户报的"在模组页点一下卡死或闪退"落在这一条上：换页要走
    // `PresetEditorPage::selectSection()` → 懒建时 `rebuildPages()`（整页拆了重建，
    // 外面挂进来的「预设内容」要原样还回去）。
    if (modSection != nullptr) {
        if (auto *overview = nav->topLevelItem(0)) {
            const QSignalBlocker blocker(nav);
            nav->setCurrentItem(overview);
        }
        controller.openEditor(built.id, false, 0);
        auto *again = visibleEditor();
        note(again != nullptr, "PN2b 编辑器又开了一份");
        if (again != nullptr) {
            if (auto *name = again->findChild<QLineEdit *>(QStringLiteral("presetEditorName"))) {
                name->setText(QStringLiteral("re-编辑"));
            }
            choice = 3;
            prompts = 0;
            QElapsedTimer clock;
            clock.start();
            clickNavigation(nav, modSection);
            QApplication::processEvents();
            auto *sections = again->findChild<QStackedWidget *>(QStringLiteral("presetEditorSections"));
            note(prompts == 0,
                 "PN2b 在编辑器内部换页**不问**要不要保存（编辑器没走）",
                 QStringLiteral("prompts=%1").arg(prompts));
            note(editorOpen() && again->isDirty(),
                 "PN2b 换页之后编辑器还在、改动还在");
            note(sections != nullptr && sections->currentIndex() == PresetEditorPage::Mods,
                 "PN2b 右栏翻到了「模组」那一页",
                 sections ? QString::number(sections->currentIndex()) : QStringLiteral("<没有页栈>"));
            note(clock.elapsed() < 4000, "PN2b 换页没有卡住（4 秒以内返回）",
                 QStringLiteral("%1 ms").arg(clock.elapsed()));
            // 再点回「概览」：懒建之后概览页是重建出来的，「预设内容」必须跟着回来
            // （它归详情页所有，只是借给编辑器摆在概览页上）。
            if (auto *overview = nav->topLevelItem(0)) {
                clickNavigation(nav, overview);
                QApplication::processEvents();
            }
            note(sections != nullptr && sections->currentIndex() == 0,
                 "PN2b 点回「概览」回到第 0 页（没有闪退、页栈还在）",
                 sections ? QString::number(sections->currentIndex()) : QStringLiteral("<没有页栈>"));
            note(host.findChild<QWidget *>(PresetManagePage::sectionListName()) != nullptr,
                 "PN2b 重建之后「预设内容」那一格还在（它归详情页，不该被重建带走）");
            choice = 2;
            prompts = 0;
            note(controller.leaveEditor(), "PN2b 这一份能正常收掉");
            QApplication::processEvents();
        }
    }

    // ---------- PN3b 收掉之后**不许自己又开一份**，而且「概览」那一行还能点开 ----------
    {
        // 这一条就是 #332 报的"退不出去"：离开编辑器之后控制器会刷一次列表，刷完那条
        // `presetSelected` 走到 `showPreset()`，它结尾就是"把概览编辑器开出来" ——
        // 于是同一次离开里又开了一份新的，用户看到的是"按了没反应"。
        QApplication::processEvents();
        page->setPresets({{built.id, QStringLiteral("Navigation test"), {}, {}, QStringLiteral("gameSettings"),
                           QStringLiteral("游戏设置"), 1, false, {}, {}}},
                         {}, built.id);
        QApplication::processEvents();
        controller.selectPreset(built.id);
        QApplication::processEvents();
        note(!editorOpen(), "PN3b 刷完列表之后没有自己再开一份概览编辑器（「退不出去」就是它造成的）");
        // 用户**亲手**点「概览」那一行 ⇒ 编辑器该回来（那是这一页的唯一编辑入口）。
        if (auto *overviewItem = nav->topLevelItem(0)) {
            nav->itemClicked(overviewItem, 0);
            QApplication::processEvents();
        }
        auto *back = visibleEditor();
        note(editorOpen() && back != nullptr, "PN3b 用户亲手点「概览」⇒ 编辑器回来了");
        // 收掉之后又开了一份：这一份必须还是好的（以前这里会把「预设内容」那一格
        // 跟着上一份编辑器一起删掉，下一次 addWidget 就是野指针 —— 闪退）。
        note(back != nullptr &&
                 host.findChild<QWidget *>(PresetManagePage::sectionListName()) != nullptr,
             "PN3b 新编辑器的概览页里「预设内容」还在（上一份收掉时没把它带走）");
        choice = 2;
        prompts = 0;
        // 从这一份里退出去，给 PN4 留一个干净的现场。
        note(controller.leaveEditor(), "PN3b 这一份能正常收掉");
        QApplication::processEvents();
    }

    // ---------- PN4 「← 返回」：编辑器在的时候收编辑器 / 回列表 ----------
    {
        controller.openEditor(built.id, false, 0);
        auto *reopened = visibleEditor();
        note(reopened != nullptr, "PN4 重新打开编辑器");
        if (reopened != nullptr) {
            auto *again = reopened->findChild<QLineEdit *>(QStringLiteral("presetEditorName"));
            if (again != nullptr) {
                again->setText(QStringLiteral("又改了一次"));
            }
            // 「返回」在编辑器开着的时候是温和的：先按"要不要保存"那一问走，不直接收整页。
            choice = 3;
            prompts = 0;
            if (auto *back = page->findChild<QPushButton *>(PresetManagePage::backButtonName())) {
                back->click();
                QApplication::processEvents();
            }
            note(prompts == 1 && visibleEditor() == reopened,
                 "PN4 返回键在「取消」之后把用户留在编辑器里（不是直接回列表、把改动丢掉）",
                 QStringLiteral("prompts=%1").arg(prompts));
            choice = 2;
            prompts = 0;
            if (auto *back = page->findChild<QPushButton *>(PresetManagePage::backButtonName())) {
                back->click();
                QApplication::processEvents();
            }
            note(prompts == 1, "PN4 再按一次（不保存）又只问了一次",
                 QStringLiteral("prompts=%1").arg(prompts));
            auto *layers = page->findChild<QStackedWidget *>(QStringLiteral("presetLayers"));
            note(layers != nullptr && layers->currentIndex() == 0,
                 "PN4 编辑器收掉之后落回预设列表（不留一层空的详情页）",
                 layers ? QString::number(layers->currentIndex()) : QStringLiteral("<没有那层>"));
        }
    }

    // ---------- PN5 提取在跑的时候不许再进一次 ----------
    {
        // "提取进行中"在这一层是 `m_captureRunning`：它挡着新的提取、也挡着离开。
        // 验证工程驱动不了真的提取（那要读一个实例的盘），所以这里量的是**同一件事的
        // 另一面**：编辑器一收掉，`m_editor` 就空了，第二次 `leaveEditor()` 直接回 true
        // —— 不会卡在"已经收掉的那一页"上。
        note(controller.leaveEditor(), "PN5 没有编辑器时离开是直接的（不该再问一次、更不该卡住）");
        controller.captureForEditor(QString());  // 空实例 = 什么都不做（公开入口的边界）
        note(controller.leaveEditor(), "PN5 空实例的提取请求不改变正在走的那一档");
    }

    qApp->setProperty("wtfml.testDefaultMinecraftDir", previousDefault);
    return failures;
}
