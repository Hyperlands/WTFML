/**
 * @file LauncherUpdateTests.cpp
 * @brief 启动器自动更新（#159）：清单、验签、补丁、下载回退、替换、换回。
 *
 * 只写临时目录；密钥现生成；服务器是本进程里的回环 HTTP。
 * 拿真补丁核对：设 WTFML_UPDATE_TEST_OLD_EXE、WTFML_UPDATE_TEST_PATCH、WTFML_UPDATE_TEST_NEW_EXE 三个路径再跑。
 */
#include "Support.hpp"

#include "update/LauncherUpdater.hpp"
#include "update/UpdatePatch.hpp"

#include <QRandomGenerator>
#include <QtEndian>

#ifdef Q_OS_WIN
#include <windows.h>
#include <bcrypt.h>
#include <compressapi.h>
#endif

using namespace Update;

namespace {

#ifdef Q_OS_WIN
QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
#endif

void put(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) throw std::runtime_error("write fixture");
}

QString sha(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QByteArray noise(int size) {
    QByteArray bytes(size, Qt::Uninitialized);
    for (auto &byte : bytes) byte = char(QRandomGenerator::global()->bounded(256));
    return bytes;
}

#ifdef Q_OS_WIN
/// 现生成的 P-256 密钥，只活在本进程里。
class TestKey {
public:
    TestKey() {
        BCryptOpenAlgorithmProvider(&m_algorithm, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0);
        BCryptGenerateKeyPair(m_algorithm, &m_key, 256, 0);
        BCryptFinalizeKeyPair(m_key, 0);
        QByteArray blob(256, '\0');
        ULONG size = 0;
        BCryptExportKey(m_key, nullptr, BCRYPT_ECCPUBLIC_BLOB, PUCHAR(blob.data()), ULONG(blob.size()), &size, 0);
        publicKey = blob.mid(sizeof(BCRYPT_ECCKEY_BLOB), 64);
    }
    ~TestKey() {
        BCryptDestroyKey(m_key);
        BCryptCloseAlgorithmProvider(m_algorithm, 0);
    }
    QByteArray sign(const QByteArray &data) const {
        QByteArray digest = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
        QByteArray signature(64, '\0');
        ULONG size = 0;
        BCryptSignHash(m_key, nullptr, PUCHAR(digest.data()), 32, PUCHAR(signature.data()), 64, &size, 0);
        return signature.toBase64() + '\n';
    }
    QByteArray publicKey;

private:
    BCRYPT_ALG_HANDLE m_algorithm = nullptr;
    BCRYPT_KEY_HANDLE m_key = nullptr;
};

QByteArray lzms(QByteArray data) {
    COMPRESSOR_HANDLE handle = nullptr;
    CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &handle);
    QByteArray output(data.size() + 65536, Qt::Uninitialized);
    SIZE_T size = 0;
    const bool ok = Compress(handle, data.data(), SIZE_T(data.size()), output.data(), SIZE_T(output.size()), &size);
    CloseCompressor(handle);
    return ok ? output.left(qsizetype(size)) : QByteArray();
}
#endif

struct Control {
    qint64 diff, extra, seek;
};

QByteArray payload(qint64 newSize, const QList<Control> &controls, const QByteArray &diff, const QByteArray &extra) {
    QByteArray out("WTFMPD01");
    const auto put64 = [&out](qint64 value) {
        char bytes[8];
        qToLittleEndian(value, bytes);
        out.append(bytes, 8);
    };
    for (const qint64 value : {newSize, qint64(controls.size()), qint64(diff.size()), qint64(extra.size())}) put64(value);
    for (const auto &control : controls) {
        put64(control.diff);
        put64(control.extra);
        put64(control.seek);
    }
    return out + diff + extra;
}

/// 两份等长开头逐字节相减，多出来的尾巴放进 extra。
QByteArray simplePayload(const QByteArray &before, const QByteArray &after) {
    const auto common = std::min(before.size(), after.size());
    QByteArray diff(common, Qt::Uninitialized);
    for (qsizetype i = 0; i < common; ++i) diff[i] = char(quint8(after[i]) - quint8(before[i]));
    return payload(after.size(), {{common, after.size() - common, 0}}, diff, after.mid(common));
}

QJsonObject manifestObject(const QString &version, const QByteArray &exe, const QByteArray &zip,
                           const QByteArray &patch = {}, const QByteArray &from = {}) {
    QJsonArray packages;
    if (!patch.isEmpty()) {
        packages.append(QJsonObject{{"kind", "patch"}, {"from", sha(from)}, {"name", "update.wtfmpatch"},
                                    {"size", patch.size()}, {"sha256", sha(patch)}});
    }
    packages.append(QJsonObject{{"kind", "zip"}, {"name", "launcher.zip"}, {"size", zip.size()}, {"sha256", sha(zip)}});
    return {{"format", 1}, {"version", version}, {"tag", "v" + version},
            {"exe", QJsonObject{{"size", exe.size()}, {"sha256", sha(exe)}}}, {"packages", packages}};
}

#ifdef Q_OS_WIN
/// 回环 HTTP：路径 → 正文，没有就 404。不支持 Range，一律回整份。
class FileServer : public QTcpServer {
public:
    FileServer() {
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (auto *socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    m_buffers[socket] += socket->readAll();
                    if (!m_buffers[socket].contains("\r\n\r\n")) return;
                    const QByteArray request = m_buffers.take(socket);
                    const QByteArray path = request.split(' ').value(1);
                    requests.append(path);
                    const bool found = files.contains(path);
                    const QByteArray body = files.value(path);
                    socket->write("HTTP/1.1 " + QByteArray(found ? "200 OK" : "404 Not Found") +
                                  "\r\nContent-Length: " + QByteArray::number(body.size()) +
                                  "\r\nConnection: close\r\n\r\n");
                    if (!request.startsWith("HEAD")) socket->write(body);
                    socket->disconnectFromHost();
                });
            }
        });
    }
    QString base(const QString &prefix = QStringLiteral("/up")) const {
        return QStringLiteral("http://127.0.0.1:%1%2").arg(serverPort()).arg(prefix);
    }
    QMap<QByteArray, QByteArray> files;
    QByteArrayList requests;

private:
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

/// 一份装在临时目录里的「启动器」，加上一条能给出新版的线路。
struct Rig {
    explicit Rig(bool withPatch = true) {
        paths = {dir.filePath("Player Launcher.exe"), dir.filePath("WTFML/update")};
        oldExe = noise(40000);
        newExe = oldExe;
        newExe[100] = char(newExe[100] ^ 0x55);
        newExe += noise(3000);
        put(paths.exe, oldExe);
        put(dir.filePath("pack/WTFMinecraftLauncher.exe"), newExe);
        put(dir.filePath("pack/README.txt"), "readme");
        ZipUtil::createZip(dir.filePath("launcher.zip"),
                           {{"WTFMinecraftLauncher.exe", dir.filePath("pack/WTFMinecraftLauncher.exe")},
                            {"README.txt", dir.filePath("pack/README.txt")}});
        zip = readAll(dir.filePath("launcher.zip"));
        if (withPatch) patch = lzms(simplePayload(oldExe, newExe));
        publish("0.8.2");
        config.currentVersion = QStringLiteral("0.8.1");
        config.paths = paths;
        config.sources = {Source::mirror(server.base())};
        config.publicKey = key.publicKey;
        config.selfCheck = [this](const QString &exe, const QString &, const std::function<bool()> &) {
            ++selfChecks;
            selfCheckedBytes = readAll(exe);
            return selfCheckResult;
        };
    }
    void publish(const QString &version) {
        const QByteArray json = QJsonDocument(manifestObject(version, newExe, zip, patch, oldExe)).toJson();
        server.files["/up/update.json"] = json;
        server.files["/up/update.json.sig"] = key.sign(json);
        server.files["/up/v" + version.toLatin1() + "/launcher.zip"] = zip;
        if (!patch.isEmpty()) server.files["/up/v" + version.toLatin1() + "/update.wtfmpatch"] = patch;
    }
    /// 等到状态落在终点（不在检查、不在下载）。
    bool settle(LauncherUpdater &updater, int timeoutMs = 60000) {
        QElapsedTimer clock;
        clock.start();
        while (clock.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            const auto state = updater.status().state;
            if (state != UpdateState::Checking && state != UpdateState::Downloading && state != UpdateState::Idle) return true;
        }
        return false;
    }
    bool asked(const QByteArray &suffix) const {
        return std::any_of(server.requests.begin(), server.requests.end(),
                           [&](const QByteArray &path) { return path.endsWith(suffix); });
    }
    void stage(const QString &version = QStringLiteral("0.8.2")) {
        put(paths.staged(), newExe);
        State state;
        state.stagedVersion = version;
        state.stagedTag = "v" + version;
        state.stagedSha256 = sha(newExe);
        saveState(paths, state);
    }

    QTemporaryDir dir;
    TestKey key;
    FileServer server;
    Paths paths;
    QByteArray oldExe, newExe, zip, patch;
    LauncherUpdaterConfig config;
    int selfChecks = 0;
    QByteArray selfCheckedBytes;
    SelfCheckResult selfCheckResult = SelfCheckResult::Passed;
};

QString show(const UpdateStatus &status) {
    return QStringLiteral("state=%1 problem=%2 version=%3").arg(int(status.state)).arg(int(status.problem)).arg(status.version);
}

bool is(const LauncherUpdater &updater, UpdateState state, UpdateProblem problem = UpdateProblem::None) {
    return updater.status().state == state && updater.status().problem == problem;
}

void signatureTests() {
    section("UP1 签名");
    const TestKey key;
    const QByteArray data("{\"format\":1}");
    const QByteArray signature = key.sign(data);
    check(verifySignature(data, signature, key.publicKey), "UP1.1 签名对得上");
    check(!verifySignature(data + ' ', signature, key.publicKey), "UP1.2 正文改过一个字节就不认");
    check(!verifySignature(data, signature, TestKey().publicKey), "UP1.3 别的密钥签的不认");
    check(!verifySignature(data, signature, QByteArray::fromHex(kPublicKeyHex)), "UP1.4 正式公钥不认测试密钥");
    check(!verifySignature(data, "", key.publicKey) && !verifySignature(data, "AAAA", key.publicKey) &&
              !verifySignature(data, "%%%", key.publicKey),
          "UP1.5 空的、短的、不是 base64 的签名都不认");
    // openssl 3 用一次性密钥签出来的，转成 r||s：发布脚本走的是另一套实现，格式要对得上。
    check(verifySignature("{\"probe\":1}", "52alcot/8+2Clj80AoFozLqTqtO5NkkwFVcvdpOAC4E6+7Z3rhnOLt/Th92ju8UrikWAoSu8ihN6L3Zbj1ZsaA==",
                          QByteArray::fromHex("549398220d37f3c1bd2455e735d9eade3f28b5f1fa6b50162c49fd141232ad3c"
                                              "9d2314a0707c62f19aca8744d1264b335a276292ba98544383bd4dd7f77cdc05")),
          "UP1.6 openssl 签的 r||s 认得");
    check(QByteArray::fromHex(kPublicKeyHex).size() == 64, "UP1.7 正式公钥是 64 字节");
    const auto sources = updateSources();
    check(!sources.isEmpty() && std::all_of(sources.begin(), sources.end(), [](const Source &source) {
              return source.manifestUrl().scheme() == "https" && source.fileUrl("v1", "a").scheme() == "https";
          }),
          "UP1.8 正式线路全是 HTTPS");
}
#endif

void manifestTests() {
    section("UP2 清单");
    const QByteArray exe(10, 'e'), zip(20, 'z'), patch(5, 'p'), from(9, 'f');
    const QJsonObject good = manifestObject("0.8.2", exe, zip, patch, from);
    const auto parse = [](const QJsonObject &object) { return parseManifest(QJsonDocument(object).toJson()); };
    const auto manifest = parse(good);
    check(manifest && manifest->version == "0.8.2" && manifest->tag == "v0.8.2" && manifest->exeSize == 10 &&
              manifest->exeSha256 == sha(exe) && manifest->packages.size() == 2 && manifest->packages[0].patch &&
              manifest->packages[0].from == sha(from) && !manifest->packages[1].patch,
          "UP2.1 任务书里那种清单读得全");
    QStringList accepted;
    for (const QString &field : good.keys()) {
        QJsonObject broken = good;
        broken.remove(field);
        if (parse(broken)) accepted << field;
    }
    const auto withPackage = [&](int index, const QString &field, const QJsonValue &value) {
        QJsonObject broken = good;
        QJsonArray packages = good["packages"].toArray();
        QJsonObject package = packages[index].toObject();
        if (value.isUndefined()) package.remove(field);
        else package[field] = value;
        packages[index] = package;
        broken["packages"] = packages;
        return parse(broken).has_value();
    };
    for (const char *field : {"kind", "from", "name", "size", "sha256"}) {
        if (withPackage(0, field, QJsonValue(QJsonValue::Undefined))) accepted << QStringLiteral("package.") + field;
    }
    check(accepted.isEmpty(), "UP2.2 少任何一个字段都无效", accepted.join(','));
    QJsonObject other = good;
    other["format"] = 2;
    check(!parse(other), "UP2.3 format 不是 1 无效");
    check(!withPackage(1, "name", "../evil.zip") && !withPackage(1, "name", "a\\b.zip") &&
              !withPackage(1, "name", "a/b.zip") && !withPackage(1, "name", "..") && !withPackage(1, "name", "a:b"),
          "UP2.4 文件名带路径无效");
    other = good;
    other["tag"] = "../v1";
    check(!parse(other), "UP2.5 标签带路径无效");
    check(!withPackage(1, "size", kMaxFileBytes + 1) && withPackage(1, "size", kMaxFileBytes) &&
              !withPackage(1, "size", 0) && !withPackage(1, "size", -1),
          "UP2.6 大小超过 512 MiB 或不是正数无效");
    check(!withPackage(0, "kind", "zip") && !withPackage(1, "kind", "rar"), "UP2.7 两个 zip、认不出的种类都无效");
    check(!withPackage(1, "sha256", sha(zip).toUpper()), "UP2.8 校验值只收小写");
    check(!parseManifest("not json") && !parseManifest("[]") && !parseManifest(""), "UP2.9 不是 JSON 对象无效");
    check(compareVersions("0.8.10", "0.8.9").value_or(0) > 0 && compareVersions("0.8", "0.8.0") == 0 &&
              compareVersions("0.8.1", "0.9.0").value_or(0) < 0 && !compareVersions("0.8.1-beta", "0.8.1") &&
              !compareVersions("", "0.8.1"),
          "UP2.10 版本按数字比，认不出来就不比");
}

void patchTests() {
    section("UP3 补丁");
    const QByteArray before = noise(5000);
    QByteArray after = before;
    after[17] = char(after[17] + 200);
    after += noise(300);
    const QByteArray simple = simplePayload(before, after);
    check(applyPatch(before, simple, after.size()) == after, "UP3.1 还原逐字节一致");
#ifdef Q_OS_WIN
    const auto unpacked = decompressLzms(lzms(simple), 1 << 20);
    check(unpacked == simple, "UP3.2 LZMS 解压一致");
    check(!decompressLzms(lzms(simple), 100), "UP3.3 解出来超过上限就不解");
    check(!decompressLzms("garbage garbage garbage", 1 << 20) && !decompressLzms("", 1 << 20) &&
              !decompressLzms(lzms(simple).left(200), 1 << 20),
          "UP3.4 坏的、空的、截断的压缩包都不认");
#endif

    // 三条控制：先取旧文件 [4,8)，再往回跳取 [0,4)，最后越过末尾取两个字节（按 0 算）。
    const QByteArray tiny("abcdefgh");
    const QByteArray jump = payload(13, {{0, 1, 4}, {4, 0, -8}, {4, 1, 4}, {2, 1, 0}},
                                    QByteArray(4, '\0') + QByteArray(4, '\1') + "XY", "<|>");
    check(applyPatch(tiny, jump, 13) == QByteArray("<efghbcde|XY>"), "UP3.5 指针来回跳、越过末尾按 0 算");
    const QByteArray backwards = payload(4, {{0, 0, -2}, {4, 0, 0}}, QByteArray(4, '\0'), {});
    check(applyPatch(tiny, backwards, 4) == QByteArray("\0\0ab", 4), "UP3.6 指针在文件头之前按 0 算");

    constexpr qint64 huge = std::numeric_limits<qint64>::max();
    constexpr qint64 lowest = std::numeric_limits<qint64>::min();
    QByteArray wrongCount = jump;
    qToLittleEndian(qint64(huge / 8), wrongCount.data() + 16);
    QByteArray wrongDiff = jump;
    qToLittleEndian(qint64(-1), wrongDiff.data() + 24);
    QByteArray wrongMagic = jump;
    wrongMagic[0] = 'X';
    const QList<QByteArray> broken{
        {}, "WTFMPD01", jump.left(jump.size() - 1), jump + 'x', wrongCount, wrongDiff, wrongMagic,
        payload(4, {{5, 0, 0}}, "12345", {}), payload(4, {{-1, 5, 0}}, {}, "12345"), payload(4, {{4, 0, 0}}, "123", {}),
        payload(4, {{0, 4, 0}}, {}, "123"), payload(4, {{huge, 0, 0}}, "1234", {}), payload(4, {{0, huge, 0}}, {}, "1234"),
        payload(4, {{2, 3, 0}}, "12", "345"), payload(4, {{0, 0, lowest}, {4, 0, 0}}, "1234", {}),
        payload(4, {{0, 0, huge}, {4, 0, 0}}, "1234", {}), payload(4, {{2, 0, 0}}, "12", {}),
        payload(4, {{2, 0, 0}}, "1234", {}), payload(4, {}, {}, {})};
    QStringList restored;
    for (int i = 0; i < broken.size(); ++i) {
        if (applyPatch(tiny, broken[i], i < 7 ? 13 : 4)) restored << QString::number(i);
    }
    check(restored.isEmpty(), "UP3.7 十九种坏补丁全部拒绝，不越界", restored.join(','));
    check(!applyPatch(tiny, jump, 12), "UP3.8 新文件大小和清单不符就不认");

#ifdef Q_OS_WIN
    const QString oldPath = qEnvironmentVariable("WTFML_UPDATE_TEST_OLD_EXE");
    if (oldPath.isEmpty()) return;
    const QByteArray expected = readAll(qEnvironmentVariable("WTFML_UPDATE_TEST_NEW_EXE"));
    QElapsedTimer clock;
    clock.start();
    const auto real = decompressLzms(readAll(qEnvironmentVariable("WTFML_UPDATE_TEST_PATCH")), 2 * kMaxFileBytes);
    const auto result = real ? applyPatch(readAll(oldPath), *real, expected.size()) : std::nullopt;
    check(!expected.isEmpty() && result && sha(*result) == sha(expected), "UP3.9 真补丁还原出真程序",
          QStringLiteral("%1 ms, %2").arg(clock.elapsed()).arg(sha(expected)));
#endif
}

#ifdef Q_OS_WIN
void flowTests() {
    section("UP4 检查与下载");
    {
        Rig rig;
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        const bool settled = rig.settle(updater);
        check(settled && is(updater, UpdateState::Ready) && updater.status().version == "0.8.2" &&
                  updater.status().tag == "v0.8.2" && exitPlan().install,
              "UP4.1 自动档查到新版就下好，等退出时替换", show(updater.status()));
        check(rig.asked("/v0.8.2/update.wtfmpatch") && !rig.asked(".zip"), "UP4.2 本机程序对得上就只下补丁");
        check(rig.selfCheckedBytes == rig.newExe && rig.selfChecks == 1, "UP4.3 自检跑的是还原出来的那一份");
        check(readAll(rig.paths.exe) == rig.oldExe, "UP4.4 退出之前不动玩家的程序");
        check(QDir(rig.paths.dir).entryList(QDir::Files).contains("staged.exe") &&
                  !QFileInfo::exists(rig.paths.dir + "/package.bin") && !QFileInfo::exists(rig.paths.dir + "/parts"),
              "UP4.5 下载的包用完就删");
        updater.setMode(LauncherUpdateMode::Off);
        check(is(updater, UpdateState::Available) && !exitPlan().install, "UP4.6 自动下好后关掉自动更新，退出时不替换");
        const auto before = rig.server.requests.size();
        updater.download();
        check(is(updater, UpdateState::Ready) && exitPlan().install && rig.server.requests.size() == before,
              "UP4.7 再点下载直接用现成的");
    }
    {
        Rig rig;
        put(rig.paths.exe, rig.oldExe + "self-built");
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Ready) && !rig.asked(".wtfmpatch") && readAll(rig.paths.staged()) == rig.newExe,
              "UP4.8 本机程序不是官方原件就下 zip", show(updater.status()));
    }
    {
        Rig rig;
        rig.patch = lzms(payload(rig.newExe.size(), {{1 << 30, 0, 0}}, "1", {}));
        rig.publish("0.8.2");
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Ready) && rig.asked(".wtfmpatch") && rig.asked(".zip") &&
                  readAll(rig.paths.staged()) == rig.newExe,
              "UP4.9 签过名的补丁还原不出来，自动改下 zip", show(updater.status()));
    }
    {
        Rig rig;
        rig.server.files.remove("/up/v0.8.2/update.wtfmpatch");
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Ready) && rig.asked(".zip"), "UP4.10 补丁下不下来，自动改下 zip",
              show(updater.status()));
    }
    {
        Rig rig;
        rig.server.files["/up/v0.8.2/update.wtfmpatch"] = QByteArray(rig.patch.size(), 'x');
        rig.server.files["/up/v0.8.2/launcher.zip"] = QByteArray(rig.zip.size(), 'x');
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::Invalid) && rig.selfChecks == 0 && !exitPlan().install &&
                  !QFileInfo::exists(rig.paths.staged()) && !QFileInfo::exists(rig.paths.dir + "/package.bin"),
              "UP4.11 校验值都不对：不装，暂存删干净", show(updater.status()));
        // 第二条线路上有好的文件：清单仍来自第一条。
        for (const QByteArray file : {QByteArray("update.wtfmpatch"), QByteArray("launcher.zip")}) {
            rig.server.files["/second/v0.8.2/" + file] = file.endsWith("zip") ? rig.zip : rig.patch;
        }
        rig.config.sources.append(Source::mirror(rig.server.base("/second")));
        LauncherUpdater second(nullptr, rig.config);
        second.check();
        rig.settle(second);
        check(is(second, UpdateState::Available), "UP4.12 不是自动档只提示", show(second.status()));
        second.download();
        rig.settle(second);
        check(is(second, UpdateState::Ready) && rig.asked("/second/v0.8.2/launcher.zip"), "UP4.13 文件换下一条线路",
              show(second.status()));
    }
    {
        Rig rig;
        rig.server.files["/up/update.json.sig"] = TestKey().sign(rig.server.files["/up/update.json"]);
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::Invalid) && rig.server.requests.size() == 2,
              "UP4.14 签名不对：什么都不下", show(updater.status()));
        rig.server.files["/second/update.json"] = rig.server.files["/up/update.json"];
        rig.server.files["/second/update.json.sig"] = rig.key.sign(rig.server.files["/up/update.json"]);
        rig.config.sources.append(Source::mirror(rig.server.base("/second")));
        LauncherUpdater second(nullptr, rig.config);
        second.check();
        rig.settle(second);
        check(is(second, UpdateState::Available), "UP4.15 清单换下一条线路", show(second.status()));
        rig.server.files.clear();
        second.check();
        rig.settle(second);
        check(is(second, UpdateState::Failed, UpdateProblem::NotPublished) && second.status().version == "0.8.2" &&
                  second.status().tag == "v0.8.2",
              "UP4.15b 查到过新版，再查失败仍带着版本号和标签", show(second.status()));
    }
    {
        Rig rig;
        rig.server.files.clear();
        rig.config.firstCheckMs = 1;
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        rig.settle(updater, 800);
        check(rig.asked("/update.json") && is(updater, UpdateState::Idle), "UP4.16 后台检查失败不改状态",
              show(updater.status()));
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::NotPublished), "UP4.17 手动检查说得出原因",
              show(updater.status()));
        rig.server.close();
        updater.download();
        rig.settle(updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::Network), "UP4.18 连不上是网络问题", show(updater.status()));
    }
    {
        Rig rig;
        rig.config.currentVersion = "0.8.2";
        LauncherUpdater same(nullptr, rig.config);
        same.check();
        rig.settle(same);
        rig.config.currentVersion = "0.9.0";
        LauncherUpdater newer(nullptr, rig.config);
        newer.check();
        rig.settle(newer);
        check(is(same, UpdateState::UpToDate) && is(newer, UpdateState::Newer) && newer.status().version == "0.8.2",
              "UP4.19 已是最新 / 比正式版还新");
        rig.server.files.clear();
        same.check();
        rig.settle(same);
        check(is(same, UpdateState::Failed, UpdateProblem::NotPublished) && same.status().version.isEmpty() &&
                  same.status().tag.isEmpty(),
              "UP4.19b 没有新版时检查失败，不留旧版本号", show(same.status()));
    }
    {
        Rig rig;
        rig.selfCheckResult = SelfCheckResult::Failed;
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::SelfCheck) && !QFileInfo::exists(rig.paths.staged()) &&
                  loadState(rig.paths).badVersions == QStringList("0.8.2"),
              "UP4.20 自检没过：不装，记下坏版本", show(updater.status()));
        rig.server.requests.clear();
        LauncherUpdater again(nullptr, rig.config);
        again.setMode(LauncherUpdateMode::Automatic);
        again.check();
        rig.settle(again);
        again.download();
        check(is(again, UpdateState::Failed, UpdateProblem::SelfCheck) && !rig.asked(".zip") && !rig.asked(".wtfmpatch"),
              "UP4.21 坏版本不再下载");
        rig.selfCheckResult = SelfCheckResult::Passed;
        rig.publish("0.8.3");
        again.check();
        rig.settle(again);
        check(is(again, UpdateState::Ready) && again.status().version == "0.8.3", "UP4.22 下一个版本照常更新",
              show(again.status()));
    }
    {
        Rig rig;
        QDir().mkpath(rig.paths.dir);  // 更新目录可写，只有程序所在目录不行
        const QString folder = QDir::toNativeSeparators(rig.dir.path());
        QProcess::execute("icacls", {folder, "/deny", "*S-1-1-0:(WD,AD)"});
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
        const bool refused = is(updater, UpdateState::Failed, UpdateProblem::NotWritable) && !rig.asked(".zip") &&
                             !rig.asked(".wtfmpatch") && updater.status().version == "0.8.2";
        QProcess::execute("icacls", {folder, "/remove:d", "*S-1-1-0"});
        check(refused, "UP4.23 程序所在目录不可写：不下载", show(updater.status()));
    }
    {
        Rig rig;
        rig.config.supported = false;
        rig.config.firstCheckMs = 1;
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        updater.download();
        rig.settle(updater, 300);
        check(rig.server.requests.isEmpty() && is(updater, UpdateState::Idle) && !LauncherUpdater::supported(),
              "UP4.24 动态构建不查也不下");
    }
    {
        Rig rig;
        rig.stage();
        LauncherUpdater updater(nullptr, rig.config);
        updater.setMode(LauncherUpdateMode::Automatic);
        check(is(updater, UpdateState::Ready) && updater.status().version == "0.8.2" &&
                  updater.status().tag == "v0.8.2" && exitPlan().install,
              "UP4.25 上次下好没来得及换的，这次接着用");
        rig.publish("0.8.1");
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::UpToDate) && !exitPlan().install && !QFileInfo::exists(rig.paths.staged()),
              "UP4.26 那一版撤回了就丢掉", show(updater.status()));
    }
}

void installTests() {
    section("UP5 替换与换回");
    {
        Rig rig;
        rig.stage();
        check(applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.newExe &&
                  readAll(rig.paths.previous()) == rig.oldExe && !QFileInfo::exists(rig.paths.staged()) &&
                  loadState(rig.paths).pendingVersion == "0.8.2",
              "UP5.1 换上新版，文件名不变，旧版留着");
        check(!applyStaged(rig.paths, "0.8.1"), "UP5.2 没有暂存就不动");
        {
            StartupCheck first(rig.paths, "0.8.2");
            check(!first.rollBackIfNeeded(), "UP5.3 第一次启动照常");
            StartupCheck twin(rig.paths, "0.8.2");
            check(!twin.rollBackIfNeeded() && readAll(rig.paths.exe) == rig.newExe, "UP5.4 前一份还在启动，后一份不换回");
            QStringList applied;
            LauncherUpdaterConfig newVersion = rig.config;
            newVersion.currentVersion = "0.8.2";
            LauncherUpdater updater(nullptr, newVersion);
            QObject::connect(&updater, &LauncherUpdater::updateApplied, &updater,
                             [&](const QString &version) { applied << version; });
            rig.settle(updater, 100);
            check(applied == QStringList("0.8.2"), "UP5.5 更新后首次启动报一次");
            first.confirm();
        }
        check(!QFileInfo::exists(rig.paths.previous()) && loadState(rig.paths).pendingVersion.isEmpty() &&
                  !loadState(rig.paths).cleanup,
              "UP5.6 显示正常后清掉标记和旧版");
    }
    {
        Rig rig;
        rig.stage();
        QFile holder(rig.paths.staged());
        const bool held = holder.open(QIODevice::ReadOnly);  // Qt 打开时不给删除共享，改名必然失败
        check(held && !applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.oldExe &&
                  !QFileInfo::exists(rig.paths.previous()) && loadState(rig.paths).pendingVersion.isEmpty(),
              "UP5.7 第二步失败：原程序放回原处");
        holder.close();
        check(applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.newExe, "UP5.8 下次退出还能换");
    }
    {
        Rig rig;
        rig.stage();
        put(rig.paths.staged(), rig.newExe.left(100));
        check(!applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.oldExe &&
                  loadState(rig.paths).stagedVersion.isEmpty(),
              "UP5.9 暂存的文件坏了就丢掉");
        rig.stage("0.8.0");
        check(!applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.oldExe, "UP5.10 不往回装旧版");
        rig.stage();
        QLockFile other(rig.paths.lock());
        check(other.tryLock(0) && !applyStaged(rig.paths, "0.8.1") && readAll(rig.paths.exe) == rig.oldExe,
              "UP5.11 另一份正在换就不动");
    }
    {
        Rig rig;
        rig.stage();
        applyStaged(rig.paths, "0.8.1");
        {
            StartupCheck closedEarly(rig.paths, "0.8.2");
            closedEarly.rollBackIfNeeded();
        }
        check(loadState(rig.paths).attempts == 0 && loadState(rig.paths).pendingVersion == "0.8.2",
              "UP5.12 五秒内正常关掉不算没起来");
        {
            StartupCheck crashed(rig.paths, "0.8.2");
            crashed.rollBackIfNeeded();
            // 模拟被强行结束：析构不许跑到撤销那一步。
            State state = loadState(rig.paths);
            check(state.attempts == 1, "UP5.13 启动时先记一次");
            crashed.confirm();
            state.pendingVersion = "0.8.2";
            state.cleanup = true;
            saveState(rig.paths, state);
            put(rig.paths.previous(), rig.oldExe);
        }
        StartupCheck second(rig.paths, "0.8.2");
        check(second.rollBackIfNeeded() && readAll(rig.paths.exe) == rig.oldExe && !QFileInfo::exists(rig.paths.previous()),
              "UP5.14 第二次启动换回旧版");
        const State state = loadState(rig.paths);
        check(state.badVersions == QStringList("0.8.2") && state.rolledBack == "0.8.2" && state.pendingVersion.isEmpty(),
              "UP5.15 记下坏版本");
        StartupCheck old(rig.paths, "0.8.1");
        check(!old.rollBackIfNeeded() && !QFileInfo::exists(rig.paths.broken()) && !loadState(rig.paths).cleanup,
              "UP5.16 旧版起来后删掉坏的那一份");
        QStringList rolledBack;
        for (int launch = 0; launch < 2; ++launch) {
            LauncherUpdater updater(nullptr, rig.config);
            QObject::connect(&updater, &LauncherUpdater::updateRolledBack, &updater,
                             [&](const QString &version) { rolledBack << version; });
            updater.setMode(LauncherUpdateMode::Automatic);
            updater.check();
            rig.settle(updater);
            check(is(updater, UpdateState::Failed, UpdateProblem::SelfCheck), "UP5.17 坏版本不再自动安装",
                  show(updater.status()));
        }
        check(rolledBack == QStringList("0.8.2"), "UP5.18 换回只提示一次", rolledBack.join(','));
    }
    {
        Rig rig;
        rig.stage();
        applyStaged(rig.paths, "0.8.1");
        // 断电停在两次改名之间又被放回原样：跑着的还是旧版。
        put(rig.paths.exe, rig.oldExe);
        StartupCheck startup(rig.paths, "0.8.1");
        check(!startup.rollBackIfNeeded() && readAll(rig.paths.exe) == rig.oldExe &&
                  loadState(rig.paths).pendingVersion.isEmpty(),
              "UP5.19 没换成的标记当场作废");
    }
    {
        Rig rig;
        put(rig.paths.previous(), "players own backup");
        StartupCheck startup(rig.paths, "0.8.1");
        check(!startup.rollBackIfNeeded() && QFileInfo::exists(rig.paths.previous()) && !QFileInfo::exists(rig.paths.dir),
              "UP5.20 没更新过就什么都不碰");
    }
}
#endif

void selfCheckTests() {
    section("UP6 自检进程");
    const QString exe = QCoreApplication::applicationFilePath();
    const auto never = [] { return false; };
    qputenv("WTFML_UPDATE_TEST_VERSION", "0.8.2\n");
    check(runSelfCheck(exe, "0.8.2", never) == SelfCheckResult::Passed, "UP6.1 版本对、退出 0 算过");
    check(runSelfCheck(exe, "0.8.3", never) == SelfCheckResult::Failed, "UP6.2 版本不对不算过");
    qputenv("WTFML_UPDATE_TEST_EXIT", "3");
    check(runSelfCheck(exe, "0.8.2", never) == SelfCheckResult::Failed, "UP6.3 退出码不是 0 不算过");
    qunsetenv("WTFML_UPDATE_TEST_EXIT");
    qputenv("WTFML_UPDATE_TEST_HANG", "1");
    QElapsedTimer clock;
    clock.start();
    check(runSelfCheck(exe, "0.8.2", never, 500) == SelfCheckResult::Failed && clock.elapsed() < 10000,
          "UP6.4 到点没退出就结束它");
    check(runSelfCheck(exe, "0.8.2", [] { return true; }) == SelfCheckResult::Cancelled, "UP6.5 关启动器时不等它");
    qunsetenv("WTFML_UPDATE_TEST_HANG");
    QTemporaryDir dir;
    put(dir.filePath("broken.exe"), "not a program");
    check(runSelfCheck(dir.filePath("broken.exe"), "0.8.2", never) == SelfCheckResult::Failed, "UP6.6 起不来不算过");
}

}  // namespace

void runLauncherUpdateTests() {
#ifdef Q_OS_WIN
    signatureTests();
#else
    // Linux 只提供发布页检查，不启动 Windows 更新链，也不安排退出时替换程序。
    LauncherUpdater updater;
    updater.setMode(LauncherUpdateMode::Automatic);
    updater.check();
    updater.download();
    check(!updater.isSupported() && updater.status().state == UpdateState::Idle &&
              !exitPlan().install && !exitPlan().restart, "UP1 Linux 不自动下载或替换启动器");
#endif
    manifestTests();
    patchTests();
#ifdef Q_OS_WIN
    flowTests();
    installTests();
#endif
    selfCheckTests();
}
