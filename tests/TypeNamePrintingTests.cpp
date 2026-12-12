// 診斷訊息裡的型別名稱怎麼印。
//
// 為什麼獨立成一檔：這一整組性質全部只影響**訊息文字**，不影響 CFGDB-001 的
// 比對。比對用的是型別指標（ConfigDbTypeMismatch.cpp 的 TypeByPointer 說明了
// 為什麼不能用名稱當身分），呈現層換個印法碰不到它 —— 這條界線值得用檔案分隔
// 來標示。
//
// 要解決的問題（2026-09-11 語料量測時暴露）：寫在參數化 class 裡的呼叫，訊息
// 印出來的是**型別參數的別名**而不是它實際被指定成什麼。使用者看到
// `dv_base_agent_pkg::dv_base_agent::CFG_T`，而他需要知道的是那到底是哪一個
// cfg class；更糟的是十個不同特化印出**完全相同**的字串。
//
// 判準是實測定下來的（2026-09-12 探針，六組形狀）：
//   - 只有「特化的型別參數別名」換印法。判準是它掛在該特化的
//     genericParameters 裡且 TypeParameterSymbol::getTypeAlias() 指回自己。
//   - 印的是 TypeParameterSymbol::targetType，**不是 getCanonicalType()**。
//     canonical 對 `typedef enum {RED,GREEN} color_e` 會印成
//     `enum{RED=32'sd0,GREEN=32'sd1}pd::color_e`，而且對 class 會丟掉 package
//     前綴（`pg::alias_cfg_t` → `real_cfg`）。兩者都是退步。

#include <algorithm>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbTypeMismatch.h"
#include "model/ConfigDbCollector.h"
#include "slang/ast/Compilation.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

std::vector<Diagnostic> analyze(std::string_view userCode) {
    auto compilation = compileWithStub(userCode);
    auto accesses = collectConfigDbAccesses(*compilation);
    return checkConfigDbTypeMismatch(accesses);
}

int countOccurrences(const std::string& haystack, std::string_view needle) {
    int n = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size()))
        ++n;
    return n;
}

} // namespace

// ---------------------------------------------------------------------------
// 型別參數：印出它實際被指定成什麼
// ---------------------------------------------------------------------------

TEST_CASE("型別參數印出實際被指定的型別，不是參數名", "[config_db][CFGDB-001][typename]") {
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：cfg_x、cfg_y 改成 cfg_z 的子類別。
    // 三者原本互不相干，kin 判準下這個 get/set 配對的 kinSets 會是空的，
    // 這條真陽性會被吃掉。改成同族（derived/base）之後 isMatching 仍是
    // false，指控與合併行為都不變。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_z; endclass
          class cfg_x extends cfg_z; endclass
          class cfg_y extends cfg_z; endclass
          class agent_c #(type T = cfg_x);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "merged", cfg));
            endfunction
          endclass
          class env_c;
            function void g();
              cfg_z v;
              uvm_config_db#(cfg_z)::set(null, "*", "merged", v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_x) a1;
          agent_c#(cfg_y) a2;
          env_c e;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);

    // 兩個特化是兩個**不同**的事實，合併後要看得出是哪兩個型別。
    CHECK(message.find("cfg_x") != std::string::npos);
    CHECK(message.find("cfg_y") != std::string::npos);
    // 參數名本身不該再出現 —— 那正是使用者看不懂的東西。
    CHECK(message.find("agent_c::T") == std::string::npos);
}

TEST_CASE("型別參數被指定成 typedef 時，印使用者寫的那個 typedef",
          "[config_db][CFGDB-001][typename]") {
    // 這條擋的是「改用 getCanonicalType()」那條路：canonical 會穿透到
    // `real_cfg`，連 package 前綴一起丟掉（2026-09-12 探針 G 組實測）。
    // 使用者在特化那一行寫的是 alias_cfg_t，訊息就該講 alias_cfg_t。
    //
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：other_cfg 改成 real_cfg 的子類別。
    // 原本兩者互不相干，get 端解出 real_cfg、set 端是 other_cfg，kinSets 會是
    // 空的，真陽性被吃掉。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
          typedef real_cfg alias_cfg_t;
          class other_cfg extends real_cfg; endclass
          class agent_c #(type T = other_cfg);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "k", cfg));
            endfunction
          endclass
          class env_c;
            function void g();
              other_cfg v;
              uvm_config_db#(other_cfg)::set(null, "*", "k", v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(alias_cfg_t) a1;
          env_c e;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("p::alias_cfg_t") != std::string::npos);
}

TEST_CASE("鏈式型別參數會遞迴解析到真正的型別", "[config_db][CFGDB-001][typename]") {
    // 外層的 OT 傳給內層的 IT：內層參數的 targetType 本身又是一個型別參數
    // 別名（2026-09-12 探針 I 組）。只解一層會印出 `p::outer_c::OT`，一樣
    // 是使用者看不懂的東西。
    //
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：cfg_a 改成 cfg_other 的子類別。
    // 原本兩者互不相干，get 端解出 cfg_a、set 端是 cfg_other，kinSets 會是
    // 空的，真陽性被吃掉。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_other; endclass
          class cfg_a extends cfg_other; endclass
          class inner_c #(type IT = cfg_other);
            IT v;
            function void f();
              void'(uvm_config_db#(IT)::get(null, "", "ki", v));
            endfunction
          endclass
          class outer_c #(type OT = cfg_other);
            inner_c#(OT) i;
          endclass
          class env_c;
            function void g();
              cfg_other v;
              uvm_config_db#(cfg_other)::set(null, "*", "ki", v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          outer_c#(cfg_a) o1;
          env_c e;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("cfg_a") != std::string::npos);
    CHECK(diags[0].message.find("::OT") == std::string::npos);
    CHECK(diags[0].message.find("::IT") == std::string::npos);
}

// ---------------------------------------------------------------------------
// 對照組：不是型別參數的別名，印法一個字都不能變
// ---------------------------------------------------------------------------

TEST_CASE("一般 typedef 的印法不變 —— enum 不展開、struct 不展開",
          "[config_db][CFGDB-001][typename]") {
    // 這是「無條件改用 canonical」的回歸守衛。canonical 對這兩個形狀會印成
    // `enum{RED=32'sd0,GREEN=32'sd1}p::color_e` 與
    // `struct packed{bit[3:0] a;bit b;}p::s$1`（2026-09-12 探針 D 組實測）。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          typedef enum { RED, GREEN } color_e;
          typedef struct packed { bit [3:0] a; bit b; } frame_t;
          class c;
            function void f();
              color_e cv; frame_t fv; string s;
              uvm_config_db#(color_e)::set(null, "*", "kc", cv);
              uvm_config_db#(frame_t)::set(null, "*", "kc", fv);
              void'(uvm_config_db#(string)::get(null, "", "kc", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    CHECK(message.find("p::color_e") != std::string::npos);
    CHECK(message.find("p::frame_t") != std::string::npos);
    CHECK(message.find("enum{") == std::string::npos);
    CHECK(message.find("struct packed{") == std::string::npos);
}

TEST_CASE("寫在 class 裡的 typedef 不會被誤認成型別參數",
          "[config_db][CFGDB-001][typename]") {
    // 判準看的是 parent scope 為 ClassType **且**掛在 genericParameters 裡。
    // 少了後半條，class 內的一般 typedef 就會被誤認（它的 parent 也是
    // ClassType），而它根本沒有 targetType 可以解 —— 這條守的是後半條。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
          class holder_c;
            typedef real_cfg nested_t;
            function void f();
              nested_t nv; string s;
              uvm_config_db#(nested_t)::set(null, "*", "kn", nv);
              void'(uvm_config_db#(string)::get(null, "", "kn", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("p::holder_c::nested_t") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 清單截斷：換了印法之後，同一行會列出 N 個不同的型別
// ---------------------------------------------------------------------------

TEST_CASE("型別清單超過上限時截斷並說明還有幾個", "[config_db][CFGDB-001][typename]") {
    // 換印法之前，十個特化印出同一個字串、去重後只剩一個，清單長度不是問題。
    // 換之後它們變成十個不同的名稱 —— 訊息會把十個型別全列出來。
    // 上限是 5，其餘以 "and N more" 收尾。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_01; endclass
          class cfg_02; endclass
          class cfg_03; endclass
          class cfg_04; endclass
          class cfg_05; endclass
          class cfg_06; endclass
          class cfg_07; endclass
          class agent_c #(type T = cfg_01);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "k", cfg));
            endfunction
          endclass
          class env_c;
            function void g();
              string s;
              uvm_config_db#(string)::set(null, "*", "k", s);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_01) a1; agent_c#(cfg_02) a2; agent_c#(cfg_03) a3;
          agent_c#(cfg_04) a4; agent_c#(cfg_05) a5; agent_c#(cfg_06) a6;
          agent_c#(cfg_07) a7;
          env_c e;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);

    // 七個型別、上限五個 ⇒ 列五個 + "and 2 more"。
    CHECK(message.find("and 2 more") != std::string::npos);
    CHECK(countOccurrences(message, "cfg_0") == 5);
    // 截掉的是排序在後面的，不是隨走訪順序挑的 —— 否則同一份程式碼兩次分析
    // 可能列出不同的五個。
    CHECK(message.find("cfg_01") != std::string::npos);
    CHECK(message.find("cfg_05") != std::string::npos);
    CHECK(message.find("cfg_06") == std::string::npos);
    CHECK(message.find("cfg_07") == std::string::npos);
}

TEST_CASE("set 清單也套用同一個截斷", "[config_db][CFGDB-001][typename]") {
    // set 清單本來就沒有上限。它與 get 清單來自同一個問題（同一個 field 可能
    // 有很多型別），用同一個 helper。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_01; endclass
          class cfg_02; endclass
          class cfg_03; endclass
          class cfg_04; endclass
          class cfg_05; endclass
          class cfg_06; endclass
          class c;
            function void f();
              cfg_01 v1; cfg_02 v2; cfg_03 v3; cfg_04 v4; cfg_05 v5; cfg_06 v6;
              string s;
              uvm_config_db#(cfg_01)::set(null, "*", "k", v1);
              uvm_config_db#(cfg_02)::set(null, "*", "k", v2);
              uvm_config_db#(cfg_03)::set(null, "*", "k", v3);
              uvm_config_db#(cfg_04)::set(null, "*", "k", v4);
              uvm_config_db#(cfg_05)::set(null, "*", "k", v5);
              uvm_config_db#(cfg_06)::set(null, "*", "k", v6);
              void'(uvm_config_db#(string)::get(null, "", "k", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    CHECK(message.find("and 1 more") != std::string::npos);
    CHECK(countOccurrences(message, "cfg_0") == 5);
    CHECK(message.find("cfg_06") == std::string::npos);
}

TEST_CASE("剛好等於上限時不加 more 尾巴", "[config_db][CFGDB-001][typename]") {
    // 邊界：5 個不截斷。差一個就變成「列 4 個 + and 1 more」，那比直接列 5 個
    // 還長，是純粹的退步。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_01; endclass
          class cfg_02; endclass
          class cfg_03; endclass
          class cfg_04; endclass
          class cfg_05; endclass
          class c;
            function void f();
              cfg_01 v1; cfg_02 v2; cfg_03 v3; cfg_04 v4; cfg_05 v5;
              string s;
              uvm_config_db#(cfg_01)::set(null, "*", "k", v1);
              uvm_config_db#(cfg_02)::set(null, "*", "k", v2);
              uvm_config_db#(cfg_03)::set(null, "*", "k", v3);
              uvm_config_db#(cfg_04)::set(null, "*", "k", v4);
              uvm_config_db#(cfg_05)::set(null, "*", "k", v5);
              void'(uvm_config_db#(string)::get(null, "", "k", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    CHECK(message.find("more") == std::string::npos);
    CHECK(countOccurrences(message, "cfg_0") == 5);
}

// ---------------------------------------------------------------------------
// 已知限制
// ---------------------------------------------------------------------------

TEST_CASE("已知限制：型別參數包在更外層特化裡時，仍然印參數名",
          "[config_db][CFGDB-001][typename]") {
    // **這條斷言的是限制，不是期望行為。**
    //
    // `uvm_config_db#(wrapper#(T))` 的 T 是一個 ClassType（wrapper 的特化），
    // 不是 TypeAlias，判準碰不到它；印出來的 `wrapper#(p::agent_c::T)` 由
    // slang 的 TypePrinter 遞迴產生（2026-09-12 探針 H 組實測）。要修得換掉
    // 整個 TypePrinter 或自己走一遍型別樹，成本與收益都要重新評估。
    //
    // 修好時這條會紅 —— 那正是要的信號。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_a; endclass
          class wrapper #(type U = int); endclass
          class agent_c #(type T = cfg_a);
            wrapper#(T) w;
            function void f();
              void'(uvm_config_db#(wrapper#(T))::get(null, "", "kw", w));
            endfunction
          endclass
          class env_c;
            function void g();
              string s;
              uvm_config_db#(string)::set(null, "*", "kw", s);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_a) a1;
          env_c e;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("wrapper#(p::agent_c::T)") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 以下三條是 mutation 實測補回來的 —— 每一條都對應一個「改壞了卻全綠」的缺口
// ---------------------------------------------------------------------------

TEST_CASE("參數化 class **內部**的一般 typedef 不會被誤認成型別參數",
          "[config_db][CFGDB-001][typename]") {
    // 與上面「寫在 class 裡的 typedef」那條的差別：那條的 holder_c **不是**
    // 參數化 class，genericParameters 是空的，於是「拿掉 getTypeAlias() 比對」
    // 這個 mutation 在它身上走不到迴圈裡 —— 2026-09-12 實測 100/100 全綠，
    // 等於那條守不住判準的後半。
    //
    // 這裡的 nested_t 掛在一個**有型別參數**的特化底下，少了
    // `getTypeAlias() == type` 那半條就會被當成 T，印出 T 的 target。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
          class agent_c #(type T = int);
            typedef real_cfg nested_t;
            function void f();
              nested_t nv; string s;
              uvm_config_db#(nested_t)::set(null, "*", "kn", nv);
              void'(uvm_config_db#(string)::get(null, "", "kn", s));
            endfunction
          endclass
        endpackage

        module tb;
          p::agent_c#(int) a;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("nested_t") != std::string::npos);
    // 被誤認的話印的會是 T 的 target。
    CHECK(diags[0].message.find("int") == std::string::npos);
}

TEST_CASE("清單順序依顯示名稱，不是依 slang 的原始名稱",
          "[config_db][CFGDB-001][typename]") {
    // 排序鍵與顯示名稱必須是同一個 —— 否則截斷截掉的不是使用者看到的最後
    // 幾個。「七個特化」那條測不到這件事：它們的 toString 全部相同
    // （`p::agent_c::T`），排序退化成宣告位置，兩種鍵剛好同序，2026-09-12
    // 實測改回 toString() 仍 100/100 全綠。
    //
    // 這裡刻意讓兩種鍵**排出相反的順序**：
    //   顯示名稱：qq_cfg  <  zz_cfg
    //   toString：p::agent_c::T（就是 zz_cfg）  <  qq_cfg
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class zz_cfg; endclass
          class qq_cfg; endclass
          class agent_c #(type T = zz_cfg);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "k", v);
            endfunction
          endclass
          class other_c;
            function void g();
              qq_cfg v; string s;
              uvm_config_db#(qq_cfg)::set(null, "*", "k", v);
              void'(uvm_config_db#(string)::get(null, "", "k", s));
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(zz_cfg) a1;
          other_c o;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    auto qqPos = message.find("qq_cfg");
    auto zzPos = message.find("zz_cfg");
    REQUIRE(qqPos != std::string::npos);
    REQUIRE(zzPos != std::string::npos);
    CHECK(qqPos < zzPos);
}

TEST_CASE("兩個不同型別印出同一個名稱時，set 清單只列一次",
          "[config_db][CFGDB-001][typename]") {
    // slang 的 TypePrinter 對 ClassType 只印 type.name，不加 package 前綴
    // （third_party/slang/source/ast/types/TypePrinter.cpp:374-380）。所以
    // pa::widget 與 pb::widget 是兩個**真實不同**的型別，卻印出同一個字串。
    // 這正是 ConfigDbTypeMismatch.cpp 的 TypeByPointer 註解說「絕對不要用名稱
    // 當身分」的那個現象，這條測試是它的活證據。
    //
    // 身分仍然分得開（兩個 set 各自參與比對），但**訊息**裡同一個名字印兩次
    // 沒有任何資訊量。2026-09-12 實測：拿掉 set 側去重，109 條測試全綠。
    auto diags = analyze(R"sv(
        package pa; class widget; endclass endpackage
        package pb; class widget; endclass endpackage
        package pc;
          import uvm_pkg::*;
          class c;
            function void f();
              pa::widget a; pb::widget b; string s;
              uvm_config_db#(pa::widget)::set(null, "*", "k", a);
              uvm_config_db#(pb::widget)::set(null, "*", "k", b);
              void'(uvm_config_db#(string)::get(null, "", "k", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    CHECK(countOccurrences(message, "widget") == 1);
}

// ---------------------------------------------------------------------------
// 以下三條出自 2026-09-12 第一輪冷讀
// ---------------------------------------------------------------------------

TEST_CASE("同一行的兩個 get 型別印出同名時，get 清單只列一次",
          "[config_db][CFGDB-001][typename]") {
    // 上面「set 清單只列一次」那條的 get 側姊妹。冷讀指出兩側不對稱：換印法
    // 之前，get 側去重是靠 ParameterizedClassCollectionTests.cpp 那條「同一行
    // 只產生一條診斷」天然守住的（兩個特化印出完全相同的字串），而那條測試
    // 在這個里程碑被翻轉成「兩個名稱不同」之後，**沒有任何測試接手**。
    // 2026-09-12 實測：拿掉 get 側去重，112 條全綠。
    //
    // 這裡讓兩個特化的 T 各自解出 pa::widget 與 pb::widget —— 兩個真實不同的
    // 型別，而 ClassType 不印 package 前綴，於是同一行的兩個 get 印出同一個
    // 字串 "widget"。
    auto diags = analyze(R"sv(
        package pa; class widget; endclass endpackage
        package pb; class widget; endclass endpackage
        package pc;
          import uvm_pkg::*;
          class agent_c #(type T = int);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "k", cfg));
            endfunction
          endclass
          class other_c;
            function void g();
              string s;
              uvm_config_db#(string)::set(null, "*", "k", s);
            endfunction
          endclass
        endpackage

        module tb;
          pc::agent_c#(pa::widget) a1;
          pc::agent_c#(pb::widget) a2;
          pc::other_c o;
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    const std::string& message = diags[0].message;
    INFO("message = " << message);
    // 前提：兩個特化真的都走到了（否則這條測試會在「只收到一筆」時也通過，
    // 那等於沒有鑑別力）。兩筆合併成一條診斷，訊息裡 widget 只出現一次。
    CHECK(countOccurrences(message, "widget") == 1);
}

TEST_CASE("module 的 parameter type 也解得開", "[config_db][CFGDB-001][typename]") {
    // 冷讀指出第一版判準走 genericParameters，而 module / interface 的型別參數
    // owner 是 InstanceBodySymbol，那上面沒有 genericParameters。實測確認：
    // 第一版印出 `m.T`。判準改成在 parent scope 查名字之後，這個形狀一併解開。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
        endpackage
        module m #(type T = p::real_cfg);
          import uvm_pkg::*;
          T v; string s;
          initial begin
            void'(uvm_config_db#(T)::get(null, "", "k", v));
            uvm_config_db#(string)::set(null, "*", "k", s);
          end
        endmodule
        module top;
          m #(p::real_cfg) inst ();
        endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("real_cfg") != std::string::npos);
    CHECK(diags[0].message.find("m.T") == std::string::npos);
}

TEST_CASE("class body 裡的 localparam type 也解得開",
          "[config_db][CFGDB-001][typename]") {
    // 同上，另一個 genericParameters 涵蓋不到的形狀：ClassSymbols.cpp:1084 的
    // 迴圈只在 `!param.isLocalParam()` 時才把參數放進 genericParameters，所以
    // localparam type 不在那份清單裡。實測確認第一版印出 `p::agent_c::LT`。
    auto diags = analyze(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
          class agent_c #(type T = int);
            localparam type LT = real_cfg;
            function void f();
              LT v; string s;
              uvm_config_db#(LT)::set(null, "*", "k", v);
              void'(uvm_config_db#(string)::get(null, "", "k", s));
            endfunction
          endclass
        endpackage

        module tb; p::agent_c#(int) a; endmodule
    )sv");

    REQUIRE(diags.size() == 1);
    INFO("message = " << diags[0].message);
    CHECK(diags[0].message.find("real_cfg") != std::string::npos);
    CHECK(diags[0].message.find("::LT") == std::string::npos);
}
