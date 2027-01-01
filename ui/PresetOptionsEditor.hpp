#pragma once
#include <QDialog>
#include <QList>
#include <QHash>
#include <QPointer>
#include <QVariant>
#include <functional>
class QTableWidget;
class QTableWidgetItem;
class PresetOptionsEditor : public QDialog {
public:
    struct Entry { QString key, value; };
    enum class Mode { All, Options, Keys };
    enum class Presentation { Dialog, InlineVanilla };
    explicit PresetOptionsEditor(QList<Entry> entries, QWidget *parent = nullptr, Mode mode = Mode::All,
                                 Presentation presentation = Presentation::Dialog);
    QList<Entry> entries(bool includeUntouchedDefaults = true) const;
    void setOptionLabels(const QHash<QString, QString> &labels);
    void setVanillaEditsHandler(std::function<void(const QVariantMap &)> handler);
    void reject() override;
private:
    QTableWidgetItem *append(const Entry &entry, int row, int column, bool included = true);
    void createCell(QTableWidgetItem *key);
    void fillVisibleRows();
    QWidget *createValueEditor(QTableWidgetItem *value, QWidget *parent);
    void resetValue(QTableWidgetItem *value, const QString &initial);
    bool eventFilter(QObject *watched, QEvent *event) override;
    const Mode m_mode;
    const Presentation m_presentation;
    QTableWidget *m_table;
    QList<QTableWidgetItem *> m_options;
    QList<QTableWidgetItem *> m_groups;
    QPointer<QWidget> m_outerViewport;
    bool m_filling = false;
    std::function<void(const QVariantMap &)> m_vanillaEdits;
};
