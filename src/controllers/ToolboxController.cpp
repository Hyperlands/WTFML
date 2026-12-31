/**
 * @file ToolboxController.cpp
 * @brief ToolboxController 的实现（为什么这么分、哪几件事不归它管，见头文件那一段）。
 */

#include "controllers/ToolboxController.hpp"
#include <QCoreApplication>
#include "controllers/ArmorTrimPreviewController.hpp"
#include "controllers/DirectDownloadController.hpp"
#include "controllers/ToolboxInputState.hpp"

#include "InlineMessage.hpp"
#include "MotdText.hpp"
#include "OverlayHost.hpp"
#include "ToolboxPage.hpp"
#include "tools/AnvilPlanner.hpp"
#include "tools/ArmorTrim.hpp"
#include "tools/Banner.hpp"
#include "tools/Beacon.hpp"
#include "tools/BeaconBeam.hpp"
#include "tools/BannerRender.hpp"
#include "tools/BannerDesign.hpp"
#include "tools/BannerTextures.hpp"
#include "tools/Brewing.hpp"
#include "tools/CoordConvert.hpp"
#include "tools/GameVersion.hpp"
#include "tools/TextFormat.hpp"
#include "util/AppPaths.hpp"
#include "util/ImageDecode.hpp"
#include "util/ServerPing.hpp"

#include <QBoxLayout>
#include <QColor>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QMetaObject>
#include <QPalette>
#include <QPointer>
#include <QThread>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>

namespace {

/// 一段附魔的显示名（`锋利 IV` —— 等级用罗马数字，和游戏里的写法和铁砧界面对得上）。
QString enchantmentText(const QString &id, int level) {
    static const char *kRoman[] = {"", "I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", "X"};
    const QString roman = (level >= 1 && level <= 10) ? QString::fromLatin1(kRoman[level])
                                                      : QString::number(level);
    return QStringLiteral("%1 %2").arg(Anvil::enchantmentName(id), roman);
}

/// 一件东西的显示名（`锋利 III 的书` / `锋利 IV + 耐久 III 的装备`）。
QString unitText(const QMap<QString, int> &enchantments, bool isBook, const QString &itemType = {}) {
    QStringList parts;
    for (auto it = enchantments.constBegin(); it != enchantments.constEnd(); ++it) {
        parts.append(enchantmentText(it.key(), it.value()));
    }
    const QString body = parts.isEmpty() ? QCoreApplication::translate("ToolboxController", "（无附魔）") : parts.join(QStringLiteral(" + "));
    if (const auto *type = Anvil::findItemType(itemType)) {
        return QCoreApplication::translate("ToolboxController", "%1 · %2").arg(type->name, body);
    }
    return isBook ? QCoreApplication::translate("ToolboxController", "%1 的书").arg(body) : QCoreApplication::translate("ToolboxController", "%1 的装备").arg(body);
}

/// 服务器 MOTD 那一行的 HTML（`§` 码 → 带色的 span；两行封顶，和游戏里一样）。
QString motdHtml(const QString &raw, const QColor &background) {
    const QVector<MotdPiece> pieces = MotdText::parse(raw, 2);
    QString html;
    int line = 0;
    for (const MotdPiece &piece : pieces) {
        while (line < piece.line) {
            html.append(QStringLiteral("<br>"));
            ++line;
        }
        const QColor color = MotdText::readableOn(MotdText::pieceColor(piece), background);
        QStringList styles;
        styles.append(QStringLiteral("color:%1").arg(color.name()));
        if (piece.bold) {
            styles.append(QStringLiteral("font-weight:bold"));
        }
        if (piece.italic) {
            styles.append(QStringLiteral("font-style:italic"));
        }
        QStringList decoration;
        if (piece.underline) {
            decoration.append(QStringLiteral("underline"));
        }
        if (piece.strike) {
            decoration.append(QStringLiteral("line-through"));
        }
        if (!decoration.isEmpty()) {
            styles.append(QStringLiteral("text-decoration:%1").arg(decoration.join(QChar(' '))));
        }
        html.append(QStringLiteral("<span style='%1'>%2</span>")
                        .arg(styles.join(QChar(';')), piece.text.toHtmlEscaped()));
    }
    return html;
}

}  // namespace

ToolboxController::ToolboxController(OverlayHost *overlay, QWidget *pageHost, Host host,
                                    QObject *parent)
    : QObject(parent), m_overlay(overlay), m_pageHost(pageHost), m_host(std::move(host)) {
    // 下载恢复和任务操作不依赖工具页，必须在用户打开工具箱之前可用。
    m_directDownload = new DirectDownloadController(m_host.activity, overlay, this);
}

QString ToolboxController::bannerArchiveCandidate() const {
    // 当前选中的客户端 JAR 缺失时，退到已安装版本目录里最新的一份客户端 JAR。
    const QDir versions(AppPaths::versionsDir());
    const auto dirs = versions.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time);
    for (const QFileInfo &dirInfo : dirs) {
        const QDir dir(dirInfo.absoluteFilePath());
        const QFileInfo versionJar(dir.filePath(dirInfo.fileName() + QStringLiteral(".jar")));
        if (versionJar.isFile()) return versionJar.absoluteFilePath();
        const QFileInfoList jars = dir.entryInfoList({QStringLiteral("*.jar")}, QDir::Files, QDir::Time);
        if (!jars.isEmpty()) return jars.constFirst().absoluteFilePath();
    }
    return {};
}

void ToolboxController::ensureBannerTextures() {
    if (m_page == nullptr || m_bannerTextureLoading || !m_bannerTextures.isEmpty()) return;
    QString archive = m_host.currentClientJar ? m_host.currentClientJar() : QString();
    if (archive.isEmpty() || !QFileInfo(archive).isFile()) archive = bannerArchiveCandidate();
    if (archive.isEmpty()) {
        m_bannerTextureNotice =
            tr("没有找到已下载的游戏文件，请先下载游戏，或手动选择游戏 JAR / 资源包。");
        refreshBannerPreview(m_page->bannerBaseColor(), m_page->bannerLayers());
        return;
    }
    loadBannerTextures(archive);
}

void ToolboxController::loadBannerTextures(const QString &archive) {
    if (m_page == nullptr || m_bannerTextureLoading || archive.isEmpty()) return;
    m_bannerTextureLoading = true;
    m_bannerTextureNotice.clear();
    m_page->setBannerPreview({}, tr("正在后台读取本地旗帜贴图…"));
    auto result = QSharedPointer<BannerTextures::Result>::create();
    auto *worker = QThread::create([result, archive] { *result = BannerTextures::load(archive); });
    connect(worker, &QThread::finished, this, [this, result] {
        m_bannerTextureLoading = false;
        if (m_page == nullptr) return;
        if (!result->error.isEmpty()) {
            m_bannerTextureNotice = result->error;
            m_page->setBannerPreview({}, result->error);
            return;
        }
        m_bannerTextures = result->images;
        m_bannerTextureNotice.clear();
        QList<QIcon> icons;
        for (int i = 0; i < Banner::patternCount(); ++i)
            icons.append(QIcon(QPixmap::fromImage(BannerRender::compose(0, {{i, 15}}, m_bannerTextures))));
        m_page->setBannerPatternIcons(icons);
        refreshBanner(m_page->bannerBaseColor(), m_page->bannerLayers());
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void ToolboxController::setGameDefaultsHandlers(std::function<QVariantMap(bool)> load,
                                                std::function<bool(bool, const QVariantMap &)> edit) {
    m_loadGameDefaults = std::move(load);
    m_editGameDefaults = std::move(edit);
    if (m_page) m_page->setGameDefaultsHandlers(m_loadGameDefaults, m_editGameDefaults);
}

void ToolboxController::reloadGameDefaults(bool keys) {
    if (m_page) m_page->reloadGameDefaults(keys);
}

void ToolboxController::ensurePage() {
    if (m_page != nullptr) return;
    m_page = new ToolboxPage(m_pageHost);
    m_page->setGameDefaultsHandlers(m_loadGameDefaults, m_editGameDefaults);
    if (auto *hostLayout = qobject_cast<QBoxLayout *>(m_pageHost->layout())) hostLayout->addWidget(m_page);
    // 工具页第一次进才搭（见 ToolboxPage 文件头）：下拉表、恢复输入、初值都等那一片搭出来再做。
    connect(m_page, &ToolboxPage::toolBuilt, this, [this](ToolboxPage::Tool tool) { setupTool(tool); });
    // 纹饰那一片一露出来就去读本地预览资源，高速下载那一片一露出来就统计缓存 ——
    // 入口有两条（目录格、面包屑切换浮层），都走 `showTool()`，所以只接这一个信号。
    connect(m_page, &ToolboxPage::toolShown, this, [this](ToolboxPage::Tool tool) {
        if (tool == ToolboxPage::Tool::Trim) m_trimPreview->ensureLocal();
        if (tool == ToolboxPage::Tool::Download) m_directDownload->panelShown();
        if (tool == ToolboxPage::Tool::Banner) ensureBannerTextures();
    });
    connect(m_page, &ToolboxPage::beamRequested, this, [this](const QList<int> &glass) {
        const auto result = BeaconBeam::calculate(glass);
        QStringList rows;
        for (int i = 0; i < result.segments.size(); ++i)
            rows.append(tr("第 %1 层 / %2玻璃 → %3").arg(i + 1).arg(Banner::colorName(glass[i]), result.segments[i].name()));
        const QColor final = result.finalColor;
        rows.append(tr("最终颜色：%1 / RGB(%2, %3, %4)").arg(final.name()).arg(final.red()).arg(final.green()).arg(final.blue()));
        QStringList materials;
        for (int color = 0; color < Banner::colorCount(); ++color) {
            const int count = glass.count(color);
            if (count > 0) materials.append(tr("%1玻璃 × %2").arg(Banner::colorName(color)).arg(count));
        }
        if (!materials.isEmpty()) rows.append(tr("材料：%1").arg(materials.join(QCoreApplication::translate("ToolboxController", "、"))));
        if (glass.isEmpty()) rows.prepend(tr("未放置染色玻璃：白色光柱。"));
        m_page->setBeamResult(result.segments, result.ok ? rows.join(QLatin1Char('\n')) : result.error);
    });
    connect(m_page, &ToolboxPage::bannerTexturesRequested, this, [this] {
        if (m_bannerTextureLoading) return;
        const QString archive = QFileDialog::getOpenFileName(m_page, tr("选择原版游戏 JAR 或旗帜资源包"), {}, tr("游戏资源 (*.jar *.zip)"));
        if (archive.isEmpty()) return;
        loadBannerTextures(archive);
    });

    connect(m_page, &ToolboxPage::bannerSaveRequested, this, [this] {
        const QString path = QFileDialog::getSaveFileName(m_page, tr("保存旗帜设计"), QStringLiteral("banner.wtfml-banner.json"), tr("旗帜设计 (*.json)"));
        if (path.isEmpty()) return;
        QString error;
        if (!BannerDesign::save(path, {m_page->bannerBaseColor(), m_page->bannerVersion(), m_page->bannerLayers()}, &error))
            InlineMessage::information(m_overlay, tr("保存失败"), error);
    });
    connect(m_page, &ToolboxPage::bannerLoadRequested, this, [this] {
        const QString path = QFileDialog::getOpenFileName(m_page, tr("载入旗帜设计"), {}, tr("旗帜设计 (*.json)"));
        if (path.isEmpty()) return;
        BannerDesign::Design design; QString error;
        if (!BannerDesign::load(path, &design, &error)) {
            InlineMessage::information(m_overlay, tr("载入失败，当前设计未改变"), error); return;
        }
        m_page->setBannerDesign(design.base, design.layers, design.version);
        refreshBanner(design.base, design.layers);
    });

    // ---------- 工具箱里那几件的信号 ----------
    connect(m_page, &ToolboxPage::anvilPlanRequested, this, [this]() { runAnvilPlan(); });
    connect(m_page, &ToolboxPage::textSourceChanged, this, [this]() { refreshText(); });
    connect(m_page, &ToolboxPage::textPreviewEdited, this, &ToolboxController::refreshTextFromPreview);
    connect(m_page, &ToolboxPage::textJsonRequested, this,
            [this](const QString &json) { loadTextFromJson(json); });
    connect(m_page, &ToolboxPage::textHexColorRequested, this, [this](const QString &hex) {
        quint32 rgb = 0;
        if (!TextFormat::parseHexColor(hex, &rgb)) {
            // 不猜：三位缩写、写错位数都直接说清楚要什么形状。
            m_page->setTextNotice(tr("请输入六位十六进制颜色值，如 `#ff8800`。游戏不支持 `#f80` 这样的缩写。"));
            return;
        }
        m_page->applyTextPreviewColor(QColor::fromRgb(rgb), TextFormat::legacyHexColor(rgb));
        m_page->setTextNotice(QString());
    });
    connect(m_page, &ToolboxPage::coordinateRequested, this,
            [this](int dimension, double x, double y, double z) {
                convertCoordinates(dimension, x, y, z);
            });
    connect(m_page, &ToolboxPage::teleportParseRequested, this,
            [this](const QString &text) { parseTeleport(text); });
    connect(m_page, &ToolboxPage::teleportCommandRequested, this,
            [this](int fromDimension, int toDimension, double x, double y, double z) {
                makeTeleportCommand(fromDimension, toDimension, x, y, z);
            });
    connect(m_page, &ToolboxPage::serverCheckRequested, this,
            [this](const QString &address) { checkServer(address); });
    connect(m_page, &ToolboxPage::serverCheckCancelRequested, this,
            [this]() { cancelServerCheck(); });
    connect(m_page, &ToolboxPage::serverToolExited, this, &ToolboxController::cancelServerCheck);
    connect(m_page, &ToolboxPage::beaconRequested, this,
            [this](int fromLevel, int level, int materialIndex, int beaconCount) {
                refreshBeacon(fromLevel, level, materialIndex, beaconCount);
            });
    connect(m_page, &ToolboxPage::brewingRequested, this,
            [this](int potion, bool extended, bool level2, int formIndex, int bottles) {
                refreshBrewing(potion, extended, level2, formIndex, bottles);
            });
    connect(m_page, &ToolboxPage::bannerDraftChanged, this, [this] {
        refreshBannerPreview(m_page->bannerBaseColor(), m_page->bannerLayers());
    });
    connect(m_page, &ToolboxPage::bannerRequested, this,
            [this](int baseColor, const QStringList &layers) { refreshBanner(baseColor, layers); });
    // 这几个信号还留着（隐藏的迁移适配器与验证工程用），但结果只看四列现在摆的装备。
    connect(m_page, &ToolboxPage::trimRequested, this, [this] { refreshTrim(); });
    connect(m_page, &ToolboxPage::trimEquipmentChanged, this, [this] { refreshTrim(); });

    ToolboxInputState::attach(m_page);
}

void ToolboxController::setupTool(ToolboxPage::Tool tool) {
    using Tool = ToolboxPage::Tool;
    // 次序和原先一次全搭时一样：先灌下拉表（恢复输入要按下标落到表里），再摆回记住的输入，最后算初值。
    switch (tool) {
    case Tool::Anvil: {
        QList<ToolboxPage::AnvilChoice> enchantments;
        for (const Anvil::EnchantInfo &info : Anvil::enchantmentTable()) {
            // 中英同名（`Mending` 那种两边写法一样的）不重复写一遍。
            const QString label =
                info.name.compare(info.english, Qt::CaseInsensitive) == 0
                    ? QCoreApplication::translate("ToolboxController", "%1（上限 %2 级）")
                          .arg(info.name)
                          .arg(info.maxLevel)
                    : QCoreApplication::translate("ToolboxController", "%1（%2，上限 %3 级）")
                          .arg(info.name, info.english)
                          .arg(info.maxLevel);
            enchantments.append({info.id, label, info.maxLevel});
        }
        QList<ToolboxPage::AnvilItemChoice> itemTypes;
        for (const auto &type : Anvil::itemTypes()) {
            if (!type.needsMaterial) {
                itemTypes.append({type.id, type.name, type.supportedEnchantments, type.canCombineItems});
            }
        }
        m_page->setEnchantmentChoices(enchantments, itemTypes);
        break;
    }
    case Tool::Text: {
        QList<ToolboxPage::PaletteEntry> palette;
        for (char code = '0'; code <= '9'; ++code) {
            const QChar ch(code);
            const TextFormat::Color color = TextFormat::colorFromCode(ch);
            palette.append({QString(ch), TextFormat::colorText(color),
                            QColor(TextFormat::colorRgb(color)).name(), true});
        }
        for (char code = 'a'; code <= 'f'; ++code) {
            const QChar ch(code);
            const TextFormat::Color color = TextFormat::colorFromCode(ch);
            palette.append({QString(ch), TextFormat::colorText(color),
                            QColor(TextFormat::colorRgb(color)).name(), true});
        }
        // 五个格式码 + 复位（`k` 乱码、`l` 粗体、`m` 删除线、`n` 下划线、`o` 斜体、`r` 复位）。
        for (QChar ch : {QChar('k'), QChar('l'), QChar('m'), QChar('n'), QChar('o'), QChar('r')}) {
            palette.append({QString(ch), TextFormat::formatText(ch), QString(), false});
        }
        m_page->setTextPalette(palette);
        break;
    }
    case Tool::Coord:
        m_page->setDimensionChoices(dimensionNames());
        break;
    case Tool::Server:
        break;
    case Tool::Beacon: {
        QStringList beamNames;
        QList<QColor> beamSwatches;
        for (int i = 0; i < Banner::colorCount(); ++i) {
            beamNames.append(Banner::colorName(i));
            beamSwatches.append(BeaconBeam::dyeColor(i));
        }
        m_page->setBeamColors(beamNames, beamSwatches);
        m_page->beamRequested({});
        // 底座材质表的出处在 `Beacon` 里，这一层只翻成字符串。
        m_page->setBeaconMaterials(Beacon::materialNames());
        break;
    }
    case Tool::Brewing: {
        m_page->setBrewingPotions(Brewing::potionNames());
        QStringList brewForms;
        for (int index = 0; index < Brewing::formCount(); ++index) {
            brewForms.append(Brewing::formName(Brewing::Form(index)));
        }
        m_page->setBrewingForms(brewForms);
        break;
    }
    case Tool::Banner: {
        QStringList bannerColors;
        QList<QColor> bannerSwatches;
        for (int index = 0; index < Banner::colorCount(); ++index) {
            bannerColors.append(Banner::colorName(index));
            bannerSwatches.append(BeaconBeam::dyeColor(index));
        }
        m_page->setBannerColors(bannerColors, bannerSwatches);
        m_page->setBannerPatterns(Banner::patternNames());
        m_page->setBannerVersions(BannerDesign::versions());
        break;
    }
    case Tool::Trim: {
        m_trimPreview = new ArmorTrimPreviewController(m_page, m_overlay, this);
        // 「显示披风」勾选只改预览那一张图，不碰资源、不写盘 —— 直接重绘即可。
        connect(m_page, &ToolboxPage::trimCapeVisibilityChanged, this,
                [this](bool) { m_trimPreview->refresh(); });
        QStringList trimArmor;
        for (int index = 0; index < ArmorTrim::armorMaterialCount(); ++index) {
            trimArmor.append(ArmorTrim::armorMaterialName(index));
        }
        m_page->setTrimArmorMaterials(trimArmor);
        QStringList trimParts;
        for (int index = 0; index < ArmorTrim::partCount(); ++index) {
            trimParts.append(ArmorTrim::partName(index));
        }
        m_page->setTrimParts(trimParts);
        m_page->setTrimPatterns(ArmorTrim::patternNames());
        m_page->setTrimMaterials(ArmorTrim::trimMaterialNames());
        break;
    }
    case Tool::Download:
        m_directDownload->attach(m_page->downloadPanel());
        break;
    case Tool::GameSettings:
        break;
    }

    ToolboxInputState::restoreTool(m_page, tool);

    // 开页之前先把结果那几格算出来，别摆在"空的"那一档上（空预览框看着像没搭好）。
    switch (tool) {
    case Tool::Text:
        refreshText();
        break;
    case Tool::Beacon:
        refreshBeacon(m_page->beaconFromLevel(), m_page->beaconTargetLevel(),
                      m_page->beaconMaterialIndex(), m_page->beaconCount());
        break;
    case Tool::Brewing:
        refreshBrewing(m_page->brewingPotionIndex(), m_page->brewingExtended(),
                       m_page->brewingLevel2(), m_page->brewingFormIndex(), m_page->brewingBottles());
        break;
    case Tool::Banner:
        refreshBanner(m_page->bannerBaseColor(), m_page->bannerLayers());
        break;
    case Tool::Trim:
        refreshTrim();
        if (m_hasPlayerSkin) m_trimPreview->setPlayerSkin(m_playerSkin, m_playerCape, m_playerSlim);
        break;
    default:
        break;
    }
}

ToolboxController::~ToolboxController() { shutdown(); }
void ToolboxController::setPlayerSkin(const QImage &skin, const QImage &cape, bool slim) {
    m_playerSkin = skin;
    m_playerCape = cape;
    m_playerSlim = slim;
    m_hasPlayerSkin = true;
    if (m_trimPreview != nullptr) m_trimPreview->setPlayerSkin(skin, cape, slim);
}
bool ToolboxController::ownsDownloadTask(quint64 id) const { return m_directDownload->owns(id); }
bool ToolboxController::canCancelDownloadTask(quint64 id) const { return m_directDownload->canCancel(id); }
bool ToolboxController::cancelDownloadTask(quint64 id) { return m_directDownload->cancel(id); }
bool ToolboxController::pauseDownloadTask(quint64 id) { return m_directDownload->pause(id); }
bool ToolboxController::resumeDownloadTask(quint64 id) { return m_directDownload->resume(id); }

void ToolboxController::shutdown() {
    if (m_trimPreview != nullptr) m_trimPreview->shutdown();
    m_directDownload->shutdown();
    // 旗帜贴图那条后台线程跑着的时候析构 QObject 会把子对象连同仍在跑的线程一起删掉
    // ⇒ qFatal。按子对象兜一遍底，保证收手时它们都已经退出。
    for (QThread *thread : findChildren<QThread *>()) {
        thread->wait();
    }
    if (m_pinger != nullptr) {
        m_pinger->abort();
    }
}

QStringList ToolboxController::dimensionNames() const {
    // 能按比例换算的那三个（末地不在 8:1 那个关系里，但"从这一头看它在哪"这件事仍然
    // 要能问，所以它也列出来 —— 只是结果那一段会写明"末地不按比例算"）。
    QStringList names;
    for (CoordConvert::Dimension dimension :
         {CoordConvert::Dimension::Overworld, CoordConvert::Dimension::Nether,
          CoordConvert::Dimension::End}) {
        names.append(CoordConvert::dimensionText(dimension));
    }
    return names;
}

int ToolboxController::dimensionAt(int index) const {
    switch (index) {
    case 0:
        return int(CoordConvert::Dimension::Overworld);
    case 1:
        return int(CoordConvert::Dimension::Nether);
    case 2:
        return int(CoordConvert::Dimension::End);
    default:
        return int(CoordConvert::Dimension::Unknown);
    }
}

void ToolboxController::open(const QString &toolKey) {
    if (m_pageHost == nullptr) {
        return;
    }
    const bool catalog = toolKey == QStringLiteral("catalog");
    bool known = false;
    ToolboxPage::Tool tool = ToolboxPage::Tool::Anvil;
    if (!toolKey.isEmpty() && !catalog) {
        tool = ToolboxPage::toolFromKey(toolKey, &known);
        if (!known) {
            return;  // 认不出来的键：不该发生（键就是 ToolboxPage 那张表）
        }
    }
    ensurePage();
    if (catalog) {
        m_page->showCatalog();
    } else if (known) {
        m_page->showTool(tool);
    }
}

// ---------------------------------------------------------------------------
// 一、附魔顺序助手
// ---------------------------------------------------------------------------

namespace {

ToolboxPage::AnvilView describeAnvilPlan(const Anvil::Plan &plan, const QList<Anvil::Unit> &units,
                                        const QString &title) {
    ToolboxPage::AnvilView view;
    view.title = title;
    view.ok = plan.ok;
    view.error = plan.error;
    if (!plan.ok) return view;
    // 每一步一行：`第 1 步：锋利 III 的书 + 锋利 III 的书 → 锋利 IV 的书（代价 3 级）`。
    const auto nodeText = [&units, &plan](const Anvil::Step &step, bool target) {
        const int index = target ? step.targetIndex : step.sacrificeIndex;
        if (index >= 0 && index < units.size()) {
            return units.at(index).label;
        }
        const int node = target ? step.targetNode : step.sacrificeNode;
        if (node >= 0 && node - units.size() < plan.steps.size()) {
            const Anvil::Step &produced = plan.steps.at(node - units.size());
            return QCoreApplication::translate("ToolboxController", "第 %1 步的合并产物（%2）")
                .arg(node - units.size() + 1)
                .arg(unitText(produced.result, produced.resultIsBook, produced.resultItemType));
        }
        return QCoreApplication::translate("ToolboxController", "（无法识别的物品）");
    };
    int stepNumber = 0;
    for (const Anvil::Step &step : plan.steps) {
        ++stepNumber;
        QString line = QCoreApplication::translate("ToolboxController", "第 %1 步：左槽 %2 + 右槽 %3 → %4（费用 %5 级")
                           .arg(stepNumber)
                           .arg(nodeText(step, true), nodeText(step, false),
                                unitText(step.result, step.resultIsBook, step.resultItemType))
                           .arg(step.cost.total);
        if (step.cost.penalties > 0) {
            line.append(QCoreApplication::translate("ToolboxController", "，其中先前工作惩罚 %1").arg(step.cost.penalties));
        }
        if (step.cost.incompatible > 0) {
            line.append(QCoreApplication::translate("ToolboxController", "，含不兼容 +%1").arg(step.cost.incompatible));
        }
        line.append(QCoreApplication::translate("ToolboxController", "）"));
        if (step.cost.tooExpensive) {
            line.append(ToolboxController::tr(" · 过于昂贵"));
        }
        view.steps.append(line);
        // 互斥顶掉的那几条**点名说清楚**：不解释的话，用户会以为那一条悄悄丢了
        // （代价里那 +1 是照旧的，所以要说明"合不上来但还是要多花一级"）。
        for (auto it = step.cost.dropped.constBegin(); it != step.cost.dropped.constEnd(); ++it) {
            view.notes.append(ToolboxController::tr("第 %1 步因互斥跳过了 %2。")
                                  .arg(stepNumber)
                                  .arg(enchantmentText(it.key(), it.value())));
        }
        if (!step.cost.inapplicable.isEmpty()) {
            QStringList names;
            for (const QString &id : step.cost.inapplicable) names.append(Anvil::enchantmentName(id));
            view.notes.append(ToolboxController::tr("第 %1 步跳过不适用的附魔：%2。")
                                  .arg(stepNumber).arg(names.join(ToolboxController::tr("、"))));
        }
    }
    view.summary = ToolboxController::tr("消耗 %1 级经验 · 使用铁砧 %2 次 · 成品：%3")
                       .arg(plan.totalCost)
                       .arg(plan.operationCount())
                       .arg(unitText(plan.finalEnchantments, plan.finalIsBook, plan.finalItemType));
    if (plan.approximate) {
        view.notes.append(ToolboxController::tr("材料组合较多，当前结果为近似最优。减少材料数量可计算精确最优解。"));
    }
    if (plan.anyTooExpensive) {
        view.notes.append(ToolboxController::tr("过于昂贵：标出的操作需要至少 40 级，生存模式下无法完成。"));
    }
    if (!plan.unused.isEmpty()) {
        QStringList leftover;
        for (int index : plan.unused) {
            leftover.append(units.at(index).label);
        }
        view.notes.append(ToolboxController::tr("未使用的材料：%1")
                              .arg(leftover.join(ToolboxController::tr("、"))));
    }
    if (plan.finalPenalty > 0) {
        const int uses = Anvil::usesForPenalty(plan.finalPenalty);
        const QString count = uses == 31 ? QStringLiteral("31+") : QString::number(uses);
        view.notes.append(ToolboxController::tr("成品的铁砧次数：%1").arg(count));
    }
    if (plan.renameCost > 0) {
        view.notes.append(plan.renameStep >= 0
                              ? ToolboxController::tr("第 %1 步同时重命名，费用额外加 1 级。").arg(plan.renameStep + 1)
                              : ToolboxController::tr("合并前先单独重命名主物品，费用 %1 级。").arg(plan.renameCost));
    }
    return view;
}

}  // namespace

void ToolboxController::runAnvilPlan() {
    const auto materials = m_page->anvilMaterials();
    Anvil::Goal goal;
    goal.minimumLevels = m_page->anvilGoal();
    goal.maximizeSelected = true;
    goal.objective = m_page->anvilMinimizeOperations() ? Anvil::Objective::Operations : Anvil::Objective::Levels;
    goal.rename = m_page->anvilRename();
    const auto showError = [this](const QString &message) {
        ToolboxPage::AnvilView view;
        view.error = message;
        m_page->setAnvilViews({view});
    };
    if (materials.isEmpty()) {
        showError(tr("请先添加物品或附魔书。"));
        return;
    }
    if (goal.minimumLevels.isEmpty() && !goal.rename) {
        showError(tr("请至少选择一项目标附魔。"));
        return;
    }

    QList<Anvil::Unit> units;
    for (const auto &material : materials) {
        if (material.isBook && material.enchantments.isEmpty()) {
            showError(tr("请为附魔书 %1 填写已有附魔。").arg(units.size() + 1));
            return;
        }
        if (!material.isBook && !Anvil::findItemType(material.itemType)) {
            showError(tr("请为物品 %1 选择类型。").arg(units.size() + 1));
            return;
        }
        Anvil::Unit unit;
        unit.penalty = Anvil::penaltyForUses(material.uses);
        unit.isBook = material.isBook;
        unit.itemType = material.itemType;
        unit.enchantments = material.enchantments;
        unit.label = tr("#%1 %2").arg(units.size() + 1).arg(unitText(unit.enchantments, unit.isBook, unit.itemType));
        units.append(unit);
    }

    m_page->setAnvilViews({});
    m_page->setAnvilPlanning(true);
    auto *watcher = new QFutureWatcher<Anvil::Routes>(this);
    connect(watcher, &QFutureWatcher<Anvil::Routes>::finished, this, [this, watcher, units, goal, page = QPointer(m_page)]() {
        const Anvil::Routes routes = watcher->result();
        watcher->deleteLater();
        if (!page) return;
        QList<ToolboxPage::AnvilView> views;
        const auto noteExtraEnchantments = [&goal](ToolboxPage::AnvilView &view, const Anvil::Plan &plan) {
            if (!plan.ok || goal.minimumLevels.isEmpty()) return;
            QStringList extras;
            for (auto it = plan.finalEnchantments.cbegin(); it != plan.finalEnchantments.cend(); ++it) {
                if (!goal.minimumLevels.contains(it.key())) extras.append(enchantmentText(it.key(), it.value()));
            }
            if (!extras.isEmpty()) {
                view.notes.prepend(tr("此方案的成品还会带有未勾选的附魔：%1。").arg(extras.join(tr("、"))));
            }
        };
        if (routes.grindstone.ok) {
            auto resetUnits = units;
            auto &base = resetUnits[routes.baseIndex];
            QStringList removed;
            for (auto it = routes.removedEnchantments.cbegin(); it != routes.removedEnchantments.cend(); ++it) {
                base.enchantments.remove(it.key());
                removed.append(enchantmentText(it.key(), it.value()));
            }
            base.label = tr("#%1 %2（砂轮处理后）").arg(routes.baseIndex + 1)
                             .arg(unitText(base.enchantments, false, base.itemType));
            auto view = describeAnvilPlan(routes.grindstone, resetUnits, tr("先用砂轮，再用铁砧"));
            view.notes.prepend(removed.isEmpty()
                                   ? tr("先用砂轮处理物品 %1，保留诅咒。").arg(routes.baseIndex + 1)
                                   : tr("先用砂轮处理物品 %1，移除 %2，保留诅咒。")
                                         .arg(routes.baseIndex + 1).arg(removed.join(tr("、"))));
            noteExtraEnchantments(view, routes.grindstone);
            views.append(view);
        }
        auto directView = describeAnvilPlan(routes.direct, units, tr("仅使用铁砧"));
        noteExtraEnchantments(directView, routes.direct);
        views.append(directView);
        page->setAnvilPlanning(false);
        page->setAnvilViews(views);
        if (m_host.log) {
            const Anvil::Plan &preferred = routes.grindstone.ok ? routes.grindstone : routes.direct;
            if (preferred.ok) {
                m_host.log(tr("附魔顺序助手：%1 件，合计 %2 级%3")
                               .arg(units.size())
                               .arg(preferred.totalCost)
                               .arg(preferred.anyTooExpensive ? tr("（其中一步超过 39 级）") : QString()));
            }
        }
    });
    watcher->setFuture(QtConcurrent::run([units, goal]() { return Anvil::planForGoal(units, goal); }));
}

// ---------------------------------------------------------------------------
// 二、文本生成器
// ---------------------------------------------------------------------------

void ToolboxController::refreshText() {
    const QString raw = m_page->textSource();
    const QList<TextFormat::Segment> segments = TextFormat::parseLegacy(raw);
    const QColor background = m_page->palette().color(QPalette::Base);
    QList<ToolboxPage::TextRun> runs;
    runs.reserve(segments.size());
    for (const auto &segment : segments) {
        const auto &style = segment.style;
        QString code;
        if (style.hasCustomColor) code = TextFormat::legacyHexColor(style.customRgb);
        else if (const QChar named = TextFormat::codeForColor(style.color); !named.isNull()) code = QStringLiteral("§%1").arg(named);
        const QColor color = code.isEmpty() ? QColor() :
            MotdText::readableOn(QColor::fromRgb(TextFormat::styleRgb(style)), background);
        runs.append({segment.text, code, color, style.bold, style.italic, style.underline,
                     style.strikethrough, style.obfuscated});
    }
    m_page->setTextPreviewRuns(runs);
    m_page->setTextOutputs(QString(), TextFormat::toJsonText(segments));
    m_page->setTextMotd(TextFormat::toMotd(segments));
    m_page->setTextNotice(QString());
}

void ToolboxController::refreshTextFromPreview() {
    QList<TextFormat::Segment> segments;
    for (const auto &run : m_page->textPreviewRuns()) {
        TextFormat::Style style;
        if (run.colorCode.startsWith(QStringLiteral("§x"))) {
            QString hex = run.colorCode.mid(2);
            hex.remove(QChar(u'§'));
            style.hasCustomColor = TextFormat::parseHexColor(hex, &style.customRgb);
        } else if (run.colorCode.size() == 2) {
            style.color = TextFormat::colorFromCode(run.colorCode.at(1));
        }
        style.bold = run.bold;
        style.italic = run.italic;
        style.underline = run.underline;
        style.strikethrough = run.strike;
        style.obfuscated = run.obfuscated;
        segments.append({run.text, style});
    }
    const QString legacy = TextFormat::toLegacy(segments);
    m_page->setTextOutputs(legacy.isNull() ? QStringLiteral("") : legacy, TextFormat::toJsonText(segments));
    m_page->setTextMotd(TextFormat::toMotd(segments));
    m_page->setTextNotice(QString());
}

void ToolboxController::loadTextFromJson(const QString &json) {
    if (json.trimmed().isEmpty()) {
        m_page->setTextNotice(tr("「JSON 组件」为空，请先粘贴一段 JSON。"));
        return;
    }
    const TextFormat::JsonParseResult parsed = TextFormat::parseJson(json);
    if (!parsed.segments.isEmpty()) {
        m_page->setTextSource(TextFormat::toLegacy(parsed.segments));
    }
    if (parsed.unsupported.isEmpty()) {
        m_page->setTextNotice(tr("已读入：%1 段。").arg(parsed.segments.size()));
        return;
    }
    // 认不出来的那几种组件**不猜**（`translate` 要查语言文件、`score` 要游戏在跑、
    // `selector` 要挑实体 —— 都不是这一层能算的）。把名字列出来，用户自己知道少读了什么。
    m_page->setTextNotice(tr("以下组件未解析：%1。其内容需由游戏内的服务器或语言文件确定，此处不做推测。")
                              .arg(parsed.unsupported.join(QCoreApplication::translate("ToolboxController", "、"))));
}

// ---------------------------------------------------------------------------
// 三、坐标换算
// ---------------------------------------------------------------------------

void ToolboxController::convertCoordinates(int dimensionIndex, double x, double y, double z) {
    const auto from = CoordConvert::Dimension(dimensionAt(dimensionIndex));
    const CoordConvert::Position position{x, y, z};
    QStringList rows;
    const auto show = [&](CoordConvert::Dimension to) {
        const CoordConvert::Position converted = CoordConvert::convert(from, to, position);
        rows.append(QCoreApplication::translate("ToolboxController", "%1：%2")
                        .arg(CoordConvert::dimensionText(to),
                             CoordConvert::positionText(converted)));
    };
    rows.append(QCoreApplication::translate("ToolboxController", "%1坐标：%2")
                    .arg(CoordConvert::dimensionText(from), CoordConvert::positionText(position)));
    for (CoordConvert::Dimension to :
         {CoordConvert::Dimension::Overworld, CoordConvert::Dimension::Nether,
          CoordConvert::Dimension::End}) {
        if (to == from) {
            continue;
        }
        if (CoordConvert::convertible(from, to)) {
            show(to);
        } else {
            rows.append(QCoreApplication::translate("ToolboxController",
                                                    "%1：不进行比例换算（末地与其他维度之间没有 8:1 的对应关系）。")
                            .arg(CoordConvert::dimensionText(to)));
        }
    }
    // 区块与区域文件：只有主世界/下界这两套坐标能这么算（末地同样没有"比例"这回事，
    // 但区块是**每个维度各自**的 —— 这里给的是"手上这组坐标在它自己那个维度里的格子"）。
    const int chunkX = CoordConvert::blockToChunk(CoordConvert::floorToInt(position.x));
    const int chunkZ = CoordConvert::blockToChunk(CoordConvert::floorToInt(position.z));
    rows.append(QCoreApplication::translate("ToolboxController", "区块：(x %1, z %2)（x %3、z %4）")
                    .arg(chunkX)
                    .arg(chunkZ)
                    .arg(CoordConvert::blockRangeText(chunkX), CoordConvert::blockRangeText(chunkZ)));
    const int regionX = CoordConvert::chunkToRegion(chunkX);
    const int regionZ = CoordConvert::chunkToRegion(chunkZ);
    rows.append(QCoreApplication::translate("ToolboxController", "区域文件：%1")
                    .arg(CoordConvert::regionFileName(regionX, regionZ)));
    m_page->setCoordinateRows(rows);
}

void ToolboxController::parseTeleport(const QString &text) {
    const CoordConvert::ParsedTp parsed = CoordConvert::parseTeleportCommand(text);
    if (!parsed.ok) {
        m_page->setTeleportParse(false, parsed.error);
        return;
    }
    const auto dimension = parsed.dimension;
    // 认出来的是"哪一档维度"：说出来过就按下拉框里那一项选上（没说出来就**不动**那个框 ——
    // 用户自己挑的那个维度不该被悄悄改掉）。
    int index = -1;
    for (int candidate = 0; candidate < 3; ++candidate) {
        if (CoordConvert::Dimension(dimensionAt(candidate)) == dimension) {
            index = candidate;
        }
    }
    if (index >= 0) {
        m_page->setCoordinates(index, parsed.position.x, parsed.position.y, parsed.position.z);
    } else {
        // 没说维度的 `/tp @s 1 2 3`：坐标照填，维度那一格留在用户原来选的那一项上。
        m_page->setCoordinates(m_page->dimensionIndex(), parsed.position.x, parsed.position.y,
                               parsed.position.z);
    }
    QString message = tr("识别结果：%1")
                          .arg(CoordConvert::positionText(parsed.position));
    if (parsed.hasDimension) {
        message.append(tr("，维度 %1").arg(CoordConvert::dimensionText(parsed.dimension)));
    } else {
        message.append(tr("（命令中未指定维度）"));
    }
    if (parsed.hasRotation) {
        message.append(tr("，朝向 yaw %1 / pitch %2")
                           .arg(parsed.yaw, 0, 'f', 2)
                           .arg(parsed.pitch, 0, 'f', 2));
    }
    m_page->setTeleportParse(true, message);
    convertCoordinates(m_page->dimensionIndex(), parsed.position.x, parsed.position.y,
                       parsed.position.z);
}

void ToolboxController::makeTeleportCommand(int fromDimensionIndex, int toDimensionIndex, double x,
                                            double y, double z) {
    const auto from = CoordConvert::Dimension(dimensionAt(fromDimensionIndex));
    // 目标那一格还没灌表时退回源维度：至少给出一条能跑的 `/tp`。
    const auto to = toDimensionIndex >= 0 ? CoordConvert::Dimension(dimensionAt(toDimensionIndex))
                                          : from;
    m_page->setTeleportCommand(
        CoordConvert::convertedTeleportCommand(from, to, CoordConvert::Position{x, y, z}));
}

// ---------------------------------------------------------------------------
// 四、服务器在线检测
// ---------------------------------------------------------------------------

void ToolboxController::checkServer(const QString &address) {
    if (address.isEmpty()) {
        InlineMessage::information(m_overlay, tr("请先输入地址"),
                                   tr("例如 `mc.hypixel.net` 或 `127.0.0.1:25565`。"));
        return;
    }
    if (m_pinger == nullptr) {
        m_pinger = new ServerPing::Pinger(this);
        connect(m_pinger, &ServerPing::Pinger::oneFinished, this,
                [this](int index, const ServerPing::Status &status) {
                    if (index != 0 || m_serverAddress.isEmpty()) {
                        return;  // 一次只问一台
                    }
                    ToolboxPage::ServerView view;
                    view.ok = status.ok;
                    view.timedOut = status.timedOut;
                    // 分类那句由这里翻成文字：`ui/` 不认识 `src/` 的枚举。
                    view.kind = ServerPing::kindName(status.kind);
                    view.error = status.ok ? QString() : status.error;
                    view.address = m_serverAddress;
                    const auto address = ServerPing::splitAddress(m_serverAddress);
                    if (address.valid) {
                        view.addressKey = address.host.toCaseFolded() + QLatin1Char(':') +
                            (address.portExplicit ? QString::number(address.port) : QStringLiteral("auto"));
                    }
                    if (status.ok) {
                        const QColor background = m_page->palette().color(QPalette::Base);
                        view.motd = motdHtml(status.motdRaw, background);
                        if (view.motd.isEmpty()) {
                            view.motd = status.motd.toHtmlEscaped();
                        }
                        view.version = status.versionName;
                        view.players = ToolboxPage::serverPlayerCountText(
                            status.playersOnline, status.playersMax);
                        view.latency = tr("%1 ms").arg(status.latencyMs);
                        view.latencyMs = status.latencyMs;
                        if (!status.iconPng.isEmpty()) {
                            // 服务器给的字节走 ImageDecode：那一层有尺寸上限（见
                            // `ImageDecode::Limits`），挡解压炸弹。
                            const QImage icon = ImageDecode::decode(status.iconPng);
                            if (!icon.isNull()) {
                                view.icon = QPixmap::fromImage(icon);
                            }
                        }
                    }
                    m_page->setServerView(view);
                });
        connect(m_pinger, &ServerPing::Pinger::allFinished, this, [this]() {
            m_page->setServerBusy(false);
        });
    }
    m_serverAddress = address;
    m_page->setServerBusy(true);
    m_pinger->start({address});
}

void ToolboxController::cancelServerCheck() {
    m_serverAddress.clear();
    if (m_pinger != nullptr) {
        m_pinger->abort();  // 手上那一台会问完（同步的 socket 掐不断），后面的不再问
    }
    m_page->setServerBusy(false);
}

// ---------------------------------------------------------------------------
// 五、信标计算 / 六、酿造助手
// ---------------------------------------------------------------------------

void ToolboxController::refreshBeacon(int fromLevel, int level, int materialIndex,
                                     int beaconCount) {
    if (m_page == nullptr) {
        return;
    }
    // 两格都是转盘（0–4 / 1–4），越不了界；真给了怪值也由 `Beacon` 回一句人话。
    //
    // 后面两行是两块：矿物折算（方块 → 锭/宝石）与多颗信标共用
    // 底座。`detailText()` 那段本身不碰材质 —— 材质只影响折算，效果和层数跟它无关。
    QString text = Beacon::detailText(fromLevel, level);
    const int baseBlocks = Beacon::sharedBaseBlocks(level, beaconCount);
    text += QStringLiteral("\n\n") + Beacon::materialText(materialIndex, baseBlocks);
    text += QStringLiteral("\n") + Beacon::sharedBaseText(level, beaconCount);
    m_page->setBeaconResult(text);
}

void ToolboxController::refreshBrewing(int potionIndex, bool extended, bool level2,
                                       int formIndex, int bottles) {
    if (m_page == nullptr) {
        return;
    }
    Brewing::Form form = Brewing::Form::Normal;
    if (formIndex >= 0 && formIndex < Brewing::formCount()) {
        form = Brewing::Form(formIndex);
    }
    const Brewing::Plan plan = Brewing::plan(potionIndex, extended, level2, form, bottles);
    // 去掉「目标版本」那一格之后（#409）：选中某一瓶才把它的版本要求摆出来 ——
    // 绝大多数药水各版本都有（`since` 为空），只有 1.21 加的那四瓶需要点名。
    QString prefix;
    if (potionIndex >= 0 && potionIndex < Brewing::potionCount()) {
        const QString since = Brewing::potionSince(potionIndex);
        if (!since.isEmpty()) {
            prefix = tr("需要 %1 及之后版本。\n\n").arg(since);
        }
    }
    m_page->setBrewingResult(prefix + plan.detailText());
}

namespace {
QList<Banner::Layer> parseBannerLayers(const QStringList &layers) {
    QList<Banner::Layer> parsed;
    for (const QString &entry : layers) {
        const QStringList parts = entry.split(QChar(':'));
        Banner::Layer layer;
        layer.patternIndex = parts.value(0).toInt();
        layer.colorIndex = parts.value(1).toInt();
        parsed.append(layer);
    }
    return parsed;
}
}

void ToolboxController::refreshBanner(int baseColor, const QStringList &layers) {
    const auto parsed = parseBannerLayers(layers);
    // 目标版本也进判据层：1.20.5 起 `/give` 的图案写法换成物品组件（见 `Banner::plan`）。
    const QString version = m_page->bannerVersion();
    const Banner::Plan plan = Banner::plan(baseColor, parsed, version);
    QList<bool> availability;
    QStringList templates;
    for (int i = 0; i < Banner::patternCount(); ++i) {
        availability.append(BannerDesign::available(i, version));
        templates.append(Banner::patternMaterial(i, version));
    }
    m_page->setBannerPatternAvailability(availability, templates);
    QStringList unsupported;
    for (const auto &layer : parsed) {
        if (!BannerDesign::available(layer.patternIndex, version)) unsupported.append(Banner::patternAt(layer.patternIndex).name);
    }
    m_page->setBannerResult((unsupported.isEmpty() ? QString() : tr("目标版本 %1 不支持：%2。已保留图层，请调整设计或目标版本。\n\n").arg(version, unsupported.join(QCoreApplication::translate("ToolboxController", "、")))) + plan.detailText());
    m_page->setBannerCommand(plan.ok && unsupported.isEmpty() ? plan.command : QString());
    if (plan.ok) refreshBannerPreview(baseColor, layers);
    else m_page->setBannerPreview({}, plan.error);
}

void ToolboxController::refreshBannerPreview(int baseColor, const QStringList &layers) {
    QStringList previewLayers = layers;
    const QString draft = m_page->bannerDraftLayer();
    if (!draft.isEmpty()) previewLayers.append(draft);
    const auto parsed = parseBannerLayers(previewLayers);
    QString notice;
    const auto image = BannerRender::compose(baseColor, parsed, m_bannerTextures, &notice);
    if (m_bannerTextureLoading) notice = tr("正在后台读取本地旗帜贴图…");
    else if (m_bannerTextures.isEmpty() && !m_bannerTextureNotice.isEmpty()) notice = m_bannerTextureNotice;
    else if (m_bannerTextures.isEmpty() && parsed.isEmpty()) notice = tr("加载本地游戏贴图后可预览图案。");
    m_page->setBannerPreview(image, notice);
}

void ToolboxController::refreshTrim() {
    if (m_page == nullptr) {
        return;
    }
    QStringList notes;
    QString error;
    // 每件选了什么都写在上面那三排下拉框里；结果区只留提示，不列材料账（UI 问题 #18）。
    int equippedCount = 0;
    const auto equipment = m_page->trimEquipment();
    for (int slot = 0; slot < equipment.size(); ++slot) {
        const auto selection = equipment[slot];
        if (selection.armor < 0) {
            continue;
        }
        const auto armor = ArmorTrim::armorPieceName(selection.armor, slot);
        if (armor.isEmpty() || !ArmorTrim::armorMaterialFitsPart(selection.armor, slot)) {
            continue;
        }
        ++equippedCount;
        if (selection.pattern < 0) {
            continue;
        }
        // 提示（这枚模板从哪来 / 哪个版本才有 / 模板可以复制）只从判据层拿：
        // 每件各算一条单件计划，只取它那几条 notes，材料账仍按四列合起来算。
        const auto plan = ArmorTrim::plan(selection.armor, slot, selection.pattern,
                                          selection.material, 1);
        if (!plan.ok) {
            error = plan.error;
            break;
        }
        for (const QString &note : plan.notes) {
            if (!notes.contains(note)) {
                notes.append(note);
            }
        }
    }
    if (!error.isEmpty()) {
        m_page->setTrimResult(error);
        m_trimPreview->refresh();
        return;
    }
    if (equippedCount == 0) {
        m_page->setTrimResult(tr("尚未选择装备"));
        m_trimPreview->refresh();
        return;
    }
    if (notes.isEmpty()) {
        m_page->setTrimResult(tr("尚未选择纹饰"));
        m_trimPreview->refresh();
        return;
    }
    QString text = tr("提示：\n");
    for (const QString &note : notes) {
        text += tr("• %1\n").arg(note);
    }
    text.chop(1);
    m_page->setTrimResult(text);
    m_trimPreview->refresh();
}
