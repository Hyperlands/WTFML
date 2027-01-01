#pragma once
#include "ModpackImport.hpp"
#include <functional>

namespace ModpackInstallReport {
struct Report {
    QString packName;
    QString failureReason;
    bool complete = false;
    QList<ModpackImport::FileIssue> issues;
};
/// 仅接受实例目录内的有界、已知版本报告；失败不返回部分数据。
bool read(const QString &instanceDir, Report *report, QString *problem);
/// 新安装读实例元数据；旧版只凭有效的已导入报告提示。调用方已有元数据时避免重复读取。
ModpackImport::Origin installedOrigin(const QString &instanceDir, const QJsonObject &instanceMeta);
ModpackImport::Origin installedOrigin(const QString &instanceDir);
/// 调用者持有写锁；按大小和 SHA-1 校验后原子发布。不覆盖已有不同内容。
/// cancelled 同时可用于截止时间检查；源文件始终只读。
bool supply(const QString &instanceDir, const ModpackImport::FileIssue &issue,
            const QString &source, QString *problem,
            const std::function<bool()> &cancelled = {});
struct BatchResult {
    QStringList suppliedPaths;
    QStringList problems;
    bool cancelled = false;
};
/// 只读重新核对报告全部条目；不复制文件，不改变安装完成状态。
BatchResult verifyExisting(const QString &instanceDir,
    const QList<ModpackImport::FileIssue> &issues,
    const std::function<bool()> &cancelled = {});
/// 本地文件按大小和哈希匹配，不猜名称；每个源只扫描一次以匹配所有缺项。
BatchResult supplyMatching(const QString &instanceDir,
    const QList<ModpackImport::FileIssue> &issues, const QStringList &sources,
    const std::function<bool()> &cancelled = {});
/// 只读核对手动补入的文件；缺少强校验、目录越界或链接文件一律保留缺项。
QList<ModpackImport::FileIssue> remaining(
    const QList<ModpackImport::FileIssue> &issues, const QString &instanceDir);
QString description(const ModpackImport::FileIssue &issue);
/// 在实例中原子写入持久报告；调用者须已持有实例写锁。
bool write(const QString &instanceDir, const ModpackImport::Pack &pack,
           const QList<ModpackImport::FileIssue> &issues, bool complete, QString *problem,
           const QString &failureReason = {});
}
