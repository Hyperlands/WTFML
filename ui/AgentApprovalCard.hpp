/**
 * @file AgentApprovalCard.hpp
 * @brief 写/外发审批卡：目标、摘要、预览/diff、备份提示、允许/拒绝。
 *
 * `sessionAllowAvailable` 只对实现了会话放行的工具为真：联网工具 `web.search` / `web.fetch`
 * （「本会话允许联网」）与平台查询档（「本会话允许平台查询」，只发 SHA-1 / 项目号）。
 * 工作区写、外部 MCP 与真实写入各档都是假，按钮一直隐藏；严格外发模式下两档都不给这颗按钮（#221 第 5 项）。
 *
 * 两个可选字段（HUD 方案 §6.2）：`approveText` / `denyText` 有值就用作两颗按钮的字，
 * 没有就照旧「允许本次」「拒绝」。
 *
 * play 技能（请求里带 `play` 对象，HUD 的「安装并启动」）：标题「安装并启动」，正文换成几行
 * 「名称 值」（`instanceName` / `minecraftVersion` / `loader`（{type, version}）/ `modpack` /
 * `modpackVersion` / `source` / `downloadSize`（字节）/ `java` / `account`，没有的行不显示；
 * `account` 用警示色），默认字「安装并启动」「取消」，「取消」不设为默认钮；
 * 普通卡的默认钮是「拒绝」。
 *
 * 普通卡带 `rows`（有序数组，每项 {key, label, value}，如 `resources.install`）时，
 * 在摘要下按序画同样的「名称 值」行，值为空的不出，预览框不再显示。
 *
 * 外观（#209）：和工具卡同一档的中性面，两种卡的允许都是主按钮；差异按增删着色；
 * 计划卡按 `plan.steps` 一步一行（参数写成「键: 值」，要单独确认的步骤末尾标出），
 * 不再摊开预览文字，第二行写「实例：」（单步卡仍是「目标：」）。
 * 外发行只写说明，不写类型键；没有说明、或这一步什么都不发出本机（`local`、`workflow-plan`）
 * 时整行不显示。
 */

#pragma once

#include <QJsonObject>
#include <QWidget>

class QFormLayout;
class QJsonArray;
class QLabel;
namespace Popups { class ChevronRotator; }
class QPlainTextEdit;
class QPushButton;

class AgentApprovalCard : public QWidget {
    Q_OBJECT

public:
    explicit AgentApprovalCard(QWidget *parent = nullptr);

    void setRequest(const QJsonObject &request);
    QString approvalId() const { return m_approvalId; }
    /// 当前这张是不是 play 请求（「安装并启动」）。
    bool isPlayMode() const { return m_playMode; }
    /// 尺寸和字号按 @p scale 换算（`HudScale`）：只有 HUD 会给 1 以外的值。按钮的内边距由外面那层浮层的样式表管。
    void setScale(qreal scale);

signals:
    void allowed(const QString &approvalId);
    void denied(const QString &approvalId);
    /// 本会话允许：这一次照常执行，同一档在本会话内不再逐次确认。
    void sessionAllowed(const QString &approvalId);

protected:
    void paintEvent(QPaintEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void updatePreviewHeight();
    void setPlayRows(const QJsonObject &play);
    /// 按序画「标签 值」两列（`rows` 每项 {key, label, value[, tone]}，`tone` 为 `warn` 的行用警示色），值为空的行不出。
    void setRows(const QJsonArray &rows, const QString &objectNamePattern);
    /// 带 `approvalWarn` 属性的行换成当前主题的警示色（行里 `tone` 为 `warn` 的那几行）。
    void tintWarnRows();
    void updatePreviewToggleStyle();
    void restyle();
    void setPlanSteps(const QJsonArray &steps, const QJsonArray &confirmEachTime);

    QJsonObject m_request;
    QString m_approvalId;
    QLabel *m_title = nullptr;
    QLabel *m_target = nullptr;
    QLabel *m_summary = nullptr;
    QPlainTextEdit *m_preview = nullptr;
    QPushButton *m_previewToggle = nullptr;
    Popups::ChevronRotator *m_previewChevron = nullptr;
    QLabel *m_backup = nullptr;
    /// 平台查询发出去的是什么 + 本批合并卡的条数；没有对应字段时隐藏。
    QLabel *m_note = nullptr;
    /// 写权限不够时那一行（「点「允许」后还要过 UAC」）。没有 `elevation` 对象时隐藏。
    QLabel *m_elevation = nullptr;
    QLabel *m_egress = nullptr;
    QLabel *m_reason = nullptr;
    QPushButton *m_allow = nullptr;
    QPushButton *m_deny = nullptr;
    QPushButton *m_sessionAllow = nullptr;
    QWidget *m_playRows = nullptr;
    QWidget *m_steps = nullptr;
    QFormLayout *m_playForm = nullptr;
    qreal m_scale = 1.0;
    bool m_playMode = false;
    bool m_previewExpanded = false;
    bool m_fittingPreview = false;
};
