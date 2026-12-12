// UTF-16 position ↔ byte offset 表格測試（設計稿 05 §3.4：ASCII、中文註解、emoji、CRLF、
// 檔尾沒有換行）。規則見 src/lsp/Utf16.h。

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lsp/Utf16.h"

using namespace darkfield;

namespace {

struct Row {
    std::string_view text;
    size_t offset;
    Utf16Position position;
};

// 雙向都成立的列：offset 落在字元邊界。
const std::vector<Row> kBothWays = {
    // ASCII，檔尾沒有換行
    {"abc\ndef", 0, {0, 0}},
    {"abc\ndef", 3, {0, 3}},
    {"abc\ndef", 4, {1, 0}},
    {"abc\ndef", 7, {1, 3}},
    // 檔尾有換行：最後一個 offset 是空的第 2 行
    {"a\n", 1, {0, 1}},
    {"a\n", 2, {1, 0}},
    // 空行
    {"a\n\nb", 2, {1, 0}},
    {"a\n\nb", 3, {2, 0}},
    // 空文件
    {"", 0, {0, 0}},
    // 中文註解：「中」「文」各 3 bytes、1 code unit
    {"// 中文\nx", 3, {0, 3}},
    {"// 中文\nx", 6, {0, 4}},
    {"// 中文\nx", 9, {0, 5}},
    {"// 中文\nx", 10, {1, 0}},
    {"// 中文\nx", 11, {1, 1}},
    // emoji：😀 是 U+1F600，UTF-8 4 bytes、UTF-16 surrogate pair 2 code units
    {"a😀b", 0, {0, 0}},
    {"a😀b", 1, {0, 1}},
    {"a😀b", 5, {0, 3}},
    {"a😀b", 6, {0, 4}},
    // 2 bytes 的字元：é 是 U+00E9
    {"éx", 2, {0, 1}},
    // CRLF
    {"ab\r\ncd", 2, {0, 2}},
    {"ab\r\ncd", 4, {1, 0}},
    {"ab\r\ncd", 6, {1, 2}},
    {"ab\r\n", 4, {1, 0}},
    // 單獨的 CR 也是行尾
    {"ab\rcd", 3, {1, 0}},
    {"ab\rcd", 5, {1, 2}},
    // CR 後面接 CR：兩個行尾
    {"a\r\rb", 2, {1, 0}},
    {"a\r\rb", 3, {2, 0}},
    // 混用三種行尾
    {"a\nb\r\nc\rd", 2, {1, 0}},
    {"a\nb\r\nc\rd", 5, {2, 0}},
    {"a\nb\r\nc\rd", 7, {3, 0}},
    // 第二行有 emoji
    {"x\n😀😀y", 10, {1, 4}},
    {"x\n😀😀y", 11, {1, 5}},
};

} // namespace

TEST_CASE("Utf16: offset → position 表格", "[proxy][utf16]") {
    for (const auto& row : kBothWays) {
        INFO("text=" << row.text << " offset=" << row.offset);
        auto p = offsetToUtf16Position(row.text, row.offset);
        CHECK(p.line == row.position.line);
        CHECK(p.character == row.position.character);
    }
}

TEST_CASE("Utf16: position → offset 表格", "[proxy][utf16]") {
    for (const auto& row : kBothWays) {
        INFO("text=" << row.text << " line=" << row.position.line
                     << " character=" << row.position.character);
        CHECK(utf16PositionToOffset(row.text, row.position) == row.offset);
    }
}

TEST_CASE("Utf16: offset 落在 UTF-8 序列中間，退到字元開頭", "[proxy][utf16]") {
    // 😀 佔 offset 1..4
    for (size_t off : {2u, 3u, 4u})
        CHECK(offsetToUtf16Position("a😀b", off) == Utf16Position{0, 1});
    // 「中」佔 3..5
    CHECK(offsetToUtf16Position("// 中文", 4) == Utf16Position{0, 3});
    CHECK(offsetToUtf16Position("// 中文", 5) == Utf16Position{0, 3});
    CHECK(offsetToUtf16Position("éx", 1) == Utf16Position{0, 0});
}

TEST_CASE("Utf16: position 指在 surrogate pair 中間，退到字元開頭", "[proxy][utf16]") {
    CHECK(utf16PositionToOffset("a😀b", {0, 2}) == 1);
    CHECK(utf16PositionToOffset("x\n😀😀y", {1, 1}) == 2);
    CHECK(utf16PositionToOffset("x\n😀😀y", {1, 3}) == 6);
}

TEST_CASE("Utf16: offset 指在 CRLF 的 LF 上，視為行尾", "[proxy][utf16]") {
    CHECK(offsetToUtf16Position("ab\r\ncd", 3) == Utf16Position{0, 2});
    CHECK(offsetToUtf16Position("\r\n", 1) == Utf16Position{0, 0});
}

TEST_CASE("Utf16: character 超過行長，夾到行尾（不含行尾字元）", "[proxy][utf16]") {
    CHECK(utf16PositionToOffset("abc\ndef", {0, 99}) == 3);
    CHECK(utf16PositionToOffset("ab\r\ncd", {0, 3}) == 2);
    CHECK(utf16PositionToOffset("ab\r\ncd", {0, 99}) == 2);
    CHECK(utf16PositionToOffset("ab\rcd", {0, 99}) == 2);
    CHECK(utf16PositionToOffset("abc\ndef", {1, 99}) == 7);
    CHECK(utf16PositionToOffset("a😀", {0, 99}) == 5);
}

TEST_CASE("Utf16: line 超過最後一行，視為文件結尾", "[proxy][utf16]") {
    CHECK(utf16PositionToOffset("abc\ndef", {2, 0}) == 7);
    CHECK(utf16PositionToOffset("abc\ndef", {99, 99}) == 7);
    CHECK(utf16PositionToOffset("a\n", {5, 0}) == 2);
    CHECK(utf16PositionToOffset("", {1, 1}) == 0);
    // 行數剛好存在時不受影響：檔尾換行之後的空行是第 1 行。
    CHECK(utf16PositionToOffset("a\n", {1, 0}) == 2);
}

TEST_CASE("Utf16: offset 超過文件長度，視為文件結尾", "[proxy][utf16]") {
    CHECK(offsetToUtf16Position("abc\ndef", 100) == Utf16Position{1, 3});
    CHECK(offsetToUtf16Position("", 5) == Utf16Position{0, 0});
    CHECK(offsetToUtf16Position("a\n", 3) == Utf16Position{1, 0});
}

TEST_CASE("Utf16: 不合法的 UTF-8，照 WHATWG 的 maximal subpart 切成 U+FFFD", "[proxy][utf16]") {
    // 單一不合法位元組：1 code unit
    CHECK(offsetToUtf16Position("a\xFF" "b", 2) == Utf16Position{0, 2});
    CHECK(utf16PositionToOffset("a\xFF" "b", {0, 2}) == 2);
    // 孤立的 continuation byte
    CHECK(offsetToUtf16Position("\x80\x80x", 2) == Utf16Position{0, 2});
    // 3 bytes 序列只有前 2 bytes（E4 B8 是「中」的前綴）：整段是一個 U+FFFD，後面的 x 另算
    CHECK(offsetToUtf16Position("\xE4\xB8x", 2) == Utf16Position{0, 1});
    CHECK(offsetToUtf16Position("\xE4\xB8x", 3) == Utf16Position{0, 2});
    CHECK(utf16PositionToOffset("\xE4\xB8x", {0, 1}) == 2);
    // 截斷的序列在 U+FFFD 中間：退到開頭
    CHECK(offsetToUtf16Position("\xE4\xB8x", 1) == Utf16Position{0, 0});
    // 文件結尾被截斷的 4 bytes 序列：一個 U+FFFD
    CHECK(offsetToUtf16Position("a\xF0\x9F\x98", 4) == Utf16Position{0, 2});
    // 不合法位元組後面緊接換行：換行不被吃掉
    CHECK(offsetToUtf16Position("\xE4\nx", 2) == Utf16Position{1, 0});
    CHECK(utf16PositionToOffset("\xE4\nx", {1, 1}) == 3);
    // overlong（C0 80）：C0 不是合法的 lead byte，80 也不是，兩個 U+FFFD
    CHECK(offsetToUtf16Position("\xC0\x80", 2) == Utf16Position{0, 2});
    // E0 80 80 是 overlong：E0 後面必須是 A0..BF，所以 E0、80、80 各一個 U+FFFD
    CHECK(offsetToUtf16Position("\xE0\x80\x80", 3) == Utf16Position{0, 3});
    // F0 80 80 80 是 overlong：F0 後面必須是 90..BF，所以四個位元組各一個 U+FFFD
    CHECK(offsetToUtf16Position("\xF0\x80\x80\x80", 4) == Utf16Position{0, 4});
    // 對照組：F0 90 80 80 是 U+10000，合法的最小四位元組字元，2 code units
    CHECK(offsetToUtf16Position("\xF0\x90\x80\x80", 4) == Utf16Position{0, 2});
    // surrogate 的 UTF-8 編碼（ED A0 80）不合法：ED 後面必須是 80..9F
    CHECK(offsetToUtf16Position("\xED\xA0\x80", 3) == Utf16Position{0, 3});
    // 超過 U+10FFFF（F4 90 80 80）不合法：F4 後面必須是 80..8F
    CHECK(offsetToUtf16Position("\xF4\x90\x80\x80", 4) == Utf16Position{0, 4});
    // 合法的邊界值：U+10FFFF（F4 8F BF BF）是 2 code units
    CHECK(offsetToUtf16Position("\xF4\x8F\xBF\xBF", 4) == Utf16Position{0, 2});
    // F5 以上不是合法的 lead byte
    CHECK(offsetToUtf16Position("\xF5\x80", 2) == Utf16Position{0, 2});
}

TEST_CASE("Utf16: 所有 offset 來回換算自洽", "[proxy][utf16]") {
    std::vector<std::string_view> texts = {
        "abc\ndef", "// 中文\nx", "a😀b", "ab\r\ncd", "a\r\rb", "a\nb\r\nc\rd",
        "x\n😀😀y", "a\xFF" "b\xE4\xB8x\xF0\x9F\x98", "", "\r\n\r\n", "é\r😀\n中",
    };
    for (auto text : texts) {
        for (size_t off = 0; off <= text.size() + 1; ++off) {
            INFO("text=" << text << " offset=" << off);
            auto p = offsetToUtf16Position(text, off);
            size_t back = utf16PositionToOffset(text, p);
            // 退回的一定是字元邊界，不會超過原 offset，也不會超過文件長度。
            CHECK(back <= std::min(off, text.size()));
            // 邊界上的 offset 換回來仍是同一個 position。
            CHECK(offsetToUtf16Position(text, back) == p);
        }
    }
}
