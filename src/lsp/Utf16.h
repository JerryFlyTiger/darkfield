#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

// LSP position（UTF-16 code unit）與 UTF-8 buffer 的 byte offset 雙向換算。
// 設計稿 05 §3.4、backlog「LSP 語意補全」開工前提 7。純字串，不連結 slang。
//
// 規則（LSP 3.17 "Text Documents" / "Position"）：
// - 行尾是 "\n"、"\r\n"、"\r" 三種。
// - character 以 UTF-16 code unit 計：U+10000 以上的字元（UTF-8 四位元組）算 2。
// - character 超過該行長度時，視為該行行尾（spec："defaults back to the line length"）。
//
// 本檔自訂的規則（spec 沒規定）：
// - line 超過最後一行：視為文件結尾。
// - 不合法的 UTF-8：照 WHATWG Encoding Standard 的 UTF-8 decoder 切成 U+FFFD，
//   每個 U+FFFD 算一個字元、1 個 code unit。那個 decoder 把「合法序列的最長前綴」
//   （maximal subpart）換成一個 U+FFFD，不合法的那個位元組留給下一個字元重新判斷；
//   overlong、surrogate（ED A0..BF）、超過 U+10FFFF 都算不合法。
//   編輯器實際怎麼解碼不合法的位元組**沒查**，這裡只保證自身一致、不崩潰。
// - 落在字元中間的位置一律往前退到該字元的開頭（§3.4）：
//   position 指在 surrogate pair 中間、offset 指在 UTF-8 多位元組序列中間都是。
// - offset 指在 "\r\n" 的 "\n" 上：視為該行行尾（"\r" 的位置）。

namespace darkfield {

struct Utf16Position {
    uint32_t line = 0;
    uint32_t character = 0;

    friend bool operator==(const Utf16Position&, const Utf16Position&) = default;
};

/// position → byte offset。結果一定在 [0, text.size()]，且落在字元邊界。
size_t utf16PositionToOffset(std::string_view text, Utf16Position position);

/// byte offset → position。offset 超過 `text.size()` 時視為文件結尾。
Utf16Position offsetToUtf16Position(std::string_view text, size_t offset);

} // namespace darkfield
