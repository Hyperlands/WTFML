#pragma once
// 页面对照截图（--page-shots）：设置、活动中心、任务详情三态、账号与外观、游戏日志、对话框。
// 和 DesktopDesignShots 一样只截图：任务是写进活动中心的夹具，日志是灌进窗口的假文本，不启动游戏。
#include "AgentPage.hpp"
#include "DesktopDesignShots.hpp"
#include "DesktopLaunchCardShots.hpp"
#include "AccountSkinDialog.hpp"
#include "AgentSettingsPage.hpp"
#include "GameLogWindow.hpp"
#include "GlassPopover.hpp"
#include "InlineMessage.hpp"
#include "InstanceFilesPage.hpp"
#include "InstanceSettingsDialog.hpp"
#include "JavaMismatchDialog.hpp"
#include "MultiplayerSettingsPage.hpp"
#include "OverlayHost.hpp"
#include "Popups.hpp"
#include "controllers/ActivityCenterController.hpp"
#include "controllers/CrashReportController.hpp"
#include "controllers/TaskDetailController.hpp"
#include "SkinModel.hpp"
#include "ToolboxPage.hpp"
#include "util/AppPaths.hpp"
#include "WorldSettingsPage.hpp"
#include <QDialog>
#include <QVBoxLayout>
#include <QAction>
#include <QCursor>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHelpEvent>
#include <QMouseEvent>
#include <QListWidget>
#include <QMenu>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QTimer>

namespace PageShots {

struct Fixture {
    QString crash, running, failed;
};

inline Fixture seed(MainWindow &window) {
    Fixture f;
    auto *activity = window.findChild<ActivityCenterController *>();
    auto *crash = window.findChild<CrashReportController *>();
    if (!activity) return f;
    const QList<Tasks::TaskStep> install{
        {"下载版本清单", Tasks::TaskStepState::Done, "0.4 s"},
        {"下载客户端 1.21.4.jar", Tasks::TaskStepState::Done, "25.6 MB"},
        {"下载库文件", Tasks::TaskStepState::Running, "128 / 342"},
        {"下载资源文件", Tasks::TaskStepState::Pending, {}},
        {"安装 Fabric Loader 0.16.9", Tasks::TaskStepState::Pending, {}}};
    const auto running = activity->begin(Tasks::TaskKind::Install, QStringLiteral("安装 Fabric 1.21.4"), "spring", install);
    activity->tasks()->setProgress(running, 37, 100);
    activity->tasks()->setDetail(running, QStringLiteral("春日生存 · 库文件 128 / 342"));
    const QList<Tasks::TaskStep> download{
        {"下载文件", Tasks::TaskStepState::Done, "12.0 MB"},
        {"校验并保存", Tasks::TaskStepState::Running, {}}};
    const auto failed = activity->begin(Tasks::TaskKind::Download, QStringLiteral("下载光影包 Complementary"), {}, download);
    activity->tasks()->setDetail(failed, QStringLiteral("ComplementaryReimagined_r5.2.2.zip"));
    activity->tasks()->setProgress(failed, 100, 100);
    activity->finish(failed, false, QStringLiteral("校验失败：SHA1 不一致"), false);
    f.running = QString::number(running);
    f.failed = QString::number(failed);
    if (crash) {
        CrashReportController::LaunchFacts facts;
        facts.instanceId = "create";
        facts.instanceName = QStringLiteral("机械动力 Create");
        facts.requiredJavaMajor = 17;
        facts.loaderName = "Forge";
        facts.loaderVersion = "47.3.0";
        f.crash = QString::number(crash->report(0, int(0xC0000005), true, facts, {}, {}));
    }
    return f;
}

inline QString logFixture() {
    return QStringLiteral(
        "[14:02:10] [main/INFO]: [net.minecraftforge.fml.loading.moddiscovery.ModDiscoverer/SCAN]: Found mod file create-1.20.1-0.5.1.f.jar of type MOD\n"
        "[14:02:10] [main/INFO]: [net.minecraftforge.fml.loading.moddiscovery.ModDiscoverer/SCAN]: Found mod file jei-1.20.1-forge-15.3.0.4.jar of type MOD\n"
        "[14:02:10] [main/DEBUG]: [cpw.mods.modlauncher.LaunchServiceHandler/MODLAUNCHER]: Found launch services [fmlclientdev,forgeclient]\n"
        "[14:02:11] [main/INFO]: [mixin/]: SpongePowered MIXIN Subsystem Version=0.8.5 Source=union:/D:/Games/.minecraft/libraries/org/spongepowered/mixin/0.8.5/mixin-0.8.5.jar\n"
        "[14:02:11] [main/INFO]: [mixin/]: Compatibility level set to JAVA_17\n"
        "[14:02:11] [main/INFO]: [cpw.mods.modlauncher.Launcher/MODLAUNCHER]: ModLauncher running: args [--username, Wanderer, --version, 1.20.1-forge-47.3.0]\n"
        "[14:02:13] [main/INFO]: [net.minecraftforge.fml.earlydisplay.DisplayWindow/]: Trying GL version 4.6\n"
        "[14:02:15] [main/WARN]: [mixin/]: Reference map 'xaerominimap.refmap.json' for xaerominimap.mixins.json could not be read.\n"
        "[14:02:19] [Render thread/INFO]: [com.simibubi.create.Create/]: Create 0.5.1.f initializing! Commit hash: 2bb7a4d\n"
        "[14:02:22] [Render thread/WARN]: [net.minecraftforge.registries.GameData/REGISTRIES]: Registry minecraft:menu: The object steam_rails:conductor_whistle has been registered twice\n"
        "[14:02:31] [Render thread/INFO]: [net.minecraft.server.packs.resources.ReloadableResourceManager/]: Reloading ResourceManager: vanilla, mod_resources\n"
        "[14:02:38] [Render thread/INFO]: [com.mojang.blaze3d.audio.Library/]: OpenAL initialized on device OpenAL Soft\n"
        "[14:02:44] [Render thread/INFO]: [net.minecraft.client.Minecraft/]: Connecting to localhost, 25565\n"
        "[14:03:02] [Render thread/INFO]: [net.minecraft.client.gui.components.ChatComponent/]: [CHAT] Wanderer joined the game\n"
        "[14:03:05] [Render thread/WARN]: [net.minecraft.client.multiplayer.ClientPacketListener/]: Unknown custom packet identifier: create:schematics\n"
        "[14:03:09] [Render thread/ERROR]: [net.minecraft.client.renderer.texture.TextureAtlas/]: Missing texture create:block/cogwheel_shaft\n"
        "[14:03:17] [Render thread/INFO]: [net.minecraft.client.gui.components.ChatComponent/]: [CHAT] [Wanderer: Set own game mode to Creative Mode]\n");
}

struct Shot {
    QString file;
    QString theme;
    std::function<QWidget *(MainWindow &, const Fixture &)> setup;
    bool popups = false;  // 弹出菜单是独立窗口，grab() 不含它：true 时把可见的 QMenu 合成进图
    QSize size = {1280, 800};
    int grabAt = 1000;  // 摆好多久之后截（毫秒）；要录一段的样张给长一点
};

/// 夹具用的演示皮肤：整张铺衣服色，头正面 8×8 在 (8,8) 画肤色、头发、眼睛，足够认出头像和立绘。
inline QImage demoSkin(const QColor &skin, const QColor &hair, const QColor &eyes) {
    QImage image(64, 64, QImage::Format_ARGB32);
    image.fill(hair.lighter(160));
    QPainter p(&image);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(32, 0, 32, 16, Qt::transparent);  // 头部第二层（帽子）不盖住脸
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
    p.fillRect(8, 8, 8, 8, skin);
    p.fillRect(8, 8, 8, 2, hair);
    p.fillRect(8, 10, 1, 2, hair);
    p.fillRect(15, 10, 1, 2, hair);
    p.fillRect(9, 11, 2, 1, eyes);
    p.fillRect(13, 11, 2, 1, eyes);
    return image;
}

/// 账号页夹具（演示数据，只喂这个窗、不写盘）：两个微软账号 + 两个离线账号。
/// @param current 当前账号的 uuid；@param localSkinForCurrent 当前离线账号用本地皮肤。
inline AccountSkinDialog *accountFixture(MainWindow &w, const QString &current, bool reloginDemo = false) {
    auto *dialog = w.findChild<AccountSkinDialog *>();
    if (!dialog) return nullptr;
    dialog->clearOfflineNameDraft();            // 页面是同一个对象：上一张样张展开过的离线行先收起
    dialog->setOnlineLoginUnavailable(QString());  // 演示数据按「已配置微软登录」摆
    const QImage wanderer = demoSkin(QColor(0xE0, 0xAC, 0x82), QColor(0x4A, 0x32, 0x20), QColor(0x30, 0x40, 0xA0));
    const QImage notch = demoSkin(QColor(0xC9, 0x90, 0x6A), QColor(0x20, 0x20, 0x28), QColor(0x20, 0x80, 0x30));
    const QImage local = demoSkin(QColor(0x8F, 0xC8, 0x6A), QColor(0x2E, 0x7D, 0x32), QColor(0x10, 0x10, 0x10));
    const auto face = [](const QImage &skin) { return SkinModel::headAvatar(skin, 64); };
    auto row = [&](const char *uuid, const char *name, const char *saved, bool offline, const QImage &faceImage) {
        AccountSkinDialog::AccountRow r;
        r.uuid = QString::fromLatin1(uuid);
        r.name = QString::fromLatin1(name);
        r.savedAt = QString::fromLatin1(saved);
        r.offline = offline;
        r.current = r.uuid == current;
        r.face = faceImage;
        r.needsRelogin = reloginDemo && r.uuid == QLatin1String("ms-notch");  // #67：刷新令牌失效的那个微软账号
        return r;
    };
    dialog->setAccounts({row("ms-wanderer", "Wanderer", "2026-11-09T10:00:00Z", false, face(wanderer)),
                         row("ms-notch", "Notch_fan", "2026-11-02T08:30:00Z", false, face(notch)),
                         row("off-steve", "Steve_test", "", true, face(local)),
                         row("off-builder", "Builder", "", true, QImage())});
    const bool offline = current.startsWith(QLatin1String("off-"));
    const bool localSkin = current == QLatin1String("off-steve");
    dialog->setOfflineSkinState(offline, localSkin);
    const QString name = current == QLatin1String("ms-wanderer") ? QStringLiteral("Wanderer")
                         : current == QLatin1String("off-steve") ? QStringLiteral("Steve_test")
                                                                  : QStringLiteral("Builder");
    dialog->setStatusText(offline ? AccountSkinDialog::offlineIdentityText(name) : AccountSkinDialog::identityText(name));
    dialog->setLooks(current == QLatin1String("ms-wanderer") ? wanderer : localSkin ? local : QImage(), QImage(), false);
    dialog->setPreviewNote(localSkin ? AccountSkinDialog::previewNoteLocalSkin()
                                     : offline ? AccountSkinDialog::previewNoteSteve() : QString());
    if (!offline) {
        dialog->setCapes({{"migrator", "Migrator", true}, {"vanilla", "Vanilla", false},
                          {"cherry", "Cherry Blossom", false}});
        dialog->setCapesOwner(current);
    } else {
        dialog->setCapes({});
    }
    return dialog;
}

/// 打开账号页，450 ms 之后（页面自己那发刷新跑完）摆演示数据并跑 after。
/// after 不再另挂 250 ms 的定时器：机器卡的时候 450 ms 那发和 run() 里 1000 ms 的截图同时到期，
/// 截图会抢在 after 和布局之前（选中没生效、「添加账号」压在最后一行上）。这里在同一发里把事件跑完。
inline QWidget *accountPage(MainWindow &w, const QString &current, std::function<void(AccountSkinDialog *)> after = {},
                            bool reloginDemo = false) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    QMetaObject::invokeMethod(&w, "onAccountSkinButtonClicked", Qt::QueuedConnection);
    QTimer::singleShot(450, &w, [&w, current, after, reloginDemo] {
        if (auto *dialog = accountFixture(w, current, reloginDemo)) {
            QCoreApplication::processEvents();  // 列表高度变了要先走完一轮布局，菜单按按钮位置弹
            if (after) after(dialog);
            QCoreApplication::processEvents();
        }
    });
    return &w;
}

inline QWidget *settings(MainWindow &window, int row) {
    window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::settingsTabIndex());
    window.ui()->showSettingsCategory(MainWindowUI::settingsCategoryKeys().value(row));
    return &window;
}

inline QWidget *task(MainWindow &window, const QString &key) {
    window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    if (auto *detail = window.findChild<TaskDetailController *>()) detail->open(key);
    return &window;
}

/// #456 智能体「API 与模型设置」：0 本机 http 已拉到列表，1 云端 https 已拉到列表，2 拉取失败。
/// 不接控制器、不发网络请求：列表与失败原因是演示数据，直接灌给页面。
inline QWidget *agentApi(MainWindow &w, int kind) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();  // 筛选后可能排第一张，开局 seed 的崩溃弹窗还开着
    auto *page = new AgentSettingsPage;
    page->setAttribute(Qt::WA_DeleteOnClose);
    AgentView::ProviderDraft draft;
    draft.id = QStringLiteral("default");
    draft.name = QStringLiteral("默认模型服务");
    draft.providerId = kind == 1 ? QStringLiteral("deepseek") : QStringLiteral("custom");
    draft.baseUrl = kind == 0   ? QStringLiteral("http://127.0.0.1:3425/v1")
                    : kind == 1 ? QStringLiteral("https://api.deepseek.com/v1")
                                : QStringLiteral("https://api.example.com/v1");
    draft.model = kind == 0 ? QStringLiteral("group/ds") : kind == 1 ? QStringLiteral("deepseek-chat") : QString();
    page->setProfile(draft, kind != 0, QStringLiteral("credential-manager"));
    if (kind == 0) {
        page->setAvailableModels({AgentView::ModelInfo{QStringLiteral("group/claude")},
                                  AgentView::ModelInfo{QStringLiteral("group/ds")},
                                  AgentView::ModelInfo{QStringLiteral("group/gemini")},
                                  AgentView::ModelInfo{QStringLiteral("gpt-4.1")},
                                  AgentView::ModelInfo{QStringLiteral("qwen3-coder-plus")}});
    } else if (kind == 1) {
        page->setAvailableModels({AgentView::ModelInfo{QStringLiteral("deepseek-chat")},
                                  AgentView::ModelInfo{QStringLiteral("deepseek-reasoner")}});
    } else {
        page->setModelsError(QStringLiteral("接口返回 401：密钥无效或未填写。"));
    }
    // 提示的嵌套事件循环要先退出，下一拍再开页，否则页面会跟着被冲掉。
    QTimer::singleShot(300, &w, [&w, page] {
        w.ui()->overlay()->showPage(page, QStringLiteral("API 与模型设置"), MainWindowUI::agentTabIndex());
    });
    return &w;
}

/// 提示是同步的（嵌一层事件循环），所以下一拍再开，开着的时候截、截完 evict 收掉。
inline QWidget *prompt(MainWindow &window, std::function<void(OverlayHost *)> ask) {
    window.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    DesignShots::seedHome(window);
    QTimer::singleShot(0, &window, [&window, ask] { ask(window.ui()->overlay()); });
    return &window;
}

inline QWidget *gameLog(const QString &text, bool filterEmpty) {
    auto *log = new GameLogWindow(QStringLiteral("机械动力 Create"));
    log->setAttribute(Qt::WA_DeleteOnClose);
    log->appendText(text);
    if (filterEmpty) {
        log->setLevelVisible(GameLogWindow::LogLevel::Info, false);
        log->getSearchEdit()->setText(QStringLiteral("blockentity"));
    }
    log->show();
    log->resize(1280, 800);
    return log;
}

/// #74：世界设置页（页眉面包屑是真覆盖层；页面内容摆演示世界）。@p open 展开「修改存档文件」，
/// @p confirm 再弹展开时那句备份警告（参数和 InstanceDialogController 里一致）。
inline QWidget *worldPage(MainWindow &w, bool open, bool confirm) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
    auto *host = new QDialog;
    host->setProperty("wtfmlSelfScrollingPage", true);
    auto *layout = new QVBoxLayout(host);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *page = new WorldSettingsPage(host);
    layout->addWidget(page);
    WorldSettingsPage::WorldView view;
    view.dirName = QStringLiteral("New World");
    view.hasLevelName = true;
    view.levelName = QStringLiteral("New World");
    view.hasVersionName = true;
    view.versionName = QStringLiteral("1.21.4");
    view.hasSize = true;
    view.sizeText = QStringLiteral("42.8 MB");
    view.hasDifficulty = true;
    view.difficulty = 2;
    view.hasRules = true;
    using R = WorldSettingsPage::Rule;
    using K = WorldSettingsPage::Kind;
    view.rules = {R{QStringLiteral("keepInventory"), QStringLiteral("true"), K::Bool, true},
                  R{QStringLiteral("randomTickSpeed"), QStringLiteral("3"), K::Int, true},
                  R{QStringLiteral("doDaylightCycle"), QStringLiteral("true"), K::Bool, false},
                  R{QStringLiteral("doMobSpawning"), QStringLiteral("true"), K::Bool, false},
                  R{QStringLiteral("mobGriefing"), QStringLiteral("true"), K::Bool, true},
                  R{QStringLiteral("spawnRadius"), QStringLiteral("10"), K::Int, false}};
    page->setWorld(view);
    if (open) page->setFileEditingOpen(true);
    w.ui()->overlay()->showPage(host, QStringLiteral("实例设置"), MainWindowUI::instancesTabIndex());
    w.ui()->overlay()->setPageTitle(page->breadcrumbTitle());
    if (confirm) {
        QTimer::singleShot(200, &w, [&w] {
            InlineMessage::ask(w.ui()->overlay(), MessageKind::Question, QStringLiteral("修改存档文件"),
                               QStringLiteral("将直接修改“New World”的存档名称、游戏模式、难度及规则。建议先备份存档信息。"),
                               {QStringLiteral("取消"), QStringLiteral("创建备份"), QStringLiteral("继续修改")},
                               1, 2, false, QStringLiteral("备份当前 level.dat，不修改存档。"));
        });
    }
    return &w;
}

/// #352 更新箭头：模组页第一行是「两边都有来源」、第二行「只有 Modrinth」的可更新模组；@p rightClick 为真时
/// 右键第一行的箭头（弹「查看更新日志」选站框），否则悬停它并弹出三行提示。
inline void openModsPage(MainWindow &w) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    w.ui()->overlay()->evict();
    DesignShots::seedHome(w);
    const QString mods = AppPaths::versionDir(QStringLiteral("create")) + QStringLiteral("/mods/");
    QDir().mkpath(mods);
    for (const QString &name : {QStringLiteral("[钠] sodium-fabric-0.8.12+mc1.21.11.jar"),
                                 QStringLiteral("[实体纹理特性] entity texture features 1.21.11-fabric-7.1.jar"),
                                 QStringLiteral("[实体模型特性] entity model features-3.2.4-1.21.11-fabric-with-a-very-long-name-to-force-elision.jar")}) {
        QFile::remove(mods + name + QStringLiteral(".disabled"));  // 上一张点过开关的留下的：同名两份会让下一次改名失败
        QFile file(mods + name);
        if (!file.exists() && file.open(QIODevice::WriteOnly)) file.write("stub");
    }
    QMetaObject::invokeMethod(&w, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                              Q_ARG(QString, QStringLiteral("mod")));
}

inline QWidget *updateArrow(MainWindow &w, bool rightClick, bool hoverArrow = true, bool showTip = true) {
    openModsPage(w);
    QTimer::singleShot(500, &w, [&w, rightClick, hoverArrow, showTip] {
        InstanceSettingsDialog *dialog = nullptr;
        for (auto *one : w.findChildren<InstanceSettingsDialog *>())
            if (one->isVisible()) dialog = one;
        InstanceFilesPage *files = dialog != nullptr ? dialog->filesPage(QStringLiteral("mod")) : nullptr;
        if (files == nullptr || files->list()->count() < 2) return;
        const auto pathAt = [files](int row) {
            return files->list()->item(row)->data(InstanceFilesPage::pathRole()).toString();
        };
        const QString modrinth = QStringLiteral("https://modrinth.com/mod/LNytGWDc/changelog?g=1.20.1");
        const QString curseforge = QStringLiteral("https://www.curseforge.com/minecraft/mc-mods/create/files");
        QHash<QString, UpdateArrowInfo> info;
        info.insert(pathAt(0), {QStringLiteral("0.5.1.f"), QStringLiteral("5 个月前"), QStringLiteral("0.5.1.j"),
                                QStringLiteral("14 天前"), modrinth, curseforge});
        info.insert(pathAt(1), {QStringLiteral("15.3.0.4"), QStringLiteral("8 个月前"), QStringLiteral("15.3.0.8"),
                                QStringLiteral("2 小时前"), modrinth, QString()});
        files->setUpdateResult({pathAt(0), pathAt(1)}, true, info);
        QWidget *viewport = files->list()->viewport();
        const QPoint center = files->rowActionRect(0, InstanceFilesPage::RowAction::Update).center();
        const QPoint at = hoverArrow ? center : files->rowGeometry(0).name.topLeft() + QPoint(4, 4);
        QCursor::setPos(viewport->mapToGlobal(at));  // 提示驱动按真光标位置判断要不要藏
        QMouseEvent move(QEvent::MouseMove, QPointF(at), QPointF(viewport->mapToGlobal(at)),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &move);
        if (rightClick) {
            QTimer::singleShot(100, viewport, [viewport, center] {
                QMouseEvent press(QEvent::MouseButtonPress, QPointF(center), QPointF(viewport->mapToGlobal(center)),
                                  Qt::RightButton, Qt::RightButton, Qt::NoModifier);
                QApplication::sendEvent(viewport, &press);  // 问话框是嵌套事件循环，截图的定时器在里面照常跑
            });
        } else if (hoverArrow && showTip) {
            QHelpEvent help(QEvent::ToolTip, center, viewport->mapToGlobal(center));
            QApplication::sendEvent(viewport, &help);
        }
    });
    return &w;
}

/// 智能体权限档胶囊箭头旋转样张：phase 0 = 展开中（~45ms，旋转中途），1 = 已展开（180°），2 = 收起后（0°）。
inline QWidget *agentPermChevron(MainWindow &w, int phase) {
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::agentTabIndex());
    w.ui()->overlay()->evict();
    auto *page = w.findChild<AgentPage *>();
    if (page == nullptr) return &w;
    auto *permBtn = page->findChild<QPushButton *>(QStringLiteral("agentPermissionButton"));
    if (permBtn == nullptr) return &w;
    if (phase == 0) {
        // --page-shots 默认关动效；拍旋转中途那一帧时临时开动效，905ms 点开，1000ms 截图时正好落在旋转中段。
        const bool wasAnim = Anim::enabled();
        QTimer::singleShot(905, &w, [permBtn] {
            Anim::setEnabled(true);
            permBtn->click();
        });
        QTimer::singleShot(1100, &w, [wasAnim] { Anim::setEnabled(wasAnim); });
    } else if (phase == 1) {
        QTimer::singleShot(550, &w, [permBtn] { permBtn->click(); });
    } else {
        QTimer::singleShot(450, &w, [permBtn] { permBtn->click(); });
        QTimer::singleShot(720, &w, [permBtn] { permBtn->click(); });
    }
    return &w;
}

/// 行尾详情 / 开关 / 删除钮悬停：@p which 0 = 光标在第一行但不在任何一格上（对照），1 = 悬停开关，
/// 2 = 悬停删除钮，3 = 悬停详情钮。
inline QWidget *rowEndHover(MainWindow &w, int which) {
    openModsPage(w);
    QTimer::singleShot(500, &w, [&w, which] {
        InstanceSettingsDialog *dialog = nullptr;
        for (auto *one : w.findChildren<InstanceSettingsDialog *>())
            if (one->isVisible()) dialog = one;
        InstanceFilesPage *files = dialog != nullptr ? dialog->filesPage(QStringLiteral("mod")) : nullptr;
        if (files == nullptr || files->list()->count() < 1) return;
        const QString path0 = files->list()->item(0)->data(InstanceFilesPage::pathRole()).toString();
        files->setResourceForPath(path0, QStringLiteral("Sodium"));
        using Action = InstanceFilesPage::RowAction;
        QWidget *viewport = files->list()->viewport();
        const QRect cell = which == 1   ? files->rowActionRect(0, Action::Toggle)
                           : which == 2 ? files->rowActionRect(0, Action::Delete)
                           : which == 3 ? files->rowActionRect(0, Action::Detail)
                                        : files->rowGeometry(0).name;
        const QPoint at = which == 0 ? cell.center() - QPoint(cell.width() / 4, 0) : cell.center();
        QCursor::setPos(viewport->mapToGlobal(at));
        QMouseEvent move(QEvent::MouseMove, QPointF(at), QPointF(viewport->mapToGlobal(at)), Qt::NoButton,
                         Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(viewport, &move);
    });
    return &w;
}

/// 折叠卡片和设置分组对照：滚到页底，两种卡片同屏。@p which：launch / about / look / instance / agent / net / world / toolbox。
inline QWidget *foldCards(MainWindow &w, const QString &which) {
    w.ui()->overlay()->evict();
    QWidget *scope = &w;
    if (which == QLatin1String("launch")) settings(w, 0);
    else if (which == QLatin1String("about")) settings(w, 3);
    else if (which == QLatin1String("look")) settings(w, 1);
    else if (which == QLatin1String("agent")) agentApi(w, 0);
    else if (which == QLatin1String("world")) worldPage(w, false, false);
    else if (which == QLatin1String("instance")) {
        w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
        DesignShots::seedHome(w);
        QMetaObject::invokeMethod(&w, "openInstanceSettings", Q_ARG(QString, QStringLiteral("create")),
                                  Q_ARG(QString, InstanceSettingsDialog::launchCategoryKey()));
    } else if (which == QLatin1String("net")) {
        w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::multiplayerTabIndex());
        auto *page = new MultiplayerSettingsPage;
        page->setAttribute(Qt::WA_DeleteOnClose);
        w.ui()->overlay()->showPage(page, QStringLiteral("联机设置"), MainWindowUI::multiplayerTabIndex());
    } else if (which == QLatin1String("toolbox")) {
        if (auto *open = w.findChild<QAbstractButton *>(MainWindowUI::toolboxButtonName())) open->click();
        if (auto *cell = w.findChild<QPushButton *>(ToolboxPage::toolCellName(ToolboxPage::Tool::GameSettings))) cell->click();
    }
    QTimer::singleShot(650, &w, [scope, which] {
        for (auto *fold : scope->findChildren<QPushButton *>()) {
            if (!fold->isVisible() || !fold->property("wtfmlFoldRow").toBool()) continue;
            // 外观页展开「高级」，露出里面的「细分区域与控件颜色」。
            if (which == QLatin1String("look") && !fold->isChecked() && fold->objectName() != QLatin1String("themeAdvancedToggle")) fold->click();
        }
        for (auto *area : scope->findChildren<QScrollArea *>())
            if (area->isVisible() && which != QLatin1String("toolbox")) area->verticalScrollBar()->setValue(area->verticalScrollBar()->maximum());
    });
    return &w;
}

/// 主页压在风景上的入口（齿轮、头像、当前实例；@p launching 时是启动卡片上的「取消」）：@p hover 为真时同时摆成悬停。
inline QWidget *heroHover(MainWindow &w, bool hover, bool launching) {
    w.ui()->overlay()->evict();
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    DesignShots::seedHome(w);
    if (launching) {
        auto *activity = w.findChild<ActivityCenterController *>();
        const auto task = activity->begin(Tasks::TaskKind::Launch, QStringLiteral("启动 春日生存"), QStringLiteral("spring"),
                                          LaunchCardShots::launchSteps(1));
        activity->tasks()->setProgress(task, 312, 1024);
        QTimer::singleShot(1150, &w, [activity, task] { activity->finish(task, false, QString(), false); });
    }
    const auto mark = [&w](bool on) {
        for (QWidget *one : {w.findChild<QWidget *>(QStringLiteral("homeCurrentEdit")), static_cast<QWidget *>(w.ui()->getAccountSkinButton()),
                             w.findChild<QWidget *>(MainWindowUI::homeCurrentPickerName()), w.findChild<QWidget *>(QStringLiteral("homeLaunchPill"))}) {
            if (one == nullptr) continue;
            one->setAttribute(Qt::WA_UnderMouse, on);
            one->update();
        }
    };
    QTimer::singleShot(700, &w, [mark, hover] { mark(hover); });
    QTimer::singleShot(1150, &w, [mark] { mark(false); });
    return &w;
}

/// 弹层四边对照：@p which 决定弹哪一种；顶层弹层由 run() 合成进图，并另存一张真屏的 `-real`。
inline QWidget *popupEdges(MainWindow &w, const QString &which) {
    w.ui()->overlay()->evict();
    if (which == QLatin1String("folder")) {
        w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::instancesTabIndex());
        QTimer::singleShot(500, &w, [&w] {
            if (auto *pop = w.findChild<QFrame *>(MainWindowUI::instanceFolderPopupName())) {
                pop->resize(320, 180);
                pop->move(w.mapToGlobal(QPoint(420, 260)));
                pop->show();
            }
        });
        return &w;
    }
    w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
    DesignShots::seedHome(w);
    if (which == QLatin1String("task")) {
        QTimer::singleShot(400, &w, [&w] { w.ui()->getTaskSummaryButton()->click(); });
    } else if (which == QLatin1String("account")) {
        QTimer::singleShot(400, &w, [&w] { w.ui()->getAccountSkinButton()->click(); });
    } else if (which == QLatin1String("switch")) {
        QTimer::singleShot(400, &w, [&w] {
            if (auto *picker = w.findChild<QAbstractButton *>(MainWindowUI::homeCurrentPickerName())) picker->click();
        });
    } else if (which == QLatin1String("menu")) {
        QTimer::singleShot(400, &w, [&w] {
            auto *menu = new QMenu(&w);
            menu->setAttribute(Qt::WA_DeleteOnClose);
            for (const char *text : {"打开文件夹", "重命名…", "复制实例", "删除"}) menu->addAction(QString::fromUtf8(text));
            menu->popup(w.mapToGlobal(QPoint(520, 260)));
        });
    } else if (which == QLatin1String("tooltip")) {
        QTimer::singleShot(400, &w, [&w] {
            Popups::showTooltip(QStringLiteral("在资源管理器中显示"), w.mapToGlobal(QPoint(520, 260)), &w);
        });
    } else {  // search：超过 15 项带搜索框；combo：普通下拉；up：贴着窗口底边，朝上弹
        QTimer::singleShot(300, &w, [&w, which] {
            auto *combo = new QComboBox(&w);
            const int count = which == QLatin1String("combo") ? 5 : 24;
            for (int i = 0; i < count; ++i) combo->addItem(QStringLiteral("选项 %1").arg(i + 1));
            combo->setGeometry(520, which == QLatin1String("up") ? w.height() - 60 : 200, 220, 36);
            combo->show();
            QTimer::singleShot(150, combo, [combo] { combo->showPopup(); });
            QTimer::singleShot(1100, combo, [combo] { combo->hidePopup(); combo->deleteLater(); });
        });
    }
    return &w;
}

/// 开关逐帧：真控件上点一下（关到开），再快速点两下（中途折返），每 16 ms 存一张 4 倍图，文件名带毫秒。
/// @p which：settings（QCheckBox 开关）/ agent（ToggleSwitch）/ files（文件列表里画出来的）。
inline QWidget *switchFrames(MainWindow &w, const QString &which, const QString &theme) {
    w.ui()->overlay()->evict();
    if (which == QLatin1String("settings")) settings(w, 0);
    else if (which == QLatin1String("agent")) agentApi(w, 0);
    else openModsPage(w);
    QTimer::singleShot(600, &w, [&w, which, theme] {
        QWidget *target = nullptr;
        std::function<void()> click;
        std::function<QRect()> area;
        if (which == QLatin1String("files")) {
            InstanceFilesPage *files = nullptr;
            for (auto *one : w.findChildren<InstanceSettingsDialog *>())
                if (one->isVisible()) files = one->filesPage(QStringLiteral("mod"));
            if (files == nullptr || files->list()->count() < 1) return;
            target = files->list()->viewport();
            click = [files] { files->clickRowAction(0, InstanceFilesPage::RowAction::Toggle); };
            area = [files] { return files->rowActionRect(0, InstanceFilesPage::RowAction::Toggle).adjusted(-4, -4, 4, 4); };
        } else {
            for (auto *b : w.findChildren<QAbstractButton *>())
                if (b->isVisible() && b->isEnabled() && b->size() == QSize(40, 22) && target == nullptr) target = b;
            if (target == nullptr) return;
            click = [target] { static_cast<QAbstractButton *>(target)->click(); };
            area = [target] { return target->rect(); };
            static_cast<QAbstractButton *>(target)->setChecked(false);
            target->grab();  // 摆好的初值先画一遍，和真机上点之前一样
        }
        const QString dir = qEnvironmentVariable("WTFML_SHOT_FRAMES") + QLatin1Char('/') + which + QLatin1Char('-') + theme;
        QDir().mkpath(dir);
        const auto record = [&](const QString &prefix, int ms, int secondClickAt) {
            QElapsedTimer clock;
            click();
            clock.start();  // 文件列表点一下要先改名、重列，从那之后算
            bool again = secondClickAt >= 0;
            while (clock.elapsed() < ms) {
                if (again && clock.elapsed() >= secondClickAt) { again = false; click(); }
                const QRect box = area();
                QPixmap shot(box.size() * 4);
                shot.setDevicePixelRatio(4);
                shot.fill(Theme::tokens().page);
                const int at = int(clock.elapsed());
                target->render(&shot, QPoint(), QRegion(box), QWidget::DrawChildren);
                shot.save(QStringLiteral("%1/%2-%3.png").arg(dir, prefix).arg(at, 4, 10, QLatin1Char('0')));
                QEventLoop loop;
                QTimer::singleShot(8, &loop, &QEventLoop::quit);
                loop.exec();
            }
        };
        const bool was = Anim::enabled();
        Anim::setEnabled(true);
        record(QStringLiteral("a"), 340, -1);   // 关 → 开（文件列表第一行是开 → 关）
        record(QStringLiteral("b"), 420, 110);  // 途中再点一下，折返
        Anim::setEnabled(was);
    });
    return &w;
}

inline QList<Shot> shots() {
    QList<Shot> list;
    for (const QString theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")}) {
        const bool dark = theme == QLatin1String("dark");
        list.append({"settings-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return settings(w, 2); }});
        // 整窗衔接自检（轨、顶栏、内容区是不是同一张底）：管理、下载、智能体三页原样截一张。
        for (const auto &[name, index] : {std::pair{"manage", MainWindowUI::instancesTabIndex()},
                                          std::pair{"download", MainWindowUI::downloadTabIndex()},
                                          std::pair{"agent", MainWindowUI::agentTabIndex()}}) {
            list.append({QStringLiteral("seam-%1-").arg(QLatin1String(name)) + theme + ".png", theme,
                         [index](MainWindow &w, const Fixture &) {
                             w.ui()->getTabWidget()->setCurrentIndex(index);
                             return &w;
                         }});
        }
        if (theme != QLatin1String("ocean")) {
            list.append({"world-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return worldPage(w, false, false); }});
            list.append({"world-open-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return worldPage(w, true, false); }});
            list.append({"world-confirm-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return worldPage(w, true, true); }});
        }
        list.append({"task-crash-" + theme + ".png", theme, [](MainWindow &w, const Fixture &f) { return task(w, f.crash); }});
        list.append({"agent-api-local-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return agentApi(w, 0); }});
        list.append({"agent-api-cloud-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return agentApi(w, 1); }});
        list.append({"agent-api-error-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) { return agentApi(w, 2); }});
        if (dark) {
            list.append({"settings-launch-dark.png", theme, [](MainWindow &w, const Fixture &) { return settings(w, 0); }});
            list.append({"task-running-dark.png", theme, [](MainWindow &w, const Fixture &f) { return task(w, f.running); }});
            list.append({"task-failed-dark.png", theme, [](MainWindow &w, const Fixture &f) { return task(w, f.failed); }});
            list.append({"panels-tasks-dark.png", theme, [](MainWindow &w, const Fixture &) {
                w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
                w.ui()->getTaskSummaryButton()->click();
                return &w;
            }});
        }
        list.append({"account-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            w.ui()->getTabWidget()->setCurrentIndex(MainWindowUI::homeTabIndex());
            QMetaObject::invokeMethod(&w, "onAccountSkinButtonClicked", Qt::QueuedConnection);
            return &w;
        }});
        // issue #66：每个账号自己的头像和来源、添加账号菜单、离线账号用本地皮肤、请求失败（演示数据）。
        list.append({"account-list-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"));
        }});
        // issue #67：一个微软账号需要重新登录（Notch_fan），Wanderer 正常（当前、选中），另有离线账号。
        list.append({"account-relogin-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"), {}, true);
        }});
        list.append({"account-relogin-selected-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"), [](AccountSkinDialog *dialog) {
                if (auto *list = dialog->findChild<QListWidget *>(AccountSkinDialog::accountListName())) list->setCurrentRow(1);
            }, true);
        }});
        list.append({"account-add-menu-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"), [](AccountSkinDialog *dialog) {
                if (auto *button = dialog->findChild<QPushButton *>(AccountSkinDialog::addAccountButtonName())) button->click();
            });
        }, true});
        list.append({"account-add-offline-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"), [](AccountSkinDialog *dialog) {
                if (auto *action = dialog->findChild<QAction *>(AccountSkinDialog::addOfflineActionName())) action->trigger();
            });
        }});
        if (dark) {  // 微软登录没配置：菜单里「微软账号」置灰
            list.append({"account-add-menu-unavailable-dark.png", theme, [](MainWindow &w, const Fixture &) {
                return accountPage(w, QStringLiteral("ms-wanderer"), [](AccountSkinDialog *dialog) {
                    dialog->setOnlineLoginUnavailable(QStringLiteral("这个版本暂时不能登录微软账号。"));
                    if (auto *button = dialog->findChild<QPushButton *>(AccountSkinDialog::addAccountButtonName())) button->click();
                });
            }, true});
        }
        list.append({"account-offline-local-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("off-steve"));
        }});
        if (dark) {  // 最小窗口 900×590 下的预览说明
            list.append({"account-offline-local-min-dark.png", theme, [](MainWindow &w, const Fixture &) {
                return accountPage(w, QStringLiteral("off-steve"), [](AccountSkinDialog *dialog) {
                    for (QWidget *p = dialog->parentWidget(); p; p = p->parentWidget())
                        if (auto *scroll = qobject_cast<QScrollArea *>(p)) {  // 窄窗口页面要滚，滚到底看预览说明
                            scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
                            break;
                        }
                });
            }, false, {900, 590}});
        }
        list.append({"account-error-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return accountPage(w, QStringLiteral("ms-wanderer"), [](AccountSkinDialog *dialog) {
                dialog->setStatusError(QStringLiteral("无法连接到 Minecraft 服务，请检查网络后重试。"));
            });
        }});
        list.append({"gamelog-running-" + theme + ".png", theme, [](MainWindow &, const Fixture &) { return gameLog(logFixture(), false); }});
        if (dark) {
            list.append({"gamelog-empty-dark.png", theme, [](MainWindow &, const Fixture &) { return gameLog(logFixture(), true); }});
            list.append({"gamelog-exited-dark.png", theme, [](MainWindow &, const Fixture &) {
                auto *log = static_cast<GameLogWindow *>(gameLog(logFixture(), false));
                log->setExited(-1, false);
                log->appendText(QStringLiteral("\n[游戏已退出，退出码：-1]\n"));
                return log;
            }});
        }
        list.append({"dialogs-java-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return prompt(w, [](OverlayHost *host) {
                JavaMismatchDialog dialog(QStringLiteral("机械动力 Create"), 17, 8, QStringLiteral("1.8.0_421"),
                                          QStringLiteral("C:\\Program Files\\Java\\jre1.8.0_421\\bin\\java.exe"));
                host->execPrompt(&dialog);
            });
        }});
        list.append({"dialogs-discard-" + theme + ".png", theme, [](MainWindow &w, const Fixture &) {
            return prompt(w, [](OverlayHost *host) {
                InlineMessage::question(host, QStringLiteral("改过还没保存"),
                    QStringLiteral("这个文件刚才改的地方还没写到盘上，离开就会丢掉这些改动。\n\n要丢掉吗？"),
                    QStringLiteral("放弃更改"), QStringLiteral("留在这儿"), false);
            });
        }});
        if (dark) {
            list.append({"dialogs-warn-dark.png", theme, [](MainWindow &w, const Fixture &) {
                return prompt(w, [](OverlayHost *host) {
                    InlineMessage::warning(host, QStringLiteral("收藏未保存"), QStringLiteral("没能写入实例配置，收藏状态下次启动会恢复原样。"));
                });
            }});
            list.append({"dialogs-error-dark.png", theme, [](MainWindow &w, const Fixture &) {
                return prompt(w, [](OverlayHost *host) {
                    InlineMessage::critical(host, QStringLiteral("删除失败"),
                        QStringLiteral("有文件正被占用，没能删除：\nD:\\Games\\.minecraft\\versions\\机械动力 Create\\mods\\create-1.20.1-0.5.1.f.jar"));
                });
            }});
            list.append({"dialogs-input-dark.png", theme, [](MainWindow &w, const Fixture &) {
                return prompt(w, [](OverlayHost *host) {
                    bool ok = false;
                    InlineMessage::getText(host, QStringLiteral("复制实例"), QStringLiteral("副本名称："),
                                           QStringLiteral("机械动力 Create 2"), &ok);
                });
            }});
        }
    }
    list.append({"update-arrow-hover.png", "emerald", [](MainWindow &w, const Fixture &) { return updateArrow(w, false); },
                 true});
    list.append({"update-arrow-choose-site.png", "emerald", [](MainWindow &w, const Fixture &) { return updateArrow(w, true); }});
    list.append({"update-arrow-dark-none.png", "dark", [](MainWindow &w, const Fixture &) { return updateArrow(w, false, false, false); }});
    list.append({"update-arrow-dark-hover.png", "dark", [](MainWindow &w, const Fixture &) { return updateArrow(w, false, true, false); }});
    list.append({"agent-perm-dark-mid.png", "dark", [](MainWindow &w, const Fixture &) { return agentPermChevron(w, 0); }, true});
    list.append({"agent-perm-dark-open.png", "dark", [](MainWindow &w, const Fixture &) { return agentPermChevron(w, 1); }, true});
    list.append({"agent-perm-dark-closed.png", "dark", [](MainWindow &w, const Fixture &) { return agentPermChevron(w, 2); }, true});
    for (const auto &[name, which] : {std::pair{"row-hover-none", 0}, std::pair{"row-hover-toggle", 1},
                                      std::pair{"row-hover-delete", 2}}) {
        list.append({QString::fromLatin1(name) + ".png", "emerald",
                     [which](MainWindow &w, const Fixture &) { return rowEndHover(w, which); }});
    }
    for (const auto &[name, which] : {std::pair{"row-hover-dark-none", 0}, std::pair{"row-hover-dark-detail", 3},
                                      std::pair{"row-hover-dark-delete", 2}}) {
        list.append({QString::fromLatin1(name) + ".png", "dark",
                     [which](MainWindow &w, const Fixture &) { return rowEndHover(w, which); }});
    }
    for (const QString theme : {QStringLiteral("dark"), QStringLiteral("emerald"), QStringLiteral("ocean")})
        for (const bool launching : {false, true})
            for (const bool hover : {false, true})
                list.append({QStringLiteral("polish-%1-%2-").arg(launching ? QStringLiteral("cancel") : QStringLiteral("hero"),
                                                                 hover ? QStringLiteral("hover") : QStringLiteral("none")) + theme + ".png", theme,
                             [hover, launching](MainWindow &w, const Fixture &) { return heroHover(w, hover, launching); }});
    // 折叠卡片、弹层四边、开关逐帧（#154）：深浅两套主题。
    for (const QString theme : {QStringLiteral("dark"), QStringLiteral("emerald")}) {
        for (const char *which : {"launch", "about", "look", "instance", "agent", "net", "world", "toolbox"})
            list.append({QStringLiteral("polish-fold-%1-").arg(QLatin1String(which)) + theme + ".png", theme,
                         [which](MainWindow &w, const Fixture &) { return foldCards(w, QLatin1String(which)); }});
        for (const char *which : {"task", "account", "switch", "menu", "tooltip", "search", "combo", "up", "folder"})
            list.append({QStringLiteral("polish-popup-%1-").arg(QLatin1String(which)) + theme + ".png", theme,
                         [which](MainWindow &w, const Fixture &) { return popupEdges(w, QLatin1String(which)); }, true});
        if (qEnvironmentVariableIsSet("WTFML_SHOT_FRAMES"))
            for (const char *which : {"settings", "agent", "files"})
                list.append({QStringLiteral("polish-frames-%1-").arg(QLatin1String(which)) + theme + ".png", theme,
                             [which, theme](MainWindow &w, const Fixture &) { return switchFrames(w, QLatin1String(which), theme); },
                             false, {1280, 800}, 2200});
    }
    return list;
}

inline void run(QApplication &app, MainWindow &window, const QString &root) {
    // 环境变量 WTFML_SHOT_FILTER 非空时只拍文件名里含这段的样张（开发时挑着拍）。
    static const QList<Shot> list = [] {
        QList<Shot> all = shots();
        const QString filter = qEnvironmentVariable("WTFML_SHOT_FILTER");
        if (!filter.isEmpty()) all.removeIf([&](const Shot &shot) { return !shot.file.contains(filter); });
        return all;
    }();
    static Fixture fixture;
    static int index = 0;
    static QJsonArray report;
    static std::function<void()> step;
    fixture = seed(window);
    step = [&app, &window, root]() {
        if (index >= list.size()) {
            QFile out(root + QStringLiteral("/design-shots.json"));
            const bool ok = out.open(QIODevice::WriteOnly) &&
                            out.write(QJsonDocument(QJsonObject{{"devicePixelRatio", window.devicePixelRatioF()},
                                                                {"shots", report}}).toJson()) > 0;
            app.exit(ok ? 0 : 1);
            return;
        }
        const Shot shot = list.at(index++);
        Theme::setSpec(Theme::presetSpec(shot.theme));
        Theme::apply(app);
        window.showNormal();
        window.resize(shot.size);
        QPointer<QWidget> target = shot.setup(window, fixture);
        QTimer::singleShot(300, &window, [&window, size = shot.size]() { window.resize(size); });
        QTimer::singleShot(shot.grabAt, &window, [&window, root, shot, target]() {
            QImage image = target ? target->grab().toImage() : QImage();
            if (shot.popups && !image.isNull()) {
                QPainter painter(&image);
                for (QWidget *top : QApplication::topLevelWidgets()) {
                    if (top == nullptr || !top->isVisible()) continue;
                    if (top->windowType() != Qt::Popup) continue;
                    painter.drawPixmap(target->mapFromGlobal(top->pos()), top->grab());
                    // 真屏那一张只截弹层外扩 12px：看得到系统边框、透明底这些 grab() 拍不到的残留。
                    if (shot.file.startsWith(QLatin1String("polish-")) && QGuiApplication::platformName() == QLatin1String("windows")) {
                        const QRect box = top->geometry().adjusted(-12, -12, 12, 12);
                        top->screen()->grabWindow(0, box.x() - top->screen()->geometry().x(), box.y() - top->screen()->geometry().y(),
                                                  box.width(), box.height()).save(root + QLatin1Char('/') + QString(shot.file).replace(QLatin1String(".png"), QLatin1String("-real.png")));
                    }
                }
                // 悬停提示也是独立的顶层窗口：按它的几何找出来合成进图。
                if (Popups::tooltipVisible())
                    for (QWidget *top : QApplication::topLevelWidgets())
                        if (top->isVisible() && top->geometry() == Popups::tooltipGeometry())
                            painter.drawPixmap(target->mapFromGlobal(top->pos()), top->grab());
            }
            const bool saved = !image.isNull() && image.save(root + QLatin1Char('/') + shot.file);
            report.append(QJsonObject{{"file", shot.file}, {"saved", saved}});
            if (target && target != &window) target->close();
            GlassPopover::closeAllIn(&window);  // 任务中心、账号、实例切换
            window.ui()->overlay()->evict();
            if (auto *popup = QApplication::activePopupWidget()) popup->close();
            QTimer::singleShot(200, &window, [&window]() {
                window.ui()->overlay()->evict();
                QTimer::singleShot(150, &window, step);
            });
        });
    };
    QTimer::singleShot(1200, &window, step);
}

}  // namespace PageShots
