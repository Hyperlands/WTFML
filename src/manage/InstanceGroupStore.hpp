/**
 * @file InstanceGroupStore.hpp
 * @brief 实例分组：把一份 .minecraft 里的实例归到用户自己建的几个组里。
 * @note 落盘在 <数据目录>/wtfml.folders，与 FolderManager 平级（都是"读盘 + 语义 +
 * 发信号"，界面拿信号去重灌列表）。本文件只管数据与文件，**不弹窗**。
 *
 * 【为什么每份 .minecraft 一个文件】
 *
 * 分组是"这一份 .minecraft 里的实例怎么摆"，不是"启动器全局的实例怎么摆"——
 * 用户加了三份游戏目录，每份里那些整合包的分组方式毫无关系。挂在数据根目录下
 * （而不是 versions/ 下）另有理由：删掉 versions 重下一遍是常见操作，用户的
 * 分组不该跟着陪葬。
 *
 * 【为什么成员键是「稳定 id，没有就退回目录名」】
 *
 * 实例的天然身份是目录名，但目录名会被改（启动器里改名、用户在资源管理器里改名）。
 * 所以长期来看归属得挂在一个不随名字变的 id 上（wtfml.meta 里的 instanceId，见
 * VersionManager::ensureInstanceId()）。
 *
 * NOTE: instanceId 只能在实例被启动器碰过一次之后才有（三条写路径都会顺手生成），
 * 不能要求扫描时就有：扫描是只读路径，绝不能带副作用，否则老实例一上来全丢分组。
 * 所以读取时"先按稳定 id 找、再按目录名找"，写入一律用调用方给的键，
 * 而调用方（MainWindow::instanceKey()）的规则是"有 id 用 id，没有用目录名"。
 * 于是还没生成 id 的老实例，分组归属靠目录名认 —— 这正是它唯一的现实语义。
 *
 * 【置顶前的归属：文件里那一格 pinOrigin —— 它就是"这个实例的老家"】
 *
 * 那颗上箭头点下去的时候顺手把"它当时待在哪一组"记下来（pinOrigin，
 * 与 members 平级的一个对象、同一套实例键），下箭头点下去时按它写回去：
 *
 * 置顶是**两边都显示** —— 原来那一条留在自己那一组里，置顶组里再多出一条同名的。
 * 所以这一格是**这个实例真正的老家**，有**两位读者**，
 * 而两位必须看到同一个答案：
 * - 取消置顶（unpinInstance()）：把它送回老家（下面那三种形态逐条不变）；
 * - 显示层（MainWindow::homeGroupIdOf()）：置顶着的那一条**还要**在老家那一组里
 * 出现一次（那一条同名的就是它）。
 * 谁都不许自己再猜一遍"它本来该在哪一组" —— 猜的那一份迟早会和这儿分家，表现是
 * "取消置顶之后它跳去了一个和它旁边那一条不一样的组"。
 * NOTE: 置顶那一刻起 members 仍然指着**置顶组**（"在不在置顶组里"就是靠它判的，
 * 见 isPinned()），老家只记在这一格 —— 两份数据说的是两件事，别合并。
 *
 * - 记的是一个**组 id** ⇒ 老家就是那个组（显示层把它摆回那一组，取消置顶也回那儿）；
 * - 记的是 ungroupedMarker() 那个**保留值** ⇒ 老家是"用户明确选的未分组"；
 * - 记的是 **null** ⇒ 置顶时它**根本没有这一条归属**（用户从没表过态，显示层是按版本
 * 类型把它归在某一组里的）⇒ 取消置顶时把 members 里那一条**删掉**（不是写
 * ungroupedMarker()），显示层按同一套规则再算一遍，落回它置顶时**显示**的那一组。
 * 写 marker 等于替用户说了"我就想待在未分组"这句他没说过的话 —— 那个实例从此再也
 * 不会被自动归类了（见 ungroupedMarker() 那段）；
 * - **压根没有这一条**（早先就在置顶组里的老数据、或者用户自己用「移入分组」
 * 把它塞进去的）⇒ 老家是**未分组**。
 *
 * 写这一格的有三处："置顶"（pinInstance()，记下这一刻的老家）、**"改老家"**
 * （setInstanceHomeGroup() —— 实例正在置顶组里、而用户在概览那一栏改了「分组…」，
 * 要改的是老家而不是 members）、以及改名时由 rekey() 一起搬。读它的有两位：取消置顶
 * （unpinInstance()，见上）和显示层（pinOriginOf() → MainWindow::homeGroupIdOf()）。
 * **谁该留下由 writeThrough() 里那一道自清理不变量说了算**：只留"这一条此刻确实待在
 * 置顶组里"的记录 —— 于是移入别组 / 移出分组 / 删组 / 换一个置顶组 / 恢复默认这一串
 * 动作，一个都不用自己记得去删记录。这类"几个动作各自记得清理"的写法漏一个是没有
 * 声音的（表现是"某条路径走完之后取消置顶跳去了一个奇怪的组"，界面上什么都看不出来），
 * 所以它是一条写在唯一那道写口的规则。
 * NOTE: 那道自清理也解释了 setInstanceHomeGroup() 为什么不能直接走 assign()：assign()
 * 写的是 members，而 members 一旦不再指着置顶组，这道不变量当场就把老家那一格
 * 丢掉（"这一条此刻确实待在置顶组里"不成立了）—— 表现是"在置顶状态下改了分组，
 * 取消置顶之后落进了未分组"。
 * NOTE: 文件格式版本**不动**（还是 kVersion = 1）：这是一格可有可无的新键 ——
 * 老文件读出来就是"一条记录都没有"。
 *
 * 【读盘策略：不缓存，按需读】
 *
 * 每个访问器内部比一下 AppPaths::minecraftDir() 和上次读的那份，不一样就重读。于是
 * "换游戏文件夹 → 分组自动换成那一份"不需要任何显式重置钩子 —— 那种钩子的典型失效
 * 形态是"某条换目录的路径忘了调它"，而这里它在结构上不可能发生。
 */
#pragma once

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>

class InstanceGroupStore : public QObject {
    Q_OBJECT

public:
    /// 一个分组。id 是启动器生成的不变标识（组可以改名，id 不变），name 是显示名。
    struct Group {
        QString id;
        QString name;
        /// 这一组在实例树里**画成展开的还是收着的**（要求里的
        /// 「默认展开/关闭」）。
        ///
        /// NOTE: 它既是"默认"也是"当前"——**只有这一份状态**。用户点一下组行（或者齿轮
        /// 菜单里那一项）就把它翻过来并落盘，下一次重灌那张树照着它摆。两处各记一份
        /// 的话，树每次刷新（装完一个版本、改个名、换个目录都会重灌）就会把用户刚
        /// 收起来的组又撑开 —— 而"点一下打开/关闭"正是用户要的那件事。
        bool expanded = true;

        /// 这一组是**置顶组**：实例行行尾那颗上箭头点了就把实例移进这一组
        /// （要求：「置顶以后进选了这个的组」）。
        ///
        /// NOTE: 全清单里**最多一个**（哪一组当家由用户在「分组设置」里勾）。文件是可以被
        /// 手改的，所以两头都把它当"只能有一个"来对待：读侧归一化（见 groups() 里
        /// 那一段），写侧设上去的时候把别的组这一位清掉（见 setGroupPinned()）。
        bool pinned = false;

        // 逐字段比较：MainWindow 靠它判断"用户在对话框里改过组清单没有"，
        // 没改就不去写盘。**expanded 也算在里面**：折叠状态是用户改出来的一格。
        // **pinned 也走同一条**（`= default` 会把上面两个 bool 一起比）：置顶组是哪个也
        // 是用户改出来的一格 —— 不带上它的话，用户在对话框里只换了置顶组、按「确定」，
        // 两份清单比出来"没变"，那一次修改就被静默丢掉了。
        friend bool operator==(const Group &, const Group &) = default;
    };

    /// 六个**默认组**的身份（要求：「可安装mod，原版，快照版，远古版，愚人节版，置顶」）。
    ///
    /// 枚举的顺序就是界面上从上到下的顺序（见 defaultGroups()）—— **置顶排在最前**，
    /// 「置顶」这个名字本身就是"放到最上面去"的意思，排在末尾就名不副实了。
    enum class DefaultKind {
        Pinned,      ///< 置顶：唯一一个**不自动往里塞**的（放什么进去是用户自己的事）
        Moddable,    ///< 可安装mod：装了模组加载器的实例（wtfml.meta 里有 loaderName）
        Vanilla,     ///< 原版：正式版，没装加载器
        Snapshot,    ///< 快照版
        Old,         ///< 远古版
        AprilFools,  ///< 愚人节版：按版本 id 判，和 `type` 无关（见 VersionCategory.hpp）
    };

    explicit InstanceGroupStore(QObject *parent = nullptr);

    /// 一个默认组的 id。**写死的字符串、不是 UUID**：自动归类是按 id 找组的，
    /// 每次启动换一个 id 就等于每次都认不出来（表现是"昨天分好的，今天又全回未分组"）。
    /// 顺带的好处是用户在文件里一眼能看出哪几个是默认组。
    static QString defaultGroupId(DefaultKind kind);

    /// 一个默认组的名字（就是用户给的那几个词）。
    static QString defaultGroupName(DefaultKind kind);

    /// 六个默认组，按**界面上从上到下**的顺序（置顶在最前）。id 见 defaultGroupId()。
    static QList<Group> defaultGroups();

    /// 把六个默认组**种**进这一份 .minecraft（第一次用它的时候）。
    ///
    /// NOTE: 只在 wtfml.folders **不存在**时种。文件在（哪怕里面一个组都没有 —— 用户把
    /// 六个默认组全删光了）就一个字节都不写。**"默认组可以删"这件要求的全部实现
    /// 就是这一条**：删了不会再长回来。
    /// NOTE: 发 groupsChanged（写成功才发）。调用方如果是"因为要重画才来种的"，自己挡信号。
    /// @param errorOut 失败原因（给用户看的一句话）。文件本来就在 = 直接成功、不写盘。
    bool seedDefaultGroups(QString *errorOut = nullptr);

    /// 把组清单**恢复成六个默认组**（要求里的「恢复默认分组设置」）。
    ///
    /// 它是 `replaceGroups(defaultGroups())` 的一个有名字的说法，单独列出来是为了让
    /// "这一件事"在调用处读得出来，也为了让两个后果在唯一一处写清楚：
    /// - **用户自己建的组会消失**，组里那些实例**一个都不会被删**：它们指向的组没了，
    /// 按 replaceGroups() 的规矩那条归属一起被清掉 —— 于是它们回到"没表过态"，
    /// 下一次刷新按版本类型自动归类（可安装mod / 原版 / 快照版 / 远古版 / 愚人节版）。
    /// - **六个默认组的 id 是写死的**（defaultGroupId），所以原来归在默认组里的实例
    /// 还在原处：哪怕用户把「原版」改过名，恢复之后名字回到「原版」、成员不变。
    /// @param errorOut 失败原因（给用户看的一句话）。
    bool restoreDefaultGroups(QString *errorOut = nullptr);

    /// 归属表里那个**保留值**：用户**明确**选过「未分组」。
    ///
    /// 【为什么"没有这一条"和"这一条写着它"必须分开】
    ///
    /// 没有这一条 = 用户从来没给这个实例表过态 → MainWindow 会按版本类型把它归到对应的
    /// 默认组里去（"可安装mod / 原版 / 快照版 / 远古版 / 愚人节版"就是靠这个动起来的）。
    /// 而用户在对话框里选了「未分组」，表的就是"别归类，我就想让它待在未分组里"这个态 ——
    /// 两者在界面上是同一格（都画在「未分组」底下），在文件里必须是两回事，否则
    /// "点了确定但没生效"：下一个刷新就又把它拉回默认组去。
    ///
    /// 取值是一个**不可能和组 id 撞**的串（组 id 是 UUID 或者 default-* 那六个）。
    static QString ungroupedMarker();

    /// 这个实例的归属**表过态**没有（不管表的是哪个组、哪怕那个组已经被删了）。
    ///
    /// NOTE: 判据刻意**不看那个组还在不在**：组被删掉之后指向它的那条残留（清理要等下一次
    /// 写）在这条上仍然是"表过态"。于是"删掉一个默认组，它里面的实例落到未分组"是
    /// 天然的 —— 用不着为它写任何清理代码，也不会被自动归类又抓回别的组去。
    bool isAssigned(const QString &instanceKey) const;

    /// 全部组，按用户排的顺序。文件不存在 / 读不懂时是空的。
    ///
    /// 读出来的东西按不可信数据清洗：没有 id 的条目丢掉（认不出来）、id 重复的只留
    /// 第一个、名字为空的用 id 顶上（界面上至少还认得出来是哪一个）、**置顶组多了也只留
    /// 第一个**（`Group::pinned` 最多一个，理由写在 .cpp 里那段 `★ 归一化`）。
    QList<Group> groups() const;

    /// @param instanceKey 实例的归属键（见文件头）。
    /// @return 它归在哪个组；没分组、或者指向一个**已经不存在的组**时返回空串。
    ///
    /// 指向不存在的组是"那个组被删了"的正常残留（删组会清成员，但用户手改文件、
    /// 或者两份文件不同步时会有），当未分组处理，不报错、也不在这一层清理 ——
    /// 读路径不该有副作用，清理交给下一次写。
    QString groupIdOf(const QString &instanceKey) const;

    /// `pinnedGroupId()` 的实现：**只对一份组清单负责**，不读盘。
    ///
    /// 抽出来是因为它有**两位读者**，而两处必须看到同一个答案：读侧是 pinnedGroupId()
    /// （那颗上箭头把实例送去哪一组），写侧是 writeThrough() 里「置顶前的归属」那道自
    /// 清理（判"这一条此刻在不在置顶组里"）。两处各抄一遍那三条出口的话，某天有人只改了
    /// 一处（比如又加一条退回的路），表现就是"记录清掉的那一档和箭头送去的那一档不是同一
    /// 个组"—— 于是取消置顶会把实例送进一个它从没待过的组，而中途每一步都"看起来对"。
    /// @param groups 一份组清单。**不要求先归一化**（多个 pinned 时取第一个，和读侧一样）。
    static QString pinnedGroupIdOf(const QList<Group> &groups);

    /// **置顶组**是哪一个（= 实例行行尾那颗上箭头把实例送进去的那一组）。三条出口：
    /// - 清单里有 `pinned == true` 的组 ⇒ 返回那个组的 id；
    /// - 一个都没有 ⇒ **退回 id 为 `default-pinned` 的那个组**（前提是它在清单里）。
    /// 这是给**老文件的迁移路**：`pinned` 这一格可以缺，而那个名字叫「置顶」的默认组
    /// 一直摆在那儿 —— 老文件读上来，置顶组默认就是他手上那个「置顶」组，
    /// 用不着自己去勾一遍；
    /// - 都没有（用户把「置顶」组删了、也没勾过别的组）⇒ 空串。调用方拿到空串就该
    /// 什么都不做（那颗上箭头没有去处）。
    ///
    /// NOTE: **读的时候不写盘**。上面第二条退回就是这么实现的 —— 不靠"顺手把用户的文件
    /// 改写成 `pinned: true`"来迁移。这份文件是用户可能拿记事本打开看的东西（里面
    /// 是他自己起的组名），他只是开了一次启动器、什么都没点，内容就变了，是这一层
    /// 最不该做的事；写盘一律只在用户真的按了「确定」之后发生（见 replaceGroups()）。
    /// NOTE: 它就是 `pinnedGroupIdOf(groups())`，一行 —— 那三条出口的实现只有一处。
    QString pinnedGroupId() const;

    /// 这个实例此刻**在不在置顶组里**（= 它在树上的主行画在置顶组底下、同时老家那一组里
    /// 还会多出一条同名的）。
    ///
    /// NOTE: 判据就是"它的归属此刻指着置顶组"，和 pinInstance() 写进去的那件事一模一样；
    /// 置顶组不存在时恒为 false。**不是** `pinOriginOf()` 那一格有没有值 —— 老家是
    /// "置顶前待在哪"，只有正在置顶的那一条才有意义（见文件头那段）。
    bool isPinned(const QString &instanceKey) const;

    /// 「老家」那一格读出来是什么。**三种形态**写在文件头那一段里；这里是它们在调用方
    /// 眼里的样子（`unpinInstance()` 的四种落点正好是这三种加上"组被删了"）。
    ///
    /// NOTE: 三种必须分得开，问的就是"那一条**同名的**该摆进哪一组"。合成"回一个空串"
    /// 是不行的：`None` 和 `Ungrouped` 在界面上都落在「未分组」底下，但 `Auto` 要
    /// 按版本类型重新算一遍 —— 而"版本类型"是显示层的知识，数据层不知道。
    enum class PinOrigin {
        None,      ///< 压根没有这一条记录 ⇒ 老家是**未分组**（用户自己塞进置顶组的）。
        Auto,      ///< 记的是 null ⇒ 置顶前**没表过态** ⇒ 由调用方按版本类型自动归类。
        Group,     ///< 记着一个组 id（`groupIdOut` 里）。组可能已经被删了 —— 见下。
    };

    /// 「老家」那一格的读口。
    ///
    /// @param groupIdOut 只有返回 `Group` 时才写它：组 id、或者 `ungroupedMarker()` 那个
    /// 保留值（= 置顶前明确待在未分组）。**返回 `Group` 不代表那一组还在** ——
    /// 删组只清 members、不清这一格（它靠写盘时那道自清理），所以调用方要自己
    /// 判一下组在不在，不在就按 `None` 处理（和 unpinInstance() 逐条同款）。
    /// `unpinInstance()` 之所以能在这里少判一次，是因为它紧接着就要写盘、那一次
    /// 写盘本身就会把这条悬空记录清掉。
    PinOrigin pinOriginOf(const QString &instanceKey, QString *groupIdOut = nullptr) const;

    /// 整个组清单换成这一份（新建 / 重命名 / 删除都由它表达）。
    ///
    /// NOTE: 是**全量替换**而不是三个细粒度操作。唯一写它的地方是分组对话框，那是个
    /// 对整张组清单的模态编辑器 —— 细粒度操作会让 MainWindow 拿着编辑前后的
    /// 两份清单自己 diff 一遍，那份 diff 逻辑里"删组要不要清成员"这类判断
    /// 必然要和这里抄第二遍。全量替换把规范化收在一处。
    /// NOTE: 指向被删掉的组的成员条目会**一起清掉**（那个归属已经没有意义了），
    /// 而**实例本身一个字节都不动** —— 删组从来不删实例。
    /// @param errorOut 失败原因（给用户看的一句话）。
    bool replaceGroups(const QList<Group> &groups, QString *errorOut = nullptr);

    /// 把某一组的「展开还是收着」（Group::expanded）改掉并落盘。
    ///
    /// NOTE: 【为什么它**不发** groupsChanged】
    /// 那个信号的意思是"组清单变了，界面该重灌"（加组、删组、改名、换顺序、换归属）。
    /// 而这里改的是**界面刚刚自己摆好的那一个状态**（用户点的那一下就是这个新状态），
    /// 重灌一遍只会把整棵树重建一次：选择、滚动位置、正在展开的另一条都跟着抖一下，
    /// 换来的东西是零。剩下的一处读者（重灌树时读它摆展开状态）本来就会在这次之后
    /// 的任意一次重灌里读到新值。
    /// NOTE: 状态本来就是那个值时**不写盘**（双击那两发里第二发会走到这儿），和 rekey()
    /// 那几条空操作同一条规矩。
    /// @param groupId 组 id（空串按调用方的 bug 拒掉）。
    /// @param expanded 想要的状态。
    /// @param errorOut 失败原因（给用户看的一句话）。
    bool setGroupExpanded(const QString &groupId, bool expanded, QString *errorOut = nullptr);

    /// 把某一组设成**置顶组**（或者取消它）。`pinned == true` 时别的组这一位**一律清成
    /// false** —— 置顶组只能有一个，这是这件事的全部语义（见 Group::pinned 那段）。
    ///
    /// NOTE: 【为什么它也**不发** groupsChanged】和 setGroupExpanded() 逐条同款（完整理由
    /// 看那一段）：这一格读出来的时候用（那颗上箭头点下去的时候问一句"送去哪一组"），
    /// 谁都不在重灌树的时候读它 ⇒ 为它重建一次整棵树换来的东西是零，代价却是选择、
    /// 滚动位置和别的组的展开状态一起抖一下。真要有人开始按这个信号画什么（比如组行
    /// 上那颗钉子），把下面那个 notify 参数改成缺省就行 —— 改一处。
    /// NOTE: 值本来就是这个值时**不写盘**（和 setGroupExpanded() / rekey() 那几条空操作
    /// 同一条规矩）。
    /// @param groupId 组 id（空串按调用方的 bug 拒掉）。
    /// @param pinned 想要的状态。
    /// @param errorOut 失败原因（给用户看的一句话）。
    /// @return 找不到那个组（比如刚被删了）时返回 false。
    bool setGroupPinned(const QString &groupId, bool pinned, QString *errorOut = nullptr);

    /// 把某个实例归到某个组。`groupId` 传空串 = 取消分组。
    ///
    /// NOTE: 空串进去**不是"把这一条删掉"**，而是写成一个 `ungroupedMarker()`（= 用户明确
    /// 选了「未分组」）。两件事在界面上都画在「未分组」底下，在文件里必须分得开 ——
    /// 见 ungroupedMarker() 那段。读回来（groupIdOf）仍然是空串，调用方看不出来。
    /// @param instanceKey 实例的归属键（见文件头）。
    /// @return groupId 非空但磁盘上没这个组时返回 false。
    bool assign(const QString &instanceKey, const QString &groupId, QString *errorOut = nullptr);

    /// **置顶**：把这个实例归进置顶组，同时记下它**置顶之前**待在哪一组（见文件头那段）。
    ///
    /// NOTE: 这两件事（记 + 挪）**必须在同一次写盘里**完成，所以它没有走 assign()：分两步
    /// 写的话，中间那一份文件是自相矛盾的，而断电/崩溃正好卡在中间时留下的那种状态，
    /// 取消置顶给出的答案就变成"落未分组"了 —— 一次静默的、只在特定时刻发生的行为差异。
    /// NOTE: 本来就在置顶组里、或者这一份 .minecraft 里没有置顶组时，**一个字节都不写**
    /// 且返回 true（不是失败：这件事此刻没有去处，和 setGroupExpanded() 那几条空操作
    /// 同一条规矩）。前一种情况还**不会盖掉已有的那条记录** —— 那记的是上一次置顶
    /// 之前它在哪，比这一刻这一格有用得多。
    /// @param instanceKey 实例的归属键（见文件头）。
    /// @param errorOut 失败原因（给用户看的一句话）。
    bool pinInstance(const QString &instanceKey, QString *errorOut = nullptr);

    /// **取消置顶**：把这个实例送回它**置顶之前**待的那一组（pinOrigin 里那条记录），
    /// 并把记录用掉（删掉）。记录有三种形态，落点逐一写在文件头那一段里。
    ///
    /// NOTE: 没有记录时落**未分组**（写一条"明确选了未分组"的保留值）—— 那就是"用户自己
    /// 塞进置顶组的"（「移入分组」挑的、或者早先就在里面的老数据）。**不猜**它本来该归
    /// 哪一组：猜错的表现是"取消置顶之后它跳去了一个我没选过的组"，比"落在未分组里、
    /// 用户自己再挪一次"糟得多。
    /// @param instanceKey 实例的归属键（见文件头）。
    /// @param errorOut 失败原因（给用户看的一句话）。
    bool unpinInstance(const QString &instanceKey, QString *errorOut = nullptr);

    /// 改一个实例的**老家**（用户在概览那一栏按「分组…」选了一组）。
    ///
    /// NOTE: 【为什么不能直接走 assign()】这个实例**正在置顶组里**时，用户改的那一格说的是
    /// "老家换一组"，而 members 那一格此刻指着置顶组、而且必须继续指着它（那是在不在
    /// 置顶组里的判据）。走 assign() 就会把 members 挪走 ⇒ ①它当场不再算置顶；②
    /// writeThrough() 那道自清理不变量发现"这一条此刻不在置顶组里"，把老家那一格一起
    /// 丢掉 ⇒ 用户只是改了个分组，取消置顶却落进未分组。所以这一档只改老家那一格。
    /// NOTE: 没在置顶的实例走的就是 assign() 那一套（同一个写入路径、同一条清洗、同一次
    /// 写盘），"取消分组"（空串）也照 assign() 那条规矩写成 ungroupedMarker()。
    /// NOTE: 调用方（MainWindow::applyInstanceSettings）固定按"**先改老家、再摆置顶状态**"
    /// 这条顺序写。这一版两种顺序算出来的答案是同一个（老家和 members 是两个独立的
    /// 值），所以这条顺序**不是**正确性的前提 —— 钉死它只是为了让读代码的人不用先
    /// 在脑子里把四种组合各跑一遍才发现"哦它无所谓"。
    /// @param instanceKey 实例的归属键（见文件头）。
    /// @param groupId 想要的组；空串 = 取消分组。
    /// @param errorOut 失败原因（给用户看的一句话）。
    /// @return groupId 非空但磁盘上没这个组时返回 false。
    bool setInstanceHomeGroup(const QString &instanceKey, const QString &groupId,
                              QString *errorOut = nullptr);

    /// 实例改名的同时把它的归属搬运到新键上（**「老家」那一格一起搬** ——
    /// 不搬的话，一个正在置顶组里的实例改完名再取消置顶就落未分组了，而用户什么都没做错）。
    /// @param oldKey 改名前的归属键。@param newKey 改名后的。
    /// @return 老键本来就没有归属、也没有那条记录（或者两个键一样）时返回 true 且**不写盘**。
    ///
    /// NOTE: 目标键上已经有一个归属时会被覆盖。这不是丢数据 —— 两个键指向同一个实例
    /// （"同一个实例有两个键"正是改名造成的），那个被覆盖的值本来就是我方的。
    bool rekey(const QString &oldKey, const QString &newKey, QString *errorOut = nullptr);

    /// 一个新的分组 id。对话框新建组时用它。
    ///
    /// 用 UUID 而不是自增整数：成员表里的归属值是**跨会话**的，自增 id 在"删了一个组
    /// 再加一个"时会和文件里残留的归属撞上（撞上的表现是几个实例莫名其妙钻进新组），
    /// 而 UUID 不会。和 VersionManager 的实例 id 同一个理由、同一个形式。
    static QString newGroupId();

signals:
    /// 分组数据变了（组清单或归属）。界面据此重灌实例列表。
    /// NOTE: 写成功才发。读从来不发 —— 读不改变任何东西。
    void groupsChanged();

private:
    /// 目录换了（或者第一次用）就重读。const 是因为所有访问器都是 const 的，
    /// 而"按需重读"对调用方来说只是"这次读得慢一点"。
    void ensureLoaded() const;

    /// 把规范化之后的组清单 + 成员表 + 「置顶前的归属」写出去。几条写路径共用，免得
    /// "哪些成员/哪些记录该留"这套判断抄三遍。
    /// @param rawMembers 成员表（进参按不可信数据清洗）。
    /// @param rawPinOrigin 「置顶前的归属」那一格（同上，且**连"谁该留着"一起清洗**：
    /// 只留"这一条此刻确实待在置顶组里"的记录 —— 完整理由见文件头那段 ★）。
    /// @param notify 写成功之后发不发 groupsChanged()。
    ///
    /// NOTE: 只有 setGroupExpanded() 和 setGroupPinned() 传 false —— 那两格（展开/收着、
    /// 置顶组是哪一个）的读者都不是"重灌树的那一下"（前者由界面自己刚摆好，后者是
    /// 那颗上箭头点下去的时候才问一句），为它们重建一次整棵树只会把选择、滚动位置、
    /// 别的组的展开状态一起抖一下（完整理由见 setGroupExpanded() 那段 NOTE）。别的
    /// 写路径动的都是组清单/归属，界面非重灌不可，一律发。
    bool writeThrough(const QList<Group> &groups, const QJsonObject &rawMembers,
                      const QJsonObject &rawPinOrigin, QString *errorOut, bool notify = true);

    /// 不动「置顶前的归属」的那些写路径（组清单 / 展开 / 改名 / 移入分组 / 种子 / 恢复默认）
    /// 走这一个：把盘上那一份原样带过去，由上面那道自清理决定谁该留下。
    bool writeThrough(const QList<Group> &groups, const QJsonObject &rawMembers,
                      QString *errorOut, bool notify = true);

    /// 上次读的是哪一份 .minecraft 下的文件。空串 = 还没读过。
    mutable QString m_loadedFor;
    /// 文件里除我们认识的键之外的**原样保留**（这是给以后的版本留的余量：更新版本的
    /// 启动器往里写的新字段，被这一版启动器碰一次就不该消失）。
    mutable QJsonObject m_root;
    /// 非空 = 这个文件读不懂（不是合法 JSON / 版本号不认识 / 打不开），值是给用户看的
    /// 那句话。此时**拒绝写** —— 往一份读不懂的内容上合并等于把用户的东西丢掉，
    /// 和 VersionManager::updateVersionMeta() 对 wtfml.meta 的处理是同一条规矩。
    mutable QString m_unreadableReason;
};
