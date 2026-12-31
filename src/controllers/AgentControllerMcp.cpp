/**
 * @file AgentControllerMcp.cpp
 * @brief `AgentController` 的 MCP 服务器页与确认闸（见 .hpp）。
 *
 * 配置由 `McpTrustStore` 保存、进程由 `McpManager` 管理；启动/重连前必须让用户确认
 * 可执行文件身份，改配置后下次启动要重新确认。
 */

#include "AgentController.hpp"

#include "AgentControllerInternals.hpp"

#include "AgentPage.hpp"

#include "AgentMcpPage.hpp"
#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include "agent/McpClient.hpp"
#include "agent/McpTypes.hpp"

#include <QCoreApplication>
#include <QRegularExpression>
#include <QTimer>
#include <QUuid>

using namespace AgentControllerInternals;

void AgentController::stopMcpServers() {
    if (m_mcpManager != nullptr) m_mcpManager->stopAll();
}

AgentView::McpServerDraft AgentController::draftFrom(const McpServerConfig &server) const {
    AgentView::McpServerDraft draft;
    draft.id = server.id;
    draft.name = server.name;
    draft.command = server.command;
    draft.arguments = server.arguments.join(QChar('\n'));
    draft.workingDirectory = server.workingDirectory;
    draft.environmentNames = server.environmentNames.join(QStringLiteral(", "));
    draft.enabled = server.enabled;
    return draft;
}

McpServerConfig AgentController::serverFrom(const AgentView::McpServerDraft &draft) const {
    McpServerConfig server;
    server.id = draft.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : draft.id;
    server.name = draft.name;
    server.command = draft.command;
    for (const QString &line : draft.arguments.split(QChar('\n'), Qt::SkipEmptyParts)) {
        const QString argument = line.trimmed();
        if (!argument.isEmpty()) server.arguments.append(argument);
    }
    server.workingDirectory = draft.workingDirectory;
    const QStringList names =
        draft.environmentNames.split(QRegularExpression(QStringLiteral("[,;\\s]+")),
                                     Qt::SkipEmptyParts);
    for (const QString &name : names) {
        if (!name.trimmed().isEmpty()) server.environmentNames.append(name.trimmed());
    }
    server.enabled = draft.enabled;
    return server;
}

void AgentController::refreshMcpPage() {
    if (m_mcpPage == nullptr || m_mcpManager == nullptr) return;
    QList<AgentView::McpServerRow> rows;
    for (const McpServerConfig &server : m_mcpManager->servers()) {
        AgentView::McpServerRow row;
        row.id = server.id;
        row.name = server.name;
        row.command = server.command;
        row.enabled = server.enabled;
        row.state = McpClient::stateName(m_mcpManager->state(server.id));
        row.detail = m_mcpManager->stateDetail(server.id);
        McpConfirmation confirmation;
        if (m_mcpStore.confirmation(server.id, &confirmation) &&
            confirmation.configHash == server.configHash()) {
            row.identityShort = confirmation.identity.sha256.left(12);
        }
        for (const McpToolDescriptor &tool : m_mcpManager->tools()) {
            if (tool.serverId == server.id) ++row.toolCount;
        }
        rows.append(row);
    }
    m_mcpPage->setServers(rows);
}

bool AgentController::confirmAndStart(const QString &serverId, bool reconnect) {
    if (m_mcpManager == nullptr) return false;
    McpTrustStore::GateResult gate;
    QString problem;
    const McpManager::StartResult result =
        reconnect ? m_mcpManager->reconnect(serverId, &gate, &problem)
                  : m_mcpManager->start(serverId, &gate, &problem);
    if (result == McpManager::StartResult::Blocked) {
        if (m_page != nullptr) m_page->showNotice(problem);
        if (m_mcpPage != nullptr) m_mcpPage->setLog(problem);
        refreshMcpPage();
        return false;
    }
    if (result == McpManager::StartResult::Started) {
        refreshMcpPage();
        return true;
    }
    QString text = QCoreApplication::translate("AgentController", "服务器：%1\n%2\n\n参数：%3\n工作目录：%4\n环境变量：%5\n\n该服务器以当前 Windows 用户权限运行，可能读写本机文件与网络；仅添加可信服务器。")
                       .arg(gate.server.name, gate.identity.summary(),
                            gate.server.arguments.isEmpty()
                                ? QCoreApplication::translate("AgentController", "（无）")
                                : gate.server.arguments.join(QStringLiteral("  ")),
                            gate.server.workingDirectory.isEmpty()
                                ? QCoreApplication::translate("AgentController", "（智能体数据目录）")
                                : gate.server.workingDirectory,
                            gate.server.environmentNames.isEmpty()
                                ? QCoreApplication::translate("AgentController", "仅系统必需项（SystemRoot、PATH）")
                                : QCoreApplication::translate("AgentController", "系统必需项（SystemRoot、PATH）及 %1")
                                      .arg(gate.server.environmentNames.join(QCoreApplication::translate("AgentController", "、"))));
    if (!gate.reason.isEmpty()) text = gate.reason + QStringLiteral("\n\n") + text;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question,
        reconnect ? QCoreApplication::translate("AgentController", "重新连接 MCP 服务器") : QCoreApplication::translate("AgentController", "启动 MCP 服务器"),
        text, QStringList{QCoreApplication::translate("AgentController", "确认并连接"), QCoreApplication::translate("AgentController", "取消")}, 1, 1);
    if (choice != 0) {
        if (m_mcpPage != nullptr) m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已取消：未启动服务器。"));
        refreshMcpPage();
        return false;
    }
    McpTrustStore::GateResult confirmed;
    if (!m_mcpStore.confirm(serverId,
                            reconnect ? QStringLiteral("reconnect") : QStringLiteral("start"),
                            &confirmed, &problem)) {
        if (m_page != nullptr) m_page->showNotice(problem);
        refreshMcpPage();
        return false;
    }
    const McpManager::StartResult started = m_mcpManager->startConfirmed(serverId, &problem);
    if (started != McpManager::StartResult::Started) {
        if (m_page != nullptr) m_page->showNotice(problem);
        if (m_mcpPage != nullptr) m_mcpPage->setLog(problem);
    }
    refreshMcpPage();
    return started == McpManager::StartResult::Started;
}

void AgentController::onMcpConnect(const QString &serverId) {
    const bool wasConnected = m_mcpManager != nullptr &&
                              m_mcpManager->state(serverId) != McpClient::State::Idle;
    confirmAndStart(serverId, wasConnected);
}

void AgentController::onMcpDisconnect(const QString &serverId) {
    if (m_mcpManager == nullptr) return;
    m_mcpManager->stop(serverId);
    if (m_mcpPage != nullptr) m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已断开。重新连接前须再次确认。"));
    refreshMcpPage();
}

void AgentController::onMcpAdd() {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    AgentView::McpServerDraft draft;
    draft.enabled = true;
    if (!AgentMcpPage::editDraft(m_mcpPage, QCoreApplication::translate("AgentController", "添加 MCP 服务器"), &draft)) return;
    const McpServerConfig server = serverFrom(draft);
    const QString problem = McpTrustStore::validateConfig(server);
    if (!problem.isEmpty()) {
        m_mcpPage->setLog(problem);
        return;
    }
    QString saveProblem;
    if (!m_mcpStore.upsert(server, &saveProblem)) {
        m_mcpPage->setLog(saveProblem);
        return;
    }
    m_mcpManager->reload(&saveProblem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已保存「%1」，首次启动前须确认可执行文件身份。")
                          .arg(server.name));
    refreshMcpPage();
}

void AgentController::onMcpEdit(const QString &serverId) {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    McpServerConfig existing;
    for (const McpServerConfig &server : m_mcpManager->servers()) {
        if (server.id == serverId) existing = server;
    }
    if (!existing.isValid()) return;
    AgentView::McpServerDraft draft = draftFrom(existing);
    if (!AgentMcpPage::editDraft(m_mcpPage, QCoreApplication::translate("AgentController", "编辑 MCP 服务器"), &draft)) return;
    const McpServerConfig updated = serverFrom(draft);
    const QString problem = McpTrustStore::validateConfig(updated);
    if (!problem.isEmpty()) {
        m_mcpPage->setLog(problem);
        return;
    }
    if (m_mcpManager->state(serverId) != McpClient::State::Idle) {
        // 改配置就断开：重启必须重新确认，不能拿旧确认继续跑。
        m_mcpManager->stop(serverId);
    }
    QString saveProblem;
    if (!m_mcpStore.upsert(updated, &saveProblem)) {
        m_mcpPage->setLog(saveProblem);
        return;
    }
    m_mcpManager->reload(&saveProblem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已保存「%1」；配置已变更，下次启动须重新确认。")
                          .arg(updated.name));
    refreshMcpPage();
}

void AgentController::onMcpRemove(const QString &serverId) {
    if (m_mcpManager == nullptr || m_mcpPage == nullptr) return;
    const int choice = InlineMessage::ask(
        m_overlay, MessageKind::Question, QCoreApplication::translate("AgentController", "删除 MCP 服务器"),
        QCoreApplication::translate("AgentController", "删除此服务器的配置和确认记录；仅删除配置，不删除本机程序。"),
        QStringList{QCoreApplication::translate("AgentController", "删除"),
                    QCoreApplication::translate("AgentController", "取消")},
        1, 1);
    if (choice != 0) return;
    m_mcpManager->stop(serverId);
    QString problem;
    if (!m_mcpStore.remove(serverId, &problem)) {
        m_mcpPage->setLog(problem);
        return;
    }
    m_mcpManager->reload(&problem);
    m_mcpPage->setLog(QCoreApplication::translate("AgentController", "已删除。"));
    refreshMcpPage();
}

void AgentController::openMcpSettings() {
    if (m_overlay == nullptr || m_mcpManager == nullptr) return;
    // 「MCP 服务器…」就在设置页里，点它的时候覆盖层正被设置页自己占着：直接 showPage()
    // 返回 false，按钮就「点了没反应」。用户亲手点的入口按全窗规矩来（同 openSettings()）：
    // 静默收掉占着的那一层，排到下一轮再开。
    if (m_overlay->isOpen()) {
        if (!m_mcpOpenQueued && m_overlay->evict()) {
            m_mcpOpenQueued = true;
            QTimer::singleShot(0, this, [this] {
                m_mcpOpenQueued = false;
                openMcpSettings();
            });
        }
        return;
    }
    if (m_mcpPage == nullptr) {
        auto *page = new AgentMcpPage(nullptr);
        m_mcpPage = page;
        connect(page, &AgentMcpPage::addRequested, this, &AgentController::onMcpAdd);
        connect(page, &AgentMcpPage::editRequested, this, &AgentController::onMcpEdit);
        connect(page, &AgentMcpPage::removeRequested, this, &AgentController::onMcpRemove);
        connect(page, &AgentMcpPage::connectRequested, this, &AgentController::onMcpConnect);
        connect(page, &AgentMcpPage::disconnectRequested, this, &AgentController::onMcpDisconnect);
        connect(page, &AgentMcpPage::refreshRequested, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::serversChanged, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::toolsChanged, this, &AgentController::refreshMcpPage);
        connect(m_mcpManager, &McpManager::serverStateChanged, this,
                [this](const QString &, const QString &, const QString &detail) {
                    if (m_mcpPage != nullptr && !detail.isEmpty()) m_mcpPage->setLog(detail);
                    refreshMcpPage();
                });
        connect(m_mcpManager, &McpManager::logLine, this,
                [this](const QString &serverId, const QString &text) {
                    if (m_mcpPage != nullptr) {
                        m_mcpPage->setLog(QCoreApplication::translate("AgentController", "%1：%2").arg(serverId, text));
                    }
                });
    }
    m_mcpManager->reload(nullptr);
    refreshMcpPage();
    m_overlay->showPage(m_mcpPage, QCoreApplication::translate("AgentController", "MCP 服务器"));
}
