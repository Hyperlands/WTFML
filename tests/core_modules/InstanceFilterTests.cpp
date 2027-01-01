#include "Support.hpp"

void runInstanceFilterTests() {
    section("ZS. 实例页的搜索与筛选：搜哪些串 / 三档筛子怎么算");

    // 造一条长得像真机上那些的实例：目录名把加载器版本揉进去了，显示名另有一套拼法。
    const auto makeParts = [](const QString &id, const QString &custom, const QString &real,
                              const QString &loader, const QString &loaderVersion) {
        VersionDisplayParts parts;
        parts.id = id;
        parts.customName = custom;
        parts.realVersion = real;
        parts.loaderName = loader;
        parts.loaderVersion = loaderVersion;
        return parts;
    };

    // ---------- ZS1. 参与搜索的串 ----------
    const VersionDisplayParts pack = makeParts(QStringLiteral("我的整合包-1.18.2-Forge_40.3.12"),
                                               QStringLiteral("我的整合包"),
                                               QStringLiteral("1.18.2"), QStringLiteral("Forge"),
                                               QStringLiteral("40.3.12"));
    const QStringList texts = InstanceFilter::textsFor(pack, pack.loaderName,
                                                        pack.loaderVersion, pack.realVersion);
    check(texts.contains(QStringLiteral("我的整合包-1.18.2-Forge")),
          "ZS1 显示名（拼出来的那一串）在里头 —— 用户是照着屏幕上那一行打的",
          texts.join(QStringLiteral(" | ")));
    check(texts.contains(QStringLiteral("我的整合包-1.18.2-Forge_40.3.12")),
          "ZS1 目录名也在（加载器版本号只在它这儿是齐的）");
    check(texts.contains(QStringLiteral("1.18.2")) && texts.contains(QStringLiteral("Forge")),
          "ZS1 实际版本与加载器名各自单独可搜");
    {
        // 自定义名 / 实际版本**各自单独**都要在可比对的串里：它们是这个实例的名字和版本，
        // 不管显示名长什么样都得搜得到（UI 问题 #14 之后显示名固定，这里钉的是同一件事
        // 的另一半 —— 每个字段自己也是一条可搜的串）。
        check(texts.contains(QStringLiteral("我的整合包")) && texts.contains(QStringLiteral("1.18.2")),
              "ZS1 名字和版本各自单独可搜（不只靠显示名那一串）",
              texts.join(QStringLiteral(" | ")));
    }
    {
        // 空字段不许混进去：一个空串会让**任何**关键词都命中（`contains("")` 恒真）。
        const VersionDisplayParts bare = makeParts(QStringLiteral("原版ATT2地图（无模组）"),
                                                   QString(), QString(), QString(), QString());
        const QStringList bareTexts = InstanceFilter::textsFor(bare, bare.loaderName,
                                                               bare.loaderVersion, QString());
        // 这个实例没有自定义名、没有实际版本：`formatVersionName()` 拼出来就是目录名，
        // 去重之后只剩**一条** —— 空字段一个都不放进去。
        check(!bareTexts.contains(QString()) && bareTexts.size() == 1,
              "ZS1 空字段一个都不放进去、重复的串只留一份（空串会让「搜什么都搜得到」）",
              QStringLiteral("%1 个串：%2").arg(bareTexts.size()).arg(bareTexts.join('/')));
        InstanceFilter::Facts facts;
        facts.texts = bareTexts;
        InstanceFilter::Query query;
        query.text = QStringLiteral("绝对搜不到的一串字");
        check(!InstanceFilter::matches(query, facts), "ZS1 前提成立：这一串确实搜不到");
    }
    {
        // 合并实例（PCL / HMCL 那种）：`VersionDisplayParts::loaderName` 是**空的**，加载器只写在
        // 版本 json 的 `libraries` 里 —— 名字和版本由调用方判好递进来（`loaderName()` 那一路）。
        // 这一格钉的是"这一层读的是递进来的那两格，而不是 `parts.loaderName`"。
        const VersionDisplayParts merged =
            makeParts(QStringLiteral("我的整合包-1.18.2"), QStringLiteral("我的整合包"),
                      QStringLiteral("1.18.2"), QString(), QString());
        const QStringList mergedTexts = InstanceFilter::textsFor(merged,
                                                                QStringLiteral("Fabric"),
                                                                QStringLiteral("0.16.14"), QString());
        InstanceFilter::Facts mergedFacts;
        mergedFacts.texts = mergedTexts;
        mergedFacts.hasLoader = true;
        InstanceFilter::Query fabric;
        fabric.text = QStringLiteral("fabric");
        InstanceFilter::Query fabricVersion;
        fabricVersion.text = QStringLiteral("0.16.14");
        check(mergedTexts.contains(QStringLiteral("Fabric")) &&
                  InstanceFilter::matches(fabric, mergedFacts) &&
                  InstanceFilter::matches(fabricVersion, mergedFacts),
              "ZS1 合并实例：加载器名 / 版本用的是**调用方递进来的**那两格 —— 搜「fabric」搜得到"
              "（读 `parts.loaderName` 的话这一格恒空，屏幕上写着 Fabric 却搜不出来）",
              mergedTexts.join(QStringLiteral(" | ")));
        check(!InstanceFilter::textsFor(merged, QString(), QString(), QString())
                   .contains(QStringLiteral("Fabric")),
              "ZS1 没人递加载器名时它也不会凭空冒出来（这一层不自己回扣版本 json）");
    }

    {
        // 合并实例（PCL / HMCL）屏幕上那一行的版本号来自版本 json，不在 `parts` 里：
        // 调用方把 `instanceDisplayGameVersion()` 判好递进来，才搜得到。
        const VersionDisplayParts merged =
            makeParts(QStringLiteral("魔改版ATT2-BC&A&IS(多周目)"), QStringLiteral("魔改版ATT2"),
                      QString(), QString(), QString());
        const QStringList noGameVersion = InstanceFilter::textsFor(merged, QString(), QString(), QString());
        InstanceFilter::Facts facts;
        facts.texts = noGameVersion;
        InstanceFilter::Query query;
        query.text = QStringLiteral("1.20.1");
        check(!InstanceFilter::matches(query, facts),
              "ZS1 前提：`parts.realVersion` 空着时，版本号（屏幕上写着）搜不到");
        const QStringList withGameVersion = InstanceFilter::textsFor(
            merged, QString(), QString(), QStringLiteral("1.20.1"));
        facts.texts = withGameVersion;
        check(withGameVersion.contains(QStringLiteral("1.20.1")) &&
                  InstanceFilter::matches(query, facts),
              "★ ZS1 合并实例：调用方递进来的实际游戏版本也参与搜索（屏幕上写 1.20.1 就得搜得到）",
              withGameVersion.join(QStringLiteral(" | ")));
        // 重复的串只留第一份：显示名/自定义名/实际版本经常是同一串，重复不会改变匹配，
        // 但验证工程和读代码的人会按"几个串"数错。
        const QStringList deduped = InstanceFilter::textsFor(
            makeParts(QStringLiteral("1.20.1"), QStringLiteral("1.20.1"),
                      QStringLiteral("1.20.1"), QString(), QString()),
            QString(), QString(), QStringLiteral("1.20.1"));
        check(deduped == QStringList{QStringLiteral("1.20.1")},
              "★ ZS1 同一串出现多次只留一份（显示名 / 自定义名 / 实际版本常常是同一个版本号）",
              deduped.join(QStringLiteral(" | ")));
    }

    {
        using namespace InstanceFilter;
        VersionDisplayParts renamed;
        renamed.id = QStringLiteral("周末联机");
        renamed.isModpack = true;
        renamed.modpackName = QStringLiteral("Better MC - BMC4");
        const auto terms = textsFor(renamed, QStringLiteral("Forge"), {}, {});
        const Facts pack{terms, true, true, true};
        const Facts vanillaPack{terms, false, true, true};
        const Facts ordinary{terms, true, true, false};
        check(matches({QStringLiteral("bmc4 forge"), Kind::Modpack, true}, pack) &&
                  matches({{}, Kind::Modpack, false}, vanillaPack) &&
                  !matches({{}, Kind::Vanilla, false}, vanillaPack) &&
                  !matches({{}, Kind::Modded, false}, pack) &&
                  !matches({{}, Kind::Modpack, false}, ordinary) &&
                  matches({{}, Kind::Modded, false}, ordinary),
              "ZS1 按来源单列整合包，重命名后仍可搜包名，不按名称猜类型");
    }
    // ---------- ZS2. 分词 ----------
    check(InstanceFilter::searchTokens(QStringLiteral("  整合包   forge  ")).size() == 2,
          "ZS2 前后空白折掉、中间连着几个空格算一个",
          InstanceFilter::searchTokens(QStringLiteral("  整合包   forge  ")).join(QStringLiteral(",")));
    check(InstanceFilter::searchTokens(QStringLiteral("\t1.18.2\nforge")).size() == 2,
          "ZS2 制表符和换行也当分隔（从别处粘一串过来的样子）");
    check(InstanceFilter::searchTokens(QString()).isEmpty()
              && InstanceFilter::searchTokens(QStringLiteral("   ")).isEmpty(),
          "ZS2 空串 / 全是空白 ⇒ 空表（待会儿一条都不拦）");

    // ---------- ZS3. 匹配：词与词是与、词与串是或 ----------
    InstanceFilter::Facts packFacts;
    packFacts.texts = texts;
    packFacts.hasLoader = true;
    const auto hit = [&packFacts](const QString &text) {
        InstanceFilter::Query query;
        query.text = text;
        return InstanceFilter::matches(query, packFacts);
    };
    check(hit(QStringLiteral("整合包")) && hit(QStringLiteral("FORGE")) && hit(QStringLiteral("1.18")),
          "ZS3 命中子串就算（大小写不敏感 —— 用户不会照着大小写打）");
    check(hit(QStringLiteral("整合包 forge")) && hit(QStringLiteral("forge 整合包")),
          "ZS3 两个词都要命中，顺序随便（用户手里那两句常常不在同一段里）");
    check(!hit(QStringLiteral("整合包 fabric")),
          "ZS3 有一个词一个地方都命不中 ⇒ 整条不算（词与词是「与」）");
    check(!hit(QStringLiteral("fabric")), "ZS3 压根没有那一串 ⇒ 不算");

    // ---------- ZS4. 三档筛子 ----------
    {
        InstanceFilter::Facts plain;  // 没加载器、没记录
        plain.texts = QStringList{QStringLiteral("原版 1.20.1")};
        InstanceFilter::Facts modded = packFacts;  // 有加载器

        InstanceFilter::Query vanilla;
        vanilla.kind = InstanceFilter::Kind::Vanilla;
        check(InstanceFilter::matches(vanilla, plain) && !InstanceFilter::matches(vanilla, modded),
              "ZS4 「原版」= 没检测到模组加载器（判据是 loaderName，不是「装没装 mods」）");

        InstanceFilter::Query moddedQuery;
        moddedQuery.kind = InstanceFilter::Kind::Modded;
        check(InstanceFilter::matches(moddedQuery, modded)
                  && !InstanceFilter::matches(moddedQuery, plain),
              "ZS4 「模组」= 检测到了模组加载器（两档互斥，同一个实例不会被两边都算上）");

        InstanceFilter::Query recent;
        recent.recentOnly = true;
        InstanceFilter::Facts played = plain;
        played.recent = true;
        check(InstanceFilter::matches(recent, played) && !InstanceFilter::matches(recent, plain),
              "ZS4 「最近运行」只认账本上还留着记录的");

        // 三档叠着用是**与**：筛子过不了的时候，搜索词再准也没用。
        InstanceFilter::Query combined = vanilla;
        combined.recentOnly = true;
        check(!InstanceFilter::matches(combined, plain),
              "ZS4 两档叠着是「与」（原版 + 最近运行：一条「原版、没运行记录」的实例过不了）");
        combined.text = QStringLiteral("原版");
        check(!InstanceFilter::matches(combined, plain), "ZS4 搜索词命中也不算数（叠着的两档没过）");
    }

    // ---------- ZS5. 「在不在筛」这一个判据 ----------
    {
        const InstanceFilter::Query empty;
        check(!empty.isActive(),
              "★ ZS5 一个字都没填、三颗都没勾 ⇒ **不在筛**（这条路上一条都不许滤掉）");
        InstanceFilter::Query typed;
        typed.text = QStringLiteral("   ");
        check(!typed.isActive(), "ZS5 只打了几个空格一样是「没在筛」（按去掉空白之后算）");
        typed.text = QStringLiteral("a");
        check(typed.isActive(), "ZS5 有一个字就算在筛");
        InstanceFilter::Query chip;
        chip.recentOnly = true;
        check(chip.isActive(), "ZS5 只勾了一颗筛选 chip 也算在筛");
        // 「不在筛」的那一条路必须**原样放行**：`matches()` 对着空条件也得回真。
        InstanceFilter::Facts anything;
        anything.texts = QStringList{QStringLiteral("随便什么")};
        check(InstanceFilter::matches(empty, anything),
              "★★ ZS5 空条件对任何一条都回真（`isActive()` 为假时调用方照样只走 matches()）");
    }

    // ---------- ZS6. 拼音兼容：打拼音 / 首字母也能搜到中文实例名 ----------
    {
        const VersionDisplayParts chinese =
            makeParts(QStringLiteral("生活大冒险-1.20.1-Fabric"), QStringLiteral("生活大冒险"),
                      QStringLiteral("1.20.1"), QStringLiteral("Fabric"), QStringLiteral("0.16.14"));
        const QStringList chineseTexts =
            InstanceFilter::textsFor(chinese, chinese.loaderName, chinese.loaderVersion,
                                     chinese.realVersion);
        InstanceFilter::Facts chineseFacts;
        chineseFacts.texts = chineseTexts;
        chineseFacts.hasLoader = true;
        const auto hitZh = [&chineseFacts](const QString &text) {
            InstanceFilter::Query query;
            query.text = text;
            return InstanceFilter::matches(query, chineseFacts);
        };
        check(hitZh(QStringLiteral("生活大冒险")) && hitZh(QStringLiteral("生活")),
              "ZS6 原文子串照旧命中（拼音兼容没把原路弄坏）");
        check(hitZh(QStringLiteral("shenghuodamaoxian")) && hitZh(QStringLiteral("shdmx")),
              "ZS6 全拼与首字母命中中文实例名（#255）");
        check(hitZh(QStringLiteral("shenghuo")) && hitZh(QStringLiteral("dmx")),
              "ZS6 部分全拼 / 部分首字母也命中");
        check(hitZh(QStringLiteral("shenghuodamaoxian fabric")) &&
                  hitZh(QStringLiteral("shdmx 1.20.1")),
              "ZS6 拼音词和普通词叠着用仍是「与」");
        check(!hitZh(QStringLiteral("shdmx 整合包")),
              "ZS6 有一个词命不中 ⇒ 整条不算（拼音没改「与」的语义）");
        check(!hitZh(QStringLiteral("shanghai")), "ZS6 无关拼音不误命中");
        check(hitZh(QStringLiteral("fabric")), "ZS6 加载器名照旧可搜（字段之间仍是「或」）");
    }
}

