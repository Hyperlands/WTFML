/**
 * @file UpgradeModPreflight.hpp
 * @brief 实例更新「先算依赖闭包、再下载核心」那一层的判据（#469）。
 *
 * 【为什么要有这一层】
 *
 * 升级一趟里最便宜、最容易失败的一步是「模组方案能不能解」（依赖闭包、冲突、精确前置），
 * 最贵的一步是准备目标核心（客户端 + 运行库 + 资源）。原来这两步的顺序是反的：核心先下，
 * 模组方案解不开才整趟回滚，同一个必然失败的方案可以无限重试。
 *
 * 预检不发网络、不读实例盘：`PresetModInstaller` 以只读模式（`setPlanOnly()`）
 * 把终态计划算出来递进来，这里回答：
 *
 * · 哪些**用户选中的模组**因为必要前置解不开而要改选（`Verdict::blocked`）；
 * · 哪个已选项目可以由用户改选为唯一要求的精确版本（`versionConflicts()`）；
 * · 失败之后的下一步怎么写才可执行（`nextStepText()`，点名到模组）；
 * · 「同一实例 + 同一目标 + 同一模组选择」怎么算同一份方案（`fingerprint()`），
 *   失败结论按它记住。
 *
 * @note 这里不替用户选保留还是禁用：被拦下的模组仍然由用户在确认页逐项改选。
 */

#pragma once

#include "presets/ModInstallPlan.hpp"

#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace UpgradeModPreflight {

/// 只读计划给某一根行最终选中的发行版：预览层据此回写并锁定。
///
/// 预览那一层自己只按「平台在目标版本下最新那一版」挑；计划层还会按**精确前置锁**（某个父发行版
/// 声明了 `version_id`）改选。两边不一致时下载阶段会把整趟更新回滚，所以以终态计划为准。
struct ResolvedMod {
    QString rowKey;        ///< 模组表那一行的键（文件名；新增行是 `UpgradeAssessment::fabricApiRowKey()`）
    QString projectKey;    ///< `平台:项目号`
    QString title;         ///< 给人看的名字
    QString versionId;     ///< 计划选中的发行版 ID
    QString versionNumber; ///< 计划选中的版本号
    QString fileName;      ///< 主文件名
    QString sha1;          ///< 主文件 SHA-1
    qint64 size = -1;      ///< 主文件大小（-1 = 平台没给）
    QString url;           ///< 主文件下载地址
    /// 这一行被精确前置锁改选时：谁锁的（「标题（平台:项目号）」）。空 = 没被锁。
    QStringList pinSources;
    /// 预览里原先记的那一版（空 = 预览没记）；与 `versionId` 不同说明这一行被改选了。
    QString previewVersionId;
};

/// 预检里被判为「必要前置解不开」的一个模组（= 用户选中的那一行）。
struct BlockedMod {
    QString rowKey;      ///< 模组表那一行的键（文件名；新增行是 `UpgradeAssessment::fabricApiRowKey()`）
    QString title;       ///< 给人看的名字
    QString projectKey;  ///< `平台:项目号`
    QString problem;     ///< 一句人话（**原样能显示**）
    QStringList details; ///< 逐条补充（筛掉的前置等）
    /// 实例里本来没有、要新增的那一行（#167 Fabric API）：只能改选「不安装」。
    bool added = false;
};

struct Verdict {
    /// 整份方案能不能解（必要项全解、没有被拦下的模组）。
    bool ok = true;
    /// 需要用户在确认页改选（保留 / 禁用）的模组，按计划表顺序。
    QList<BlockedMod> blocked;
    /// 拦不下到具体某一行的原因（计划级冲突等）；空 = 原因都在 `blocked` 里。
    QString problem;
    /// 计划给每一根行最终选中的发行版（预览层据此回写并锁定）。
    /// 用户 / 评估层自己钉死的那一行（带 `lockVersion` 且不是预检写回的）不在里面；
    /// 预检上一趟写回的那几行（`planResolved`）照样在里面，否则第二趟预检会把锁定抹掉。
    QList<ResolvedMod> resolved;
    /// 要告诉用户的话（哪几行按前置锁改了发行版）。
    QStringList notes;
};

/// 精确前置的手动改选建议。查询目标发行版、校验文件和重新预检由调用方负责。
struct VersionConflict {
    QString rowKey;        ///< 替换或新增行的键
    QString projectKey;    ///< 平台:项目号
    QString versionId;     ///< 必要前置要求的唯一发行版 ID
    QStringList requiredBy; ///< 要求该发行版的模组标题
};

/// 「同一实例 + 同一目标 + 同一模组选择」的指纹（40 位 SHA-1，顺序无关）。
QString fingerprint(const QString &instanceId, const QString &game, const QString &loader,
                    const QString &loaderVersion, const QStringList &replaceRows,
                    const QStringList &keptRows, const QVariantMap &replacements = {});

/// 批量回包也按与逐项目查询相同的条件核对目标和可校验文件。
bool matchesRelease(const ResourceCatalog::VersionEntry &entry, const QString &game, const QString &loader);

/// 候选副本发布前，在工作线程只读复核最终启用的模组文件。未知声明不当作冲突。
bool validateCandidate(const QString &candidate, const QString &loader, QString *problem);

/// 把终态计划判成结论。@p replaceRows / @p replacements 与
/// `UpgradeAssessment::replacementReferences()` 用的是同一份（行键 + 行信息）。
Verdict judge(const Presets::ModInstallPlan &plan, const QStringList &replaceRows,
              const QVariantMap &replacements);

/// 按计划结构提取精确前置要求，项目有歧义或多个要求互斥时不推荐。
QList<VersionConflict> versionConflicts(const Presets::ModInstallPlan &plan,
                                       const QStringList &replaceRows, const QVariantMap &replacements);

/// 失败文案里的下一步：点名到模组。@p blocked 为空时回空串。
QString nextStepText(const QList<BlockedMod> &blocked);

}  // namespace UpgradeModPreflight
