/**
 * @file AnvilPlanner.cpp
 * @brief AnvilPlanner 的实现（这套规矩的出处与"不做什么"在 .hpp 开头那一段）。
 */
#include "AnvilPlanner.hpp"
#include <QCoreApplication>

#include <QSet>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <map>

namespace {

using namespace Anvil;

/// 这张表核对的两处来源：
/// - 倍率（`anvil_cost`）与上限：1.21.10 客户端 `data/minecraft/enchantment` 那一批 json；
/// - 互斥那一列：同一份数据里的 `exclusive_set` 标签（`data/minecraft/tags/enchantment`
///   下面的 `exclusive_set` 目录）—— 同一条标签里的附魔**两两**互斥，等价于
///   `Enchantment.areCompatible()`。
///
/// NOTE: 互斥只按标签展开，不把"没能附在同一类物品上"当互斥：那是 `canEnchant` 那一档，
/// 这一层不管（见 .hpp 开头"不做什么"）。
/// NOTE: 1.21 的伤害那一组是**六条**（锋利 / 亡灵杀手 / 节肢杀手 / 穿刺 / 密度 / 破甲），
/// 不是早期那三条；`loyalty` 的 `anvil_cost` 是 2（书那一档减半后仍是 1）。
struct TableEntry {
    const char *id;
    const char *name;
    const char *english;
    int maxLevel;
    int itemMultiplier;
    int bookMultiplier;
    const char *incompatible;  ///< 逗号分开的 id 表；空串 = 没有
};

const TableEntry kTable[] = {
    {"protection", QT_TRANSLATE_NOOP("AnvilPlanner", "保护"), "Protection", 4, 1, 1,
     "fire_protection,blast_protection,projectile_protection"},
    {"fire_protection", QT_TRANSLATE_NOOP("AnvilPlanner", "火焰保护"), "Fire Protection", 4, 2, 1,
     "protection,blast_protection,projectile_protection"},
    {"feather_falling", QT_TRANSLATE_NOOP("AnvilPlanner", "摔落缓冲"), "Feather Falling", 4, 2, 1, ""},
    {"blast_protection", QT_TRANSLATE_NOOP("AnvilPlanner", "爆炸保护"), "Blast Protection", 4, 4, 2,
     "protection,fire_protection,projectile_protection"},
    {"projectile_protection", QT_TRANSLATE_NOOP("AnvilPlanner", "弹射物保护"), "Projectile Protection", 4, 2, 1,
     "protection,fire_protection,blast_protection"},
    {"thorns", QT_TRANSLATE_NOOP("AnvilPlanner", "荆棘"), "Thorns", 3, 8, 4, ""},
    {"respiration", QT_TRANSLATE_NOOP("AnvilPlanner", "水下呼吸"), "Respiration", 3, 4, 2, ""},
    {"depth_strider", QT_TRANSLATE_NOOP("AnvilPlanner", "深海探索者"), "Depth Strider", 3, 4, 2, "frost_walker"},
    {"aqua_affinity", QT_TRANSLATE_NOOP("AnvilPlanner", "水下速掘"), "Aqua Affinity", 1, 4, 2, ""},
    {"sharpness", QT_TRANSLATE_NOOP("AnvilPlanner", "锋利"), "Sharpness", 5, 1, 1,
     "smite,bane_of_arthropods,impaling,density,breach"},
    {"smite", QT_TRANSLATE_NOOP("AnvilPlanner", "亡灵杀手"), "Smite", 5, 2, 1,
     "sharpness,bane_of_arthropods,impaling,density,breach"},
    {"bane_of_arthropods", QT_TRANSLATE_NOOP("AnvilPlanner", "节肢杀手"), "Bane of Arthropods", 5, 2, 1,
     "sharpness,smite,impaling,density,breach"},
    {"knockback", QT_TRANSLATE_NOOP("AnvilPlanner", "击退"), "Knockback", 2, 2, 1, ""},
    {"fire_aspect", QT_TRANSLATE_NOOP("AnvilPlanner", "火焰附加"), "Fire Aspect", 2, 4, 2, ""},
    {"looting", QT_TRANSLATE_NOOP("AnvilPlanner", "抢夺"), "Looting", 3, 4, 2, ""},
    {"sweeping_edge", QT_TRANSLATE_NOOP("AnvilPlanner", "横扫之刃"), "Sweeping Edge", 3, 4, 2, ""},
    {"efficiency", QT_TRANSLATE_NOOP("AnvilPlanner", "效率"), "Efficiency", 5, 1, 1, ""},
    {"silk_touch", QT_TRANSLATE_NOOP("AnvilPlanner", "精准采集"), "Silk Touch", 1, 8, 4, "fortune"},
    {"unbreaking", QT_TRANSLATE_NOOP("AnvilPlanner", "耐久"), "Unbreaking", 3, 2, 1, ""},
    {"fortune", QT_TRANSLATE_NOOP("AnvilPlanner", "时运"), "Fortune", 3, 4, 2, "silk_touch"},
    {"power", QT_TRANSLATE_NOOP("AnvilPlanner", "力量"), "Power", 5, 1, 1, ""},
    {"punch", QT_TRANSLATE_NOOP("AnvilPlanner", "冲击"), "Punch", 2, 4, 2, ""},
    {"flame", QT_TRANSLATE_NOOP("AnvilPlanner", "火矢"), "Flame", 1, 4, 2, ""},
    {"infinity", QT_TRANSLATE_NOOP("AnvilPlanner", "无限"), "Infinity", 1, 8, 4, "mending"},
    {"luck_of_the_sea", QT_TRANSLATE_NOOP("AnvilPlanner", "海之眷顾"), "Luck of the Sea", 3, 4, 2, ""},
    {"lure", QT_TRANSLATE_NOOP("AnvilPlanner", "饵钓"), "Lure", 3, 4, 2, ""},
    {"frost_walker", QT_TRANSLATE_NOOP("AnvilPlanner", "冰霜行者"), "Frost Walker", 2, 4, 2, "depth_strider"},
    {"mending", QT_TRANSLATE_NOOP("AnvilPlanner", "经验修补"), "Mending", 1, 4, 2, "infinity"},
    {"binding_curse", QT_TRANSLATE_NOOP("AnvilPlanner", "绑定诅咒"), "Curse of Binding", 1, 8, 4, ""},
    {"vanishing_curse", QT_TRANSLATE_NOOP("AnvilPlanner", "消失诅咒"), "Curse of Vanishing", 1, 8, 4, ""},
    {"impaling", QT_TRANSLATE_NOOP("AnvilPlanner", "穿刺"), "Impaling", 5, 4, 2,
     "sharpness,smite,bane_of_arthropods,density,breach"},
    {"riptide", QT_TRANSLATE_NOOP("AnvilPlanner", "激流"), "Riptide", 3, 4, 2, "loyalty,channeling"},
    {"loyalty", QT_TRANSLATE_NOOP("AnvilPlanner", "忠诚"), "Loyalty", 3, 2, 1, "riptide"},
    {"channeling", QT_TRANSLATE_NOOP("AnvilPlanner", "引雷"), "Channeling", 1, 8, 4, "riptide"},
    {"multishot", QT_TRANSLATE_NOOP("AnvilPlanner", "多重射击"), "Multishot", 1, 4, 2, "piercing"},
    {"piercing", QT_TRANSLATE_NOOP("AnvilPlanner", "穿透"), "Piercing", 4, 1, 1, "multishot"},
    {"quick_charge", QT_TRANSLATE_NOOP("AnvilPlanner", "快速装填"), "Quick Charge", 3, 2, 1, ""},
    {"soul_speed", QT_TRANSLATE_NOOP("AnvilPlanner", "灵魂疾行"), "Soul Speed", 3, 8, 4, ""},
    {"swift_sneak", QT_TRANSLATE_NOOP("AnvilPlanner", "迅捷潜行"), "Swift Sneak", 3, 8, 4, ""},
    {"wind_burst", QT_TRANSLATE_NOOP("AnvilPlanner", "风爆"), "Wind Burst", 3, 4, 2, ""},
    {"density", QT_TRANSLATE_NOOP("AnvilPlanner", "致密"), "Density", 5, 2, 1,
     "sharpness,smite,bane_of_arthropods,impaling,breach"},
    {"breach", QT_TRANSLATE_NOOP("AnvilPlanner", "破甲"), "Breach", 4, 4, 2,
     "sharpness,smite,bane_of_arthropods,impaling,density"},
    {"lunge", QT_TRANSLATE_NOOP("AnvilPlanner", "突进"), "Lunge", 3, 2, 1, ""},
};

// Minecraft Wiki 的 Java 版适用物品表：https://minecraft.wiki/w/Enchantment
// 区分铁砧支持的附魔和附魔台能直接提供的附魔。
enum ItemTraits { Durable = 1, Wearable = 2, Armor = 4 };
constexpr int kArmor = Durable | Wearable | Armor;
struct ItemRule {
    const char *id;
    const char *name;
    int traits;
    const char *extra;
    bool hasMaterialVariants = false;
};

constexpr ItemRule kItemRules[] = {
    {"helmet", QT_TRANSLATE_NOOP("AnvilPlanner", "头盔"), kArmor, "respiration,aqua_affinity", true},
    {"turtle_shell", QT_TRANSLATE_NOOP("AnvilPlanner", "海龟壳"), kArmor, "respiration,aqua_affinity"},
    {"chestplate", QT_TRANSLATE_NOOP("AnvilPlanner", "胸甲"), kArmor, "", true},
    {"leggings", QT_TRANSLATE_NOOP("AnvilPlanner", "护腿"), kArmor, "swift_sneak", true},
    {"boots", QT_TRANSLATE_NOOP("AnvilPlanner", "靴子"), kArmor, "feather_falling,depth_strider,frost_walker,soul_speed", true},
    {"sword", QT_TRANSLATE_NOOP("AnvilPlanner", "剑"), Durable,
     "sharpness,smite,bane_of_arthropods,knockback,fire_aspect,looting,sweeping_edge", true},
    {"spear", QT_TRANSLATE_NOOP("AnvilPlanner", "矛"), Durable,
     "sharpness,smite,bane_of_arthropods,knockback,fire_aspect,looting,lunge", true},
    {"axe", QT_TRANSLATE_NOOP("AnvilPlanner", "斧"), Durable,
     "sharpness,smite,bane_of_arthropods,efficiency,fortune,silk_touch", true},
    {"pickaxe", QT_TRANSLATE_NOOP("AnvilPlanner", "镐"), Durable, "efficiency,fortune,silk_touch", true},
    {"shovel", QT_TRANSLATE_NOOP("AnvilPlanner", "锹"), Durable, "efficiency,fortune,silk_touch", true},
    {"hoe", QT_TRANSLATE_NOOP("AnvilPlanner", "锄"), Durable, "efficiency,fortune,silk_touch", true},
    {"mace", QT_TRANSLATE_NOOP("AnvilPlanner", "重锤"), Durable, "smite,bane_of_arthropods,fire_aspect,wind_burst,density,breach"},
    {"bow", QT_TRANSLATE_NOOP("AnvilPlanner", "弓"), Durable, "power,punch,flame,infinity"},
    {"crossbow", QT_TRANSLATE_NOOP("AnvilPlanner", "弩"), Durable, "multishot,piercing,quick_charge"},
    {"trident", QT_TRANSLATE_NOOP("AnvilPlanner", "三叉戟"), Durable, "impaling,riptide,loyalty,channeling"},
    {"elytra", QT_TRANSLATE_NOOP("AnvilPlanner", "鞘翅"), Durable | Wearable, ""},
    {"shield", QT_TRANSLATE_NOOP("AnvilPlanner", "盾牌"), Durable, ""},
    {"fishing_rod", QT_TRANSLATE_NOOP("AnvilPlanner", "钓鱼竿"), Durable, "luck_of_the_sea,lure"},
    {"shears", QT_TRANSLATE_NOOP("AnvilPlanner", "剪刀"), Durable, "efficiency"},
    {"flint_and_steel", QT_TRANSLATE_NOOP("AnvilPlanner", "打火石"), Durable, ""},
    {"brush", QT_TRANSLATE_NOOP("AnvilPlanner", "刷子"), Durable, ""},
    {"carrot_on_a_stick", QT_TRANSLATE_NOOP("AnvilPlanner", "胡萝卜钓竿"), Durable, ""},
    {"warped_fungus_on_a_stick", QT_TRANSLATE_NOOP("AnvilPlanner", "诡异菌钓竿"), Durable, ""},
    {"compass", QT_TRANSLATE_NOOP("AnvilPlanner", "指南针"), 0, ""},
    {"carved_pumpkin", QT_TRANSLATE_NOOP("AnvilPlanner", "雕刻南瓜"), Wearable, ""},
    {"head", QT_TRANSLATE_NOOP("AnvilPlanner", "生物头颅"), Wearable, ""},
};

// Minecraft Wiki 的装备与工具材质表。保留通用类型 ID 供旧记录与旧调用识别。
enum MaterialGroup { ToolMaterial = 1, ArmorMaterial = 2 };
struct MaterialVariant {
    const char *id;
    const char *name;
    int groups;
};
constexpr MaterialVariant kMaterialVariants[] = {
    {"wooden", QT_TRANSLATE_NOOP("AnvilPlanner", "木制"), ToolMaterial},
    {"stone", QT_TRANSLATE_NOOP("AnvilPlanner", "石制"), ToolMaterial},
    {"leather", QT_TRANSLATE_NOOP("AnvilPlanner", "皮革"), ArmorMaterial},
    {"chainmail", QT_TRANSLATE_NOOP("AnvilPlanner", "锁链"), ArmorMaterial},
    {"copper", QT_TRANSLATE_NOOP("AnvilPlanner", "铜制"), ToolMaterial | ArmorMaterial},
    {"iron", QT_TRANSLATE_NOOP("AnvilPlanner", "铁制"), ToolMaterial | ArmorMaterial},
    {"golden", QT_TRANSLATE_NOOP("AnvilPlanner", "金制"), ToolMaterial | ArmorMaterial},
    {"diamond", QT_TRANSLATE_NOOP("AnvilPlanner", "钻石"), ToolMaterial | ArmorMaterial},
    {"netherite", QT_TRANSLATE_NOOP("AnvilPlanner", "下界合金"), ToolMaterial | ArmorMaterial},
};

QList<EnchantInfo> buildTable() {
    QList<EnchantInfo> table;
    for (const TableEntry &entry : kTable) {
        EnchantInfo info;
        info.id = QString::fromLatin1(entry.id);
        info.name = QCoreApplication::translate("AnvilPlanner", entry.name);
        info.english = QString::fromLatin1(entry.english);
        info.maxLevel = entry.maxLevel;
        info.itemMultiplier = entry.itemMultiplier;
        info.bookMultiplier = entry.bookMultiplier;
        const QString incompatible = QString::fromLatin1(entry.incompatible);
        if (!incompatible.isEmpty()) {
            info.incompatible = incompatible.split(QChar(','), Qt::SkipEmptyParts);
        }
        table.append(info);
    }
    return table;
}

/// 这一条附魔的倍率（附魔书按书的那一列）。
int multiplierOf(const EnchantInfo *info, bool isBook) {
    if (info == nullptr) {
        // 表里没有的那一条：**别把整件事停下**（用户可能报了一个更新版本才有的附魔）。
        // 按最便宜那一档算，并在计划里由 plan() 事先拦掉——见那边的前置校验。
        return 1;
    }
    return isBook ? info->bookMultiplier : info->itemMultiplier;
}

/// 这一对附魔互斥吗（查表那一列）。
bool incompatiblePair(const QString &left, const QString &right) {
    const EnchantInfo *info = findEnchantment(left);
    return info != nullptr && info->incompatible.contains(right);
}

/// 两张附魔表合并（左边留下、右边被吃）：代价、结果、不兼容的条数。
struct MergeMaps {
    int value = 0;
    int incompatible = 0;
    QMap<QString, int> result;
    QMap<QString, int> dropped;
    QStringList inapplicable;
};

MergeMaps mergeMaps(const QMap<QString, int> &target, const QMap<QString, int> &sacrifice,
                    bool sacrificeIsBook, const ItemType *itemType) {
    MergeMaps merged;
    merged.result = target;
    for (auto it = sacrifice.constBegin(); it != sacrifice.constEnd(); ++it) {
        const QString id = it.key();
        const int level = it.value();
        if (itemType && !itemType->supportedEnchantments.contains(id)) {
            merged.inapplicable.append(id);
            continue;
        }
        // 目标上有一条和它互斥的 ⇒ 目标保住自己那条，代价 +1（Java 那一档）。
        // NOTE: 比的是**已经合出来的那一份**（`merged.result`），不是最初的目标：铁砧那边
        // 一条一条塞进去，塞进去的那条立即参与后面几条的互斥判断（`AnvilMenu.createResult`
        // 里那个 `itemenchantments$mutable` 是边走边长的）。所以一件牺牲品上带着两条互斥的
        // 附魔时，只有先轮到的能用上，后一条 +1 被顶掉 —— 不是两条都合上来。
        // NOTE: 谁先轮到在这张表里按 id 的字典序（`QMap`），游戏里按附魔注册表的次序；
        // 这种"一本书上带着两条互斥"的输入本来就不是正常玩法能做出的，两种次序都可能不同。
        int conflicts = 0;
        for (auto existing = merged.result.constBegin(); existing != merged.result.constEnd(); ++existing) {
            if (incompatiblePair(existing.key(), id)) {
                ++conflicts;
            }
        }
        if (conflicts > 0) {
            merged.incompatible += conflicts;
            merged.dropped.insert(id, level);
            continue;
        }
        const EnchantInfo *info = findEnchantment(id);
        const int existingLevel = target.value(id, 0);
        int level_ = level;
        if (existingLevel == level) {
            // 同级 ⇒ +1（这就是"两本锋利 III 合出锋利 IV"那条规矩）。
            ++level_;
        } else {
            level_ = qMax(existingLevel, level);
        }
        if (info != nullptr) {
            level_ = qMin(level_, info->maxLevel);
        }
        merged.result.insert(id, level_);
        merged.value += multiplierOf(info, sacrificeIsBook) * level_;
    }
    return merged;
}

/// "这一件上还没有步骤"那种状态的最小步长（叶子）。比任何真实代价都大。
constexpr qint64 kNoStep = std::numeric_limits<qint64>::max();

/// 计划搜索里的一个状态：手上那一件（前科 + 总代价 + 带着什么）+ 它是从哪两步来的。
struct State {
    qint64 cost = 0;
    int penalty = 0;
    int initialPenalty = 0;
    /// 走到这一件为止，**最大那一步**花了多少级（判"生存里做不做得出来"用它，
    /// 不看累计 —— 铁砧限制的是每一次，不是总和）。
    qint64 maxStep = 0;
    /// 这一件是不是附魔书（决定它当牺牲品时按哪一列倍率算；合并出来的那件跟着左边那件）。
    bool isBook = true;
    const ItemType *itemType = nullptr;
    /// 走到这一件为止**最小那一步**的代价（判"改名那 1 级能不能塞进某一步"用它：
    /// 改名只能加在某一步上，那一步原本就得 ≤ 38，加完才不超 39）。叶子上没有步骤，
    /// 给一个足够大的哨兵值。按目标规划时只沿保留左槽物品的路径计数。
    qint64 minStep = kNoStep;
    QMap<QString, int> enchantments;
    /// 来源：子集 A、子集 B、以及"谁左谁右"（true = A 当牺牲品）。
    int leftMask = 0;
    int rightMask = 0;
    int leftState = -1;
    int rightState = -1;
    bool leftIsSacrifice = false;
    /// 这一次合并的账（重建步骤时要显示）。
    MergeCost merge;
    int node = -1;  ///< 这一件在第几步被合出来（叶子的 -1 表示"输入里那一件"）
};

}  // namespace

namespace Anvil {

const QList<EnchantInfo> &enchantmentTable() {
    static const QList<EnchantInfo> table = buildTable();
    return table;
}

const QList<ItemType> &itemTypes() {
    static const QList<ItemType> types = [] {
        QList<ItemType> result;
        for (const ItemRule &rule : kItemRules) {
            const auto extra = QString::fromLatin1(rule.extra).split(QChar(','), Qt::SkipEmptyParts);
            QSet<QString> allowed(extra.cbegin(), extra.cend());
            allowed.insert(QStringLiteral("vanishing_curse"));
            if (rule.traits & Durable) {
                allowed.insert(QStringLiteral("mending"));
                allowed.insert(QStringLiteral("unbreaking"));
            }
            if (rule.traits & Wearable) {
                allowed.insert(QStringLiteral("binding_curse"));
            }
            if (rule.traits & Armor) {
                allowed.unite({QStringLiteral("protection"), QStringLiteral("fire_protection"),
                               QStringLiteral("blast_protection"), QStringLiteral("projectile_protection"),
                               QStringLiteral("thorns")});
            }
            const auto id = QString::fromLatin1(rule.id);
            const auto name = QCoreApplication::translate("AnvilPlanner", rule.name);
            const bool durable = (rule.traits & Durable) != 0;
            result.append({id, name, allowed, durable, rule.hasMaterialVariants});
            if (!rule.hasMaterialVariants) continue;
            const int group = rule.traits & Armor ? ArmorMaterial : ToolMaterial;
            for (const auto &material : kMaterialVariants) {
                if (!(material.groups & group)) continue;
                const auto materialName = QCoreApplication::translate("AnvilPlanner", material.name);
                result.append({QString::fromLatin1(material.id) + QLatin1Char('_') + id,
                               QCoreApplication::translate("AnvilPlanner", "%1%2").arg(materialName, name),
                               allowed, durable, false});
            }
        }
        return result;
    }();
    return types;
}

const ItemType *findItemType(const QString &id) {
    if (id.isEmpty()) return nullptr;
    for (const ItemType &type : itemTypes()) {
        if (type.id == id) return &type;
    }
    return nullptr;
}

QString normalizeId(const QString &id) {
    QString name = id.trimmed().toLower();
    if (name.startsWith(QLatin1String("minecraft:"))) {
        name = name.mid(int(std::strlen("minecraft:")));
    }
    return name;
}

const EnchantInfo *findEnchantment(const QString &id) {
    const QString name = normalizeId(id);
    for (const EnchantInfo &info : enchantmentTable()) {
        if (info.id == name) {
            return &info;
        }
    }
    return nullptr;
}

QString enchantmentName(const QString &id) {
    const EnchantInfo *info = findEnchantment(id);
    return info != nullptr ? info->name : normalizeId(id);
}

int penaltyForUses(int uses) {
    if (uses <= 0) {
        return 0;
    }
    if (uses >= 31) {
        // 2^31 会溢出 int；31 次以上早就超过铁砧那条 39 级的上限了，给一个够大的数就行。
        return std::numeric_limits<int>::max();
    }
    return (1 << uses) - 1;
}

int usesForPenalty(int penalty) {
    if (penalty < 0) {
        return -1;
    }
    for (int uses = 0; uses <= 31; ++uses) {
        if (penaltyForUses(uses) == penalty) {
            return uses;
        }
    }
    return -1;
}

static MergeCost makeMergeCost(const Unit &target, const Unit &sacrifice, const ItemType *itemType) {
    MergeCost cost;
    const MergeMaps merged = mergeMaps(target.enchantments, sacrifice.enchantments, sacrifice.isBook, itemType);
    cost.enchantValue = merged.value;
    cost.incompatible = merged.incompatible;
    cost.dropped = merged.dropped;
    cost.inapplicable = merged.inapplicable;
    cost.penalties = qint64(target.penalty) + sacrifice.penalty;
    cost.total = cost.enchantValue + cost.penalties + cost.incompatible;
    // 39 级是铁砧那条上限（wiki："beyond that, repairs are refused"）—— 代价**超过 39**
    // 就拒绝，所以判据是 `> 39` 而不是 `>= 39`。
    cost.tooExpensive = cost.total > 39;
    cost.result = merged.result;
    cost.resultPenalty = int(qMin(2LL * qMax(target.penalty, sacrifice.penalty) + 1,
                                  qint64(std::numeric_limits<int>::max())));
    return cost;
}

MergeCost mergeCost(const Unit &target, const Unit &sacrifice) {
    return makeMergeCost(target, sacrifice, target.isBook ? nullptr : findItemType(target.itemType));
}

// 等级合计用于比较同一组目标。第二项优先减少成品上额外的附魔种类。
static std::pair<int, int> goalQuality(const QMap<QString, int> &enchantments, const Goal &goal) {
    int levels = 0;
    int matched = 0;
    for (auto id = goal.minimumLevels.keyBegin(); id != goal.minimumLevels.keyEnd(); ++id) {
        const int level = enchantments.value(*id);
        levels += level;
        matched += level > 0 ? 1 : 0;
    }
    return {levels, matched - int(enchantments.size())};
}

static Plan findPlan(const QList<Unit> &units, bool includeRename, const Goal *goal,
                     int baseMask, bool booksOnly) {
    Plan plan;
    if (units.isEmpty()) {
        plan.error = QCoreApplication::translate("AnvilPlanner", "尚未添加任何物品，请先添加。");
        return plan;
    }
    if (units.size() > kMaxUnits) {
        plan.error = QCoreApplication::translate("AnvilPlanner", "最多支持计算 %1 件物品。").arg(kMaxUnits);
        return plan;
    }
    // ---------- 先把表里没有的那几条拦下来（宁可不算，也不给一条基于猜测的计划）----------
    QStringList unknown;
    for (const Unit &unit : units) {
        for (auto it = unit.enchantments.constBegin(); it != unit.enchantments.constEnd(); ++it) {
            if (findEnchantment(it.key()) == nullptr && !unknown.contains(normalizeId(it.key()))) {
                unknown.append(normalizeId(it.key()));
            }
        }
    }
    if (!unknown.isEmpty()) {
        plan.error = QCoreApplication::translate("AnvilPlanner", "以下附魔不在表内，无法计算：%1。").arg(unknown.join(QCoreApplication::translate("AnvilPlanner", "、")));
        return plan;
    }

    if (goal && goal->maximizeSelected) {
        const Unit &base = units.first();
        const auto *type = base.isBook ? nullptr : findItemType(base.itemType);
        if (std::any_of(units.cbegin() + 1, units.cend(), [&base, type](const Unit &unit) {
                return !unit.isBook && (!type || !type->canCombineItems || type->needsMaterial
                                        || unit.itemType != base.itemType);
            })) {
            plan.error = QCoreApplication::translate("AnvilPlanner", "材料物品必须与基底同种同材质。");
            return plan;
        }
    }

    const int total = 1 << units.size();
    /// 这一趟有没有因为每层额度到顶而丢掉候选（见 `Plan::approximate`）。
    bool approximate = false;
    // 每个子集的候选状态（**帕累托**：代价和前科都不比它差的那个留着，其余丢掉）。
    // NOTE: 这里必须写成 `static_cast<size_t>(…)` 而不是 `size_t(total)` —— 后者会被当成
    // 一个名叫 `total` 的形参声明（最刁钻的解析），`best` 就变成函数声明了。
    std::vector<QList<State>> best(static_cast<size_t>(total));

    const ItemType *baseType = baseMask ? findItemType(units.at(std::countr_zero(static_cast<unsigned>(baseMask))).itemType) : nullptr;
    if (goal && baseType) {
        for (auto it = goal->minimumLevels.cbegin(); it != goal->minimumLevels.cend(); ++it) {
            if (!baseType->supportedEnchantments.contains(it.key())) {
                plan.error = QCoreApplication::translate("AnvilPlanner", "%1无法获得目标附魔「%2」。")
                                 .arg(baseType->name, enchantmentName(it.key()));
                return plan;
            }
        }
    }
    for (int index = 0; index < units.size(); ++index) {
        const Unit &unit = units.at(index);
        const ItemType *itemType = unit.isBook ? nullptr : findItemType(unit.itemType);
        if (!unit.isBook && (1 << index) != baseMask && (booksOnly || (baseType && itemType != baseType))) {
            continue;
        }
        // 新模式也要考虑先合书。铁砧互斥规则可在这一步排除不需要的附魔。
        if (baseType && unit.isBook && (!goal || !goal->maximizeSelected)
            && std::none_of(unit.enchantments.keyBegin(), unit.enchantments.keyEnd(),
                            [baseType](const QString &id) { return baseType->supportedEnchantments.contains(id); })) {
            continue;
        }
        State state;
        state.cost = 0;
        state.penalty = units.at(index).penalty;
        state.initialPenalty = state.penalty;
        state.isBook = unit.isBook;
        state.itemType = itemType;
        state.enchantments = units.at(index).enchantments;
        best[size_t(1 << index)].append(state);
    }

    /// 剪枝：状态太多的话只留代价最低的那些（前科小的也留几个，免得把"以后更省"的那条剪掉）。
    constexpr int kMaxStatesPerMask = 12;

    for (int mask = 1; mask < total; ++mask) {
        if (std::popcount(static_cast<unsigned>(mask)) < 2) {
            continue;
        }
        QList<State> &bucket = best[size_t(mask)];
        for (int left = (mask - 1) & mask; left > 0; left = (left - 1) & mask) {
            const int right = mask ^ left;
            if (right == 0) {
                continue;
            }
            // 每一对 (left, right) 只算一次（`left < right` 那一半）。
            if (left < right) {
                continue;
            }
            for (int li = 0; li < best[size_t(left)].size(); ++li) {
                for (int ri = 0; ri < best[size_t(right)].size(); ++ri) {
                    const State &leftState = best[size_t(left)].at(li);
                    const State &rightState = best[size_t(right)].at(ri);
                    // 左右不能对调着看（附魔价值只算牺牲品那一边），所以两种摆法都试。
                    for (int swapped = 0; swapped < 2; ++swapped) {
                        const State &targetState = swapped == 0 ? leftState : rightState;
                        const State &sacrificeState = swapped == 0 ? rightState : leftState;
                        const int sacrificeMask = swapped == 0 ? right : left;
                        if (goal && ((sacrificeMask & baseMask)
                                     || (targetState.isBook && !sacrificeState.isBook))) {
                            continue;
                        }
                        Unit target;
                        target.enchantments = targetState.enchantments;
                        target.penalty = targetState.penalty;
                        Unit sacrifice;
                        sacrifice.enchantments = sacrificeState.enchantments;
                        sacrifice.penalty = sacrificeState.penalty;
                        // 附魔书的倍率那一列：牺牲品是**书**才按书算，是装备就按物品那一列。
                        // 合并出来的那一件跟着**左边**（留下）那一件 —— 铁砧的结果就是把
                        // 左边那件改一改，所以拿一件装备当底子合到最后还是那件装备。
                        sacrifice.isBook = sacrificeState.isBook;

                        const MergeCost merge = makeMergeCost(target, sacrifice, targetState.itemType);
                        if (goal && merge.enchantValue == 0) {
                            continue;
                        }
                        // NOTE: 改名那 1 级**不塞进这里的代价**：铁砧那边 `AnvilMenu.
                        // createResult()` 里只有名字框填了个新名字才 `i += 1`，而且只加在
                        // 一次操作上。计划重建完再挑"最便宜的那一步"加（见 `renameStep`）。
                        // 能这么挑的前提是那一步原本 ≤ 38（加 1 才不超 39），所以这一层
                        // 要跟着记**最小那一步**。
                        State state;
                        state.cost = targetState.cost + sacrificeState.cost + merge.total;
                        state.penalty = merge.resultPenalty;
                        state.initialPenalty = targetState.initialPenalty;
                        state.isBook = targetState.isBook;
                        state.itemType = targetState.itemType;
                        state.maxStep = qMax(targetState.maxStep,
                                             qMax(sacrificeState.maxStep, merge.total));
                        state.minStep = qMin(targetState.minStep,
                                             goal ? merge.total : qMin(sacrificeState.minStep, merge.total));
                        state.enchantments = merge.result;
                        state.leftMask = left;
                        state.rightMask = right;
                        state.leftState = li;
                        state.rightState = ri;
                        state.leftIsSacrifice = swapped != 0;
                        state.merge = merge;
                        bucket.append(state);
                    }
                }
            }
        }

        // ---------- 剪枝 ----------
        std::sort(bucket.begin(), bucket.end(), [goal, mask, baseMask](const State &a, const State &b) {
            if (goal && (a.maxStep <= 39) != (b.maxStep <= 39)) {
                return a.maxStep <= 39;
            }
            if (goal && goal->maximizeSelected && (mask & baseMask)) {
                const auto aQuality = goalQuality(a.enchantments, *goal);
                const auto bQuality = goalQuality(b.enchantments, *goal);
                if (aQuality != bQuality) return aQuality > bQuality;
            }
            if (a.cost != b.cost) {
                return a.cost < b.cost;
            }
            if (a.maxStep != b.maxStep) {
                return a.maxStep < b.maxStep;
            }
            return a.penalty < b.penalty;
        });
        QList<State> kept;
        bool cappedHere = false;
        for (int candidateIndex = 0; candidateIndex < bucket.size(); ++candidateIndex) {
            const State &candidate = bucket.at(candidateIndex);
            bool dominated = false;
            for (const State &keptState : kept) {
                // 要算改名时 `minStep` 越小越好（越小越有地方塞改名那 1 级），所以它也得
                // "不比候选差"；不算改名时它跟目标无关，别让它削弱剪枝。
                const bool minStepOk = !includeRename || keptState.minStep <= candidate.minStep;
                const bool initialPenaltyOk = !goal || !includeRename || keptState.initialPenalty <= candidate.initialPenalty;
                if (minStepOk && initialPenaltyOk && keptState.cost <= candidate.cost
                    && keptState.penalty <= candidate.penalty
                    && keptState.maxStep <= candidate.maxStep
                    && keptState.isBook == candidate.isBook
                    && keptState.itemType == candidate.itemType
                    && keptState.enchantments == candidate.enchantments) {
                    dominated = true;
                    break;
                }
            }
            if (!dominated) {
                kept.append(candidate);
            }
            if (kept.size() >= kMaxStatesPerMask) {
                // 额度用完了、后面还有候选没看：这一层**丢过**没被支配的状态 ⇒ 结果只是
                // 近似最优。额度本身是为了"点一下别等几分钟"（见 Plan::approximate）。
                cappedHere = candidateIndex + 1 < bucket.size();
                break;
            }
        }
        approximate = approximate || cappedHere;
        bucket = kept;
    }
    plan.approximate = approximate;

    const QList<State> &finalStates = best[size_t(total - 1)];
    if (!goal && finalStates.isEmpty()) {
        plan.error = QCoreApplication::translate("AnvilPlanner", "无法生成合并方案。请检查附魔是否互斥。");
        return plan;
    }

    // ---------- 选哪一条 ----------
    // "合完是哪一件"要跟着用户抱来的那堆东西走：全是书 ⇒ 合出来还是书；里面有一件
    // 已经附过魔的装备 ⇒ 合出来必须是**那件装备**。不钉这一条的话，两件东西里"把装备
    // 当牺牲品喂给书"往往更便宜，算出来的计划就变成"把装备烧了换一本书"，不是用户要的。
    bool wantBook = true;
    for (const Unit &unit : units) {
        if (!unit.isBook) {
            wantBook = false;
            break;
        }
    }
    /// 改名那 1 级加在哪儿（`AnvilMenu.createResult()` 那条路）：
    /// - 塞进某一步合的时候 —— 只要那一步原本 ≤ 38（加 1 不超 39，而铁砧是 `>= 40` 才
    ///   拒绝）⇒ 一共多 1 级；
    /// - 否则合完之后**单独**改一次 —— 代价 = 这一件的前科 + 1、封顶 39（`k == i` 那一支
    ///   把 `cost >= 40` 压回 39，而且前科不变：单改名不算"在铁砧上用过一次"），所以这条
    ///   路永远不会被铁砧拒绝。
    const auto renameExtra = [includeRename, goal](const State &state) {
        if (!includeRename) {
            return 0;
        }
        const int standalonePenalty = goal ? state.initialPenalty : state.penalty;
        return state.minStep <= 38 ? 1 : qMin(standalonePenalty, 38) + 1;
    };
    /// 同样地看"能不能做出来"：累计小但中间某一步超了 39 的那条在生存里做不出来。
    auto better = [&](const State &candidate, int candidateMask, const State &chosen, int chosenMask) {
        const bool candidateFeasible = candidate.maxStep <= 39;
        const bool chosenFeasible = chosen.maxStep <= 39;
        if (candidateFeasible != chosenFeasible) {
            return candidateFeasible;
        }
        if (goal && goal->maximizeSelected) {
            const auto candidateQuality = goalQuality(candidate.enchantments, *goal);
            const auto chosenQuality = goalQuality(chosen.enchantments, *goal);
            if (candidateQuality != chosenQuality) return candidateQuality > chosenQuality;
        }
        if (goal && goal->objective == Objective::Operations) {
            const auto operations = [includeRename](const State &state, int mask) {
                return std::popcount(static_cast<unsigned>(mask)) - 1
                    + (includeRename && state.minStep > 38 ? 1 : 0);
            };
            if (operations(candidate, candidateMask) != operations(chosen, chosenMask)) {
                return operations(candidate, candidateMask) < operations(chosen, chosenMask);
            }
        }
        const qint64 candidateCost = candidate.cost + renameExtra(candidate);
        const qint64 chosenCost = chosen.cost + renameExtra(chosen);
        if (candidateCost != chosenCost) {
            return candidateCost < chosenCost;
        }
        if (candidate.penalty != chosen.penalty) {
            return candidate.penalty < chosen.penalty;
        }
        // 要算改名、又一样便宜时，优先"能塞进某一步"的那条：少开一次铁砧。
        return includeRename && candidate.minStep <= 38 && chosen.minStep > 38;
    };

    // 目标附魔 = 全部用上时、按"合完还是那一件"这条规矩的最优结果（用户列了哪些书，
    // 就奔着那套结果去）。
    int targetMask = total - 1;
    int targetIndex = -1;
    for (int index = 0; !goal && index < finalStates.size(); ++index) {
        if (finalStates.at(index).isBook != wantBook) {
            continue;
        }
        if (targetIndex < 0 || better(finalStates.at(index), targetMask, finalStates.at(targetIndex), targetMask)) {
            targetIndex = index;
        }
    }
    if (!goal && targetIndex < 0) {  // 兜底：一套符合"合完还是那一件"的都没有，就照累计最小那条
        targetIndex = 0;
    }
    const auto reachesGoal = [&](const State &state) {
        if (!goal) {
            return state.enchantments == finalStates.at(targetIndex).enchantments;
        }
        for (auto it = goal->minimumLevels.cbegin(); it != goal->minimumLevels.cend(); ++it) {
            if (state.enchantments.value(it.key()) < it.value()) {
                return false;
            }
        }
        return true;
    };
    // 材料可以不全用：所以要在**所有子集**合出来的状态里找，不只是"全用上"那一档 ——
    // 合出来同一套附魔、少花几本的那条更好（剩下的那几本在 `unused` 里点名）。
    int chosenMask = targetMask;
    int chosenIndex = targetIndex;
    for (int mask = 1; mask < total; ++mask) {
        if ((mask & baseMask) != baseMask) {
            continue;
        }
        const QList<State> &bucket = best[size_t(mask)];
        for (int index = 0; index < bucket.size(); ++index) {
            const State &state = bucket.at(index);
            if (state.isBook != wantBook || !reachesGoal(state)) {
                continue;
            }
            if (chosenIndex < 0 || better(state, mask, best[size_t(chosenMask)].at(chosenIndex), chosenMask)) {
                chosenMask = mask;
                chosenIndex = index;
            }
        }
    }
    if (chosenIndex < 0) {
        plan.error = approximate
            ? QCoreApplication::translate("AnvilPlanner", "搜索未找到满足目标的方案。请减少材料后重试。")
            : QCoreApplication::translate("AnvilPlanner", "现有材料无法达到目标附魔。请检查等级、材料和互斥关系。");
        return plan;
    }
    const State *finalState = &best[size_t(chosenMask)].at(chosenIndex);

    // ---------- 把步骤重建出来 ----------
    struct Walk {
        const std::vector<QList<State>> *best = nullptr;
        const QList<Unit> *units = nullptr;
        QList<Step> steps;
        QList<int> consumed;
        qint64 totalCost = 0;
        bool anyTooExpensive = false;

        /// 回一个"节点号"：叶子的节点号 = 输入下标，中间件的节点号 = 产出它的那一步在
        /// steps 里的序号（从输入个数开始数）。
        ///
        /// `identity`：这一件东西**是哪一件输入**（叶子下标）。中间件的那一件其实还是它左边
        /// 那一件（铁砧的结果就是把左边那件改一改，不是凭空多出来一件），所以它的身份要
        /// 一路传上来。`consumed` 收的是"被吃掉的那一件是**哪件输入**"—— 直接把
        /// `step.sacrificeIndex` 收进去的话，牺牲品是中间件的那一步就什么都不记（四件东西
        /// 按两两配对的次序合，最后一步被吃的是中间件 ⇒ 只会记下两件，而实际上你做掉了三件）。
        std::map<int, int> identity;

        int walk(int mask, int index) {
            const State &state = (*best)[size_t(mask)].at(index);
            if (state.leftState < 0) {
                // 叶子的"节点号"就是输入下标，而它的身份也就是它自己 —— 表里不用记。
                return std::countr_zero(static_cast<unsigned>(mask));
            }
            const int leftNode = walk(state.leftMask, state.leftState);
            const int rightNode = walk(state.rightMask, state.rightState);
            Step step;
            const int targetNode = state.leftIsSacrifice ? rightNode : leftNode;
            const int sacrificeNode = state.leftIsSacrifice ? leftNode : rightNode;
            step.targetIndex = targetNode < units->size() ? targetNode : -1;
            step.sacrificeIndex = sacrificeNode < units->size() ? sacrificeNode : -1;
            step.targetNode = step.targetIndex < 0 ? targetNode : -1;
            step.sacrificeNode = step.sacrificeIndex < 0 ? sacrificeNode : -1;
            step.cost = state.merge;
            step.result = state.enchantments;
            step.resultIsBook = state.isBook;
            if (state.itemType) step.resultItemType = state.itemType->id;
            steps.append(step);
            const int node = units->size() + steps.size() - 1;
            // 中间件在表里、叶子不在表里（叶子的身份就是它的下标）。
            const int targetIdentity = identity.count(targetNode) > 0 ? identity.at(targetNode) : targetNode;
            const int sacrificeIdentity =
                identity.count(sacrificeNode) > 0 ? identity.at(sacrificeNode) : sacrificeNode;
            identity[node] = targetIdentity;  // 这一件还是左边那一件
            totalCost += state.merge.total;
            if (state.merge.tooExpensive) {
                anyTooExpensive = true;
            }
            consumed.append(sacrificeIdentity);
            return node;
        }
    };

    Walk walk;
    walk.best = &best;
    walk.units = &units;
    walk.walk(chosenMask, chosenIndex);

    plan.ok = true;
    plan.steps = walk.steps;
    plan.renameCost = renameExtra(*finalState);
    plan.totalCost = walk.totalCost + plan.renameCost;
    // 改名那 1 级落在**最便宜的那一步**上（那一步原本 ≤ 38 才塞得进去，所以挑最小的那步）。
    // 塞不进去（每一步都 39）就留到合完之后单独改一次 —— `renameStep` 留在 -1。
    if (includeRename && finalState->minStep <= 38) {
        int cheapest = -1;
        for (int index = int(plan.steps.size()) - 1; index >= 0;) {
            if (cheapest < 0
                || plan.steps.at(index).cost.total <= plan.steps.at(cheapest).cost.total) {
                cheapest = index;
            }
            index = goal ? plan.steps.at(index).targetNode - int(units.size()) : index - 1;
        }
        if (cheapest >= 0) {
            plan.renameStep = cheapest;
            plan.steps[cheapest].renamedHere = true;
        }
    }
    plan.finalPenalty = finalState->penalty;
    plan.finalEnchantments = finalState->enchantments;
    plan.finalIsBook = finalState->isBook;
    if (finalState->itemType) plan.finalItemType = finalState->itemType->id;
    plan.anyTooExpensive = walk.anyTooExpensive;
    plan.withinSurvival = !walk.anyTooExpensive;
    for (int index = 0; index < units.size(); ++index) {
        if ((chosenMask & (1 << index)) == 0) {
            plan.unused.append(index);
        }
    }
    plan.consumed = walk.consumed;
    return plan;
}

Plan plan(const QList<Unit> &units, bool includeRename) {
    return findPlan(units, includeRename, nullptr, 0, false);
}

Routes planForGoal(const QList<Unit> &units, const Goal &goal) {
    Routes routes;
    if (units.size() > kMaxUnits) {
        routes.direct = findPlan(units, goal.rename, &goal, 0, false);
        return routes;
    }
    for (int index = 0; index < units.size(); ++index) {
        if (!units.at(index).isBook) {
            routes.baseIndex = index;
            break;
        }
    }
    if (goal.maximizeSelected && !units.isEmpty() && units.first().isBook) routes.baseIndex = -1;
    int baseMask = routes.baseIndex < 0 ? 0 : 1 << routes.baseIndex;
    if (goal.maximizeSelected && !units.isEmpty()) baseMask = 1;
    routes.direct = findPlan(units, goal.rename, &goal, baseMask, false);
    if (routes.baseIndex < 0 || goal.minimumLevels.isEmpty()
        || (!goal.maximizeSelected && routes.direct.withinSurvival && routes.direct.totalCost == 0)) {
        return routes;
    }
    QList<Unit> reset = units;
    Unit &base = reset[routes.baseIndex];
    if ((!goal.maximizeSelected && base.penalty == 0) || base.enchantments.isEmpty()) {
        return routes;
    }
    QMap<QString, int> removed = base.enchantments;
    removed.remove(QStringLiteral("binding_curse"));
    removed.remove(QStringLiteral("vanishing_curse"));
    // 砂轮保留的每条诅咒都会给成品增加一次先前工作惩罚。
    const int resetPenalty = penaltyForUses(int(base.enchantments.size() - removed.size()));
    if (resetPenalty >= base.penalty && (!goal.maximizeSelected || removed.isEmpty())) {
        return routes;
    }
    for (auto it = removed.cbegin(); it != removed.cend(); ++it) {
        base.enchantments.remove(it.key());
    }
    base.penalty = resetPenalty;
    Plan alternative = findPlan(reset, goal.rename, &goal, baseMask, true);
    if (!alternative.withinSurvival) {
        return routes;
    }
    const Plan &direct = routes.direct;
    const bool cheaper = alternative.totalCost < direct.totalCost;
    const bool fewer = alternative.operationCount() < direct.operationCount();
    const auto alternativeQuality = goalQuality(alternative.finalEnchantments, goal);
    const auto directQuality = goalQuality(direct.finalEnchantments, goal);
    const bool betterCost =
        goal.objective == Objective::Levels ? cheaper || (alternative.totalCost == direct.totalCost && fewer)
                                           : fewer || (alternative.operationCount() == direct.operationCount() && cheaper);
    const bool betterPlan = goal.maximizeSelected && alternativeQuality != directQuality
        ? alternativeQuality > directQuality : betterCost;
    if (!direct.withinSurvival || betterPlan) {
        routes.grindstone = std::move(alternative);
        routes.removedEnchantments = std::move(removed);
    }
    return routes;
}

}  // namespace Anvil
