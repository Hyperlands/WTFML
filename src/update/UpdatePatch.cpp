#include "update/UpdatePatch.hpp"

#include <QtEndian>

#include <algorithm>
#include <cstring>

#ifdef Q_OS_WIN
#include <windows.h>
#include <compressapi.h>
#endif

namespace Update {
namespace {
constexpr char kMagic[] = "WTFMPD01";
constexpr qint64 kHeaderBytes = 40;
constexpr qint64 kControlBytes = 24;
/// 旧文件指针允许暂时越界（越界处按 0 算），但不许离谱到溢出。
constexpr qint64 kMaxPosition = 1LL << 40;
}  // namespace

std::optional<QByteArray> decompressLzms(const QByteArray &compressed, qint64 maximumBytes) {
#ifdef Q_OS_WIN
    DECOMPRESSOR_HANDLE handle = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &handle)) return std::nullopt;
    std::optional<QByteArray> result;
    auto *input = const_cast<char *>(compressed.constData());
    SIZE_T needed = 0;
    if (!Decompress(handle, input, SIZE_T(compressed.size()), nullptr, 0, &needed) &&
        GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > 0 && needed <= SIZE_T(maximumBytes)) {
        QByteArray output(qsizetype(needed), Qt::Uninitialized);
        SIZE_T written = 0;
        if (Decompress(handle, input, SIZE_T(compressed.size()), output.data(), needed, &written) && written == needed) {
            result = std::move(output);
        }
    }
    CloseDecompressor(handle);
    return result;
#else
    Q_UNUSED(compressed) Q_UNUSED(maximumBytes)
    return std::nullopt;
#endif
}

std::optional<QByteArray> applyPatch(const QByteArray &oldFile, const QByteArray &payload, qint64 newSize) {
    const char *const base = payload.constData();
    const qint64 total = payload.size();
    if (total < kHeaderBytes || std::memcmp(base, kMagic, 8) != 0) return std::nullopt;
    const auto headerField = [base](int offset) { return qFromLittleEndian<quint64>(base + offset); };
    const quint64 body = quint64(total - kHeaderBytes);
    const quint64 controls = headerField(16);
    const quint64 diffBytes = headerField(24);
    const quint64 extraBytes = headerField(32);
    // 先各自和总长比，后面的加法就不会溢出。
    if (headerField(8) != quint64(newSize) || newSize <= 0 || controls > body / kControlBytes ||
        diffBytes > body || extraBytes > body || controls * kControlBytes + diffBytes + extraBytes != body) {
        return std::nullopt;
    }

    const char *control = base + kHeaderBytes;
    const char *diff = control + controls * kControlBytes;
    const char *extra = diff + diffBytes;
    qint64 diffLeft = qint64(diffBytes);
    qint64 extraLeft = qint64(extraBytes);
    qint64 oldPosition = 0;
    qint64 newPosition = 0;
    QByteArray result(newSize, Qt::Uninitialized);
    char *const out = result.data();

    for (quint64 index = 0; index < controls; ++index, control += kControlBytes) {
        const qint64 diffLength = qFromLittleEndian<qint64>(control);
        const qint64 extraLength = qFromLittleEndian<qint64>(control + 8);
        const qint64 seek = qFromLittleEndian<qint64>(control + 16);
        if (diffLength < 0 || diffLength > diffLeft || diffLength > newSize - newPosition || extraLength < 0 ||
            extraLength > extraLeft || extraLength > newSize - newPosition - diffLength ||
            seek < -kMaxPosition || seek > kMaxPosition) {
            return std::nullopt;
        }
        std::memcpy(out + newPosition, diff, size_t(diffLength));
        const qint64 first = std::clamp<qint64>(-oldPosition, 0, diffLength);
        const qint64 last = std::clamp<qint64>(oldFile.size() - oldPosition, first, diffLength);
        for (qint64 i = first; i < last; ++i) {
            out[newPosition + i] = char(quint8(out[newPosition + i]) + quint8(oldFile.constData()[oldPosition + i]));
        }
        std::memcpy(out + newPosition + diffLength, extra, size_t(extraLength));
        newPosition += diffLength + extraLength;
        diff += diffLength;
        diffLeft -= diffLength;
        extra += extraLength;
        extraLeft -= extraLength;
        oldPosition += diffLength + seek;
        if (oldPosition < -kMaxPosition || oldPosition > kMaxPosition) return std::nullopt;
    }
    if (newPosition != newSize || diffLeft != 0 || extraLeft != 0) return std::nullopt;
    return result;
}

}  // namespace Update
