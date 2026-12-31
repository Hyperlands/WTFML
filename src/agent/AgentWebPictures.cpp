/**
 * @file AgentWebPictures.cpp
 * @brief 游戏内图片：挑图、编号、下载与解码（见 .hpp）。
 */

#include "AgentWebPictures.hpp"

#include "AgentWebGet.hpp"
#include "AgentWebPolicy.hpp"
#include "util/ImageDecode.hpp"

#include <QCryptographicHash>
#include <QList>
#include <QPair>
#include <QSet>
#include <QStringView>
#include <QVector>

#include <algorithm>
#include <cstring>

namespace {

constexpr int kMaxPerPage = 16;
constexpr int kMinWidth = 200;
constexpr int kMinHeight = 120;
constexpr int kMaxPictureSide = 1600;

struct Token {
    int start = 0;
    int end = 0;
    bool tag = false;
};

char asciiLower(QChar c) {
    const ushort value = c.unicode();
    if (value >= 'A' && value <= 'Z') return char(value + 32);
    if (value < 128) return char(value);
    return '\0';
}

/// 标签名按 ASCII 不分大小写比一个英文名字。
bool tagNameIs(QStringView name, const char *literal) {
    const int length = int(std::strlen(literal));
    if (name.size() != length) return false;
    for (int i = 0; i < length; ++i) {
        if (asciiLower(name.at(i)) != literal[i]) return false;
    }
    return true;
}

/// 两个标签名按 ASCII 不分大小写比（开标签与闭标签配对用）。
bool sameTagName(QStringView a, QStringView b) {
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i) {
        const char left = asciiLower(a.at(i));
        if (left == '\0' || left != asciiLower(b.at(i))) return false;
    }
    return true;
}

int dropTagIndex(QStringView name) {
    static const char *const names[] = {"script", "style", "noscript", "template",
                                        "nav",    "header", "footer",  "aside"};
    for (int i = 0; i < 8; ++i) {
        if (tagNameIs(name, names[i])) return i;
    }
    return -1;
}

/// 找 `</name>`（名字前后允许空格），返回 `>` 之后的下标；找不到回 -1。
int findClosingTag(QStringView source, int from, QStringView name) {
    const int n = int(source.size());
    int i = from;
    while (i < n) {
        const int lt = source.indexOf(QLatin1String("</"), i);
        if (lt < 0) return -1;
        int j = lt + 2;
        while (j < n && source.at(j).isSpace()) ++j;
        const int nameStart = j;
        while (j < n && source.at(j).isLetter()) ++j;
        if (sameTagName(source.mid(nameStart, j - nameStart), name)) {
            while (j < n && source.at(j).isSpace()) ++j;
            if (j < n && source.at(j) == u'>') return j + 1;
        }
        i = lt + 2;
    }
    return -1;
}

/// 去掉注释和 `script/style/noscript/template/nav/header/footer/aside` 整段。
QString dropNoise(const QString &src) {
    const QStringView source(src);
    const int n = int(src.size());
    QString out;
    out.reserve(src.size());
    int missingMask = 0;
    int i = 0;
    while (i < n) {
        const int lt = src.indexOf(u'<', i);
        if (lt < 0) {
            out.append(source.mid(i));
            break;
        }
        if (lt > i) out.append(source.mid(i, lt - i));
        if (lt + 3 < n && src.at(lt + 1) == u'!' && src.at(lt + 2) == u'-' &&
            src.at(lt + 3) == u'-') {
            const int end = src.indexOf(QStringLiteral("-->"), lt + 4);
            if (end < 0) {
                out.append(source.mid(lt));
                break;
            }
            out.append(u' ');
            i = end + 3;
            continue;
        }
        int j = lt + 1;
        while (j < n && src.at(j).isSpace()) ++j;
        const int nameStart = j;
        while (j < n && src.at(j).isLetter()) ++j;
        const QStringView name = source.mid(nameStart, j - nameStart);
        const int index = dropTagIndex(name);
        bool dropped = false;
        if (index >= 0 && !(missingMask & (1 << index)) &&
            (j >= n || !(src.at(j).isLetterOrNumber() || src.at(j) == u'_'))) {
            const int gt = src.indexOf(u'>', j);
            if (gt >= 0) {
                const int closeEnd = findClosingTag(source, gt + 1, name);
                if (closeEnd > 0) {
                    out.append(u' ');
                    i = closeEnd;
                    dropped = true;
                } else {
                    // 从这以后都没有这个闭标签，后面再遇到同名开标签不必再找一遍。
                    missingMask |= (1 << index);
                }
            }
        }
        if (dropped) continue;
        out.append(u'<');
        i = lt + 1;
    }
    return out;
}

/// 线性切成标签（`<...>`）和文本两类。找不到 `>` 的 `<` 跳过（与原型正则一致）。
QList<Token> tokenize(const QString &s) {
    QList<Token> tokens;
    const int n = int(s.size());
    int i = 0;
    bool hasGt = true;
    while (i < n) {
        const int lt = s.indexOf(u'<', i);
        if (lt < 0) {
            tokens.append(Token{i, n, false});
            break;
        }
        if (lt > i) tokens.append(Token{i, lt, false});
        int gt = -1;
        if (hasGt) {
            gt = s.indexOf(u'>', lt + 1);
            if (gt < 0) hasGt = false;
        }
        if (gt < 0) {
            i = lt + 1;
            continue;
        }
        tokens.append(Token{lt, gt + 1, true});
        i = gt + 1;
    }
    return tokens;
}

QString decodeEntity(QStringView ref, bool *ok) {
    *ok = false;
    if (ref.isEmpty()) return {};
    if (ref.at(0) == u'#') {
        bool hex = false;
        int start = 1;
        if (ref.size() > 1 && (ref.at(1) == u'x' || ref.at(1) == u'X')) {
            hex = true;
            start = 2;
        }
        if (start >= ref.size()) return {};
        quint32 value = 0;
        for (int i = start; i < ref.size(); ++i) {
            const QChar c = ref.at(i);
            int digit = -1;
            if (c >= u'0' && c <= u'9') digit = c.unicode() - '0';
            else if (hex && c >= u'a' && c <= u'f') digit = c.unicode() - 'a' + 10;
            else if (hex && c >= u'A' && c <= u'F') digit = c.unicode() - 'A' + 10;
            if (digit < 0) return {};
            value = value * (hex ? 16u : 10u) + quint32(digit);
            if (value > 0x10FFFFu) return {};
        }
        if (value == 0 || (value >= 0xD800u && value <= 0xDFFFu)) return {};
        const char32_t code = char32_t(value);
        *ok = true;
        return QString::fromUcs4(&code, 1);
    }
    static const QHash<QString, QString> named{
        {QStringLiteral("amp"), QStringLiteral("&")},
        {QStringLiteral("lt"), QStringLiteral("<")},
        {QStringLiteral("gt"), QStringLiteral(">")},
        {QStringLiteral("quot"), QStringLiteral("\"")},
        {QStringLiteral("apos"), QStringLiteral("'")},
        {QStringLiteral("nbsp"), QString(QChar(0x00A0))},
        {QStringLiteral("mdash"), QString(QChar(0x2014))},
        {QStringLiteral("ndash"), QString(QChar(0x2013))},
        {QStringLiteral("hellip"), QString(QChar(0x2026))},
        {QStringLiteral("lsquo"), QString(QChar(0x2018))},
        {QStringLiteral("rsquo"), QString(QChar(0x2019))},
        {QStringLiteral("ldquo"), QString(QChar(0x201C))},
        {QStringLiteral("rdquo"), QString(QChar(0x201D))},
        {QStringLiteral("copy"), QString(QChar(0x00A9))},
        {QStringLiteral("reg"), QString(QChar(0x00AE))},
        {QStringLiteral("trade"), QString(QChar(0x2122))},
        {QStringLiteral("times"), QString(QChar(0x00D7))},
        {QStringLiteral("middot"), QString(QChar(0x00B7))},
        {QStringLiteral("bull"), QString(QChar(0x2022))},
        {QStringLiteral("deg"), QString(QChar(0x00B0))},
        {QStringLiteral("laquo"), QString(QChar(0x00AB))},
        {QStringLiteral("raquo"), QString(QChar(0x00BB))},
        {QStringLiteral("lsaquo"), QString(QChar(0x2039))},
        {QStringLiteral("rsaquo"), QString(QChar(0x203A))},
        {QStringLiteral("larr"), QString(QChar(0x2190))},
        {QStringLiteral("uarr"), QString(QChar(0x2191))},
        {QStringLiteral("rarr"), QString(QChar(0x2192))},
        {QStringLiteral("darr"), QString(QChar(0x2193))},
        {QStringLiteral("harr"), QString(QChar(0x2194))},
        {QStringLiteral("yen"), QString(QChar(0x00A5))},
        {QStringLiteral("euro"), QString(QChar(0x20AC))},
        {QStringLiteral("pound"), QString(QChar(0x00A3))},
        {QStringLiteral("sect"), QString(QChar(0x00A7))},
        {QStringLiteral("para"), QString(QChar(0x00B6))},
    };
    const QString key = ref.toString().toLower();
    const auto it = named.constFind(key);
    if (it == named.constEnd()) return {};
    *ok = true;
    return it.value();
}

QString decodeEntities(QStringView s) {
    if (s.indexOf(u'&') < 0) return s.toString();
    QString out;
    out.reserve(s.size());
    const int n = int(s.size());
    int i = 0;
    while (i < n) {
        if (s.at(i) != u'&') {
            out.append(s.at(i));
            ++i;
            continue;
        }
        int semi = -1;
        for (int j = i + 1; j < n && j < i + 16; ++j) {
            if (s.at(j) == u';') {
                semi = j;
                break;
            }
            if (s.at(j) == u'&' || s.at(j).isSpace()) break;
        }
        if (semi < 0) {
            out.append(u'&');
            ++i;
            continue;
        }
        bool ok = false;
        const QString replacement = decodeEntity(s.mid(i + 1, semi - i - 1), &ok);
        if (ok) {
            out.append(replacement);
            i = semi + 1;
        } else {
            out.append(u'&');
            ++i;
        }
    }
    return out;
}

void appendDecoded(QString *text, QStringView slice) {
    if (slice.indexOf(u'&') < 0) {
        text->append(slice);
    } else {
        text->append(decodeEntities(slice));
    }
}

QString stripTags(QStringView s) {
    if (s.indexOf(u'<') < 0) return s.toString();
    QString out;
    out.reserve(s.size());
    const int n = int(s.size());
    int i = 0;
    while (i < n) {
        const int lt = s.indexOf(u'<', i);
        if (lt < 0) {
            out.append(s.mid(i));
            break;
        }
        if (lt > i) out.append(s.mid(i, lt - i));
        const int gt = s.indexOf(u'>', lt + 1);
        if (gt < 0) {
            out.append(s.mid(lt));
            break;
        }
        i = gt + 1;
    }
    return out;
}

QString plainText(QStringView s) {
    return decodeEntities(QStringView(stripTags(s))).simplified();
}

bool isAttrNameChar(QChar c) {
    return c.isLetterOrNumber() || c == u'_' || c == u'-';
}

QHash<QString, QString> parseAttributes(QStringView s) {
    QHash<QString, QString> attrs;
    const int n = int(s.size());
    int i = 0;
    while (i < n) {
        while (i < n && !isAttrNameChar(s.at(i))) ++i;
        if (i >= n) break;
        const int nameStart = i;
        while (i < n && isAttrNameChar(s.at(i))) ++i;
        const int nameEnd = i;
        int j = i;
        while (j < n && s.at(j).isSpace()) ++j;
        if (j >= n || s.at(j) != u'=') {
            i = nameEnd;
            continue;
        }
        ++j;
        while (j < n && s.at(j).isSpace()) ++j;
        if (j >= n) break;
        QString value;
        if (s.at(j) == u'"' || s.at(j) == u'\'') {
            const QChar quote = s.at(j);
            const int start = ++j;
            while (j < n && s.at(j) != quote) ++j;
            if (j >= n) break;
            value = s.mid(start, j - start).toString();
            ++j;
        } else {
            const int start = j;
            while (j < n && !s.at(j).isSpace() && s.at(j) != u'"' && s.at(j) != u'\'' &&
                   s.at(j) != u'>') {
                ++j;
            }
            if (j == start) {
                i = nameEnd;
                continue;
            }
            value = s.mid(start, j - start).toString();
        }
        attrs.insert(s.mid(nameStart, nameEnd - nameStart).toString().toLower(),
                     decodeEntities(QStringView(value)));
        i = j;
    }
    return attrs;
}

bool isImgTag(QStringView tag) {
    if (tag.size() < 5 || tag.at(0) != u'<' || tag.at(tag.size() - 1) != u'>') return false;
    if (!tagNameIs(tag.mid(1, 3), "img")) return false;
    const QChar after = tag.at(4);
    return !(after.isLetterOrNumber() || after == u'_');
}

int openingHeadingLevel(QStringView tag) {
    if (tag.size() < 4 || tag.at(0) != u'<' ||
        (tag.at(1) != u'h' && tag.at(1) != u'H')) {
        return 0;
    }
    const QChar digit = tag.at(2);
    if (digit < u'1' || digit > u'6') return 0;
    const QChar after = tag.at(3);
    if (after.isLetterOrNumber() || after == u'_') return 0;
    return digit.unicode() - '0';
}

int closingHeadingLevel(QStringView tag) {
    if (tag.size() < 5 || tag.at(0) != u'<' || tag.at(1) != u'/') return 0;
    int i = 2;
    while (i < tag.size() && tag.at(i).isSpace()) ++i;
    if (i + 2 >= tag.size()) return 0;
    if (tag.at(i) != u'h' && tag.at(i) != u'H') return 0;
    const QChar digit = tag.at(i + 1);
    if (digit < u'1' || digit > u'6') return 0;
    i += 2;
    while (i < tag.size() && tag.at(i).isSpace()) ++i;
    if (i != tag.size() - 1 || tag.at(i) != u'>') return 0;
    return digit.unicode() - '0';
}

bool isBlockForText(QStringView tag) {
    if (tag.isEmpty() || tag.at(0) != u'<') return false;
    int i = 1;
    if (i < tag.size() && tag.at(i) == u'/') ++i;
    static const char *const names[] = {"p", "div", "br", "li", "tr", "section", "figure"};
    for (const char *name : names) {
        const int length = int(std::strlen(name));
        if (tag.size() - i < length) continue;
        bool match = true;
        for (int k = 0; k < length; ++k) {
            if (asciiLower(tag.at(i + k)) != name[k]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

bool isSideBlockTag(QStringView tag) {
    if (tag.isEmpty() || tag.at(0) != u'<') return false;
    int i = 1;
    if (i < tag.size() && tag.at(i) == u'/') ++i;
    const int start = i;
    while (i < tag.size() && (tag.at(i).isLetterOrNumber() || tag.at(i) == u'_')) ++i;
    const QStringView name = tag.mid(start, i - start);
    if (name.isEmpty()) return false;
    static const char *const names[] = {"p",   "div",  "li",    "ul",    "ol",     "figure", "section",
                                        "article", "td", "tr",  "table", "dl",     "dd",     "dt",
                                        "blockquote", "main", "center", "span", "a", "em", "strong"};
    for (const char *literal : names) {
        if (tagNameIs(name, literal)) return true;
    }
    if (name.size() == 2 && (name.at(0) == u'h' || name.at(0) == u'H') && name.at(1) >= u'1' &&
        name.at(1) <= u'6') {
        return true;
    }
    return false;
}

int leadingDigits(const QString &value) {
    int i = 0;
    while (i < value.size()) {
        const ushort c = value.at(i).unicode();
        if (c < '0' || c > '9') break;
        ++i;
    }
    if (i == 0) return 0;
    if (i > 9) return 1000000000;
    return value.left(i).toInt();
}

QString pageTitleOf(const QString &html) {
    const int start = html.indexOf(QStringLiteral("<title"), 0, Qt::CaseInsensitive);
    if (start < 0) return {};
    const int gt = html.indexOf(u'>', start + 6);
    if (gt < 0) return {};
    const int end = html.indexOf(QStringLiteral("</title"), gt + 1, Qt::CaseInsensitive);
    if (end < 0) return {};
    return plainText(QStringView(html).mid(gt + 1, end - gt - 1));
}

bool hasBadWord(const QString &urlText) {
    const QString lowered = urlText.toLower();
    static const char *const words[] = {"logo",   "avatar", "identicon", "icon",   "emoji",
                                        "smil",   "loading", "symbol",   "sprite", "qrcode",
                                        "banner", "/ad/",  "/ads/"};
    for (const char *word : words) {
        if (lowered.contains(QLatin1String(word))) return true;
    }
    return false;
}

bool isOrdinalAlt(const QString &alt) {
    for (int i = 0; i < alt.size(); ++i) {
        if (alt.at(i) != u'第') continue;
        int j = i + 1;
        while (j < alt.size() && alt.at(j).isSpace()) ++j;
        const int digits = j;
        while (j < alt.size() && alt.at(j) >= u'0' && alt.at(j) <= u'9') ++j;
        if (j == digits) continue;
        while (j < alt.size() && alt.at(j).isSpace()) ++j;
        if (j < alt.size() && alt.at(j) == u'张') return true;
    }
    return false;
}

/// 这个标签是不是叫 @p literal（按 ASCII 不分大小写），可同时给出是开还是闭标签。
bool tagIsNamed(QStringView tag, const char *literal, bool *closing = nullptr) {
    if (tag.size() < 3 || tag.at(0) != u'<') return false;
    int i = 1;
    bool isClose = false;
    if (i < tag.size() && tag.at(i) == u'/') {
        isClose = true;
        ++i;
    }
    while (i < tag.size() && tag.at(i).isSpace()) ++i;
    const int nameStart = i;
    while (i < tag.size() && (tag.at(i).isLetterOrNumber() || tag.at(i) == u'_')) ++i;
    if (!tagNameIs(tag.mid(nameStart, i - nameStart), literal)) return false;
    if (closing != nullptr) *closing = isClose;
    return true;
}

/// 标题标签 `<h1>`…`<h6>` 的级别（1..6）；不是标题是 0。
int headingTagLevel(QStringView tag, bool *closing) {
    if (closing != nullptr) *closing = false;
    if (tag.size() < 3 || tag.at(0) != u'<') return 0;
    int i = 1;
    if (i < tag.size() && tag.at(i) == u'/') {
        if (closing != nullptr) *closing = true;
        ++i;
    }
    if (i + 1 >= tag.size()) return 0;
    if (tag.at(i) != u'h' && tag.at(i) != u'H') return 0;
    const QChar digit = tag.at(i + 1);
    if (digit < u'1' || digit > u'6') return 0;
    const QChar after = i + 2 < tag.size() ? tag.at(i + 2) : u'>';
    if (after != u'>' && !after.isSpace() && after != u'/') return 0;
    return digit.unicode() - '0';
}

/// 包住第 @p tokenIndex 个 token 的 `<figure>` 里第一段 `<figcaption>` 的文字；没有是空串。
QString figureCaptionAt(const QList<Token> &tokens, QStringView clean, int tokenIndex) {
    int open = -1;
    int depth = 0;
    for (int i = tokenIndex - 1; i >= 0; --i) {
        if (!tokens.at(i).tag) continue;
        const QStringView tag = clean.mid(tokens.at(i).start, tokens.at(i).end - tokens.at(i).start);
        bool closing = false;
        if (!tagIsNamed(tag, "figure", &closing)) continue;
        if (closing) {
            ++depth;
        } else {
            if (depth == 0) {
                open = i;
                break;
            }
            --depth;
        }
    }
    if (open < 0) return {};
    int close = -1;
    depth = 0;
    for (int i = open + 1; i < tokens.size(); ++i) {
        if (!tokens.at(i).tag) continue;
        const QStringView tag = clean.mid(tokens.at(i).start, tokens.at(i).end - tokens.at(i).start);
        bool closing = false;
        if (!tagIsNamed(tag, "figure", &closing)) continue;
        if (closing) {
            if (depth == 0) {
                close = i;
                break;
            }
            --depth;
        } else {
            ++depth;
        }
    }
    if (close < 0) return {};
    for (int i = open + 1; i < close; ++i) {
        if (!tokens.at(i).tag) continue;
        const QStringView tag = clean.mid(tokens.at(i).start, tokens.at(i).end - tokens.at(i).start);
        bool closing = false;
        if (tagIsNamed(tag, "figcaption", &closing)) {
            if (closing) continue;
            const int contentStart = tokens.at(i).end;
            int j = i + 1;
            for (; j < close; ++j) {
                if (!tokens.at(j).tag) continue;
                const QStringView inner =
                    clean.mid(tokens.at(j).start, tokens.at(j).end - tokens.at(j).start);
                bool innerClose = false;
                if (tagIsNamed(inner, "figcaption", &innerClose) && innerClose) break;
            }
            if (j >= close) return {};
            const QString text = plainText(clean.mid(contentStart, tokens.at(j).start - contentStart));
            if (!text.isEmpty()) return text.left(80);
            return {};
        }
    }
    return {};
}

/// 一句的结尾标点（中英文句号、叹号、问号）。
bool isSentenceEnd(QChar ch) {
    const ushort c = ch.unicode();
    return c == 0x3002 || c == 0xFF01 || c == 0xFF1F || c == 0xFF0E || ch == QLatin1Char('.') ||
           ch == QLatin1Char('!') || ch == QLatin1Char('?');
}

/// 图前面紧挨着的那一句（从最近一个句末标点之后开始，最多取末尾 240 字）。
QString lastSentenceBefore(const QString &text, qsizetype at) {
    const QString tail = text.left(at).trimmed();
    int i = int(tail.size()) - 1;
    while (i >= 0 && isSentenceEnd(tail.at(i))) --i;
    while (i >= 0 && !isSentenceEnd(tail.at(i))) --i;
    QString sentence = tail.mid(i + 1).trimmed();
    if (sentence.size() > 240) sentence = sentence.right(240);
    return sentence;
}

/// 指向图下方的说法（中文、日文）：文字在前、图在后面。
const QStringList &belowPointers() {
    static const QStringList words{
        QStringLiteral("下图"), QStringLiteral("如下"),  // i18n-ignore: 网页里的指向词，不是界面文案
        QStringLiteral("下写真"), QStringLiteral("下の画像"),  // i18n-ignore: 网页里的指向词
        QStringLiteral("下図"), QStringLiteral("下の写真")};  // i18n-ignore: 网页里的指向词
    return words;
}

/// 指向图上方的说法（中文、日文）。
const QStringList &abovePointers() {
    static const QStringList words{
        QStringLiteral("上图"), QStringLiteral("上の画像")};  // i18n-ignore: 网页里的指向词
    return words;
}

bool mentionsAny(const QString &text, const QStringList &words) {
    for (const QString &word : words) {
        if (text.contains(word, Qt::CaseInsensitive)) return true;
    }
    return false;
}

/// 这句里的英文 below/above 是不是在说图：前面隔空白紧跟 image、picture、as 这类词，
/// 或者它自己就是这句的最后一个词（后面只剩标点）。不分大小写、按整词。
bool mentionsEnglishPointer(const QString &sentence, const QString &word) {
    static const QStringList leaders{
        QStringLiteral("image"),   QStringLiteral("picture"), QStringLiteral("photo"),
        QStringLiteral("screenshot"), QStringLiteral("shown"), QStringLiteral("pictured"),
        QStringLiteral("seen"),    QStringLiteral("illustrated"), QStringLiteral("as")};
    const int n = int(sentence.size());
    const int length = int(word.size());
    int i = 0;
    while (i + length <= n) {
        if (sentence.mid(i, length).compare(word, Qt::CaseInsensitive) != 0) {
            ++i;
            continue;
        }
        const int end = i + length;
        const bool wholeWord = (i == 0 || !sentence.at(i - 1).isLetterOrNumber()) &&
                               (end == n || !sentence.at(end).isLetterOrNumber());
        if (!wholeWord) {
            i = end;
            continue;
        }
        bool lastWord = true;
        for (int j = end; j < n; ++j) {
            if (sentence.at(j).isLetterOrNumber()) {
                lastWord = false;
                break;
            }
        }
        if (lastWord) return true;
        int j = i;
        while (j > 0 && sentence.at(j - 1).isSpace()) --j;
        if (j < i) {
            const int wordEnd = j;
            while (j > 0 && sentence.at(j - 1).isLetterOrNumber()) --j;
            const QString previous = sentence.mid(j, wordEnd - j);
            if (leaders.contains(previous, Qt::CaseInsensitive)) return true;
        }
        i = end;
    }
    return false;
}

/// 这一句里有没有「说图」的指向词：中文、日文照旧，英文只认说图的写法。
bool mentionsPointer(const QString &sentence, bool below) {
    return mentionsAny(sentence, below ? belowPointers() : abovePointers()) ||
           mentionsEnglishPointer(sentence, below ? QStringLiteral("below") : QStringLiteral("above"));
}

/// 图紧挨着的上一个/下一个有内容的 token 是不是小标题里的文字（@p direction 为 -1 往前、+1 往后）。
bool adjacentToHeading(const QList<Token> &tokens, const QVector<bool> &textInHeading,
                       QStringView clean, int tokenIndex, int direction) {
    for (int j = tokenIndex + direction; j >= 0 && j < tokens.size(); j += direction) {
        const Token &token = tokens.at(j);
        if (!token.tag) {
            if (plainText(clean.mid(token.start, token.end - token.start)).isEmpty()) continue;
            return textInHeading.at(j);
        }
        const QStringView tag = clean.mid(token.start, token.end - token.start);
        if (isImgTag(tag)) return false;
    }
    return false;
}

bool startsWithMarkup(const QByteArray &body) {
    for (const char c : body) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') continue;
        return c == '<';
    }
    return false;
}

QString imageUrlKey(const QUrl &url) {
    return url.toString(QUrl::FullyEncoded);
}

QString imageIdOf(const QString &key) {
    return QString::fromLatin1(
        QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha1).toHex().left(6));
}

bool hasFourChars(QStringView slice) {
    int count = 0;
    if (slice.indexOf(u'&') < 0) {
        for (const QChar c : slice) {
            if (!c.isSpace() && ++count >= 4) return true;
        }
        return false;
    }
    const QString decoded = decodeEntities(slice);
    for (const QChar c : decoded) {
        if (!c.isSpace() && ++count >= 4) return true;
    }
    return false;
}

struct Candidate {
    QUrl url;
    QString key;
    QString alt;
    int tokenIndex = -1;
    qsizetype at = 0;
};

}  // namespace

AgentWebPictures::AgentWebPictures(AgentWebTransport *transport, QObject *parent)
    : QObject(parent),
      m_transport(transport),
      m_alive(std::make_shared<bool>(true)) {}

AgentWebPictures::~AgentWebPictures() {
    if (m_alive) *m_alive = false;
}

QList<AgentWebPictures::Found> AgentWebPictures::find(const QString &html, const QUrl &page) {
    const QString clean = dropNoise(html);
    const QStringView view(clean);
    const QList<Token> tokens = tokenize(clean);

    QList<Candidate> candidates;
    QString text;
    text.reserve(clean.size());
    QSet<QString> seen;
    quint8 headingMissingMask = 0;
    const QString pageKey = imageUrlKey(page);

    int k = 0;
    while (k < tokens.size()) {
        const Token &token = tokens.at(k);
        if (!token.tag) {
            appendDecoded(&text, view.mid(token.start, token.end - token.start));
            ++k;
            continue;
        }
        const QStringView tag = view.mid(token.start, token.end - token.start);
        const int heading = openingHeadingLevel(tag);
        if (heading > 0 && !(headingMissingMask & (1 << heading))) {
            int close = -1;
            for (int j = k + 1; j < tokens.size(); ++j) {
                if (!tokens.at(j).tag) continue;
                const Token &other = tokens.at(j);
                if (closingHeadingLevel(view.mid(other.start, other.end - other.start)) == heading) {
                    close = j;
                    break;
                }
            }
            if (close >= 0) {
                const QString section =
                    plainText(view.mid(token.end, tokens.at(close).start - token.end)).left(80);
                text += u' ';
                text += section;
                text += u' ';
                k = close + 1;
                continue;
            }
            headingMissingMask |= quint8(1 << heading);
        }
        if (isImgTag(tag)) {
            if (candidates.size() < kMaxPerPage) {
                const QHash<QString, QString> attrs =
                    parseAttributes(tag.mid(4, tag.size() - 5));
                QString raw;
                for (const char *key : {"data-src", "data-original", "data-lazy-src", "src"}) {
                    const QString value = attrs.value(QLatin1String(key)).trimmed();
                    if (!value.isEmpty()) {
                        raw = value;
                        break;
                    }
                }
                if (!raw.isEmpty()) {
                    QUrl resolved = page.resolved(QUrl(raw));
                    resolved.setFragment(QString());
                    const QString scheme = resolved.scheme().toLower();
                    const QString key = imageUrlKey(resolved);
                    const QString path = resolved.path(QUrl::FullyEncoded).toLower();
                    const int width = leadingDigits(attrs.value(QStringLiteral("width")));
                    const int height = leadingDigits(attrs.value(QStringLiteral("height")));
                    const QString withoutQuery = key.left(key.indexOf(u'?'));
                    const bool allowed =
                        (scheme == QLatin1String("http") || scheme == QLatin1String("https")) &&
                        !resolved.host().isEmpty() && !path.endsWith(QLatin1String(".svg")) &&
                        !(width > 0 && width < kMinWidth) &&
                        !(height > 0 && height < kMinHeight) && !hasBadWord(withoutQuery) &&
                        key != pageKey && !seen.contains(key);
                    if (allowed) {
                        seen.insert(key);
                        Candidate candidate;
                        candidate.url = resolved;
                        candidate.key = key;
                        candidate.alt =
                            plainText(QStringView(attrs.value(QStringLiteral("alt")))).left(80);
                        candidate.tokenIndex = k;
                        candidate.at = text.size();
                        candidates.append(candidate);
                    }
                }
            }
            ++k;
            continue;
        }
        if (isBlockForText(tag)) text += u' ';
        ++k;
    }

    if (candidates.isEmpty()) return {};

    // 侧向判定：每张图往前、往后最近一段至少 4 个字的文本之间隔着几个块级标签。
    QVector<int> cumBlocks(tokens.size() + 1, 0);
    QVector<QPair<int, int>> qualifying;  // 文本 token 下标 → 它之前的块级标签数
    for (int index = 0; index < tokens.size(); ++index) {
        const Token &token = tokens.at(index);
        int blocks = cumBlocks.at(index);
        if (token.tag) {
            const QStringView tag = view.mid(token.start, token.end - token.start);
            if (isSideBlockTag(tag)) ++blocks;
        } else if (hasFourChars(view.mid(token.start, token.end - token.start))) {
            qualifying.append({index, cumBlocks.at(index)});
        }
        cumBlocks[index + 1] = blocks;
    }

    int beforeCount = 0;
    int afterCount = 0;
    QVector<QPair<int, int>> distances(candidates.size());
    for (int i = 0; i < candidates.size(); ++i) {
        const int tokenIndex = candidates.at(i).tokenIndex;
        const auto it = std::lower_bound(
            qualifying.cbegin(), qualifying.cend(), tokenIndex,
            [](const QPair<int, int> &entry, int value) { return entry.first < value; });
        int before = 99;
        int after = 99;
        if (it != qualifying.cbegin()) {
            const auto previous = std::prev(it);
            before = cumBlocks.at(tokenIndex) - previous->second;
        }
        if (it != qualifying.cend()) after = it->second - cumBlocks.at(tokenIndex);
        distances[i] = {before, after};
        if (before < after) ++beforeCount;
        else if (after < before) ++afterCount;
    }
    int side = 0;
    const int total = int(candidates.size());
    if (beforeCount * 3 >= total * 2) side = -1;
    else if (afterCount * 3 >= total * 2) side = 1;

    // 原来判得出的网页（side != 0）结果不变。判不出时按顺序再看三样，先有结论的算：
    // <figcaption>、图前那句里的「下图 / 上图」这类指向词、图与小标题挨着；都没有结论才两边都给。
    QHash<int, QString> captions;  // candidates 下标 → figcaption 文字（这些图不参与整页判断）
    if (side == 0) {
        QVector<bool> textInHeading(tokens.size(), false);
        int headingLevel = 0;
        for (int i = 0; i < tokens.size(); ++i) {
            const Token &token = tokens.at(i);
            if (!token.tag) {
                textInHeading[i] = headingLevel > 0;
                continue;
            }
            const QStringView tag = view.mid(token.start, token.end - token.start);
            bool closing = false;
            const int level = headingTagLevel(tag, &closing);
            if (level > 0) headingLevel = closing ? 0 : level;
        }
        const int candidateCount = int(candidates.size());
        for (int i = 0; i < candidateCount; ++i) {
            const QString caption = figureCaptionAt(tokens, view, candidates.at(i).tokenIndex);
            if (!caption.isEmpty()) captions.insert(i, caption);
        }
        int pointerBefore = 0;
        int pointerAfter = 0;
        int headingBefore = 0;
        int headingAfter = 0;
        for (int i = 0; i < candidateCount; ++i) {
            if (captions.contains(i)) continue;  // 带 figcaption 的图不参与整页判断
            const qsizetype at = candidates.at(i).at;
            const QString previous = lastSentenceBefore(text, at);
            if (mentionsPointer(previous, true)) ++pointerBefore;
            // 相反的证据：图前那句指着上面那张图（写着「上图」「above」），说明它说的不是这张图。
            if (mentionsPointer(previous, false)) ++pointerAfter;
            const int tokenIndex = candidates.at(i).tokenIndex;
            if (adjacentToHeading(tokens, textInHeading, view, tokenIndex, -1)) ++headingAfter;
            if (adjacentToHeading(tokens, textInHeading, view, tokenIndex, 1)) ++headingBefore;
        }
        if (pointerBefore >= 2 && pointerAfter == 0) {
            side = -1;  // 归前面：说明取图前面的那句话
        } else if (headingAfter >= 2 && headingAfter >= 2 * headingBefore) {
            side = 1;  // 图紧跟在小标题后面：归后面
        } else if (headingBefore >= 2 && headingBefore >= 2 * headingAfter) {
            side = -1;  // 图后面紧接着下一个小标题：归前面
        }
    }

    const QString pageTitle = pageTitleOf(html);
    QList<Found> found;
    found.reserve(candidates.size());
    for (int i = 0; i < int(candidates.size()); ++i) {
        const Candidate &candidate = candidates.at(i);
        const qsizetype at = candidate.at;
        const qsizetype start = qMax<qsizetype>(0, at - 300);
        const QString beforeWindow =
            text.mid(start, at - start).simplified();
        const QString afterWindow = text.mid(at, 300).simplified();
        QString words;
        if (captions.contains(i)) {
            words = captions.value(i);
        } else if (side < 0) {
            words = beforeWindow.right(80);
        } else if (side > 0) {
            words = afterWindow.left(80);
        } else {
            words = beforeWindow.right(50) + QStringLiteral(" ▣ ") + afterWindow.left(40);
        }
        QString alt = candidate.alt;
        if (!alt.isEmpty() && (isOrdinalAlt(alt) || (!pageTitle.isEmpty() && alt == pageTitle))) {
            alt.clear();
        }
        if (!alt.isEmpty() && !captions.contains(i)) words = alt + QStringLiteral(" | ") + words;
        found.append(Found{candidate.url, words});
    }
    // 同一页里说明一模一样的几张图只留最后一张；留下的按它自己的先后。
    QList<Found> kept;
    kept.reserve(found.size());
    QSet<QString> keptWords;
    for (int i = int(found.size()) - 1; i >= 0; --i) {
        const Found &item = found.at(i);
        if (keptWords.contains(item.words)) continue;
        keptWords.insert(item.words);
        kept.prepend(item);
    }
    return kept;
}

QStringList AgentWebPictures::list(const QString &html, const QUrl &page, int limit) {
    QStringList rows;
    if (limit <= 0) return rows;
    const QList<Found> found = find(html, page);
    if (found.isEmpty()) return rows;
    QString site = page.host().toLower();
    if (site.startsWith(QLatin1String("www."))) site.remove(0, 4);
    for (const Found &item : found) {
        if (rows.size() >= limit) break;
        const QString key = imageUrlKey(item.url);
        const QString id = imageIdOf(key);
        m_known.insert(id, Entry{item.url, site});
        rows.append(id + QStringLiteral(" | ") + item.words);
    }
    return rows;
}

void AgentWebPictures::fetchHtml(const QUrl &url, int timeoutMs, std::function<bool()> wanted,
                                 std::function<void(const QString &html, const QUrl &finalUrl)>
                                     done) {
    auto alive = m_alive;
    static const QByteArray accept = QByteArrayLiteral("text/html,application/xhtml+xml,*/*;q=0.1");
    agentWebGet(m_transport, url, accept, timeoutMs, std::move(wanted),
                [alive, done = std::move(done)](const AgentToolResult &problem,
                                                const QUrl &finalUrl,
                                                const AgentHttpResponse &response) {
                    if (alive && !*alive) return;
                    if (!problem.error.isEmpty() || !response.ok) {
                        if (done) done(QString(), finalUrl);
                        return;
                    }
                    if (done) {
                        done(AgentWebPolicy::decodeText(response.body, response.contentType),
                             finalUrl);
                    }
                });
}

void AgentWebPictures::probe(const QString &id, int timeoutMs, std::function<bool()> wanted,
                             std::function<void(bool ok)> done) {
    auto alive = m_alive;
    download(id, timeoutMs, std::move(wanted), false, false,
             [alive, done = std::move(done)](bool ok, const QImage &, const QString &) {
                 if (alive && !*alive) return;
                 if (done) done(ok);
             });
}

void AgentWebPictures::load(const QString &id,
                            std::function<void(const QImage &image, const QString &site)> done) {
    auto alive = m_alive;
    download(id, AgentWebPolicy::kTimeoutMs, [] { return true; }, true, true,
             [alive, done = std::move(done)](bool ok, const QImage &image, const QString &site) {
                 if (alive && !*alive) return;
                 if (done) done(ok ? image : QImage(), site);
             });
}

void AgentWebPictures::download(
    const QString &id, int timeoutMs, std::function<bool()> wanted, bool requireMinSize,
    bool keepImage,
    std::function<void(bool ok, const QImage &image, const QString &site)> done) {
    auto alive = m_alive;
    auto finished = std::make_shared<bool>(false);
    auto once = [finished, done = std::move(done)](bool ok, const QImage &image,
                                                   const QString &site) {
        if (*finished) return;
        *finished = true;
        if (done) done(ok, image, site);
    };
    const auto it = m_known.constFind(id);
    if (it == m_known.constEnd()) {
        once(false, QImage(), QString());
        return;
    }
    const Entry entry = it.value();
    if (m_transport == nullptr) {
        once(false, QImage(), entry.site);
        return;
    }
    static const QByteArray withWebp = QByteArrayLiteral("image/webp,image/png,image/jpeg,image/*;q=0.5");
    static const QByteArray withoutWebp = QByteArrayLiteral("image/png,image/jpeg,image/*;q=0.5");
    agentWebGet(
        m_transport, entry.url, ImageDecode::webpAvailable() ? withWebp : withoutWebp, timeoutMs,
        std::move(wanted),
        [alive, entry, requireMinSize, keepImage, once](const AgentToolResult &problem,
                                                        const QUrl &,
                                                        const AgentHttpResponse &response) {
            if (alive && !*alive) return;
            if (!problem.error.isEmpty() || !response.ok) {
                once(false, QImage(), entry.site);
                return;
            }
            if (response.truncated || response.body.size() > AgentWebPolicy::kMaxResponseBytes ||
                startsWithMarkup(response.body)) {
                once(false, QImage(), entry.site);
                return;
            }
            QImage image = ImageDecode::decode(response.body);
            if (image.isNull() ||
                (requireMinSize && (image.width() < kMinWidth || image.height() < kMinHeight))) {
                once(false, QImage(), entry.site);
                return;
            }
            if (keepImage) {
                if (qMax(image.width(), image.height()) > kMaxPictureSide) {
                    image = image.scaled(kMaxPictureSide, kMaxPictureSide, Qt::KeepAspectRatio,
                                         Qt::SmoothTransformation);
                }
                once(true, image, entry.site);
            } else {
                once(true, QImage(), entry.site);
            }
        });
}
