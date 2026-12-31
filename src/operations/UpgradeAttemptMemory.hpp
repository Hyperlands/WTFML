/**
 * @file UpgradeAttemptMemory.hpp
 * @brief 「同一实例 + 同一目标 + 同一模组选择」上次失败的结论（#469）。
 *
 * 【为什么记这一份】
 *
 * 预检拦得住「方案本身解不开」的那一类失败，拦不住「平台说能解、实际下不动 / 校验不过」
 * 的那一类。没有这份记忆时，同一个方案可以无限重试：每一趟都白跑一遍核心准备、下载和回滚。
 *
 * 存储取舍与 `UpgradeHistory` 一致：只追加、限量（`kMaxEntries`）、未知键原样保留、
 * `QSaveFile` 原子写、盘上那份读不懂就拒绝写（不拿空数组把它顶掉）。
 *
 * @note 指纹由 `UpgradeModPreflight::fingerprint()` 算：换了目标或改了任何一行的选择，
 * 旧结论自动失效，不需要另外的失效逻辑。
 */

#pragma once

#include <QList>
#include <QString>

namespace UpgradeAttemptMemory {

struct Entry {
    QString fingerprint;     ///< 方案指纹（见 `UpgradeModPreflight::fingerprint()`）
    QString instanceId;
    QString game;
    QString loader;
    QString loaderVersion;
    QString problem;         ///< 失败原因（一句人话，可多行）
    QString reportId;        ///< 原因报告 id（空 = 这一趟没有写报告）
    QString at;              ///< ISO-8601（UTC）
};

/// 最多留几条（更老的丢掉）。
constexpr int kMaxEntries = 20;

/// 记录文件：`<dataRoot>/cache/upgrade-attempts.json`。
QString path(const QString &dataRoot);

/// 读全部记录（新的在前）。文件不存在 = 空表、`problem` 空；读不懂 = 空表 + `problem` 一句话。
QList<Entry> read(const QString &dataRoot, QString *problem = nullptr);

/// 记一条失败：同一指纹只留最新的一条，其余记录原样保留。
bool remember(const QString &dataRoot, const Entry &entry, QString *problem = nullptr);

/// 按指纹找最近一次失败。没找到回 false，`problem` 留空。
bool find(const QString &dataRoot, const QString &fingerprint, Entry *out,
          QString *problem = nullptr);

/// 成功之后清掉这个指纹的那条。盘上没有这条时也算成功。
bool forget(const QString &dataRoot, const QString &fingerprint, QString *problem = nullptr);

}  // namespace UpgradeAttemptMemory
