#include "Support.hpp"
#include <QCryptographicHash>

void runUpdateRollbackTests() {
    section("ZU. 更新中心：更新前的轻量回滚点");

    const QString originalDir = AppPaths::minecraftDir();
    QTemporaryDir temp;
    check(temp.isValid(), "ZU0 临时数据根目录建出来了");
    if (!temp.isValid()) {
        return;
    }
    AppPaths::setMinecraftDir(temp.path());

    const QString instanceId = QStringLiteral("1.20.1-forge-47.2.0");
    // 实例 id 里带 `/`（`isKnownGameVersion()` 那一档放行的名字）：这一层得把它换成
    // 合法的一段，否则这一份回滚点会落到别的目录里去。
    const QString slashyId = QStringLiteral("20w14∞/test");
    const QString instanceDir = temp.path() + QStringLiteral("/versions/") + instanceId;
    const QString modsDir = instanceDir + QStringLiteral("/mods");
    QDir().mkpath(modsDir);
    QDir().mkpath(instanceDir + QStringLiteral("/shaderpacks"));

    const auto writeAt = [](const QString &path, const QByteArray &bytes) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile file(path);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            file.write(bytes);
        }
    };
    const auto readAt = [](const QString &path) {
        QByteArray bytes;
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            bytes = file.readAll();
        }
        return bytes;
    };

    const QString jei = modsDir + QStringLiteral("/jei.jar");
    const QString shader = instanceDir + QStringLiteral("/shaderpacks/光影.zip");
    writeAt(jei, QByteArrayLiteral("JEI-1.0-OLD"));
    writeAt(shader, QByteArrayLiteral("SHADER-OLD"));

    // ---------- ZU1. 抄一份 ----------
    const QStringList relative{
        QStringLiteral("mods/jei.jar"),
        QStringLiteral("shaderpacks/光影.zip"),
        QStringLiteral("mods/新加的.jar"),  // 更新新添的那个：当时**不在**
    };
    QString problem;
    const auto digest = [](const QByteArray &body) {
        return QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha1).toHex());
    };
    const UpdateRollback::Snapshot snapshot = UpdateRollback::create(
        instanceDir, instanceId, relative, &problem, false, {}, {{relative.last(), digest("BRAND-NEW")}});
    check(snapshot.isValid(), "ZU1 回滚点摆成了", problem);
    check(snapshot.fileCount() == 2, "★ ZU1 清单里「当时在」的是 2 个（第三个当时不在）",
          QString::number(snapshot.fileCount()));
    check(snapshot.addedCount() == 1,
          "★★ ZU1 当时**不在**的那一个也进了清单（撤销时要把更新新添的那份删掉）",
          QString::number(snapshot.addedCount()));
    check(snapshot.totalBytes() == 11 + 10,
          "ZU1 大小是**数出来的**（JEI-1.0-OLD 11 + SHADER-OLD 10）",
          QString::number(snapshot.totalBytes()));
    // 落点：`<数据目录>/cache/update-rollback/<实例id>/`，原件摆在 `files/` 底下、相对路径
    // 原样保留（"这份回滚点是哪个文件的"一眼看得出）。
    check(snapshot.dir == UpdateRollback::snapshotDir(instanceId) &&
              snapshot.dir.startsWith(temp.path() + QStringLiteral("/cache/update-rollback/")),
          "ZU1 落在 `<数据目录>/cache/update-rollback/<实例id>/`", snapshot.dir);
    check(QFileInfo::exists(snapshot.dir + QStringLiteral("/files/mods/jei.jar")) &&
              QFileInfo::exists(snapshot.dir + QStringLiteral("/files/shaderpacks/光影.zip")),
          "★ ZU1 原件照着**相对路径**摆在 `files/` 底下（还原不用另记一张映射表）");
    check(QFileInfo::exists(snapshot.dir + QStringLiteral("/") + UpdateRollback::manifestName()),
          "ZU1 那张清单也在（没有它这一份回滚点用不了）");

    // ---------- ZU2. 上手改文件，再退回去 ----------
    writeAt(jei, QByteArrayLiteral("JEI-2.0-NEW"));
    writeAt(shader, QByteArrayLiteral("SHADER-NEW"));
    writeAt(modsDir + QStringLiteral("/新加的.jar"), QByteArrayLiteral("BRAND-NEW"));
    {
        auto unknown = snapshot;
        if (unknown.isValid()) unknown.entries.last().afterSha1.clear();
        const auto blocked = UpdateRollback::restore(unknown, instanceDir);
        check(!blocked.ok() && blocked.restored == 0 && readAt(jei) == "JEI-2.0-NEW" &&
                  readAt(modsDir + QStringLiteral("/新加的.jar")) == "BRAND-NEW",
              "ZU2 新增文件缺少摘要时整批不动，保留同名文件");
        auto wrong = snapshot;
        if (wrong.isValid()) wrong.entries.last().afterSha1 = digest("user-file");
        check(!UpdateRollback::restore(wrong, instanceDir).ok() &&
                  readAt(modsDir + QStringLiteral("/新加的.jar")) == "BRAND-NEW",
              "ZU2 新增文件仅有 afterSha1 时也要核实内容");
        const UpdateRollback::RestoreResult result =
            UpdateRollback::restore(snapshot, instanceDir);
        check(result.ok() && result.restored == 2 && result.removed == 1,
              "★ ZU2 退回去：换回来 2 个、删掉 1 个（更新新添的那一份）",
              QStringLiteral("restored=%1 removed=%2 failed=%3")
                  .arg(result.restored)
                  .arg(result.removed)
                  .arg(result.failed));
        check(readAt(jei) == QByteArrayLiteral("JEI-1.0-OLD"),
              "★★ ZU2 退回来的是**内容**（不只是「文件在那儿」）", QString::fromUtf8(readAt(jei)));
        check(readAt(shader) == QByteArrayLiteral("SHADER-OLD"),
              "ZU2 那个中文路径的文件也退回来了");
        check(!QFileInfo::exists(modsDir + QStringLiteral("/新加的.jar")),
              "★★ ZU2 更新新添的那一个**消失**了（「这个文件原来不在」也是一件事）");
    }

    {
        writeAt(jei, QByteArrayLiteral("live-contents"));
        writeAt(snapshot.dir + QStringLiteral("/files/mods/jei.jar"), QByteArrayLiteral("JEI-1.0-BAD"));
        const auto damaged = UpdateRollback::restore(snapshot, instanceDir);
        check(damaged.failed == 1 && readAt(jei) == QByteArrayLiteral("live-contents"),
              "ZU2 同尺寸的回滚副本损坏时保留现有模组");
        const QString other = temp.filePath(QStringLiteral("versions/another"));
        QDir().mkpath(other);
        check(!UpdateRollback::restore(snapshot, other).ok() &&
                  !QFileInfo::exists(other + QStringLiteral("/shaderpacks/光影.zip")),
              "ZU2 禁止将回滚点恢复到其它实例");
        writeAt(jei, QByteArrayLiteral("JEI-1.0-OLD"));
    }

    // ---------- ZU3. 只留最新那一份 ----------
    //
    // 再摆一份（这一次少了 JEI）：上一趟那份要**整个**没掉 —— 留着的话，撤销按钮说的
    // 和用户手上那份东西就对不上了。
    {
        const UpdateRollback::Snapshot second = UpdateRollback::create(
            instanceDir, instanceId, QStringList{QStringLiteral("shaderpacks/光影.zip")});
        check(second.isValid() && second.entries.size() == 1,
              "ZU3 第二份回滚点摆成了（只记了 1 条）");
        const UpdateRollback::Snapshot back = UpdateRollback::read(instanceId);
        check(back.isValid() && back.entries.size() == 1,
              "★★ ZU3 盘上**只剩最新那一份**（上一趟那份整个删掉了）",
              QString::number(back.entries.size()));
        check(!QFileInfo::exists(back.dir + QStringLiteral("/files/mods/jei.jar")),
              "ZU3 上一趟那份的原件跟着没了");
    }

    {
        const QString dir = UpdateRollback::snapshotDir(instanceId);
        check(QDir().rename(dir, dir + QStringLiteral(".previous")),
              "ZU3 interrupted preparation retains prior snapshot");
        check(UpdateRollback::read(instanceId).isValid(),
              "ZU3 orphaned previous snapshot remains readable before retry");
        QDir().mkpath(dir + QStringLiteral("/files"));
        writeAt(dir + QStringLiteral("/files/incomplete"), QByteArrayLiteral("partial"));
        const auto retry = UpdateRollback::create(instanceDir, instanceId,
            QStringList{QStringLiteral("shaderpacks/光影.zip")}, nullptr, true);
        check(retry.isValid() && UpdateRollback::discard(instanceId)
                  && UpdateRollback::read(instanceId).isValid(),
              "ZU3 rejected retry after interrupted copy preserves last good rollback");
    }

    // ---------- ZU4. 读 / 撤干净 / 无法读取清单 ----------
    {
        bool ok = false;
        const UpdateRollback::Snapshot read = UpdateRollback::read(instanceId, &ok);
        check(ok && read.isValid() && read.instanceId == instanceId,
              "ZU4 读得动那一份，而且说得清它是哪个实例的", read.instanceId);
        check(read.createdAt.isValid(), "ZU4 时间戳也回来了（界面那句话说「什么时候留的」）");

        auto incomplete = UpdateRollback::manifestToJson(read);
        incomplete.replace("\"existed\"", "\"missing\"");
        bool incompleteOk = false;
        UpdateRollback::manifestFromJson(incomplete, &incompleteOk);
        check(!incompleteOk, "ZU4 清单缺少文件原始状态时禁止误判为新增文件");
        auto swapped = read;
        swapped.instanceId = QStringLiteral("another");
        writeAt(read.dir + QLatin1Char('/') + UpdateRollback::manifestName(),
                UpdateRollback::manifestToJson(swapped));
        check(!UpdateRollback::read(instanceId).isValid(), "ZU4 清单实例与所在目录不符时拒绝还原");
        check(UpdateRollback::discard(instanceId), "ZU4 撤掉了");
        check(!QDir(UpdateRollback::snapshotDir(instanceId)).exists(),
              "★ ZU4 整个目录都没了（不是只删清单）");
        bool noneOk = false;
        UpdateRollback::read(instanceId, &noneOk);
        check(!noneOk, "★★ ZU4 撤完之后读不到「能用的那一份」（那正是「撤销」那颗按钮藏起来的判据）");
        check(UpdateRollback::discard(instanceId),
              "ZU4 本来就没有再撤一次也不算错（幂等）");

        // 无法读取清单 = 这一份回滚点用不了：**数据不全的东西不能拿去还原**。
        const QString dir = UpdateRollback::snapshotDir(instanceId);
        QDir().mkpath(dir + QStringLiteral("/files/mods"));
        writeAt(dir + QStringLiteral("/files/mods/jei.jar"), QByteArrayLiteral("JEI-1.0-OLD"));
        writeAt(dir + QStringLiteral("/") + UpdateRollback::manifestName(),
                 QByteArrayLiteral("{ 这不是 json"));
        QDir().mkpath(instanceDir + QStringLiteral("/mods"));
        writeAt(jei, QByteArrayLiteral("JEI-2.0-NEW"));
        bool brokenOk = false;
        QString brokenProblem;
        const UpdateRollback::Snapshot broken =
            UpdateRollback::read(instanceId, &brokenOk, &brokenProblem);
        check(!brokenOk && !broken.isValid() && !brokenProblem.isEmpty(),
              "★★ ZU4 无法读取清单 ⇒ **不算「有一份」**（残缺的回滚点不能拿去还原）", brokenProblem);
        // 而且这时候**一个文件都不许动**：调用方拿到的 invalid 快照去做 restore 是没人拦的，
        // 所以这一条说的是"读侧不撒谎"。
        check(readAt(jei) == QByteArrayLiteral("JEI-2.0-NEW"),
              "ZU4 读那一趟本身一个字节都没碰");
        UpdateRollback::discard(instanceId);
    }

    // ---------- ZU6. 恢复时目标目录里还有一个打开的文件 ----------
    // Windows 上删除刚写完的半份目录后，句柄可能还没放干净；恢复要么重试成功，
    // 要么明确报错并保留 `.previous` 那份。两种结果都不能丢旧回滚点。
    {
        const QString dir = UpdateRollback::snapshotDir(instanceId);
        const QString previous = dir + QStringLiteral(".previous");
        QDir(dir).removeRecursively();
        writeAt(instanceDir + QStringLiteral("/mods/jei.jar"), QByteArrayLiteral("JEI-ZU6"));
        const auto base = UpdateRollback::create(instanceDir, instanceId,
                                                 QStringList{QStringLiteral("mods/jei.jar")});
        check(base.isValid(), "ZU6 前提：先摆一份可恢复的回滚点");
        if (base.isValid()) {
            check(QDir().rename(dir, previous), "ZU6 前提：把它移成中断留下的 .previous");
            QDir().mkpath(dir + QStringLiteral("/files"));
            const QString heldPath = dir + QStringLiteral("/files/incomplete");
            writeAt(heldPath, QByteArrayLiteral("partial"));
            QFile held(heldPath);
            const bool heldOpen = held.open(QIODevice::ReadOnly);
            QString problem;
            const auto retried = UpdateRollback::create(
                instanceDir, instanceId, QStringList{QStringLiteral("mods/jei.jar")}, &problem, true);
            check(retried.isValid() || (!problem.isEmpty() && QFileInfo::exists(previous)),
                  "★ ZU6 句柄占用时：恢复成功，或明确报错且 .previous 仍在",
                  problem);
            held.close();
            UpdateRollback::discard(instanceId);
            QDir(dir).removeRecursively();
            QDir(previous).removeRecursively();
            (void)heldOpen;
        }
    }

    // ---------- ZU5. 路径的合法性（我们自己算错的那些） ----------
    //
    // 清单里的路径是我们按目录走出来的；真出现一个不合法的，那是**上面那一层算错了**，
    // 当场拒绝比往实例目录外面写/删东西强。
    {
        QString badProblem;
        const UpdateRollback::Snapshot bad = UpdateRollback::create(
            instanceDir, instanceId,
            QStringList{QStringLiteral("../外面.jar"), QStringLiteral("mods/好的.jar")},
            &badProblem);
        check(!bad.isValid() && !badProblem.isEmpty(),
              "★★ ZU5 带 `..` 的路径 ⇒ **整份拒绝**（不就地跳过、也不往外面写）", badProblem);

        // 实例 id 里带 `/` 的那一档：目录名要换成合法的一段，但**账上记的还是原来的 id**。
        QString slashyProblem;
        const UpdateRollback::Snapshot slashy = UpdateRollback::create(
            instanceDir, slashyId, QStringList{QStringLiteral("mods/jei.jar")}, &slashyProblem);
        check(slashy.isValid(), "ZU5 实例 id 里带 `/` 也能摆一份", slashyProblem);
        check(slashy.instanceId == slashyId,
              "★ ZU5 账上记的还是**原来的 id**（改成合法的那一段只是目录名）", slashy.instanceId);
        check(slashy.dir.startsWith(temp.path() + QStringLiteral("/cache/update-rollback/")) &&
                  !slashy.dir.contains(QStringLiteral("20w14∞/test")),
              "★ ZU5 而目录名里那个 `/` 被换掉了（它得是个合法的一段）", slashy.dir);
        // 清洗是**多对一**的（`a/b` 和 `a\b` 都变成 `a-b`），所以末尾还挂了原来 id 的
        // 哈希：两个实例共用一份回滚点的后果是"还原的时候把 A 的旧文件写进 B 里"。
        check(UpdateRollback::snapshotDir(QStringLiteral("a/b")) !=
                  UpdateRollback::snapshotDir(QStringLiteral("a\\b")),
              "★★ ZU5 清洗之后**还是一一对应**（两个实例不许共用一份回滚点）");
        bool slashyOk = false;
        const UpdateRollback::Snapshot slashyBack = UpdateRollback::read(slashyId, &slashyOk);
        check(slashyOk && slashyBack.instanceId == slashyId,
              "★★ ZU5 按原来的 id 读得回来（存和读用的是同一个换算）");
        UpdateRollback::discard(slashyId);
    }

    {
        const QString added = QStringLiteral("mods/new-dependency.jar");
        const QString path = instanceDir + QLatin1Char('/') + added;
        const QString sha1 = QStringLiteral("a9993e364706816aba3e25717850c26c9cd0d89d");
        const auto before = UpdateRollback::create(instanceDir, instanceId, {added}, &problem, false,
                                                   {{added, sha1}});
        bool valid = false;
        const auto saved = UpdateRollback::read(instanceId, &valid);
        writeAt(path, QByteArrayLiteral("changed"));
        const auto protectedResult = UpdateRollback::restore(saved, instanceDir);
        check(before.isValid() && valid && protectedResult.failed == 1 &&
                  readAt(path) == QByteArrayLiteral("changed"), "ZU6 回滚时保留用户替换过的新增前置");
        writeAt(path, QByteArrayLiteral("abc"));
        const auto restored = UpdateRollback::restore(saved, instanceDir);
        check(restored.ok() && restored.removed == 1 && !QFileInfo::exists(path),
              "ZU6 仅移除与本次更新摘要相符的新增前置");
    }
    {
        const auto id = QStringLiteral("publishing");
        const auto root = AppPaths::versionDir(id);
        const auto name = QStringLiteral("mods/one.jar");
        const auto added = QStringLiteral("mods/extra.jar");
        const auto live = QDir(root).filePath(name);
        const auto extra = QDir(root).filePath(added);
        writeAt(live, "old");
        QTemporaryDir stage(QDir(root).filePath(QStringLiteral(".wtfml-mod-update-XXXXXX")));
        check(stage.isValid(), "ZU6 建立本批更新的暂存目录");
        if (stage.isValid()) {
            const auto before = UpdateRollback::create(root, id, {name, added}, &problem, true,
                {{added, digest("extra")}}, {{name, digest("new")}}, 123, QDir(stage.path()).dirName());
            const auto saved = UpdateRollback::read(id);
            const auto original = stage.filePath(QStringLiteral("0.original"));
            const auto update = stage.filePath(QStringLiteral("one.jar"));
            writeAt(extra, "extra");
            check(before.isValid() && saved.isValid() && QFile::rename(live, original),
                  "ZU6 原件刚移出时保留可读的还原点", problem);
            check(!UpdateRollback::restore(saved, root).ok() && !QFileInfo::exists(live) && readAt(extra) == "extra",
                  "ZU6 单凭目标缺失和旧文件无法证明发布中断");
            writeAt(update, "new");
            auto stale = saved;
            stale.stagingName.clear();
            check(!UpdateRollback::restore(stale, root).ok() && !QFileInfo::exists(live),
                  "ZU6 未登记此暂存目录时不能猜测归属");
            writeAt(original, "bad");
            check(!UpdateRollback::restore(saved, root).ok() && !QFileInfo::exists(live) && readAt(extra) == "extra",
                  "ZU6 原件已被修改时不得恢复或清除新增前置");
            writeAt(original, "old");
            const auto disabled = live + QStringLiteral(".disabled");
            writeAt(disabled, "manual");
            check(!UpdateRollback::restore(saved, root).ok() && !QFileInfo::exists(live) &&
                      readAt(disabled) == "manual" && readAt(extra) == "extra",
                  "ZU6 手动禁用后即使留有暂存文件也不重新启用");
            check(QFile::rename(disabled, disabled + QStringLiteral(".saved")), "ZU6 保留手动禁用文件供检查");
            const auto restored = UpdateRollback::restore(saved, root);
            check(restored.ok() && restored.restored == 1 && restored.removed == 1 &&
                      readAt(live) == "old" && !QFileInfo::exists(extra) && UpdateRollback::consume(saved),
                  "ZU6 发布中断后确认本批原件和新版摘要，恢复原件后撤销新增前置");
        }
    }
    {
        const auto id = QStringLiteral("rolling");
        const auto root = AppPaths::versionDir(id);
        const auto name = QStringLiteral("mods/demo.jar");
        const auto file = QDir(root).filePath(name);
        const auto body = [](int i) { return QByteArray("version-") + QByteArray::number(i); };
        const auto prepare = [&](int i) {
            const auto hash = QString::fromLatin1(QCryptographicHash::hash(body(i), QCryptographicHash::Sha1).toHex());
            return UpdateRollback::create(root, id, {name}, &problem, true, {}, {{name, hash}}, i);
        };
        writeAt(file, body(0));
        bool rotated = true;
        for (int i = 1; i <= 22; ++i) {
            if (!prepare(i).isValid()) { rotated = false; break; }
            writeAt(file, body(i));
            if (!UpdateRollback::commit(id)) { rotated = false; break; }
        }
        const auto points = UpdateRollback::history(id);
        check(rotated && points.size() == 20 && points.front().taskId == 22 && points.back().taskId == 3,
              "ZU7 连续更新只保留最近 20 次，与时钟精度无关", problem);
        check(prepare(23).isValid() && UpdateRollback::discard(id) &&
              UpdateRollback::history(id).size() == 20 && UpdateRollback::read(id).taskId == 22,
              "ZU7 未发布的新批次不淘汰旧还原点");
        writeAt(file, QByteArray("manual"));
        check(!UpdateRollback::restore(UpdateRollback::read(id), root).ok() && readAt(file) == "manual",
              "ZU7 手动替换的版本不能被较早还原点覆盖");
        writeAt(file, body(22));
        bool unwound = true;
        for (int i = 22; i >= 3; --i) {
            const auto point = UpdateRollback::read(id);
            if (!UpdateRollback::restore(point, root).ok() || !UpdateRollback::consume(point) ||
                readAt(file) != body(i - 1) || UpdateRollback::consume(point)) { unwound = false; break; }
        }
        check(unwound && UpdateRollback::history(id).isEmpty(), "ZU7 逐批撤销，已消费的旧清单不能再弹出下一份");
        // 只改变夹具清单中的计费大小，不在测试机上写出几百 MB 的文件。
        auto large = prepare(24);
        if (large.isValid()) {
            large.entries.first().size = UpdateRollback::kMaxBytes;
            writeAt(large.dir + QLatin1Char('/') + UpdateRollback::manifestName(),
                    UpdateRollback::manifestToJson(large));
        }
        check(large.isValid() && UpdateRollback::commit(id) && prepare(25).isValid() &&
              UpdateRollback::commit(id) && UpdateRollback::history(id).size() == 1,
              "ZU8 字节预算先于数量生效");
        writeAt(file, body(25));
        const auto last = prepare(26);
        writeAt(file, body(26));
        const bool moved = UpdateRollback::commit(id);
        const auto pair = UpdateRollback::history(id);
        if (pair.size() == 2)
            writeAt(pair.back().dir + QLatin1Char('/') + UpdateRollback::manifestName(), "invalid");
        check(moved && pair.size() == 2 && UpdateRollback::history(id).size() == 1 &&
              UpdateRollback::restore(last, root).ok() && UpdateRollback::consume(last) &&
              UpdateRollback::history(id).isEmpty() && readAt(file) == body(25),
              "ZU8 较旧清单损坏时不跳代，不影响最新还原点的撤销和消费");
        const auto other = QStringLiteral("mods/other.jar");
        const auto add = QStringLiteral("mods/extra.jar");
        writeAt(QDir(root).filePath(other), "old");
        const auto multi = UpdateRollback::create(root, id, {name, add, other}, &problem, true,
                                                  {{add, digest("needed")}});
        if (multi.isValid()) {
            writeAt(file, body(27));
            writeAt(QDir(root).filePath(add), "needed");
            writeAt(multi.dir + QStringLiteral("/files/") + other, "bad");
        }
        check(multi.isValid() && !UpdateRollback::restore(multi, root).ok() &&
                  readAt(file) == body(27) && readAt(QDir(root).filePath(add)) == "needed",
              "ZU8 最后一份副本损坏时首份不覆盖，新增前置也保留");
    }
    {
        const auto oldId = QStringLiteral("owner-a");
        const auto newId = QStringLiteral("owner-renamed");
        const auto oldDir = AppPaths::versionDir(oldId);
        const auto newDir = AppPaths::versionDir(newId);
        const auto mainFile = QStringLiteral("mods/main.jar");
        const auto added = QStringLiteral("mods/dep.jar");
        const QString first = QStringLiteral("704d4260-f8ba-46ab-bdd7-4ee79a24a652");
        writeAt(AppPaths::versionMetaPath(oldId), R"({"instanceId":"704d4260-f8ba-46ab-bdd7-4ee79a24a652"})");
        writeAt(QDir(oldDir).filePath(mainFile), "old");
        const auto point = UpdateRollback::create(oldDir, oldId, {mainFile, added}, &problem, true,
            {{added, digest("dependency")}}, {{mainFile, digest("new")}}, 91, {}, first);
        writeAt(QDir(oldDir).filePath(mainFile), "new");
        writeAt(QDir(oldDir).filePath(added), "dependency");
        check(point.isValid() && UpdateRollback::commit(oldId) && QDir().rename(oldDir, newDir),
              "ZU8 稳定标识随实例改名", problem);
        writeAt(AppPaths::versionMetaPath(oldId), readAt(AppPaths::versionMetaPath(newId)));
        writeAt(QDir(oldDir).filePath(mainFile), "new");
        check(!UpdateRollback::read(newId).isValid() &&
              !UpdateRollback::create(newDir, newId, {mainFile}, &problem, true).isValid() &&
              QFileInfo::exists(QDir(point.dir).filePath(UpdateRollback::manifestName())),
              "ZU8 旧目录仍持同一个标识时，手工复制的目录不能接管或覆盖旧还原点");
        writeAt(AppPaths::versionMetaPath(oldId), R"({"instanceId":"704d4260-f8ba-46ab-bdd7-4ee79a24a653"})");
        writeAt(QDir(oldDir).filePath(mainFile), "new");
        writeAt(QDir(oldDir).filePath(added), "dependency");
        check(!UpdateRollback::read(oldId).isValid() && !UpdateRollback::restore(point, oldDir).ok() &&
              !UpdateRollback::consume(point) && readAt(QDir(oldDir).filePath(mainFile)) == "new" &&
              readAt(QDir(oldDir).filePath(added)) == "dependency",
              "ZU8 新建同名实例即使文件完全相同也不能认领或消费旧还原点");
        check(!UpdateRollback::create(oldDir, oldId, {mainFile}, &problem, true, {}, {}, 92, {}, first).isValid(),
              "ZU8 预览时的实例已被同名新实例取代时停止创建");
        const auto renamed = UpdateRollback::read(newId);
        check(renamed.isValid() && renamed.dir == point.dir && renamed.instanceId == newId &&
              UpdateRollback::restore(renamed, newDir).ok() && UpdateRollback::consume(renamed) &&
              readAt(QDir(newDir).filePath(mainFile)) == "old" && !QFileInfo::exists(QDir(newDir).filePath(added)),
              "ZU8 被改名的原实例仍可撤销，撤销范围只覆盖原实例");
    }
    {
        // 旧版主清单已写好，但清理 .previous 前进程退出。两份均不带 previous。
        const auto id = QStringLiteral("legacy-double");
        const auto root = AppPaths::versionDir(id);
        const auto name = QStringLiteral("mods/demo.jar");
        const auto live = QDir(root).filePath(name);
        const auto latest = UpdateRollback::snapshotDir(id);
        const auto previous = latest + QStringLiteral(".previous");
        const auto manifest = QDir(latest).filePath(UpdateRollback::manifestName());
        const auto retained = QDir(previous).filePath(UpdateRollback::manifestName());
        const auto copy = QStringLiteral("/files/") + name;
        writeAt(live, "C");
        const auto legacyDate = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
        const auto legacy = [&](const QString &instance, const QByteArray &data) {
            const QJsonObject entry{{QStringLiteral("path"), name}, {QStringLiteral("existed"), true},
                                    {QStringLiteral("size"), int(data.size())}, {QStringLiteral("sha1"), digest(data)}};
            return QJsonDocument(QJsonObject{
                {QStringLiteral("format"), UpdateRollback::formatTag()}, {QStringLiteral("version"), 1},
                {QStringLiteral("instance"), instance}, {QStringLiteral("createdAt"), legacyDate},
                {QStringLiteral("entries"), QJsonArray{entry}}}).toJson();
        };
        const auto createNext = [&] { return UpdateRollback::create(root, id, {name}, &problem, true); };
        writeAt(latest + copy, "B");
        writeAt(previous + copy, "A");
        writeAt(manifest, legacy(id, "B"));
        writeAt(retained, legacy(QStringLiteral("another"), "A"));
        check(!createNext().isValid() && readAt(manifest) == legacy(id, "B") && readAt(previous + copy) == "A",
              "ZU8 旧版双清单归属不一致时不改写或移动");
        writeAt(retained, legacy(id, "A"));
        writeAt(previous + copy, "X");
        check(!createNext().isValid() && readAt(manifest) == legacy(id, "B") && readAt(previous + copy) == "X",
              "ZU8 旧版双清单中较旧原件同尺寸损坏时不接续");
        writeAt(previous + copy, "A");
        writeAt(latest + copy, "X");
        check(!createNext().isValid() && readAt(manifest) == legacy(id, "B") && readAt(retained) == legacy(id, "A"),
              "ZU8 旧版双清单的最新原件也要核对摘要");
        writeAt(latest + copy, "B");
        auto broken = QJsonDocument::fromJson(legacy(id, "B")).object();
        broken.insert(QStringLiteral("previous"), QStringLiteral("../broken"));
        writeAt(manifest, QJsonDocument(broken).toJson());
        check(!createNext().isValid() && readAt(manifest) == QJsonDocument(broken).toJson() && readAt(live) == "C",
              "ZU8 不把格式错误的关联当成旧版清单");
        writeAt(manifest, legacy(id, "B"));
        const bool migrated = createNext().isValid() && UpdateRollback::commit(id);
        const auto points = UpdateRollback::history(id);
        check(migrated && points.size() == 3 && !points.at(1).previousKey.isEmpty(),
              "ZU8 旧版双清单接续后可再次更新，保留两份旧还原点", problem);
        writeAt(live, "D");
        bool unwound = migrated;
        for (const auto *expected : {"C", "B", "A"}) {
            const auto current = UpdateRollback::read(id);
            if (!unwound || !UpdateRollback::restore(current, root).ok() || !UpdateRollback::consume(current) ||
                readAt(live) != expected) { unwound = false; break; }
        }
        check(unwound && UpdateRollback::history(id).isEmpty(), "ZU8 接续的两份旧还原点按原先顺序逐批撤销");
    }
    {
        const auto hasOriginal = [](int i) { return i == 0 || i == 2; };
        QList<int> attempted;
        const auto recover = [&](int blocked) {
            attempted.clear();
            return UpdateRollback::unwindStaged(4, hasOriginal, [&](int index) {
                attempted.append(index);
                return index != blocked;
            });
        };
        check(!recover(2) && attempted == QList<int>{2, 0},
              "ZU8 自动恢复遇到主件占用仍尝试其他主件，保留全部新增前置");
        check(recover(-1) && attempted == QList<int>{2, 0, 3, 1},
              "ZU8 自动恢复所有主件成功后才逆序撤回已发布的新增前置");
    }
    AppPaths::setMinecraftDir(originalDir);
    check(AppPaths::minecraftDir() == originalDir, "ZU9 数据根目录换回来了");
}

