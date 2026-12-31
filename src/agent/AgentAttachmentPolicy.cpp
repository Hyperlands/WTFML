/**
 * @file AgentAttachmentPolicy.cpp
 * @brief 发送前预检的规则（见 .hpp）。
 */

#include "AgentAttachmentPolicy.hpp"

#include "AgentEgressPolicy.hpp"
#include "AgentPaths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

namespace {

QString megabytes(qint64 bytes) {
    return QString::number(double(bytes) / (1024.0 * 1024.0), 'f', 0);
}

bool isInsideDataDir(const QString &sourcePath) {
    if (sourcePath.trimmed().isEmpty()) return false;
    const QString root = QDir::cleanPath(AgentPaths::dataDir());
    const QString clean = QDir::cleanPath(QFileInfo(sourcePath).absoluteFilePath());
    if (clean.isEmpty() || root.isEmpty()) return false;
    const QString prefix = root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/');
    return clean == root || clean.startsWith(prefix, Qt::CaseInsensitive);
}

AgentAttachmentPolicy::Issue block(const char *code, const QString &name, const QString &message) {
    AgentAttachmentPolicy::Issue issue;
    issue.severity = AgentAttachmentPolicy::Severity::Block;
    issue.code = QString::fromLatin1(code);
    issue.attachmentName = name;
    issue.message = message;
    return issue;
}

AgentAttachmentPolicy::Issue confirm(const char *code, const QString &name, const QString &message) {
    AgentAttachmentPolicy::Issue issue;
    issue.severity = AgentAttachmentPolicy::Severity::Confirm;
    issue.code = QString::fromLatin1(code);
    issue.attachmentName = name;
    issue.message = message;
    return issue;
}

}  // namespace

namespace AgentAttachmentPolicy {

ImageSupport imageSupport(const QString &imageInput, std::optional<bool> liveSupportsImages) {
    const QString mode = imageInput.trimmed().toLower();
    if (mode == QLatin1String("yes")) return ImageSupport::Supported;
    if (mode == QLatin1String("no")) return ImageSupport::Unsupported;
    // auto：只认接口给的结论（模型列表声明或实测）；没有结论就是无法确认，不拿内置目录的旧标记充数。
    if (!liveSupportsImages.has_value()) return ImageSupport::Unknown;
    return liveSupportsImages.value() ? ImageSupport::Supported : ImageSupport::Unsupported;
}

bool Result::hasBlock() const {
    for (const Issue &issue : issues) {
        if (issue.severity == Severity::Block) return true;
    }
    return false;
}

bool Result::needsConfirm() const {
    for (const Issue &issue : issues) {
        if (issue.severity == Severity::Confirm) return true;
    }
    return false;
}

Result evaluate(const Request &request) {
    Result result;
    if (request.items.size() > AgentAttachmentStore::maxAttachments()) {
        result.issues.append(block("count_exceeded", QString(),
                                   QCoreApplication::translate("AgentAttachmentPolicy", "一次最多附 %1 个附件").arg(AgentAttachmentStore::maxAttachments())));
    }

    qint64 total = 0;
    bool hasImage = false;
    for (const EncodedAttachment &item : request.items) {
        const QString name = item.fileName;
        if (!item.problem.isEmpty()) {
            result.issues.append(block("not_readable", name, item.problem));
            continue;
        }
        if (!item.sourcePath.trimmed().isEmpty()) {
            const QString fileName = QFileInfo(item.sourcePath).fileName();
            if (AgentEgressPolicy::isCredentialFileName(item.sourcePath) ||
                fileName.compare(QLatin1String("dev-login.json"), Qt::CaseInsensitive) == 0) {
                result.issues.append(block("credential_path", name, QCoreApplication::translate("AgentAttachmentPolicy", "文件名像凭据文件，不允许作为附件")));
                continue;
            }
            if (isInsideDataDir(item.sourcePath)) {
                result.issues.append(block("inside_data_dir", name,
                                           QCoreApplication::translate("AgentAttachmentPolicy", "该文件位于启动器数据目录，不允许作为附件")));
                continue;
            }
        }
        const bool text = item.mimeType == QLatin1String("text/plain");
        if (text) {
            if (item.bytes.size() > AgentAttachmentStore::maxTextBytes()) {
                result.issues.append(block("text_too_large", name,
                                           QCoreApplication::translate("AgentAttachmentPolicy", "单个文本附件超过 %1 KB")
                                               .arg(AgentAttachmentStore::maxTextBytes() / 1024)));
                continue;
            }
        } else {
            hasImage = true;
            if (item.bytes.size() > AgentAttachmentStore::maxImageBytes()) {
                result.issues.append(block("too_large", name,
                                           QCoreApplication::translate("AgentAttachmentPolicy", "单张图片超过 %1 MB")
                                               .arg(megabytes(AgentAttachmentStore::maxImageBytes()))));
                continue;
            }
        }
        total += item.bytes.size();
    }

    if (total > AgentAttachmentStore::maxTotalBytes()) {
        result.issues.append(block("total_too_large", QString(),
                                   QCoreApplication::translate("AgentAttachmentPolicy", "本次附件合计超过 %1 MB")
                                       .arg(megabytes(AgentAttachmentStore::maxTotalBytes()))));
    }
    if (request.sessionQuota > 0 && request.sessionBytes + total > request.sessionQuota) {
        result.issues.append(block("quota_exceeded", QString(),
                                   QCoreApplication::translate("AgentAttachmentPolicy", "会话附件已占满 %1 MB").arg(megabytes(request.sessionQuota))));
    }

    if (hasImage) {
        switch (imageSupport(request.imageInput, request.liveSupportsImages)) {
        case ImageSupport::Unsupported:
            result.issues.append(block("model_unsupported", QString(), QCoreApplication::translate("AgentAttachmentPolicy", "当前模型不接受图片输入（接口已确认）")));
            break;
        case ImageSupport::Unknown:
            result.issues.append(block("model_unknown", QString(), QCoreApplication::translate("AgentAttachmentPolicy", "尚未确认当前模型是否支持图片")));
            break;
        case ImageSupport::Supported:
            break;
        }
        // 只有图片触发确认：文本附件与输入框里打的字同一口径，不另弹。
        if (request.strictEgress) {
            result.issues.append(confirm("strict_egress", QString(), QCoreApplication::translate("AgentAttachmentPolicy", "这些附件会发送给模型服务")));
        } else if (request.cloudDeployment && !request.imageEgressAcknowledged) {
            result.issues.append(confirm("cloud_first_time", QString(), QCoreApplication::translate("AgentAttachmentPolicy", "这些附件会发送给模型服务")));
        }
    }

    return result;
}

}  // namespace AgentAttachmentPolicy
