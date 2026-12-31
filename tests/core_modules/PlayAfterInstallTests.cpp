/**
 * @file PlayAfterInstallTests.cpp
 * @brief 方案 §8：`play.install` 装完就启动那条收尾（假任务账本 + 假启动回调）。
 *
 * 覆盖四格：成功 → 启动一次；失败 / 取消 → 不启动；同一任务重复终态只启动一次；
 * 两个任务交错各管各的。B7 加三格：安装进度与终态的信号、装完那一次启动的进度与结果、
 * 启动早退没建任务时按失败收尾。HUD 修复单 B 再加五格：被盯实例的判据、结果回到对话、
 * 没登录不启动 + 登录后只启动一次、内存（单 A 改成按整合包要求值设这个实例）、失败原因原样带出。
 * 第二轮 HUD 修复再加两格：步骤有小字时 HUD 显示小字（R8）、收尾之后同一个实例再启动
 * 不再写回原来那条会话（#4）。
 */

#include "Support.hpp"

#include "controllers/PlayAfterInstall.hpp"
#include "tasks/TaskManager.hpp"

#include <QTemporaryDir>
#include <QVariant>

namespace {

struct Rig {
    QTemporaryDir dir;
    Tasks::TaskManager tasks;
    PlayAfterInstall afterInstall;
    QStringList launched;

    Rig() {
        tasks.setHistoryPath(dir.filePath(QStringLiteral("wtfml.tasks")));
        afterInstall.setTaskManager(&tasks);
        afterInstall.setLaunchCallback([this](const QString &instanceName) {
            launched.append(instanceName);
        });
    }

    Tasks::TaskId installTask(const QString &name) {
        return tasks.begin(Tasks::TaskKind::Install, QStringLiteral("安装 %1").arg(name), name);
    }
};

/// 记下每个信号收到的参数（core 测试不链 Qt Test，不用 QSignalSpy）。
struct Spies {
    QList<QVariantList> progress, cancelled, failed, launchProgress, launchResult;
    QList<QVariantList> needsLogin, notes, memory;

    explicit Spies(PlayAfterInstall &a) {
        QObject::connect(&a, &PlayAfterInstall::installProgress, &a,
                         [this](const QString &n, const QString &s, int p, bool w) { progress.append({n, s, p, w}); });
        QObject::connect(&a, &PlayAfterInstall::installCancelled, &a,
                         [this](const QString &n) { cancelled.append({n}); });
        QObject::connect(&a, &PlayAfterInstall::installFailed, &a,
                         [this](const QString &n, const QString &r) { failed.append({n, r}); });
        QObject::connect(&a, &PlayAfterInstall::launchProgress, &a,
                         [this](const QString &n, const QString &s, int p) { launchProgress.append({n, s, p}); });
        QObject::connect(&a, &PlayAfterInstall::launchResult, &a,
                         [this](const QString &n, bool ok, const QString &r) { launchResult.append({n, ok, r}); });
        QObject::connect(&a, &PlayAfterInstall::launchNeedsLogin, &a,
                         [this](const QString &n) { needsLogin.append({n}); });
        QObject::connect(&a, &PlayAfterInstall::conversationNote, &a,
                         [this](const QString &s, const QString &t) { notes.append({s, t}); });
        QObject::connect(&a, &PlayAfterInstall::memoryNotice, &a,
                         [this](const QString &n, const QString &t) { memory.append({n, t}); });
    }
};

}  // namespace

void runPlayAfterInstallTests() {
    section("PA1. 装成功 → 启动一次；没结束之前不启动");
    {
        Rig rig;
        const Tasks::TaskId task = rig.installTask(QStringLiteral("装完就启动"));
        rig.afterInstall.watch(task, QStringLiteral("装完就启动"));
        check(rig.afterInstall.watching(task) && rig.afterInstall.pendingCount() == 1,
              "PA1 记下这一条");
        check(rig.launched.isEmpty(), "PA1 任务还没结束，不启动");
        check(rig.tasks.succeed(task), "PA1 任务收尾为成功");
        check(rig.launched == QStringList{QStringLiteral("装完就启动")},
              "PA1 成功 → 启动那个实例（名字原样交回）", rig.launched.join(QLatin1Char(',')));
        check(rig.afterInstall.pendingCount() == 0, "PA1 收尾后这条记录摘掉了");
    }

    section("PA2. 失败与取消都不启动");
    {
        Rig rig;
        const Tasks::TaskId failed = rig.installTask(QStringLiteral("失败的"));
        const Tasks::TaskId cancelled = rig.installTask(QStringLiteral("取消的"));
        rig.afterInstall.watch(failed, QStringLiteral("失败的"));
        rig.afterInstall.watch(cancelled, QStringLiteral("取消的"));
        check(rig.tasks.fail(failed, QStringLiteral("磁盘满了")), "PA2 一个失败");
        check(rig.tasks.cancel(cancelled), "PA2 一个在任务中心被取消");
        check(rig.launched.isEmpty(), "PA2 失败与取消都不启动",
              rig.launched.join(QLatin1Char(',')));
        check(rig.afterInstall.pendingCount() == 0, "PA2 两条记录都收掉了");
    }

    section("PA3. 同一任务重复终态只启动一次");
    {
        Rig rig;
        const Tasks::TaskId task = rig.installTask(QStringLiteral("重复"));
        rig.afterInstall.watch(task, QStringLiteral("重复"));
        rig.tasks.succeed(task);
        // 重复的那一发（换会话、重复回调之类）：账本本身只发一次，这一条是兜底。
        rig.afterInstall.onTaskFinished(task, true);
        rig.afterInstall.onTaskFinished(task, false);
        check(rig.launched.size() == 1, "PA3 只启动一次", QString::number(rig.launched.size()));
        check(rig.launched.constFirst() == QStringLiteral("重复"), "PA3 启动的还是那一个");
    }

    section("PA4. 两个任务交错，各管各的");
    {
        Rig rig;
        const Tasks::TaskId first = rig.installTask(QStringLiteral("先装的"));
        const Tasks::TaskId second = rig.installTask(QStringLiteral("后装的"));
        rig.afterInstall.watch(first, QStringLiteral("先装的"));
        rig.afterInstall.watch(second, QStringLiteral("后装的"));
        check(rig.tasks.succeed(second), "PA4 后装的那个先结束");
        check(rig.launched == QStringList{QStringLiteral("后装的")},
              "PA4 只启动它自己", rig.launched.join(QLatin1Char(',')));
        check(rig.afterInstall.watching(first), "PA4 另一个还在等");
        check(rig.tasks.fail(first, QStringLiteral("校验失败")), "PA4 先装的那个失败");
        check(rig.launched == QStringList{QStringLiteral("后装的")},
              "PA4 失败的那个不启动、也不影响已经启动的那一个",
              rig.launched.join(QLatin1Char(',')));
        check(rig.afterInstall.pendingCount() == 0, "PA4 两条都收完了");
    }

    section("PA5. 安装进度、取消、失败都发给 HUD");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        auto &progress = spy.progress;
        auto &cancelled = spy.cancelled;
        auto &failed = spy.failed;
        const Tasks::TaskId queued = rig.tasks.begin(
            Tasks::TaskKind::Install, QStringLiteral("安装 排队的"), QStringLiteral("排队的"),
            {Tasks::TaskStep{QStringLiteral("下载文件"), Tasks::TaskStepState::Pending, QString()}}, {}, true);
        rig.afterInstall.watch(queued, QStringLiteral("排队的"));
        rig.tasks.setDetail(queued, QStringLiteral("等前一项"));
        check(!progress.isEmpty() && progress.constLast().at(3).toBool(), "PA5 还在排队：waiting 为真");
        rig.tasks.startQueued(queued);
        rig.tasks.setStepState(queued, 0, Tasks::TaskStepState::Running);
        rig.tasks.setProgress(queued, 42, 100);
        const QList<QVariant> last = progress.isEmpty() ? QList<QVariant>() : progress.constLast();
        check(last.size() == 4 && last.at(0).toString() == QStringLiteral("排队的") &&
                  last.at(1).toString() == QStringLiteral("下载文件") && last.at(2).toInt() == 42 &&
                  !last.at(3).toBool(),
              "PA5 开跑之后：实例名、当前步骤原文、百分比", last.isEmpty() ? QString() : last.at(1).toString());
        check(rig.tasks.cancel(queued) && cancelled.size() == 1 && failed.isEmpty() &&
                  cancelled.constFirst().at(0).toString() == QStringLiteral("排队的"),
              "PA5 任务中心取消 → installCancelled，不算失败");

        const Tasks::TaskId broken = rig.installTask(QStringLiteral("坏的"));
        rig.afterInstall.watch(broken, QStringLiteral("坏的"));
        check(rig.tasks.fail(broken, QStringLiteral("磁盘满了")) && failed.size() == 1 &&
                  failed.constFirst().at(1).toString() == QStringLiteral("磁盘满了"),
              "PA5 失败 → installFailed，带任务的失败原因");

        const int before = progress.size();
        const Tasks::TaskId other = rig.installTask(QStringLiteral("别人的"));
        rig.tasks.setProgress(other, 1, 2);
        check(progress.size() == before, "PA5 没盯着的任务不发进度");
    }

    section("PA6. 装完那一次启动：进度跟着新建的 Launch 任务，成功 / 失败都有结果");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        auto &launchProgress = spy.launchProgress;
        auto &launchResult = spy.launchResult;
        // 装之前就有一项别的实例的启动在跑：不认领。
        const Tasks::TaskId unrelated = rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 别的"),
                                                        QStringLiteral("别的"));
        const Tasks::TaskId install = rig.installTask(QStringLiteral("新实例"));
        rig.afterInstall.watch(install, QStringLiteral("新实例"));
        rig.tasks.succeed(install);
        check(launchProgress.size() == 1 && launchProgress.constFirst().at(0).toString() == QStringLiteral("新实例") &&
                  launchProgress.constFirst().at(2).toInt() == -1,
              "PA6 装成功那一刻：先报「启动 新实例」（不确定进度）");
        rig.tasks.setProgress(unrelated, 1, 2);
        check(launchProgress.size() == 1 && !rig.afterInstall.ownsLaunchTask(unrelated), "PA6 别的实例的启动不认领");
        const Tasks::TaskId launch = rig.tasks.begin(
            Tasks::TaskKind::Launch, QStringLiteral("启动 新实例"), QStringLiteral("新实例"),
            {Tasks::TaskStep{QStringLiteral("校验登录状态"), Tasks::TaskStepState::Running, QString()},
             Tasks::TaskStep{QStringLiteral("检查启动文件"), Tasks::TaskStepState::Pending, QString()}});
        check(rig.afterInstall.ownsLaunchTask(launch) && launchProgress.size() == 2 &&
                  launchProgress.constLast().at(1).toString() == QStringLiteral("校验登录状态"),
              "PA6 新建的启动任务认领上，进度带步骤原文");
        rig.tasks.setStepState(launch, 0, Tasks::TaskStepState::Done);
        rig.tasks.setStepState(launch, 1, Tasks::TaskStepState::Running);
        check(launchProgress.constLast().at(1).toString() == QStringLiteral("检查启动文件") &&
                  launchProgress.constLast().at(2).toInt() == 50,
              "PA6 走到第二步：50%", QString::number(launchProgress.constLast().at(2).toInt()));
        rig.tasks.succeed(launch);
        check(launchResult.size() == 1 && launchResult.constFirst().at(1).toBool(), "PA6 启动任务成功 → 起来了");
        rig.afterInstall.launchReturned(QStringLiteral("新实例"));
        check(launchResult.size() == 1, "PA6 认领过的那一次，回调返回时不再补一发");

        const Tasks::TaskId install2 = rig.installTask(QStringLiteral("起不来"));
        rig.afterInstall.watch(install2, QStringLiteral("起不来"));
        rig.tasks.succeed(install2);
        const Tasks::TaskId launch2 =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 起不来"), QStringLiteral("起不来"));
        rig.tasks.fail(launch2, QStringLiteral("找不到 Java"));
        check(launchResult.size() == 2 && !launchResult.constLast().at(1).toBool() &&
                  launchResult.constLast().at(2).toString() == QStringLiteral("找不到 Java"),
              "PA6 启动任务失败 → 结果为失败，带原因");
    }

    section("PA7. 启动早退一个任务都没建：按失败收尾");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        auto &launchResult = spy.launchResult;
        const Tasks::TaskId install = rig.installTask(QStringLiteral("早退"));
        rig.afterInstall.watch(install, QStringLiteral("早退"));
        rig.tasks.succeed(install);
        rig.afterInstall.launchReturned(QStringLiteral("早退"));
        check(launchResult.size() == 1 && !launchResult.constFirst().at(1).toBool() &&
                  !launchResult.constFirst().at(2).toString().isEmpty(),
              "PA7 回调返回时还没认领到启动任务 → 失败，带兜底原因");
        rig.afterInstall.launchReturned(QStringLiteral("早退"));
        check(launchResult.size() == 1, "PA7 只收一次尾");
    }

    section("PA8. watchingInstance：完成弹窗据此让位（#1）");
    {
        Rig rig;
        const QString name = QStringLiteral("盯着的");
        check(!rig.afterInstall.watchingInstance(name), "PA8 还没登记：不算盯着");
        const Tasks::TaskId task = rig.installTask(name);
        rig.afterInstall.watch(task, name);
        check(rig.afterInstall.watchingInstance(name) && !rig.afterInstall.watchingInstance(QStringLiteral("别人的")),
              "PA8 登记之后：这个实例算盯着，别的实例不算");
        // 装完那一刻仍在盯 —— 收尾弹窗和被盯的安装走的是同一条终态信号，先后次序不定，
        // 这一格短暂留着才能保证完成弹窗确实让开。
        rig.tasks.succeed(task);
        check(rig.afterInstall.watchingInstance(name), "PA8 装完、启动那一段还没收尾时仍算盯着");
        // 启动收尾（认领过的任务结束 / 回调早退）之后摘掉。
        rig.afterInstall.launchReturned(name);
        check(!rig.afterInstall.watchingInstance(name), "PA8 启动收尾之后不算盯着了");

        const Tasks::TaskId broken = rig.installTask(QStringLiteral("装失败的"));
        rig.afterInstall.watch(broken, QStringLiteral("装失败的"));
        rig.tasks.fail(broken, QStringLiteral("磁盘满了"));
        // 失败那一格同样要留到本轮走完：`DownloadCompletionController` 的「导入失败」和任务的
        // 终态是同一轮到的，谁先谁后不定 —— 让位靠的就是这一小段窗口。
        check(rig.afterInstall.watchingInstance(QStringLiteral("装失败的")),
              "PA8 装失败那一刻仍算盯着（本轮的失败提示据此让位）");
        QCoreApplication::processEvents();  // 排到下一轮的那一发把名字摘掉
        check(!rig.afterInstall.watchingInstance(QStringLiteral("装失败的")),
              "PA8 本轮走完就不算了，之后的手工导入照旧弹提示");
    }

    section("PA9. 启动失败只发一次结果，原因原样（#1）");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        auto &launchResult = spy.launchResult;
        const Tasks::TaskId install = rig.installTask(QStringLiteral("起不来"));
        rig.afterInstall.watch(install, QStringLiteral("起不来"));
        rig.tasks.succeed(install);
        const Tasks::TaskId launch =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 起不来"), QStringLiteral("起不来"));
        rig.tasks.fail(launch, QStringLiteral("找不到可用的 Java 21"));
        rig.afterInstall.onTaskFinished(launch, false);  // 重复终态：兜底不重复报
        check(launchResult.size() == 1 && !launchResult.constFirst().at(1).toBool() &&
                  launchResult.constFirst().at(2).toString() == QStringLiteral("找不到可用的 Java 21"),
              "PA9 启动失败：只发一次 launchResult，原因原样",
              QString::number(launchResult.size()) + QLatin1Char('|') +
                  (launchResult.isEmpty() ? QString() : launchResult.constFirst().at(2).toString()));
    }

    section("PA10. 没登录不启动，登录后只启动一次（#2）");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        bool accountReady = false;
        rig.afterInstall.setAccountReadyProbe([&accountReady] { return accountReady; });
        const QString name = QStringLiteral("ATM10");
        const Tasks::TaskId install = rig.installTask(name);
        rig.afterInstall.watch(install, name);
        rig.tasks.succeed(install);
        check(rig.launched.isEmpty() && spy.needsLogin.size() == 1 &&
                  spy.needsLogin.constFirst().at(0).toString() == name &&
                  rig.afterInstall.waitingForLogin() == name,
              "PA10 账号没就绪：不启动，发 launchNeedsLogin，记下待启动的实例");
        accountReady = true;
        rig.afterInstall.onAccountReady();
        check(rig.launched == QStringList{name} && rig.afterInstall.waitingForLogin().isEmpty(),
              "PA10 登录成功：启动那个实例，待启动记录清空", rig.launched.join(QLatin1Char(',')));
        rig.afterInstall.onAccountReady();
        check(rig.launched.size() == 1, "PA10 只触发一次", QString::number(rig.launched.size()));

        // 账号就绪时照旧直接启动，不发那一条。
        accountReady = true;
        const Tasks::TaskId second = rig.installTask(QStringLiteral("直接启动"));
        rig.afterInstall.watch(second, QStringLiteral("直接启动"));
        rig.tasks.succeed(second);
        check(spy.needsLogin.size() == 1 && rig.launched.size() == 2,
              "PA10 账号就绪：不发 launchNeedsLogin，直接启动", QString::number(spy.needsLogin.size()));
    }

    section("PA11. 装完时内存不够只在对话里提醒，不改任何设置（#2）");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        const auto installAndSucceed = [&rig](const QString &name) {
            const Tasks::TaskId task = rig.installTask(name);
            rig.afterInstall.watch(task, name);
            rig.tasks.succeed(task);
        };
        const auto lastNote = [&spy] {
            return spy.notes.isEmpty() ? QString() : spy.notes.constLast().at(1).toString();
        };
        // 这一发启动走主页选中的实例，内存跟设置页走：写实例覆盖对这次启动不生效，所以只提醒。
        const auto settingsNote = [](int requiredGb, int effectiveGb) {
            return QCoreApplication::translate(
                       "PlayAfterInstall",
                       "整合包需要 %1 GB 内存，设置页当前最多分配 %2 GB，启动时可能卡顿。")
                .arg(requiredGb)
                .arg(effectiveGb);
        };

        // ① 手动档、包里最低 6000、清单建议 8196、生效 4096、本机可用 9200（上限 7360）：放得下。
        PlayAfterInstall::MemoryFacts facts;
        facts.recommendedMb = 8196;
        facts.minimumMb = 6000;
        facts.effectiveMb = 4096;
        facts.autoMemory = false;
        facts.availableMb = 9200;
        rig.afterInstall.setMemoryProbe([&facts](const QString &) { return facts; });
        installAndSucceed(QStringLiteral("内存紧的"));
        check(spy.notes.size() == 1 && lastNote() == settingsNote(6, 4),
              "★ PA11 放得下：只提醒设置页当前分配 4 GB，说的是 6 GB（不是建议值的 8 GB）",
              lastNote());
        check(spy.memory.size() == 1 && spy.memory.constFirst().at(1).toString() == lastNote(),
              "PA11 memoryNotice 照发同一句（HUD 那头已不接，测试和别的宿主还用）");

        // ② 本机可用 4000（上限 3200）放不下 6000：只说本机可用内存不足。
        PlayAfterInstall::MemoryFacts tight = facts;
        tight.availableMb = 4000;
        rig.afterInstall.setMemoryProbe([&tight](const QString &) { return tight; });
        installAndSucceed(QStringLiteral("本机不够"));
        check(spy.notes.size() == 2 &&
                  lastNote() == QCoreApplication::translate(
                                    "PlayAfterInstall",
                                    "整合包需要 %1 GB 内存，本机当前可用内存不足，启动时可能卡顿。")
                                    .arg(6),
              "PA11 放不下：只说「本机当前可用内存不足」那一句", lastNote());

        // ③ 问不到可用内存（-1）：没数就不猜，照旧提醒本机可用内存不足。
        PlayAfterInstall::MemoryFacts unknown = facts;
        unknown.availableMb = -1;
        rig.afterInstall.setMemoryProbe([&unknown](const QString &) { return unknown; });
        installAndSucceed(QStringLiteral("容量未知"));
        check(spy.notes.size() == 3 &&
                  lastNote().contains(QStringLiteral("本机当前可用内存不足")),
              "PA11 问不到可用内存：照旧提醒一句", lastNote());

        // ④ 自动档：值由我们现算，不说话。
        PlayAfterInstall::MemoryFacts autoTier = facts;
        autoTier.autoMemory = true;
        rig.afterInstall.setMemoryProbe([&autoTier](const QString &) { return autoTier; });
        installAndSucceed(QStringLiteral("自动档"));
        check(spy.notes.size() == 3, "PA11 自动档：不说", QString::number(spy.notes.size()));

        // ⑤ 生效值已经够了：什么都不做。
        PlayAfterInstall::MemoryFacts enough = facts;
        enough.effectiveMb = 6000;
        rig.afterInstall.setMemoryProbe([&enough](const QString &) { return enough; });
        installAndSucceed(QStringLiteral("够用"));
        check(spy.notes.size() == 3, "PA11 生效值够了：不说", QString::number(spy.notes.size()));

        // ⑥ 包里没写最低值、也没写建议值：不说。
        PlayAfterInstall::MemoryFacts none;
        none.effectiveMb = 4096;
        none.autoMemory = false;
        none.availableMb = 16000;
        rig.afterInstall.setMemoryProbe([&none](const QString &) { return none; });
        installAndSucceed(QStringLiteral("没写要求"));
        check(spy.notes.size() == 3, "PA11 没有要求值：不说", QString::number(spy.notes.size()));

        // ⑦ 只有清单的建议值（没有 Memory Settings 的 minimumClient）：按建议值提醒。
        PlayAfterInstall::MemoryFacts onlyRecommended;
        onlyRecommended.recommendedMb = 8196;
        onlyRecommended.effectiveMb = 4096;
        onlyRecommended.autoMemory = false;
        onlyRecommended.availableMb = 16000;
        rig.afterInstall.setMemoryProbe(
            [&onlyRecommended](const QString &) { return onlyRecommended; });
        installAndSucceed(QStringLiteral("只有建议值"));
        check(spy.notes.size() == 4 && lastNote() == settingsNote(8, 4),
              "PA11 只有 recommendedRam：按 8 GB 提醒", lastNote());

        // ⑧ 没接 setMemoryProbe 的宿主：一个字都不说。
        PlayAfterInstall orphanInstall;
        orphanInstall.setTaskManager(&rig.tasks);
        int orphanNotes = 0;
        QObject::connect(&orphanInstall, &PlayAfterInstall::conversationNote,
                         [&orphanNotes](const QString &, const QString &) { ++orphanNotes; });
        const Tasks::TaskId orphan = rig.installTask(QStringLiteral("没接线"));
        orphanInstall.watch(orphan, QStringLiteral("没接线"));
        rig.tasks.succeed(orphan);
        check(orphanNotes == 0, "PA11 没接 probe：什么都不说", QString::number(orphanNotes));
    }

    section("PA12. 结果回到对话（#1）：四种终态各一句，失败原因原样");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        rig.afterInstall.setSessionProbe([] { return QStringLiteral("session-1"); });
        const QString name = QStringLiteral("ATM10");
        const auto noteText = [&spy](int index) {
            return index < spy.notes.size() ? spy.notes.at(index).at(1).toString() : QString();
        };

        const Tasks::TaskId failed = rig.installTask(name);
        rig.afterInstall.watch(failed, name);
        rig.tasks.fail(failed, QStringLiteral("Java 21 下载失败：连接中断"));
        check(spy.notes.size() == 1 && spy.notes.constFirst().at(0).toString() == QStringLiteral("session-1") &&
                  noteText(0) == QStringLiteral("ATM10 安装失败：Java 21 下载失败：连接中断"),
              "PA12 安装失败：写进那条会话，原因原样带回（单 C 的 Java 下载失败也在内）", noteText(0));

        const Tasks::TaskId cancelled = rig.installTask(QStringLiteral("ATM10"));
        rig.afterInstall.watch(cancelled, QStringLiteral("ATM10"));
        rig.tasks.cancel(cancelled);
        check(spy.notes.size() == 2 && noteText(1) == QStringLiteral("ATM10 的安装已取消。"),
              "PA12 安装取消", noteText(1));

        bool accountReady = true;
        rig.afterInstall.setAccountReadyProbe([&accountReady] { return accountReady; });
        const Tasks::TaskId ok = rig.installTask(name);
        rig.afterInstall.watch(ok, name);
        rig.tasks.succeed(ok);
        const Tasks::TaskId launch =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 ATM10"), name);
        rig.tasks.succeed(launch);
        check(spy.notes.size() == 3 && noteText(2) == QStringLiteral("ATM10 已启动。"),
              "PA12 启动成功", noteText(2));

        const Tasks::TaskId ok2 = rig.installTask(name);
        rig.afterInstall.watch(ok2, name);
        rig.tasks.succeed(ok2);
        const Tasks::TaskId launch2 =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 ATM10"), name);
        rig.tasks.fail(launch2, QStringLiteral("内存不足，无法创建 Java 虚拟机"));
        check(spy.notes.size() == 4 &&
                  noteText(3) == QStringLiteral("ATM10 已装好，但没有启动：内存不足，无法创建 Java 虚拟机"),
              "PA12 启动失败：原因原样", noteText(3));

        // 没登录那一档也有一句（登录之后才启动，对话框里要看得到这句话）。
        accountReady = false;
        const Tasks::TaskId waiting = rig.installTask(name);
        rig.afterInstall.watch(waiting, name);
        rig.tasks.succeed(waiting);
        check(spy.notes.size() == 5 && noteText(4) == QStringLiteral("ATM10 已装好，登录后自动启动。"),
              "PA12 装好但没登录", noteText(4));
    }

    section("PA13. 步骤有小字时 HUD 显示小字（R8）：Java 下载那句带百分比");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        const QString name = QStringLiteral("All the Mods 10");
        const Tasks::TaskId task = rig.tasks.begin(
            Tasks::TaskKind::Install, QStringLiteral("安装 All the Mods 10"), name,
            {Tasks::TaskStep{QStringLiteral("解析清单与检查环境"), Tasks::TaskStepState::Running, QString()},
             Tasks::TaskStep{QStringLiteral("下载文件"), Tasks::TaskStepState::Pending, QString()}});
        rig.afterInstall.watch(task, name);
        const auto stepText = [&spy] {
            return spy.progress.isEmpty() ? QString() : spy.progress.constLast().at(1).toString();
        };
        const auto stepPercent = [&spy] {
            return spy.progress.isEmpty() ? -2 : spy.progress.constLast().at(2).toInt();
        };
        rig.tasks.setProgress(task, 10, 100);
        check(stepText() == QStringLiteral("解析清单与检查环境") && stepPercent() == 10,
              "PA13 步骤没有小字：照旧是步骤名和任务百分比", stepText());

        // 下载那句写在当前步骤的小字里（`TaskStep::note`，`ImportController` 一直往里写）：
        // HUD 读的就是这一行，不下沉到小字的话 Java 下载那三分钟一直是「解析清单与检查环境」。
        rig.tasks.setStepState(task, 0, Tasks::TaskStepState::Running,
                               QStringLiteral("正在下载 Java 21… 45%"));
        check(stepText() == QStringLiteral("正在下载 Java 21… 45%") && stepPercent() == -1,
              "PA13 有小字：HUD 写小字，百分比留给字里（进度条转圈，不另画一个数）",
              stepText() + QLatin1Char('|') + QString::number(stepPercent()));

        // 下载完了、小字清掉：回到步骤名。
        rig.tasks.setStepState(task, 0, Tasks::TaskStepState::Running, QString());
        check(stepText() == QStringLiteral("解析清单与检查环境") && stepPercent() == 10,
              "PA13 小字清掉之后回到步骤名", stepText());

        // 认的是**当前跑着**那一步的小字，不是死认第一步。
        rig.tasks.setStepState(task, 0, Tasks::TaskStepState::Done);
        rig.tasks.setStepState(task, 1, Tasks::TaskStepState::Running,
                               QStringLiteral("正在下载 Java 21… 80%"));
        check(stepText() == QStringLiteral("正在下载 Java 21… 80%") && stepPercent() == -1,
              "PA13 换一步跑：看那一步的小字", stepText());
    }

    section("PA14. 收尾之后同一个实例再启动，结果不再写进原来那条会话（#4）");
    {
        Rig rig;
        Spies spy(rig.afterInstall);
        QString session = QStringLiteral("s1");
        rig.afterInstall.setSessionProbe([&session] { return session; });
        const QString name = QStringLiteral("ATM10");
        const Tasks::TaskId install = rig.installTask(name);
        rig.afterInstall.watch(install, name);
        rig.tasks.succeed(install);
        const Tasks::TaskId firstLaunch =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 ATM10"), name);
        rig.tasks.succeed(firstLaunch);
        check(spy.notes.size() == 1 && spy.notes.constFirst().at(0).toString() == QStringLiteral("s1") &&
                  spy.notes.constFirst().at(1).toString() == QStringLiteral("ATM10 已启动。"),
              "PA14 装完自动启动那一次：结果写回发起安装的那条会话",
              spy.notes.isEmpty() ? QString() : spy.notes.constFirst().at(1).toString());
        check(rig.afterInstall.sessionOf(name).isEmpty(),
              "PA14 收尾之后「实例 → 会话」这一条摘掉了");

        // 第二个会话「再开一次刚才那个」走 `play.launch`：宿主启动前 `expectLaunch()`，
        // 那条路不登记会话。收尾时没清的话，这里查到的还是第一次安装登记的 s1。
        session = QStringLiteral("s2");
        rig.afterInstall.expectLaunch(name);
        const Tasks::TaskId secondLaunch =
            rig.tasks.begin(Tasks::TaskKind::Launch, QStringLiteral("启动 ATM10"), name);
        rig.tasks.succeed(secondLaunch);
        check(spy.launchResult.size() == 2 && spy.launchResult.constLast().at(1).toBool(),
              "PA14 第二次启动的结果照发（HUD 那一行还在）");
        bool wroteToOldSession = false;
        for (int i = 1; i < spy.notes.size(); ++i) {
            if (spy.notes.at(i).at(0).toString() == QStringLiteral("s1")) wroteToOldSession = true;
        }
        check(!wroteToOldSession, "PA14 第二句没落进第一次那条会话",
              spy.notes.size() > 1 ? spy.notes.constLast().at(0).toString() : QString());
        // 本地那句带着空会话号：`AgentController::notePlayOutcome()` 遇到空会话直接返回，
        // 这句话由模型在本会话里自己说，不会重复。
        check(spy.notes.size() == 2 && spy.notes.constLast().at(0).toString().isEmpty(),
              "PA14 本地那句的会话号为空（交给调用方丢弃）",
              QString::number(spy.notes.size()) + QLatin1Char('|') +
                  (spy.notes.isEmpty() ? QString() : spy.notes.constLast().at(0).toString()));
    }
}
