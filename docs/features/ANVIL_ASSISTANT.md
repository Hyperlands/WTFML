# 附魔助手

这页说明如何在工具箱计算 Java 版铁砧的附魔顺序。

## 录入材料和目标

- 先选成品的基底，可以是具体装备或附魔书。再添加材料并录入各件的已有附魔、等级和铁砧使用次数。基底计入十件上限。
- 可合并的装备材料沿用基底的种类和材质。基底是附魔书时只能添加附魔书。恢复缺少材质的旧记录时，需要确认实际装备类型。
- 「目标附魔」只列出材料中已有且适用于基底的附魔，支持逐项勾选和全选。
- 计算优先生存模式可完成的路线。所选目标有多种等级组合时，优先选择总等级更高的结果，再优先减少额外附魔，最后按经验等级或铁砧操作次数排序。每条路线会列出附带的额外附魔和未使用的材料。若材料组合触及搜索上限，结果会标明近似最优。

## 看懂结果

- 每步标出左右槽和所需等级。生存模式下一步达到 40 级就会显示「过于昂贵」。材料等级不足或附魔互斥时会单独提示。
- 依据 Java 版规则，混合附魔书只会把适用的附魔转移给主物品，不适用的附魔会列在该步的提示里，且不计费。整本书没有适用于主物品的附魔时，归入未使用材料。一本带保护和击退的书用在头盔上时，只计算保护。 [Minecraft Wiki 附魔适用表](https://minecraft.wiki/w/Enchantment) [Minecraft Wiki 铁砧费用](https://minecraft.wiki/w/Anvil_mechanics)
- 若先对主物品使用砂轮能改善方案，且现有附魔书能补齐目标，就同时显示砂轮方案和直接合并的结果。砂轮会清除主物品的普通附魔并保留诅咒。已选目标以外的附魔也可能消失。计算不计入砂轮返还的经验。

装备合并按满耐久计费。材料种类、可适用附魔、同级附魔提升规则和砂轮行为依据 Minecraft Wiki。 [铁砧机制](https://minecraft.wiki/w/Anvil_mechanics) [附魔适用表](https://minecraft.wiki/w/Enchantment) [附魔书](https://minecraft.wiki/w/Enchanted_Book) [砂轮](https://minecraft.wiki/w/Grindstone) [工具](https://minecraft.wiki/w/Tool) [矛](https://minecraft.wiki/w/Spear) [盔甲](https://minecraft.wiki/w/Armor)
