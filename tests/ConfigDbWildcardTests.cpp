// CFGDB-004（field_name 內含萬用字元）與 CFGDB-005（get 端 inst_name 內含萬用
// 字元或 /regex/）。
// 規格：docs/design/01-config-db-check.md §1.3、§1.4、§2 CFGDB-004 / CFGDB-005
//
// 兩條檢查的共同前提是 UVM 的**單向**萬用字元語意：set 存下來的 scope 是
// pattern，get 算出的查詢字串是被比對的字面字串（uvm_globals.svh:341-343 與
// uvm_resource_pool.svh:599）。因此：
//
//   - get 端 inst_name 的 `*` 沒有任何萬用字元效果 → CFGDB-005
//   - field_name 在任何一端都只做精確比對（rtab 的 hash key，
//     uvm_resource_pool.svh:592）→ CFGDB-004
//
// 兩者在模擬時都**完全靜默**，不會有任何錯誤訊息。
// CFGDB-005 的契約（決策 80）是「get 端的 `*` 是字面字元」，**不預測 get 會失敗**：
// 字面的 `*` 仍可能被某個 set 的 pattern 碰巧 match 上，那種情況照報。

#include <algorithm>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbFieldWildcard.h"
#include "analysis/ConfigDbGetScopeWildcard.h"
#include "model/ConfigDbCollector.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

std::vector<Diagnostic> fieldWildcard(std::string_view userCode) {
    auto compilation = compileWithStub(userCode);
    return checkConfigDbFieldWildcard(collectConfigDbAccesses(*compilation));
}

std::vector<Diagnostic> getScopeWildcard(std::string_view userCode) {
    auto compilation = compileWithStub(userCode);
    return checkConfigDbGetScopeWildcard(collectConfigDbAccesses(*compilation));
}

/// 把一段 class body 包成可編譯的 package。
std::string inPackage(std::string_view body) {
    return "package my_pkg;\n  import uvm_pkg::*;\n  class my_env;\n    function void build();\n"
           "      int n;\n" +
           std::string(body) + "\n    endfunction\n  endclass\nendpackage\n";
}

} // namespace

// ---------------------------------------------------------------------------
// 字元類別：兩條檢查跑**同一張表**
// ---------------------------------------------------------------------------
//
// 為什麼要共用一張表：兩條檢查目前共用 GlobSyntax.h，所以行為必然一致 —— 但那是
// **現在**的實作選擇。第一版是各寫各的個別測試，結果 CFGDB-004 有涵蓋的字元類別
// CFGDB-005 沒有（由第二輪冷讀指出），日後有人在其中一邊另接一套判斷，缺的那半
// 不會被任何測試攔到。表格讓「兩邊涵蓋範圍不對稱」在結構上不可能發生。

namespace {

struct PatternCase {
    /// **折疊後**的字串 —— 也就是實際送進檢查的那個值。
    std::string_view text;
    bool reported;
    std::string_view why;
    /// 寫進 SV 原始碼的字面。留空代表與 `text` 相同。
    ///
    /// 兩者只有在 SV 的跳脫規則會改寫內容時才不同（目前只有反斜線那一列）。
    /// 分成兩欄是被逼出來的：第一版只有一欄，反斜線那一列送進去的是 `"a\b"`，
    /// slang 把不認得的跳脫序列連反斜線一起丟掉，檢查實際收到 "ab" —— 那一列
    /// 什麼都沒測到，而測試照樣綠。
    std::string_view svText{};

    std::string_view source() const { return svText.empty() ? text : svText; }
};

/// 界線的定義在 src/analysis/GlobSyntax.h，理由見那裡的註解與
/// docs/design/01-config-db-check.md。這張表是那條界線的可執行版本 ——
/// 要放寬涵蓋範圍，會先看到這裡變紅，而不是悄悄改變誤報率。
constexpr PatternCase kPatternCases[] = {
    {"cfg_*", true, "glob '*'（uvm_regex.cc:142）"},
    {"cfg?", true, "glob '?'（:169）"},
    {"cfg+", true, "glob '+'（:143）"},
    {"cfg_a|cfg_b", true, "ERE alternation，經 default 分支放行（:174-176）"},
    {"/cfg_name/", true, "/.../ bracket 形式（:94-95）"},
    {"vif.clk", false, "'.' 被轉義成字面（:154、:164），且是真實名字"},
    {"cfg[0]", false, "'[' ']' 被轉義（:155-156）"},
    {"fn(x)", false, "'(' ')' 被轉義（:157-158）"},
    {"^cfg", false, "錨點是 no-op：deglob 只在缺少時補（:125-132）"},
    {"cfg$", false, "錨點是 no-op（:184-191）"},
    {"cfg{2}", false, "ERE 區間量詞，刻意不報（誤報成本高於漏報）"},
    // 折疊後是 a\b（一個反斜線），SV 原始碼要寫兩個。
    {"a\\b", false, "反斜線：在 ERE 下是轉義字元，但要寫出它得在 SV 打兩個", "a\\\\b"},
    {"/", false, "長度 1 的 '/' 先被空字串分支接走（:85），不是 regex 形式"},
    {"", false, "空字串"},
    {"num_agents", false, "一般名稱"},
};

} // namespace

TEST_CASE("CFGDB-004：字元類別界線", "[config_db][CFGDB-004]") {
    for (const auto& testCase : kPatternCases) {
        INFO("field_name = \"" << testCase.text << "\"　理由：" << testCase.why);

        auto compilation = compileWithStub(inPackage(
            "      uvm_config_db#(int)::set(null, \"\", \"" + std::string(testCase.source()) +
            "\", n);"));
        auto accesses = collectConfigDbAccesses(*compilation);

        // 正對照：這一列真的編過了，而且**折疊後的字串就是我們想測的那個**。
        // 少了這兩句，一列若編不過、或字元被 SV 的跳脫規則吃掉，就會靜默變成
        // 0 診斷、看起來像「正確地不報」。反斜線那一列當初就是這樣空轉的。
        REQUIRE(accesses.size() == 1);
        REQUIRE(accesses[0].fieldName.has_value());
        CHECK(*accesses[0].fieldName == testCase.text);

        CHECK(checkConfigDbFieldWildcard(accesses).size() == (testCase.reported ? 1u : 0u));
    }
}

TEST_CASE("CFGDB-005：字元類別界線與 CFGDB-004 完全一致", "[config_db][CFGDB-005]") {
    // 空字串那一列在 get 端另有意義：UVM 會退化成 cntxt.get_full_name()
    // （規格 §1.2），所以「不報」不只是因為它沒有 metachar，而是它本來就是
    // 合法且常見的寫法。
    for (const auto& testCase : kPatternCases) {
        INFO("get inst_name = \"" << testCase.text << "\"　理由：" << testCase.why);

        auto compilation = compileWithStub(inPackage(
            "      void'(uvm_config_db#(int)::get(null, \"" + std::string(testCase.source()) +
            "\", \"n\", n));"));
        auto accesses = collectConfigDbAccesses(*compilation);

        REQUIRE(accesses.size() == 1);
        REQUIRE(accesses[0].instName.has_value());
        CHECK(*accesses[0].instName == testCase.text);

        CHECK(checkConfigDbGetScopeWildcard(accesses).size() == (testCase.reported ? 1u : 0u));
    }
}

TEST_CASE("兩條檢查都是每個違規各報一筆，不是報完第一個就停",
          "[config_db][CFGDB-004][CFGDB-005]") {
    // 表格測試每一列只編一個語句，所以計數斷言全都是 0 或 1 —— 在
    // `diagnostics.push_back` 後面加一行 `break;` 不會有任何測試變紅。
    // 重構把七條個別測試併成表格時，全檔唯一斷言 `size() == 2` 的那條一併消失了，
    // 由第三輪冷讀指出。這條把它補回來，且兩條檢查都涵蓋。
    auto compilation = compileWithStub(inPackage(R"sv(
      uvm_config_db#(int)::set(null, "", "cfg_a*", n);
      uvm_config_db#(int)::set(null, "", "cfg_b*", n);
      void'(uvm_config_db#(int)::get(null, "agent0*", "n", n));
      void'(uvm_config_db#(int)::get(null, "agent1*", "n", n));)sv"));
    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 4);

    auto fieldDiags = checkConfigDbFieldWildcard(accesses);
    CHECK(fieldDiags.size() == 2);

    auto scopeDiags = checkConfigDbGetScopeWildcard(accesses);
    CHECK(scopeDiags.size() == 2);

    // 各報各的：兩筆診斷不能指向同一個位置（那代表只掃到一個、或重複報同一個）。
    REQUIRE(fieldDiags.size() == 2);
    CHECK(fieldDiags[0].location != fieldDiags[1].location);
    REQUIRE(scopeDiags.size() == 2);
    CHECK(scopeDiags[0].location != scopeDiags[1].location);
}

// ---------------------------------------------------------------------------
// CFGDB-004 —— field_name 內含萬用字元
// ---------------------------------------------------------------------------

TEST_CASE("CFGDB-004：field_name 含 * 要報", "[config_db][CFGDB-004]") {
    auto diags = fieldWildcard(inPackage(R"sv(      uvm_config_db#(int)::set(null, "env.*", "cfg_*", n);)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-004");
    CHECK(diags[0].severity == Severity::Warning);
    CHECK(diags[0].message.find("cfg_*") != std::string::npos);
}

TEST_CASE("CFGDB-004：set 與 get 兩端都檢查", "[config_db][CFGDB-004]") {
    // field_name 在哪一端都只做精確比對，不是只有 set 端才要檢查。
    auto diags = fieldWildcard(inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "", "cfg_*", n));)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-004");
}

TEST_CASE("CFGDB-004：| 是 ERE 的 alternation，也要報", "[config_db][CFGDB-004]") {
    // deglob 的 switch 沒處理 '|'，但 default 分支原樣複製（uvm_regex.cc:174-176），
    // 成品送進 regcomp(..., REG_EXTENDED)（:290）—— 所以它在 set 端真的是
    // alternation。訊息要講「alternation」而不是「wildcard」，否則使用者對不上。
    auto diags = fieldWildcard(inPackage(R"sv(      uvm_config_db#(int)::set(null, "", "cfg_a|cfg_b", n);)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-004");
    CHECK(diags[0].message.find("alternation") != std::string::npos);
}

TEST_CASE("CFGDB-004：/regex/ 形式也要報", "[config_db][CFGDB-004]") {
    // 頭尾都是 '/' 時 UVM 視為已經是 regex（uvm_regex.cc:94-95），
    // 但 field_name 這條路徑根本不做 regex。
    //
    // ⚠ 測資**刻意不含任何 glob metachar**。第一版寫的是 "/cfg[0-9]+/"，裡面的
    // '+' 讓 containsGlobMetachar 先接走，把 isRegexBracketed 整個換成 false 都
    // 不會有測試失敗 —— 兩條路徑互為冗餘，斷言驗的其實是另一件事。由 mutation
    // 抓出（M4）。
    auto diags = fieldWildcard(inPackage(R"sv(      uvm_config_db#(int)::set(null, "", "/cfg_name/", n);)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-004");
    CHECK(diags[0].message.find("/.../") != std::string::npos);
}

TEST_CASE("CFGDB-004：函式庫來源的呼叫不報", "[config_db][CFGDB-004]") {
    // 使用者無從修起 UVM 內部的呼叫。與 CFGDB-001 同一個原則。
    MixedCompilation compiled(R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "lib_*", n);
            endfunction
          endclass
        endpackage
    )sv",
                              R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "user_*", n);
            endfunction
          endclass
        endpackage
    )sv");

    auto diags = checkConfigDbFieldWildcard(collectConfigDbAccesses(*compiled.compilation));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("user_*") != std::string::npos);
    CHECK(compiled.isUserLocation(diags[0].location));
}

TEST_CASE("CFGDB-004：field_name 折不出常數時不報", "[config_db][CFGDB-004]") {
    // nullopt 代表「不知道」，不是空字串。不知道就不能下判斷。
    auto diags = fieldWildcard(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build(string dynamic_name);
              int n;
              uvm_config_db#(int)::set(null, "", dynamic_name, n);
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(diags.empty());
}

// ---------------------------------------------------------------------------
// CFGDB-005 —— get 端的 inst_name 內含萬用字元或 /regex/
// ---------------------------------------------------------------------------

TEST_CASE("CFGDB-005：get 端 inst_name 含 * 要報", "[config_db][CFGDB-005]") {
    auto diags = getScopeWildcard(inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "agent*", "n", n));)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-005");
    CHECK(diags[0].severity == Severity::Warning);
    CHECK(diags[0].message.find("agent*") != std::string::npos);
}

TEST_CASE("CFGDB-005：訊息只說字面字元，不預測失敗", "[config_db][CFGDB-005]") {
    // 決策 80：契約是「get 端的 * 是字面字元」，不是「這個 get 會失敗」。
    // 字面的 * 仍可能被 set 端 pattern 碰巧 match 上，所以訊息不能說 get 會失敗。
    auto diags = getScopeWildcard(inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "agent*", "n", n));)sv"));

    REQUIRE(diags.size() == 1);
    const std::string& msg = diags[0].message;
    CHECK(msg.find("literal") != std::string::npos);
    for (const char* word : {"fail", "never", "cannot", "won't", "will not"}) {
        INFO("word: " << word);
        CHECK(msg.find(word) == std::string::npos);
    }
}

TEST_CASE("CFGDB-005：set 端 pattern 碰巧 match 得上時仍要報", "[config_db][CFGDB-005]") {
    // 決策 80：對應 OpenTitan usb20_agent 的寫法（tb.sv 以 set(null, "*.env.m_usb20_agent*")
    // 設定，agent 內以 get(this, 同一字串) 取值）。get 端組出的字串是
    // "<全名>.*.env.m_usb20_agent*"，對任何全名都被 set 的 pattern match 上，依 UVM 原始碼推論執行時能拿到值。
    // 這仍是真陽性：寫的人很可能把 get 端當成 pattern。不得加「已 match 就不報」的例外。
    // 第二個 get 刻意寫 get(null, "*.env")（OpenTitan usb20_monitor.sv:38 是 get(this, …)）：
    // 檢查函式不讀 cntxt，結果相同。
    //
    // 兩個 set 刻意一個寫在 get 之前、一個寫在之後：「只看前面出現過的 set」與
    // 「只看後面的 set」兩種單趟實作，都會各自壓掉其中一筆，讓 size 不等於 2。
    // 這依賴收集器對這個形狀（同一 package、非泛型 class）照宣告順序走訪；
    // 收集器的走訪順序一般不等於原始碼順序（module 內容排在 package 之後等）。
    // 這條測試直接呼叫檢查函式；例外若做在 CheckRegistry 或 analyzer 組合層，這裡看不到。
    auto diags = getScopeWildcard(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_tb_top;
            function void setup();
              int n;
              uvm_config_db#(int)::set(null, "*.env.m_agent*", "n", n);
            endfunction
          endclass
          class my_drv extends uvm_component;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(this, "*.env.m_agent*", "n", n));
              void'(uvm_config_db#(int)::get(null, "*.env", "n", n));
            endfunction
          endclass
          class my_tb_bottom;
            function void setup();
              int n;
              uvm_config_db#(int)::set(null, "*.env", "n", n);
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 2);
    CHECK(diags[0].code == "CFGDB-005");
    CHECK(diags[1].code == "CFGDB-005");
}

TEST_CASE("CFGDB-005：set 端 inst_name 含 * 不報", "[config_db][CFGDB-005]") {
    // 這是整條檢查的核心：萬用字元是**單向**的，set 端是 pattern 側，寫 "*" 完全
    // 合法而且是最常見的用法（頂層 initial 裡 uvm_config_db#(vif)::set(null, "*", ...)）。
    // 這條若失守，工具會對正確的程式碼狂噴警告。
    auto diags = getScopeWildcard(inPackage(R"sv(
      uvm_config_db#(int)::set(null, "*", "n", n);
      uvm_config_db#(int)::set(null, "env.agent*", "n", n);)sv"));

    CHECK(diags.empty());
}

TEST_CASE("CFGDB-005：get 端 /regex/ 也要報", "[config_db][CFGDB-005]") {
    // get 側不走 deglob，斜線不會被剝掉，整串是字面字元。
    // 同 CFGDB-004：測資不含 glob metachar，否則驗到的是另一條路徑。
    auto diags = getScopeWildcard(inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "/env.agent0/", "n", n));)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-005");
    CHECK(diags[0].message.find("/.../") != std::string::npos);
}

TEST_CASE("CFGDB-005：函式庫來源的 get 不報", "[config_db][CFGDB-005]") {
    MixedCompilation compiled(R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_env;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "lib*", "n", n));
            endfunction
          endclass
        endpackage
    )sv",
                              R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_env;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "user*", "n", n));
            endfunction
          endclass
        endpackage
    )sv");

    auto diags = checkConfigDbGetScopeWildcard(collectConfigDbAccesses(*compiled.compilation));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("user*") != std::string::npos);
    CHECK(compiled.isUserLocation(diags[0].location));
}

// ---------------------------------------------------------------------------
// milestone/forced-param-strings —— forced 特化中由參數湊出來的字串不折疊
// ---------------------------------------------------------------------------
//
// 規格：docs/log/2026-09-15.md「里程碑二」。決策：forced 特化裡，inst/field
// 引數若引用了泛型 class 特化的參數，不折疊、維持 nullopt；字面字串與
// package 層常數照常折疊。R1–R4、G1–G4 全部在實作（ConfigDbCollector.cpp
// 的 tryCollect）之前寫下，紅綠狀態見各條註解。
//
// fixture 皆為從未被具現的參數化 class（numSpecializations() == 0），
// 因此走的是決策 27 的預設特化路徑（fromForcedSpecialization 與
// fromDefaultParameters 都應為 true）——除了 G4，它是唯一的真實特化對照組。

TEST_CASE("R1：forced 特化裡 field 直接引用泛型 class 的參數，不折疊", "[config_db][CFGDB-004][forced-param]") {
    // P 是 dead_r1 的類別參數，預設值 "x*" 本身含 glob metachar。
    // 修法前：P 被當成一般常數折疊成 "x*"，CFGDB-004 誤報。
    // 修法後：P 引用泛型 class 特化的參數，維持 nullopt，不報。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_r1 #(string P = "x*");
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", P, v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("R2：forced 特化裡 get 的 inst_name 直接引用泛型 class 的參數，不折疊",
          "[config_db][CFGDB-005][forced-param]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_r2 #(string P = "*");
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, P, "f", v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].instName.has_value());

    CHECK(checkConfigDbGetScopeWildcard(accesses).empty());
}

TEST_CASE("R3：forced 特化裡 field 引用 class 內引用參數的 localparam，不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // Q 是 class 內的 localparam，初始化運算式引用了類別參數 P —— 判準是
    // 「運算式樹裡引用到 ParameterSymbol（含 localparam）」，不是只認參數本身。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_r3 #(string P = "my");
            localparam string Q = {P, "_*"};
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", Q, v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("R4：forced 特化裡 field 由 $sformatf 湊出來、引用了類別參數，不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // $sformatf 本身是可常數折疊的（third_party/slang 的 SFormatFunction::eval），
    // 查證見開工前對 MiscSystemFuncs.cpp 的確認 —— 不是「不常見」的運算式。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_r4 #(string P = "my");
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", $sformatf("%s_*", P), v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("G1：forced 特化裡 field 是字面字串，仍要報", "[config_db][CFGDB-004][forced-param]") {
    // 護欄：不折疊的範圍只限「引用了泛型 class 特化的參數」，不能連字面字串
    // 也一起壓下去。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_g1 #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "", "my_*", v);
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    REQUIRE(accesses[0].fieldName.has_value());
    CHECK(*accesses[0].fieldName == "my_*");

    CHECK(checkConfigDbFieldWildcard(accesses).size() == 1);
}

TEST_CASE("G2：forced 特化裡 get 的 inst_name 是字面字串，仍要報",
          "[config_db][CFGDB-005][forced-param]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_g2 #(type T = int);
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "*", "f", v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    REQUIRE(accesses[0].instName.has_value());
    CHECK(*accesses[0].instName == "*");

    CHECK(checkConfigDbGetScopeWildcard(accesses).size() == 1);
}

TEST_CASE("G3：forced 特化裡 field 是 package 層常數，仍要報",
          "[config_db][CFGDB-004][forced-param]") {
    // PKG_F 是 package 層 localparam，不掛在任何 ClassType 底下 ——
    // 判準是「parent scope 的 symbol 是 ClassType 且 genericClass != nullptr」，
    // package 層常數不滿足，照常折疊。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          localparam string PKG_F = "k*";
          class dead_g3 #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "", PKG_F, v);
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    REQUIRE(accesses[0].fieldName.has_value());
    CHECK(*accesses[0].fieldName == "k*");

    CHECK(checkConfigDbFieldWildcard(accesses).size() == 1);
}

TEST_CASE("G4：真實特化的 field 由類別參數湊出來，仍要報，且不產生重複 access",
          "[config_db][CFGDB-004][forced-param]") {
    // 對照組：vr_c 被 module tb 真實具現（vr_c#("z*")），不是 forced。
    // fromForcedSpecialization 必須是 false，P 照常折疊成 "z*" 並報出。
    // 少了「不重複」這個斷言，若實作誤把非 forced 的 access 也算成 forced 而
    // 額外強迫出一個零特化路徑，這裡會靜默收到第二筆（"ok" 或 nullopt）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class vr_c #(string P = "ok");
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "", P, v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          vr_c#("z*") v;
        endmodule
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    CHECK_FALSE(accesses[0].fromForcedSpecialization);
    REQUIRE(accesses[0].fieldName.has_value());
    CHECK(*accesses[0].fieldName == "z*");

    CHECK(checkConfigDbFieldWildcard(accesses).size() == 1);
}

// ---------------------------------------------------------------------------
// 缺口 A、B（第二輪冷讀 + 主對話實測）：判準只看「被引用 symbol 的直接
// parent scope」，隔一層就穿不透。R5、R6 補這兩個形狀；G5 是回歸釘死，防止
// 修法過度壓制非泛型 class 的常數。
// ---------------------------------------------------------------------------

TEST_CASE("R5：forced 特化裡 function body 內的 localparam 引用類別參數，不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // NAME 的直接 parent 是 function/block scope，不是 ClassType —— 舊判準
    // （只看直接 parent）在這裡放行，把 NAME 當成一般常數折成 "agent_0_*"。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_lp #(int ID = 0);
            function void f();
              localparam string NAME = $sformatf("agent_%0d_*", ID);
              int v;
              void'(uvm_config_db#(int)::get(null, "", NAME, v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("R6：forced 特化裡 field 由零引數 helper method 湊出來，不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // build_name() 的引數列是空的，運算式樹裡看不到 ID —— 舊判準走訪
    // args[2]（CallExpression）時找不到任何引用類別參數的節點，放行折疊。
    // slang 的 eval() 確實會對使用者自訂函式求值，這條會真的折出字串。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_fn #(int ID = 0);
            function string build_name();
              return $sformatf("agent_%0d_*", ID);
            endfunction
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", build_name(), v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("G5：forced 特化裡引用非泛型 class 的常數，仍要折疊", "[config_db][CFGDB-004][forced-param]") {
    // plain_util 不是泛型 class，SOME_CONST 的 parent scope chain 往上走碰不到
    // 任何 genericClass != nullptr 的 ClassType —— 回歸釘死，防止「往上走」的
    // 修法過度壓制。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class plain_util;
            localparam string SOME_CONST = "k*";
          endclass
          class dead_pc #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "", plain_util::SOME_CONST, v);
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    REQUIRE(accesses[0].fieldName.has_value());
    CHECK(*accesses[0].fieldName == "k*");

    CHECK(checkConfigDbFieldWildcard(accesses).size() == 1);
}

TEST_CASE("G6：forced 特化裡巢狀非泛型 class 的字面字串常數，刻意不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // **這是刻意接受的方向，不是 bug**（決策 31，使用者 2026-09-17 核可）。
    //
    // NAME 與 ID 毫無關係，理想上該折成 "static_str*" 並報 CFGDB-004。但
    // inner_nc 巢在泛型 class dead_nc 裡，chain walk 往上走會碰到 dead_nc 的
    // 特化，於是判成「不知道」。要修得改成「碰到第一個 ClassType 就停」，而 SV
    // 的巢狀 class 看得到外層參數 —— 那會讓 `localparam N = $sformatf("%0d*", ID)`
    // 重新折出字串，把漏報換回誤報。被壓掉的診斷指向永遠不會執行的 class。
    //
    // 這條測試把現況釘住：若有人「修好」它，必須同時說明上面那個誤報怎麼處理。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_nc #(int ID = 0);
            class inner_nc;
              localparam string NAME = "static_str*";
            endclass
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", inner_nc::NAME, v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("R7：forced 特化裡巢狀 class 的 localparam 引用外層類別參數，不折疊",
          "[config_db][CFGDB-004][forced-param]") {
    // G6 的另一面：SV 的巢狀 class 看得到外層 class 的參數。chain walk 若改成
    // 「碰到第一個 ClassType 就停」，會停在非泛型的 inner_np 而放行折疊，
    // NAME 被折成 "agent_0_*" —— 這條就是 G6 那個過度壓制不修的理由。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_np #(int ID = 0);
            class inner_np;
              localparam string NAME = $sformatf("agent_%0d_*", ID);
            endclass
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", inner_np::NAME, v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbFieldWildcard(accesses).empty());
}

TEST_CASE("CFGDB-004 與 CFGDB-005 是獨立的兩條檢查", "[config_db][CFGDB-004][CFGDB-005]") {
    // 同一行同時犯兩個錯時，兩條檢查各報各的，不互相吞掉。
    //
    // 必須**編譯一次**跑兩條檢查：位置的 BufferID 綁在產生它的 SourceManager 上，
    // 兩次獨立編譯出來的位置不可比較（第一版就是這樣寫錯的）。
    auto compilation = compileWithStub(
        inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "agent*", "cfg*", n));)sv"));
    auto accesses = collectConfigDbAccesses(*compilation);

    auto fieldDiags = checkConfigDbFieldWildcard(accesses);
    auto scopeDiags = checkConfigDbGetScopeWildcard(accesses);

    REQUIRE(fieldDiags.size() == 1);
    REQUIRE(scopeDiags.size() == 1);
    CHECK(fieldDiags[0].code == "CFGDB-004");
    CHECK(scopeDiags[0].code == "CFGDB-005");
    CHECK(fieldDiags[0].location == scopeDiags[0].location);
}
