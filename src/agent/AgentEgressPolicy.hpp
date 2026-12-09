/**
 * @file AgentEgressPolicy.hpp
 * @brief D11 外发策略：任何进入模型请求的文件/日志/工具结果先判 auto / confirm / block。
 *
 * 标准模式边界（docs/features/AGENT.md §5.6.2）：日志/崩溃报告/锁定实例元数据/目录元数据自动；
 * 配置文件/完整文件名清单/其他文本逐次确认；凭据文件/凭据存储硬阻断；严格模式把
 * 自动整列改成逐次确认。审批卡上的外发行只在内容真离开本机时显示；自动读取不再另弹
 * 提示（#10：用谁的模型服务是玩家自己配置的）。
 */

#pragma once

#include <QString>

namespace AgentEgressPolicy {

enum class Kind {
    Log,
    CrashReport,
    InstanceMetadata,
    DirectoryMetadata,
    InstanceListSummary,
    InstanceListFull,
    ConfigFile,
    FileNameList,
    OtherText,
    CredentialFile,
    CredentialStore,
    Binary,
    ArtifactRead,
};

enum class Decision { Auto, Confirm, Block };

struct Request {
    Kind kind = Kind::OtherText;
    /// 工具内部名（`play.instances` 这类）。只有按名字给例外时才填。
    QString toolName;
    QString relativePath;
    QString content;
    bool strictMode = false;
    /// 权限档是「自动审批」或「完全访问」：实例内已脱敏的只读内容（配置文件、完整文件名清单、
    /// 其他文本、完整实例列表）不再逐次确认。严格模式开着时这条不算数 —— 外发确认一律逐次。
    /// 凭据文件、凭据存储与二进制在任何档位都不放行。
    bool autoApproveReads = false;
    bool localDeployment = false;
};

struct Result {
    Decision decision = Decision::Block;
    QString reason;
    QString redactedContent;
    int redactionHits = 0;
    /// 这次自动读取是否属于「本该告知用户」的一类。界面已不再弹那句提示（#10），
    /// 只留给工具结果里的 `autoReadNotice` 标注，别再加显示。
    bool needsNotice = false;
    bool containsCredentials = false;
};

Kind kindForPath(const QString &relativePath);
QString kindKey(Kind kind);
/// 审批卡里的 `egress.kind` 反查回 `Kind`；`local` / `workflow-plan` / `platform-query` 这类
/// 非外发读标记返回 false。
bool kindFromKey(const QString &key, Kind *kindOut);
QString decisionKey(Decision decision);
bool isCredentialFileName(const QString &relativePath);

Result evaluate(const Request &request);

/// 首次使用外发说明的固定版本号（host 或策略变化时重新确认）。
int policyVersion();

}  // namespace AgentEgressPolicy
