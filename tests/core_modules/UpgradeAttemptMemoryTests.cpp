/**
 * @file UpgradeAttemptMemoryTests.cpp
 * @brief 升级失败结论的记忆（#469）：按指纹记住、同一指纹只留最新、限量、读不懂不覆盖。
 */
#include "Support.hpp"

#include "operations/UpgradeAttemptMemory.hpp"

int runUpgradeAttemptMemoryTests(const QString &sandbox) {
    using UpgradeAttemptMemory::Entry;

    const QString root = sandbox + QStringLiteral("/attempt-memory");
    QDir().mkpath(root);
    check(!QFile::exists(UpgradeAttemptMemory::path(root)), "UAM1 还没有记录时文件不存在");

    QString problem;
    Entry missing;
    check(!UpgradeAttemptMemory::find(root, QStringLiteral("nope"), &missing, &problem) && problem.isEmpty(),
          "UAM1 没有记录时查不到，且不报错");

    Entry first;
    first.fingerprint = QStringLiteral("fp-1");
    first.instanceId = QStringLiteral("src");
    first.game = QStringLiteral("1.21.4");
    first.loader = QStringLiteral("fabric");
    first.loaderVersion = QStringLiteral("0.16.0");
    first.problem = QStringLiteral("必要前置「X」未解决");
    first.reportId = QStringLiteral("11111111-2222-3333-4444-555555555555");
    first.at = QStringLiteral("2026-12-23T10:40:00Z");
    check(UpgradeAttemptMemory::remember(root, first, &problem), "UAM2 失败结论写得进去", problem);
    check(problem.isEmpty(), "UAM2 写成功时没有多余的一句话");

    Entry found;
    check(UpgradeAttemptMemory::find(root, first.fingerprint, &found, &problem)
              && found.problem == first.problem && found.reportId == first.reportId
              && found.instanceId == first.instanceId && found.game == first.game,
          "UAM2 同一指纹查回同一条原因与报告编号", found.reportId);

    // 同一指纹只留最新的一条：它是「上一次」的结论。
    Entry second = first;
    second.problem = QStringLiteral("这次换了原因");
    second.reportId = QStringLiteral("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee");
    check(UpgradeAttemptMemory::remember(root, second, &problem), "UAM3 同一指纹再记一次", problem);
    const QList<Entry> entries = UpgradeAttemptMemory::read(root, &problem);
    check(entries.size() == 1 && entries.first().problem == second.problem
              && entries.first().reportId == second.reportId,
          "UAM3 同一指纹只留最新的一条", QString::number(entries.size()));

    // 限量：超过 kMaxEntries 之后最老的被丢掉。
    for (int i = 0; i < UpgradeAttemptMemory::kMaxEntries + 3; ++i) {
        Entry extra = first;
        extra.fingerprint = QStringLiteral("fp-extra-%1").arg(i);
        check(UpgradeAttemptMemory::remember(root, extra, &problem), "UAM4 追加一条");
    }
    const QList<Entry> capped = UpgradeAttemptMemory::read(root);
    check(capped.size() == UpgradeAttemptMemory::kMaxEntries,
          "UAM4 记录按条数封顶", QString::number(capped.size()));

    // 成功之后清掉这一份方案的结论；别的指纹原样留着。
    const QString newest = QStringLiteral("fp-extra-%1").arg(UpgradeAttemptMemory::kMaxEntries + 2);
    check(UpgradeAttemptMemory::forget(root, newest, &problem), "UAM5 清掉一条", problem);
    check(!UpgradeAttemptMemory::find(root, newest, &found, &problem),
          "UAM5 清掉之后查不到");
    check(UpgradeAttemptMemory::find(root, QStringLiteral("fp-extra-5"), &found, &problem),
          "UAM5 别的指纹不受影响");
    check(UpgradeAttemptMemory::forget(root, QStringLiteral("never-existed"), &problem),
          "UAM5 盘上没有这一条时也算成功");

    // 盘上那份读不懂：拒绝写，不拿空数组把它顶掉。
    const QString broken = sandbox + QStringLiteral("/attempt-memory-broken");
    QDir().mkpath(broken);
    writeFileAt(UpgradeAttemptMemory::path(broken), QByteArray("{ not json"));
    Entry rejected = first;
    check(!UpgradeAttemptMemory::remember(broken, rejected, &problem) && !problem.isEmpty(),
          "UAM6 读不懂时拒绝写并说明原因", problem);
    QFile raw(UpgradeAttemptMemory::path(broken));
    check(raw.open(QIODevice::ReadOnly) && raw.readAll() == QByteArray("{ not json"),
          "UAM6 盘上那份没有被顶掉");

    // 空指纹不记：没有「同一方案」可言。
    Entry blank;
    check(!UpgradeAttemptMemory::remember(root, blank, &problem), "UAM7 空指纹不记");
    return 0;
}
