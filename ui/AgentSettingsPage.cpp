/**
 * @file AgentSettingsPage.cpp
 * @brief API/模型设置整页的控件与校验提示（见 .hpp）。
 */

#include "AgentSettingsPage.hpp"
#include <QApplication>
#include "InputSizing.hpp"

#include "AgentProviderCatalog.hpp"
#include "AgentSecretEdit.hpp"
#include "HudScale.hpp"
#include "MainWindowUI.hpp"
#include "SettingsPageParts.hpp"
#include "Theme.hpp"
#include "ToggleSwitch.hpp"
#include "util/GameHudPercent.hpp"

#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QToolButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <initializer_list>
#include <optional>

using SettingsParts::ExpandSection;
using SettingsParts::Placement;
using SettingsParts::RowSpec;
using SettingsParts::SettingsGroup;

namespace {

/// 设置页控件的数值范围与客户端 `/models` 的声明接收范围一致。
constexpr int kContextWindowMin = 1024;
constexpr int kContextWindowMax = 10000000;
constexpr int kMaxOutputMin = 1;
constexpr int kMaxOutputMax = 1000000;
/// 输出上限拿不到时的保守默认；窗口比它还小时取「窗口减一」，保证严格小于窗口。
constexpr int kDefaultOutput = 4096;

/// 次要说明字（13px、次级墨色），和设置页行下说明同一档。
QLabel *captionLabel(QWidget *parent, const QString &name) {
    auto *label = new QLabel(parent);
    label->setObjectName(name);
    label->setWordWrap(true);
    QFont font = label->font();
    font.setPixelSize(Theme::textSize(Theme::TextRole::Caption));
    label->setFont(font);
    label->setProperty(Theme::textRolePropertyName().toUtf8().constData(), Theme::secondaryTextRoleValue());
    return label;
}

enum class Tone { Plain, Ok, Error };

/// 提示行的字色随主题重算。保留普通提示的次级角色，并显式写入本次主题的字色。
void applyTone(QLabel *label, Tone tone) {
    Theme::setTextRole(label, tone == Tone::Plain ? Theme::secondaryTextRoleValue() : QString());
    // Qt 6.8 下重新应用样式后，palette(placeholder-text) 可能仍显示上次的错误色。
    const QPalette appPalette = qApp->palette();
    const QColor ink = tone == Tone::Plain ? appPalette.color(QPalette::PlaceholderText)
                     : tone == Tone::Ok ? Theme::okColor(appPalette) : Theme::dangerColor(appPalette);
    QPalette pal = label->palette();
    pal.setColor(QPalette::WindowText, ink);
    label->setPalette(pal);
}

/// 会变色的提示行：换主题时按 `noteTone` 重算。
void setTone(QLabel *label, Tone tone) {
    if (!label->property("noteTone").isValid()) {
        Theme::follow(label, [label] { applyTone(label, Tone(label->property("noteTone").toInt())); });
    }
    label->setProperty("noteTone", int(tone));
    applyTone(label, tone);
}

/// 已存密钥那一行的说明：存在哪、谁能读。
QString storedKeyText(const QString &storageBackend) {
    if (storageBackend == QLatin1String("linux-keyring")) {
        return QCoreApplication::translate("AgentSettingsPage", "密钥已加密保存，由当前账户的系统密钥环保护。");
    }
    return storageBackend == QLatin1String("dpapi-fallback")
               ? QCoreApplication::translate("AgentSettingsPage", "已加密保存在本机，"
                                                                  "仅当前 Windows "
                                                                  "账户可读取；"
                                                                  "不会再次显示。")
               : QCoreApplication::translate("AgentSettingsPage", "已保存在 Windows "
                                                                  "凭据管理器，"
                                                                  "仅当前账户可读取；"
                                                                  "不会再次显示。");
}

/// Wide 行的控件格：上面一个输入框，下面一行说明（右边可再挂几颗文字按钮）。
QWidget *fieldWithNote(QWidget *parent, QWidget *field, QLabel *note, std::initializer_list<QWidget *> trailing = {}) {
    auto *box = new QWidget(parent);
    auto *v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(6);
    field->setParent(box);
    v->addWidget(field);
    auto *line = new QHBoxLayout;
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(8);
    note->setParent(box);
    line->addWidget(note, 1);
    for (QWidget *widget : trailing) {
        widget->setParent(box);
        line->addWidget(widget, 0, Qt::AlignVCenter);
    }
    v->addLayout(line);
    return box;
}

}  // namespace

AgentSettingsPage::AgentSettingsPage(QWidget *parent) : QDialog(parent) {
    setProperty("wtfmlSelfScrollingPage", true);
    setObjectName(QStringLiteral("agentSettingsPage"));
    setWindowTitle(QCoreApplication::translate("AgentSettingsPage", "API 与模型设置"));
    setModal(true);
    resize(560, 680);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    auto *scroll = new Theme::GutterScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    // 和设置页同一个摆法：两侧留白放在 holder 上，表单最宽 720、在窗口里居中。
    auto *holder = new QWidget(scroll);
    auto *holderLayout = new QHBoxLayout(holder);
    holderLayout->setContentsMargins(0, 4, 20, 24);
    auto *content = new QWidget(holder);
    content->setMaximumWidth(SettingsParts::kFormMaxWidth);
    content->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    holderLayout->addStretch(1);
    holderLayout->addWidget(content, 1000);
    holderLayout->addStretch(1);
    auto *form = new QVBoxLayout(content);
    form->setContentsMargins(0, 0, 0, 0);
    form->setSpacing(22);
    scroll->setWidget(holder);
    root->addWidget(scroll, 1);

    const auto addGroup = [&](const QString &title) {
        auto *group = new SettingsGroup(title, content);
        form->addWidget(group);
        return group;
    };
    const auto row = [](SettingsGroup *group, const QString &label, QWidget *control, Placement placement,
                        const QString &help = QString(), const QString &tip = QString()) {
        return group->addRow(RowSpec{label, help, tip, placement, QString()}, control);
    };
    const auto toggle = [&](const char *name, bool on) {
        auto *sw = new ToggleSwitch(content);
        sw->setObjectName(QString::fromLatin1(name));
        sw->setChecked(on);
        return sw;
    };

    // ---------- 模型服务 ----------
    SettingsGroup *service = addGroup(QCoreApplication::translate("AgentSettingsPage", "模型服务"));
    // ---------- 模型服务：先选厂商，地址/模型/上限跟着填好 ----------
    // 内置厂商目录（`AgentProviderCatalog`）：选一家就把地址填好；地址与密钥齐了自动
    // `GET /models`，拉到的列表是选模型的主方式，拉不到用表里的清单兜底；手填模型 id 留给
    // 不提供列表的服务。本机 / 云端按地址主机推断（控制器保存时写进配置），页面上不再单设。
    m_provider = new QComboBox(content);
    m_provider->setObjectName(QStringLiteral("agentProviderCombo"));
    for (const AgentCatalogProvider &provider : AgentProviderCatalog::providers()) {
        m_provider->addItem(provider.name, provider.id);
    }
    row(service, QCoreApplication::translate("AgentSettingsPage", "厂商"), m_provider, Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage",
                                    "选择厂商后自动填写接口地址。"
                                    "未列出的服务请选择「自定义（OpenAI 兼容）」。"));

    m_name = new QLineEdit(content);
    m_name->setObjectName(QStringLiteral("agentProfileNameEdit"));
    m_name->setPlaceholderText(QCoreApplication::translate("AgentSettingsPage", "默认模型服务"));
    InputSizing::shortValue(m_name, InputSizing::kNameChars, InputSizing::Script::Han);
    row(service, QCoreApplication::translate("AgentSettingsPage", "配置名称"), m_name, Placement::Column);

    m_baseUrl = new QLineEdit(content);
    m_baseUrl->setObjectName(QStringLiteral("agentBaseUrlEdit"));
    m_baseUrl->setPlaceholderText(QCoreApplication::translate("AgentSettingsPage", "例如 https://api.example.com/v1"));
    InputSizing::longValue(m_baseUrl, QStringLiteral("网址：路径长度不定"));  // i18n-ignore
    m_urlPreview = captionLabel(content, QStringLiteral("agentFinalUrlPreview"));
    m_urlPreview->setTextInteractionFlags(Qt::TextSelectableByMouse);
    row(service, QCoreApplication::translate("AgentSettingsPage", "接口地址"), fieldWithNote(content, m_baseUrl, m_urlPreview), Placement::Wide);

    // 模型：拉到的列表是主选择（不可编辑的下拉，铺满整行）；「手动填写」换成输入框，
    // 给不提供 /models 的服务用。两者占同一格，同一时刻只显示一个。
    m_modelCombo = new QComboBox(content);
    m_modelCombo->setObjectName(QStringLiteral("agentModelCombo"));
    m_modelCombo->setPlaceholderText(QCoreApplication::translate("AgentSettingsPage", "请选择模型"));
    m_modelCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);  // 长 id 不撑宽整页
    m_modelCombo->setMinimumContentsLength(16);
    m_modelCombo->setMaxVisibleItems(16);
    InputSizing::longValue(m_modelCombo, QStringLiteral("模型 ID：长度不定，拉到的列表可能很长"));  // i18n-ignore
    m_modelEdit = new QLineEdit(content);
    m_modelEdit->setObjectName(QStringLiteral("agentModelEdit"));
    m_modelEdit->setPlaceholderText(QCoreApplication::translate("AgentSettingsPage", "输入模型 ID，区分大小写"));
    InputSizing::longValue(m_modelEdit, QStringLiteral("模型 ID：长度不定"));  // i18n-ignore
    m_modelEdit->hide();
    m_refreshModels = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "重新获取"), content);
    m_refreshModels->setObjectName(QStringLiteral("agentRefreshModelsButton"));
    Theme::markButton(m_refreshModels, Theme::ButtonKind::Ghost);
    m_manualToggle = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "手动填写"), content);
    m_manualToggle->setObjectName(QStringLiteral("agentManualModelButton"));
    Theme::markButton(m_manualToggle, Theme::ButtonKind::Ghost);
    m_modelNote = captionLabel(content, QStringLiteral("agentModelListNote"));
    m_modelInfo = captionLabel(content, QStringLiteral("agentModelInfo"));
    m_catalogNote = captionLabel(content, QStringLiteral("agentCatalogNote"));
    // 列表取之前、取的时候、取到、失败，这几样时有时无：位置一直留着，下面的密钥框不跟着移动。
    // 说明留两行，失败原因折行也放得下。
    for (QWidget *slot : std::initializer_list<QWidget *>{m_modelNote, m_manualToggle, m_modelInfo}) {
        QSizePolicy keep = slot->sizePolicy();
        keep.setRetainSizeWhenHidden(true);
        slot->setSizePolicy(keep);
    }
    {
        auto *modelRow = new QWidget(content);
        modelRow->setObjectName(QStringLiteral("agentModelRow"));
        auto *layout = new QVBoxLayout(modelRow);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);
        auto *pickLine = new QHBoxLayout;
        pickLine->setContentsMargins(0, 0, 0, 0);
        pickLine->setSpacing(8);
        pickLine->addWidget(m_modelCombo, 1);
        pickLine->addWidget(m_modelEdit, 1);
        pickLine->addWidget(m_refreshModels, 0);
        layout->addLayout(pickLine);
        auto *noteLine = new QHBoxLayout;
        noteLine->setContentsMargins(0, 0, 0, 0);
        noteLine->setSpacing(8);
        noteLine->addWidget(m_modelNote, 1);
        noteLine->addWidget(m_manualToggle, 0, Qt::AlignVCenter);
        // 高度由这根撑杆定，不靠标签和按钮的最小高度：它们换字色、换字时重新上样式，会有一帧量矮。
        // 默认字体没有汉字时，回退字体可能更高。按实际说明文字排两行来预留高度。
        const auto metrics = m_modelNote->fontMetrics();
        const QString sample = QCoreApplication::translate("AgentSettingsPage", "已获取 %1 个模型。").arg(1);
        const int twoLines = metrics.boundingRect(QRect(0, 0, 4096, 4096), Qt::TextWordWrap,
                                                  sample + QLatin1Char('\n') + sample).height();
        noteLine->addStrut(qMax(qMax(2 * metrics.lineSpacing(), twoLines), Theme::actionHeight()));
        layout->addLayout(noteLine);
        layout->addWidget(m_modelInfo);
        layout->addWidget(m_catalogNote);
        row(service, QCoreApplication::translate("AgentSettingsPage", "模型"), modelRow, Placement::Wide, QString(),
            QCoreApplication::translate("AgentSettingsPage",
                                        "列表通过接口地址的 /models 获取；"
                                        "服务不提供列表时，可手动填写模型 ID。"));
    }
    m_modelNote->hide();
    m_modelInfo->hide();
    m_catalogNote->hide();

    // API Key 和地址、模型同组：三样都是从服务商那里抄来的。
    m_secret = new AgentSecretEdit(content);
    m_secret->lineEdit()->setObjectName(QStringLiteral("agentApiKeyEdit"));
    m_secret->revealButton()->setObjectName(QStringLiteral("agentApiKeyRevealButton"));
    m_storage = captionLabel(content, QStringLiteral("agentStorageStatus"));
    m_clearKeyButton = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "清除已存密钥"), content);
    m_clearKeyButton->setObjectName(QStringLiteral("agentClearKeyButton"));
    Theme::markButton(m_clearKeyButton, Theme::ButtonKind::Ghost);
    row(service, QStringLiteral("API Key"), fieldWithNote(content, m_secret, m_storage, {m_clearKeyButton}),
        Placement::Wide);

    // ---------- 生成：只留「思考强度」 ----------
    // 上下文长度 / 单次最多输出 / 温度 / 等待超时 都挪进了「高级」：它们有合理默认值，
    // 而且选完模型之后上下文与输出上限已经由目录填好了 —— 摆在第一屏只会让人以为必须填。
    SettingsGroup *generation = addGroup(QCoreApplication::translate("AgentSettingsPage", "生成"));
    m_reasoningEffort = new QComboBox(content);
    m_reasoningEffort->setObjectName(QStringLiteral("agentReasoningEffortCombo"));
    m_reasoningEffort->addItem(QCoreApplication::translate("AgentSettingsPage", "不发送"),
                               QString());
    m_reasoningEffort->addItem(QCoreApplication::translate("AgentSettingsPage", "低"), QStringLiteral("low"));
    m_reasoningEffort->addItem(QCoreApplication::translate("AgentSettingsPage", "中"), QStringLiteral("medium"));
    m_reasoningEffort->addItem(QCoreApplication::translate("AgentSettingsPage", "高"), QStringLiteral("high"));
    row(generation, QCoreApplication::translate("AgentSettingsPage", "思考强度"), m_reasoningEffort,
        Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage",
                                    "适用于支持推理的模型（如 o3、o4-mini、deepseek-reasoner），"
                                    "其他模型请选择「不发送」。"));

    // #389：图片输入。自动 = 向接口要结论（模型列表自己声明的，或发一张 2×2 像素图实测一次）；
    // 用户声明优先。内置目录的标记只当提示，不拿它拦人。
    m_imageInput = new QComboBox(content);
    m_imageInput->setObjectName(QStringLiteral("agentImageInputCombo"));
    m_imageInput->addItem(QCoreApplication::translate("AgentSettingsPage", "自动"), QStringLiteral("auto"));
    m_imageInput->addItem(QCoreApplication::translate("AgentSettingsPage", "支持"), QStringLiteral("yes"));
    m_imageInput->addItem(QCoreApplication::translate("AgentSettingsPage", "不支持"), QStringLiteral("no"));
    m_imageSupportNote = captionLabel(content, QStringLiteral("agentImageSupportNote"));
    m_imageSupportNote->hide();
    row(generation, QCoreApplication::translate("AgentSettingsPage", "图片输入"),
        fieldWithNote(content, m_imageInput, m_imageSupportNote), Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage",
                                    "「自动」会向接口确认该模型是否支持图片（依据模型列表中的声明，"
                                    "或发送一张小图检测一次）；也可以在此直接指定。"));

    // ---------- 联网：搜索服务 ----------
    SettingsGroup *web = addGroup(QCoreApplication::translate("AgentSettingsPage", "联网"));
    m_webService = new QComboBox(content);
    m_webService->setObjectName(QStringLiteral("agentWebServiceCombo"));
    m_webService->setMaxVisibleItems(16);
    row(web, QCoreApplication::translate("AgentSettingsPage", "搜索服务"), m_webService, Placement::Column,
        QCoreApplication::translate("AgentSettingsPage",
                                    "联网查找资料时使用。「自动」无需密钥，服务不可用时自动更换。"));
    m_webSecret = new AgentSecretEdit(content);
    m_webSecret->lineEdit()->setObjectName(QStringLiteral("agentWebKeyEdit"));
    m_webSecret->revealButton()->setObjectName(QStringLiteral("agentWebKeyRevealButton"));
    m_webKeyNote = captionLabel(content, QStringLiteral("agentWebKeyNote"));
    // 和「关于」页的外链同一种写法：键盘可聚焦，点开交给系统浏览器。
    m_webKeyLink = new QLabel(content);
    m_webKeyLink->setObjectName(QStringLiteral("agentWebKeyLink"));
    m_webKeyLink->setTextFormat(Qt::RichText);
    m_webKeyLink->setFont(m_webKeyNote->font());
    m_webKeyLink->setOpenExternalLinks(true);
    m_webKeyLink->setTextInteractionFlags(Qt::TextBrowserInteraction);
    m_webKeyLink->setFocusPolicy(Qt::StrongFocus);
    m_webKeyLink->setAccessibleName(QCoreApplication::translate("AgentSettingsPage", "申请密钥"));
    m_webClearKey = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "清除已存密钥"), content);
    m_webClearKey->setObjectName(QStringLiteral("agentWebClearKeyButton"));
    Theme::markButton(m_webClearKey, Theme::ButtonKind::Ghost);
    m_webKeyRow = row(web, QCoreApplication::translate("AgentSettingsPage", "搜索服务密钥"),
                      fieldWithNote(content, m_webSecret, m_webKeyNote, {m_webKeyLink, m_webClearKey}),
                      Placement::Wide);
    m_searxng = new QLineEdit(content);
    m_searxng->setObjectName(QStringLiteral("agentSearxngEdit"));
    m_searxng->setPlaceholderText(QStringLiteral("https://searx.example.com"));
    InputSizing::longValue(m_searxng, "网址：路径长度不定");  // i18n-ignore
    m_searxngRow = row(web, QCoreApplication::translate("AgentSettingsPage", "SearXNG 地址"), m_searxng,
                       Placement::Wide, QCoreApplication::translate("AgentSettingsPage", "实例须启用 JSON 输出格式。"));

    // ---------- 游戏内提问（#204） ----------
    SettingsGroup *inGame = addGroup(QCoreApplication::translate("AgentSettingsPage", "游戏中"));
    m_gameAskToggle = toggle("agentGameAskToggle", false);
    row(inGame, QCoreApplication::translate("AgentSettingsPage", "游戏内提问"), m_gameAskToggle, Placement::Natural,
        QCoreApplication::translate("AgentSettingsPage",
                                    "启动游戏时自动下载并附带 WTFML Bridge 模组，在游戏中输入 /wtf 或按「`」键提问。"
                                    "按键可在游戏的「按键绑定」中修改。"),
        QCoreApplication::translate("AgentSettingsPage",
                                    "支持 Fabric 1.20.1、1.21.1、26.2，Forge 1.20.1，NeoForge 1.21.1。"));
    {
        // 拖动就生效、就存，不等「保存」：同一个值在游戏里还能用 Ctrl + 滚轮改。
        auto *slider = new QSlider(Qt::Horizontal, content);
        slider->setObjectName(QStringLiteral("agentGameHudScaleSlider"));
        slider->setRange(GameHudPercent::kMin, GameHudPercent::kMax);
        slider->setSingleStep(GameHudPercent::kStep);
        slider->setPageStep(2 * GameHudPercent::kStep);
        WheelGuard::install(slider);
        auto *value = new QLabel(content);
        value->setObjectName(QStringLiteral("agentGameHudScaleValue"));
        const auto show = [slider, value](int percent) {
            slider->setValue(percent);
            value->setText(QStringLiteral("%1%").arg(percent));
        };
        show(HudScale::gamePercent());
        connect(slider, &QSlider::valueChanged, slider, [show](int at) {
            HudScale::setGamePercent(at);
            show(HudScale::gamePercent());  // 停在档位上
        });
        connect(HudScale::watch(), &HudScale::Watch::gamePercentChanged, slider, show);
        row(inGame, QCoreApplication::translate("AgentSettingsPage", "游戏内 HUD 大小"),
            SettingsParts::sliderWithValue(slider, value, content), Placement::Column,
            QCoreApplication::translate("AgentSettingsPage", "在游戏中将鼠标移到 HUD 上，按住 Ctrl 滚动滚轮也可调节。"));
    }

    // ---------- 隐私 ----------
    SettingsGroup *privacy = addGroup(QCoreApplication::translate("AgentSettingsPage", "隐私"));
    m_strict = toggle("agentEgressStrictCheck", false);
    row(privacy, QCoreApplication::translate("AgentSettingsPage", "严格模式"), m_strict, Placement::Natural,
        QCoreApplication::translate("AgentSettingsPage", "关闭自动读取，发送前显示将发送的内容。"));
    m_privacy = captionLabel(content, QStringLiteral("agentPrivacyText"));
    row(privacy, QCoreApplication::translate("AgentSettingsPage", "发送内容"), m_privacy, Placement::Wide);

    // ---------- 高级：协议适配（默认收起） ----------
    m_advanced = new ExpandSection(QCoreApplication::translate("AgentSettingsPage", "高级"), content);
    m_advanced->setObjectName(QStringLiteral("agentAdvancedGroup"));
    // ---------- 诊断 ----------
    SettingsGroup *tools = addGroup(QCoreApplication::translate("AgentSettingsPage", "诊断"));
    m_diagnoseToggle = toggle("agentDiagnoseCommandsToggle", false);
    row(tools, QCoreApplication::translate("AgentSettingsPage", "允许诊断命令"), m_diagnoseToggle, Placement::Natural,
        QCoreApplication::translate("AgentSettingsPage", "默认关闭。开启后可执行固定诊断命令（java -version、ping、nslookup、netstat -ano 等），每次均须确认；不开放任意命令。"));
    m_repairCasesToggle = toggle("agentRepairCasesToggle", false);
    row(tools, QCoreApplication::translate("AgentSettingsPage", "记住修复病例"), m_repairCasesToggle,
        Placement::Natural,
        QCoreApplication::translate("AgentSettingsPage",
                                    "默认关闭。打开后把「症状、改动、验证结果」记在本机，"
                                    "下次遇到同类崩溃时按成功率排序提示；只记结构化字段，"
                                    "不保存日志原文，也不额外外发。"));

    form->addWidget(m_advanced);
    // ---------- 高级：手调参数（一般不用动） ----------
    {
        SettingsGroup *tuning =
            new SettingsGroup(QCoreApplication::translate("AgentSettingsPage", "上下文与采样"), m_advanced);
        m_advanced->bodyLayout()->addWidget(tuning);
        constexpr int kGenerationDigits = 8;
        m_contextWindow = new QSpinBox(content);
        InputSizing::shortValue(m_contextWindow, kGenerationDigits);
        m_contextWindow->setObjectName(QStringLiteral("agentContextWindowSpin"));
        m_contextWindow->setRange(kContextWindowMin, kContextWindowMax);
        m_contextWindow->setSingleStep(1024);
        m_contextWindow->setValue(32768);
        row(tuning, QCoreApplication::translate("AgentSettingsPage", "上下文长度"), m_contextWindow,
            Placement::Natural, QString(),
            QCoreApplication::translate("AgentSettingsPage",
                                        "选择模型后按该模型的上限自动填写，可手动修改。"));
        m_maxOutput = new QSpinBox(content);
        InputSizing::shortValue(m_maxOutput, kGenerationDigits);
        m_maxOutput->setObjectName(QStringLiteral("agentMaxOutputSpin"));
        m_maxOutput->setRange(kMaxOutputMin, kMaxOutputMax);
        m_maxOutput->setValue(kDefaultOutput);
        row(tuning, QCoreApplication::translate("AgentSettingsPage", "单次最多输出"), m_maxOutput,
            Placement::Natural, QString(),
            QCoreApplication::translate("AgentSettingsPage", "单条回答的最大 token 数。"));
        m_temperature = new QDoubleSpinBox(content);
        InputSizing::shortValue(m_temperature, kGenerationDigits);
        m_temperature->setObjectName(QStringLiteral("agentTemperatureSpin"));
        m_temperature->setRange(0.0, 2.0);
        m_temperature->setSingleStep(0.1);
        m_temperature->setValue(0.7);
        row(tuning, QCoreApplication::translate("AgentSettingsPage", "温度"), m_temperature,
            Placement::Natural, QString(),
            QCoreApplication::translate("AgentSettingsPage", "越低回答越稳定，越高越发散。排查问题建议 0.3~0.7。"));
        m_timeout = new QSpinBox(content);
        InputSizing::shortValue(m_timeout, kGenerationDigits);
        m_timeout->setObjectName(QStringLiteral("agentTimeoutSpin"));
        m_timeout->setRange(5, 600);
        m_timeout->setValue(120);
        m_timeout->setSuffix(QCoreApplication::translate("AgentSettingsPage", " 秒"));
        row(tuning, QCoreApplication::translate("AgentSettingsPage", "等待超时"), m_timeout, Placement::Natural);
    }
    auto *protocol = new SettingsGroup(QCoreApplication::translate("AgentSettingsPage", "协议适配"), m_advanced);
    m_advanced->bodyLayout()->addWidget(protocol);
    m_authMode = new QComboBox(content);
    m_authMode->setObjectName(QStringLiteral("agentAuthModeCombo"));
    m_authMode->addItem(QCoreApplication::translate("AgentSettingsPage", "Bearer 令牌"), QStringLiteral("bearer"));
    m_authMode->addItem(QCoreApplication::translate("AgentSettingsPage", "api-key 请求头"), QStringLiteral("api-key-header"));
    m_authMode->addItem(QCoreApplication::translate("AgentSettingsPage", "不认证（仅本机或局域网）"), QStringLiteral("none"));
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "认证方式"), m_authMode, Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage", "多数服务使用 Bearer；Azure 等服务使用 api-key 请求头。"));
    m_stream = toggle("agentStreamCheck", true);
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "流式输出"), m_stream, Placement::Natural, QString(),
        QCoreApplication::translate("AgentSettingsPage", "服务不支持 SSE 时关闭。"));
    m_maxTokensField = new QComboBox(content);
    m_maxTokensField->setObjectName(QStringLiteral("agentMaxTokensFieldCombo"));
    m_maxTokensField->addItem(QStringLiteral("max_tokens"), QStringLiteral("max_tokens"));
    m_maxTokensField->addItem(QStringLiteral("max_completion_tokens"), QStringLiteral("max_completion_tokens"));
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "输出上限字段"), m_maxTokensField, Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage", "新版 OpenAI 推理模型需使用 max_completion_tokens。"));
    m_systemRole = new QComboBox(content);
    m_systemRole->setObjectName(QStringLiteral("agentSystemRoleCombo"));
    m_systemRole->addItem(QStringLiteral("system"), QStringLiteral("system"));
    m_systemRole->addItem(QStringLiteral("developer"), QStringLiteral("developer"));
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "系统提示角色"), m_systemRole, Placement::Column);
    m_reasoningEcho = new QComboBox(content);
    m_reasoningEcho->setObjectName(QStringLiteral("agentReasoningEchoCombo"));
    m_reasoningEcho->addItem(QCoreApplication::translate("AgentSettingsPage", "只显示"), QStringLiteral("display-only"));
    m_reasoningEcho->addItem(QCoreApplication::translate("AgentSettingsPage", "回传给后续请求"), QStringLiteral("send-back"));
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "思考过程"), m_reasoningEcho, Placement::Column, QString(),
        QCoreApplication::translate("AgentSettingsPage", "是否将模型返回的思考过程带入下一轮请求。"));
    m_sendTemperature = toggle("agentSendTemperatureCheck", true);
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "发送温度参数"), m_sendTemperature, Placement::Natural, QString(),
        QCoreApplication::translate("AgentSettingsPage", "部分推理模型不接受 temperature，出错时请关闭。"));
    m_sendToolChoice = toggle("agentSendToolChoiceCheck", true);
    row(protocol, QCoreApplication::translate("AgentSettingsPage", "发送工具选择参数"), m_sendToolChoice, Placement::Natural, QString(),
        QCoreApplication::translate("AgentSettingsPage", "部分服务不接受 tool_choice，出错时请关闭。"));

    // ---------- 删除配置：危险操作单独一组，不和「保存」挤在一行 ----------
    SettingsGroup *manage = addGroup(QCoreApplication::translate("AgentSettingsPage", "当前配置"));
    m_deleteProfile = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "删除"), content);
    m_deleteProfile->setObjectName(QStringLiteral("agentDeleteProfileButton"));
    Theme::markButton(m_deleteProfile, Theme::ButtonKind::Danger);
    row(manage, QCoreApplication::translate("AgentSettingsPage", "删除此配置"), m_deleteProfile, Placement::Natural,
        QCoreApplication::translate("AgentSettingsPage", "连同已保存的密钥一并删除；会话记录保留。"));
    form->addStretch(1);

    // ---------- 底栏：测试结果 + 状态 + 测试连接 / 保存 ----------
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("agentSettingsFooter"));
    auto *footerLayout = new QVBoxLayout(footer);
    footerLayout->setContentsMargins(0, 10, 20, 16);
    footerLayout->setSpacing(6);
    m_testResult = captionLabel(footer, QStringLiteral("agentTestResultLabel"));
    m_testResult->hide();
    footerLayout->addWidget(m_testResult);
    m_status = captionLabel(footer, QStringLiteral("agentSettingsStatus"));
    m_status->hide();
    footerLayout->addWidget(m_status);
    auto *buttons = new QHBoxLayout;
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(10);
    m_test = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "测试连接"), footer);
    m_test->setObjectName(QStringLiteral("agentTestConnectionButton"));
    Theme::markButton(m_test, Theme::ButtonKind::Neutral);
    m_save = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "保存"), footer);
    m_save->setObjectName(QStringLiteral("agentSaveButton"));
    m_save->setDefault(true);
    Theme::markButton(m_save, Theme::ButtonKind::Primary);
    m_save->setMinimumWidth(96);
    buttons->addWidget(m_test);
    m_mcp = new QPushButton(QCoreApplication::translate("AgentSettingsPage", "MCP 服务器…"), this);
    m_mcp->setObjectName(QStringLiteral("agentSettingsMcpButton"));
    Theme::markButton(m_mcp, Theme::ButtonKind::Accent);
    buttons->addWidget(m_mcp);
    buttons->addStretch(1);
    buttons->addWidget(m_save);
    footerLayout->addLayout(buttons);
    // 底栏和表单同宽、同样居中（宽窗时「保存」落在表单右缘，不跑到窗口最右）。
    // 右边让出滚动条那一格：表单在视口里居中，视口比页窄这一格。
    footer->setMaximumWidth(SettingsParts::kFormMaxWidth + 20);
    auto *footerRow = new QHBoxLayout;
    footerRow->setContentsMargins(0, 0, Theme::scrollBarThickness(), 0);
    footerRow->addStretch(1);
    footerRow->addWidget(footer, 1000);
    footerRow->addStretch(1);
    root->addLayout(footerRow);

    connect(m_baseUrl, &QLineEdit::textChanged, this, [this] {
        // 切换服务会自动刷新模型列表，不能把前一个地址下手填的密钥带过去。
        if (!m_secret->text().isEmpty()) m_secret->clear();
        updateUrlPreview();
    });
    connect(m_strict, &QAbstractButton::toggled, this, [this] { updatePrivacyText(); });
    // 厂商 / 模型联动：换厂商就填地址、换清单；换模型就照目录填上下文与输出上限。
    connect(m_provider, &QComboBox::currentIndexChanged, this, [this](int) {
        if (m_applyingCatalog) return;
        m_availableModels.clear();
        m_limitsModel.clear();
        m_limitsFromInterface = false;
        m_limitsTouched = false;
        // 上一家的模型 id 换到新厂商多半无效：清掉选择，等新列表回来再选。
        m_manualModel = false;
        m_modelCombo->setCurrentIndex(-1);
        applyProviderDefaults(m_provider->currentData().toString(), true);
        // 地址没变（重选同一家、或手填的地址恰好一样）时 textChanged 不会响：
        // 这里显式排一次，保证换厂商之后一定去接口拉最新的模型列表。
        m_modelsDebounce->start();
    });
    connect(m_modelCombo, &QComboBox::currentIndexChanged, this,
            [this](int) { applyModelDefaults(m_modelCombo->currentData().toString()); });
    connect(m_modelEdit, &QLineEdit::textEdited, this, [this](const QString &text) { applyModelDefaults(text); });
    // 这两个框被用户亲手改过就不再被自动顶满覆盖；程序自己写值的那一段不算。
    connect(m_contextWindow, &QSpinBox::valueChanged, this, [this](int) {
        if (!m_applyingLimits) m_limitsTouched = true;
    });
    connect(m_maxOutput, &QSpinBox::valueChanged, this, [this](int) {
        if (!m_applyingLimits) m_limitsTouched = true;
    });
    connect(m_refreshModels, &QPushButton::clicked, this, [this] {
        m_modelsDebounce->stop();
        emit modelsRequested();
    });
    connect(m_manualToggle, &QPushButton::clicked, this, [this] {
        if (m_manualModel) {
            m_modelCombo->setCurrentIndex(m_modelCombo->findData(m_modelEdit->text().trimmed()));
            setManualModel(false);
        } else {
            m_modelEdit->setText(m_modelCombo->currentData().toString());
            setManualModel(true);
            m_modelEdit->setFocus();
        }
    });
    // 地址、密钥、认证方式一变就排一次自动拉取；停手 600ms 再发，免得每敲一个字发一次。
    m_modelsDebounce = new QTimer(this);
    m_modelsDebounce->setSingleShot(true);
    m_modelsDebounce->setInterval(600);
    connect(m_modelsDebounce, &QTimer::timeout, this, [this] {
        if (autoFetchReady()) {
            emit modelsRequested();
            return;
        }
        // 拉不了就把原因写出来：否则用户只看到一份内置清单，以为「模型列表不全」。
        // 只在「云端 https + 没密钥」这一种情况下说；地址不合法、或已经有一份拉到的列表时不插嘴。
        if (!m_availableModels.isEmpty()) return;
        const QUrl url(m_baseUrl->text().trimmed(), QUrl::StrictMode);
        if (!url.isValid() || url.host().isEmpty() || url.scheme() != QLatin1String("https")) return;
        if (m_secret->text().trimmed().isEmpty() && !m_secret->hasStoredKey()) {
            setModelsNote(QCoreApplication::translate("AgentSettingsPage",
                                                      "尚未填写 API Key，先显示内置清单；填好密钥后会自动获取最新模型列表。"),
                          false);
        }
    });
    connect(m_baseUrl, &QLineEdit::textChanged, m_modelsDebounce, qOverload<>(&QTimer::start));
    connect(m_secret, &AgentSecretEdit::textChanged, m_modelsDebounce, qOverload<>(&QTimer::start));
    connect(m_authMode, &QComboBox::currentIndexChanged, m_modelsDebounce, qOverload<>(&QTimer::start));
    // 图片输入实测：模型换得快（在下拉里连点）时只在停手后测一次；
    // 能不能测由控制器说了算（要地址合法、有密钥），页面只负责把「当前选中的模型变了」告诉它。
    m_probeDebounce = new QTimer(this);
    m_probeDebounce->setSingleShot(true);
    m_probeDebounce->setInterval(800);
    connect(m_probeDebounce, &QTimer::timeout, this, [this] {
        if (currentModelId().trimmed().isEmpty()) return;
        emit imageProbeRequested();
    });
    // 手改了地址：不再认这一家的清单，让用户自己拉或自己填。
    connect(m_baseUrl, &QLineEdit::editingFinished, this, [this] {
        const AgentCatalogProvider matched = AgentProviderCatalog::matchBaseUrl(m_baseUrl->text());
        if (matched.id.isEmpty() || matched.id == m_provider->currentData().toString()) return;
        m_applyingCatalog = true;
        m_provider->setCurrentIndex(qMax(0, m_provider->findData(matched.id)));
        m_applyingCatalog = false;
    });
    connect(m_save, &QPushButton::clicked, this, &AgentSettingsPage::saveRequested);
    connect(m_test, &QPushButton::clicked, this, &AgentSettingsPage::testRequested);
    connect(m_mcp, &QPushButton::clicked, this, &AgentSettingsPage::mcpSettingsRequested);
    connect(m_clearKeyButton, &QPushButton::clicked, this, [this] {
        m_clearKey = true;
        m_secret->clear();
        m_secret->setStoredKey(false);
        m_storage->setText(QCoreApplication::translate("AgentSettingsPage", "保存后清除已存密钥。"));
        m_clearKeyButton->hide();
        setStatus(QCoreApplication::translate("AgentSettingsPage", "仅在点击「保存」后清除已保存的凭据。"));
        emit clearKeyRequestedSignal();
    });
    connect(m_secret, &AgentSecretEdit::textChanged, this, [this] {
        if (!m_secret->text().isEmpty()) m_clearKey = false;
    });
    connect(m_webService, &QComboBox::currentIndexChanged, this, [this] { updateWebSearchRows(); });
    connect(m_webSecret, &AgentSecretEdit::textChanged, this, [this] {
        const QString key = m_webSecret->text().trimmed();
        if (key == m_webKeys.value(webSearchService())) return;  // 换服务时程序放回来的草稿
        if (key.isEmpty()) {
            m_webKeys.remove(webSearchService());
        } else {
            m_webKeys.insert(webSearchService(), key);
        }
        updateWebSearchRows(false);
    });
    connect(m_webClearKey, &QPushButton::clicked, this, [this] {
        m_webKeys.insert(webSearchService(), QString());
        updateWebSearchRows();
    });
    connect(m_deleteProfile, &QPushButton::clicked, this, &AgentSettingsPage::deleteProfileRequested);
    connect(m_authMode, &QComboBox::currentIndexChanged, this, [this] { updateKeyNote(); });
    m_secret->setStoredKey(false);
    m_clearKeyButton->hide();
    updateUrlPreview();
    updatePrivacyText();
    refreshModelCombo();
}

void AgentSettingsPage::updateKeyNote() {
    // 已存 / 待清除那两句照旧；只有「还没存」时按认证方式说：不认证时根本用不到密钥，
    // 再说「还没保存密钥，填好后点保存」会让人以为非填不可。
    if (m_clearKey || m_secret->hasStoredKey()) return;
    const bool none = m_authMode->currentData().toString() == QLatin1String("none");
    m_storage->setText(none ? QCoreApplication::translate("AgentSettingsPage", "认证方式为「不认证」，无需 API "
                                                                               "Key，留空即可。")
                            : QCoreApplication::translate("AgentSettingsPage", "尚未保存密钥。填写后选择「保存」。"));
    m_secret->lineEdit()->setPlaceholderText(none ? QCoreApplication::translate("AgentSettingsPage", "不认证，可留空")
                                                  : QCoreApplication::translate("AgentSettingsPage", "尚未保存 API Key"));
}

void AgentSettingsPage::updatePrivacyText() {
    if (!m_privacyOverride.isEmpty()) {
        m_privacy->setText(m_privacyOverride);
        return;
    }
    // 边界照 docs/features/AGENT.md §5.6.2（D11）：标准模式自动读脱敏日志 / 最新崩溃报告 / 关联实例的版本信息，
    // 其余文件逐次确认；严格模式把自动那一列也改成逐次确认。凭据两种模式都不发。
    const QString what = m_strict->isChecked()
        ? QCoreApplication::translate("AgentSettingsPage", "首条消息不自动附加实例概况。可在实例菜单预览并加入输入框。读取日志、崩溃报告或文件前须逐次确认。")
        : QCoreApplication::translate("AgentSettingsPage", "发送输入的文字，以及关联实例的日志末尾、最新崩溃报告和版本信息。发送前移除账号信息。读取配置及其他文件前须确认。");
    m_privacy->setText(what + QLatin1Char('\n') +
                       QCoreApplication::translate("AgentSettingsPage", "账号令牌、API 密钥等凭据永远不会发"
                                                                        "送。云端服务商如何保存对话由其自行"
                                                                        "决定；WTFML 不收集使用数据。"));
}

void AgentSettingsPage::updateUrlPreview() {
    QString base = m_baseUrl->text().trimmed();
    while (base.endsWith(QLatin1Char('/'))) base.chop(1);
    m_urlPreview->setText(base.isEmpty()
                              ? QCoreApplication::translate("AgentSettingsPage", "填写服务商提供的地址，"
                                                                                 "一般以 /v1 结尾；"
                                                                                 "实际请求发送至 <地址>/chat"
                                                                                 "/completions")
                              : QCoreApplication::translate("AgentSettingsPage",
                                                            "实际请求发送至 %1/chat/completions")
                                    .arg(base));
}

void AgentSettingsPage::setProfile(const AgentView::ProviderDraft &profile, bool hasStoredKey,
                                   const QString &storageBackend) {
    m_profileId = profile.id;
    m_name->setText(profile.name);
    m_baseUrl->setText(profile.baseUrl);
    // 先把已存的模型 id 放进输入框，refreshModelCombo() 再决定是在列表里选中它还是留在手填。
    m_modelEdit->setText(profile.model);
    m_manualModel = true;
    m_contextWindow->setValue(profile.contextWindow);
    m_maxOutput->setValue(profile.maxOutput);
    m_temperature->setValue(profile.temperature);
    m_timeout->setValue(profile.timeoutSec);
    {
        // 老配置没有 providerId：按地址反查，查得到就顺手把厂商选上（模型下拉也就有清单了）。
        QString providerId = profile.providerId;
        if (providerId.isEmpty()) providerId = AgentProviderCatalog::matchBaseUrl(profile.baseUrl).id;
        m_applyingCatalog = true;
        m_provider->setCurrentIndex(qMax(0, m_provider->findData(providerId)));
        m_applyingCatalog = false;
        refreshModelCombo();
    }
    m_reasoningEffort->setCurrentIndex(qMax(0, m_reasoningEffort->findData(profile.reasoningEffort)));
    m_imageInput->setCurrentIndex(qMax(0, m_imageInput->findData(profile.imageInput)));
    m_authMode->setCurrentIndex(qMax(0, m_authMode->findData(profile.authMode)));
    m_stream->setChecked(profile.stream);
    m_maxTokensField->setCurrentIndex(qMax(0, m_maxTokensField->findData(profile.maxTokensField)));
    m_systemRole->setCurrentIndex(qMax(0, m_systemRole->findData(profile.systemRole)));
    m_reasoningEcho->setCurrentIndex(qMax(0, m_reasoningEcho->findData(profile.reasoningEcho)));
    m_sendTemperature->setChecked(profile.sendTemperature);
    m_sendToolChoice->setChecked(profile.sendToolChoice);
    m_secret->clear();
    m_secret->setStoredKey(hasStoredKey);
    m_clearKey = false;
    m_limitsTouched = profile.modelLimitsManual;
    m_limitsFromInterface = profile.modelLimitsFromInterface;
    m_limitsModel = profile.model;
    m_storage->setText(hasStoredKey
                           ? storedKeyText(storageBackend)
                           : QCoreApplication::translate("AgentSettingsPage", "尚未保存密钥。填写后选择「保存」。"));
    m_clearKeyButton->setVisible(hasStoredKey);
    updateKeyNote();
    updateUrlPreview();
    m_modelsDebounce->start();  // 打开已配好的设置页也拉一次
    if (m_probeDebounce != nullptr) m_probeDebounce->start();  // 图片输入也去接口问一次
}

AgentView::ProviderDraft AgentSettingsPage::profile() const {
    AgentView::ProviderDraft profile;
    profile.id = m_profileId.isEmpty() ? QStringLiteral("default") : m_profileId;
    profile.name = m_name->text().trimmed().isEmpty() ? QCoreApplication::translate("AgentSettingsPage", "默认模型服务")
                                                      : m_name->text().trimmed();
    profile.baseUrl = m_baseUrl->text().trimmed();
    profile.model = currentModelId();
    profile.contextWindow = m_contextWindow->value();
    profile.maxOutput = m_maxOutput->value();
    profile.modelLimitsManual = m_limitsTouched;
    profile.modelLimitsFromInterface = m_limitsFromInterface && !m_limitsTouched;
    profile.temperature = m_temperature->value();
    profile.timeoutSec = m_timeout->value();
    profile.providerId = m_provider->currentData().toString();
    profile.reasoningEffort = m_reasoningEffort->currentData().toString();
    profile.imageInput = m_imageInput != nullptr ? m_imageInput->currentData().toString()
                                                 : QStringLiteral("auto");
    profile.authMode = m_authMode->currentData().toString();
    profile.stream = m_stream->isChecked();
    profile.maxTokensField = m_maxTokensField->currentData().toString();
    profile.systemRole = m_systemRole->currentData().toString();
    profile.reasoningEcho = m_reasoningEcho->currentData().toString();
    profile.sendTemperature = m_sendTemperature->isChecked();
    profile.sendToolChoice = m_sendToolChoice->isChecked();
    return profile;
}

QString AgentSettingsPage::apiKey() const { return m_secret->text().trimmed(); }

void AgentSettingsPage::applyProviderDefaults(const QString &providerId, bool fillUrl) {
    const AgentCatalogProvider provider = AgentProviderCatalog::find(providerId);
    if (provider.id.isEmpty()) return;
    m_applyingCatalog = true;
    if (fillUrl && !provider.baseUrl.isEmpty()) m_baseUrl->setText(provider.baseUrl);
    m_authMode->setCurrentIndex(qMax(0, m_authMode->findData(provider.authMode)));
    m_applyingCatalog = false;
    m_catalogNote->setText(provider.note);
    m_catalogNote->setVisible(!provider.note.isEmpty());
    refreshModelCombo();
    updateUrlPreview();
}

QString AgentSettingsPage::currentModelId() const {
    return m_manualModel ? m_modelEdit->text().trimmed() : m_modelCombo->currentData().toString();
}

std::optional<bool> AgentSettingsPage::declaredImageSupport(const QString &modelId) const {
    return liveModel(modelId).supportsImages;
}

void AgentSettingsPage::setManualModel(bool manual) {
    m_manualModel = manual;
    m_modelCombo->setVisible(!manual);
    m_modelEdit->setVisible(manual);
    m_manualToggle->setText(manual ? QCoreApplication::translate("AgentSettingsPage", "从列表选择")
                                   : QCoreApplication::translate("AgentSettingsPage", "手动填写"));
    // 列表是空的就没有「从列表选择」可回。
    m_manualToggle->setVisible(!manual || m_modelCombo->count() > 0);
}

bool AgentSettingsPage::autoFetchReady() const {
    const QString text = m_baseUrl->text().trimmed();
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty()) return false;
    const bool local = AgentProviderCatalog::isLocalBaseUrl(text);
    const bool schemeOk = url.scheme() == QLatin1String("https") ||
                          (url.scheme() == QLatin1String("http") && local);
    if (!schemeOk) return false;
    // 本机服务多半不校验密钥，没密钥也拉；云端要有密钥（填了或存过）才拉，免得每次都是 401。
    return local || m_authMode->currentData().toString() == QLatin1String("none") ||
           !m_secret->text().trimmed().isEmpty() || (m_secret->hasStoredKey() && !m_clearKey);
}

void AgentSettingsPage::refreshModelCombo() {
    const QString providerId = m_provider->currentData().toString();
    const QString target = currentModelId();
    m_applyingCatalog = true;
    m_modelCombo->clear();
    QStringList ids;
    if (!m_availableModels.isEmpty()) {
        for (const AgentView::ModelInfo &model : m_availableModels) ids.append(model.id);
        // 正在用的模型如果接口没列出来（列表变了、或者网关只列了一部分），补一条进去：
        // 选中的东西不能因为一次刷新就从下拉里消失。手填模式不补 —— 那是在用户自己打字。
        if (!m_manualModel && !target.isEmpty() && !ids.contains(target)) ids.prepend(target);
    } else {
        for (const AgentCatalogModel &model : AgentProviderCatalog::find(providerId).models) {
            ids.append(model.id);
        }
    }
    for (const QString &id : ids) {
        const AgentCatalogModel entry = AgentProviderCatalog::findModel(providerId, id);
        const AgentView::ModelInfo live = liveModel(id);
        const int contextWindow = limitsFor(id).contextWindow;
        QString label;
        if (!live.name.isEmpty()) {
            label = QStringLiteral("%1 · %2").arg(live.name, id);
        } else if (!entry.name.isEmpty()) {
            label = QStringLiteral("%1 · %2").arg(entry.name, id);
        } else if (contextWindow > 0) {
            label = QStringLiteral("%1 · %2K").arg(id, QString::number(contextWindow / 1024));
        } else {
            label = id;
        }
        m_modelCombo->addItem(label, id);
    }
    const int index = target.isEmpty() ? -1 : m_modelCombo->findData(target);
    m_modelCombo->setCurrentIndex(index);
    m_applyingCatalog = false;
    // 列表里有当前模型（或还没选、列表非空）就用下拉；否则留在手填，保住已填的 id。
    if (index >= 0 || (target.isEmpty() && m_modelCombo->count() > 0)) {
        setManualModel(false);
    } else {
        m_modelEdit->setText(target);
        setManualModel(true);
    }
}

AgentView::ModelInfo AgentSettingsPage::liveModel(const QString &modelId) const {
    for (const AgentView::ModelInfo &model : m_availableModels) {
        if (model.id == modelId) return model;  // 模型 id 区分大小写
    }
    return {};
}

AgentSettingsPage::ModelLimits AgentSettingsPage::limitsFor(const QString &modelId) const {
    ModelLimits limits;
    const AgentView::ModelInfo live = liveModel(modelId);
    const QString providerId = m_provider->currentData().toString();
    AgentCatalogModel entry = AgentProviderCatalog::findModel(providerId, modelId);
    if (entry.id.isEmpty()) entry = AgentProviderCatalog::findModelAnywhere(modelId);

    // 有效窗口优先接口，其次内置清单。接口只给输出、没给窗口时，按既有契约不采用那份输出。
    const bool windowFromInterface = live.contextWindow >= kContextWindowMin &&
                                     live.contextWindow <= kContextWindowMax;
    limits.contextWindow = windowFromInterface ? live.contextWindow : entry.contextWindow;
    limits.fromInterface = windowFromInterface;
    if (limits.contextWindow <= 0) return limits;  // 无已知窗口：两个框都不动。

    // 输出严格小于窗口：接口给的优先；缺失/无效时回落与窗口兼容的目录值；仍无才保守默认。
    if (windowFromInterface && live.maxOutput >= kMaxOutputMin &&
        live.maxOutput <= kMaxOutputMax && live.maxOutput < limits.contextWindow) {
        limits.maxOutput = live.maxOutput;
    } else if (entry.maxOutput >= kMaxOutputMin && entry.maxOutput <= kMaxOutputMax &&
               entry.maxOutput < limits.contextWindow) {
        limits.maxOutput = entry.maxOutput;
    } else {
        limits.maxOutput = qMin(kDefaultOutput, limits.contextWindow - 1);
    }
    return limits;
}

void AgentSettingsPage::applyModelDefaults(const QString &modelId) {
    if (m_applyingCatalog) return;
    if (modelId.trimmed().isEmpty()) {
        m_modelInfo->hide();
        return;
    }
    // 选中的模型变了：排一次图片输入实测（控制器自己决定要不要真发、结果缓存在它那边）。
    if (m_probeDebounce != nullptr) m_probeDebounce->start();
    const QString providerId = m_provider->currentData().toString();
    AgentCatalogModel entry = AgentProviderCatalog::findModel(providerId, modelId);
    if (entry.id.isEmpty()) entry = AgentProviderCatalog::findModelAnywhere(modelId);
    ModelLimits limits = limitsFor(modelId);
    if (modelId != m_limitsModel) {
        m_limitsModel = modelId;
        m_limitsTouched = false;
        m_limitsFromInterface = false;
    }
    // 手改过这两个框，或接口之前给过上限、这次回落的目录没有：只刷新说明，不动数值与来源标记。
    const bool applyValues = !m_limitsTouched && !(m_limitsFromInterface && !limits.fromInterface);
    if (!m_limitsTouched && m_limitsFromInterface && !limits.fromInterface) {
        limits = {m_contextWindow->value(), m_maxOutput->value(), true};
    }
    if (applyValues) {
        // 上下文与输出上限照模型能力顶满（这就是「顶满模型上限」那一条）：接口给的值优先，
        // 内置清单兜底、输出仍拿不到才回保守默认。换了模型就重新顶满，所以这里把「手改过」清掉。
        m_applyingLimits = true;
        if (limits.contextWindow > 0) m_contextWindow->setValue(limits.contextWindow);
        if (limits.maxOutput > 0) m_maxOutput->setValue(limits.maxOutput);
        m_applyingLimits = false;
        m_limitsFromInterface = limits.fromInterface;
        if (!entry.id.isEmpty() && !entry.supportsReasoning &&
            m_reasoningEffort->currentData().toString().isEmpty() == false) {
            // 换了目录里标了不支持推理的模型：回到「不发送」，免得服务端拒请求。
            // 目录里没有的模型（只有接口给了上限）不知道支不支持，照旧不动。
            m_reasoningEffort->setCurrentIndex(0);
        }
    }
    // 说明始终跟着当前模型刷新：手调过也不跳过，只是不覆盖数值与来源标记。
    if (limits.contextWindow <= 0) {
        m_modelInfo->hide();
        return;
    }
    QString text =
        limits.fromInterface
            ? (entry.supportsReasoning
                   ? QCoreApplication::translate("AgentSettingsPage",
                                                 "上下文上限 %1 token（来自接口），支持思考强度。")
                         .arg(limits.contextWindow)
                   : QCoreApplication::translate("AgentSettingsPage", "上下文上限 %1 token（来自接口）。")
                         .arg(limits.contextWindow))
            : (entry.supportsReasoning
                   ? QCoreApplication::translate("AgentSettingsPage",
                                                 "上下文上限 %1 token（来自内置清单），支持思考强度。")
                         .arg(limits.contextWindow)
                   : QCoreApplication::translate("AgentSettingsPage",
                                                 "上下文上限 %1 token（来自内置清单）。")
                         .arg(limits.contextWindow));
    if (limits.maxOutput > 0) {
        text += QLatin1Char(' ') +
                QCoreApplication::translate("AgentSettingsPage", "单次输出上限 %1 token。")
                    .arg(limits.maxOutput);
    }
    m_modelInfo->setText(text);
    m_modelInfo->setVisible(true);
}

void AgentSettingsPage::setAvailableModels(const QList<AgentView::ModelInfo> &models) {
    m_availableModels = models;
    refreshModelCombo();
    if (!models.isEmpty()) {
        setModelsNote(QCoreApplication::translate("AgentSettingsPage", "已获取 %1 个模型。").arg(models.size()),
                      false);
    }
    // 接口把上限给出来了：当前模型在列表里就按它顶满。本次打开设置页后手改过那两个框就不动，
    // 免得刚调好的值被后到的回包冲掉。
    applyModelDefaults(currentModelId());
}

void AgentSettingsPage::setModelsError(const QString &reason) {
    m_availableModels.clear();
    refreshModelCombo();
    applyModelDefaults(currentModelId());
    QString text = QCoreApplication::translate("AgentSettingsPage", "未能获取模型列表。%1").arg(reason);
    if (m_modelCombo->count() > 0) text += QCoreApplication::translate("AgentSettingsPage", "已显示内置清单。");
    setModelsNote(text, true);
}

void AgentSettingsPage::setModelsNote(const QString &text, bool error) {
    m_modelNote->setText(text);
    setTone(m_modelNote, error ? Tone::Error : Tone::Plain);
    m_modelNote->setVisible(!text.isEmpty());
}

void AgentSettingsPage::setStatus(const QString &text, bool error) {
    m_status->setText(text);
    setTone(m_status, error ? Tone::Error : Tone::Plain);
    m_status->setVisible(!text.isEmpty());
}

void AgentSettingsPage::setTestResult(const QString &text, bool ok) {
    m_testResult->setText(text);
    setTone(m_testResult, ok ? Tone::Ok : Tone::Error);
    m_testResult->setVisible(!text.isEmpty());
}

void AgentSettingsPage::setPrivacyText(const QString &text) {
    m_privacyOverride = text;
    updatePrivacyText();
}

void AgentSettingsPage::setWebSearch(const QList<AgentView::WebSearchService> &services, const QString &serviceId,
                                     const QString &endpoint) {
    m_webServices = services;
    m_webKeys.clear();
    m_searxng->setText(endpoint);
    {
        const QSignalBlocker blocker(m_webService);
        m_webService->clear();
        for (const AgentView::WebSearchService &service : services) m_webService->addItem(service.name, service.id);
        m_webService->setCurrentIndex(qMax(0, m_webService->findData(serviceId)));  // 不认识的按「自动」算
    }
    updateWebSearchRows();
}

QString AgentSettingsPage::webSearchService() const { return m_webService->currentData().toString(); }

QString AgentSettingsPage::webSearchEndpoint() const { return m_searxng->text().trimmed(); }

AgentView::WebSearchService AgentSettingsPage::currentWebService() const {
    return m_webServices.value(m_webService->currentIndex());
}

bool AgentSettingsPage::webSearchKeyMissing() const {
    const AgentView::WebSearchService service = currentWebService();
    if (!service.keyRequired) return false;
    const auto change = m_webKeys.constFind(service.id);
    return change != m_webKeys.constEnd() ? change->isEmpty() : !service.hasKey;
}

void AgentSettingsPage::updateWebSearchRows(bool refill) {
    const AgentView::WebSearchService service = currentWebService();
    const auto change = m_webKeys.constFind(service.id);
    const bool cleared = change != m_webKeys.constEnd() && change->isEmpty();
    const bool stored = service.hasKey && !cleared;
    setStatus(QString());  // 换了服务或改了密钥，上次「尚未填写…」那句就过时了
    if (refill) m_webSecret->setText(m_webKeys.value(service.id));  // 只有这次填的，已存的不回显
    m_webSecret->setStoredKey(stored);
    if (!stored && !service.keyRequired) {
        m_webSecret->lineEdit()->setPlaceholderText(QCoreApplication::translate("AgentSettingsPage", "可留空"));
    }
    m_webKeyNote->setText(
        cleared              ? QCoreApplication::translate("AgentSettingsPage", "保存后清除已存密钥。")
        : stored             ? storedKeyText(service.keyBackend)
        : service.keyRequired ? QCoreApplication::translate("AgentSettingsPage", "尚未保存密钥。填写后选择「保存」。")
                              : QCoreApplication::translate("AgentSettingsPage", "可不填写，使用该服务的免费额度。"));
    m_webKeyLink->setText(QStringLiteral("<a href=\"%1\">%2</a>")
                              .arg(service.keyUrl.toHtmlEscaped(),
                                   QCoreApplication::translate("AgentSettingsPage", "申请密钥").toHtmlEscaped()));
    m_webKeyLink->setToolTip(service.keyUrl);
    m_webClearKey->setVisible(stored);
    m_webKeyRow->setVisible(!service.keyUrl.isEmpty());
    m_searxngRow->setVisible(service.id == QLatin1String("searxng"));
}

void AgentSettingsPage::setDiagnoseCommands(bool enabled) {
    if (m_diagnoseToggle != nullptr) m_diagnoseToggle->setChecked(enabled);
}

bool AgentSettingsPage::diagnoseCommands() const {
    return m_diagnoseToggle != nullptr && m_diagnoseToggle->isChecked();
}

void AgentSettingsPage::setRepairCases(bool enabled) {
    if (m_repairCasesToggle != nullptr) m_repairCasesToggle->setChecked(enabled);
}

void AgentSettingsPage::setGameAsk(bool enabled) {
    if (m_gameAskToggle != nullptr) m_gameAskToggle->setChecked(enabled);
}

bool AgentSettingsPage::gameAsk() const {
    return m_gameAskToggle != nullptr && m_gameAskToggle->isChecked();
}

bool AgentSettingsPage::repairCases() const {
    return m_repairCasesToggle != nullptr && m_repairCasesToggle->isChecked();
}

void AgentSettingsPage::setStrictEgress(bool strict) { m_strict->setChecked(strict); }
bool AgentSettingsPage::strictEgress() const { return m_strict->isChecked(); }

QString AgentSettingsPage::imageInput() const {
    return m_imageInput != nullptr ? m_imageInput->currentData().toString() : QStringLiteral("auto");
}

void AgentSettingsPage::setImageInput(const QString &value) {
    if (m_imageInput == nullptr) return;
    m_imageInput->setCurrentIndex(qMax(0, m_imageInput->findData(value)));
}

void AgentSettingsPage::setImageSupportNote(const QString &text) {
    if (m_imageSupportNote == nullptr) return;
    m_imageSupportNote->setText(text);
    m_imageSupportNote->setVisible(!text.isEmpty());
}
