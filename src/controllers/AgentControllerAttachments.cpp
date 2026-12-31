/**
 * @file AgentControllerAttachments.cpp
 * @brief `AgentController` 的附件采集、编码、预检弹窗与气泡小卡（#389）。
 *
 * 采集（选文件 / 拖入）只解码进内存并摆进页面的附件条；**发送时**才重编码、预检、落盘。
 * 预检不通过 → 弹窗列原因 → 不发请求、不清输入框与待发附件。
 */

#include "AgentController.hpp"

#include "AgentPage.hpp"

#include "AgentControllerInternals.hpp"

#include "agent/AgentAttachmentStore.hpp"
#include "agent/AgentSettings.hpp"

#include "AgentProviderCatalog.hpp"
#include "AgentViewTypes.hpp"
#include "InlineMessage.hpp"
#include "OverlayHost.hpp"

#include <QCoreApplication>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QUrl>

using namespace AgentControllerInternals;

namespace {

/// 只收这四种：GIF（动图）、SVG、HEIC、TIFF 明确拒绝并给原因。
bool isSupportedImageSuffix(const QString &suffix) {
    static const QStringList supported{QStringLiteral("png"), QStringLiteral("jpg"),
                                       QStringLiteral("jpeg"), QStringLiteral("webp"),
                                       QStringLiteral("bmp")};
    return supported.contains(suffix);
}

}  // namespace

void AgentController::onAttachmentsPick() {
    if (m_page == nullptr) return;
    const QStringList paths = QFileDialog::getOpenFileNames(
        m_page, QCoreApplication::translate("AgentController", "添加图片"), QString(),
        QCoreApplication::translate("AgentController", "图片 (*.png *.jpg *.jpeg *.webp *.bmp)"));
    if (paths.isEmpty()) return;
    onAttachmentFiles(paths);
}

void AgentController::onAttachmentFiles(const QStringList &paths) {
    if (m_page == nullptr || paths.isEmpty()) return;
    QList<AgentView::PendingAttachment> added;
    for (const QString &path : paths) {
        const QFileInfo info(path);
        const QString suffix = info.suffix().toLower();
        if (!isSupportedImageSuffix(suffix)) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "不支持这种格式：%1")
                                   .arg(suffix.isEmpty() ? info.fileName() : suffix));
            continue;
        }
        QImageReader reader(path);
        reader.setAutoTransform(true);
        QString problem;
        if (!AgentAttachmentStore::checkSourceSize(reader.size(), &problem)) {
            m_page->showNotice(problem);
            continue;
        }
        const QImage image = reader.read();
        if (image.isNull()) {
            m_page->showNotice(QCoreApplication::translate("AgentController", "无法读取这张图片"));
            continue;
        }
        AgentView::PendingAttachment attachment;
        attachment.name = info.fileName();
        attachment.image = image;
        attachment.sourcePath = path;
        added.append(attachment);
    }
    if (!added.isEmpty()) m_page->addPendingAttachments(added);
}

QList<EncodedAttachment> AgentController::encodePending(
    const QList<AgentView::PendingAttachment> &attachments) const {
    QList<EncodedAttachment> items;
    items.reserve(attachments.size());
    for (const AgentView::PendingAttachment &pending : attachments) {
        EncodedAttachment item;
        if (!pending.image.isNull()) {
            AgentAttachmentStore::encodeImage(pending.image, pending.name, &item);
        } else {
            AgentAttachmentStore::encodeText(pending.text, pending.name, &item);
        }
        item.sourcePath = pending.sourcePath;
        items.append(item);
    }
    return items;
}

void AgentController::showAttachmentsBlocked(const AgentAttachmentPolicy::Result &result,
                                            int itemCount) const {
    QStringList lines;
    int blocked = 0;      // 逐条拦下的附件数（预检里每个附件最多出一条 Block）
    bool allBlocked = false;  // 有一条全局原因（数量 / 合计 / 配额 / 模型能力）时整批都发不出去
    for (const AgentAttachmentPolicy::Issue &issue : result.issues) {
        if (issue.severity != AgentAttachmentPolicy::Severity::Block) continue;
        lines.append(issue.attachmentName.isEmpty()
                         ? QStringLiteral("· %1").arg(issue.message)
                         : QCoreApplication::translate("AgentController", "· %1：%2").arg(issue.attachmentName, issue.message));
        if (issue.attachmentName.isEmpty()) {
            allBlocked = true;
        } else {
            ++blocked;
        }
    }
    const int count = qMax(1, allBlocked ? itemCount : blocked);
    const QString text =
        QCoreApplication::translate("AgentController", "有 %1 个附件无法发送：").arg(count) +
        QLatin1Char('\n') + lines.join(QLatin1Char('\n')) + QLatin1Char('\n') +
        QCoreApplication::translate("AgentController",
                                    "已保留在输入框。请更换为支持图片的模型，或移除这些附件后再发送。");
    const QString title = QCoreApplication::translate("AgentController", "附件不能发送");
    if (m_overlay != nullptr) {
        InlineMessage::warning(m_overlay, title, text);
    } else if (m_page != nullptr) {
        m_page->showNotice(text);
    }
}

bool AgentController::confirmImageEgress(const AgentAttachmentPolicy::Result &result,
                                         const QList<EncodedAttachment> &items) {
    bool strict = false;
    bool firstTime = false;
    for (const AgentAttachmentPolicy::Issue &issue : result.issues) {
        if (issue.severity != AgentAttachmentPolicy::Severity::Confirm) continue;
        if (issue.code == QLatin1String("strict_egress")) strict = true;
        if (issue.code == QLatin1String("cloud_first_time")) firstTime = true;
    }
    int images = 0;
    qint64 largest = 0;
    for (const EncodedAttachment &item : items) {
        if (item.mimeType == QLatin1String("text/plain")) continue;
        ++images;
        largest = qMax(largest, qint64(item.bytes.size()));
    }
    const QString host = QUrl(m_profile.baseUrl).host();
    QString body = QCoreApplication::translate("AgentController", "%1 张图片将发送到 %2。").arg(images).arg(host);
    body += QLatin1Char('\n') +
            QCoreApplication::translate("AgentController", "图片将以重新编码后的画面发送（长边不超过 %1 像素），单张约 %2 KB。")
                .arg(AgentAttachmentStore::encodeLongEdge())
                .arg(qMax<qint64>(1, largest / 1024));
    body += QLatin1Char('\n') + QCoreApplication::translate("AgentController", "之后每一轮对话都会重发。");
    body += QLatin1Char('\n') +
            QCoreApplication::translate("AgentController", "图片不经过文本脱敏：画面里的账号、密钥、聊天内容都不会被遮挡。");
    const QString note = (firstTime && !strict) ? QCoreApplication::translate("AgentController", "发送后可在此配置里不再提示。") : QString();
    if (m_overlay == nullptr) {
        if (m_page != nullptr) m_page->showNotice(QCoreApplication::translate("AgentController", "无法显示外发确认，未发送。"));
        return false;
    }
    const int clicked = InlineMessage::ask(m_overlay, MessageKind::Question,
                                           QCoreApplication::translate("AgentController", "这些附件会发送给模型服务"), body,
                                           {QCoreApplication::translate("AgentController", "发送"), QCoreApplication::translate("AgentController", "取消")}, /*defaultIndex=*/1,
                                           /*destructiveIndex=*/-1, false, note);
    if (clicked != 0) return false;
    if (firstTime && !strict && !m_profile.imageEgressAcknowledged) {
        m_profile.imageEgressAcknowledged = true;
        AgentSettings::saveProfile(m_profile, nullptr);
    }
    return true;
}

AgentView::Message AgentController::viewMessageOf(const Agent::Message &message) {
    AgentView::Message view = AgentControllerInternals::viewMessage(message);
    for (const Agent::Attachment &attachment : message.attachments) {
        AgentView::AttachmentChip chip;
        chip.name = attachment.fileName;
        const QString size = QStringLiteral("%1 KB").arg(qMax<qint64>(1, attachment.bytes / 1024));
        chip.detail = attachment.isText()
                          ? size
                          : QStringLiteral("%1×%2 · %3").arg(attachment.width).arg(attachment.height).arg(size);
        // 会话目录被外部删掉时拿不到缩略图：界面画灰底占位加文件名，不弹窗。
        if (!attachment.isText()) chip.thumb = m_attachments.thumbnail(m_session.meta.id, attachment);
        view.attachments.append(chip);
    }
    return view;
}

QList<AgentView::Message> AgentController::viewMessagesOf(const QList<Agent::Message> &messages) {
    QList<AgentView::Message> views;
    views.reserve(messages.size());
    for (const Agent::Message &message : messages) {
        if (message.role == Agent::Role::Tool) continue;  // 工具结果用 tool card 呈现
        views.append(viewMessageOf(message));
    }
    return views;
}
