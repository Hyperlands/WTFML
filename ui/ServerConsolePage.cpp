/**
 * @file ServerConsolePage.cpp
 * @brief 服务端控制台那一页的实现（形状与取舍见头文件）。
 */

#include "ServerConsolePage.hpp"
#include "AgentComposer.hpp"
#include "GameLogWindow.hpp"
#include "MainWindowPageLayout.hpp"
#include <QCoreApplication>
#include "InputSizing.hpp"

#include <QComboBox>
#include <QEvent>
#include <QFont>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QToolButton>
#include <QTextBlock>
#include <QTextCursor>  // setLog() 末尾那一下"落到最底下"
#include <QVBoxLayout>

#include "MainWindowUI.hpp"
#include "Theme.hpp"

namespace {

/// 一行小字（状态那句）。和 `NewServerPage.cpp` 里那个 `makeMutedLabel()` 同一套做法
/// —— 全仓"比正文浅一档"的取法只有这一种（从自己的调色板算，不写死颜色）。
QLabel *makeMutedLabel(QWidget *parent, const QString &objectName) {
    auto *label = new QLabel(parent);
    label->setObjectName(objectName);
    QPalette palette = label->palette();
    QColor muted = palette.color(QPalette::WindowText);
    muted.setAlpha(150);
    palette.setColor(QPalette::WindowText, muted);
    label->setPalette(palette);
    return label;
}

void formatLogBlocks(const QTextBlock &first, const QTextBlock &last, RuntimeOutputModel::Level level,
                     const QPalette &palette, bool colors) {
    QTextCursor cursor(first);
    cursor.setPosition(last.position() + last.length() - 1, QTextCursor::KeepAnchor);
    GameLogWindow::formatLogRange(cursor, static_cast<GameLogWindow::LogLevel>(level), palette, colors);
}

}  // namespace

ServerConsolePage::ServerConsolePage(QWidget *parent) : ChromeDialog(parent, true) {
    m_logColors = QSettings().value(QStringLiteral("Look/LogColors"), true).toBool();
    setObjectName(MainWindowUI::serverConsolePageName());
    setWindowTitle(consoleTitle());
    resize(880, 620);
    const auto logTokens = Theme::tokens();
    QPalette logPalette = palette();
    logPalette.setColor(QPalette::Window, logTokens.logWindow);
    logPalette.setColor(QPalette::Button, logTokens.logToolbar);
    logPalette.setColor(QPalette::Base, logTokens.logBase);
    logPalette.setColor(QPalette::Text, Theme::isDark() ? QColor("#D5DEE3") : QColor("#202020"));
    logPalette.setColor(QPalette::PlaceholderText, logTokens.logHint);
    setPalette(logPalette);

    auto *box = new QVBoxLayout(body());
    box->setContentsMargins(20, 10, 20, 14);
    box->setSpacing(10);

    // ---------- 顶上：哪一个服务端 + 它现在什么状态 ----------
    {
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        m_titleLabel = new QLabel(row);
        m_titleLabel->setObjectName(MainWindowUI::serverConsoleTitleName());
        QFont titleFont = m_titleLabel->font();
        titleFont.setBold(true);
        m_titleLabel->setFont(titleFont);
        // 名字可能很长（用户起的）：不许它把状态那半截挤出去。**这一句要在 setFont 之后**
        // （尺寸策略跟字体无关，但下面取调色板那一步跟字体有关，这里保持一致）。
        m_titleLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        layout->addWidget(m_titleLabel, 1);
        m_statusLabel = makeMutedLabel(row, MainWindowUI::serverConsoleStatusName());
        layout->addWidget(m_statusLabel, 0);
        box->addWidget(row);
    }

    // ---------- 顶上那排：五档筛选 + 搜索 / 行数上限 / 导出（与游戏日志窗一致） ----------
    {
        m_filterButtons = QVector<QToolButton *>(RuntimeOutputModel::levelCount(), nullptr);
        auto *filters = new QHBoxLayout;
        filters->setSpacing(6);
        for (int i = 0; i < RuntimeOutputModel::levelCount(); ++i) {
            const auto level = RuntimeOutputModel::levelAt(i);
            const auto logLevel = static_cast<GameLogWindow::LogLevel>(level);
            auto *filter = new QToolButton(this);
            filter->setObjectName(GameLogWindow::filterButtonName(logLevel));
            filter->setText(GameLogWindow::filterButtonText(logLevel, 0));
            filter->setCheckable(true);
            filter->setChecked(true);
            filter->setToolButtonStyle(Qt::ToolButtonTextOnly);
            filter->setToolTip(GameLogWindow::filterButtonTooltip());
            Theme::markChipShape(filter);
            connect(filter, &QToolButton::toggled, this, [this, level](bool visible) {
                m_model.setLevelVisible(level, visible);
                rebuildView();
            });
            m_filterButtons[i] = filter;
            filters->addWidget(filter);
        }
        filters->addStretch(1);

        m_searchEdit = MainWindowPageLayout::makeSearchEdit(this, searchEditName(), searchPlaceholderText());
        InputSizing::longValue(m_searchEdit, QStringLiteral("搜索框：筛选日志行，关键词长度不定"));  // i18n-ignore
        m_searchEdit->setToolTip(
            QCoreApplication::translate("ServerConsolePage",
                                        "只筛选当前显示的行；「导出日志…」仍导出完整日志。不区分大小写。"));
        m_searchEdit->setMinimumWidth(220);
        m_searchEdit->setMaximumWidth(300);
        connect(m_searchEdit, &QLineEdit::textChanged, this, [this](const QString &text) {
            m_model.setSearchText(text);
            rebuildView();
        });
        filters->addWidget(m_searchEdit);

        m_lineLimitCombo = new QComboBox(this);
        m_lineLimitCombo->setObjectName(lineLimitComboName());
        for (int limit : RuntimeOutputModel::lineLimitChoices()) {
            m_lineLimitCombo->addItem(RuntimeOutputModel::lineLimitText(limit), limit);
        }
        m_lineLimitCombo->setToolTip(
            QCoreApplication::translate("ServerConsolePage", "仅影响显示，日志本身不会减少。"));
        m_lineLimitCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        m_lineLimitCombo->setMinimumContentsLength(12);
        WheelGuard::install(m_lineLimitCombo);
        for (int i = 0; i < m_lineLimitCombo->count(); ++i) {
            if (m_lineLimitCombo->itemData(i).toInt() == m_model.displayLimit()) {
                m_lineLimitCombo->setCurrentIndex(i);
                break;
            }
        }
        connect(m_lineLimitCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
            setDisplayLineLimit(RuntimeOutputModel::lineLimitOfIndex(index));
        });
        filters->addWidget(m_lineLimitCombo);

        m_exportButton = new QPushButton(QCoreApplication::translate("ServerConsolePage", "导出日志…"), this);
        m_exportButton->setObjectName(exportLogButtonName());
        m_exportButton->setToolTip(
            QCoreApplication::translate("ServerConsolePage", "将控制台全部输出保存为文本文件（含被筛选排除的行）。"));
        Theme::markButton(m_exportButton, Theme::ButtonKind::Ghost);
        connect(m_exportButton, &QPushButton::clicked, this,
                &ServerConsolePage::exportLogRequested);
        filters->addWidget(m_exportButton, 0);
        box->addLayout(filters);
        refreshFilterButtonStyles();
    }

    m_hintLabel = new QLabel(hintText(), this);
    m_hintLabel->setObjectName(hintLabelName());
    m_hintLabel->setWordWrap(true);
    {
        QFont hintFont = m_hintLabel->font();
        hintFont = Theme::textFont(hintFont, Theme::TextRole::Caption);
        m_hintLabel->setFont(hintFont);
        QPalette hintPalette = m_hintLabel->palette();
        const QColor hintInk = logPalette.color(QPalette::PlaceholderText);
        hintPalette.setColor(QPalette::PlaceholderText, hintInk);
        hintPalette.setColor(QPalette::WindowText, hintInk);
        m_hintLabel->setPalette(hintPalette);
    }
    box->addWidget(m_hintLabel);

    m_exportFeedback = makeMutedLabel(this, QStringLiteral("serverConsoleExportFeedback"));
    m_exportFeedback->setWordWrap(true);
    m_exportFeedback->hide();
    box->addWidget(m_exportFeedback);

    // ---------- 中间那一大片：它的输出 ----------
    {
        m_logView = new RuntimeLogView(this);
        m_logView->setObjectName(MainWindowUI::serverConsoleLogName());
        m_logView->setPalette(logPalette);
        m_logView->viewport()->setPalette(logPalette);
        const QColor base = logTokens.logBase;
        m_logView->setStyleSheet(
            QStringLiteral("QPlainTextEdit { background-color: rgba(%1, %2, %3, %4); color: %5;"
                           " border: none; border-radius: 10px; }")
                .arg(base.red()).arg(base.green()).arg(base.blue())
                .arg(Theme::isDark() ? 115 : 140)
                .arg(logPalette.color(QPalette::Text).name()));
        m_logView->setReadOnly(true);
        m_logView->setFont(GameLogWindow::logFont());
        m_logView->setLineWrapMode(QPlainTextEdit::NoWrap);
        m_logView->setPlaceholderText(GameLogWindow::emptyPlaceholderText());
        box->addWidget(m_logView, 1);
    }

    // ---------- 底下：往里敲一行 ----------
    {
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        auto *commandEdit = new AgentComposer(row);
        m_commandEdit = commandEdit;
        m_commandEdit->setObjectName(MainWindowUI::serverConsoleCommandEditName());
        m_commandEdit->setFixedHeight(m_commandEdit->fontMetrics().lineSpacing() * 3 + 14);
        m_commandEdit->setPlaceholderText(tr("输入命令，Enter 发送，Shift+Enter 换行"));
        layout->addWidget(m_commandEdit, 1);
        m_sendButton = new QPushButton(MainWindowUI::serverConsoleSendText(), row);
        m_sendButton->setObjectName(MainWindowUI::serverConsoleSendButtonName());
        // 送一行命令 = 这一页的主操作，走主题色那一档（和「创建」「新建服务端…」同一档）。
        Theme::markButton(m_sendButton, Theme::ButtonKind::Accent);
        layout->addWidget(m_sendButton, 0);
        box->addWidget(row);

        connect(commandEdit, &AgentComposer::sendRequested, m_sendButton, &QPushButton::click);
        connect(m_sendButton, &QPushButton::clicked, this, [this] {
            QStringList commands;
            for (const auto &line : m_commandEdit->toPlainText().split(QLatin1Char('\n'))) {
                const auto command = line.trimmed();
                if (!command.isEmpty()) commands.append(command);
            }
            const QString text = commands.join(QLatin1Char('\n'));
            if (text.isEmpty()) {
                return;  // 空行不发（服务端那边收到一个空命令只会回一句没用的报错）
            }
            // 命令历史：**发出去的那一刻**记，连续重复的不记（按两下回车
            // 不该在历史里留下两条一模一样的）。
            if (m_history.isEmpty() || m_history.last() != text) {
                m_history.append(text);
                while (m_history.size() > maxHistoryEntries()) {
                    m_history.removeFirst();
                }
            }
            m_historyCursor = m_history.size();
            m_historyDraft.clear();
            emit commandSubmitted(text);
            m_commandEdit->clear();
        });
        // 上/下键走历史（在输入框上装一个事件过滤器，见 eventFilter()）。
        m_commandEdit->installEventFilter(this);
        // 用户自己动手改了字 ⇒ 退出"历史浏览"状态（下一次按上键从最新一条开始）。
        connect(m_commandEdit, &QPlainTextEdit::textChanged, this, [this] {
            m_historyCursor = m_history.size();
            m_historyDraft = m_commandEdit->toPlainText();
        });
    }

    // ---------- 最下面：停它 ----------
    {
        auto *row = new QWidget(this);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        layout->addStretch(1);
        m_forceKillButton = new QPushButton(MainWindowUI::serverConsoleForceKillText(), row);
        m_forceKillButton->setObjectName(MainWindowUI::serverConsoleForceKillButtonName());
        // 强杀 = 可能丢存档 ⇒ 危险那一档的红（和「删除服务端…」同一档）。
        Theme::markButton(m_forceKillButton, Theme::ButtonKind::Danger);
        m_forceKillButton->setToolTip(
            QCoreApplication::translate("ServerConsolePage", "不等待保存就强制结束进程，可能丢失存档。"));
        layout->addWidget(m_forceKillButton, 0);
        m_stopButton = new QPushButton(MainWindowUI::serverConsoleStopText(), row);
        m_stopButton->setObjectName(MainWindowUI::serverConsoleStopButtonName());
        Theme::markButton(m_stopButton, Theme::ButtonKind::Neutral);
        m_stopButton->setToolTip(QCoreApplication::translate("ServerConsolePage", "保存存档、完成收尾后退出（推荐）。"));
        layout->addWidget(m_stopButton, 0);
        box->addWidget(row);

        connect(m_stopButton, &QPushButton::clicked, this, &ServerConsolePage::stopRequested);
        connect(m_forceKillButton, &QPushButton::clicked, this,
                &ServerConsolePage::forceKillRequested);
    }

    // 起手是"什么都没在跑"那一档（`MainWindow` 开页时会立刻喂一遍真状态）。
    setStopAvailable(false);
    setForceKillAvailable(false);
    setCommandAvailable(false);
}

void ServerConsolePage::setServerName(const QString &name) {
    if (m_titleLabel != nullptr) {
        m_titleLabel->setText(name);
    }
    setWindowTitle(name.isEmpty() ? consoleTitle() : tr("%1 · 服务端控制台").arg(name));
}

void ServerConsolePage::setStatusText(const QString &text) {
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(text);
    }
}

void ServerConsolePage::setExportFeedback(const QString &text) {
    m_exportFeedback->setText(text);
    m_exportFeedback->setVisible(!text.isEmpty());
}

void ServerConsolePage::setStopAvailable(bool available) {
    if (m_stopButton != nullptr) {
        m_stopButton->setEnabled(available);
    }
}

void ServerConsolePage::setForceKillAvailable(bool available) {
    if (m_forceKillButton != nullptr) {
        m_forceKillButton->setEnabled(available);
    }
}

void ServerConsolePage::setCommandAvailable(bool available) {
    if (m_commandEdit != nullptr) {
        m_commandEdit->setEnabled(available);
    }
    if (m_sendButton != nullptr) {
        m_sendButton->setEnabled(available);
    }
}

void ServerConsolePage::setMaxLines(int lines) {
    // 保留上限钉在**共用模型**上；视图的块数上限跟着它（或者跟着显示上限）走。
    m_model.setCapacity(qMax(1, lines));
    if (m_logView != nullptr) {
        m_logView->setMaximumBlockCount(viewBlockLimit());
    }
    updateFilterButtons();
}

int ServerConsolePage::viewBlockLimit() const {
    const int shown = m_model.displayLimit();
    if (shown > 0) {
        return qMin(shown, m_model.capacity());
    }
    return m_model.capacity();
}

void ServerConsolePage::rebuildView() {
    if (m_logView == nullptr) {
        return;
    }
    m_logColors = QSettings().value(QStringLiteral("Look/LogColors"), true).toBool();
    const auto lines = m_model.visibleLines();
    QStringList shown;
    shown.reserve(lines.size());
    for (const auto &line : lines) shown.append(line.text);
    m_logView->setPlainText(shown.join(QLatin1Char('\n')));
    if (!lines.isEmpty()) {
        QTextCursor edit(m_logView->document());
        edit.beginEditBlock();
        QTextBlock block = m_logView->document()->begin();
        for (qsizetype i = 0; i < lines.size() && block.isValid();) {
            const auto level = lines.at(i++).level;
            const QTextBlock first = block;
            while (i < lines.size() && lines.at(i).level == level && block.next().isValid()) {
                block = block.next();
                ++i;
            }
            formatLogBlocks(first, block, level, m_logView->palette(), m_logColors);
            block = block.next();
        }
        edit.endEditBlock();
    }
    updateFilterButtons();
    // 落到最底下：用户开这一页十有八九是来看"刚才那几行"的。
    m_logView->moveCursor(QTextCursor::End);
    m_logView->ensureCursorVisible();

    // 空的时候说清**为什么**空（三句话和三件事对应，和游戏日志窗那边同一套）。
    if (m_model.lines().isEmpty()) {
        m_logView->setPlaceholderText(QCoreApplication::translate("ServerConsolePage", "等待服务端输出日志…"));
    } else if (m_model.matchingLineCount() == 0) {
        m_logView->setPlaceholderText(m_model.searchText().isEmpty()
            ? GameLogWindow::filteredOutPlaceholderText()
            : GameLogWindow::searchEmptyPlaceholderText());
    } else {
        m_logView->setPlaceholderText(QString());
    }
}

void ServerConsolePage::setLog(const QStringList &lines) {
    if (m_logView == nullptr) {
        return;
    }
    m_model.clear();
    for (const QString &line : lines) {
        m_model.addLine(line);
    }
    rebuildView();
}

void ServerConsolePage::appendLine(const QString &line) {
    if (m_logView == nullptr) {
        return;
    }
    const bool evictedVisibleCandidate = m_model.lineCount() == m_model.capacity() &&
        m_model.matches(m_model.lines().constFirst());
    const auto level = m_model.addLine(line);
    updateFilterButtons();
    const bool matches = m_model.matches(level, line);
    auto *scroll = m_logView->verticalScrollBar();
    const bool follow = scroll->value() == scroll->maximum();
    // 过滤后的行数可能低于文档上限。此时按模型的淘汰结果移走旧行。
    if (evictedVisibleCandidate &&
        !(matches && m_logView->blockCount() == viewBlockLimit()) &&
        m_model.matchingLineCount() < viewBlockLimit()) {
        QTextCursor oldest(m_logView->document());
        oldest.movePosition(QTextCursor::NextBlock, QTextCursor::KeepAnchor);
        if (oldest.hasSelection()) oldest.removeSelectedText();
        else m_logView->clear();
    }
    if (matches) {
        m_logView->appendPlainText(line);
        const QTextBlock last = m_logView->document()->lastBlock();
        formatLogBlocks(last, last, level, m_logView->palette(), m_logColors);
        if (follow) scroll->setValue(scroll->maximum());
    }
}

QStringList ServerConsolePage::logLines() const {
    QStringList lines;
    lines.reserve(m_model.lineCount());
    for (const RuntimeOutputModel::Line &line : m_model.lines()) {
        lines.append(line.text);
    }
    return lines;
}

QStringList ServerConsolePage::visibleLogLines() const {
    QStringList lines;
    for (const RuntimeOutputModel::VisibleLine &line : m_model.visibleLines()) {
        lines.append(line.text);
    }
    return lines;
}

QString ServerConsolePage::allLogText() const {
    return m_model.allText();
}

void ServerConsolePage::setSearchText(const QString &text) {
    if (m_searchEdit != nullptr) {
        m_searchEdit->setText(text);  // 走 textChanged → rebuildView()
        return;
    }
    m_model.setSearchText(text);
}

QString ServerConsolePage::searchText() const {
    return m_searchEdit != nullptr ? m_searchEdit->text() : m_model.searchText();
}

void ServerConsolePage::setDisplayLineLimit(int limit) {
    if (limit == m_model.displayLimit()) {
        return;
    }
    m_model.setDisplayLimit(limit);
    if (m_lineLimitCombo != nullptr) {
        const QSignalBlocker blocker(m_lineLimitCombo);
        for (int i = 0; i < m_lineLimitCombo->count(); ++i) {
            if (m_lineLimitCombo->itemData(i).toInt() == limit) {
                m_lineLimitCombo->setCurrentIndex(i);
                break;
            }
        }
    }
    if (m_logView != nullptr) {
        m_logView->setMaximumBlockCount(viewBlockLimit());
    }
    rebuildView();
}

QString ServerConsolePage::searchPlaceholderText() {
    // 搜索框最宽 300，提示文字只留短句，说明放进悬停提示（与 GameLogWindow 一致）。
    return QCoreApplication::translate("ServerConsolePage", "搜索日志");
}

QString ServerConsolePage::hintText() {
    return QCoreApplication::translate("ServerConsolePage", "此窗口显示本次运行的服务端日志。关闭窗口后，服务端会继续运行。");
}

QToolButton *ServerConsolePage::getFilterButton(GameLogWindow::LogLevel level) const {
    const int index = GameLogWindow::levelIndex(level);
    return index >= 0 && index < m_filterButtons.size() ? m_filterButtons.at(index) : nullptr;
}

int ServerConsolePage::lineCountFor(GameLogWindow::LogLevel level) const {
    return m_model.countFor(static_cast<RuntimeOutputModel::Level>(int(level)));
}

void ServerConsolePage::refreshFilterButtonStyles() {
    const QPalette &palette = this->palette();
    for (int i = 0; i < RuntimeOutputModel::levelCount(); ++i) {
        GameLogWindow::applyFilterButtonStyle(
            m_filterButtons.value(i),
            static_cast<GameLogWindow::LogLevel>(RuntimeOutputModel::levelAt(i)), palette);
    }
    m_lastSwitchOff = GameLogWindow::switchOffColor(palette);
}

void ServerConsolePage::updateFilterButtons() {
    for (int i = 0; i < m_filterButtons.size(); ++i) {
        if (QToolButton *button = m_filterButtons.at(i)) {
            const auto level = GameLogWindow::levelAt(i);
            button->setText(GameLogWindow::filterButtonText(level, lineCountFor(level)));
        }
    }
}

void ServerConsolePage::changeEvent(QEvent *event) {
    ChromeDialog::changeEvent(event);
    if (event->type() != QEvent::PaletteChange && event->type() != QEvent::StyleChange) {
        return;
    }
    if (m_logView == nullptr) {
        return;
    }
    if (GameLogWindow::switchOffColor(palette()) == m_lastSwitchOff) {
        return;
    }
    refreshFilterButtonStyles();
    rebuildView();
}

bool ServerConsolePage::stepHistory(int delta) {
    if (m_commandEdit == nullptr || m_history.isEmpty() || delta == 0) {
        return false;
    }
    // 第一次按上键时把手上那半截先收着；从历史里一路翻下去再按下来能回到它。
    if (m_historyCursor == m_history.size()) {
        m_historyDraft = m_commandEdit->toPlainText();
    }
    const int next = qBound(0, m_historyCursor + delta, m_history.size());
    if (next == m_historyCursor) {
        return false;
    }
    m_historyCursor = next;
    const QString text =
        next == m_history.size() ? m_historyDraft : m_history.at(next);
    const QSignalBlocker blocker(m_commandEdit);
    m_commandEdit->setPlainText(text);
    m_commandEdit->moveCursor(QTextCursor::End);
    return true;
}

bool ServerConsolePage::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_commandEdit && event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        if (key->modifiers() == Qt::NoModifier) {
            const auto cursor = m_commandEdit->textCursor();
            auto adjacent = cursor;
            if (key->key() == Qt::Key_Up && !cursor.hasSelection() &&
                !adjacent.movePosition(QTextCursor::Up)) return stepHistory(-1);
            if (key->key() == Qt::Key_Down && !cursor.hasSelection() &&
                !adjacent.movePosition(QTextCursor::Down)) return stepHistory(+1);
        }
    }
    return ChromeDialog::eventFilter(watched, event);
}

QString ServerConsolePage::commandText() const {
    return m_commandEdit != nullptr ? m_commandEdit->toPlainText() : QString();
}
