/**
 * @file AgentFileTools.hpp
 * @brief 受控文件工具：fs.list / fs.listNames / fs.read / fs.write（Stage 1B）。
 *
 * 所有路径都是**相对路径**，根是锁定实例目录；实例由会话锁提供，工具不接受实例 id。
 * `fs.list` / `fs.listNames` / `fs.read` / `fs.write` 共用同一个解析入口
 * （`relativeToInstanceRoot()` → `AgentWinPath::resolveExisting()`），不存在第二套规则。
 * 写入只开放文本配置白名单，必须带 expectedSha256 + fileIdentityToken；提交前重新核身份，
 * 写前备份，原子替换，写后回读校验。不宣称彻底解决 TOCTOU。
 */

#pragma once

#include "AgentTypes.hpp"
#include "AgentWinPath.hpp"

#include <QByteArray>
#include <QList>
#include <QString>


struct AgentDirMetadata {
    bool exists = false;
    bool isDirectory = false;
    int entryCount = 0;
    int fileCount = 0;
    int directoryCount = 0;
    qint64 totalSize = 0;
    bool truncated = false;
    QString summary;
};

struct AgentFileNameEntry {
    QString name;
    bool directory = false;
    bool reparse = false;
    qint64 size = 0;
};

struct AgentFileReadResult {
    bool ok = false;
    bool binary = false;
    bool truncated = false;
    QByteArray raw;
    QString redactedText;
    QString sha256;
    QString identityToken;
    qint64 size = 0;
    Agent::Error error;
    /// 标准错误码（`AgentToolError` 的键）：失败分类用，避免一律落回 `unknown`。
    QString errorCode;
};

struct AgentWritePlan {
    bool ok = false;
    QString relativePath;
    QString oldContent;
    QString newContent;
    QString expectedSha256;
    QString identityToken;
    QString parentIdentityToken;
    QString diff;
    qint64 oldSize = 0;
    bool creatingNew = false;
    Agent::Error error;
    /// 标准错误码（`AgentToolError` 的键）。
    QString errorCode;
};

struct AgentWriteResult {
    bool ok = false;
    bool unchanged = false;
    QString sha256;
    QString identityToken;
    QString backupId;
    QString backupDir;
    qint64 bytesBefore = 0;
    qint64 bytesAfter = 0;
    Agent::Error error;
    /// 标准错误码（`AgentToolError` 的键）。
    QString errorCode;
};

class AgentFileTools {
public:
    /// @p backupBeforeWrite 为真时，覆盖已有文件前先写一份 Files 备份到启动器备份目录。
    explicit AgentFileTools(bool backupBeforeWrite = false) : m_backupBeforeWrite(backupBeforeWrite) {}

    AgentDirMetadata list(const QString &root, const QString &relativePath,
                          QString *problem = nullptr, QString *errorCode = nullptr) const;
    QList<AgentFileNameEntry> listNames(const QString &root, const QString &relativePath,
                                        int limit, bool *truncated,
                                        QString *problem = nullptr,
                                        QString *errorCode = nullptr) const;

    AgentFileReadResult read(const QString &root, const QString &relativePath, int maxBytes) const;

    /// 只准备计划，不写盘。@p expectedSha256/@p identityToken 为空表示新建文件。
    AgentWritePlan prepareWrite(const QString &root, const QString &relativePath,
                                const QString &content, const QString &expectedSha256,
                                const QString &identityToken) const;

    /// 提交计划：重新核身份/hash、备份原文件、原子写、写后回读。@p sourceSessionId 进备份元数据。
    /// @p backup 为假时不备份（写进修复事务工作区：那份副本本身就不是原实例）。
    AgentWriteResult commitWrite(const QString &root, const AgentWritePlan &plan,
                                 const QString &sourceSessionId, const QString &instanceId,
                                 const QString &sessionTitle = QString(), bool backup = true) const;

    static bool isConfigWhitelist(const QString &relativePath);
    /// 模型把路径写成启动器视角的 `versions/<实例名>/…` 时剥掉那一层：这些工具的根就是实例
    /// 目录本身，照原样拼会得到 `…/versions/<实例名>/versions/<实例名>/…`。只认根目录自己的
    /// 名字，别的 `versions/` 照旧。剥完是空串 = 指实例根。
    static QString relativeToInstanceRoot(const QString &root, const QString &relativePath);
    /// 路径解析的唯一入口：先剥 `versions/<实例名>/` 前缀、再归一化，然后按实例根解析。
    /// @param expectDirectory 这个工具是不是只能列目录。
    /// @param resolvedRelative 交回实际拼到哪个相对路径（报错时用它说清“相对哪个根”）。
    /// @param info 交回句柄级校验结果（本机绝对路径只在这里，不进模型输出）。
    static bool resolveInstancePath(const QString &root, const QString &relativePath,
                                    bool expectDirectory, AgentWinPath::Info *info,
                                    QString *resolvedRelative, QString *problem,
                                    QString *errorCode);
    static int maxReadBytes();
    static int maxInlineBytes();
    static int maxListEntries();

private:
    bool m_backupBeforeWrite = false;
};
