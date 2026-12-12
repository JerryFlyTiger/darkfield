// DocumentStore 單元測試（設計稿 05 §5：incremental change 的各種 range）。
// 規則依 LSP 3.17 "textDocument/didChange"：contentChanges 依序套用。

#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lsp/DocumentStore.h"

using namespace darkfield;
using Result = DocumentStore::ChangeResult;

namespace {

const std::string kUri = "file:///a.sv";

DocumentChange edit(uint32_t l0, uint32_t c0, uint32_t l1, uint32_t c1, std::string text) {
    return DocumentChange{Utf16Range{{l0, c0}, {l1, c1}}, std::move(text)};
}

DocumentChange full(std::string text) {
    return DocumentChange{std::nullopt, std::move(text)};
}

/// 開一份文件、套一批 changes，回傳結果內容。套用失敗時回 "<失敗>"。
std::string apply(std::string initial, std::vector<DocumentChange> changes) {
    DocumentStore store;
    store.open(kUri, std::move(initial), 1);
    if (store.change(kUri, 2, changes) != Result::Applied)
        return "<失敗>";
    return store.find(kUri)->text;
}

} // namespace

TEST_CASE("DocumentStore: open 之後 find 得到內容與 version", "[proxy][documents]") {
    DocumentStore store;
    CHECK(store.find(kUri) == nullptr);
    store.open(kUri, "abc", 3);
    const Document* doc = store.find(kUri);
    REQUIRE(doc != nullptr);
    CHECK(doc->text == "abc");
    CHECK(doc->version == 3);
    CHECK(store.size() == 1);
}

TEST_CASE("DocumentStore: 重複 open 整份覆寫", "[proxy][documents]") {
    DocumentStore store;
    store.open(kUri, "abc", 1);
    store.open(kUri, "xyz", 7);
    CHECK(store.find(kUri)->text == "xyz");
    CHECK(store.find(kUri)->version == 7);
    CHECK(store.size() == 1);
}

TEST_CASE("DocumentStore: 沒有 range 的 change 是整份取代", "[proxy][documents]") {
    CHECK(apply("abc\ndef", {full("new")}) == "new");
    CHECK(apply("abc", {full("")}) == "");
}

TEST_CASE("DocumentStore: 插入、刪除、取代", "[proxy][documents]") {
    CHECK(apply("abcdef", {edit(0, 3, 0, 3, "XY")}) == "abcXYdef");   // 插入
    CHECK(apply("abcdef", {edit(0, 1, 0, 4, "")}) == "aef");          // 刪除
    CHECK(apply("abcdef", {edit(0, 1, 0, 4, "Z")}) == "aZef");        // 取代
    CHECK(apply("abc", {edit(0, 0, 0, 0, "^")}) == "^abc");           // 開頭
    CHECK(apply("abc", {edit(0, 3, 0, 3, "$")}) == "abc$");           // 結尾
    CHECK(apply("", {edit(0, 0, 0, 0, "x")}) == "x");                 // 空文件
}

TEST_CASE("DocumentStore: 跨行的 range", "[proxy][documents]") {
    CHECK(apply("ab\ncd\nef", {edit(0, 1, 2, 1, "-")}) == "a-f");
    // 刪掉整個換行，兩行接起來
    CHECK(apply("ab\ncd", {edit(0, 2, 1, 0, "")}) == "abcd");
    // 插入換行
    CHECK(apply("abcd", {edit(0, 2, 0, 2, "\n")}) == "ab\ncd");
}

TEST_CASE("DocumentStore: CRLF 文件的 range", "[proxy][documents]") {
    CHECK(apply("ab\r\ncd", {edit(1, 0, 1, 1, "X")}) == "ab\r\nXd");
    // 刪掉整個 CRLF
    CHECK(apply("ab\r\ncd", {edit(0, 2, 1, 0, "")}) == "abcd");
    // 夾到行尾：character 超過行長時停在 "\r" 之前
    CHECK(apply("ab\r\ncd", {edit(0, 9, 0, 9, "!")}) == "ab!\r\ncd");
}

TEST_CASE("DocumentStore: UTF-16 range 碰到中文與 emoji", "[proxy][documents]") {
    // 「中」是 1 code unit，😀 是 2
    CHECK(apply("中文😀x", {edit(0, 1, 0, 2, "")}) == "中😀x");
    CHECK(apply("中文😀x", {edit(0, 2, 0, 4, "E")}) == "中文Ex");
    CHECK(apply("中文😀x", {edit(0, 4, 0, 4, "!")}) == "中文😀!x");
    // 插入的內容本身是多位元組
    CHECK(apply("ab", {edit(0, 1, 0, 1, "😀")}) == "a😀b");
}

TEST_CASE("DocumentStore: 多筆 changes 依序套用，後一筆以前一筆的結果為準", "[proxy][documents]") {
    // 第一筆在開頭插一行，第二筆的 (1, 0) 指的是插入後的第 1 行（原本的 "abc"）。
    CHECK(apply("abc", {edit(0, 0, 0, 0, "first\n"), edit(1, 0, 1, 1, "A")}) == "first\nAbc");
    // 整份取代之後再做 incremental
    CHECK(apply("old", {full("new text"), edit(0, 3, 0, 3, "!")}) == "new! text");
    // 同一個位置連打三個字
    CHECK(apply("", {edit(0, 0, 0, 0, "a"), edit(0, 1, 0, 1, "b"), edit(0, 2, 0, 2, "c")}) ==
          "abc");
}

TEST_CASE("DocumentStore: range 超出文件，夾到結尾", "[proxy][documents]") {
    CHECK(apply("abc", {edit(9, 0, 9, 0, "!")}) == "abc!");
    CHECK(apply("abc\n", {edit(1, 5, 1, 5, "!")}) == "abc\n!");
    CHECK(apply("abc", {edit(0, 1, 9, 9, "")}) == "a");
}

TEST_CASE("DocumentStore: 成功的 change 更新 version", "[proxy][documents]") {
    DocumentStore store;
    store.open(kUri, "abc", 1);
    std::vector<DocumentChange> changes{edit(0, 0, 0, 0, "x")};
    REQUIRE(store.change(kUri, 5, changes) == Result::Applied);
    CHECK(store.find(kUri)->version == 5);
    // 空的 changes 也算成功，只更新 version
    REQUIRE(store.change(kUri, 6, {}) == Result::Applied);
    CHECK(store.find(kUri)->version == 6);
    CHECK(store.find(kUri)->text == "xabc");
}

TEST_CASE("DocumentStore: 沒開啟的文件 change 回 UnknownDocument", "[proxy][documents]") {
    DocumentStore store;
    store.open("file:///other.sv", "abc", 1);
    std::vector<DocumentChange> changes{full("x")};
    CHECK(store.change(kUri, 2, changes) == Result::UnknownDocument);
    CHECK(store.find(kUri) == nullptr);
    CHECK(store.find("file:///other.sv")->text == "abc");
    CHECK(store.size() == 1);
}

TEST_CASE("DocumentStore: start 在 end 之後回 InvalidRange，整批不套用", "[proxy][documents]") {
    DocumentStore store;
    store.open(kUri, "abc\ndef", 1);

    std::vector<DocumentChange> reversed{edit(0, 2, 0, 1, "X")};
    CHECK(store.change(kUri, 2, reversed) == Result::InvalidRange);
    CHECK(store.find(kUri)->text == "abc\ndef");
    CHECK(store.find(kUri)->version == 1);

    // 跨行反向
    std::vector<DocumentChange> reversedLines{edit(1, 0, 0, 0, "X")};
    CHECK(store.change(kUri, 2, reversedLines) == Result::InvalidRange);

    // 第一筆合法、第二筆反向：第一筆也不生效
    std::vector<DocumentChange> mixed{edit(0, 0, 0, 0, "first"), edit(0, 3, 0, 1, "")};
    CHECK(store.change(kUri, 3, mixed) == Result::InvalidRange);
    CHECK(store.find(kUri)->text == "abc\ndef");
    CHECK(store.find(kUri)->version == 1);
}

TEST_CASE("DocumentStore: 以換算後的 offset 判斷反向", "[proxy][documents]") {
    // start (0, 99) 夾到第 0 行行尾（offset 3），end (1, 0) 是 offset 4：不是反向
    CHECK(apply("abc\ndef", {edit(0, 99, 1, 0, "")}) == "abcdef");
    // start、end 都指在同一個 surrogate pair 的前後半：start 退到開頭、end 也退到開頭，空範圍
    CHECK(apply("a😀b", {edit(0, 2, 0, 2, "|")}) == "a|😀b");
    // start 指在 surrogate 中間（退到 offset 1），end 在它之後：刪掉整個 emoji
    CHECK(apply("a😀b", {edit(0, 2, 0, 3, "")}) == "ab");
}

TEST_CASE("DocumentStore: close", "[proxy][documents]") {
    DocumentStore store;
    store.open(kUri, "abc", 1);
    CHECK(store.close(kUri));
    CHECK(store.find(kUri) == nullptr);
    CHECK(store.size() == 0);
    CHECK_FALSE(store.close(kUri));
}

TEST_CASE("DocumentStore: uris 依字典序", "[proxy][documents]") {
    DocumentStore store;
    store.open("file:///c.sv", "", 1);
    store.open("file:///a.sv", "", 1);
    store.open("file:///b.sv", "", 1);
    CHECK(store.uris() == std::vector<std::string>{"file:///a.sv", "file:///b.sv", "file:///c.sv"});
    store.close("file:///b.sv");
    CHECK(store.uris() == std::vector<std::string>{"file:///a.sv", "file:///c.sv"});
}
