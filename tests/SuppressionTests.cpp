// 診斷抑制機制（設計稿 09 §3）：原始碼註解指示 `darkfield: ignore` 與
// `SuppressionConfig::disabledCodes`。

#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "Diagnostic.h"
#include "analysis/Suppression.h"
#include "slang/text/SourceManager.h"

using namespace darkfield;

namespace {

/// 在 `text` 裡找 `marker` 出現的位置，回傳對應的 SourceLocation。
/// 找不到就讓測試直接失敗（REQUIRE），不要默默回一個無效位置。
slang::SourceLocation locationAt(std::string_view text, const slang::SourceBuffer& buffer,
                                 std::string_view marker) {
    size_t pos = text.find(marker);
    REQUIRE(pos != std::string_view::npos);
    return slang::SourceLocation(buffer.id, pos);
}

Diagnostic makeDiag(std::string code, slang::SourceLocation loc) {
    Diagnostic d;
    d.code = std::move(code);
    d.severity = Severity::Error;
    d.message = "訊息內容與抑制無關";
    d.location = loc;
    return d;
}

} // namespace

TEST_CASE("同一行的 darkfield: ignore 指定碼時抑制該碼", "[suppression]") {
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    foo(); // darkfield: ignore CFGDB-001\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("同一行的指示只涵蓋列出的碼，其他碼不受影響", "[suppression]") {
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    foo(); // darkfield: ignore CFGDB-001\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-005");
}

TEST_CASE("上一行是整行註解時，指示涵蓋下一行的錨點", "[suppression]") {
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    // darkfield: ignore CFGDB-001\n"
        "    foo();\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("上一行不是整行註解（前面還有程式碼）時不抑制", "[suppression]") {
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    bar(); // darkfield: ignore CFGDB-001\n"
        "    foo();\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-001");
}

TEST_CASE("隔了兩行的指示不抑制", "[suppression]") {
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    // darkfield: ignore CFGDB-001\n"
        "    bar();\n"
        "    foo();\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-001");
}

TEST_CASE("多個碼用空白分隔", "[suppression]") {
    std::string text = "foo(); // darkfield: ignore CFGDB-001 CFGDB-005\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc),
                                     makeDiag("CFGDB-004", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-004");
}

TEST_CASE("多個碼用逗號分隔", "[suppression]") {
    std::string text = "foo(); // darkfield: ignore CFGDB-001,CFGDB-005\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc),
                                     makeDiag("CFGDB-004", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-004");
}

TEST_CASE("沒有列碼時涵蓋該行全部診斷碼", "[suppression]") {
    std::string text = "foo(); // darkfield: ignore\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("診斷碼比對不分大小寫", "[suppression]") {
    std::string text = "foo(); // darkfield: ignore cfgdb-001\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("/* */ 形式的指示也能生效", "[suppression]") {
    std::string text = "foo(); /* darkfield: ignore CFGDB-001 */\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("/* darkfield: ignore */ 不帶碼時涵蓋全部（收尾 */ 不會被當成碼）", "[suppression]") {
    // 修復輪 F1：group(1) 會把收尾的 `*/` 一併吃進來，切出來若沒把它濾掉，
    // codes 會變成 {"*/"}，涵蓋判斷就只涵蓋碼 "*/"、真正的診斷碼永遠不會命中。
    std::string text = "foo(); /* darkfield: ignore */\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("上一行雖以區塊註解收尾，但中間夾雜其他內容時不算整行註解", "[suppression]") {
    // 修復輪 F2：isWholeLineComment 只看頭兩字元與尾兩字元，這裡驗證中間
    // 夾了真程式碼與第二段註解時不會被誤判成「整行只有一個註解」。
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    /* darkfield: ignore CFGDB-001 */ bar(); /* trailing */\n"
        "    foo();\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-001");
}

TEST_CASE("上一行是整行的區塊註解時，指示也能涵蓋下一行的錨點", "[suppression]") {
    // 修復輪 F4：isWholeLineComment 的區塊註解分支在「上一行」情境下原本
    // 完全沒有測試覆蓋。
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    /* darkfield: ignore CFGDB-001 */\n"
        "    foo();\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("巨集展開位置的診斷仍能被錨點所在實體行的指示抑制", "[suppression]") {
    // 第二輪冷讀 F-A：suppressedByComment 若直接用 diag.location 而不先
    // sm.getFullyOriginalLoc() 解開，遇到停在 macro expansion buffer 裡的
    // 位置就會去 sm.getSourceText() 一個合成 buffer —— 那不是檔案，回傳空字
    // 串，fullText.empty() 直接短路回 false，指示永遠找不到、診斷永遠不會
    // 被抑制。這裡不靠真的巨集展開（成本高、也難精準控制位置），改用
    // SourceManager::createExpansionLoc 直接構造一個「spelling 位置指回
    // realLoc」的 expansion buffer 位置，同 slang 內部 preprocessor 展開巨集
    // 時的做法（third_party/slang/include/slang/text/SourceManager.h 的
    // ExpansionInfo 註解）。
    std::string text =
        "class c;\n"
        "  function void f();\n"
        "    foo(); // darkfield: ignore CFGDB-001\n"
        "  endfunction\n"
        "endclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation realLoc = locationAt(text, buffer, "foo()");

    slang::SourceLocation macroLoc =
        sm.createExpansionLoc(realLoc, slang::SourceRange(realLoc, realLoc), false);

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", macroLoc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{});
    CHECK(result.empty());
}

TEST_CASE("disabledCodes 命中時抑制，未命中的碼不受影響", "[suppression]") {
    std::string text = "class c;\n  function void f();\n    foo();\n  endfunction\nendclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{{"CFGDB-005"}});
    REQUIRE(result.size() == 1);
    CHECK(result[0].code == "CFGDB-001");
}

TEST_CASE("disabledCodes 比對不分大小寫", "[suppression]") {
    std::string text = "class c;\n  function void f();\n    foo();\n  endfunction\nendclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{{"cfgdb-001"}});
    CHECK(result.empty());
}

TEST_CASE("兩者都不命中時內容與順序原封不動", "[suppression]") {
    std::string text = "class c;\n  function void f();\n    foo();\n  endfunction\nendclass\n";
    slang::SourceManager sm;
    slang::SourceBuffer buffer = sm.assignText(text);
    slang::SourceLocation loc = locationAt(text, buffer, "foo()");

    std::vector<Diagnostic> diags = {makeDiag("CFGDB-001", loc), makeDiag("CFGDB-005", loc),
                                     makeDiag("CFGDB-004", loc)};
    auto result = applySuppressions(diags, sm, SuppressionConfig{{"CFGDB-999"}});
    REQUIRE(result.size() == 3);
    CHECK(result[0].code == "CFGDB-001");
    CHECK(result[1].code == "CFGDB-005");
    CHECK(result[2].code == "CFGDB-004");
}
