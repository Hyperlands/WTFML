#include "PresetEditorPage.hpp"
#include <QCoreApplication>
#include "InputSizing.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"
#include "PresetModEditor.hpp"
#include "PresetOptionsEditor.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"
#include "VersionTreeDelegate.hpp"
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QDir>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QStackedWidget>
#include <QTableWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>

namespace {
const QStringList parts{"gameSettings", "mods", "resourcePacks", "dataPacks", "shaderPacks"};
QPushButton *button(const QString &text, QWidget *parent, QBoxLayout *layout,
                    Theme::ButtonKind kind = Theme::ButtonKind::Neutral) {
    auto *b = new QPushButton(text, parent);
    Theme::markButton(b, kind);
    b->setAutoDefault(false);
    layout->addWidget(b);
    return b;
}
QString packLabel(const QJsonObject &item) {
    const QString stored = QFileInfo(item.value("path").toString()).fileName();
    QString name = item.value("displayName").toString(stored);
    if (!item.contains("displayName")) {
        static const QRegularExpression storagePrefix(QStringLiteral("^(?:[0-9a-fA-F]{12}|[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12})-"));
        name.remove(storagePrefix);
    }
    static const QRegularExpression styles(QStringLiteral("\\x{00a7}[0-9A-FK-ORX]"), QRegularExpression::CaseInsensitiveOption);
    name.remove(styles);
    return name.trimmed().isEmpty() ? stored : name.trimmed();
}

void appendPackRow(QTableWidget *table, const QJsonObject &item, const QIcon &icon = {}) {
    const int row = table->rowCount();
    table->insertRow(row);
    auto *name = new QTableWidgetItem(icon.isNull() ? VersionIcons::puzzleMark(24, table->palette().color(QPalette::PlaceholderText))
                                                   : icon, packLabel(item));
    name->setToolTip(name->text());
    name->setData(Qt::UserRole, item);
    name->setData(Qt::UserRole + 1, !icon.isNull());
    name->setFlags(name->flags() & ~Qt::ItemIsEditable);
    table->setItem(row, 0, name);
    table->setRowHeight(row, 40);
    auto *enabled = new QTableWidgetItem;
    enabled->setCheckState(!item.contains("enabled") ? Qt::PartiallyChecked
        : (item.value("enabled").toBool() ? Qt::Checked : Qt::Unchecked));
    table->setItem(row, 1, enabled);
}

QString packSource(const QJsonObject &item, const QString &root) {
    const auto source = item.value("_source").toString();
    if (!source.isEmpty()) return source;
    const auto relative = item.value("path").toString();
    const auto clean = QDir::cleanPath(relative);
    if (root.isEmpty() || QDir::isAbsolutePath(relative) || relative.contains(QLatin1Char('\\')) ||
        clean != relative || clean == QStringLiteral("..") || clean.startsWith("../")) return {};
    return QDir(root).filePath(relative);
}

QString partFor(const QJsonObject &section) {
    const auto kind = section.value("kind").toString();
    if (kind == "vanillaOptions" || kind == "vanillaKeys" || kind == "serverList")
        return "gameSettings";
    const auto items = section.value("items").toArray();
    if (!items.isEmpty()) {
        const auto path = items.first().toObject().value("path").toString();
        if (path.startsWith("resourcepacks/")) return "resourcePacks";
        if (path.startsWith("shaderpacks/")) return "shaderPacks";
        if (path.contains("/datapacks/"))
            return "dataPacks";
    }
    return {};
}
void embed(QDialog *dialog, Qt::ScrollBarPolicy horizontalPolicy = Qt::ScrollBarAlwaysOff) {
    dialog->setWindowFlags(Qt::Widget);
    dialog->setMinimumSize(0, 0);
    for (auto *table : dialog->findChildren<QTableWidget *>())
        table->setHorizontalScrollBarPolicy(horizontalPolicy);
    for (auto *box : dialog->findChildren<QDialogButtonBox *>())
        box->hide();
    // Explanatory text belongs in tooltips; the editor shows only actionable content.
    for (auto *label : dialog->findChildren<QLabel *>(QString(), Qt::FindDirectChildrenOnly))
        if (!label->text().isEmpty())
            label->hide();
}
/// 内嵌时外层不滚：表格直通页面右缘（滑条和别的页同一列），同页其余各行让出滑条列（#136）。
void alignEmbeddedPage(QWidget *page) {
    auto *layout = qobject_cast<QBoxLayout *>(page->layout());
    if (!layout) return;
    auto *table = page->findChild<QTableWidget *>();
    QMargins margins = layout->contentsMargins();
    margins.setRight(table ? 0 : Theme::scrollBarGutterInset());
    layout->setContentsMargins(margins);
    if (!table) return;
    Theme::applyViewportScrollGutter(table);
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem *item = layout->itemAt(i);
        if (QLayout *row = item->layout()) {
            Theme::alignToScrollGutter(row);
        } else if (QWidget *widget = item->widget(); widget && widget != table) {
            layout->removeWidget(widget);
            auto *row = new QHBoxLayout;
            row->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
            row->addWidget(widget);
            layout->insertLayout(i, row);
        }
    }
}
} // namespace
QStringList PresetEditorPage::sectionTitles() {
    return {
        QCoreApplication::translate("PresetEditorPage", "概览"),
        QCoreApplication::translate("PresetEditorPage", "游戏选项"),
        QCoreApplication::translate("PresetEditorPage", "按键绑定"),
        QCoreApplication::translate("PresetEditorPage", "模组"),
        QCoreApplication::translate("PresetEditorPage", "资源包"),
        QCoreApplication::translate("PresetEditorPage", "数据包"),
    };
}

PresetEditorPage::PresetEditorPage(const QJsonObject &document, QWidget *parent,
                                   Presentation presentation, bool lazySections)
    : QDialog(parent), m_lazySections(lazySections) {
    setObjectName("presetEditorPage");
    if (presentation == Presentation::Embedded) setWindowFlags(Qt::Widget);
    auto *outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(16);
    auto *right = new QVBoxLayout;
    m_pages = new QStackedWidget(this);
    m_pages->setObjectName("presetEditorSections");
    right->addWidget(m_pages, 1);
    m_problem = new QLabel(this);
    m_problem->setObjectName("presetEditorProblem");
    m_problem->setWordWrap(true);
    right->addWidget(m_problem);

    QWidget *actionParent = this;
    QBoxLayout *actions = nullptr;
    if (presentation == Presentation::Embedded) {
        actions = new QHBoxLayout;
        right->addLayout(actions);
        Theme::alignToScrollGutter(actions);
        m_problem->setContentsMargins(0, 0, Theme::scrollBarGutterInset(), 0);
    } else {
        auto *left = new QWidget(this);
        left->setFixedWidth(204);
        auto *side = new QVBoxLayout(left);
        side->setContentsMargins(0, 0, 0, 0);
        m_navigation = new QListWidget(left);
        m_navigation->setObjectName("presetEditorNavigation");
        m_navigation->setFrameShape(QFrame::NoFrame);
        m_navigation->setProperty("wtfmlNav", "sidebar");
        m_navigation->setItemDelegate(new VersionTreeDelegate(m_navigation, false, 0, true));
        m_navigation->setMouseTracking(true);
        m_navigation->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_navigation->setFont(Theme::textFont(m_navigation->font(), Theme::TextRole::Body));
        m_navigation->addItems(sectionTitles());
        side->addWidget(m_navigation, 1);
        connect(m_navigation, &QListWidget::currentRowChanged, this, [this](int row) {
            if (m_capturePage && row == m_navigation->count() - 1)
                m_pages->setCurrentWidget(m_capturePage);
            else if (row >= 0 && row < sectionTitles().size())
                m_pages->setCurrentIndex(row);
        });
        outer->addWidget(left);
        actionParent = left;
        actions = side;
    }
    outer->addLayout(right, 1);
    auto *draft = button(QCoreApplication::translate("PresetEditorPage", "保存为草稿"), actionParent, actions);
    draft->setObjectName("presetEditorSaveDraft");
    auto *save = button(QCoreApplication::translate("PresetEditorPage", "保存为预设"), actionParent, actions, Theme::ButtonKind::Primary);
    save->setObjectName("presetEditorPublish");
    auto *restore = button(QCoreApplication::translate("PresetEditorPage", "恢复到上次"), actionParent, actions);
    restore->setObjectName("presetEditorRestore");
    auto *clear = button(QCoreApplication::translate("PresetEditorPage", "全部清空"), actionParent, actions, Theme::ButtonKind::Danger);
    clear->setObjectName("presetEditorClear");
    connect(draft, &QPushButton::clicked, this, [this] {
        if (saveRequested)
            saveRequested(true);
    });
    connect(save, &QPushButton::clicked, this, [this] {
        if (saveRequested)
            saveRequested(false);
    });
    connect(restore, &QPushButton::clicked, this, [this] {
        if (!isDirty() || (confirmReset && confirmReset(QCoreApplication::translate("PresetEditorPage", "放弃未保存的修改"))))
            setDocument(m_original);
    });
    connect(clear, &QPushButton::clicked, this, [this] {
        if ((!confirmReset || !confirmReset(QCoreApplication::translate("PresetEditorPage", "清空各部分内容（名称和图标保留）"))))
            return;
        auto state = this->document();
        state["sections"] = QJsonArray();
        state["modReferences"] = QJsonArray();
        setDocument(state);
    });
    setDocument(document);
    m_original = this->document(false);
}
void PresetEditorPage::reject() {
    if (backRequested)
        backRequested();
}

void PresetEditorPage::selectSection(int section) {
    // 概览先只建本身；真正点进某个分节时才把后面的编辑器一次性建出来。
    if (m_lazySections && !m_fullBuilt && section > 0) {
        // 先收下概览里已经改过的名称 / 图标 / 勾选，再用它重建后面的分节；
        // 直接拿旧的 m_base 重建会把用户刚选的图标和名称丢掉。
        m_base = document(false);
        m_lazySections = false;
        m_fullBuilt = true;
        rebuildPages(m_base);
    }
    if (m_navigation) m_navigation->setCurrentRow(section);
    m_pages->setCurrentIndex(section);
}

void PresetEditorPage::setDocument(const QJsonObject &document) {
    const int page = qMax(0, m_pages->currentIndex());
    const bool capturing = m_capturePage && m_pages->currentWidget() == m_capturePage;
    rebuildPages(document);
    if (capturing) m_pages->setCurrentWidget(m_capturePage);
    else selectSection(page);
    showProblem({});
}

void PresetEditorPage::addCapturePage(QWidget *panel) {
    auto *scroll = new QScrollArea(m_pages);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(panel);
    m_capturePage = scroll;
    m_pages->addWidget(m_capturePage);

    m_navigation->addItem(QCoreApplication::translate("PresetManagePage", "从实例提取"));
}
void PresetEditorPage::setOverviewExtra(QWidget *widget) {
    if (m_overviewExtra == widget) return;
    if (m_overviewExtra != nullptr) {
        m_overviewExtra->setParent(this);
        m_overviewExtra->hide();
    }
    m_overviewExtra = widget;
    if (m_overviewExtra != nullptr) m_overviewExtra->hide();
    setDocument(document(false));
}

void PresetEditorPage::releaseOverviewExtra() {
    m_overviewExtra = nullptr;
}

void PresetEditorPage::setPackIconProvider(std::function<QFuture<QHash<QString, QImage>>(const QStringList &)> provider) {
    m_packIconProvider = std::move(provider);
    for (auto *table : std::as_const(m_packs)) requestPackIcons(table);
}

void PresetEditorPage::setOptionLabels(const QHash<QString, QString> &labels) {
    m_optionLabels = labels;
    if (m_options) m_options->setOptionLabels(labels);
    if (m_keys) m_keys->setOptionLabels(labels);
}

void PresetEditorPage::requestPackIcons(QTableWidget *table) {
    if (!m_packIconProvider) return;
    const auto root = m_base.value("_filesRoot").toString();
    QStringList paths;
    for (int row = 0; row < table->rowCount(); ++row) {
        const auto *item = table->item(row, 0);
        if (item->data(Qt::UserRole + 1).toBool()) continue;
        const auto path = packSource(item->data(Qt::UserRole).toJsonObject(), root);
        if (!path.isEmpty()) paths.append(path);
    }
    if (paths.isEmpty()) return;
    paths.removeDuplicates();
    auto *watcher = new QFutureWatcher<QHash<QString, QImage>>(table);
    connect(watcher, &QFutureWatcherBase::finished, table, [watcher, table, root] {
        const auto icons = watcher->result();
        watcher->deleteLater();
        for (int row = 0; row < table->rowCount(); ++row) {
            auto *item = table->item(row, 0);
            const auto path = packSource(item->data(Qt::UserRole).toJsonObject(), root);
            const auto icon = icons.constFind(path);
            if (icon == icons.cend()) continue;
            item->setIcon(QPixmap::fromImage(*icon));
            item->setData(Qt::UserRole + 1, true);
        }
    });
    watcher->setFuture(m_packIconProvider(paths));
}

void PresetEditorPage::removeCapturePage() {
    if (!m_capturePage) return;
    if (m_pages->currentWidget() == m_capturePage) selectSection(0);
    delete m_navigation->takeItem(m_navigation->count() - 1);
    delete m_capturePage;
    m_capturePage = nullptr;
}

void PresetEditorPage::setInstalledModProvider(PresetModEditor::InstalledProvider provider) {
    m_installedModProvider = std::move(provider);
    if (m_mods != nullptr) setDocument(document(false));
}

void PresetEditorPage::setModIconProvider(
    std::function<QString(const PresetModEditor::Entry &)> provider) {
    m_modIconProvider = std::move(provider);
    if (m_mods != nullptr) setDocument(document(false));
}

void PresetEditorPage::setModProjectLookup(std::function<void(PresetModEditor *)> connectLookup) {
    m_connectModProjectLookup = std::move(connectLookup);
    if (m_mods && m_connectModProjectLookup) m_connectModProjectLookup(m_mods);
}

void PresetEditorPage::setPackPickerProvider(
    std::function<QList<PresetInstancePicker::Item>(const QString &)> provider) {
    m_packPickerProvider = std::move(provider);
}

void PresetEditorPage::rebuildPages(const QJsonObject &state) {
    // 概览页每次重建都会删掉旧页；先把外部内容摘出来，免得跟着旧页一起析构。
    if (m_overviewExtra != nullptr && m_overviewExtra->parentWidget() != this) {
        m_overviewExtra->setParent(this);
        m_overviewExtra->hide();
    }
    if (m_capturePage) m_pages->removeWidget(m_capturePage);
    while (m_pages->count())
        delete m_pages->widget(0);
    m_enabled.clear();
    m_packs.clear();
    m_options = nullptr;
    m_keys = nullptr;
    m_mods = nullptr;
    m_base = state;
    auto *overview = new QWidget(m_pages);
    auto *layout = new QVBoxLayout(overview);
    // 和实例设置概览的头两排同构：左标题、右控件。
    auto *nameRow = new QHBoxLayout;
    nameRow->addWidget(new QLabel(QCoreApplication::translate("PresetEditorPage", "名称"), overview));
    nameRow->addStretch(1);
    m_name = new QLineEdit(state.value("name").toString(), overview);
    m_name->setObjectName("presetEditorName");
    InputSizing::shortValue(m_name, InputSizing::kNameChars, InputSizing::Script::Han);
    m_name->setFixedWidth(260);
    nameRow->addWidget(m_name);
    layout->addLayout(nameRow);
    auto *iconRow = new QHBoxLayout;
    iconRow->addWidget(new QLabel(QCoreApplication::translate("PresetEditorPage", "图标"), overview));
    iconRow->addStretch(1);
    m_iconPreview = new QLabel(overview);
    m_iconPreview->setObjectName("presetEditorIconPreview");
    m_iconPreview->setFixedSize(44, 44);
    m_iconPreview->setAlignment(Qt::AlignCenter);
    iconRow->addWidget(m_iconPreview, 0, Qt::AlignVCenter);
    m_icon = new QLineEdit(state.value("icon").toString(), overview);
    m_icon->setReadOnly(true);
    m_icon->setObjectName("presetEditorIcon");
    m_icon->hide();
    InputSizing::longValue(m_icon, "只读：图标文件路径，旁边是「更改图标」");  // i18n-ignore
    iconRow->addSpacing(8);
    auto *choose = new QPushButton(QCoreApplication::translate("PresetEditorPage", "更改图标"), overview);
    Theme::markButton(choose, Theme::ButtonKind::Neutral);
    iconRow->addWidget(choose, 0, Qt::AlignVCenter);
    layout->addLayout(iconRow);
    const auto updateIconPreview = [this] {
        if (m_iconPreview == nullptr) return;
        const QPixmap pixmap(m_icon->text());
        if (pixmap.isNull()) {
            // 没选自定义图标时，预览跟页头同一个默认封面（按预设 id 取那一档），
            // 不再拿固定 0 号方块，避免页头黄、预览绿。
            const int kind = VersionIcons::isoBlockKindFor(m_base.value("id").toString());
            m_iconPreview->setPixmap(VersionIcons::isoBlock(kind, m_iconPreview->width()));
            return;
        }
        m_iconPreview->setPixmap(pixmap.scaled(m_iconPreview->size(), Qt::KeepAspectRatio,
                                               Qt::SmoothTransformation));
    };
    connect(m_icon, &QLineEdit::textChanged, this, updateIconPreview);
    connect(choose, &QPushButton::clicked, this, [this] {
        auto path =
            QFileDialog::getOpenFileName(this, QCoreApplication::translate("PresetEditorPage", "选择图标"), {}, QCoreApplication::translate("PresetEditorPage", "图片 (*.png *.jpg *.webp)"));
        if (!path.isEmpty())
            m_icon->setText(path);
    });
    updateIconPreview();
    auto *contentTitle = new QLabel(QCoreApplication::translate("PresetManagePage", "预设内容"), overview);
    QFont titleFont = contentTitle->font();
    titleFont.setBold(true);
    contentTitle->setFont(titleFont);
    layout->addWidget(contentTitle);
    const auto enabled = state.value("enabledParts").toObject();
    const auto sections = state.value("sections").toArray();
    // 勾选框始终可操作；只有「游戏设置」在没有内容时默认不勾（其余分节沿用原来的默认）。
    QHash<QString, int> itemCounts;
    for (const auto &value : sections) {
        const auto section = value.toObject();
        itemCounts[partFor(section)] += section.value("items").toArray().size();
    }
    itemCounts["mods"] = state.value("modReferences").toArray().size();
    const bool hasGameSettings = itemCounts.value("gameSettings") > 0;
    const QStringList titles{
        QCoreApplication::translate("PresetEditorPage", "游戏设置"),
        QCoreApplication::translate("PresetEditorPage", "模组"),
        QCoreApplication::translate("PresetEditorPage", "资源包"),
        QCoreApplication::translate("PresetEditorPage", "数据包"),
        QCoreApplication::translate("PresetEditorPage", "光影包"),
    };
    for (int i = 0; i < parts.size(); ++i) {
        auto *check = new QCheckBox(titles[i], overview);
        check->setObjectName("presetEditorEnabled_" + parts[i]);
        check->setAccessibleName(titles[i]);
        const bool legacyShaderDisabled = parts[i] == QStringLiteral("shaderPacks") &&
            !enabled.contains(parts[i]) && enabled.contains(QStringLiteral("resourcePacks")) &&
            !enabled.value(QStringLiteral("resourcePacks")).toBool();
        const bool checkedByDefault = parts[i] != QStringLiteral("gameSettings") || hasGameSettings;
        check->setChecked(checkedByDefault && !legacyShaderDisabled &&
                          (!enabled.contains(parts[i]) || enabled.value(parts[i]).toBool()));
        // 不置灰：空分节也让用户能主动勾选。
        m_enabled[parts[i]] = check;
        auto *row = new QHBoxLayout;
        row->addWidget(check);
        auto *count = new QLabel(QCoreApplication::translate("PresetEditorPage", "%1 项").arg(itemCounts.value(parts[i])), overview);
        count->setForegroundRole(QPalette::PlaceholderText);
        row->addWidget(count);
        row->addStretch(1);
        layout->addLayout(row);
    }
    if (m_overviewExtra != nullptr) {
        layout->addWidget(m_overviewExtra);
        m_overviewExtra->show();
    }
    layout->addStretch();
    auto *overviewScroll = new QScrollArea(m_pages);
    overviewScroll->setWidgetResizable(true);
    overviewScroll->setFrameShape(QFrame::NoFrame);
    overviewScroll->setWidget(overview);
    m_pages->addWidget(overviewScroll);
    if (m_lazySections && !m_fullBuilt) {
        // 概览之外先放空占位页；用户点进哪一节时再一次性建完整编辑器。
        // 页数必须和完整版一致，否则 setCurrentIndex(section) 会落到空栈。
        for (int i = 1; i < 7; ++i) m_pages->addWidget(new QWidget(m_pages));
        return;
    }
    QList<PresetOptionsEditor::Entry> options, keys;
    for (const auto &value : sections) {
        auto section = value.toObject();
        const auto kind = section.value("kind").toString();
        if (kind != "vanillaOptions" && kind != "vanillaKeys")
            continue;
        for (const auto &value : section.value("items").toArray()) {
            auto item = value.toObject();
            (kind == "vanillaKeys" ? keys : options)
                .append({item.value("key").toString(), item.value("value").toString()});
        }
    }
    m_options = new PresetOptionsEditor(options, m_pages, PresetOptionsEditor::Mode::Options);
    embed(m_options);
    m_pages->addWidget(m_options);
    m_keys = new PresetOptionsEditor(keys, m_pages, PresetOptionsEditor::Mode::Keys);
    embed(m_keys);
    m_pages->addWidget(m_keys);
    m_options->setOptionLabels(m_optionLabels);
    m_keys->setOptionLabels(m_optionLabels);
    QList<PresetModEditor::Entry> refs;
    for (const auto &v : state.value("modReferences").toArray()) {
        auto r = v.toObject();
        refs.append({r.value("platform").toString(), r.value("projectId").toString(),
                     r.value("name").toString(), r.value("gameVersion").toString(),
                     r.value("loader").toString(), r.value("required").toBool(true)});
    }
    m_mods = new PresetModEditor(refs, m_pages, m_installedModProvider, m_modIconProvider);
    embed(m_mods, Qt::ScrollBarAsNeeded);
    if (m_connectModProjectLookup) m_connectModProjectLookup(m_mods);
    m_pages->addWidget(m_mods);
    for (const auto &part : QStringList{"resourcePacks", "dataPacks", "shaderPacks"}) {
        auto *page = new QWidget(m_pages);
        auto *layout = new QVBoxLayout(page);
        auto *table = new QTableWidget(0, 2, page);
        m_packs[part] = table;
        table->setObjectName("presetEditorFiles_" + part);
        table->setHorizontalHeaderLabels({QCoreApplication::translate("PresetEditorPage", "文件"), QCoreApplication::translate("PresetEditorPage", "启用")});
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        table->setIconSize(QSize(28, 28));
        layout->addWidget(table, 1);
        QList<QJsonObject> fileItems;
        for (const auto &value : state.value("sections").toArray()) {
            const auto section = value.toObject();
            if (partFor(section) == part)
                for (const auto &v : section.value("items").toArray())
                    fileItems.append(v.toObject());
        }
        if (part == "resourcePacks")
            std::stable_sort(fileItems.begin(), fileItems.end(),
                             [](const QJsonObject &a, const QJsonObject &b) {
                                 return a.value("priority").toInt() > b.value("priority").toInt();
                             });
        if (part != "resourcePacks") table->hideColumn(1);
        table->horizontalHeaderItem(0)->setToolTip(QCoreApplication::translate("PresetEditorPage", "资源包列表上方优先。"));
        for (const auto &item : fileItems) {
            appendPackRow(table, item);
        }
        requestPackIcons(table);
        auto *actions = new QHBoxLayout;
        auto add = [&](const QString &label, auto action) {
            auto *b = new QPushButton(label, page);
            Theme::markButton(b, Theme::ButtonKind::Neutral);
            actions->addWidget(b);
            connect(b, &QPushButton::clicked, this, action);
        };
        add(QCoreApplication::translate("PresetEditorPage", "从文件添加"), [this, part] { addPack(part); });
        add(QCoreApplication::translate("PresetEditorPage", "从实例添加"), [this, part] {
            if (!m_packPickerProvider) return;
            auto *table = m_packs.value(part);
            for (const auto &item : m_packPickerProvider(part)) {
                auto value = item.data.toJsonObject();
                if (value.value("path").toString().isEmpty() || value.value("_source").toString().isEmpty()) continue;
                value["enabled"] = true;
                appendPackRow(table, value, item.icon.isNull() ? QIcon() : QIcon(QPixmap::fromImage(item.icon)));
            }
            requestPackIcons(table);
        });
        add(QCoreApplication::translate("PresetEditorPage", "移除"), [table] {
            for (int i = table->rowCount() - 1; i >= 0; --i)
                if (table->selectionModel()->isRowSelected(i, {}))
                    table->removeRow(i);
        });
        for (int delta : {-1, 1})
            add(delta < 0 ? QCoreApplication::translate("PresetEditorPage", "上移") : QCoreApplication::translate("PresetEditorPage", "下移"), [table, delta] {
                int row = table->currentRow(), next = row + delta;
                if (row < 0 || next < 0 || next >= table->rowCount())
                    return;
                for (int c = 0; c < 2; ++c) {
                    auto *a = table->takeItem(row, c), *b = table->takeItem(next, c);
                    table->setItem(row, c, b);
                    table->setItem(next, c, a);
                }
                table->selectRow(next);
            });
        actions->addStretch();
        layout->addLayout(actions);
        m_pages->addWidget(page);
    }
    if (m_capturePage) m_pages->addWidget(m_capturePage);
    if (!m_navigation)  // 没有自带左栏 = 内嵌在预设详情里
        for (int i = 0; i < m_pages->count(); ++i) alignEmbeddedPage(m_pages->widget(i));
}
void PresetEditorPage::addPack(const QString &part) {
    QString world;
    if (part == "dataPacks") {
        bool ok = false;
        // 本页是覆盖页：问名字用同一层里的提示卡，不另开带系统标题栏的 QInputDialog。
        world = InlineMessage::getText(
            OverlayHost::forWidget(this), QCoreApplication::translate("PresetEditorPage", "目标存档"),
            QCoreApplication::translate("PresetEditorPage", "存档文件夹名称"),
                                       QString(), &ok)
                    .trimmed();
        if (!ok || world.isEmpty() || world.contains('/') || world.contains('\\') ||
            world == ".." || world == ".")
            return;
    }
    const auto paths =
        QFileDialog::getOpenFileNames(this, QCoreApplication::translate("PresetEditorPage", "添加文件"), {}, QCoreApplication::translate("PresetEditorPage", "压缩包 (*.zip)"));
    auto *table = m_packs.value(part);
    for (const auto &path : paths) {
        QJsonObject item{{"path", (part == "resourcePacks" ? QStringLiteral("resourcepacks/")
                                   : part == "shaderPacks" ? QStringLiteral("shaderpacks/")
                                                           : QStringLiteral("saves/") + world +
                                                                 QStringLiteral("/datapacks/")) +
                                      QFileInfo(path).fileName()},
                         {"_source", path},
                         {"copyOnly", true}};
        if (part == "dataPacks") {
            item["world"] = world;
            item["name"] = QFileInfo(path).fileName();
        }
        item["enabled"] = true;
        appendPackRow(table, item);
    }
    requestPackIcons(table);
}
QJsonObject PresetEditorPage::document(bool includeUntouchedDefaults) const {
    auto state = m_base;
    state["name"] = m_name->text().trimmed();
    state["icon"] = m_icon->text();
    QJsonObject enabled;
    for (const auto &part : parts)
        enabled[part] = m_enabled[part]->isChecked();
    state["enabledParts"] = enabled;
    // 懒构建时后面的分节编辑器还没建；它们的内容保持 m_base 里原样，不能被当成空。
    if (m_lazySections && !m_fullBuilt) return state;
    QJsonArray sections;
    // Preserve supported server-list sections and unsupported legacy content without silently
    // applying it.
    for (const auto &v : m_base.value("sections").toArray()) {
        auto s = v.toObject();
        const auto kind = s.value("kind").toString();
        if (kind != "vanillaOptions" && kind != "vanillaKeys" && partFor(s) != "resourcePacks" &&
            partFor(s) != "dataPacks" && partFor(s) != "shaderPacks")
            sections.append(s);
    }
    auto options = [&](PresetOptionsEditor *editor, const QString &kind) {
        QJsonObject section{{"id", kind}, {"kind", kind}, {"mode", "merge"}};
        QHash<QString, QJsonObject> originals;
        bool found = false;
        for (const auto &v : m_base.value("sections").toArray()) {
            const auto original = v.toObject();
            if (original.value("kind").toString() != kind)
                continue;
            if (!found) {
                section = original;
                found = true;
            }
            for (const auto &item : original.value("items").toArray())
                originals[item.toObject().value("key").toString()] = item.toObject();
        }
        QJsonArray items;
        for (const auto &e : editor->entries(includeUntouchedDefaults &&
                                              m_base.value("includeGameSettingDefaults").toBool(true))) {
            auto item = originals.value(e.key);
            item["key"] = e.key;
            item["value"] = e.value;
            items.append(item);
        }
        if (!items.isEmpty()) {
            section["items"] = items;
            sections.append(section);
        }
    };
    options(m_options, "vanillaOptions");
    options(m_keys, "vanillaKeys");
    for (const auto &part : QStringList{"resourcePacks", "dataPacks", "shaderPacks"}) {
        QMap<QString, QJsonArray> groups;
        auto *table = m_packs[part];
        for (int i = 0; i < table->rowCount(); ++i) {
            auto item = table->item(i, 0)->data(Qt::UserRole).toJsonObject();
            if (part == "resourcePacks" &&
                item.value("path").toString().startsWith("resourcepacks/") &&
                table->item(i, 1)->checkState() != Qt::PartiallyChecked) {
                item["enabled"] = table->item(i, 1)->checkState() == Qt::Checked;
                item["priority"] = table->rowCount() - 1 - i;
            }
            groups[item.value("path").toString().section('/', 0, 0)].append(item);
        }
        for (auto it = groups.begin(); it != groups.end(); ++it) {
            QJsonObject section{{"id", part},
                                {"kind", part == "dataPacks" ? "custom" : "genericFiles"},
                                {"mode", "copyIfMissing"}};
            for (const auto &v : m_base.value("sections").toArray()) {
                const auto original = v.toObject();
                const auto originalItems = original.value("items").toArray();
                if (partFor(original) == part && !originalItems.isEmpty() &&
                    originalItems.first().toObject().value("path").toString().section('/', 0, 0) ==
                        it.key()) {
                    section = original;
                    break;
                }
            }
            section["items"] = it.value();
            sections.append(section);
        }
    }
    state["sections"] = sections;
    QJsonArray refs;
    for (const auto &e : m_mods->entries())
        refs.append(QJsonObject{{"platform", e.platform},
                                {"projectId", e.projectId},
                                {"name", e.name},
                                {"gameVersion", e.gameVersion},
                                {"loader", e.loader},
                                {"required", e.required}});
    state["modReferences"] = refs;
    return state;
}
bool PresetEditorPage::isDirty() const { return document(false) != m_original; }
void PresetEditorPage::markSaved(const QJsonObject &document) {
    setDocument(document);
    m_original = this->document(false);
}
void PresetEditorPage::showProblem(const QString &text) {
    m_problem->setStyleSheet({});
    m_problem->setText(text);
    m_problem->setVisible(!text.isEmpty());
}

void PresetEditorPage::showSaveError(const QString &text, bool missingName) {
    showProblem(text);
    m_problem->setStyleSheet(QStringLiteral("color: %1; font-weight: 600;")
                                 .arg(Theme::errorTextColor(palette()).name()));
    if (missingName) {
        selectSection(0);
        if (overviewRequested) overviewRequested();
        m_name->setFocus(Qt::OtherFocusReason);
    }
}
