/**
 * @file AgentApprovalCard.cpp
 * @brief 审批卡渲染（见 .hpp）。
 */

#include "AgentApprovalCard.hpp"
#include "AgentPanelPaint.hpp"
#include "AutoHeight.hpp"
#include "HudScale.hpp"
#include "Popups.hpp"
#include "Theme.hpp"
#include "VersionIcons.hpp"

#include <QAbstractTextDocumentLayout>
#include <QCoreApplication>
#include <QEvent>
#include <QFont>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCursor>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <cmath>
#include <utility>

namespace {

constexpr int kPreviewCollapsedLines = 8;

/// 预览框无内部竖滚动条，滚轮一律交回外层对话流滚动区（#136）。
class PreviewEdit final : public QPlainTextEdit {
public:
    using QPlainTextEdit::QPlainTextEdit;

protected:
    void wheelEvent(QWheelEvent *event) override { event->ignore(); }
};

/// 差异框：「+ 」行用成功色、「- 」行用危险色，两行文件头用次要色。
/// 浅色主题的加深字色和正文太接近，增删行再垫一层整行淡底（深色主题字色本身就够跳）。
void tintDiff(QPlainTextEdit *edit) {
    const Theme::Tokens t = Theme::tokens();
    const bool shade = !Theme::isDark();
    const auto soft = [](QColor color) {
        color.setAlphaF(qMin(1.0, color.alphaF() * 2));
        return color;
    };
    for (QTextBlock block = edit->document()->begin(); block.isValid(); block = block.next()) {
        const QString text = block.text();
        QColor ink;
        QColor back;
        if (text.startsWith(QLatin1String("--- ")) || text.startsWith(QLatin1String("+++ "))) {
            ink = edit->palette().color(QPalette::PlaceholderText);
        } else if (text.startsWith(QLatin1Char('+'))) {
            ink = Theme::textTone(t.okInk, t.ok);
            if (shade) back = soft(t.okSoft);
        } else if (text.startsWith(QLatin1Char('-'))) {
            ink = Theme::textTone(t.dangerInk, t.danger);
            if (shade) back = soft(t.dangerSoft);
        } else {
            continue;
        }
        QTextCursor cursor(block);
        cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        QTextCharFormat format;
        format.setForeground(ink);
        cursor.mergeCharFormat(format);
        if (back.isValid()) {
            QTextBlockFormat line;
            line.setBackground(back);
            cursor.mergeBlockFormat(line);
        }
    }
}

/// 计划步骤的参数：原始 JSON 换成「键: 值」，值不是字符串的照紧凑 JSON 写。
QString argumentsText(const QJsonObject &arguments) {
    QStringList parts;
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        const QJsonValue value = it.value();
        QString text;
        if (value.isString()) {
            text = value.toString();
        } else if (value.isObject() || value.isArray()) {
            const QJsonDocument document =
                value.isObject() ? QJsonDocument(value.toObject()) : QJsonDocument(value.toArray());
            text = QString::fromUtf8(document.toJson(QJsonDocument::Compact));
        } else {
            text = value.toVariant().toString();
        }
        parts << it.key() + QStringLiteral(": ") + text;
    }
    return parts.join(QStringLiteral(" · "));
}

}  // namespace

AgentApprovalCard::AgentApprovalCard(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("agentApprovalCard"));
    auto *layout = new QVBoxLayout(this);
    m_title = new QLabel(this);
    m_title->setObjectName(QStringLiteral("agentApprovalTitle"));
    m_title->setTextFormat(Qt::PlainText);
    layout->addWidget(m_title);
    m_target = new QLabel(this);
    m_target->setObjectName(QStringLiteral("agentApprovalTarget"));
    m_target->setWordWrap(true);
    m_target->setTextFormat(Qt::PlainText);
    // 目标是辅助信息：次要色小字，路径照常折行、不截（批准前得看全）。
    m_target->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(m_target);
    m_summary = new QLabel(this);
    m_summary->setObjectName(QStringLiteral("agentApprovalSummary"));
    m_summary->setWordWrap(true);
    m_summary->setTextFormat(Qt::PlainText);
    layout->addWidget(m_summary);
    // play 技能的几行「名称 值」（HUD「安装并启动」）；平时藏着。
    m_playRows = new QWidget(this);
    m_playRows->setObjectName(QStringLiteral("agentApprovalPlayRows"));
    m_playForm = new QFormLayout(m_playRows);
    m_playForm->setLabelAlignment(Qt::AlignLeft);
    m_playRows->hide();
    layout->addWidget(m_playRows);
    // 计划卡的步骤：按 `plan.steps` 一步一行画，不再把预览文字整段摊开。
    m_steps = new QWidget(this);
    m_steps->setObjectName(QStringLiteral("agentApprovalSteps"));
    new QVBoxLayout(m_steps);
    m_steps->hide();
    layout->addWidget(m_steps);
    m_preview = new PreviewEdit(this);
    m_preview->setObjectName(QStringLiteral("agentEgressPreviewCard"));
    m_preview->setReadOnly(true);
    m_preview->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_preview->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // 高度由 updatePreviewHeight() 定；留着默认的可拉伸，整张卡会跟着去分对话列的空余高度。
    m_preview->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_preview->installEventFilter(this);
    layout->addWidget(m_preview);
    m_previewToggle = new QPushButton(tr("展开全文"), this);
    m_previewToggle->setObjectName(QStringLiteral("agentApprovalPreviewToggle"));
    m_previewToggle->setFocusPolicy(Qt::StrongFocus);
    m_previewToggle->setAutoDefault(false);
    m_previewToggle->setDefault(false);
    m_previewToggle->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    Theme::markIconButton(m_previewToggle);
    m_previewToggle->installEventFilter(this);
    m_previewToggle->hide();
    m_previewChevron = new Popups::ChevronRotator(
        m_previewToggle,
        [this](qreal angle) {
            if (m_previewToggle == nullptr) return;
            const Theme::Tokens t = Theme::tokens();
            const QColor ink = Theme::textTone(t.accentInk, t.deep);
            m_previewToggle->setIcon(QIcon(VersionIcons::chevronRotated(angle, 16, ink)));
        },
        m_previewToggle);
    updatePreviewToggleStyle();
    Theme::follow(m_previewToggle, [this] { updatePreviewToggleStyle(); });
    connect(m_previewToggle, &QPushButton::clicked, this, [this] {
        m_previewExpanded = !m_previewExpanded;
        if (m_previewChevron != nullptr) m_previewChevron->setOpen(m_previewExpanded, true);
        updatePreviewToggleStyle();
        updatePreviewHeight();
        if (!m_previewExpanded) {
            QTimer::singleShot(0, this, [this] {
                if (m_previewToggle != nullptr && m_previewToggle->isVisible()) {
                    AutoHeight::reveal(m_previewToggle, m_previewToggle->rect());
                }
            });
        }
    });
    layout->addWidget(m_previewToggle, 0, Qt::AlignLeft);
    m_backup = new QLabel(this);
    m_backup->setObjectName(QStringLiteral("agentApprovalBackup"));
    m_backup->setWordWrap(true);
    m_backup->setTextFormat(Qt::PlainText);
    m_backup->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(m_backup);
    // 平台查询发出去的是什么（只发标识）+ 本批合并卡的条数；没有就整行收起。
    m_note = new QLabel(this);
    m_note->setObjectName(QStringLiteral("agentApprovalNote"));
    m_note->setWordWrap(true);
    m_note->setTextFormat(Qt::PlainText);
    m_note->setForegroundRole(QPalette::PlaceholderText);
    m_note->hide();
    layout->addWidget(m_note);
    m_egress = new QLabel(this);
    m_egress->setObjectName(QStringLiteral("agentApprovalEgress"));
    m_egress->setWordWrap(true);
    m_egress->setTextFormat(Qt::PlainText);
    m_egress->setForegroundRole(QPalette::PlaceholderText);
    layout->addWidget(m_egress);
    // 为什么还要人工确认：策略回退到逐次确认的原因（严格外发、不在自动审批覆盖范围内等）。
    m_reason = new QLabel(this);
    m_reason->setObjectName(QStringLiteral("agentApprovalReason"));
    m_reason->setWordWrap(true);
    m_reason->setTextFormat(Qt::PlainText);
    layout->addWidget(m_reason);
    // 写权限不够时多一行：点「允许」之后还要过一次 Windows 的管理员确认。
    m_elevation = new QLabel(this);
    m_elevation->setObjectName(QStringLiteral("agentApprovalElevation"));
    m_elevation->setWordWrap(true);
    m_elevation->setTextFormat(Qt::PlainText);
    layout->addWidget(m_elevation);
    auto *buttons = new QHBoxLayout;
    // 只有联网工具会让这个按钮出现，所以文案说“来源”而不是“目录”。
    m_sessionAllow = new QPushButton(tr("本会话允许联网"), this);
    m_sessionAllow->setObjectName(QStringLiteral("agentApprovalSessionAllow"));
    Theme::markButton(m_sessionAllow, Theme::ButtonKind::Accent);
    m_sessionAllow->hide();
    m_allow = new QPushButton(tr("允许本次"), this);
    m_allow->setObjectName(QStringLiteral("agentApprovalAllow"));
    // 允许是这张卡要玩家做的那件事：主按钮；回车默认仍落在拒绝上（见 setRequest）。
    Theme::markButton(m_allow, Theme::ButtonKind::Primary);
    m_deny = new QPushButton(tr("拒绝"), this);
    m_deny->setObjectName(QStringLiteral("agentApprovalDeny"));
    Theme::markButton(m_deny, Theme::ButtonKind::Accent);
    m_deny->setDefault(true);
    buttons->addWidget(m_sessionAllow);
    buttons->addStretch(1);
    buttons->addWidget(m_deny);
    buttons->addWidget(m_allow);
    layout->addLayout(buttons);
    connect(m_allow, &QPushButton::clicked, this, [this] {
        if (!m_approvalId.isEmpty()) emit allowed(m_approvalId);
    });
    connect(m_deny, &QPushButton::clicked, this, [this] {
        if (!m_approvalId.isEmpty()) emit denied(m_approvalId);
    });
    connect(m_sessionAllow, &QPushButton::clicked, this, [this] {
        if (!m_approvalId.isEmpty()) emit sessionAllowed(m_approvalId);
    });
    setScale(1.0);
    // 差异与步骤标注里嵌的是色值，换主题时照当前请求重画一遍。
    Theme::follow(this, [this] {
        if (!m_playMode && !m_request.isEmpty()) restyle();
        tintWarnRows();
    });
}

void AgentApprovalCard::setScale(qreal scale) {
    if (scale != m_scale) {  // 智能体页的卡一直是 1，字体原样不碰
        HudScale::setBodyFont({m_summary, m_preview, m_previewToggle, m_sessionAllow, m_deny, m_allow}, scale);
        for (QLabel *label : m_playRows->findChildren<QLabel *>()) HudScale::setBodyFont({label}, scale);
    }
    m_scale = scale;
    const auto px = [scale](int value) { return HudScale::px(value, scale); };
    layout()->setContentsMargins(px(14), px(12), px(14), px(12));
    layout()->setSpacing(px(6));
    QFont title = m_title->font();
    title.setBold(true);
    m_title->setFont(HudScale::font(title, Theme::TextRole::Body, scale));
    for (QLabel *small : {m_target, m_backup, m_note, m_egress, m_reason, m_elevation})
        small->setFont(HudScale::font(small->font(), Theme::TextRole::Caption, scale));
    m_playForm->setContentsMargins(0, px(2), 0, px(2));
    m_playForm->setHorizontalSpacing(px(16));
    m_playForm->setVerticalSpacing(px(4));
    m_steps->layout()->setContentsMargins(0, px(4), 0, px(6));
    m_steps->layout()->setSpacing(px(8));
    updatePreviewToggleStyle();
    if (!m_playMode && !m_request.isEmpty()) restyle();
}

void AgentApprovalCard::setRequest(const QJsonObject &request) {
    m_request = request;
    m_approvalId = request.value(QStringLiteral("approvalId")).toString();
    const QJsonObject play = request.value(QStringLiteral("play")).toObject();
    const bool playMode = !play.isEmpty();
    m_playMode = playMode;
    m_deny->setDefault(!playMode);
    const QString approveText = request.value(QStringLiteral("approveText")).toString();
    const QString denyText = request.value(QStringLiteral("denyText")).toString();
    m_allow->setText(!approveText.isEmpty() ? approveText : playMode ? tr("安装并启动") : tr("允许本次"));
    m_deny->setText(!denyText.isEmpty() ? denyText : playMode ? tr("取消") : tr("拒绝"));
    m_target->setVisible(!playMode);
    m_summary->setVisible(!playMode);
    m_egress->setVisible(!playMode);
    m_reason->setVisible(!playMode);
    if (playMode) {
        setPlayRows(play);
        m_playRows->show();
        m_title->setText(tr("安装并启动"));
        m_preview->clear();
        m_preview->hide();
        m_steps->hide();
        updatePreviewHeight();
        m_backup->hide();
        m_note->hide();
        m_elevation->hide();
        m_sessionAllow->hide();
        return;
    }
    m_title->setText(tr("需要确认：%1")
                         .arg(request.value(QStringLiteral("displayName")).toString()));
    const QString target = request.value(QStringLiteral("target")).toString();
    // 计划卡的 target 是锁定实例；修复目标是摘要那一行。
    const bool planCard = !request.value(QStringLiteral("plan"))
                               .toObject()
                               .value(QStringLiteral("steps"))
                               .toArray()
                               .isEmpty();
    m_target->setText((planCard ? tr("实例：%1") : tr("目标：%1")).arg(target));
    // 联网卡的去向在「外发」那一行写全了，不再写一遍目标。
    const bool web = request.value(QStringLiteral("egress")).toObject().value(QStringLiteral("kind")).toString() ==
                     QLatin1String("web");
    m_target->setVisible(!target.isEmpty() && !web);
    m_summary->setText(request.value(QStringLiteral("summary")).toString());
    // 有序的「标签 值」行（resources.install），和 play 卡同一套画法；预览里那段拼接文字就不再显示。
    setRows(request.value(QStringLiteral("rows")).toArray(), QStringLiteral("agentApprovalRow_%1"));
    m_playRows->setVisible(m_playForm->rowCount() > 0);
    m_previewExpanded = false;
    if (m_previewChevron != nullptr) m_previewChevron->setOpen(false, false);
    restyle();
    updatePreviewToggleStyle();
    updatePreviewHeight();
    QTimer::singleShot(0, this, &AgentApprovalCard::updatePreviewHeight);
    const QString backup = request.value(QStringLiteral("backupHint")).toString();
    m_backup->setText(backup);
    m_backup->setVisible(!backup.isEmpty());
    // 平台查询卡写清发出去的是什么；合并卡写清批准后本批还盖住几条。
    QStringList notes;
    const QString platformNote = request.value(QStringLiteral("platformNote")).toString();
    if (!platformNote.isEmpty()) notes << platformNote;
    const int batchCount = request.value(QStringLiteral("batch"))
                               .toObject()
                               .value(QStringLiteral("count"))
                               .toInt(0);
    if (batchCount > 1) notes << tr("本批共 %1 项只读操作，批准后一并执行。").arg(batchCount);
    m_note->setText(notes.join(QLatin1Char('\n')));
    m_note->setVisible(!notes.isEmpty());
    const QJsonObject egress = request.value(QStringLiteral("egress")).toObject();
    // 外发行只在这一步真有内容离开本机时显示；下面这些 kind 什么都不发出本机，整行不显示。
    static const QStringList localKinds{QStringLiteral("local"), QStringLiteral("workflow-plan")};
    const bool leavesHost = !localKinds.contains(egress.value(QStringLiteral("kind")).toString());
    // 类型键（config-file 等）玩家看不懂，只写说明；没有说明整行不显示。
    const QString egressReason = egress.value(QStringLiteral("reason")).toString();
    m_egress->setText(tr("外发：%1").arg(egressReason));
    m_egress->setVisible(leavesHost && !egressReason.isEmpty());
    // 策略回退到逐次确认的原因（切了自动审批 / 完全访问仍弹卡时一眼能看出为什么）。
    // 外发行已经显示了同一句话时不再重复画一遍。
    const QString blockedReason = request.value(QStringLiteral("autoSafeReason")).toString();
    const bool duplicateEgress = leavesHost && !egressReason.isEmpty() && blockedReason == egressReason;
    m_reason->setText(blockedReason);
    m_reason->setVisible(!blockedReason.isEmpty() && !duplicateEgress);
    const QString elevation = request.value(QStringLiteral("elevation"))
                                  .toObject()
                                  .value(QStringLiteral("text"))
                                  .toString();
    m_elevation->setText(elevation);
    m_elevation->setVisible(!elevation.isEmpty());
    if (!elevation.isEmpty()) {
        const Theme::Tokens tokens = Theme::tokens();
        m_elevation->setStyleSheet(
            QStringLiteral("color: %1;").arg(Theme::textTone(tokens.warnInk, tokens.warn).name()));
    }
    m_sessionAllow->setText(request.value(QStringLiteral("approvalTier")).toString() ==
                                    QStringLiteral("platform_query")
                                ? tr("本会话允许平台查询")
                                : tr("本会话允许联网"));
    m_sessionAllow->setVisible(
        request.value(QStringLiteral("sessionAllowAvailable")).toBool(false));
}

void AgentApprovalCard::restyle() {
    const QString diff = m_request.value(QStringLiteral("diff")).toString();
    const QString preview = m_request.value(QStringLiteral("preview")).toString();
    const QJsonArray steps =
        m_request.value(QStringLiteral("plan")).toObject().value(QStringLiteral("steps")).toArray();
    setPlanSteps(steps, m_request.value(QStringLiteral("confirmEachTime")).toArray());
    m_preview->setPlainText(diff.isEmpty() ? preview : diff);
    if (!diff.isEmpty()) tintDiff(m_preview);
    // 网址没出现过：这句是拦下来的原因，用警示色。
    const Theme::Tokens t = Theme::tokens();
    m_reason->setStyleSheet(m_request.value(QStringLiteral("webUrlUnseen")).toBool()
                                ? QStringLiteral("color: %1;").arg(Theme::textTone(t.warnInk, t.warn).name())
                                : QString());
    // 计划卡由步骤行替代预览：预览里那份「目标 + 步骤 + JSON」和步骤行一模一样。
    const bool rows = !m_request.value(QStringLiteral("rows")).toArray().isEmpty();
    m_preview->setVisible(steps.isEmpty() && !rows && (!diff.isEmpty() || !preview.isEmpty()));
    updatePreviewHeight();
}

void AgentApprovalCard::setPlanSteps(const QJsonArray &steps, const QJsonArray &confirmEachTime) {
    qDeleteAll(m_steps->findChildren<QWidget *>(Qt::FindDirectChildrenOnly));
    m_steps->setVisible(!steps.isEmpty());
    const Theme::Tokens t = Theme::tokens();
    const QColor noteInk = Theme::textTone(t.accentInk, t.deep);
    for (int i = 0; i < steps.size(); ++i) {
        const QJsonObject step = steps.at(i).toObject();
        auto *row = new QWidget(m_steps);
        row->setObjectName(QStringLiteral("agentApprovalStep"));
        auto *grid = new QGridLayout(row);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setHorizontalSpacing(HudScale::px(10, m_scale));
        grid->setVerticalSpacing(1);
        auto *number = new QLabel(QString::number(i + 1), row);
        number->setForegroundRole(QPalette::PlaceholderText);
        number->setAlignment(Qt::AlignRight | Qt::AlignTop);
        number->setMinimumWidth(number->fontMetrics().horizontalAdvance(QStringLiteral("00")));
        QString reason = step.value(QStringLiteral("reason")).toString();
        if (step.value(QStringLiteral("verify")).toBool())
            reason += QCoreApplication::translate("AgentWorkflow", "（验证步）");
        // 每步的回退方式（模型写的 `rollback`）：批准之前就能看到这一步怎么撤。
        const QString rollback = step.value(QStringLiteral("rollback")).toString();
        if (!rollback.isEmpty()) reason += tr("（回退：%1）").arg(rollback);
        auto *text = new QLabel(reason, row);
        text->setObjectName(QStringLiteral("agentApprovalStepReason"));
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        if (m_scale != 1.0) HudScale::setBodyFont({number, text}, m_scale);
        // 工具名与参数一行次要小字；要单独确认的步骤在末尾用强调色标出。
        // 这一行要嵌色值所以是富文本：模型给的工具名、参数先整体转义再拼。
        QString detail = step.value(QStringLiteral("tool")).toString();
        const QString arguments = argumentsText(step.value(QStringLiteral("arguments")).toObject());
        if (!arguments.isEmpty()) detail += QStringLiteral(" · ") + arguments;
        detail = detail.toHtmlEscaped();
        if (confirmEachTime.at(i).toBool()) {
            detail += QStringLiteral("<span style=\"color:%1\">%2</span>")
                          .arg(noteInk.name(), tr(" · 执行时单独确认").toHtmlEscaped());
        }
        auto *meta = new QLabel(detail, row);
        meta->setObjectName(QStringLiteral("agentApprovalStepDetail"));
        meta->setTextFormat(Qt::RichText);
        meta->setWordWrap(true);
        meta->setForegroundRole(QPalette::PlaceholderText);
        meta->setFont(HudScale::font(meta->font(), Theme::TextRole::Caption, m_scale));
        grid->addWidget(number, 0, 0);
        grid->addWidget(text, 0, 1);
        grid->addWidget(meta, 1, 1);
        grid->setColumnStretch(1, 1);
        m_steps->layout()->addWidget(row);
    }
}

void AgentApprovalCard::setPlayRows(const QJsonObject &play) {
    // 值可以是字符串；加载器也可以是 {type, version}（版本为空只写名）；下载大小是整合包压缩包的字节数。
    const auto valueText = [](const QString &key, const QJsonValue &value) {
        if (value.isObject()) {
            const QJsonObject object = value.toObject();
            return QStringLiteral("%1 %2").arg(object.value(QStringLiteral("type")).toString(),
                                               object.value(QStringLiteral("version")).toString()).trimmed();
        }
        if (value.isDouble()) {
            if (value.toDouble() <= 0) return QString();
            const QString size = QLocale().formattedDataSize(qint64(value.toDouble()), 1, QLocale::DataSizeTraditionalFormat);
            // 总下载量拿不到：只说整合包本身多大，不编一个总数。
            return key == QLatin1String("downloadSize") ? tr("%1 整合包，模组与游戏文件另计").arg(size) : size;
        }
        return value.toString().trimmed();
    };
    const std::pair<const char *, QString> rows[] = {
        {"instanceName", tr("实例名称")}, {"minecraftVersion", tr("游戏版本")}, {"loader", tr("加载器")},
        {"modpack", tr("整合包")},        {"modpackVersion", tr("版本")},       {"source", tr("来源")},
        {"downloadSize", tr("下载")},     {"java", tr("Java")},                 {"account", tr("账号")},
    };
    QJsonArray ordered;
    for (const auto &[key, name] : rows) {
        QJsonObject row{{QStringLiteral("key"), QLatin1String(key)},
                        {QStringLiteral("label"), name},
                        {QStringLiteral("value"), valueText(QLatin1String(key), play.value(QLatin1String(key)))}};
        if (QLatin1String(key) == QLatin1String("account")) row.insert(QStringLiteral("tone"), QStringLiteral("warn"));
        ordered.append(row);
    }
    setRows(ordered, QStringLiteral("agentApprovalPlay_%1"));
}

void AgentApprovalCard::setRows(const QJsonArray &rows, const QString &objectNamePattern) {
    while (m_playForm->rowCount() > 0) m_playForm->removeRow(0);
    for (const QJsonValue &item : rows) {
        const QJsonObject row = item.toObject();
        const QString value = row.value(QStringLiteral("value")).toString().trimmed();
        if (value.isEmpty()) continue;  // 没有的行不显示
        auto *label = new QLabel(row.value(QStringLiteral("label")).toString(), m_playRows);
        label->setTextFormat(Qt::PlainText);
        label->setForegroundRole(QPalette::PlaceholderText);
        auto *text = new QLabel(value, m_playRows);
        text->setObjectName(objectNamePattern.arg(row.value(QStringLiteral("key")).toString()));
        text->setTextFormat(Qt::PlainText);
        text->setWordWrap(true);
        if (m_scale != 1.0) HudScale::setBodyFont({label, text}, m_scale);
        // 警示行（行里 tone 为 warn）：用样式表上色，调色板留不住（见 HudConversation 的 markSecondary）。
        if (row.value(QStringLiteral("tone")).toString() == QLatin1String("warn")) {
            text->setProperty("approvalWarn", true);
            tintWarnRows();
        }
        m_playForm->addRow(label, text);
    }
}

void AgentApprovalCard::tintWarnRows() {
    const Theme::Tokens t = Theme::tokens();
    const QString color = Theme::textTone(t.warnInk, t.warn).name(QColor::HexArgb);
    for (QLabel *text : m_playRows->findChildren<QLabel *>()) {
        if (text->property("approvalWarn").toBool()) text->setStyleSheet(QStringLiteral("color: %1;").arg(color));
    }
}

void AgentApprovalCard::updatePreviewToggleStyle() {
    if (m_previewToggle == nullptr) return;
    const Theme::Tokens t = Theme::tokens();
    const QColor ink = Theme::textTone(t.accentInk, t.deep);
    m_previewToggle->setText(m_previewExpanded ? tr("收起") : tr("展开全文"));
    const qreal angle = m_previewChevron != nullptr ? m_previewChevron->angle() : (m_previewExpanded ? 180.0 : 0.0);
    m_previewToggle->setIcon(QIcon(VersionIcons::chevronRotated(angle, 16, ink)));
    m_previewToggle->setIconSize(QSize(HudScale::px(16, m_scale), HudScale::px(16, m_scale)));
    m_previewToggle->setStyleSheet(QStringLiteral(
        "QPushButton { border: none; border-radius: 6px; padding: 3px 6px; background: transparent;"
        " color: %1; text-align: left; }"
        "QPushButton:hover { background: %2; }"
        "")
                                       .arg(ink.name(QColor::HexArgb), t.hover.name(QColor::HexArgb)));
    m_previewToggle->setProperty("wtfmlRingRadius", 6);  // 键盘焦点环由 Theme 的 FocusRingPainter 画（1.5px）
}

void AgentApprovalCard::updatePreviewHeight() {
    if (m_preview == nullptr || m_previewToggle == nullptr || m_fittingPreview) return;
    if (m_preview->isHidden()) {
        m_previewToggle->setVisible(false);
        return;
    }
    m_fittingPreview = true;
    m_preview->ensurePolished();
    const int chrome = m_preview->isVisible() && m_preview->viewport()->height() > 0
                           ? qMax(2 * m_preview->frameWidth(),
                                  m_preview->height() - m_preview->viewport()->height())
                           : 2 * m_preview->frameWidth();
    const int lineSpacing = qMax(1, m_preview->fontMetrics().lineSpacing());
    const qreal docMargin = m_preview->document()->documentMargin();
    qreal full = 2.0 * docMargin;
    // QPlainTextEdit 首块从视口 y=0 起绘（上下留白由 QSS padding 在 chrome 里给），
    // 收起态只取前 8 个视觉行的精确高度，避免第 9 行顶部露进视口。
    qreal firstEight = 0.0;
    int visualLines = 0;
    auto *docLayout = m_preview->document()->documentLayout();
    for (QTextBlock block = m_preview->document()->begin(); block.isValid(); block = block.next()) {
        const qreal blockHeight = docLayout != nullptr ? docLayout->blockBoundingRect(block).height() : 0.0;
        const int lines = qMax(1, block.lineCount());
        const qreal effective = blockHeight > 0.0 ? blockHeight : qreal(lines * lineSpacing);
        if (visualLines < kPreviewCollapsedLines) {
            const int take = qMin(lines, kPreviewCollapsedLines - visualLines);
            firstEight += effective * (qreal(take) / qreal(lines));
        }
        visualLines += lines;
        full += effective;
    }
    const int fullContent = int(std::ceil(full)) + 1;
    const int collapsedContent = int(std::floor(qMin(firstEight, qreal(lineSpacing * kPreviewCollapsedLines))));
    const bool overflow = visualLines > kPreviewCollapsedLines;
    if (!overflow) {
        m_previewExpanded = false;
        m_previewToggle->setVisible(false);
    } else {
        m_previewToggle->setVisible(true);
    }
    const int targetContent = (!overflow || m_previewExpanded)
                                  ? qMax(lineSpacing + qRound(2.0 * docMargin) + 1, fullContent)
                                  : collapsedContent;
    const int height = targetContent + chrome;
    if (m_preview->minimumHeight() != height || m_preview->maximumHeight() != height) {
        m_preview->setFixedHeight(height);
    }
    m_preview->verticalScrollBar()->setValue(0);
    m_fittingPreview = false;
}

bool AgentApprovalCard::eventFilter(QObject *watched, QEvent *event) {
    if (watched == m_preview) {
        switch (event->type()) {
        case QEvent::Resize:
            QTimer::singleShot(0, this, &AgentApprovalCard::updatePreviewHeight);
            break;
        case QEvent::Show:
        case QEvent::FontChange:
        case QEvent::StyleChange:
        case QEvent::LanguageChange:
            updatePreviewHeight();
            QTimer::singleShot(0, this, &AgentApprovalCard::updatePreviewHeight);
            break;
        default:
            break;
        }
    } else if (watched == m_previewToggle) {
        if (event->type() == QEvent::ShortcutOverride) {
            const int key = static_cast<QKeyEvent *>(event)->key();
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                event->accept();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent *>(event)->key();
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                m_previewToggle->click();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void AgentApprovalCard::paintEvent(QPaintEvent *) {
    // 和工具卡同一档的中性抬升面（#209：警示暖色在深色主题下是一块浑浊的棕，和冷调磨砂格格不入）；
    // 轻重交给按钮：允许是主按钮。
    paintAgentSoftPanel(this, 12 * m_scale);
}
