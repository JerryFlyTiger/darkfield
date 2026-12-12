// CompletionSite 表格測試（docs/design/04-config-db-completion.md §3.2、§5、§6 S2）。
//
// 每列是一段帶 `▮` 記號的 SV 文字，記號拿掉後的位置就是 cursorOffset。

#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "CursorMarker.h"
#include "lsp/CompletionSite.h"

using namespace darkfield;
using darkfield::test::CursorMarker;
using darkfield::test::MarkedCursor;
using darkfield::test::splitCursor;

namespace {

CompletionSite classify(std::string_view marked) {
    MarkedCursor cursor = splitCursor(marked);
    return classifyCompletionSite(cursor.text, cursor.offset);
}

/// 取代範圍的文字，比直接比對 offset 好讀。
///
/// 回傳 std::string（不是 string_view）：cursor.text 是這個函式的區域變數，
/// 函式一返回就沒了，string_view 指過去會是懸空參照。
std::string replacedText(std::string_view marked, const CompletionSite& site) {
    MarkedCursor cursor = splitCursor(marked);
    if (site.replaceEnd < site.replaceBegin || site.replaceEnd > cursor.text.size())
        return {};
    return cursor.text.substr(site.replaceBegin, site.replaceEnd - site.replaceBegin);
}

} // namespace

TEST_CASE("CompletionSite: FieldName，未結尾字串", "[completion]") {
    auto site = classify(R"(uvm_config_db#(int)::set(this, "", "foo▮)");
    CHECK(site.kind == CompletionSiteKind::FieldName);
    REQUIRE(site.op.has_value());
    CHECK(*site.op == ConfigDbOp::Set);
    CHECK(site.typeArgumentText == "int");
    CHECK(site.typedPrefix == "foo");
    CHECK(replacedText(R"(uvm_config_db#(int)::set(this, "", "foo▮)", site) == "foo");
}

TEST_CASE("CompletionSite: FieldName，已結尾字串，游標在中間", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::get(this, "", "fo▮oo"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
    REQUIRE(site.op.has_value());
    CHECK(*site.op == ConfigDbOp::Get);
    CHECK(site.typedPrefix == "fo");
    CHECK(replacedText(marked, site) == "fooo");
}

TEST_CASE("CompletionSite: FieldName，空字串游標在兩引號之間", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, "", "▮"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
    CHECK(site.typedPrefix.empty());
    CHECK(replacedText(marked, site).empty());
}

TEST_CASE("CompletionSite: TypeArgument，#( 後空白", "[completion]") {
    auto marked = R"(uvm_config_db#( ▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK_FALSE(site.op.has_value());
    CHECK(site.typeArgumentText.empty());
    CHECK(site.typedPrefix.empty());
}

TEST_CASE("CompletionSite: TypeArgument，巢狀 #(a#(b))，游標回到外層", "[completion]") {
    // 游標在內層 #(b) 已經關閉、外層還沒關閉的位置：驗證括號深度追蹤正確地
    // 把 frame 堆疊彈回外層 TypeArgs，而不是誤判成已經離開型別引數列。
    auto marked = R"(uvm_config_db#(a#(b)▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
}

TEST_CASE("CompletionSite: TypeArgument，uvm_pkg:: 前綴", "[completion]") {
    auto marked = R"(uvm_pkg::uvm_config_db#(▮int)::get(this, "", "x"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
}

TEST_CASE("CompletionSite: TypeArgument，# 與 ( 之間有空白與換行", "[completion]") {
    auto marked = "uvm_config_db# \n (▮int)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
}

TEST_CASE("CompletionSite: set 與 get 各判得出對應的 op", "[completion]") {
    {
        auto site = classify(R"(uvm_config_db#(int)::set(this, "", "▮"))");
        REQUIRE(site.kind == CompletionSiteKind::FieldName);
        REQUIRE(site.op.has_value());
        CHECK(*site.op == ConfigDbOp::Set);
    }
    {
        auto site = classify(R"(uvm_config_db#(int)::get(this, "", "▮"))");
        REQUIRE(site.kind == CompletionSiteKind::FieldName);
        REQUIRE(site.op.has_value());
        CHECK(*site.op == ConfigDbOp::Get);
    }
}

TEST_CASE("CompletionSite: 第 2 個引數的字串 → None", "[completion]") {
    auto site = classify(R"(uvm_config_db#(int)::get(this, "▮", "x"))");
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 第 4 個引數 → None", "[completion]") {
    auto site = classify(R"(uvm_config_db#(int)::get(this, "", "x", ▮default_val))");
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: typedef 別名認不出來（已知缺口對照組）", "[completion]") {
    auto marked = R"(typedef uvm_config_db#(int) cfg_int_t; cfg_int_t::get(this, "", "▮"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 呼叫寫在 macro 引數裡", "[completion]") {
    // 實測結果：lexer 看得到 macro 引數內的 token，Directive token（`MY_MACRO）
    // 不影響往回掃的 pattern matching，所以判得出 FieldName —— 與設計稿 §3.2
    // 的樂觀預期一致。
    auto marked = R"(`MY_MACRO(uvm_config_db#(int)::get(this, "", "▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
    REQUIRE(site.op.has_value());
    CHECK(*site.op == ConfigDbOp::Get);
}

TEST_CASE("CompletionSite: `ifdef 死分支內看得到（優點，要守住）", "[completion]") {
    auto marked = "`ifdef NEVER_DEFINED\n"
                  "uvm_config_db#(int)::set(this, \"\", \"▮\");\n"
                  "`endif\n";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
}

TEST_CASE("CompletionSite: 游標在檔案結尾", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::get(this, "", "x▮)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
}

TEST_CASE("CompletionSite: 空字串輸入", "[completion]") {
    auto site = classifyCompletionSite("", 0);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: uvm_config_db 後面沒有 #，不是 TypeArgument", "[completion]") {
    // F3：isTypeArgs 判斷要求「緊接在 uvm_config_db 前面的那個 token」是 Hash。
    // 中間隔了別的 token（這裡是識別字 x）就不該判成 TypeArgs——用兩個 token
    // 的間隔而不是零個間隔，才會真的踩到 processed[size-1].kind==Hash 這個條件
    // （只差一個 token 時 processed.size() < 2，連進到這個判斷式都不會，
    // 不足以區分「條件被拿掉」跟「條件本來就不成立」）。
    auto site = classify(R"(uvm_config_db x(▮))");
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: uvm_config_db 沒有 #，第三引數也不是 FieldName", "[completion]") {
    auto site = classify(R"(uvm_config_db x(int)::get(this, "", "▮)");
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: cursorOffset 超過文字長度不崩潰", "[completion]") {
    auto site = classifyCompletionSite("uvm_config_db#(int)", 1000);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 字串內的跳脫引號，已結尾字串含跳脫，取代範圍正確",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, "", "a\"b▮"))";
    auto site = classify(marked);
    REQUIRE(site.kind == CompletionSiteKind::FieldName);
    CHECK(site.typedPrefix == R"(a\"b)");
    CHECK(replacedText(marked, site) == R"(a\"b)");
}

TEST_CASE("CompletionSite: 游標在字串前一個位置 → None", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::get(this, "", ▮"abc"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 游標剛好在結尾引號之後 → None", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::get(this, "", "abc"▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 游標在開頭引號之前 → None", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::get(this, "", ▮"abc"))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: 超過 16 個 lex 錯誤，游標前仍判得出 FieldName",
         "[completion]") {
    // maxErrors 預設 16；lexer 超過就假裝到檔尾（Lexer.cpp:248-255）。
    //
    // F3 回報：原本這條用 20 個未結尾字串（撞到換行結束）製造錯誤，但
    // Lexer.cpp:829（ExpectedClosingQuote，字串撞到換行的那個分支）**不會**
    // `errorCount++`——只有少數分支會，例如 Lexer.cpp:695 的
    // default（非印刷字元，NonPrintableChar）與若干處 EmbeddedNull。
    // 所以原本的 errorCount 從未真的超過 16，`maxErrors` 那行被整行刪掉也不會
    // 讓這條測試變紅——mutation 沒有牙齒，不是因為缺口不存在，是因為觸發方式
    // 沒有真的推高 errorCount。改用 20 個非印刷控制字元（`\x01`），每個都會
    // 落到 default 分支並 `errorCount++`，才是真的會突破上限的觸發方式。
    std::string text(20, '\x01');
    text += R"(uvm_config_db#(int)::set(this, "", "foo)";
    size_t cursor = text.size();

    auto site = classifyCompletionSite(text, cursor);
    CHECK(site.kind == CompletionSiteKind::FieldName);
    CHECK(site.typedPrefix == "foo");
}

TEST_CASE("CompletionSite: 前面有完整呼叫，游標在第二個呼叫裡，判的是第二個",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, "", "first");
uvm_config_db#(string)::get(this, "", "▮))";
    auto site = classify(marked);
    REQUIRE(site.kind == CompletionSiteKind::FieldName);
    CHECK(site.typeArgumentText == "string");
    REQUIRE(site.op.has_value());
    CHECK(*site.op == ConfigDbOp::Get);
}

TEST_CASE("CompletionSite: TypeArgument，游標緊貼已打好的識別字尾端（檔尾）", "[completion]") {
    // F1：識別字沒有結尾定界符，游標緊貼尾端時不能把 typedPrefix 當空。
    auto marked = R"(uvm_config_db#(my_c▮)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "my_c");
    CHECK(replacedText(marked, site) == "my_c");
}

TEST_CASE("CompletionSite: TypeArgument，游標緊貼已打好的識別字尾端，後面還有 )", "[completion]") {
    auto marked = R"(uvm_config_db#(my_c▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "my_c");
    CHECK(replacedText(marked, site) == "my_c");
}

TEST_CASE("CompletionSite: TypeArgument，游標緊貼在正在打的關鍵字尾端（in 是 Identifier）",
         "[completion]") {
    auto marked = R"(uvm_config_db#(in▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "in");
    CHECK(replacedText(marked, site) == "in");
}

TEST_CASE("CompletionSite: TypeArgument，游標緊貼在正在打的關鍵字尾端（int 是 IntKeyword）",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "int");
    CHECK(replacedText(marked, site) == "int");
}

TEST_CASE("CompletionSite: TypeArgument，pkg:: 前綴，typedPrefix 往回吃整段限定路徑",
         "[completion]") {
    // 決策（修復輪 2 G1）：resolvedTypeName 經 TypePrinter 印出時帶完整
    // package 前綴（如 "pkg::my_cfg"），typedPrefix 若只取游標所在那一段
    // 識別字，過濾時會被整串比對的 resolvedTypeName 濾光——所以 typedPrefix
    // 要往回吃 `pkg::` 這段限定路徑，取代範圍也一併往回延伸。
    auto marked = R"(uvm_config_db#(pkg::my_c▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "pkg::my_c");
    CHECK(replacedText(marked, site) == "pkg::my_c");
}

TEST_CASE("CompletionSite: TypeArgument，多層限定路徑 a::b::my_c，往回吃到最外層",
         "[completion]") {
    auto marked = R"(uvm_config_db#(a::b::my_c▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "a::b::my_c");
    CHECK(replacedText(marked, site) == "a::b::my_c");
}

TEST_CASE("CompletionSite: TypeArgument，游標緊貼在 :: 之後，typedPrefix 含限定路徑但識別字為空",
         "[completion]") {
    auto marked = R"(uvm_config_db#(pkg::▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "pkg::");
    CHECK(replacedText(marked, site) == "pkg::");
}

TEST_CASE("CompletionSite: TypeArgument，游標在識別字中間，取代範圍到游標為止",
         "[completion]") {
    auto marked = R"(uvm_config_db#(my_▮cfg))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "my_");
    CHECK(replacedText(marked, site) == "my_");
}

TEST_CASE("CompletionSite: TypeArgument，限定路徑中間帶空白，typedPrefix 去空白但取代範圍含空白",
         "[completion]") {
    // 修復輪 3 H2：`pkg :: my_c`、`pkg ::`、`pkg:: ` 都要把限定路徑吃進取代
    // 範圍，typedPrefix 本身去掉所有空白，取代範圍的原文（含空白）不變。
    {
        auto marked = R"(uvm_config_db#(pkg :: my_c▮))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::my_c");
        CHECK(replacedText(marked, site) == "pkg :: my_c");
    }
    {
        auto marked = R"(uvm_config_db#(pkg ::▮))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::");
        CHECK(replacedText(marked, site) == "pkg ::");
    }
    {
        auto marked = R"(uvm_config_db#(pkg:: ▮))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::");
        CHECK(replacedText(marked, site) == "pkg:: ");
    }
}

TEST_CASE("CompletionSite: TypeArgument，限定路徑中間夾註解，typedPrefix 不含註解文字（修復輪 4 K2）",
         "[completion]") {
    // typedPrefix 若靠「取代範圍原文去空白」湊出來，註解不是空白字元，會被
    // 整段吃進 typedPrefix；改成由鏈上各 token 的 rawText 拼出就不會。
    auto marked = R"(uvm_config_db#(pkg /* c */ :: my_c▮))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "pkg::my_c");
    CHECK(replacedText(marked, site) == "pkg /* c */ :: my_c");
}

TEST_CASE("CompletionSite: TypeArgument，限定路徑夾 slang 視為空白但非 ' \\t\\r\\n' 的字元（修復輪 4 K2）",
         "[completion]") {
    // \v（垂直定位）、\f（換頁）slang lexer 當空白處理，但不在
    // " \t\r\n" 這個字元集合裡：逐字元去空白的舊寫法漏掉它們。
    {
        auto marked = std::string("uvm_config_db#(pkg\v::my_c") + std::string(CursorMarker) + "))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::my_c");
    }
    {
        auto marked = std::string("uvm_config_db#(pkg\f::my_c") + std::string(CursorMarker) + "))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::my_c");
    }
    {
        // \t、\n 舊寫法也處理得了；這一段只是對照組。
        auto marked = std::string("uvm_config_db#(pkg\t::\nmy_c") + std::string(CursorMarker) + "))";
        auto site = classify(marked);
        CHECK(site.kind == CompletionSiteKind::TypeArgument);
        CHECK(site.typedPrefix == "pkg::my_c");
    }
}

TEST_CASE("CompletionSite: F2，逗號在 {} 內不算進 set() 的引數逗號，field 位置變 None",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, {"a", "▮"}, "field", val))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: F2，{} 內含函式呼叫與逗號，frame 平衡後第 3 引數仍判得出 FieldName",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, {get_full_name(), ".a"}, "▮)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
}

TEST_CASE("CompletionSite: F2，[] 內的索引運算式不干擾逗號計數", "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, arr[1], "▮)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
}

TEST_CASE("CompletionSite: F2，field 本身是 {\"a\", \"▮\"} 串接 → None（已知缺口對照組）",
         "[completion]") {
    // frame 頂是 `{` 推入的 Generic frame，不是 CallArgs，所以判 None——
    // 與「field 名稱不是字面字串」那條已知缺口同一類（設計稿 §3.2）。
    auto marked = R"(uvm_config_db#(int)::get(this, "", {"a", "▮"}))";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::None);
}

TEST_CASE("CompletionSite: F2，前一個呼叫用 '{ 陣列字面值收尾，frame 有平衡，下一個呼叫判得出來",
         "[completion]") {
    auto marked = R"(uvm_config_db#(int)::set(this, "", "f", '{1, 2});
uvm_config_db#(int)::get(this, "", "▮)";
    auto site = classify(marked);
    REQUIRE(site.kind == CompletionSiteKind::FieldName);
    REQUIRE(site.op.has_value());
    CHECK(*site.op == ConfigDbOp::Get);
}

TEST_CASE("CompletionSite: F2，'{ 在游標所在呼叫的前面引數裡，frame 平衡不受影響",
         "[completion]") {
    // 修復輪 2 G2：既有的「'{ 陣列字面值」測試把 '{…} 放在*前一個*呼叫裡，
    // 若 ApostropheOpenBrace 的 push 被拿掉，只是多彈掉前一個呼叫的 frame，
    // 不會讓任何測試變紅（mutation 曾實測存活）。這裡把 '{ 放在*目前*這個
    // 呼叫更前面的引數裡，才會真的讓 '{…} 內的逗號污染到 CallArgs frame 的
    // commaCount，push 被拿掉時會直接判不出 FieldName。
    // （SV 語意上 uvm_config_db 的第 2 個引數不會是陣列字面值，這裡只測詞法
    // 層級的 frame 平衡，不代表這段程式合法。）
    auto marked = R"(uvm_config_db#(int)::set(this, '{1, 2}, "▮)";
    auto site = classify(marked);
    CHECK(site.kind == CompletionSiteKind::FieldName);
}

TEST_CASE("CompletionSite: 多行文字，游標在第 N 行，offset 正確", "[completion]") {
    auto marked = "class c;\n"
                  "  function void f();\n"
                  "    uvm_config_db#(int)::get(this, \"\", \"▮\");\n"
                  "  endfunction\n"
                  "endclass\n";
    auto site = classify(marked);
    REQUIRE(site.kind == CompletionSiteKind::FieldName);

    MarkedCursor cursor = splitCursor(marked);
    // 游標所在那行的開頭到游標之間應該只有這行本身的縮排與已打的內容，
    // 用來確認 offset 真的是整個 buffer 的 byte offset，不是「行內」offset。
    size_t lineStart = cursor.text.rfind('\n', cursor.offset - 1) + 1;
    CHECK(cursor.offset - lineStart == std::string_view("    uvm_config_db#(int)::get(this, \"\", \"").size());
}
