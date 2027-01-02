/**
 * @file LauncherUpdateTests.cpp
 * @brief 启动器自动更新（#159）：清单、验签、补丁、下载回退、替换、换回。
 *
 * 只写临时目录；密钥现生成；服务器是本进程里的回环 HTTP。
 * 拿真补丁核对：设 WTFML_UPDATE_TEST_OLD_EXE、WTFML_UPDATE_TEST_PATCH、WTFML_UPDATE_TEST_NEW_EXE 三个路径再跑。
 * 拿真清单核对接力：设 WTFML_UPDATE_TEST_RELAY_DIR，目录内容见 relayFromRealFiles()。
 */
#include "Support.hpp"

#include "update/LauncherUpdater.hpp"
#include "update/UpdatePatch.hpp"
#include "update/UpdateRegionProbe.hpp"

#include <QDirIterator>
#include <QRandomGenerator>
#include <QtEndian>

#include <windows.h>
#include <bcrypt.h>
#include <compressapi.h>

using namespace Update;

namespace {

QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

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

QJsonObject chainItem(const QString &tag, const QString &name, const QByteArray &patch, const QByteArray &from,
                      const QByteArray &to) {
    return {{"tag", tag}, {"name", name}, {"size", patch.size()}, {"sha256", sha(patch)},
            {"from", sha(from)}, {"to", sha(to)}, {"toSize", to.size()}};
}

/// 回环 HTTP：路径 → 正文，没有就 404，hang 里的路径收下请求但不回。不支持 Range，一律回整份。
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
                    if (path == hang) return;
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
    QByteArray hang;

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
    /// 补丁只从 midExe 出发，玩家手里的 oldExe 要先用 v0.8.1 发布页上的那份补丁接到 midExe。
    void relay() {
        midExe = oldExe;
        midExe[200] = char(midExe[200] ^ 0x33);
        midExe += noise(1000);
        firstPatch = lzms(simplePayload(oldExe, midExe));
        patch = lzms(simplePayload(midExe, newExe));
        server.files["/up/v0.8.1/first.wtfmpatch"] = firstPatch;
        publishRelay({chainItem("v0.8.1", "first.wtfmpatch", firstPatch, oldExe, midExe)}, midExe);
    }
    void publishRelay(const QJsonArray &chain, const QByteArray &lastFrom) {
        QJsonObject object = manifestObject("0.8.2", newExe, zip, patch, lastFrom);
        object["chain"] = chain;
        const QByteArray json = QJsonDocument(object).toJson();
        server.files["/up/update.json"] = json;
        server.files["/up/update.json.sig"] = key.sign(json);
        server.files["/up/v0.8.2/update.wtfmpatch"] = patch;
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
    QByteArray midExe, firstPatch;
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
    int chinaLines = 0;
    for (const Source &source : sources) chinaLines += source.chinaMirror ? 1 : 0;
    check(chinaLines == 1, "UP1.9 正式线路里恰好一条大陆线路");
}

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

    const QJsonObject item = chainItem("v0.8.0", "old.wtfmpatch", patch, from, exe);
    const auto withChain = [&](const QJsonValue &chain) {
        QJsonObject object = good;
        object["chain"] = chain;
        return parse(object);
    };
    check(withChain(QJsonArray{item}) && withChain(QJsonArray()), "UP2.11 带 chain 的清单有效");
    accepted.clear();
    const auto badItem = [&](const QString &field, const QJsonValue &value) {
        QJsonObject broken = item;
        if (value.isUndefined()) broken.remove(field);
        else broken[field] = value;
        if (withChain(QJsonArray{item, broken})) accepted << field + '=' + value.toVariant().toString();
    };
    for (const QString &field : item.keys()) badItem(field, QJsonValue(QJsonValue::Undefined));
    badItem("tag", "../v1");
    badItem("name", "a/b.wtfmpatch");
    badItem("size", 0);
    badItem("size", kMaxFileBytes + 1);
    badItem("toSize", -1);
    badItem("toSize", kMaxFileBytes + 1);
    badItem("sha256", sha(patch).toUpper());
    badItem("from", "abc");
    badItem("to", "abc");
    for (const QJsonValue &chain : {QJsonValue("x"), QJsonValue(QJsonObject()), QJsonValue(QJsonArray{"x"})}) {
        if (withChain(chain)) accepted << QStringLiteral("chain");
    }
    check(accepted.isEmpty(), "UP2.12 chain 里有一处不对，整份清单无效", accepted.join(','));
}

void patchTests() {
    section("UP3 补丁");
    const QByteArray before = noise(5000);
    QByteArray after = before;
    after[17] = char(after[17] + 200);
    after += noise(300);
    const QByteArray simple = simplePayload(before, after);
    check(applyPatch(before, simple, after.size()) == after, "UP3.1 还原逐字节一致");
    const auto unpacked = decompressLzms(lzms(simple), 1 << 20);
    check(unpacked == simple, "UP3.2 LZMS 解压一致");
    check(!decompressLzms(lzms(simple), 100), "UP3.3 解出来超过上限就不解");
    check(!decompressLzms("garbage garbage garbage", 1 << 20) && !decompressLzms("", 1 << 20) &&
              !decompressLzms(lzms(simple).left(200), 1 << 20),
          "UP3.4 坏的、空的、截断的压缩包都不认");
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

    const QString oldPath = qEnvironmentVariable("WTFML_UPDATE_TEST_OLD_EXE");
    if (oldPath.isEmpty()) return;
    const QByteArray expected = readAll(qEnvironmentVariable("WTFML_UPDATE_TEST_NEW_EXE"));
    QElapsedTimer clock;
    clock.start();
    const auto real = decompressLzms(readAll(qEnvironmentVariable("WTFML_UPDATE_TEST_PATCH")), 2 * kMaxFileBytes);
    const auto result = real ? applyPatch(readAll(oldPath), *real, expected.size()) : std::nullopt;
    check(!expected.isEmpty() && result && sha(*result) == sha(expected), "UP3.9 真补丁还原出真程序",
          QStringLiteral("%1 ms, %2").arg(clock.elapsed()).arg(sha(expected)));
}

/**
 * 用发布页上的真文件走一遍检查、接力、还原；自检换成假的，不运行目录里的程序。
 * 目录里放 old.exe、public.txt（X||Y 十六进制）、update.json、update.json.sig 和 <标签>/<文件>。
 */
void relayFromRealFiles() {
    const QString folder = qEnvironmentVariable("WTFML_UPDATE_TEST_RELAY_DIR");
    if (folder.isEmpty()) return;
    Rig rig;
    rig.server.files.clear();
    QDirIterator files(folder, QDir::Files, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        const QString path = files.next();
        rig.server.files["/up/" + QDir(folder).relativeFilePath(path).toUtf8()] = readAll(path);
    }
    put(rig.paths.exe, rig.server.files.take("/up/old.exe"));
    rig.config.currentVersion = "0.0.1";
    rig.config.publicKey = QByteArray::fromHex(readAll(folder + "/public.txt").trimmed());
    const auto manifest = parseManifest(rig.server.files["/up/update.json"]);
    QElapsedTimer clock;
    clock.start();
    LauncherUpdater updater(nullptr, rig.config);
    updater.setMode(LauncherUpdateMode::Automatic);
    updater.check();
    rig.settle(updater);
    check(manifest && is(updater, UpdateState::Ready) && !rig.asked(".zip") &&
              sha(readAll(rig.paths.staged())) == manifest->exeSha256,
          "UP4.40 真补丁接力还原出真程序",
          QStringLiteral("%1 ms, %2 字节, %3, %4").arg(clock.elapsed()).arg(QFileInfo(rig.paths.staged()).size())
              .arg(sha(readAll(rig.paths.staged())), QString::fromUtf8(rig.server.requests.join(' '))));
}

void relayTests() {
    const auto run = [](Rig &rig, LauncherUpdater &updater) {
        updater.setMode(LauncherUpdateMode::Automatic);
        updater.check();
        rig.settle(updater);
    };
    const auto installedFromZip = [](const Rig &rig, const LauncherUpdater &updater) {
        return is(updater, UpdateState::Ready) && rig.asked(".zip") && readAll(rig.paths.staged()) == rig.newExe;
    };
    {
        Rig rig;
        rig.relay();
        LauncherUpdater updater(nullptr, rig.config);
        qint64 last = 0;
        bool steady = true;
        QObject::connect(&updater, &LauncherUpdater::statusChanged, &updater, [&] {
            const auto &status = updater.status();
            if (status.state != UpdateState::Downloading) return;
            steady = steady && status.received >= last &&
                     (status.total == 0 || status.total == rig.firstPatch.size() + rig.patch.size());
            last = status.received;
        });
        run(rig, updater);
        check(is(updater, UpdateState::Ready) && rig.asked("/v0.8.1/first.wtfmpatch") &&
                  rig.asked("/v0.8.2/update.wtfmpatch") && !rig.asked(".zip") &&
                  readAll(rig.paths.staged()) == rig.newExe,
              "UP4.27 隔了一版：两份补丁接力装好", show(updater.status()));
        check(rig.selfChecks == 1 && rig.selfCheckedBytes == rig.newExe, "UP4.28 只对最后还原出的程序做自检");
        check(steady && last == rig.firstPatch.size() + rig.patch.size(), "UP4.29 进度按两段合计，换段不归零",
              QString::number(last));
        check(readAll(rig.paths.exe) == rig.oldExe &&
                  QDir(rig.paths.dir).entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot) ==
                      QStringList({"staged.exe", "state.json"}),
              "UP4.30 不动玩家的程序，中间产物不留下", QDir(rig.paths.dir).entryList().join(','));
    }
    {
        Rig rig;
        rig.relay();
        put(rig.paths.exe, rig.midExe);
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(is(updater, UpdateState::Ready) && !rig.asked("first.wtfmpatch") && !rig.asked(".zip"),
              "UP4.31 有直达补丁就用直达的", show(updater.status()));
    }
    for (const int spare : {0, 1}) {
        Rig rig;
        rig.relay();
        // 把第一段撑到两段合计正好等于 zip，或只比它小一个字节；大小是写出来的，只看有没有去下。
        QJsonObject item = chainItem("v0.8.1", "first.wtfmpatch", rig.firstPatch, rig.oldExe, rig.midExe);
        item["size"] = rig.zip.size() - rig.patch.size() - spare;
        rig.publishRelay({item}, rig.midExe);
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(installedFromZip(rig, updater) && rig.asked(".wtfmpatch") == (spare == 1),
              spare ? "UP4.33 合计比 zip 小就先试补丁" : "UP4.32 合计不小于 zip 就直接下 zip", show(updater.status()));
    }
    for (const bool first : {true, false}) {
        Rig rig;
        rig.relay();
        rig.server.files.remove(first ? "/up/v0.8.1/first.wtfmpatch" : "/up/v0.8.2/update.wtfmpatch");
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(installedFromZip(rig, updater) && rig.asked("first.wtfmpatch") && rig.asked("update.wtfmpatch") != first,
              first ? "UP4.34 第一段下不下来，改下 zip" : "UP4.35 第二段下不下来，改下 zip", show(updater.status()));
    }
    {
        Rig rig;
        rig.relay();
        rig.server.files.remove("/up/v0.8.2/update.wtfmpatch");
        rig.server.files.remove("/up/v0.8.2/launcher.zip");
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(is(updater, UpdateState::Failed, UpdateProblem::Network) && rig.asked("first.wtfmpatch") &&
                  !QFileInfo::exists(rig.paths.staged()) && !exitPlan().install,
              "UP4.36 第二段和 zip 都下不下来：还原到一半的程序删掉", show(updater.status()));
    }
    {
        Rig rig;
        rig.relay();
        // 补丁本身是好的，清单要的却是另一个程序：大小一样，校验值对不上。
        QByteArray wanted = rig.midExe;
        wanted[0] = char(wanted[0] ^ 1);
        rig.publishRelay({chainItem("v0.8.1", "first.wtfmpatch", rig.firstPatch, rig.oldExe, wanted)}, wanted);
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(installedFromZip(rig, updater) && rig.asked("first.wtfmpatch") && !rig.asked("update.wtfmpatch"),
              "UP4.37 中间一段还原结果不对，不再往下接，改下 zip", show(updater.status()));
    }
    for (const bool loop : {false, true}) {
        Rig rig;
        rig.relay();
        QJsonArray chain{chainItem("v0.8.1", "first.wtfmpatch", rig.firstPatch, rig.oldExe, rig.midExe)};
        if (loop) chain.append(chainItem("v0.8.1", "back.wtfmpatch", rig.firstPatch, rig.midExe, rig.oldExe));
        rig.publishRelay(chain, "someone else");
        LauncherUpdater updater(nullptr, rig.config);
        run(rig, updater);
        check(installedFromZip(rig, updater) && !rig.asked(".wtfmpatch"),
              loop ? "UP4.39 补丁绕成一圈就下 zip" : "UP4.38 接不到本版就下 zip", show(updater.status()));
    }
    relayFromRealFiles();
    {
        Rig rig;
        rig.relay();
        rig.server.hang = "/up/v0.8.2/update.wtfmpatch";
        auto updater = std::make_unique<LauncherUpdater>(nullptr, rig.config);
        updater->setMode(LauncherUpdateMode::Automatic);
        updater->check();
        QElapsedTimer clock;
        clock.start();
        while (!rig.asked("update.wtfmpatch") && clock.elapsed() < 20000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        const bool halfway = rig.asked("update.wtfmpatch") && readAll(rig.paths.staged()) == rig.midExe;
        updater.reset();
        check(halfway && !QFileInfo::exists(rig.paths.staged()) && readAll(rig.paths.exe) == rig.oldExe,
              "UP4.41 接力途中关掉启动器：还原到一半的程序删掉");
    }
}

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

void regionTests() {
    section("UP7 地区与线路顺序");
    check(parseCountryCode("fl=1\nip=1.2.3.4\nloc=CN\ncolo=HKG\n") == "CN", "UP7.1 Cloudflare 的 loc 认得出");
    check(parseCountryCode("{\"country_code\":\"us\",\"ip\":\"1.1.1.1\"}") == "US", "UP7.2 JSON 的 country_code 认得出");
    check(parseCountryCode(" cn\n") == "CN", "UP7.3 纯两位码认得出");
    check(parseCountryCode("<html>404</html>").isEmpty() && parseCountryCode("{\"ip\":\"1.1.1.1\"}").isEmpty() &&
              parseCountryCode("loc=CHN").isEmpty() && parseCountryCode("CHN").isEmpty() && parseCountryCode("").isEmpty(),
          "UP7.4 认不出的正文回空");

    const Source github{"https://github.com/o/r/releases/latest/download", "https://github.com/o/r/releases/download"};
    const Source gitee{"https://gitee.com/o/r/releases/download/update-channel", "https://gitee.com/o/r/releases/download",
                       true};
    const Source other{"https://example.com/a", "https://example.com/a"};
    const QList<Source> three = {github, gitee, other};
    check(orderSources(three, true).at(0).chinaMirror && orderSources(three, false).at(2).chinaMirror,
          "UP7.5 大陆线路按地区排到最前或最后");
    check(orderSources(three, true).at(1).manifestBase == github.manifestBase &&
              orderSources(three, false).at(0).manifestBase == github.manifestBase &&
              orderSources(three, false).at(1).manifestBase == other.manifestBase,
          "UP7.6 其余线路保持原来的相对顺序");

    // 两条线路各放一份同样的清单，探测地址也指向回环服务器：看它先问哪一条。
    const auto twoLines = [](Rig &rig) {
        rig.config.sources = {Source{rig.server.base("/gh"), rig.server.base("/gh")},
                              Source{rig.server.base("/cn"), rig.server.base("/cn"), true}};
        for (const QByteArray prefix : {QByteArray("/gh"), QByteArray("/cn")}) {
            rig.server.files[prefix + "/update.json"] = rig.server.files["/up/update.json"];
            rig.server.files[prefix + "/update.json.sig"] = rig.server.files["/up/update.json.sig"];
        }
        rig.config.regionProbeEndpoints = {QUrl(rig.server.base("/probe"))};
    };
    const auto firstManifest = [](const QByteArrayList &requests) {
        for (const QByteArray &path : requests)
            if (path.endsWith("/update.json")) return path;
        return QByteArray();
    };
    const auto probeCount = [](const QByteArrayList &requests) {
        return int(std::count_if(requests.begin(), requests.end(),
                                 [](const QByteArray &path) { return path == "/probe"; }));
    };
    {
        Rig rig;
        twoLines(rig);
        rig.server.files["/probe"] = "fl=1\nip=1.2.3.4\nloc=CN\n";
        LauncherUpdater updater(nullptr, rig.config);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Available) && firstManifest(rig.server.requests) == "/cn/update.json",
              "UP7.7 出口在大陆时先问大陆线路", show(updater.status()));
        const int probes = probeCount(rig.server.requests);
        updater.check();
        rig.settle(updater);
        check(probes == 1 && probeCount(rig.server.requests) == 1, "UP7.8 探测结果一个进程只问一次");
    }
    {
        Rig rig;
        twoLines(rig);
        rig.server.files["/probe"] = "{\"country_code\":\"US\"}";
        LauncherUpdater updater(nullptr, rig.config);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Available) && firstManifest(rig.server.requests) == "/gh/update.json",
              "UP7.9 出口不在大陆时先问 GitHub", show(updater.status()));
    }
    {
        Rig rig;
        twoLines(rig);
        rig.config.regionProbeFallbackChina = true;
        LauncherUpdater updater(nullptr, rig.config);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Available) && firstManifest(rig.server.requests) == "/cn/update.json",
              "UP7.10 探测全都不通时按兜底地区排线路", show(updater.status()));
    }
    {
        Rig rig;
        twoLines(rig);
        rig.config.regionProbeFallbackChina = false;
        LauncherUpdater updater(nullptr, rig.config);
        updater.check();
        rig.settle(updater);
        check(is(updater, UpdateState::Available) && firstManifest(rig.server.requests) == "/gh/update.json",
              "UP7.11 兜底地区不是大陆时保持原顺序", show(updater.status()));
    }
}

}  // namespace

void runLauncherUpdateTests() {
    signatureTests();
    manifestTests();
    patchTests();
    flowTests();
    relayTests();
    installTests();
    selfCheckTests();
    regionTests();
}
