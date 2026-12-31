/**
 * @file ItemIcons.cpp
 * @brief ItemIcons 的实现：自带的 zip 读取 + 模型合并 + 一个软光栅化的小渲染器。
 *
 * 三件事分得清楚：
 * 1. `Archive` / `JarSet`：**进程内**读 zip（中央目录 + raw deflate 解压），一个 jar 在一次
 *    render() 里只打开一次。仓库别处读 jar 走 ZipUtil（每次另起一个 PowerShell 进程），
 *    那条路一趟几十到几百毫秒，画二十来个图标就是几秒，所以这里自己读。
 *    解压用的是这份文件里的 `inflateRaw()`（RFC 1951 的裸 deflate），不引 zlib：
 *    ZipUtil.hpp 文件头那条"项目没有解压库"的约定不动。
 * 2. 模型：找 `assets/<ns>/items/<path>.json`（1.21.4 起）或 `assets/<ns>/models/item/<path>.json`，
 *    沿 `parent` 往上合并 `textures` / `elements` / `display`，`#变量` 解到底。
 * 3. 画：平面物品按 `layer0`、`layer1`… 叠；带 `elements` 的按六个面正交投影，远的先画。
 */
#include "ItemIcons.hpp"

#include "download/ResourceCatalog.hpp"
#include "manage/InstanceFiles.hpp"
#include "util/AppPaths.hpp"
#include "util/ImageDecode.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace ItemIcons {
namespace {

/// 单个 zip 条目解压后的上限（任务给的数是 4 MiB）：模型 JSON 与贴图都到不了这么大，
/// 超了按"读不了"处理，等于跳过这一个物品。
constexpr qint64 kMaxEntryBytes = 4 * 1024 * 1024;
/// 父级链的深度上限：手写错的模型可以首尾相接成环。
constexpr int kMaxParentDepth = 32;
/// 图标边长上限：再大就不是"物品栏里的样子"了，也免得一次调用把内存吃光。
constexpr int kMaxIconSize = 512;

// ---------------------------------------------------------------------------
// 裸 deflate（RFC 1951）。puff 那一套：按位读、建规范 Huffman 表、逐符号解。
// ---------------------------------------------------------------------------

struct BitReader {
    const uchar *data = nullptr;
    qint64 size = 0;
    qint64 pos = 0;
    quint32 buffer = 0;
    int count = 0;
    bool error = false;
};

int nextBit(BitReader &b) {
    if (b.count == 0) {
        if (b.pos >= b.size) {
            b.error = true;
            return 0;
        }
        b.buffer = b.data[b.pos++];
        b.count = 8;
    }
    const int bit = int(b.buffer & 1u);
    b.buffer >>= 1;
    --b.count;
    return bit;
}

int readBits(BitReader &b, int n) {
    int value = 0;
    for (int i = 0; i < n; ++i) {
        value |= nextBit(b) << i;
    }
    return value;
}

struct HuffTable {
    short count[16] = {};
    int symbol[288] = {};
};

bool buildHuffman(HuffTable &table, const short *lengths, int count) {
    for (int i = 0; i < 16; ++i) {
        table.count[i] = 0;
    }
    for (int i = 0; i < count; ++i) {
        if (lengths[i] < 0 || lengths[i] > 15) {
            return false;
        }
        ++table.count[lengths[i]];
    }
    if (table.count[0] == count) {
        return true;  // 一张空表：没有码，正常（不用距离码的块就这样）
    }
    int left = 1;
    for (int len = 1; len <= 15; ++len) {
        left <<= 1;
        left -= table.count[len];
        if (left < 0) {
            return false;  // 码过满了，这串字节不是 deflate
        }
    }
    short offsets[16] = {};
    for (int len = 1; len < 15; ++len) {
        offsets[len + 1] = short(offsets[len] + table.count[len]);
    }
    for (int symbol = 0; symbol < count; ++symbol) {
        if (lengths[symbol] != 0) {
            table.symbol[offsets[lengths[symbol]]++] = symbol;
        }
    }
    return true;
}

int decodeSymbol(BitReader &b, const HuffTable &table) {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= 15; ++len) {
        code |= nextBit(b);
        const int count = table.count[len];
        if (code - count < first) {
            return table.symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    b.error = true;
    return -1;
}

bool inflateRaw(const QByteArray &input, QByteArray *output, qint64 expected, qint64 limit) {
    output->clear();
    if (expected > limit) {
        return false;
    }
    output->reserve(int(expected));
    BitReader bits;
    bits.data = reinterpret_cast<const uchar *>(input.constData());
    bits.size = input.size();
    bool last = false;
    while (!last && !bits.error) {
        last = nextBit(bits) != 0;
        const int type = readBits(bits, 2);
        if (type == 0) {
            // 存储块：先补齐到字节边界
            bits.count = 0;
            bits.buffer = 0;
            if (bits.pos + 4 > bits.size) {
                return false;
            }
            const int length = bits.data[bits.pos] | (bits.data[bits.pos + 1] << 8);
            const int complement = bits.data[bits.pos + 2] | (bits.data[bits.pos + 3] << 8);
            bits.pos += 4;
            if ((length ^ 0xffff) != complement || bits.pos + length > bits.size) {
                return false;
            }
            if (output->size() + length > limit) {
                return false;
            }
            output->append(reinterpret_cast<const char *>(bits.data + bits.pos), length);
            bits.pos += length;
            continue;
        }
        HuffTable literals;
        HuffTable distances;
        if (type == 1) {
            short lengths[288];
            for (int i = 0; i < 144; ++i) lengths[i] = 8;
            for (int i = 144; i < 256; ++i) lengths[i] = 9;
            for (int i = 256; i < 280; ++i) lengths[i] = 7;
            for (int i = 280; i < 288; ++i) lengths[i] = 8;
            short distanceLengths[30];
            for (int i = 0; i < 30; ++i) distanceLengths[i] = 5;
            if (!buildHuffman(literals, lengths, 288) ||
                !buildHuffman(distances, distanceLengths, 30)) {
                return false;
            }
        } else if (type == 2) {
            static const int order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                          11, 4,  12, 3, 13, 2, 14, 1, 15};
            const int literalCount = readBits(bits, 5) + 257;
            const int distanceCount = readBits(bits, 5) + 1;
            const int codeCount = readBits(bits, 4) + 4;
            if (literalCount > 286 || distanceCount > 30) {
                return false;
            }
            short codeLengths[19] = {};
            for (int i = 0; i < codeCount; ++i) {
                codeLengths[order[i]] = short(readBits(bits, 3));
            }
            HuffTable codes;
            if (!buildHuffman(codes, codeLengths, 19)) {
                return false;
            }
            short lengths[286 + 30] = {};
            const int total = literalCount + distanceCount;
            int index = 0;
            while (index < total) {
                const int symbol = decodeSymbol(bits, codes);
                if (symbol < 0) {
                    return false;
                }
                if (symbol < 16) {
                    lengths[index++] = short(symbol);
                    continue;
                }
                int value = 0;
                int repeat = 0;
                if (symbol == 16) {
                    if (index == 0) {
                        return false;
                    }
                    value = lengths[index - 1];
                    repeat = 3 + readBits(bits, 2);
                } else if (symbol == 17) {
                    repeat = 3 + readBits(bits, 3);
                } else {
                    repeat = 11 + readBits(bits, 7);
                }
                if (index + repeat > total) {
                    return false;
                }
                while (repeat-- > 0) {
                    lengths[index++] = short(value);
                }
            }
            if (lengths[256] == 0) {
                return false;  // 没有结束码
            }
            if (!buildHuffman(literals, lengths, literalCount) ||
                !buildHuffman(distances, lengths + literalCount, distanceCount)) {
                return false;
            }
        } else {
            return false;  // BTYPE=3 是保留值
        }
        for (;;) {
            const int symbol = decodeSymbol(bits, literals);
            if (symbol < 0) {
                return false;
            }
            if (symbol < 256) {
                if (output->size() >= limit) {
                    return false;
                }
                output->append(char(symbol));
                continue;
            }
            if (symbol == 256) {
                break;
            }
            static const int kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,
                                                15, 17, 19, 23, 27, 31, 35, 43, 51,  59,
                                                67, 83, 99, 115, 131, 163, 195, 227, 258};
            static const int kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
            const int lengthIndex = symbol - 257;
            if (lengthIndex >= 29) {
                return false;
            }
            const int length = kLengthBase[lengthIndex] + readBits(bits, kLengthExtra[lengthIndex]);
            const int distanceSymbol = decodeSymbol(bits, distances);
            if (distanceSymbol < 0 || distanceSymbol >= 30) {
                return false;
            }
            static const int kDistanceBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,
                                                  17,   25,   33,   49,   65,   97,    129,   193,
                                                  257,  385,  513,  769,  1025, 1537,  2049,  3073,
                                                  4097, 6145, 8193, 12289, 16385, 24577};
            static const int kDistanceExtra[30] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                   4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                   9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
            const int distance =
                kDistanceBase[distanceSymbol] + readBits(bits, kDistanceExtra[distanceSymbol]);
            if (distance > output->size()) {
                return false;
            }
            if (output->size() + length > limit) {
                return false;
            }
            const int from = int(output->size()) - distance;
            for (int i = 0; i < length; ++i) {
                output->append(output->at(from + i));
            }
        }
    }
    return !bits.error;
}

// ---------------------------------------------------------------------------
// 读 zip：只认中央目录 + 单条解压，够画图标用。
// ---------------------------------------------------------------------------

quint16 readLe16(const QByteArray &bytes, int at) {
    return quint16(uchar(bytes.at(at)) | (uchar(bytes.at(at + 1)) << 8));
}

quint32 readLe32(const QByteArray &bytes, int at) {
    return quint32(uchar(bytes.at(at))) | (quint32(uchar(bytes.at(at + 1))) << 8) |
           (quint32(uchar(bytes.at(at + 2))) << 16) | (quint32(uchar(bytes.at(at + 3))) << 24);
}

struct ZipEntry {
    quint16 method = 0;
    quint32 compressed = 0;
    quint32 uncompressed = 0;
    quint32 localOffset = 0;
};

/// 一份 jar。第一次要用时才打开（打开 = 读中央目录），之后同一份不再碰盘的开头。
class Archive {
public:
    explicit Archive(QString path) : m_path(std::move(path)), m_file(m_path) {}

    /// 这个归档里有没有这一条；有就把它解出来（超过 4 MiB、坏了、加密都不算有）。
    bool read(const QString &name, QByteArray *out) {
        ensureOpen();
        if (!m_ok) {
            return false;
        }
        const ZipEntry *entry = lookup(name);
        if (entry == nullptr || entry->uncompressed > quint32(kMaxEntryBytes)) {
            return false;
        }
        if (!m_file.seek(qint64(entry->localOffset))) {
            return false;
        }
        const QByteArray header = m_file.read(30);
        if (header.size() != 30 || readLe32(header, 0) != 0x04034b50u) {
            return false;
        }
        const qint64 dataAt = qint64(entry->localOffset) + 30 + readLe16(header, 26) +
                              readLe16(header, 28);
        if (!m_file.seek(dataAt)) {
            return false;
        }
        const QByteArray compressed = m_file.read(qint64(entry->compressed));
        if (compressed.size() != qint64(entry->compressed)) {
            return false;
        }
        if (entry->method == 0) {
            *out = compressed;
            return true;
        }
        if (entry->method == 8) {
            return inflateRaw(compressed, out, qint64(entry->uncompressed), kMaxEntryBytes);
        }
        return false;  // 别的压缩方式（加密、LZMA…）不认
    }

private:
    void ensureOpen() {
        if (m_open) {
            return;
        }
        m_open = true;
        m_ok = open();
    }

    bool open() {
        if (!m_file.open(QIODevice::ReadOnly)) {
            return false;
        }
        const qint64 size = m_file.size();
        if (size < 22) {
            return false;
        }
        const qint64 tailLength = std::min<qint64>(size, 66000);
        if (!m_file.seek(size - tailLength)) {
            return false;
        }
        const QByteArray tail = m_file.read(tailLength);
        int eocd = -1;
        for (int i = tail.size() - 22; i >= 0; --i) {
            if (readLe32(tail, i) == 0x06054b50u) {
                eocd = i;
                break;
            }
        }
        if (eocd < 0) {
            return false;
        }
        const int entries = readLe16(tail, eocd + 10);
        const quint32 directorySize = readLe32(tail, eocd + 12);
        const quint32 directoryOffset = readLe32(tail, eocd + 16);
        // ZIP64（条目数是 0xFFFF / 偏移是 0xFFFFFFFF）不认：那种包一定是几十万个条目的大包，
        // 里面不会有我们要的东西。
        if (entries == 0xffff || directorySize == 0xffffffffu || directoryOffset == 0xffffffffu) {
            return false;
        }
        if (qint64(directoryOffset) + qint64(directorySize) > size) {
            return false;
        }
        if (!m_file.seek(qint64(directoryOffset))) {
            return false;
        }
        const QByteArray directory = m_file.read(qint64(directorySize));
        if (directory.size() != qint64(directorySize)) {
            return false;
        }
        int at = 0;
        for (int i = 0; i < entries; ++i) {
            if (at + 46 > directory.size() || readLe32(directory, at) != 0x02014b50u) {
                break;
            }
            const int nameLength = readLe16(directory, at + 28);
            const int extraLength = readLe16(directory, at + 30);
            const int commentLength = readLe16(directory, at + 32);
            if (at + 46 + nameLength > directory.size()) {
                break;
            }
            const QString name = QString::fromUtf8(directory.constData() + at + 46, nameLength);
            ZipEntry entry;
            entry.method = readLe16(directory, at + 10);
            entry.compressed = readLe32(directory, at + 20);
            entry.uncompressed = readLe32(directory, at + 24);
            entry.localOffset = readLe32(directory, at + 42);
            if (!name.endsWith(QLatin1Char('/')) && !name.isEmpty()) {
                if (!m_entries.contains(name)) {
                    m_entries.insert(name, entry);
                    m_byLower.insert(name.toLower(), name);
                }
            }
            at += 46 + nameLength + extraLength + commentLength;
        }
        return !m_entries.isEmpty();
    }

    const ZipEntry *lookup(const QString &name) const {
        const auto exact = m_entries.constFind(name);
        if (exact != m_entries.cend()) {
            return &exact.value();
        }
        // zip 的条目名区分大小写，而资源路径在所有版本里都是小写；模组自己改过大小写的那几份
        // 照样认（和 ZipUtil 里"找不到再不区分大小写找一遍"同一个做法）。
        const auto lower = m_byLower.constFind(name.toLower());
        if (lower == m_byLower.cend()) {
            return nullptr;
        }
        const auto again = m_entries.constFind(lower.value());
        return again == m_entries.cend() ? nullptr : &again.value();
    }

    QString m_path;
    QFile m_file;
    bool m_open = false;
    bool m_ok = false;
    QHash<QString, ZipEntry> m_entries;
    QHash<QString, QString> m_byLower;
};

/// 一次 render() 的 jar 集合：按给定顺序找，每份只打开一次。
class JarSet {
public:
    explicit JarSet(const QStringList &paths) {
        m_archives.reserve(size_t(paths.size()));
        for (const QString &path : paths) {
            if (!path.trimmed().isEmpty()) {
                m_archives.push_back(std::make_unique<Archive>(path));
            }
        }
    }

    bool read(const QString &name, QByteArray *out) {
        for (const std::unique_ptr<Archive> &archive : m_archives) {
            if (archive->read(name, out)) {
                return true;
            }
        }
        return false;
    }

private:
    std::vector<std::unique_ptr<Archive>> m_archives;
};

// ---------------------------------------------------------------------------
// 标识符与 JSON 小工具
// ---------------------------------------------------------------------------

/// `mymod:thing/x` → (mymod, thing/x)；不写命名空间时是 minecraft。
bool splitId(const QString &raw, QString *nameSpace, QString *path) {
    const QString id = raw.trimmed();
    if (id.isEmpty()) {
        return false;
    }
    const int colon = id.indexOf(QLatin1Char(':'));
    const QString left = colon < 0 ? QStringLiteral("minecraft") : id.left(colon);
    const QString right = colon < 0 ? id : id.mid(colon + 1);
    if (left.isEmpty() || right.isEmpty() || right.contains(QLatin1String("..")) ||
        right.contains(QLatin1Char('\\'))) {
        return false;
    }
    *nameSpace = left;
    *path = right;
    return true;
}

QString joinId(const QString &nameSpace, const QString &path) {
    return nameSpace + QLatin1Char(':') + path;
}

void readVec3(const QJsonValue &value, double *out) {
    const QJsonArray array = value.toArray();
    if (array.size() != 3) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        out[i] = array.at(i).toDouble(out[i]);
    }
}

// ---------------------------------------------------------------------------
// 模型：items 定义、父级链、textures / elements / display 合并
// ---------------------------------------------------------------------------

/// 老版本（没有 `items/` 定义的那几档）认得的染色表。
///
/// 只放草方块、草、蕨、藤蔓、睡莲和各种树叶这几样，取原版默认颜色；表外的物品一律不染。
/// 1.21.4 起颜色写在 `items` 定义的 `tints` 里，不走这张表。
int legacyTint(const QString &nameSpace, const QString &path) {
    if (nameSpace != QLatin1String("minecraft")) {
        return -1;
    }
    static const QHash<QString, int> table = {
        {QStringLiteral("grass_block"), 0x7CBD6B},
        {QStringLiteral("grass"), 0x7CBD6B},
        {QStringLiteral("fern"), 0x7CBD6B},
        {QStringLiteral("tall_grass"), 0x7CBD6B},
        {QStringLiteral("vine"), 0x48B518},
        {QStringLiteral("lily_pad"), 0x208030},
        {QStringLiteral("oak_leaves"), 0x48B518},
        {QStringLiteral("jungle_leaves"), 0x48B518},
        {QStringLiteral("acacia_leaves"), 0x48B518},
        {QStringLiteral("dark_oak_leaves"), 0x48B518},
        {QStringLiteral("mangrove_leaves"), 0x48B518},
        {QStringLiteral("azalea_leaves"), 0x48B518},
        {QStringLiteral("flowering_azalea_leaves"), 0x48B518},
        {QStringLiteral("birch_leaves"), 0x80A755},
        {QStringLiteral("spruce_leaves"), 0x619961},
    };
    return table.value(path, -1);
}

/// `tints` 那一串数组 → 颜色（-1 = 这一层不染）。
///
/// 认三种：`constant` 用 `value`；`grass` 用 0x7CBD6B；其余有 `default` 就用它。
/// 颜色在原版 JSON 里是带 alpha 的 32 位写法，**可以是负数**（0xFF48B518 就写成 -12012264），
/// 所以"这一层不染"只能另拿一个布尔记，不能拿负号当哨兵。
QVector<int> parseTints(const QJsonArray &array) {
    QVector<int> tints;
    for (const QJsonValue &value : array) {
        const QJsonObject source = value.toObject();
        const QString type = source.value(QStringLiteral("type")).toString();
        qint64 color = 0;
        bool haveColor = false;
        if (type == QLatin1String("minecraft:constant") &&
            source.value(QStringLiteral("value")).isDouble()) {
            color = source.value(QStringLiteral("value")).toInteger();
            haveColor = true;
        } else if (type == QLatin1String("minecraft:grass")) {
            color = 0x7CBD6B;
            haveColor = true;
        } else if (source.value(QStringLiteral("default")).isDouble()) {
            color = source.value(QStringLiteral("default")).toInteger();
            haveColor = true;
        }
        tints.append(haveColor ? int(quint32(color) & 0xFFFFFFu) : -1);
    }
    return tints;
}

// ---------------------------------------------------------------------------
// composite 的 transformation（模型空间的仿射变换，平移单位是"格"）
// ---------------------------------------------------------------------------

struct Matrix4 {
    double m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
};

Matrix4 multiplyMatrix(const Matrix4 &left, const Matrix4 &right) {
    Matrix4 out;
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += left.m[row][k] * right.m[k][column];
            }
            out.m[row][column] = sum;
        }
    }
    return out;
}

/// 四元数（xyzw）→ 旋转矩阵。
Matrix4 quaternionMatrix(const double q[4]) {
    const double x = q[0];
    const double y = q[1];
    const double z = q[2];
    const double w = q[3];
    Matrix4 out;
    out.m[0][0] = 1.0 - 2.0 * (y * y + z * z);
    out.m[0][1] = 2.0 * (x * y - z * w);
    out.m[0][2] = 2.0 * (x * z + y * w);
    out.m[1][0] = 2.0 * (x * y + z * w);
    out.m[1][1] = 1.0 - 2.0 * (x * x + z * z);
    out.m[1][2] = 2.0 * (y * z - x * w);
    out.m[2][0] = 2.0 * (x * z - y * w);
    out.m[2][1] = 2.0 * (y * z + x * w);
    out.m[2][2] = 1.0 - 2.0 * (x * x + y * y);
    return out;
}

struct ModelTransform {
    Matrix4 matrix;
    bool identity = true;
};

/// 一条 `transformation`：16 个数的矩阵（行主序），或者
/// `left_rotation` / `scale` / `right_rotation` / `translation` 四件套（四元数是 xyzw）。
ModelTransform parseTransform(const QJsonValue &value) {
    ModelTransform transform;
    if (value.isArray()) {
        const QJsonArray array = value.toArray();
        if (array.size() == 16) {
            for (int row = 0; row < 4; ++row) {
                for (int column = 0; column < 4; ++column) {
                    transform.matrix.m[row][column] =
                        array.at(row * 4 + column).toDouble(row == column ? 1.0 : 0.0);
                }
            }
            transform.identity = false;
        }
        return transform;
    }
    if (!value.isObject()) {
        return transform;
    }
    const QJsonObject object = value.toObject();
    if (object.isEmpty()) {
        return transform;
    }
    double left[4] = {0.0, 0.0, 0.0, 1.0};
    double right[4] = {0.0, 0.0, 0.0, 1.0};
    double scale[3] = {1.0, 1.0, 1.0};
    double translation[3] = {0.0, 0.0, 0.0};
    const QJsonArray leftArray = object.value(QStringLiteral("left_rotation")).toArray();
    const QJsonArray rightArray = object.value(QStringLiteral("right_rotation")).toArray();
    for (int i = 0; i < 4 && i < leftArray.size(); ++i) {
        left[i] = leftArray.at(i).toDouble(left[i]);
    }
    for (int i = 0; i < 4 && i < rightArray.size(); ++i) {
        right[i] = rightArray.at(i).toDouble(right[i]);
    }
    readVec3(object.value(QStringLiteral("scale")), scale);
    readVec3(object.value(QStringLiteral("translation")), translation);
    Matrix4 scaling;
    for (int i = 0; i < 3; ++i) {
        scaling.m[i][i] = scale[i];
    }
    Matrix4 matrix = multiplyMatrix(quaternionMatrix(left), scaling);
    matrix = multiplyMatrix(matrix, quaternionMatrix(right));
    Matrix4 shift;
    for (int i = 0; i < 3; ++i) {
        shift.m[i][3] = translation[i];
    }
    transform.matrix = multiplyMatrix(shift, matrix);
    transform.identity = false;
    return transform;
}

ModelTransform composeTransform(const ModelTransform &outer, const ModelTransform &inner) {
    if (outer.identity) {
        return inner;
    }
    ModelTransform out;
    out.matrix = multiplyMatrix(outer.matrix, inner.matrix);
    out.identity = false;
    return out;
}

/// 把一个要画的模型列出来：模型 id 加它在模型空间里的变换（composite 的那条 `transformation`）。
struct ItemPlan {
    QStringList modelIds;
    QVector<ModelTransform> transforms;
    QVector<int> tints;      ///< -1 = 这一层不染
    bool haveTints = false;
    bool chest = false;      ///< 箱子那三件：走手写的元素表
    QString chestTexture;    ///< entity/chest/<这个名字>
    QString chestBase;       ///< 拿它的 display（26.2 是 `special.base`）
};

/// 把 `items` 定义里的模型树摊开：`composite` 有几个子模型就出几条，别的类型只出一条
/// （有 `fallback` 先走 `fallback`，其余按字段名顺序找第一个）。`special` 里只认箱子，
/// 别的（床、盾、旗帜、头颅）返回 false —— composite 里有一条画不出来，整件物品就不画。
///
/// NOTE: 每个节点自己的 `transformation` **只在进这个函数时算一次**（`own`），往下传的是
/// 已经算好的累计值：`composite` 循环里再解析一遍子节点的 `transformation`，子节点如果是
/// `minecraft:model`，那份变换就会被叠两次（26.2 的床尾本来挪 1 格，画成了 2 格）。
bool collectItemModels(const QJsonObject &node, const ModelTransform &inherited, ItemPlan *plan,
                       int depth) {
    if (node.isEmpty() || depth > 16) {
        return false;
    }
    const ModelTransform own =
        composeTransform(inherited, parseTransform(node.value(QStringLiteral("transformation"))));
    const QString type = node.value(QStringLiteral("type")).toString();
    if (type == QLatin1String("minecraft:model")) {
        const QString model = node.value(QStringLiteral("model")).toString();
        if (model.isEmpty()) {
            return false;
        }
        plan->modelIds.append(model);
        plan->transforms.append(own);
        if (!plan->haveTints) {
            plan->tints = parseTints(node.value(QStringLiteral("tints")).toArray());
            plan->haveTints = true;
        }
        return true;
    }
    if (type == QLatin1String("minecraft:composite")) {
        const QJsonArray models = node.value(QStringLiteral("models")).toArray();
        if (models.isEmpty()) {
            return false;
        }
        const int before = plan->modelIds.size();
        for (const QJsonValue &child : models) {
            if (!collectItemModels(child.toObject(), own, plan, depth + 1)) {
                plan->modelIds.resize(before);  // 一条画不出来就整件不画
                plan->transforms.resize(before);
                return false;
            }
        }
        return plan->modelIds.size() > before;
    }
    if (type == QLatin1String("minecraft:special")) {
        const QJsonObject model = node.value(QStringLiteral("model")).toObject();
        if (model.value(QStringLiteral("type")).toString() != QLatin1String("minecraft:chest")) {
            return false;
        }
        QString texture = model.value(QStringLiteral("texture")).toString();
        if (texture.startsWith(QLatin1String("minecraft:"))) {
            texture = texture.mid(10);
        }
        if (texture.isEmpty() || texture == QLatin1String("christmas")) {
            texture = QStringLiteral("normal");
        }
        plan->chest = true;
        plan->chestTexture = texture;
        plan->chestBase = node.value(QStringLiteral("base")).toString();
        return true;
    }
    if (node.value(QStringLiteral("fallback")).isObject() &&
        collectItemModels(node.value(QStringLiteral("fallback")).toObject(), own, plan, depth + 1)) {
        return true;
    }
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.key() == QLatin1String("fallback")) {
            continue;
        }
        if (it.value().isObject()) {
            if (collectItemModels(it.value().toObject(), own, plan, depth + 1)) {
                return true;
            }
        } else if (it.value().isArray()) {
            const QJsonArray array = it.value().toArray();
            for (const QJsonValue &value : array) {
                if (value.isObject() && collectItemModels(value.toObject(), own, plan, depth + 1)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/// `display.gui` 的变换。缺省值是方块模型的常规值（`block/block` 里那一份）。
struct Display {
    double rotation[3] = {30.0, 225.0, 0.0};
    double translation[3] = {0.0, 0.0, 0.0};
    double scale[3] = {0.625, 0.625, 0.625};
};

/// 只覆盖这份 JSON 里写了的字段：子模型的 `gui` 常常只改 `rotation`。
void applyGuiDisplay(const QJsonObject &gui, Display *display) {
    if (gui.value(QStringLiteral("rotation")).isArray()) {
        readVec3(gui.value(QStringLiteral("rotation")), display->rotation);
    }
    if (gui.value(QStringLiteral("translation")).isArray()) {
        readVec3(gui.value(QStringLiteral("translation")), display->translation);
    }
    if (gui.value(QStringLiteral("scale")).isArray()) {
        readVec3(gui.value(QStringLiteral("scale")), display->scale);
    }
}

struct ResolvedModel {
    QHash<QString, QString> textures;  ///< 合并后的原始值（`#变量` 还没解）
    QJsonArray elements;
    bool hasElements = false;
    Display display;
    bool flat = false;                 ///< 父级链走到了 item/generated / builtin/generated
    bool entityModel = false;          ///< 父级链撞上 builtin/entity：箱子以外都画不出来
    QVector<int> tints;                ///< -1 = 这一层不染
};

/// 沿 `parent` 把一条模型链收齐并合并 textures / elements / display。
/// 返回 false = JSON 坏了（这一条用不了）。
bool resolveModelChain(JarSet &jars, const QString &modelId, ResolvedModel *model) {
    QList<QJsonObject> chain;
    QSet<QString> seen;
    QString current = modelId;
    for (int depth = 0; depth < kMaxParentDepth; ++depth) {
        QString modelSpace;
        QString modelPath;
        if (!splitId(current, &modelSpace, &modelPath)) {
            break;
        }
        const QString id = joinId(modelSpace, modelPath);
        if (seen.contains(id)) {
            break;  // 父级成环
        }
        seen.insert(id);
        if (id == QLatin1String("minecraft:builtin/generated") ||
            id == QLatin1String("minecraft:item/generated")) {
            model->flat = true;
            break;
        }
        if (id == QLatin1String("minecraft:builtin/entity")) {
            model->entityModel = true;
            break;
        }
        QByteArray json;
        if (!jars.read(QStringLiteral("assets/%1/models/%2.json").arg(modelSpace, modelPath), &json)) {
            break;  // 父级缺了：拿手上这些画，画不出来再说
        }
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(json, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            return false;
        }
        const QJsonObject object = document.object();
        chain.append(object);
        const QString parent = object.value(QStringLiteral("parent")).toString();
        if (parent.isEmpty()) {
            break;
        }
        current = parent;
    }

    // 合并：root → leaf（子覆盖父）
    for (int i = chain.size() - 1; i >= 0; --i) {
        const QJsonObject &object = chain.at(i);
        const QJsonObject textures = object.value(QStringLiteral("textures")).toObject();
        for (auto it = textures.begin(); it != textures.end(); ++it) {
            // 值有两种写法：`"minecraft:block/stone"`，或者 1.21.6 起那种对象
            // `{"sprite":"minecraft:block/glass","force_translucent":true}`（玻璃、冰这一类）。
            if (it.value().isString()) {
                model->textures.insert(it.key(), it.value().toString());
            } else if (it.value().isObject()) {
                const QJsonValue sprite = it.value().toObject().value(QStringLiteral("sprite"));
                if (sprite.isString()) {
                    model->textures.insert(it.key(), sprite.toString());
                }
            }
        }
        if (object.value(QStringLiteral("elements")).isArray()) {
            model->elements = object.value(QStringLiteral("elements")).toArray();
            model->hasElements = true;
        }
        const QJsonObject display = object.value(QStringLiteral("display")).toObject();
        if (display.value(QStringLiteral("gui")).isObject()) {
            applyGuiDisplay(display.value(QStringLiteral("gui")).toObject(), &model->display);
        }
    }
    return true;
}

/// 一个物品怎么画：1.21.4 起看 `items` 定义，老格式看 `models/item`。
bool resolveItemPlan(JarSet &jars, const QString &itemId, ItemPlan *plan) {
    QString nameSpace;
    QString path;
    if (!splitId(itemId, &nameSpace, &path)) {
        return false;
    }
    QByteArray bytes;
    if (jars.read(QStringLiteral("assets/%1/items/%2.json").arg(nameSpace, path), &bytes)) {
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            return false;
        }
        const QJsonObject node = document.object().value(QStringLiteral("model")).toObject();
        if (node.isEmpty()) {
            return false;
        }
        return collectItemModels(node, ModelTransform(), plan, 0);
    }
    // 老格式：没有 items 定义，模型就是 item/<path>
    plan->modelIds.append(joinId(nameSpace, QStringLiteral("item/") + path));
    plan->transforms.append(ModelTransform());
    if (nameSpace == QLatin1String("minecraft")) {
        const int legacy = legacyTint(nameSpace, path);
        if (legacy >= 0) {
            plan->tints.append(legacy);
        }
        // 1.20.1 的箱子是 `builtin/entity`：模型链里读不到元素，走手写的那份元素表。
        if (path == QLatin1String("chest") || path == QLatin1String("trapped_chest") ||
            path == QLatin1String("ender_chest")) {
            plan->chest = true;
            plan->chestTexture = path == QLatin1String("chest")  ? QStringLiteral("normal")
                                 : path == QLatin1String("trapped_chest") ? QStringLiteral("trapped")
                                                                          : QStringLiteral("ender");
        }
    }
    return true;
}

/// `#变量` 一路解到底。解不出来（环、缺键）返回空串。
QString resolveTextureRef(const QHash<QString, QString> &textures, const QString &reference) {
    QString value = reference;
    for (int hop = 0; hop < 16; ++hop) {
        if (!value.startsWith(QLatin1Char('#'))) {
            return value;
        }
        const QString key = value.mid(1);
        if (!textures.contains(key)) {
            return {};
        }
        value = textures.value(key);
    }
    return {};
}

/// 贴图 ID → 图。动画（高大于宽）只取最上面一帧。
QImage loadTexture(JarSet &jars, const QString &textureId) {
    QString nameSpace;
    QString path;
    if (!splitId(textureId, &nameSpace, &path)) {
        return {};
    }
    QByteArray bytes;
    if (!jars.read(QStringLiteral("assets/%1/textures/%2.png").arg(nameSpace, path), &bytes)) {
        return {};
    }
    QImage image = ImageDecode::decode(bytes);
    if (image.isNull()) {
        return {};
    }
    if (image.format() != QImage::Format_ARGB32) {
        image = image.convertToFormat(QImage::Format_ARGB32);
    }
    if (image.height() > image.width()) {
        image = image.copy(0, 0, image.width(), image.width());
    }
    return image;
}

QImage textureImage(JarSet &jars, const QString &textureId, QHash<QString, QImage> &cache) {
    const auto found = cache.constFind(textureId);
    if (found != cache.cend()) {
        return found.value();  // 空图也缓存：同一个缺贴图不再重读一次
    }
    const QImage image = loadTexture(jars, textureId);
    cache.insert(textureId, image);
    return image;
}

// ---------------------------------------------------------------------------
// 画：公共的像素混合
// ---------------------------------------------------------------------------

/// 一个像素的 source-over（画布是 ARGB32 直存 alpha）。
inline void blendPixel(QRgb &destination, int red, int green, int blue, int alpha) {
    if (alpha <= 0) {
        return;
    }
    if (alpha >= 255) {
        destination = qRgba(red, green, blue, 255);
        return;
    }
    const int backAlpha = qAlpha(destination);
    const int scaledBack = backAlpha * (255 - alpha) / 255;
    const int outAlpha = alpha + scaledBack;
    if (outAlpha <= 0) {
        destination = 0;
        return;
    }
    const int r = (red * alpha + qRed(destination) * scaledBack) / outAlpha;
    const int g = (green * alpha + qGreen(destination) * scaledBack) / outAlpha;
    const int b = (blue * alpha + qBlue(destination) * scaledBack) / outAlpha;
    destination = qRgba(r, g, b, outAlpha);
}

inline int tintChannel(int value, int tint, int channel) {
    if (tint < 0) {
        return value;
    }
    const int factor = (tint >> channel) & 0xFF;
    return (value * factor + 127) / 255;
}

// ---------------------------------------------------------------------------
// 画：平面物品（layer0、layer1… 依次叠）
// ---------------------------------------------------------------------------

void drawLayer(QImage &canvas, const QImage &texture, int tint) {
    const int size = canvas.width();
    const int width = texture.width();
    const int height = texture.height();
    for (int y = 0; y < size; ++y) {
        const int sourceY = int(qint64(y) * height / size);
        QRgb *line = reinterpret_cast<QRgb *>(canvas.scanLine(y));
        const QRgb *source =
            reinterpret_cast<const QRgb *>(texture.constScanLine(qBound(0, sourceY, height - 1)));
        for (int x = 0; x < size; ++x) {
            const int sourceX = int(qint64(x) * width / size);
            const QRgb pixel = source[qBound(0, sourceX, width - 1)];
            blendPixel(line[x], tintChannel(qRed(pixel), tint, 16), tintChannel(qGreen(pixel), tint, 8),
                       tintChannel(qBlue(pixel), tint, 0), qAlpha(pixel));
        }
    }
}

QImage renderLayers(JarSet &jars, const ResolvedModel &model, int size,
                    QHash<QString, QImage> &textureCache) {
    QList<QPair<int, QString>> layers;
    for (auto it = model.textures.begin(); it != model.textures.end(); ++it) {
        if (!it.key().startsWith(QLatin1String("layer"))) {
            continue;
        }
        bool ok = false;
        const int index = it.key().mid(5).toInt(&ok);
        if (!ok || index < 0) {
            continue;
        }
        layers.append({index, it.value()});
    }
    if (layers.isEmpty()) {
        return {};
    }
    std::sort(layers.begin(), layers.end(),
              [](const QPair<int, QString> &left, const QPair<int, QString> &right) {
                  return left.first < right.first;
              });

    QImage canvas(size, size, QImage::Format_ARGB32);
    canvas.fill(0);
    bool painted = false;
    for (const QPair<int, QString> &layer : layers) {
        const int index = layer.first;
        if (index >= 16) {
            continue;  // layer16 之后不是原版写法
        }
        const QString textureId = resolveTextureRef(model.textures, layer.second);
        if (textureId.isEmpty()) {
            return {};  // 贴图引用解不开
        }
        const QImage texture = textureImage(jars, textureId, textureCache);
        if (texture.isNull()) {
            return {};  // 贴图缺了：这个物品画不出来
        }
        drawLayer(canvas, texture, index < model.tints.size() ? model.tints.at(index) : -1);
        painted = true;
    }
    return painted ? canvas : QImage();
}

// ---------------------------------------------------------------------------
// 画：带 elements 的方块模型
// ---------------------------------------------------------------------------

struct ElementRotation {
    bool enabled = false;
    double origin[3] = {0.0, 0.0, 0.0};
    QChar axis = QLatin1Char('y');
    double angle = 0.0;
    bool rescale = false;
};

/// 元素自己的 `rotation`：绕 origin 按右手方向转，`rescale` 把垂直于转轴的两轴放大 1/cos。
void rotateElement(const ElementRotation &rotation, double *point) {
    if (!rotation.enabled || rotation.angle == 0.0) {
        return;
    }
    double x = point[0] - rotation.origin[0];
    double y = point[1] - rotation.origin[1];
    double z = point[2] - rotation.origin[2];
    const double radians = rotation.angle * 3.14159265358979323846 / 180.0;
    const double cosine = std::cos(radians);
    const double sine = std::sin(radians);
    if (rotation.axis == QLatin1Char('x')) {
        const double ny = y * cosine - z * sine;
        const double nz = y * sine + z * cosine;
        y = ny;
        z = nz;
    } else if (rotation.axis == QLatin1Char('z')) {
        const double nx = x * cosine - y * sine;
        const double ny = x * sine + y * cosine;
        x = nx;
        y = ny;
    } else {
        const double nx = x * cosine + z * sine;
        const double nz = -x * sine + z * cosine;
        x = nx;
        z = nz;
    }
    if (rotation.rescale) {
        const double factor = 1.0 / std::max(0.05, std::abs(cosine));
        if (rotation.axis == QLatin1Char('x')) {
            y *= factor;
            z *= factor;
        } else if (rotation.axis == QLatin1Char('z')) {
            x *= factor;
            y *= factor;
        } else {
            x *= factor;
            z *= factor;
        }
    }
    point[0] = x + rotation.origin[0];
    point[1] = y + rotation.origin[1];
    point[2] = z + rotation.origin[2];
}

/// 模型坐标（0..16）→ 视图坐标：居中 → 缩放 → 旋转 → 平移。
///
/// 旋转顺序照原版：`display.rotation` 等于矩阵 `Rx·Ry·Rz`，作用到点上就是**先绕 Z、
/// 再绕 Y、最后绕 X**（之前写成先 X 后 Y，整个方块就歪了）。观察者在 +z 一侧，
/// 所以视图 z 越**大**离眼睛越**近**。
/// 平移的单位是**十六分之一格**（原版 display 里 `[0,3,0]` 是往上 3 个单位，不是 3 格），
/// 这里先除 16 再和居中后的坐标相加。
void toDisplay(const Display &display, const double *model, double *out) {
    double x = (model[0] / 16.0 - 0.5) * display.scale[0];
    double y = (model[1] / 16.0 - 0.5) * display.scale[1];
    double z = (model[2] / 16.0 - 0.5) * display.scale[2];

    const double radiansX = display.rotation[0] * 3.14159265358979323846 / 180.0;
    const double radiansY = display.rotation[1] * 3.14159265358979323846 / 180.0;
    const double radiansZ = display.rotation[2] * 3.14159265358979323846 / 180.0;
    const double cosX = std::cos(radiansX);
    const double sinX = std::sin(radiansX);
    const double cosY = std::cos(radiansY);
    const double sinY = std::sin(radiansY);
    const double cosZ = std::cos(radiansZ);
    const double sinZ = std::sin(radiansZ);

    // 先绕 Z
    double nx = x * cosZ - y * sinZ;
    double ny = x * sinZ + y * cosZ;
    x = nx;
    y = ny;
    // 再绕 Y
    nx = x * cosY + z * sinY;
    double nz = -x * sinY + z * cosY;
    x = nx;
    z = nz;
    // 最后绕 X
    ny = y * cosX - z * sinX;
    nz = y * sinX + z * cosX;
    y = ny;
    z = nz;

    out[0] = x + display.translation[0] / 16.0;
    out[1] = y + display.translation[1] / 16.0;
    out[2] = z + display.translation[2] / 16.0;
}

/// 一个面：四个角 + 一组 UV。
struct Quad {
    double corner[4][3] = {};  ///< 模型空间，(s,t) = (0,0) (1,0) (0,1) (1,1)
    double u1 = 0.0;
    double v1 = 0.0;
    double u2 = 16.0;
    double v2 = 16.0;
    int uvRotation = 0;
    int tintIndex = -1;
    bool shaded = true;
    int textureIndex = 0;
    double screenX[4] = {};
    double screenY[4] = {};
    double viewZ[4] = {};  ///< 视图空间的 z（越大越近）
    double shade = 1.0;    ///< 投影之后按转完的法线定
};

/// 六个面的名字；顺序不影响结果（画的时候按逐像素深度比）。
const QStringList &faceNames() {
    static const QStringList names = {
        QStringLiteral("down"), QStringLiteral("up"),   QStringLiteral("north"),
        QStringLiteral("south"), QStringLiteral("west"), QStringLiteral("east"),
    };
    return names;
}

/// 物品栏里的三个明暗系数，按真截图标定（26.2 与 1.20.1 各标一次，见 docs/dev/perf-notes/
/// ITEM_ICONS.md 的「明暗系数」一节）：上面、屏幕左侧的面、屏幕右侧的面。
///
/// 量法：拿橡木原木、橡木、橡木木板、书架这四个各面同色的方块，在 32×32 的图标里按几何
/// 分出三个面，算「截图平均亮度 / 贴图原色平均亮度」。26.2 得 0.963 / 0.643 / 0.425，
/// 1.20.1 得 0.950 / 0.642 / 0.421，两边差都不到 0.015，所以共用一组（取两版平均）。
constexpr double kShadeUp = 0.956;
constexpr double kShadeLeft = 0.642;
constexpr double kShadeRight = 0.423;

/// 明暗只看**转完之后**的法线朝哪：`display.gui` 为 [30,225,0] 时，上面 / 东面 / 北面的
/// 法线是视图空间的三个固定方向，取和法线最接近的那一个系数。
///
/// 这样旋转角不是 [30,225,0] 的模型（楼梯的 [30,135,0]、带元素旋转的那些）
/// 也按转完之后的朝向算，不按面的名字写死。
double shadeForNormal(double nx, double ny, double nz) {
    static const double kUp[3] = {0.0, 0.8660254037844387, 0.5};                 // +Y
    static const double kLeft[3] = {-0.7071067811865476, -0.3535533905932738, 0.6123724356957945};   // +X
    static const double kRight[3] = {0.7071067811865476, -0.3535533905932738, 0.6123724356957945};  // -Z
    const double up = nx * kUp[0] + ny * kUp[1] + nz * kUp[2];
    const double left = nx * kLeft[0] + ny * kLeft[1] + nz * kLeft[2];
    const double right = nx * kRight[0] + ny * kRight[1] + nz * kRight[2];
    if (up >= left && up >= right) {
        return kShadeUp;
    }
    return left >= right ? kShadeLeft : kShadeRight;
}

/// 没写 `uv` 时按坐标推（原版那张表）。
void autoUv(const QString &face, const double *from, const double *to, Quad *quad) {
    const double x1 = from[0];
    const double y1 = from[1];
    const double z1 = from[2];
    const double x2 = to[0];
    const double y2 = to[1];
    const double z2 = to[2];
    if (face == QLatin1String("down")) {
        quad->u1 = x1;
        quad->v1 = 16.0 - z2;
        quad->u2 = x2;
        quad->v2 = 16.0 - z1;
    } else if (face == QLatin1String("up")) {
        quad->u1 = x1;
        quad->v1 = z1;
        quad->u2 = x2;
        quad->v2 = z2;
    } else if (face == QLatin1String("north")) {
        quad->u1 = 16.0 - x2;
        quad->v1 = 16.0 - y2;
        quad->u2 = 16.0 - x1;
        quad->v2 = 16.0 - y1;
    } else if (face == QLatin1String("south")) {
        quad->u1 = x1;
        quad->v1 = 16.0 - y2;
        quad->u2 = x2;
        quad->v2 = 16.0 - y1;
    } else if (face == QLatin1String("west")) {
        quad->u1 = z1;
        quad->v1 = 16.0 - y2;
        quad->u2 = z2;
        quad->v2 = 16.0 - y1;
    } else {
        quad->u1 = 16.0 - z2;
        quad->v1 = 16.0 - y2;
        quad->u2 = 16.0 - z1;
        quad->v2 = 16.0 - y1;
    }
}

/// 四个角的模型坐标。u 轴与 v 轴朝哪边由面决定：见下面那组 `(s,t)` 表达式。
void faceCorners(const QString &face, const double *from, const double *to, double (*corners)[3]) {
    const double x1 = from[0];
    const double y1 = from[1];
    const double z1 = from[2];
    const double x2 = to[0];
    const double y2 = to[1];
    const double z2 = to[2];
    // (s,t) 的顺序：0=(0,0) 1=(1,0) 2=(0,1) 3=(1,1)
    for (int i = 0; i < 4; ++i) {
        const double s = (i == 1 || i == 3) ? 1.0 : 0.0;
        const double t = (i >= 2) ? 1.0 : 0.0;
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        if (face == QLatin1String("north")) {
            x = x2 - s * (x2 - x1);
            y = y2 - t * (y2 - y1);
            z = z1;
        } else if (face == QLatin1String("south")) {
            x = x1 + s * (x2 - x1);
            y = y2 - t * (y2 - y1);
            z = z2;
        } else if (face == QLatin1String("west")) {
            x = x1;
            y = y2 - t * (y2 - y1);
            z = z1 + s * (z2 - z1);
        } else if (face == QLatin1String("east")) {
            x = x2;
            y = y2 - t * (y2 - y1);
            z = z2 - s * (z2 - z1);
        } else if (face == QLatin1String("up")) {
            x = x1 + s * (x2 - x1);
            y = y2;
            z = z1 + t * (z2 - z1);
        } else {
            x = x1 + s * (x2 - x1);
            y = y1;
            z = z2 - t * (z2 - z1);
        }
        corners[i][0] = x;
        corners[i][1] = y;
        corners[i][2] = z;
    }
}

/// 画布 + 逐像素深度（视图 z，越大越近）。
struct Canvas {
    QImage image;
    QVector<double> depth;
    int size = 0;
};

/// 画一个四边形：不透明像素（alpha≥250）写深度并直接落色；半透明像素只在别人的基础上混合，
/// 不写深度。背对观察者的面（投影面积不是正的）在这里被剔掉。
void rasterQuad(Canvas &canvas, const Quad &quad, const QImage &texture, int tint,
                bool translucent) {
    const double dx1x = quad.screenX[1] - quad.screenX[0];
    const double dx1y = quad.screenY[1] - quad.screenY[0];
    const double dx2x = quad.screenX[2] - quad.screenX[0];
    const double dx2y = quad.screenY[2] - quad.screenY[0];
    const double determinant = dx1x * dx2y - dx1y * dx2x;
    if (determinant <= 1e-9) {
        return;  // 背对观察者（投影面积是负的）或侧成一条线
    }
    const int size = canvas.size;
    double minX = quad.screenX[0];
    double maxX = quad.screenX[0];
    double minY = quad.screenY[0];
    double maxY = quad.screenY[0];
    for (int i = 1; i < 4; ++i) {
        minX = std::min(minX, quad.screenX[i]);
        maxX = std::max(maxX, quad.screenX[i]);
        minY = std::min(minY, quad.screenY[i]);
        maxY = std::max(maxY, quad.screenY[i]);
    }
    const int firstX = qBound(0, int(std::floor(minX)), size);
    const int lastX = qBound(0, int(std::ceil(maxX)), size);
    const int firstY = qBound(0, int(std::floor(minY)), size);
    const int lastY = qBound(0, int(std::ceil(maxY)), size);
    const int textureWidth = texture.width();
    const int textureHeight = texture.height();
    const double dz1 = quad.viewZ[1] - quad.viewZ[0];
    const double dz2 = quad.viewZ[2] - quad.viewZ[0];
    for (int y = firstY; y < lastY; ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(canvas.image.scanLine(y));
        const double py = y + 0.5 - quad.screenY[0];
        for (int x = firstX; x < lastX; ++x) {
            const double px = x + 0.5 - quad.screenX[0];
            const double s = (px * dx2y - py * dx2x) / determinant;
            if (s < 0.0 || s > 1.0) {
                continue;
            }
            const double t = (dx1x * py - dx1y * px) / determinant;
            if (t < 0.0 || t > 1.0) {
                continue;
            }
            double sourceS = s;
            double sourceT = t;
            switch (quad.uvRotation) {
                case 90:
                    sourceS = t;
                    sourceT = 1.0 - s;
                    break;
                case 180:
                    sourceS = 1.0 - s;
                    sourceT = 1.0 - t;
                    break;
                case 270:
                    sourceS = 1.0 - t;
                    sourceT = s;
                    break;
                default:
                    break;
            }
            const double u = quad.u1 + sourceS * (quad.u2 - quad.u1);
            const double v = quad.v1 + sourceT * (quad.v2 - quad.v1);
            const int texelX = qBound(0, int(std::floor(u / 16.0 * textureWidth)), textureWidth - 1);
            const int texelY = qBound(0, int(std::floor(v / 16.0 * textureHeight)), textureHeight - 1);
            const QRgb pixel = reinterpret_cast<const QRgb *>(texture.constScanLine(texelY))[texelX];
            const int alpha = qAlpha(pixel);
            if (translucent ? (alpha == 0 || alpha >= 250) : (alpha < 250)) {
                continue;
            }
            const double z = quad.viewZ[0] + s * dz1 + t * dz2;
            const int index = y * size + x;
            if (z <= canvas.depth.at(index)) {
                continue;  // 被更近的东西挡住了
            }
            int red = qRed(pixel);
            int green = qGreen(pixel);
            int blue = qBlue(pixel);
            if (tint >= 0) {
                red = (red * qRed(tint) + 127) / 255;
                green = (green * qGreen(tint) + 127) / 255;
                blue = (blue * qBlue(tint) + 127) / 255;
            }
            if (quad.shade != 1.0) {
                red = int(std::lround(red * quad.shade));
                green = int(std::lround(green * quad.shade));
                blue = int(std::lround(blue * quad.shade));
            }
            if (translucent) {
                blendPixel(line[x], qBound(0, red, 255), qBound(0, green, 255), qBound(0, blue, 255),
                           alpha);
            } else {
                line[x] = qRgba(qBound(0, red, 255), qBound(0, green, 255), qBound(0, blue, 255), 255);
                canvas.depth[index] = z;
            }
        }
    }
}

/// 把一组四边形投到屏幕上：算屏幕坐标与视图深度，按**转完之后**的面朝向定明暗。
void projectQuads(QVector<Quad> &quads, const Display &display, int size) {
    for (Quad &quad : quads) {
        double view[4][3] = {};
        for (int i = 0; i < 4; ++i) {
            toDisplay(display, quad.corner[i], view[i]);
            quad.screenX[i] = size * (0.5 + view[i][0]);
            quad.screenY[i] = size * (0.5 - view[i][1]);
            quad.viewZ[i] = view[i][2];
        }
        // 外法线 = -(s 方向 × t 方向)：模型空间里 u×v 指向面内（六个面的定义都是这样），
        // 视图变换不改手性，所以叉积取负就是朝外的法线。
        const double du[3] = {view[1][0] - view[0][0], view[1][1] - view[0][1],
                              view[1][2] - view[0][2]};
        const double dv[3] = {view[2][0] - view[0][0], view[2][1] - view[0][1],
                              view[2][2] - view[0][2]};
        double nx = -(du[1] * dv[2] - du[2] * dv[1]);
        double ny = -(du[2] * dv[0] - du[0] * dv[2]);
        double nz = -(du[0] * dv[1] - du[1] * dv[0]);
        const double length = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (length > 1e-12) {
            nx /= length;
            ny /= length;
            nz /= length;
        }
        quad.shade = quad.shaded ? shadeForNormal(nx, ny, nz) : 1.0;
    }
}

/// 画一组四边形：不透明的一趟写深度，半透明的一趟按远近（远先近后）混合。
QImage paintQuads(const QVector<Quad> &quads, const QVector<QImage> &images,
                  const QVector<int> &tints, int size) {
    Canvas canvas;
    canvas.size = size;
    canvas.image = QImage(size, size, QImage::Format_ARGB32);
    canvas.image.fill(0);
    canvas.depth = QVector<double>(size * size, -1e30);
    for (const Quad &quad : quads) {
        const int tint =
            quad.tintIndex >= 0 && quad.tintIndex < tints.size() ? tints.at(quad.tintIndex) : -1;
        rasterQuad(canvas, quad, images.at(quad.textureIndex), tint, false);
    }
    QVector<const Quad *> ordered;
    ordered.reserve(quads.size());
    for (const Quad &quad : quads) {
        ordered.append(&quad);
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const Quad *left, const Quad *right) {
        const double leftZ =
            (left->viewZ[0] + left->viewZ[1] + left->viewZ[2] + left->viewZ[3]) / 4.0;
        const double rightZ =
            (right->viewZ[0] + right->viewZ[1] + right->viewZ[2] + right->viewZ[3]) / 4.0;
        return leftZ < rightZ;  // 远的先画
    });
    for (const Quad *quad : ordered) {
        const int tint = quad->tintIndex >= 0 && quad->tintIndex < tints.size()
                             ? tints.at(quad->tintIndex)
                             : -1;
        rasterQuad(canvas, *quad, images.at(quad->textureIndex), tint, true);
    }
    // 一个像素都没画上（比如面的全朝后、被剔光了）：按"画不出来"处理，不进结果。
    for (int y = 0; y < size; ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(canvas.image.constScanLine(y));
        for (int x = 0; x < size; ++x) {
            if (qAlpha(line[x]) != 0) {
                return canvas.image;
            }
        }
    }
    return {};
}

/// 把模型空间的点（0..16）套上 composite 的那条变换。平移单位是"格"：1.0 = 16 个模型单位。
void applyModelTransform(const ModelTransform &transform, double *point) {
    if (transform.identity) {
        return;
    }
    const double input[4] = {point[0] / 16.0, point[1] / 16.0, point[2] / 16.0, 1.0};
    double output[4] = {0.0, 0.0, 0.0, 0.0};
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            output[row] += transform.matrix.m[row][column] * input[column];
        }
    }
    point[0] = output[0] * 16.0;
    point[1] = output[1] * 16.0;
    point[2] = output[2] * 16.0;
}

/// 把一个解析好的模型的 elements 摊成四边形，追加进 @p quads。
/// 返回 false = 贴图缺了 / 贴图引用解不开（这个物品不画）。
bool collectElementQuads(JarSet &jars, const ResolvedModel &model, const ModelTransform &transform,
                         QHash<QString, QImage> &textureCache, QVector<Quad> *quads,
                         QVector<QImage> *images, QHash<QString, int> *imageIndex) {
    for (const QJsonValue &elementValue : model.elements) {
        const QJsonObject element = elementValue.toObject();
        if (element.isEmpty()) {
            continue;
        }
        double from[3] = {0.0, 0.0, 0.0};
        double to[3] = {16.0, 16.0, 16.0};
        readVec3(element.value(QStringLiteral("from")), from);
        readVec3(element.value(QStringLiteral("to")), to);

        ElementRotation rotation;
        const QJsonObject rotationObject = element.value(QStringLiteral("rotation")).toObject();
        if (!rotationObject.isEmpty()) {
            rotation.enabled = true;
            readVec3(rotationObject.value(QStringLiteral("origin")), rotation.origin);
            const QString axis = rotationObject.value(QStringLiteral("axis")).toString();
            rotation.axis = axis.isEmpty() ? QLatin1Char('y') : axis.at(0);
            rotation.angle = rotationObject.value(QStringLiteral("angle")).toDouble(0.0);
            rotation.rescale = rotationObject.value(QStringLiteral("rescale")).toBool(false);
        }

        const QJsonObject faces = element.value(QStringLiteral("faces")).toObject();
        for (const QString &face : faceNames()) {
            const QJsonObject faceObject = faces.value(face).toObject();
            if (faceObject.isEmpty()) {
                continue;
            }
            const QString textureId = resolveTextureRef(
                model.textures, faceObject.value(QStringLiteral("texture")).toString());
            if (textureId.isEmpty()) {
                return false;
            }
            const QImage image = textureImage(jars, textureId, textureCache);
            if (image.isNull()) {
                return false;  // 贴图缺了：这个物品画不出来
            }
            int imageSlot = imageIndex->value(textureId, -1);
            if (imageSlot < 0) {
                imageSlot = images->size();
                images->append(image);
                imageIndex->insert(textureId, imageSlot);
            }

            Quad quad;
            quad.textureIndex = imageSlot;
            faceCorners(face, from, to, quad.corner);
            const QJsonArray uv = faceObject.value(QStringLiteral("uv")).toArray();
            if (uv.size() == 4) {
                quad.u1 = uv.at(0).toDouble(0.0);
                quad.v1 = uv.at(1).toDouble(0.0);
                quad.u2 = uv.at(2).toDouble(16.0);
                quad.v2 = uv.at(3).toDouble(16.0);
            } else {
                autoUv(face, from, to, &quad);
            }
            const int turn =
                ((faceObject.value(QStringLiteral("rotation")).toInt(0) % 360) + 360) % 360;
            quad.uvRotation = (turn % 90 == 0) ? turn : 0;
            quad.tintIndex = faceObject.value(QStringLiteral("tintindex")).toInt(-1);
            quad.shaded = !faceObject.contains(QStringLiteral("shade")) ||
                          faceObject.value(QStringLiteral("shade")).toBool(true);
            for (int i = 0; i < 4; ++i) {
                double point[3] = {quad.corner[i][0], quad.corner[i][1], quad.corner[i][2]};
                rotateElement(rotation, point);
                applyModelTransform(transform, point);
                quad.corner[i][0] = point[0];
                quad.corner[i][1] = point[1];
                quad.corner[i][2] = point[2];
            }
            quads->append(quad);
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 箱子：原版把箱子画成实体模型（`entity/chest/*.png` 的盒式 UV），元素表写在这里
// ---------------------------------------------------------------------------

struct ChestBox {
    double from[3];
    double to[3];
    int uvU;
    int uvV;
};

/// 箱体、箱盖、锁扣三个盒子。1.20.1 与 26.2 的箱子模型尺寸相同（14×10×14 箱体、
/// 14×5×14 箱盖、2×4×1 锁扣），`entity/chest/` 下那几张也都是 64×64 的盒式 UV 布局。
///
/// 盒子的纵向摆位比 `display.gui` 的居中高 1 个模型单位，缩放再乘 0.96（0.625 × 0.96 = 0.6）——
/// 这两样是拿 26.2 与 1.20.1 的真截图对出来的：改之前轮廓重合率只有 0.894，改完是 1.000。
/// 箱子是方块实体模型，原版走的是方块实体渲染那条路，与方块模型的 display 不完全一致。
const ChestBox kChestBoxes[] = {
    {{1.0, 1.0, 1.0}, {15.0, 11.0, 15.0}, 0, 19},  // 箱体
    {{1.0, 11.0, 1.0}, {15.0, 16.0, 15.0}, 0, 0},  // 箱盖
    {{7.0, 9.0, 15.0}, {9.0, 13.0, 16.0}, 0, 0},   // 锁扣
};

/// 箱子在物品栏里的缩放 = display.gui 的 0.625 × 0.96（见上面那段）。
constexpr double kChestScale = 0.96;

/// 实体模型的盒式 UV：宽 w、高 h、深 d 的盒子在 (u,v) 处占 (2d+2w) × (d+h)，
/// 上一行是上、下两个面，下一行是东、北、西、南四个侧面。UV 是**纹理像素**，
/// 渲染器用的是 0..16 的归一化坐标，所以乘 16/贴图边长。
void entityBoxQuads(const ChestBox &box, int textureSide, int textureIndex, QVector<Quad> *quads) {
    const double width = box.to[0] - box.from[0];
    const double height = box.to[1] - box.from[1];
    const double depth = box.to[2] - box.from[2];
    const double originU = box.uvU;
    const double originV = box.uvV;
    const double unit = 16.0 / double(textureSide);
    struct Layout {
        const char *face;
        double u;
        double v;
        double faceWidth;
        double faceHeight;
    };
    const Layout layout[] = {
        // 盒式 UV 的上一行：右边那块是**上**面、左边那块是下面（拿真截图对过：上表面
        // 是亮的那个方块，见 perf-notes 的「箱子」一节）。
        {"up", originU + depth + width, originV, width, depth},
        {"down", originU + depth, originV, width, depth},
        {"east", originU, originV + depth, depth, height},
        {"north", originU + depth, originV + depth, width, height},
        {"west", originU + depth + width, originV + depth, depth, height},
        {"south", originU + depth + width + depth, originV + depth, width, height},
    };
    for (const Layout &entry : layout) {
        Quad quad;
        quad.textureIndex = textureIndex;
        faceCorners(QString::fromLatin1(entry.face), box.from, box.to, quad.corner);
        quad.u1 = entry.u * unit;
        quad.v1 = entry.v * unit;
        quad.u2 = (entry.u + entry.faceWidth) * unit;
        quad.v2 = (entry.v + entry.faceHeight) * unit;
        quads->append(quad);
    }
}

QImage renderChest(JarSet &jars, const ItemPlan &plan, const Display &display, int size) {
    const QString textureId = QStringLiteral("minecraft:entity/chest/") + plan.chestTexture;
    QString nameSpace;
    QString path;
    if (!splitId(textureId, &nameSpace, &path)) {
        return {};
    }
    QByteArray bytes;
    if (!jars.read(QStringLiteral("assets/%1/textures/%2.png").arg(nameSpace, path), &bytes)) {
        return {};
    }
    QImage image = ImageDecode::decode(bytes);
    if (image.isNull()) {
        return {};
    }
    if (image.format() != QImage::Format_ARGB32) {
        image = image.convertToFormat(QImage::Format_ARGB32);
    }
    if (image.height() > image.width()) {
        image = image.copy(0, 0, image.width(), image.width());
    }
    const int textureSide = std::max(image.width(), image.height());
    if (textureSide <= 0) {
        return {};
    }
    QVector<Quad> quads;
    for (const ChestBox &box : kChestBoxes) {
        entityBoxQuads(box, textureSide, 0, &quads);
    }
    Display fitted = display;
    for (int i = 0; i < 3; ++i) {
        fitted.scale[i] *= kChestScale;
    }
    projectQuads(quads, fitted, size);
    QVector<QImage> images{image};
    return paintQuads(quads, images, QVector<int>(), size);
}

QImage renderItem(JarSet &jars, const QString &itemId, int size,
                  QHash<QString, QImage> &textureCache) {
    ItemPlan plan;
    if (!resolveItemPlan(jars, itemId, &plan)) {
        return {};
    }
    if (plan.chest) {
        Display display;
        const QString baseId = plan.chestBase.isEmpty()
                                   ? (plan.modelIds.isEmpty() ? QString() : plan.modelIds.first())
                                   : plan.chestBase;
        if (!baseId.isEmpty()) {
            ResolvedModel base;
            if (resolveModelChain(jars, baseId, &base)) {
                display = base.display;
            }
        }
        // 箱子按实体模型画：物品栏里的朝向照 `display.gui`（[30,45,0]）来 —— 拿真截图
        // 对过：锁扣在屏幕右侧、上表面朝上。
        return renderChest(jars, plan, display, size);
    }

    QVector<Quad> quads;
    QVector<QImage> images;
    QHash<QString, int> imageIndex;
    Display display;
    bool haveDisplay = false;
    bool flat = false;
    ResolvedModel flatModel;
    for (int i = 0; i < plan.modelIds.size(); ++i) {
        ResolvedModel model;
        if (!resolveModelChain(jars, plan.modelIds.at(i), &model)) {
            return {};
        }
        model.tints = plan.tints;
        if (!haveDisplay) {
            display = model.display;
            haveDisplay = true;
        }
        if (model.entityModel) {
            return {};  // builtin/entity 那一类（旗帜、盾、头颅、1.20.1 的床）画不出来
        }
        if (model.hasElements) {
            if (!collectElementQuads(jars, model, plan.transforms.at(i), textureCache, &quads,
                                     &images, &imageIndex)) {
                return {};
            }
        } else if (model.flat && plan.modelIds.size() == 1) {
            flat = true;
            flatModel = model;
        }
    }
    if (quads.isEmpty()) {
        return flat ? renderLayers(jars, flatModel, size, textureCache) : QImage();
    }
    projectQuads(quads, display, size);
    return paintQuads(quads, images, plan.tints, size);
}

}  // namespace

QHash<QString, QImage> render(const QStringList &jarPaths, const QStringList &itemIds, int size) {
    QHash<QString, QImage> result;
    if (size <= 0 || size > kMaxIconSize || jarPaths.isEmpty() || itemIds.isEmpty()) {
        return result;
    }
    JarSet jars(jarPaths);
    QHash<QString, QImage> textureCache;
    QSet<QString> tried;
    for (const QString &raw : itemIds) {
        const QString id = raw.trimmed();
        if (id.isEmpty() || tried.contains(id)) {
            continue;
        }
        tried.insert(id);
        const QImage image = renderItem(jars, id, size, textureCache);
        if (!image.isNull()) {
            result.insert(id, image);
        }
    }
    return result;
}

QStringList jarsFor(const QString &versionId) {
    QStringList jars;
    if (versionId.trimmed().isEmpty()) {
        return jars;
    }
    const QString gameJar = InstanceFiles::jarPath(versionId);
    if (!gameJar.isEmpty() && QFileInfo(gameJar).isFile()) {
        jars << gameJar;
    }
    const QString modsDir = AppPaths::versionDir(versionId) + QLatin1Char('/') +
                            ResourceCatalog::folderForKind(ResourceCatalog::Kind::Mod);
    const QFileInfoList mods =
        QDir(modsDir).entryInfoList({QStringLiteral("*.jar")}, QDir::Files, QDir::Name);
    for (const QFileInfo &mod : mods) {
        jars << mod.absoluteFilePath();
    }
    return jars;
}

void load(const QStringList &jarPaths, const QStringList &itemIds, int size,
                     QObject *context,
                     std::function<void(const QHash<QString, QImage> &)> done) {
    if (context == nullptr) {
        return;
    }
    const QPointer<QObject> guard(context);
    QThreadPool::globalInstance()->start([jarPaths, itemIds, size, guard, done]() {
        const QHash<QString, QImage> icons = render(jarPaths, itemIds, size);
        QObject *target = guard.data();
        if (target == nullptr) {
            return;  // context 先没了：不回调
        }
        // 投到 context 所在线程；context 在事件送达之前被销毁时 Qt 也会丢掉这一发。
        QMetaObject::invokeMethod(target, [done, icons]() {
            if (done) {
                done(icons);
            }
        });
    });
}

}  // namespace ItemIcons

