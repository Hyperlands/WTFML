/**
 * @file InstanceFilter.hpp
 * @brief 实例页那张树的搜索与筛选：判据层，纯函数、不碰界面。
 *
 * 【为什么单独一层】
 *
 * 和 `LaunchHistory` / `TaskHistory` 同一个理由：「这一条算不算匹配」是个能逐格念的
 * 判断 —— 搜索词怎么分词、哪几个串参与比对、三档筛子之间是"与"还是"或" —— 收在一个
 * 不碰 widget 的地方，验证工程才不用真去开一棵树。
 *
 * 【"搜什么"就写在这儿】
 *
 * 要求「搜索实例名、版本号、加载器」。那三样在界面上落在**九个**串里（显示名是
 * 按用户那几个开关拼出来的，可能只显示其中一段），所以这一层不挑，`textsFor()` 把九个
 * 全交上去、命中任意一个即算匹配。少交一个的症状是"明明屏幕上写着那几个字，搜不出来"。
 *
 * 【三档筛子是"与"关系】
 *
 * 类型（原版 / 模组 / 整合包）互斥，最近运行独立 —— 但它们一起加在
 * 搜索词上时全是**与**：词命中 **且** 类型对 **且**（勾了最近运行就得真有记录）……
 * 只有"一个都没勾"才是"全都要"（`isActive()` 为假，调用方连筛都不用筛）。
 */

#pragma once

#include <QString>
#include <QStringList>

#include "VersionDisplay.hpp"
#include "util/SearchText.hpp"

namespace InstanceFilter {

/// 整合包按已安装来源单列，剩余实例再按加载器区分。
///
/// 判据是**加载器名有没有检测出来** —— 和实例行左边那个图标、`instanceLoaderName()`
/// 同一个来源（调用方用 `InstancePagesController::loaderName()` 判好再放进 `hasLoader`，
/// 理由见 `textsFor()`：`VersionDisplayParts::loaderName` 只有我们自己的安装器会写）。
/// "原版"在这里的意思是"没装模组加载器"，
/// 不是"没装模组"（光看 mods 目录里有没有文件的话，一个装过又删干净的实例会被算成原版，
/// 而它其实带着 Forge）。
enum class Kind {
    Any,      ///< 不管
    Vanilla,  ///< 「原版」：没检测到模组加载器
    Modded,   ///< 「模组」：检测到了模组加载器
    Modpack,  ///< 「整合包」：有导入来源，不限加载器
};

/// 一条实例参与筛选的那几样**事实**。
///
/// 由调用方现算（它才知道这一份实例的加载器、账本上有没有它）—— 这一层只做判断，
/// 不去问任何一个管理器。
struct Facts {
    /// 参与搜索比对的那些串（`textsFor()` 是它的出处）。空串不必放进来。
    QStringList texts;
    bool hasLoader = false;   ///< 检测到模组加载器
    bool recent = false;      ///< 启动账本上留有它的记录
    bool isModpack = false;
};

/// 此刻的搜索词与筛选按钮。
struct Query {
    QString text;                        ///< 搜索框里那一行（原样，分词见 searchTokens）
    Kind kind = Kind::Any;               ///< 「原版」/「模组」/「整合包」
    bool recentOnly = false;             ///< 「最近运行」

    /// 现在到底在不在筛。**假的时候调用方一条都不该滤掉**（全空的搜索词 + 四颗都没勾
    /// 的结果恒等于"原样"，但那是巧合，不是判据 —— 判据就是这一句）。
    bool isActive() const {
        return !text.trimmed().isEmpty() || kind != Kind::Any || recentOnly;
    }
};

/**
 * @brief 把搜索框里那一行切成若干关键词。
 *
 * 空白（空格 / 制表符 / 换行）分词，多余空白折掉，空串切完是空表。
 *
 * 为什么要分词：真机上实例名长的样子是 `我的整合包-1.18.2-Forge_40.3.12`，用户想找它
 * 的时候手里那两句（"整合包"、"forge"）**不在同一段里**。整串子串匹配的话他得把中间的
 * 连字符和版本号也打对；分词之后打几个词、顺序随便、大小写随便，就能命中。
 * 分词只看 ASCII 空白：中文全角空格（U+3000）也是一个"空格"，但它落进 `QChar::isSpace()`
 * 的**是**而 `simplified()` 里也认 —— 这里走 `simplified()`，所以全角空格照样切得开。
 */
inline QStringList searchTokens(const QString &text) {
    return text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
}

/// 这一条事实满不满足 @p query。**唯一一处**判断（树那条路只调它，别在别处再写一遍）。
inline bool matches(const Query &query, const Facts &facts) {
    switch (query.kind) {
    case Kind::Vanilla:
        if (facts.isModpack || facts.hasLoader) {
            return false;
        }
        break;
    case Kind::Modded:
        if (facts.isModpack || !facts.hasLoader) {
            return false;
        }
        break;
    case Kind::Modpack:
        if (!facts.isModpack) return false;
        break;
    case Kind::Any:
        break;
    }
    if (query.recentOnly && !facts.recent) {
        return false;
    }
    return SearchText::matchesAll(facts.texts, searchTokens(query.text));
}

/**
 * @brief 一个实例参与比对的那些串 —— **唯一出处**。
 * @param parts 版本显示用的那几段（`VersionManager::displayParts()` 读出来的）。
 * @param loaderName 调用方**判好**的加载器名（空串 = 没认出来）。
 * @param loaderVersion 同上，加载器版本（空串 = 没认出来）。
 * @param gameVersion 这个实例**实际**基于的 Minecraft 版本（空串 = 没认出来）。
 * 合并实例（PCL / HMCL）的 `parts.realVersion` 是空的，屏幕上那一行显示的版本号来自
 * `VersionManager::instanceDisplayGameVersion()`（读版本 json 的 `clientVersion` / 继承链）——
 * 不把那一格递进来的话，屏幕上写着 `1.20.1`、搜 `1.20.1` 却搜不到。
 *
 * ⑤ / ⑥ 由调用方递进来、**不读 `parts.loaderName`**：那一格只有我们自己的安装器会写，
 * PCL / HMCL 合并出来的实例（加载器只写在版本 json 的 `libraries` 里）在那儿是空的 ——
 * 读它的话，界面上写着「Fabric 0.16.14」的实例，搜「fabric」搜不到。这一层在 `manage`，
 * 够不着 `controllers`，所以判据由调用方用 `InstancePagesController::loaderName()` 算好
 * 再传进来；这一层不写第二份判据。
 *
 * 九个串，按"用户最可能打的那一个"排在前面（顺序不影响结果，只影响人读它的时候）：
 * ① 显示名 —— `formatVersionName()` 拼出来的那一串（带版本号与加载器名）；
 * ①' 实例名 —— `instanceTitle()`，屏幕上写着的那个名字（主页、列表、下拉框都是它）；
 * ② 目录名 —— 真机上它还带着用户自己起的名字（`1.18.2-Forge_40.3.12` 这种），
 * 而且加载器版本号只在这儿有全的；
 * ③ 自定义名 —— 实例名里**可能没有**（目录名是默认名时实例名写的是版本号），而它仍是
 * 这个实例的名字，搜它得搜得到；
 * ④ 实际版本 —— 同上；
 * ⑤ 实际游戏版本（调用方判好的那一格，见 @param gameVersion）；
 * ⑥ 加载器名 / ⑦ 加载器版本 —— 要求的"加载器"。
 *
 * NOTE: 空串不往里放（`contains("")` 恒真 ⇒ 一个空串会让**任何**关键词都命中，
 * 那就等于"搜什么都搜得到"）。字段全空时回一个空表：那样只剩筛子生效。
 * NOTE: 重复的串只留第一份。显示名/实例名/自定义名/实际版本经常是同一串（没有自定义名时
 * `formatVersionName()` 就是版本号），重复摆进去不会改变匹配结果，只会让人数串的时候
 * 多数几遍 —— 验证工程也按"没有重复"钉着。
 */
inline QStringList textsFor(const VersionDisplayParts &parts,
                            const QString &loaderName, const QString &loaderVersion,
                            const QString &gameVersion) {
    const QStringList candidates{formatVersionName(parts), instanceTitle(parts), parts.id,
                                 parts.customName, parts.realVersion, gameVersion, loaderName,
                                 loaderVersion, parts.modpackName};
    QStringList texts;
    texts.reserve(candidates.size());
    for (const QString &candidate : candidates) {
        if (!candidate.isEmpty() && !texts.contains(candidate)) {
            texts.append(candidate);
        }
    }
    return texts;
}

}  // namespace InstanceFilter
