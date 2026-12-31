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
 * 这一层只做判断，不发网络、不读实例盘：`PresetModInstaller` 以只读模式（`setPlanOnly()`）
 * 把终态计划算出来递进来，这里回答三件事：
 *
 * · 哪些**用户选中的模组**因为必要前置解不开而要改选（`Verdict::blocked`）；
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
};

/// 「同一实例 + 同一目标 + 同一模组选择」的指纹（40 位 SHA-1，顺序无关）。
QString fingerprint(const QString &instanceId, const QString &game, const QString &loader,
                    const QString &loaderVersion, const QStringList &replaceRows,
                    const QStringList &keptRows);

/// 把终态计划判成结论。@p replaceRows / @p replacements 与
/// `UpgradeAssessment::replacementReferences()` 用的是同一份（行键 + 行信息）。
Verdict judge(const Presets::ModInstallPlan &plan, const QStringList &replaceRows,
              const QVariantMap &replacements);

/// 失败文案里的下一步：点名到模组。@p blocked 为空时回空串。
QString nextStepText(const QList<BlockedMod> &blocked);

}  // namespace UpgradeModPreflight
