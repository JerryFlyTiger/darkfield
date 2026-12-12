#include "lsp/Utf16.h"

#include <algorithm>

namespace darkfield {

namespace {

struct DecodedChar {
    size_t bytes;
    uint32_t units;
};

/// 解碼 `text[i]` 開頭的一個字元（i < text.size()），照 WHATWG Encoding Standard §8.1.1
/// 的 UTF-8 decoder：lead byte 決定長度與第二個位元組的合法範圍，序列在中途遇到不合法的
/// 位元組時，已讀的部分算一個 U+FFFD，那個位元組不吃掉。
///
/// 換行字元（0x0A、0x0D）落在 ASCII，不可能被當成 continuation byte 吃掉，
/// 所以呼叫端可以直接逐位元組找行尾。
DecodedChar decodeOne(std::string_view text, size_t i) {
    auto byte = [&](size_t k) { return static_cast<unsigned char>(text[k]); };
    unsigned char lead = byte(i);
    if (lead < 0x80)
        return {1, 1};

    size_t needed = 0;
    unsigned char lower = 0x80;
    unsigned char upper = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) {
        needed = 1;
    }
    else if (lead >= 0xE0 && lead <= 0xEF) {
        needed = 2;
        if (lead == 0xE0)
            lower = 0xA0; // 擋 overlong
        if (lead == 0xED)
            upper = 0x9F; // 擋 surrogate
    }
    else if (lead >= 0xF0 && lead <= 0xF4) {
        needed = 3;
        if (lead == 0xF0)
            lower = 0x90; // 擋 overlong
        if (lead == 0xF4)
            upper = 0x8F; // 擋 U+10FFFF 以上
    }
    else {
        return {1, 1}; // 80..C1、F5..FF 不是合法的 lead byte
    }

    size_t j = i + 1;
    for (size_t k = 0; k < needed; ++k, ++j) {
        if (j >= text.size() || byte(j) < lower || byte(j) > upper)
            return {j - i, 1}; // maximal subpart 換成一個 U+FFFD
        lower = 0x80;
        upper = 0xBF;
    }
    return {j - i, needed == 3 ? 2u : 1u};
}

bool isLineBreak(char c) {
    return c == '\n' || c == '\r';
}

/// `text[i]` 是行尾的開頭時，回傳行尾佔幾個位元組（"\r\n" 是 2）。
size_t lineBreakBytes(std::string_view text, size_t i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
        return 2;
    return 1;
}

} // namespace

size_t utf16PositionToOffset(std::string_view text, Utf16Position position) {
    size_t i = 0;
    for (uint32_t line = 0; line < position.line; ++line) {
        while (i < text.size() && !isLineBreak(text[i]))
            ++i;
        if (i >= text.size())
            return text.size(); // line 超過最後一行
        i += lineBreakBytes(text, i);
    }

    uint32_t character = 0;
    while (i < text.size() && !isLineBreak(text[i])) {
        DecodedChar c = decodeOne(text, i);
        if (character + c.units > position.character)
            break; // 剛好到了，或指在 surrogate pair 中間（退到字元開頭）
        character += c.units;
        i += c.bytes;
    }
    return i;
}

Utf16Position offsetToUtf16Position(std::string_view text, size_t offset) {
    offset = std::min(offset, text.size());
    Utf16Position position;
    size_t i = 0;
    while (i < offset) {
        if (isLineBreak(text[i])) {
            size_t n = lineBreakBytes(text, i);
            if (i + n > offset)
                break; // 指在 "\r\n" 的 "\n" 上：視為行尾
            i += n;
            ++position.line;
            position.character = 0;
            continue;
        }
        DecodedChar c = decodeOne(text, i);
        if (i + c.bytes > offset)
            break; // 指在 UTF-8 序列中間：退到字元開頭
        position.character += c.units;
        i += c.bytes;
    }
    return position;
}

} // namespace darkfield
