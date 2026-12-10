#pragma once
#include "PresetModEditor.hpp"
#include "PresetInstancePicker.hpp"
#include <QHash>
#include <QJsonObject>
#include <QDialog>
#include <QFuture>
#include <QImage>
#include <functional>
class QLineEdit;
class QListWidget;
class QStackedWidget;
class QCheckBox;
class QLabel;
class QTableWidget;
class PresetOptionsEditor;
class PresetModEditor;

// One in-memory document; no sub-page writes to disk.
//
// 已有预设可从详情左栏直接编辑。新建等独立入口由 `OverlayHost::showPage()` 打开整页。
// `reject()` 把离开请求交给控制器，统一检查未保存的修改。
class PresetEditorPage final : public QDialog {
  public:
    enum class Presentation { FullPage, Embedded };
    explicit PresetEditorPage(const QJsonObject &document, QWidget *parent = nullptr,
                              Presentation presentation = Presentation::FullPage,
                              bool lazySections = false);
    static QStringList sectionTitles();
    void selectSection(int section);
    /// 返回箭头 / Esc：由控制器统一检查未保存的修改。
    void reject() override;
    QJsonObject document(bool includeUntouchedDefaults = true) const;
    void setDocument(const QJsonObject &document);
    bool isDirty() const;
    void markSaved(const QJsonObject &document);
    void showProblem(const QString &text);
    void showSaveError(const QString &text, bool missingName);

    /// 概览页底部挂一块外部控件（预设内容列表 / 操作）。控件仍由调用方持有。
    void setOverviewExtra(QWidget *widget);
    /// 「我不再拥有外面那一块了」—— 只摘掉、**不重建**这一页。
    ///
    /// NOTE: 不能用 `setOverviewExtra(nullptr)` 代替：那一句会走 `setDocument()` →
    /// `rebuildPages()`，把整页（含模组表、选项表）拆了重建一遍 —— 而调用它的场合是
    /// "这一页马上就要被删掉"，那一趟纯属白花，还会在宿主那里多留一套刚建出来的表
    /// 控件（验证工程按 objectName 找 "那个表" 就会找到刚建的那份空表）。
    void releaseOverviewExtra();
    void addCapturePage(QWidget *panel);
    void removeCapturePage();
    /// 「从实例选择」模组时的候选项提供者。
    void setInstalledModProvider(PresetModEditor::InstalledProvider provider);
    /// 按平台 + 项目 ID 给真实图标路径（本地缓存）；返回空则不画图标。
    void setModIconProvider(std::function<QString(const PresetModEditor::Entry &)> provider);
    void setModProjectLookup(std::function<void(PresetModEditor *)> connectLookup);
    /// 选中项的 data 存放可直接加入预设文档的文件条目。
    void setPackPickerProvider(
        std::function<QList<PresetInstancePicker::Item>(const QString &part)> provider);
    void setPackIconProvider(std::function<QFuture<QHash<QString, QImage>>(const QStringList &)> provider);
    void setOptionLabels(const QHash<QString, QString> &labels);
    std::function<void(bool)> saveRequested;
    std::function<bool(const QString &)> confirmReset;
    std::function<void()> backRequested;
    std::function<void()> overviewRequested;

  private:
    void rebuildPages(const QJsonObject &document);
    void buildSectionPages(const QJsonObject &document);
    void addPack(const QString &part);
    void requestPackIcons(QTableWidget *table);
    QJsonObject m_original, m_base;
    QLineEdit *m_name = nullptr;
    QLineEdit *m_icon = nullptr;
    QLabel *m_iconPreview = nullptr;
    QWidget *m_overviewExtra = nullptr;
    QWidget *m_capturePage = nullptr;
    PresetModEditor::InstalledProvider m_installedModProvider;
    std::function<QString(const PresetModEditor::Entry &)> m_modIconProvider;
    std::function<void(PresetModEditor *)> m_connectModProjectLookup;
    std::function<QList<PresetInstancePicker::Item>(const QString &)> m_packPickerProvider;
    std::function<QFuture<QHash<QString, QImage>>(const QStringList &)> m_packIconProvider;
    QHash<QString, QString> m_optionLabels;
    QListWidget *m_navigation = nullptr;
    QStackedWidget *m_pages = nullptr;
    QLabel *m_problem = nullptr;
    PresetOptionsEditor *m_options = nullptr;
    PresetOptionsEditor *m_keys = nullptr;
    PresetModEditor *m_mods = nullptr;
    QHash<QString, QCheckBox *> m_enabled;
    QHash<QString, QTableWidget *> m_packs;
    bool m_lazySections = false;
    bool m_fullBuilt = false;
};
