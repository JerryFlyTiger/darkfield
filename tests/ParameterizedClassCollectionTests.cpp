// 走訪範圍：參數化 class（parameterized / generic class）內的 config_db 呼叫。
//
// 為什麼獨立成一檔：2026-09-11 實測，寫在參數化 class body 內的呼叫**一筆都
// 收不到**，而同一個 package 裡的具體 class 收得到。這與 2026-09-09 的 module
// scope 缺口是同一類問題（走訪範圍），但底層機制不同——module 缺的是進入點，
// 這裡缺的是「走到 GenericClassDefSymbol 時，它的 specializations() 還是空的」。
//
// 機制錨點（兩次唯讀測繪的交集）：
//   - GenericClassDefSymbol 不是 Scope（ClassSymbols.h:236），body 只存在於各個
//     ClassType 特化裡；走訪它時 slang 的 visitDefault 改走 specializations()
//     （ASTVisitor.h:140-143）。specializations() 空 ⇒ body 一個節點都碰不到。
//   - 特化由名稱查找觸發：顯式 #() 走 Lookup.cpp:795-799，裸名走
//     Lookup.cpp:963 的 getDefaultSpecialization。
//
// 斷言全部以「收到幾筆」表述，理由同 ModuleScopeCollectionTests.cpp：
// 「有沒有」分不出收 1 筆與收 N 筆，而特化一多，同一行原始碼就可能被走訪多次。

#include <algorithm>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbTypeMismatch.h"
#include "analysis/CheckRegistry.h"
#include "analysis/ConfigDbGetReturnIgnored.h"
#include "model/ConfigDbCollector.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Symbol.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/diagnostics/Diagnostics.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

int countByField(const std::vector<ConfigDbAccess>& accesses, std::string_view field) {
    return static_cast<int>(std::count_if(accesses.begin(), accesses.end(),
                                          [&](const ConfigDbAccess& a) {
                                              return a.fieldName && *a.fieldName == field;
                                          }));
}

} // namespace

// ---------------------------------------------------------------------------
// 對照組：確認測試環境本身沒問題
// ---------------------------------------------------------------------------

TEST_CASE("對照組：具體 class 內的呼叫收得到", "[config_db][collector][param_class]") {
    // 這一條**現在就該綠**。它不驗參數化 class，驗的是「本檔其餘測試若紅，
    // 原因不是 stub 環境或 package 走訪壞掉」。沒有它，下面每一條紅掉時
    // 都得重新排除一次環境因素。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class concrete_c;
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_concrete", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "k_concrete") == 1);
}

// ---------------------------------------------------------------------------
// 四種形狀。每一種都讓該 generic class **恰好有一個特化**，這樣「應該收幾筆」
// 沒有爭議（都是 1）。多特化時該收幾筆是另一個規格問題（特化選擇），不在本檔
// 第一輪處理——先把「一筆都收不到」修好。
// ---------------------------------------------------------------------------

TEST_CASE("參數化 class 的 inline 方法內，呼叫收得到", "[config_db][collector][param_class]") {
    // 變數宣告 p_inline#(bit) 是顯式 #()，依 Lookup.cpp:795-799 會觸發具現，
    // 所以 specMap 裡恰好一個特化。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_inline #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_inline", v);
            endfunction
          endclass

          class holder;
            p_inline#(bit) h;
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "k_inline") == 1);
}

TEST_CASE("參數化 class 的 extern 類外定義內，呼叫收得到", "[config_db][collector][param_class]") {
    // extern 定義的 body 掛在 class scope 上，但語法上寫在 class 之外。
    // 真實 UVM 程式碼大量使用這個形狀（dv_base_agent 等基底類別）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_extern #(type T = int);
            extern function void f();
          endclass

          function void p_extern::f();
            int v;
            uvm_config_db#(int)::set(null, "*", "k_extern", v);
          endfunction

          class holder;
            p_extern#(bit) h;
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "k_extern") == 1);
}

TEST_CASE("參數化 class 被具體 class 繼承時，基底 body 的呼叫收得到",
          "[config_db][collector][param_class]") {
    // ⚠ 2026-09-11 的 MCP 探針顯示：derived class **自己 body 裡**的呼叫收得到，
    // 收不到的是它繼承來的參數化基底 body。決策紀錄原本寫「被繼承也是 0 筆」
    // 不夠精確，這一條就是把那個區別釘死。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_base #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_base", v);
            endfunction
          endclass

          class derived extends p_base#(byte);
            function void g();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_derived", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // derived 自己的 body：已知收得到。放在同一條測試裡，才能在紅的時候
    // 一眼看出「是基底沒收到」而不是「整條都沒收到」。
    CHECK(countByField(accesses, "k_derived") == 1);
    CHECK(countByField(accesses, "k_base") == 1);
}

TEST_CASE("參數化 class 內的 get 也收得到", "[config_db][collector][param_class]") {
    // set 與 get 走的是同一段收集邏輯（ConfigDbCollector.cpp:72-79 只比對方法名），
    // 但 CFGDB-001 改為以 get 為中心後（決策 24），get 漏收的後果比 set 更嚴重：
    // 漏掉一個 get 等於漏掉一整條診斷，漏掉一個 set 只是可能誤報。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_get #(type T = int);
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "k_get", v));
            endfunction
          endclass

          class holder;
            p_get#(bit) h;
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "k_get") == 1);
}

// ---------------------------------------------------------------------------
// 診斷測試：兩個互相矛盾的假說，這一條直接裁決
// ---------------------------------------------------------------------------

TEST_CASE("先強制 elaborate 再收集，結果必須與直接收集相同",
          "[config_db][collector][param_class][timing]") {
    // 兩份唯讀測繪對「為什麼 0 筆」給了**互相矛盾**的假說：
    //
    //   (甲) 時序：collectConfigDbAccesses 先走 package（ConfigDbCollector.cpp:199-206）
    //        才呼叫 getRoot()（:229）。走 package 那一刻 elaborate 還沒跑，
    //        specMap 是空的；等 getRoot() 把特化填好，走訪已經路過了。
    //
    //   (乙) 具現：沒有任何真實引用的 generic class 永遠不會進 specMap；
    //        elaborate 收尾的 getInvalidSpecialization() 被 ClassSymbols.cpp:1112
    //        的 if (!forceInvalidParams) 擋在快取之外，不留痕跡。
    //
    // 本測試讓呼叫端**先**付掉 elaborate 再收集。若 (甲) 成立，這一條會綠
    // 而上面的 k_inline 紅；若 (乙) 成立，兩條一起紅——因為 holder 裡的
    // p_inline#(bit) 是顯式 #()，依 (乙) 的觸發表本來就該進 specMap，
    // 先不先 elaborate 都一樣。
    //
    // 修好之後這一條不會變冗餘：它釘住「getRoot() 必須在走訪之前」這個
    // 順序約束，防止日後有人為了省 elaboration 成本又把它挪回後面。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_inline #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_timing", v);
            endfunction
          endclass

          class holder;
            p_inline#(bit) h;
          endclass
        endpackage
    )sv");

    // 強制 elaborate，之後才收集。
    (void)compilation->getRoot();
    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "k_timing") == 1);
}

// ---------------------------------------------------------------------------
// 根因：slang 在這個情境下根本沒有產生任何特化
// ---------------------------------------------------------------------------

TEST_CASE("未被實例化的 class，其成員變數宣告不會觸發基底的特化具現",
          "[config_db][collector][param_class]") {
    // 這一條記錄的是 **slang 的行為**，不是我們的期望行為。它存在的理由是：
    // 兩份唯讀測繪都推導錯了，實測才問出真相，而這個真相決定了整個修法方向。
    //
    // 直覺上 `p_inline#(bit) h;` 是顯式 #()，依 Lookup.cpp:795-799 應該當場
    // 觸發 getSpecialization。實測不會——因為 slang 的 DeclaredType 是 lazy 的：
    // 沒有人 new 出 holder、沒有人碰 h，h 的型別就永遠不必解析，那次名稱查找
    // 從未發生。**宣告存在 ≠ 名稱查找發生。**
    //
    // 連 getRoot() 強制 elaborate 都救不了：elaborate 收尾對 numSpecializations()
    // == 0 的 generic class 確實會跑一次 getInvalidSpecialization()
    // （ElabVisitors.h:497-503），但那次結果被 ClassSymbols.cpp:1112 的
    // if (!forceInvalidParams) 擋在快取外，不進 specMap、不留痕跡。
    //
    // 後果：走訪走到 GenericClassDefSymbol 時，slang 的 visitDefault
    // （ASTVisitor.h:140-143）對著一個空的 specializations() 跑 for 迴圈，
    // body 一個節點都碰不到。這就是「一筆都收不到」的根因——不是我們的走訪
    // 漏了進入點，是**根本沒有東西可走**。
    //
    // 若 slang 升版後這一條變紅（numSpecializations 不再是 0），代表上游改了
    // 具現時機，修法的前提隨之改變，必須重新評估——這正是本測試的用途。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_inline #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_probe", v);
            endfunction
          endclass

          class holder;
            p_inline#(bit) h;
          endclass
        endpackage
    )sv");

    (void)compilation->getRoot();

    const slang::ast::GenericClassDefSymbol* generic = nullptr;
    for (auto* pkg : compilation->getPackages()) {
        for (auto& member : pkg->members()) {
            if (member.name == "p_inline" &&
                member.kind == slang::ast::SymbolKind::GenericClassDef) {
                generic = &member.as<slang::ast::GenericClassDefSymbol>();
            }
        }
    }

    REQUIRE(generic != nullptr);
    CHECK(generic->numSpecializations() == 0);
}

// ---------------------------------------------------------------------------
// 冷讀發現：兩條高嚴重度，先用測試釘住問題存在
// ---------------------------------------------------------------------------

TEST_CASE("強迫使用者來源的 class 特化，不得憑空造出編譯錯誤",
          "[config_db][collector][param_class]") {
    // **決策 27 唯一的護欄，2026-09-13 之前完全沒有測試守著。**
    //
    // 決策 27 讓使用者來源的零特化 class 走預設特化，那會**真的去綁定 body**。
    // 依賴不在這次 compilation 裡時（LSP 單檔場景是必然，語料 sparse checkout
    // 也是），綁定會冒出 `unknown class or package` 這類錯誤 —— 而那些錯誤
    // 是**我們造出來的**，使用者只是打開一個檔案，什麼都沒做。
    //
    // 它們不會停在內部：MCP 的 renderAnalyze 把 compilation->getAllDiagnostics()
    // 的 error 級診斷原封不動吐進 compileErrors[]，而收集在它之前跑
    // （src/mcp/Tools.cpp）。使用者看到的是憑空多出來的編譯錯誤。
    //
    // 2026-09-11 在真實 UVM 上量到的 138 條正是這個失敗模式，只是那次的來源
    // 是 UVM 內部的零特化 generic class。限定使用者來源擋掉了那 138 條，
    // **但完全沒有擋住使用者自己那一側** —— RealUvmTests.cpp 的兩條污染測試
    // 都碰不到這個形狀（一條的 fixture 裡沒有任何使用者來源 generic class，
    // 另一條的依賴是完整的）。
    //
    // 結構上的修法：強迫出來的特化以**一個 isUninstantiated 的 scope** 建立
    // （拿 getInvalidSpecialization() 當 scope），slang 因此抑制它 body 裡產生
    // 的診斷（ClassSymbols.cpp:1066 設旗標，:1114-1121 導進 uninstantiatedSpecMap）。
    // 型別參數仍然取真實的預設值，決策 27 的收益一點都沒少。
    //
    // ⚠ 這條與「收得到」必須一起斷言。只驗「沒有新錯誤」的話，一個什麼都不做
    // 的收集器也會通過。
    constexpr std::string_view code = R"sv(
        package p;
          import uvm_pkg::*;
          class dead_env #(type CFG_T = int);
            undefined_pkg::thing_t missing;
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_incomplete", v);
            endfunction
          endclass
        endpackage
    )sv";

    auto countErrors = [](const slang::Diagnostics& diags) {
        int n = 0;
        for (const auto& d : diags)
            if (d.isError())
                ++n;
        return n;
    };

    auto baseline = compileWithStub(code);
    const int baselineErrors = countErrors(baseline->getAllDiagnostics());

    auto analyzed = compileWithStub(code);
    auto accesses = collectConfigDbAccesses(*analyzed);
    const int analyzedErrors = countErrors(analyzed->getAllDiagnostics());

    INFO("baseline=" << baselineErrors << " analyzed=" << analyzedErrors);
    CHECK(analyzedErrors == baselineErrors);

    // 前提：body 真的被走訪了。沒有這條，上面那個相等在「收集器什麼都沒做」
    // 時也成立。
    CHECK(countByField(accesses, "k_incomplete") == 1);
}

TEST_CASE("型別參數沒有預設值時，退回 invalid 特化且不得標記 fromDefaultParameters",
          "[config_db][collector][param_class]") {
    // **決策 27 的 fallback 分支，2026-09-13 第一輪冷讀指出它沒有任何測試覆蓋。**
    //
    // getDefaultSpecialization() 在某個參數沒有預設值時回傳 nullptr
    // （ClassSymbols.cpp:985-993），收集器退回 getInvalidSpecialization()。
    // 冷讀查過當時三個測試檔裡**每一個**參數化 class 的參數都帶預設值，
    // 所以這條路不可達 —— 把退回時的 isDefault 誤植成 true 不會有測試變紅。
    //
    // 兩個斷言各守一半：
    //   - 依賴型別參數的呼叫收不到（T 是 error，被 isError 守衛擋掉）
    //     ⇒ 證明真的退回了 invalid 特化，不是走預設特化。
    //   - 具體型別的呼叫收得到，fromForcedSpecialization 為 true 而
    //     fromDefaultParameters 為 **false** ⇒ 守住退回分支的旗標。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_a; endclass

          class no_default_c #(type T);
            function void f();
              T pv;
              cfg_a cv;
              uvm_config_db#(T)::set(null, "*", "nd_param", pv);
              uvm_config_db#(cfg_a)::set(null, "*", "nd_concrete", cv);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 退回 invalid 特化：T 是 error type，整筆不收。
    CHECK(countByField(accesses, "nd_param") == 0);

    const ConfigDbAccess* concrete = nullptr;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "nd_concrete")
            concrete = &a;
    REQUIRE(concrete != nullptr);
    CHECK(concrete->fromForcedSpecialization);
    CHECK_FALSE(concrete->fromDefaultParameters);
}

TEST_CASE("同一個 Compilation 收集兩次，結果必須完全相同",
          "[config_db][collector][param_class]") {
    // 這條守的是「同一份輸入分析兩次得到同一個答案」。
    //
    // 歷史：收集器原本叫 getDefaultSpecialization()，那**有副作用** —— 結果會
    // 寫進該 symbol 自己的 specMap（ClassSymbols.cpp:1112-1127 的 else 分支），
    // 而 symbol 隨 Compilation 存活。第二次收集時 numSpecializations() 不再是
    // 0，同一筆呼叫改走「真實特化」而不被標記。
    //
    // 2026-09-11 改叫 getInvalidSpecialization() 讓這個風險從結構上消失
    // （forceInvalidParams 為真時結果不進 specMap，ClassSymbols.cpp:1112）。
    //
    // ⚠ **2026-09-13（決策 27）把 getDefaultSpecialization() 帶回來了，
    // 這條測試守的東西因此換了一個機制。** 這個 fixture 的 p_twice 走
    // compileWithStub（不指派 SourceLibrary）⇒ 判定為使用者來源 ⇒ 走預設特化。
    // 現在保住冪等的是**決策 27a**：強迫出來的預設特化以一個 isUninstantiated
    // 的 scope 建立，落進 uninstantiatedSpecMap 而不是 specMap
    // （ClassSymbols.cpp:1114-1121），numSpecializations() 恆為 0。
    //
    // 不要讀成「用 invalid 特化就夠了」而把 27a 拿掉 —— mutation 實測
    // （27a 還原成用 parent scope）這條會紅。
    //
    // 測試本身一個字都不用改，因為「冪等」是對呼叫端的承諾，不是對某個實作
    // 手法的承諾。
    //
    // 這不是假想情境：MCP 的 ToolExecutor 只保留最近一次 CompiledUnit，
    // 對同一組 files 連續呼叫 darkfield.analyze 兩次就會命中同一個 Compilation
    // （src/mcp/Tools.cpp 的 getOrCompile）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class p_twice #(type T = int);
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "k_twice", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto first = collectConfigDbAccesses(*compilation);
    auto second = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(first, "k_twice") == 1);
    REQUIRE(countByField(second, "k_twice") == 1);

    auto flagOf = [](const std::vector<ConfigDbAccess>& v) {
        for (const auto& a : v)
            if (a.fieldName && *a.fieldName == "k_twice")
                return a.fromForcedSpecialization;
        return false;
    };

    // 標記必須冪等。不冪等的話，同一份輸入分析兩次會得到不同的診斷。
    CHECK(flagOf(first) == flagOf(second));
}

TEST_CASE("從未被具現的 class 裡的 set，不得讓無關的真實 get 誤報",
          "[config_db][collector][param_class]") {
    // 冷讀提的反例，實測確認：
    //
    // dead_util 從未被任何地方具現，它的 set 是我們主動叫出預設特化才看到的，
    // T 是 slang 用參數預設值湊出來的。把它計入 setsByField 之後，一個**完全
    // 無關**的真實 get 就從「這個 field 根本沒有 set」（CFGDB-002 的範圍，
    // 本來不報）變成「有 set 但型別不符」而被 CFGDB-001 報出來。
    //
    // "cfg" 是 UVM 通用慣例，這個碰撞在真實程式碼裡必然發生 —— 決策 24 就是
    // 為了這件事才把 CFGDB-001 改成以 get 為中心的。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;

          class my_cfg;
          endclass

          class dead_util #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "cfg", v);
            endfunction
          endclass

          class real_user;
            function void g();
              my_cfg c;
              void'(uvm_config_db#(my_cfg)::get(null, "", "cfg", c));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto diagnostics = checkConfigDbTypeMismatch(accesses);

    CHECK(diagnostics.empty());
}

TEST_CASE("強迫特化來的 set 型別相符時，可以讓真實的 get 不被報",
          "[config_db][collector][param_class]") {
    // 不對稱處理的「解釋」那一半（另一半是上一條的「不指控」）。
    //
    // dead_util 從未被任何地方具現，收集器是主動叫 getInvalidSpecialization()
    // 才看到它的 set；但那筆 set 的 T 是原始碼寫死的 cfg_b，不是湊出來的。
    // 同一個 field 另有一筆真實的 cfg_a set，所以 setsByField 非空、get 會走
    // 進比對 —— 少了 forcedSetsByField 的參與，cfg_b 的 get 找不到相符型別
    // 而被誤報。
    //
    // 這正是語料上 cip_base_env.sv:107 的形狀：set 寫在一個沒有人具現的參數化
    // class 的 build_phase 裡，型別是具體的 edn_push_pull_agent_cfg_t。
    //
    // 2026-12-03 改成 cfg_a extends cfg_b（backlog「forced 解釋路徑只有一條測試
    // 在守」）。原本 cfg_a、cfg_b 無關，2026-09-28 加入 kin 判準之後，真實的
    // cfg_a set 與 cfg_b get 不同族，kinSets 為空就直接 continue，根本走不到
    // forced 解釋路徑——解釋路徑整條停用（P-false）這條照樣綠。改成同族但型別
    // 不相符（子類別不 match 父類別），真實 set 才會留在 kinSets 裡、讓 get
    // 走到解釋路徑。下面的前提斷言釘住這件事。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;

          class cfg_b; endclass
          class cfg_a extends cfg_b; endclass

          class dead_util #(type T = int);
            function void f();
              cfg_b v;
              uvm_config_db#(cfg_b)::set(null, "*", "shared", v);
            endfunction
          endclass

          class real_setter;
            function void g();
              cfg_a v;
              uvm_config_db#(cfg_a)::set(null, "*", "shared", v);
            endfunction
          endclass

          class real_getter;
            function void h();
              cfg_b v;
              void'(uvm_config_db#(cfg_b)::get(null, "", "shared", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 先釘住標記本身：少了它，整條不對稱處理都不會啟動。
    bool forcedSetSeen = false;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "shared" && a.op == ConfigDbOp::Set &&
            a.fromForcedSpecialization)
            forcedSetSeen = true;
    CHECK(forcedSetSeen);

    // 前提：拿掉 forced 的 set，剩下的真實 cfg_a set 必須讓這個 get 被報。
    // 這證明真實 set 與 get 同族（kinSets 非空）且型別不相符，所以下面的
    // 「不報」只能來自 forced 解釋路徑，不是 kin 先 continue、也不是有相符
    // 的真實 set。
    std::vector<ConfigDbAccess> withoutForced;
    for (const auto& a : accesses)
        if (!a.fromForcedSpecialization)
            withoutForced.push_back(a);
    auto withoutForcedDiags = checkConfigDbTypeMismatch(withoutForced);
    REQUIRE(withoutForcedDiags.size() == 1);
    CHECK(withoutForcedDiags[0].code == "CFGDB-001");

    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("使用者來源的死 class，T 依賴類別參數的呼叫也收得到，且只能解釋不能指控",
          "[config_db][collector][param_class]") {
    // **這條 2026-09-13 之前斷言的是限制**（「一筆都收不到」），決策 27 把它
    // 解除了。舊的機制：強迫特化用 getInvalidSpecialization()，參數全是 error
    // type（ParameterBuilder.cpp:217-218），`T v;` 與 `uvm_config_db#(T)` 都
    // 解析失敗，整個 method body 是 bad node，呼叫連收集都不會發生。
    //
    // 現在使用者來源走預設特化，T 取預設值 cfg_b，呼叫收得到。
    //
    // ⚠ **收得到之後，後果從誤報方向翻到漏報方向，這是刻意的取捨。**
    //   - 之前：dead_util 的 set 看不見 ⇒ 擋不住 real_getter 的 cfg_b get
    //     ⇒ **報一條診斷**。在「這次 compilation 就是全部」的前提下那是對的，
    //     前提不成立時（LSP 只開一個檔案）就是誤報。
    //   - 現在：那筆 set 看得見，帶 fromForcedSpecialization ⇒ 進
    //     forcedSetsByField ⇒ 可以**解釋** real_getter 的 get ⇒ **0 條診斷**。
    //
    // 而這裡的 cfg_b 是**參數預設值湊出來的**（fromDefaultParameters），所以
    // 這個「解釋」用的是一個使用者沒有寫死的型別。方向與決策 24 一致：
    // 寧可漏報，不要指著使用者無從修起的東西。
    //
    // real_setter 的 cfg_a set 是真實的，仍然進 setsByField —— 沒有它，
    // 「0 條診斷」在「整個 fixture 沒被走到」時也成立。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;

          class cfg_a; endclass
          class cfg_b; endclass

          class dead_util #(type T = cfg_b);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "shared", v);
            endfunction
          endclass

          class real_setter;
            function void g();
              cfg_a v;
              uvm_config_db#(cfg_a)::set(null, "*", "shared", v);
            endfunction
          endclass

          class real_getter;
            function void h();
              cfg_b v;
              void'(uvm_config_db#(cfg_b)::get(null, "", "shared", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // dead_util 的 set（cfg_b）+ real_setter 的 set（cfg_a）+ real_getter 的 get。
    REQUIRE(countByField(accesses, "shared") == 3);

    const ConfigDbAccess* dead = nullptr;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "shared" && a.op == ConfigDbOp::Set &&
            a.fromForcedSpecialization)
            dead = &a;
    REQUIRE(dead != nullptr);
    // T 是拿參數預設值湊出來的，不是使用者寫死的。
    CHECK(dead->fromDefaultParameters);

    // 那筆 set 只解釋不指控，get 因此不被報。
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("真實特化的 get 照常下判斷，不得被當成預設特化放過",
          "[config_db][collector][param_class]") {
    // 正對照。少了它，`isDefaultSpecialization` 永遠回 true 也不會有任何測試變紅
    // （2026-09-11 mutation 實測），也就是說「只跳過預設特化」這個限定詞沒有
    // 任何防線 —— 整條 CFGDB-001 對所有參數化 class 靜默失效都察覺不到。
    //
    // 用 module 裡的宣告來強制具現。package 內的宣告（成員變數或 extends）
    // 都是 lazy 的，不會觸發名稱查找（見本檔「未被實例化的 class」那條）；
    // module 會被選為 top，body 在 elaborate 時實際走過，型別因此被解析。
    //
    // 這一條同時守著「getRoot() 必須在走訪之前」：走訪順序是 compilation unit
    // → package → topInstances，若不先 elaborate，走到 package 裡的 p_real 時
    // module 那邊的具現還沒發生，我們會先把預設特化叫出來而錯過真實特化。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;

          class cfg_x; endclass

          class p_real #(type T = int);
            function void f();
              T v;
              void'(uvm_config_db#(T)::get(null, "", "realkey", v));
            endfunction
          endclass

          class setter;
            function void g();
              int v;
              uvm_config_db#(int)::set(null, "*", "realkey", v);
            endfunction
          endclass
        endpackage

        // 必須由 module 實例化才會真的具現。package 裡的 `extends p_real#(cfg_x)`
        // 或成員變數宣告都是 lazy 的，沒有任何東西會去解析它們 —— 2026-09-11
        // 實測：只寫 extends 時收到的 T 是預設值 int 而不是 cfg_x。
        module tb;
          import p::*;
          p_real#(cfg_x) forced;
        endmodule
    )sv");

    auto diagnostics = checkConfigDbTypeMismatch(collectConfigDbAccesses(*compilation));

    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "CFGDB-001");
    CHECK(diagnostics[0].message.find("realkey") != std::string::npos);
}

TEST_CASE("自我參照的參數化 class：走訪 body 時就地新增特化不得出事",
          "[config_db][collector][param_class]") {
    // 冷讀發現：specializations() 是對 specMap 的 lazy view，而 specMap 是
    // boost::unordered_flat_map（util/FlatMap.h:22）—— open addressing，插入會
    // 使既有 iterator 失效。而 spec.visit() 正是 method body 第一次被綁定的
    // 時刻，body 裡若參照同一個 generic class 的另一組參數，就會對我們正在
    // 迭代的 specMap 做 emplace。
    //
    // 收集器因此先把特化快照成 vector 再走訪。這一條就是那個情境的最小重現。
    //
    // ⚠ 這條測試**對它宣稱守護的機制沒有鑑別力**，實測與冷讀都確認：把快照
    // 改回就地迭代，這條仍然全綠。原因是去重鍵含**原始碼位置**
    // （AccessKey，見 tryCollect 尾端），而 node_c#(int) 與 node_c#(bit) 共享
    // 同一段語法樹、同一個呼叫位置，所以只要沒當場崩潰，`== 1` 幾乎必然成立。
    //
    // 保留它的理由是守住「這個形狀不會變成 0 筆或無限迴圈」。真正的防線是
    // 快照本身的結構，那要靠 ASan 建置才驗得到，不在常規測試流程裡。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class node_c #(type T = int);
            function void f();
              node_c#(bit) other;
              int v;
              uvm_config_db#(int)::set(null, "*", "k_self", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 強迫出來的特化與 node_c#(bit)（body 裡參照觸發）兩者的 body 是同一段
    // 原始碼，T 也同樣是字面 int，因此去重後只剩一筆。
    //
    // ⚠ 決策 27 之後 node_c 是使用者來源，強迫用的是**預設特化**而不是
    // invalid 特化（這段註解原本寫 invalid，2026-09-13 冷讀抓到）。斷言不變。
    REQUIRE(countByField(accesses, "k_self") == 1);

    // 去重保留的是最先收到的那一筆 —— 第一輪對強迫特化的收集。
    // 斷言它的標記，否則「保留哪一筆」改變了也沒有任何測試會告警。
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "k_self")
            CHECK(a.fromForcedSpecialization);
}

TEST_CASE("只有值參數的參數化 class：預設特化會把 WIDTH 湊成 8，必須標記",
          "[config_db][collector][param_class]") {
    // **值參數是 fromDefaultParameters 必須存在、而且必須是粗判的理由。**
    //
    // 決策 27 之後，使用者來源的 w_c 走預設特化，WIDTH 被湊成宣告的預設值 8，
    // 於是收到一筆 T 是 `bit[7:0]` 的 set —— 那個型別是我們湊出來的，使用者
    // 原始碼裡沒有任何地方寫過 `bit[7:0]`。
    //
    // 而 `bit[7:0]` 這個型別**不留任何來源痕跡**：它與原始碼直接寫死
    // `bit[7:0]` 完全無法區分。型別參數還能靠 TypeAliasType 的 parent scope
    // 追溯回去，值參數不行。逐筆精確判斷「這個 T 是不是湊的」因此對值參數
    // 不成立，旗標只能以特化為單位一刀切（決策 28）。
    //
    // 2026-09-11 的舊機制用 isDefaultSpecialization 的值參數分支處理同一件事，
    // 2026-09-12 改走 invalid 特化後整套刪掉（湊不出來的東西根本不會出現）。
    // 決策 27 把這個問題帶回來了，但形狀不同：現在是**我們自己決定**何時走
    // 預設特化，而且限定了來源。
    //
    // 診斷層面的後果不變：這筆 set 是強迫特化來的，進 forcedSetsByField，
    // reader 的 bit[15:0] get 因此仍然落進「完全沒有 set」分支，不報。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class w_c #(int WIDTH = 8);
            function void f();
              bit [WIDTH-1:0] v;
              uvm_config_db#(bit[WIDTH-1:0])::set(null, "*", "k_width", v);
            endfunction
          endclass

          class reader;
            function void r();
              bit [15:0] v;
              void'(uvm_config_db#(bit[15:0])::get(null, "", "k_width", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // set 與 get 各一筆。
    REQUIRE(countByField(accesses, "k_width") == 2);

    const ConfigDbAccess* setAccess = nullptr;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "k_width" && a.op == ConfigDbOp::Set)
            setAccess = &a;
    REQUIRE(setAccess != nullptr);

    // 沒有人具現過 w_c，所以這一行執行期不會發生。
    CHECK(setAccess->fromForcedSpecialization);
    // 而且 T 是拿 WIDTH 的預設值湊出來的。
    CHECK(setAccess->fromDefaultParameters);

    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("使用者來源走預設特化時，兩個旗標分別表達兩件不同的事",
          "[config_db][collector][param_class]") {
    // 決策 28：fromForcedSpecialization 只表達「這一行可能不執行」，
    // fromDefaultParameters 表達「這筆是從決策 27 那條預設特化路徑來的，
    // 所以 T 有可能是拿參數預設值湊出來的」。
    //
    // 沒有人具現 base_c，所以兩個 set 都是 forced；兩個都走預設特化，所以
    // 兩個 fromDefaultParameters 都是 true —— **包含那個用具體 typedef 的**。
    // 那是刻意的粗判，理由見值參數那條測試。
    //
    // 對照組 real_c 有真實特化，兩個旗標都必須是 false，否則「零特化」這個
    // 前提被拿掉了也不會有測試告警。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_a; endclass
          class cfg_b; endclass

          class base_c #(type CFG_T = cfg_a);
            function void f();
              CFG_T pv;
              cfg_b cv;
              uvm_config_db#(CFG_T)::set(null, "*", "k_param", pv);
              uvm_config_db#(cfg_b)::set(null, "*", "k_concrete", cv);
            endfunction
          endclass

          class real_c #(type CFG_T = cfg_a);
            function void g();
              CFG_T pv;
              uvm_config_db#(CFG_T)::set(null, "*", "k_real", pv);
            endfunction
          endclass

          class holder extends real_c#(cfg_b);
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    auto findSet = [&](std::string_view field) -> const ConfigDbAccess* {
        for (const auto& a : accesses)
            if (a.op == ConfigDbOp::Set && a.fieldName && *a.fieldName == field)
                return &a;
        return nullptr;
    };

    // 決策 27 之前 k_param 收不到（T 是 error type，被 isError 守衛擋掉），
    // 決策 27 之後 T 是 cfg_a，收得到。
    const ConfigDbAccess* param = findSet("k_param");
    REQUIRE(param != nullptr);
    CHECK(param->fromForcedSpecialization);
    CHECK(param->fromDefaultParameters);

    const ConfigDbAccess* concrete = findSet("k_concrete");
    REQUIRE(concrete != nullptr);
    CHECK(concrete->fromForcedSpecialization);
    CHECK(concrete->fromDefaultParameters);

    // 對照組：有人具現過，兩個旗標都不該立。
    const ConfigDbAccess* real = findSet("k_real");
    REQUIRE(real != nullptr);
    CHECK_FALSE(real->fromForcedSpecialization);
    CHECK_FALSE(real->fromDefaultParameters);
}

TEST_CASE("函式庫來源的零特化 class 維持 invalid 特化，兩個旗標的分工要看得出來",
          "[config_db][collector][param_class]") {
    // 決策 27 的另一半（函式庫來源）在旗標上的表現：
    //   - 依賴型別參數的 set：T 是 error type，被收集層的 isError 守衛擋掉，
    //     整筆收不到。這正是「走 invalid 特化時 T 不可能是湊的」的機制。
    //   - 具體型別的 set：收得到，fromForcedSpecialization 為 true，
    //     但 fromDefaultParameters 必須是 **false** —— 它不是預設特化來的。
    //
    // 兩個旗標若被實作成同一件事（例如直接 `fromDefaultParameters =
    // fromForcedSpecialization`），這條的最後一個斷言會紅。
    MixedCompilation compiled{R"sv(
        package libp;
          import uvm_pkg::*;
          class cfg_a; endclass
          class cfg_b; endclass

          class lib_c #(type CFG_T = cfg_a);
            function void f();
              CFG_T pv;
              cfg_b cv;
              uvm_config_db#(CFG_T)::set(null, "*", "lib_param", pv);
              uvm_config_db#(cfg_b)::set(null, "*", "lib_concrete", cv);
            endfunction
          endclass
        endpackage
    )sv",
                              R"sv(
        package user_p;
        endpackage
    )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);

    // invalid 特化：T 是 error type，整筆不收。
    CHECK(countByField(accesses, "lib_param") == 0);

    const ConfigDbAccess* concrete = nullptr;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "lib_concrete")
            concrete = &a;
    REQUIRE(concrete != nullptr);
    CHECK(concrete->fromForcedSpecialization);
    CHECK_FALSE(concrete->fromDefaultParameters);
}

TEST_CASE("同一行在多個特化下只產生一條診斷", "[config_db][collector][param_class]") {
    // 2026-09-11 OpenTitan 語料：dv_base_agent.sv:55 一行報了 10 條 ——
    // `uvm_config_db#(CFG_T)::get` 寫在參數化 class 裡，收斂迴圈找到 10 個
    // 不同的 CFG_T，每一個都是技術上不同的事實，但使用者看到的是同一行
    // 出現十次。
    //
    // 合併只做在呈現層。收集層的去重鍵含 T 是刻意的（ConfigDbCollector.cpp
    // 的 AccessKey，且 ModuleScopeCollectionTests.cpp 有一條守著「不同參數
    // 特化各收一筆」）—— 動它會直接弄壞型別比對。
    //
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：cfg_x、cfg_y 改成 cfg_z 的子類別
    // ——三者原本互不相干，kin 判準下 kinSets 會是空的，這條真陽性會被吃掉。
    // 改成同族（derived/base）配對後，isMatching 仍然是 false（不同的具體
    // 型別），指控與合併行為都不變，只是不再靠「無關具名型別」這個現在已經
    // 不成立的前提。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_z; endclass
          class cfg_x extends cfg_z; endclass
          class cfg_y extends cfg_z; endclass

          class agent_c #(type T = cfg_x);
            function void f();
              T v;
              void'(uvm_config_db#(T)::get(null, "", "merged", v));
            endfunction
          endclass

          class setter;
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
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 前提：收集層確實收到兩筆（兩個特化各一），合併不是靠少收。
    REQUIRE(countByField(accesses, "merged") == 3); // 兩筆 get + 一筆 set

    auto diagnostics = checkConfigDbTypeMismatch(accesses);
    INFO("message = " << (diagnostics.empty() ? std::string("<none>") : diagnostics[0].message));
    REQUIRE(diagnostics.size() == 1);

    // 2026-09-12 之前這裡斷言的是「訊息裡 `p::agent_c::T` 只出現一次」——
    // 兩個特化印出的名稱**完全相同**，守的是名稱去重那一段。那個相同是
    // slang 的 TypePrinter 對型別參數印別名本身造成的，也正是使用者看不懂
    // 訊息的原因；呈現層現在會把型別參數解成它實際被指定成什麼
    // （`typeName`，見 TypeNamePrintingTests.cpp）。
    //
    // **這條測試的職責因此改變**：它守的不再是名稱去重（兩個名稱不再相同，
    // 那段在這裡失去鑑別力），而是**合併本身** —— 同一行原始碼在兩個特化下
    // 只出現一條診斷，而兩個特化的型別都看得見。名稱去重改由
    // TypeNamePrintingTests.cpp 的 set 側清單與截斷那幾條守。
    const std::string& message = diagnostics[0].message;
    CHECK(message.find("cfg_x") != std::string::npos);
    CHECK(message.find("cfg_y") != std::string::npos);
    CHECK(message.find("p::agent_c::T") == std::string::npos);
}

TEST_CASE("鏈式死掉的參數化 class：走訪 uninstantiatedSpecMap 後，內層的真實型別收得到",
          "[config_db][collector][param_class]") {
    // R1（期望行為，接手規格 2026-09-17）。
    //
    // 內層 class 明明被寫死成 inner_c#(bit)，那個 bit 是真的。修之前我們拿到的
    // 是湊出來的 int（見下面機制說明），修之後應該收到真正的 bit，而且**不該**
    // 再收到湊出來的 int 那一筆（D2：真的漏掉的特化存在時，事後丟掉我們自己
    // 強迫走訪那次的結果）。
    //
    // 機制（2026-09-12 冷讀提出，2026-09-13 決策 27 之後複驗）：
    // 強迫特化的 isUninstantiated = true（ClassSymbols.cpp:1066），而
    // Scope::isUninstantiated() 會沿 parent scope 往上走
    // （third_party/slang/source/ast/Scope.cpp:150-174），於是 outer_c 被強迫
    // 特化之後，它 body 裡那個明確的 inner_c#(bit) 解析時
    // context.scope->isUninstantiated() 也是 true，該特化被導進
    // **uninstantiatedSpecMap** 而不是 specMap（ClassSymbols.cpp:1112-1127）。
    // numSpecializations() 只數 specMap（ClassSymbols.h:263），所以 inner_c
    // 對我們（修之前）仍然是「0 特化」，我們再強迫它一次，拿到湊出來的 int。
    //
    // 接手規格要求：階段 1 額外走訪 uninstantiatedSpecMap 裡「不是我們造的」
    // 條目，就能撿到這筆真的 inner_c#(bit)；階段 2 的強迫條件也要因此收緊，
    // 不再對 inner_c 重複強迫。兩個旗標依 D1 一律為 true。
    //
    // ⚠ 這個 class 的參數叫 **U**，不是 T。backlog 記鏡像形狀的那條用的是
    // `h_c #(type T = bit)`（探針 fixture，從未進過 commit；參數名與預設值
    // 由 backlog 與 2026-09-13 日誌的探針量測重建），兩邊參數名不同，不要混著讀。
    //
    // ⚠ **fixture 刻意讓內層的真實參數（bit）與預設值（int）不同。** 原本兩者
    // 都是 int，那樣無論收到的是真型別還是湊出來的都印 int，這條測試分不出來
    // —— 2026-09-13 改 fixture 時實測確認（修之前）拿到的是 int。
    constexpr std::string_view classes = R"sv(
        package p;
          import uvm_pkg::*;
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "chained", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
        endpackage
    )sv";

    SECTION("outer 從未被具現：收得到一筆真正的 bit，湊出來的 int 那一筆不見了") {
        auto compilation = compileWithStub(std::string(classes));
        auto accesses = collectConfigDbAccesses(*compilation);
        REQUIRE(countByField(accesses, "chained") == 1);
        for (const auto& a : accesses)
            if (a.fieldName && *a.fieldName == "chained") {
                INFO("U = " << a.valueType->getCanonicalType().toString());
                CHECK(a.valueType->getCanonicalType().toString() == "bit");
                CHECK(a.fromForcedSpecialization);
                CHECK(a.fromDefaultParameters);
            }
    }

    SECTION("對照組：outer 被真的具現，內層就收得到") {
        // 少了這個對照，上面那條在「整個 fixture 根本沒被走到」的情況下也
        // 成立，等於沒有鑑別力。
        //
        // ⚠ **它同時是收斂迴圈「兩階段」的唯一守衛。** 把階段 1（先走既有的
        // 真實特化）拿掉，outer_c 的真實特化還沒被走訪時 inner_c 就被誤判為
        // 零特化而強迫，幽靈那一筆與真實那一筆會並存，這裡的 `== 1` 變成
        // `== 2`。2026-09-13 以 mutation 實測確認（階段 1 在 round 0 不跑）。
        auto compilation = compileWithStub(std::string(classes) + R"sv(
            module tb;
              import p::*;
              outer_c#(int) o;
            endmodule
        )sv");

        auto accesses = collectConfigDbAccesses(*compilation);
        REQUIRE(countByField(accesses, "chained") == 1);
        for (const auto& a : accesses)
            if (a.fieldName && *a.fieldName == "chained")
                CHECK_FALSE(a.fromForcedSpecialization);
    }
}

TEST_CASE("鏡像形狀：外層的呼叫寫在內層 class，死掉的外層具體特化才是真型別",
          "[config_db][collector][param_class]") {
    // R2（接手規格）。與 R1 互為鏡像：R1 是「內層被外層引用」，這條是「外層
    // 死掉的 class 直接持有一個具體特化的內層成員，呼叫寫在內層 body 裡」。
    //
    // g_c 從未被具現（死）。它的 body 裡有 `h_c#(int) h;` —— 具體 #()，這是
    // 真的會落進 uninstantiatedSpecMap 的特化（h_c 對我們而言 0 個真實特化，
    // g_c 被強迫之後這個 int 特化的 scope 一樣是 isUninstantiated）。
    // h_c 自己的預設值是 bit，若沒有接手規格的修法，我們會用 h_c 的預設值
    // 強迫出一個 T = bit 的特化，那個 bit 是湊的，不是原始碼寫的。
    //
    // 期望：收到一筆 T = int（uninstantiatedSpecMap 裡那個真的），沒有 T = bit
    // 那一筆（D2：丟掉我們自己強迫的結果）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class h_c #(type T = bit);
            function void body();
              T v;
              uvm_config_db#(T)::set(null, "*", "mirrored", v);
            endfunction
          endclass
          class g_c #(type S = int);
            function void f();
              h_c#(int) inst;
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(accesses, "mirrored") == 1);
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "mirrored") {
            INFO("T = " << a.valueType->getCanonicalType().toString());
            CHECK(a.valueType->getCanonicalType().toString() == "int");
            CHECK(a.fromForcedSpecialization);
            CHECK(a.fromDefaultParameters);
        }
}

TEST_CASE("鏈式死掉的參數化 class：內外層宣告順序對調，結果必須相同",
          "[config_db][collector][param_class]") {
    // R3。R1 的 fixture 把 inner_c 寫在 outer_c 前面；這條把宣告順序對調
    // （outer_c 先、inner_c 後），期望結果與 R1 相同：收到真正的 bit 一筆，
    // 沒有湊出來的 int 那一筆。
    //
    // D2 指出的順序依賴：inner_c 宣告在 outer_c **前面**時，同一輪階段 2 會
    // 先強迫 inner_c（用它自己的預設值），之後才走到 outer_c 造出真正的
    // inner_c#(bit)——這正是 R1 驗的那一輪。把宣告順序對調，是為了確認接手
    // 規格「收斂後獨立一步丟棄」的做法對兩種宣告順序都成立，不是只覆蓋了
    // R1 那個順序。只驗「兩種順序結果相同」不夠：兩邊都收到 int 的話也會
    // 「相同」，所以這條與 R1 一樣直接釘住 bit。
    //
    // ⚠ outer_c 引用寫在後面的 inner_c，必須先 `typedef class inner_c;`。少了它
    // slang 報 UsedBeforeDeclared（Lookup.cpp），`inner_c#(bit)` 解不出 bit，
    // 連真的具現 outer_c 都一樣 —— 測試會因為 fixture 不合法而紅，與收集邏輯無關
    // （2026-09-17 實測；加上之後修前紅在 "int" == "bit"，修後綠）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          typedef class inner_c;
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "chained_reordered", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(accesses, "chained_reordered") == 1);
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "chained_reordered") {
            INFO("U = " << a.valueType->getCanonicalType().toString());
            CHECK(a.valueType->getCanonicalType().toString() == "bit");
            CHECK(a.fromForcedSpecialization);
            CHECK(a.fromDefaultParameters);
        }
}

TEST_CASE("型別參數依賴外層預設值的漏掉特化：照樣收，但帶 default 旗標",
          "[config_db][collector][param_class]") {
    // R4。死掉的 outer_c 的型別參數 T 本身取自預設值 int，body 裡把 T 原封
    // 傳給 inner_c（`inner_c#(T)`）。outer_c 被強迫之後，這個 `inner_c#(T)`
    // 在 uninstantiatedSpecMap 裡實際落地成 inner_c#(int) —— 對 inner_c 而言
    // 這是一筆「不是我們造的」條目（inner_c 自己的預設值是 bit，我們若強迫
    // inner_c 只會用 bit，不會撞到 int），理應被接手規格的階段 1 撿起來。
    //
    // 兩邊預設值刻意不同（outer T 預設 int、inner U 預設 bit）：相同的話
    // inner_c#(int) 會跟我們自己造的預設特化 key 相撞（D3 的辨識方式讓兩者
    // 拿到同一個 slang 指標），測不到「漏掉的特化」這條路，只會測到冪等。
    //
    // 期望：收到一筆 U = int，fromDefaultParameters 為 true——這一筆的 int
    // 追根究底是 outer_c 的 T 取了預設值才湊出來的，依 D1「一律 true」的
    // 粗判規則標記。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class inner_c #(type U = bit);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "chained_default", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
              inner_c#(T) x;
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(accesses, "chained_default") == 1);
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "chained_default") {
            INFO("U = " << a.valueType->getCanonicalType().toString());
            CHECK(a.valueType->getCanonicalType().toString() == "int");
            CHECK(a.fromForcedSpecialization);
            CHECK(a.fromDefaultParameters);
        }
}

TEST_CASE("有真實特化的 class，漏掉的死特化也要收——這是語料 dv_base_agent 的形狀",
          "[config_db][collector][param_class]") {
    // R5。base_c 有一個真實特化 base_c#(real)（由 module 具現觸發），所以
    // base_c 對我們而言**不是**零特化 class，不會被階段 2 強迫。但另有一個
    // 死掉的 wrap_c，它的 body 裡寫死 `base_c#(bit)` ——這是第二個、我們從沒
    // 走過的特化，落在 uninstantiatedSpecMap 裡，之前的收斂迴圈只走
    // specializations()，一筆都碰不到。
    //
    // 這正是 backlog 原本描述漏掉的那一種：漏掉的特化不限於「零特化 class 被
    // 強迫」，函式庫／使用者來源的 class 只要有任何一個特化沒被走過，都可能
    // 漏收（語料上的例子是 dv_base_agent，15 個真實特化，16 個漏掉）。
    //
    // 期望：real 與 bit 兩筆都收到。real 那筆是真實具現，兩個旗標為 false；
    // bit 那筆是漏掉的死特化，依 D1 一律標記為 true。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class base_c #(type C = int);
            function void f();
              C v;
              uvm_config_db#(C)::set(null, "*", "leaked", v);
            endfunction
          endclass

          class wrap_c #(type W = int);
            function void g();
              base_c#(bit) b;
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          base_c#(real) r;
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(accesses, "leaked") == 2);

    const ConfigDbAccess* realAccess = nullptr;
    const ConfigDbAccess* bitAccess = nullptr;
    for (const auto& a : accesses) {
        if (!a.fieldName || *a.fieldName != "leaked")
            continue;
        if (a.valueType->getCanonicalType().toString() == "real")
            realAccess = &a;
        else if (a.valueType->getCanonicalType().toString() == "bit")
            bitAccess = &a;
    }

    REQUIRE(realAccess != nullptr);
    CHECK_FALSE(realAccess->fromForcedSpecialization);
    CHECK_FALSE(realAccess->fromDefaultParameters);

    REQUIRE(bitAccess != nullptr);
    CHECK(bitAccess->fromForcedSpecialization);
    CHECK(bitAccess->fromDefaultParameters);
}

// ---------------------------------------------------------------------------
// 接手規格（uninstantiatedSpecMap）：實作前後都應為綠
// ---------------------------------------------------------------------------

TEST_CASE("CFGDB-001：uninstantiatedSpecMap 撿回的 set 不得指控無關的真實 get",
          "[config_db][collector][param_class]") {
    // G2。走訪 uninstantiatedSpecMap 撿到的特化依 D1 一律帶
    // fromForcedSpecialization，沿用既有的不對稱處理（只能解釋不能指控，見
    // ConfigDbTypeMismatch.cpp）。這條釘住：即使撿到的型別與某個無關的真實
    // get 不同，也不能因此報 CFGDB-001。
    //
    // inner_g 對我們而言 0 個真實特化；dead_outer_g 從未被具現，body 裡的
    // `inner_g#(bit)` 落進 uninstantiatedSpecMap。修之前，這一筆被我們自己
    // 用預設值（int）強迫出來，int 恰好等於 real_user_g 的 get 型別，兩者
    // 相符、不會有診斷——這條在修之前也應該是綠的，但綠的原因不同（相符而非
    // 不對稱處理）。mutation 見規格：把撿回的走訪標記成
    // `inForcedSpecialization = false`，應該變紅。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;

          class inner_g #(type U = int);
            function void f();
              U v;
              uvm_config_db#(U)::set(null, "*", "g2_key", v);
            endfunction
          endclass

          class dead_outer_g #(type T = int);
            function void f();
              inner_g#(bit) x;
            endfunction
          endclass

          class real_user_g;
            function void g();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "g2_key", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto diagnostics = checkConfigDbTypeMismatch(accesses);

    CHECK(diagnostics.empty());
}

TEST_CASE("uninstantiatedSpecMap 走訪：同一個 Compilation 收集兩次結果必須相同",
          "[config_db][collector][param_class]") {
    // G3（D3）。辨識「我們造的那個」不能依賴本次呼叫的記憶（呼叫端局部的
    // forcedSpecs），因為第二次收集時 forcedSpecs 是空的，若走訪判準只看
    // 這份記憶，第一次強迫造出的預設特化在第二次會被誤判成「使用者遺留的
    // 真實特化」而重新收進來，兩次結果就會不同。
    //
    // 用 R1 的鏈式 fixture：outer_c 從未被具現，走訪 uninstantiatedSpecMap
    // 時會撞見我們自己造出來的 inner_c 預設特化，也會撞見 outer_c 造成的
    // 真實 inner_c#(bit)，兩者同時在同一個 map 裡，正是 D3 要分辨的情境。
    //
    // 修之前也應該是綠的（目前的機制沒有這個風險），鑑別力要靠 mutation
    // 證明：把 D3 的辨識改成只看本次的 forcedSpecs，這條應該變紅。
    constexpr std::string_view classes = R"sv(
        package p;
          import uvm_pkg::*;
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "g3_chained", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
        endpackage
    )sv";

    auto compilation = compileWithStub(std::string(classes));

    auto first = collectConfigDbAccesses(*compilation);
    auto second = collectConfigDbAccesses(*compilation);

    REQUIRE(countByField(first, "g3_chained") == 1);
    REQUIRE(countByField(second, "g3_chained") == 1);

    auto describe = [](const std::vector<ConfigDbAccess>& v) {
        std::string type;
        bool forced = false;
        bool isDefault = false;
        for (const auto& a : v)
            if (a.fieldName && *a.fieldName == "g3_chained") {
                type = a.valueType->getCanonicalType().toString();
                forced = a.fromForcedSpecialization;
                isDefault = a.fromDefaultParameters;
            }
        return std::make_tuple(type, forced, isDefault);
    };

    CHECK(describe(first) == describe(second));
}

TEST_CASE("D2 丟棄強迫走訪的結果時，不依賴類別參數的呼叫不得整筆消失",
          "[config_db][collector][param_class]") {
    // G4。D2 的丟棄步驟有個陷阱：`seen` 去重鍵含位置、op、型別、field/inst
    // 字串（AccessKey），不含「這筆是從哪次走訪來的」。
    //
    // R1 的鏈式形狀（inner_c 宣告在 outer_c 前面，U 預設 int，outer 寫
    // inner_c#(bit)）裡，inner_c 的 body 除了依賴 U 的那筆（"chained"），再加
    // 一筆完全不依賴 U 的呼叫：`uvm_config_db#(int)::set(..., "fixed", ...)`。
    //
    // 這筆呼叫在強迫走訪（U 湊成 int）與真實走訪（U 是 bit）兩邊產生的型別
    // 都是字面 int，位置也相同（同一段語法），鍵因此完全相同。真實那次走訪
    // 在收斂過程中比強迫的晚，於是被 `seen` 擋下、沒有新增任何東西——如果
    // D2 的丟棄步驟只是把強迫走訪那次的鍵從 results 裡刪掉，而不重新走一次
    // 真實的特化，"fixed" 就會整筆消失。
    //
    // 期望：修之前應為綠，"fixed" 恰好 1 筆——尚未走訪 uninstantiatedSpecMap，
    // 強迫走訪的那一筆（湊出來的 int）就是唯一的一筆，不會被丟棄。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "chained", v);
              int f;
              uvm_config_db#(int)::set(null, "*", "fixed", f);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "fixed") == 1);
}

TEST_CASE("三層鏈：錯誤強迫的污染不得沿鏈傳到更深一層",
          "[config_db][collector][param_class]") {
    // G5（2026-09-17 冷讀提出）。守的是階段 2 強迫條件裡的
    // `snapshotUninstantiatedLeaks(...).notOwn.empty()`。拿掉它，R1–R5、G2–G4
    // 全綠（M3），因為丟棄步驟照樣丟掉 inner_c 被強迫那次的結果。
    //
    // 丟不到的是更深一層：inner_c 若被錯誤強迫（U = 湊出來的 int），它的 body
    // 會把 deep_c#(int) 造進 deep_c 的 uninstantiatedSpecMap。對 deep_c 而言那
    // 不是我們造的，會被當成真實的漏掉特化收進來，丟棄步驟只丟 inner_c 自己的鍵。
    //
    // 順序是 R3 的（outer_c 先宣告）：outer_c 在同一輪先造出真的 inner_c#(bit)，
    // 條件才有機會擋下 inner_c 的強迫。deep_c 的預設值刻意與 int、bit 都不同。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class deep_c #(type V = real);
            function void d();
              V dv;
              uvm_config_db#(V)::set(null, "*", "deep_key", dv);
            endfunction
          endclass
          typedef class inner_c;
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
          class inner_c #(type U = int);
            function void g();
              deep_c#(U) d;
              U v;
              uvm_config_db#(U)::set(null, "*", "g5_inner", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    std::string deepTypes;
    int deepCount = 0;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "deep_key") {
            deepTypes += a.valueType->getCanonicalType().toString() + " ";
            ++deepCount;
        }
    INFO("deep_key types: " << deepTypes);
    CHECK(deepCount == 1);
    CHECK(deepTypes == "bit ");
    REQUIRE(countByField(accesses, "g5_inner") == 1);
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "g5_inner")
            CHECK(a.valueType->getCanonicalType().toString() == "bit");
}

TEST_CASE("已知限制：宣告順序相反時，錯誤強迫的污染會傳到更深一層",
          "[config_db][collector][param_class]") {
    // **這條斷言的是限制，不是期望行為。** 使用者 2026-09-17 決定記成已知限制、
    // 里程碑三不修，見 docs/backlog.md。修好時這條會紅，改成期望行為（deep_key
    // 只有 bit 一筆）並改名。
    //
    // fixture 與「三層鏈：錯誤強迫的污染不得沿鏈傳到更深一層」相同，只差宣告順序：
    // inner_c 寫在 outer_c 前面。round 0 階段 2 先走到 inner_c，那時真的
    // inner_c#(bit) 還不存在，階段 2 的條件擋不下強迫。強迫走訪（U = 湊出來的 int）
    // 把 deep_c#(int) 造進 deep_c 的 uninstantiatedSpecMap。收斂後的丟棄步驟只丟
    // inner_c 自己的結果；deep_c#(int) 對 deep_c 而言不是我們造的，當成真實的漏掉
    // 特化留下來。
    //
    // 為什麼可以接受：那一筆帶 fromForcedSpecialization，get 整筆略過、set 只能
    // 解釋不能指控（ConfigDbTypeMismatch.cpp），最壞後果是漏報，與決策 24 一致。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class deep_c #(type V = real);
            function void d();
              V dv;
              uvm_config_db#(V)::set(null, "*", "deep_key", dv);
            endfunction
          endclass
          class inner_c #(type U = int);
            function void g();
              deep_c#(U) d;
              U v;
              uvm_config_db#(U)::set(null, "*", "g5_inner", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
              inner_c#(bit) x;
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    std::vector<std::string> deepTypes;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "deep_key") {
            deepTypes.push_back(a.valueType->getCanonicalType().toString());
            CHECK(a.fromForcedSpecialization);
        }
    std::sort(deepTypes.begin(), deepTypes.end());
    CHECK(deepTypes == std::vector<std::string>{"bit", "int"});

    // 同一個 fixture 裡，inner_c 自己那一層是對的：丟棄步驟有處理到。
    REQUIRE(countByField(accesses, "g5_inner") == 1);
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "g5_inner")
            CHECK(a.valueType->getCanonicalType().toString() == "bit");
}

TEST_CASE("有真實特化時就不強迫，呼叫不被標記為強迫特化",
          "[config_db][collector][param_class]") {
    // 判準只有一個：numSpecializations() 是不是 0。只要有任何人具現過這個
    // 參數化 class（哪怕只指定其中一個參數、其餘留預設），我們就不強迫，
    // 走的是 slang 自己建立的真實特化，那些參數留在預設值也是**真的**會執行
    // 到的值。
    //
    // 這條原本守的是舊的 isDefaultSpecialization 短路邏輯（「任一參數被指定就
    // 算可信」）。那個函式已經沒有了，但情境本身仍然是判準的正對照 ——
    // 混合參數是最容易在重構時被判錯的形狀。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_m; endclass

          class mixed_c #(type T = int, int W = 8);
            function void f();
              T v;
              void'(uvm_config_db#(T)::get(null, "", "k_mixed", v));
            endfunction
          endclass

          class setter;
            function void g();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_mixed", v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          mixed_c#(cfg_m) forced;   // 只指定 T，W 留預設
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 有真實特化 ⇒ 不標記 ⇒ get 照常參與比對 ⇒ cfg_m vs int 衝突。
    bool sawTrusted = false;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "k_mixed" && a.op == ConfigDbOp::Get &&
            !a.fromForcedSpecialization)
            sawTrusted = true;
    CHECK(sawTrusted);
}

// ---------------------------------------------------------------------------
// 順序與記憶體位址無關：specMap／uninstantiatedSpecMap 的雜湊鍵用指標位址，
// 走訪順序因此不固定，收集器在走訪前把快照排成固定順序。
// ---------------------------------------------------------------------------

namespace {

// 宣告順序刻意與字典序不同。
constexpr const char* kOrderClassNames[] = {"c_h", "c_a", "c_f", "c_j", "c_c",
                                            "c_g", "c_b", "c_i", "c_e", "c_d"};

std::string orderClassDecls() {
    std::string s;
    for (const char* n : kOrderClassNames)
        s += std::string("class ") + n + "; endclass\n";
    return s;
}

std::vector<std::string> typeNamesOf(const std::vector<ConfigDbAccess>& accesses,
                                     std::string_view field) {
    std::vector<std::string> names;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == field)
            names.push_back(std::string(a.valueType->getCanonicalType().toString()));
    return names;
}

} // namespace

TEST_CASE("特化多於八個時，同一行的 access 順序依型別名稱排序",
          "[config_db][collector][param_class][order]") {
    std::string src = "package p;\n  import uvm_pkg::*;\n" + orderClassDecls() + R"sv(
          class gen #(type T = int);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "ord_spec", v);
            endfunction
          endclass
        endpackage
        module tb;
          import p::*;
    )sv";
    int i = 0;
    for (const char* n : kOrderClassNames)
        src += std::string("  gen#(") + n + ") g" + std::to_string(i++) + ";\n";
    src += "endmodule\n";

    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_spec");
    REQUIRE(names.size() == 10);
    CHECK(std::is_sorted(names.begin(), names.end()));
}

TEST_CASE("uninstantiatedSpecMap 走訪：特化多於八個時，順序與位址無關",
          "[config_db][collector][param_class][order]") {
    std::string src = "package p;\n  import uvm_pkg::*;\n" + orderClassDecls() + R"sv(
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::set(null, "*", "ord_uninst", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
    )sv";
    int i = 0;
    for (const char* n : kOrderClassNames)
        src += std::string("  inner_c#(") + n + ") x" + std::to_string(i++) + ";\n";
    src += "endfunction\nendclass\nendpackage\n";

    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_uninst");
    REQUIRE(names.size() == 10);
    CHECK(std::is_sorted(names.begin(), names.end()));
}

TEST_CASE("同一份原始碼編譯兩次，access 序列逐筆相同",
          "[config_db][collector][param_class][order]") {
    std::string src = "package p;\n  import uvm_pkg::*;\n" + orderClassDecls() + R"sv(
          class gen #(type T = int);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "ord_twice", v);
            endfunction
          endclass
          class inner_c #(type U = int);
            function void g();
              U v;
              uvm_config_db#(U)::get(null, "*", "ord_twice_u", v);
            endfunction
          endclass
          class outer_c #(type T = int);
            function void f();
    )sv";
    int i = 0;
    for (const char* n : kOrderClassNames)
        src += std::string("  inner_c#(") + n + ") x" + std::to_string(i++) + ";\n";
    src += "endfunction\nendclass\nendpackage\nmodule tb;\n  import p::*;\n";
    for (const char* n : kOrderClassNames)
        src += std::string("  gen#(") + n + ") g" + std::to_string(i++) + ";\n";
    src += "endmodule\n";

    // 位置用行、欄比（buffer id 在兩個獨立的 SourceManager 之間不可比）。
    auto describe = [](const slang::ast::Compilation& c,
                       const std::vector<ConfigDbAccess>& v) {
        std::vector<std::tuple<int, std::string, std::string, size_t, size_t>> out;
        const auto* sm = c.getSourceManager();
        for (const auto& a : v)
            out.emplace_back(static_cast<int>(a.op), a.fieldName.value_or(""),
                             std::string(a.valueType->getCanonicalType().toString()),
                             sm->getLineNumber(a.location), sm->getColumnNumber(a.location));
        return out;
    };

    auto c1 = compileWithStub(src);
    auto first = describe(*c1, collectConfigDbAccesses(*c1));
    auto c2 = compileWithStub(src);
    auto second = describe(*c2, collectConfigDbAccesses(*c2));
    REQUIRE(first.size() >= 20);
    CHECK(first == second);
}

// ---------------------------------------------------------------------------
// 順序：特化只差值參數（型別名稱與宣告位置都相同）時也要有固定順序。
// ---------------------------------------------------------------------------

namespace {

// 宣告順序刻意不遞增。
constexpr int kOrderValueParams[] = {5,  22, 9,  0,  17, 1,  8,  13, 3,  20, 11, 6,
                                     23, 2,  15, 19, 4,  10, 21, 7,  14, 18, 12, 16};

} // namespace

TEST_CASE("特化只差值參數時，同一行的 access 順序依型別名稱排序",
          "[config_db][collector][param_class][order]") {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class inner #(int N = 0); endclass
          class outer #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "ord_val", v);
            endfunction
          endclass
        endpackage
        module tb;
          import p::*;
    )sv";
    int i = 0;
    for (int n : kOrderValueParams)
        src += "  outer#(inner#(" + std::to_string(n) + ")) o" + std::to_string(i++) + ";\n";
    src += "endmodule\n";

    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_val");
    REQUIRE(names.size() == 24);
    CHECK(std::is_sorted(names.begin(), names.end()));
}

TEST_CASE("uninstantiatedSpecMap 走訪：特化只差值參數時，順序與位址無關",
          "[config_db][collector][param_class][order]") {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class inner #(int N = 0); endclass
          class mid #(type T = int);
            function void g();
              T v;
              uvm_config_db#(T)::set(null, "*", "ord_val_uninst", v);
            endfunction
          endclass
          class outer_c #(type U = int);
            function void f();
    )sv";
    int i = 0;
    for (int n : kOrderValueParams)
        src += "  mid#(inner#(" + std::to_string(n) + ")) x" + std::to_string(i++) + ";\n";
    src += "endfunction\nendclass\nendpackage\n";

    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_val_uninst");
    REQUIRE(names.size() == 24);
    CHECK(std::is_sorted(names.begin(), names.end()));
}

TEST_CASE("特化只差值參數（含經 typedef）：兩次編譯序列相同且等於固定順序",
          "[config_db][collector][param_class][order]") {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class inner #(int N = 0); endclass
          typedef inner#(7) seven_t;
          class outer #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::get(null, "*", "ord_tdef", v);
            endfunction
          endclass
        endpackage
        module tb;
          import p::*;
          outer#(inner#(4)) a0;
          outer#(seven_t) a1;
          outer#(inner#(1)) a2;
          outer#(inner#(9)) a3;
          outer#(inner#(2)) a4;
          outer#(inner#(6)) a5;
          outer#(inner#(0)) a6;
          outer#(inner#(8)) a7;
        endmodule
    )sv";

    auto c1 = compileWithStub(src);
    auto first = typeNamesOf(collectConfigDbAccesses(*c1), "ord_tdef");
    auto c2 = compileWithStub(src);
    auto second = typeNamesOf(collectConfigDbAccesses(*c2), "ord_tdef");
    REQUIRE(first.size() == 8);
    CHECK(first == second);
    // 主鍵是特化自己印出的名稱（含所有值參數），經 typedef 的 seven_t 印成
    // `outer#(seven_t)`，字典序在 `outer#(inner#(9))` 之後。
    CHECK(first == std::vector<std::string>{"inner#(0)", "inner#(1)", "inner#(2)",
                                            "inner#(4)", "inner#(6)", "inner#(8)",
                                            "inner#(9)", "inner#(7)"});
}

// ---------------------------------------------------------------------------
// 順序：特化的引數是中間一層 class 的型別參數別名時，TypePrinter 印別名名字，
// 所以 `base#(mid::T)` 的名稱對所有 N 都相同；排序要靠結構名稱分開。
// 一定要經過中間一層泛型 class 把型別參數轉傳下去才會重現。
// ---------------------------------------------------------------------------

namespace {

std::string aliasOrderSource(const char* field, bool uninstantiated) {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class cfg #(int N = 0); endclass
          class base #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::get(null, "*", "FIELD", v);
            endfunction
          endclass
          class mid #(type T) extends base#(T); endclass
    )sv";
    src.replace(src.find("FIELD"), 5, field);
    int i = 0;
    if (uninstantiated) {
        src += "class outer_c #(type U = int);\nfunction void g();\n";
        for (int n : kOrderValueParams)
            src += "  mid#(cfg#(" + std::to_string(n) + ")) x" + std::to_string(i++) + ";\n";
        src += "endfunction\nendclass\nendpackage\n";
    } else {
        src += "endpackage\nmodule tb;\n  import p::*;\n";
        for (int n : kOrderValueParams)
            src += "  mid#(cfg#(" + std::to_string(n) + ")) m" + std::to_string(i++) + ";\n";
        src += "endmodule\n";
    }
    return src;
}

} // namespace

TEST_CASE("特化引數經中間 class 轉傳（別名）：同一行的 access 順序依結構名稱排序",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(aliasOrderSource("ord_alias", false));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_alias");
    REQUIRE(names.size() == 24);
    // 順序來源：結構名稱 `base#(cfg#(N))` 的字典序，也就是 cfg#(N) 的字典序。
    CHECK(std::is_sorted(names.begin(), names.end()));
}

TEST_CASE("特化引數經中間 class 轉傳（別名）：同一份原始碼編譯兩次，序列相同",
          "[config_db][collector][param_class][order]") {
    auto src = aliasOrderSource("ord_alias_twice", false);
    auto describe = [](const slang::ast::Compilation& c,
                       const std::vector<ConfigDbAccess>& v) {
        std::vector<std::tuple<int, std::string, std::string, size_t, size_t>> out;
        const auto* sm = c.getSourceManager();
        for (const auto& a : v)
            out.emplace_back(static_cast<int>(a.op), a.fieldName.value_or(""),
                             std::string(a.valueType->getCanonicalType().toString()),
                             sm->getLineNumber(a.location), sm->getColumnNumber(a.location));
        return out;
    };
    auto c1 = compileWithStub(src);
    auto first = describe(*c1, collectConfigDbAccesses(*c1));
    auto c2 = compileWithStub(src);
    auto second = describe(*c2, collectConfigDbAccesses(*c2));
    REQUIRE(first.size() >= 24);
    CHECK(first == second);
}

TEST_CASE("uninstantiatedSpecMap 走訪：特化引數經中間 class 轉傳（別名）時順序固定",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(aliasOrderSource("ord_alias_uninst", true));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto names = typeNamesOf(accesses, "ord_alias_uninst");
    REQUIRE(names.size() == 24);
    CHECK(std::is_sorted(names.begin(), names.end()));
}

// ---------------------------------------------------------------------------
// 順序：鍵 3（宣告位置）與結構名稱遞迴進 wrapper。
// ---------------------------------------------------------------------------

namespace {

// package 的宣告順序刻意不是字典序；使用順序又與宣告順序不同。
constexpr const char* kWidgetPkgDeclOrder[] = {"pk_e", "pk_b", "pk_h", "pk_a",
                                               "pk_f", "pk_c", "pk_g", "pk_d"};
constexpr const char* kWidgetPkgUseOrder[] = {"pk_c", "pk_h", "pk_a", "pk_e",
                                              "pk_d", "pk_b", "pk_g", "pk_f"};

std::string widgetPackages() {
    std::string s;
    for (const char* n : kWidgetPkgDeclOrder)
        s += std::string("package ") + n + "; class widget; endclass endpackage\n";
    return s;
}

// 每筆 access 的 value type（widget）宣告位置 offset。
std::vector<size_t> valueTypeOffsets(const std::vector<ConfigDbAccess>& accesses,
                                     std::string_view field) {
    std::vector<size_t> offs;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == field)
            offs.push_back(a.valueType->getCanonicalType().location.offset());
    return offs;
}

// 沿 型別參數 -> 目標型別 往下找到第一個帶值參數的 class，回傳該值參數的字串。
std::string firstValueParamOf(const slang::ast::Type& type) {
    using namespace slang::ast;
    const Type& canon = type.getCanonicalType();
    if (!canon.isClass())
        return {};
    for (const Symbol* p : canon.as<ClassType>().genericParameters) {
        if (!p)
            continue;
        if (p->kind == SymbolKind::Parameter)
            return p->as<ParameterSymbol>().getValue().toString();
        if (p->kind == SymbolKind::TypeParameter) {
            auto r = firstValueParamOf(p->as<TypeParameterSymbol>().targetType.getType());
            if (!r.empty())
                return r;
        }
    }
    return {};
}

std::vector<std::string> valueParamsOf(const std::vector<ConfigDbAccess>& accesses,
                                       std::string_view field) {
    std::vector<std::string> out;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == field) {
            // 沒有值參數的不在順序比較範圍，這裡濾掉。已知會出現的是經
            // uninstantiatedSpecMap 走訪收進來、引數含 error type 的
            // `base#(wrap#(<error>))`（哪一步造出它：docs/log/2026-11-17.md 第 2.1 節）。uninstantiated 那條測試
            // 另外用筆數釘住它；非 uninstantiated 那條沒有東西防多出來的筆。
            auto v = firstValueParamOf(*a.valueType);
            if (!v.empty())
                out.push_back(std::move(v));
        }
    return out;
}

constexpr int kWrapperValues[] = {5, 22, 9, 0, 17, 1, 8, 13};

std::string wrapperSource(const char* field, bool uninstantiated) {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class cfg #(int N = 0); endclass
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::get(null, "*", "FIELD", v);
            endfunction
          endclass
          class mid #(type T) extends base#(wrap#(T)); endclass
    )sv";
    src.replace(src.find("FIELD"), 5, field);
    int i = 0;
    if (uninstantiated) {
        src += "class outer_c #(type U = int);\nfunction void g();\n";
        for (int n : kWrapperValues)
            src += "  mid#(cfg#(" + std::to_string(n) + ")) x" + std::to_string(i++) + ";\n";
        src += "endfunction\nendclass\nendpackage\n";
    } else {
        src += "endpackage\nmodule tb;\n  import p::*;\n";
        for (int n : kWrapperValues)
            src += "  mid#(cfg#(" + std::to_string(n) + ")) m" + std::to_string(i++) + ";\n";
        src += "endmodule\n";
    }
    return src;
}

std::string widgetSource(const char* field, bool uninstantiated) {
    std::string src = widgetPackages() + R"sv(
        package q;
          import uvm_pkg::*;
          class Box #(type T = int);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "*", "FIELD", v);
            endfunction
          endclass
    )sv";
    src.replace(src.find("FIELD"), 5, field);
    int i = 0;
    if (uninstantiated) {
        src += "class outer_c #(type U = int);\nfunction void g();\n";
        for (const char* n : kWidgetPkgUseOrder)
            src += std::string("  Box#(") + n + "::widget) x" + std::to_string(i++) + ";\n";
        src += "endfunction\nendclass\nendpackage\n";
    } else {
        src += "endpackage\nmodule tb;\n  import q::*;\n";
        for (const char* n : kWidgetPkgUseOrder)
            src += std::string("  Box#(") + n + "::widget) b" + std::to_string(i++) + ";\n";
        src += "endmodule\n";
    }
    return src;
}

} // namespace

TEST_CASE("不同 package 的同名 class：同一行的 access 順序依宣告位置排序",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(widgetSource("ord_widget", false));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto offs = valueTypeOffsets(accesses, "ord_widget");
    REQUIRE(offs.size() == 8);
    // 嚴格遞增：8 個 offset 全相同時 is_sorted 也會成立。
    CHECK(std::adjacent_find(offs.begin(), offs.end(),
                             [](size_t a, size_t b) { return a >= b; }) == offs.end());
}

TEST_CASE("uninstantiatedSpecMap 走訪：不同 package 的同名 class 順序依宣告位置",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(widgetSource("ord_widget_uninst", true));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto offs = valueTypeOffsets(accesses, "ord_widget_uninst");
    REQUIRE(offs.size() == 8);
    // 嚴格遞增：8 個 offset 全相同時 is_sorted 也會成立。
    CHECK(std::adjacent_find(offs.begin(), offs.end(),
                             [](size_t a, size_t b) { return a >= b; }) == offs.end());
}

TEST_CASE("結構名稱遞迴進 wrapper 內的別名：同一行的 access 順序依結構名稱排序",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(wrapperSource("ord_wrapper", false));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto vals = valueParamsOf(accesses, "ord_wrapper");
    REQUIRE(vals.size() == 8);
    // 結構名稱 `base#(wrap#(cfg#(N)))` 的字典序：N 當字串比，不是當數字比。
    CHECK(std::is_sorted(vals.begin(), vals.end()));
}

TEST_CASE("uninstantiatedSpecMap 走訪：結構名稱遞迴進 wrapper 內的別名時順序固定",
          "[config_db][collector][param_class][order]") {
    auto compilation = compileWithStub(wrapperSource("ord_wrapper_uninst", true));
    auto accesses = collectConfigDbAccesses(*compilation);
    auto vals = valueParamsOf(accesses, "ord_wrapper_uninst");
    REQUIRE(vals.size() == 8);
    CHECK(std::is_sorted(vals.begin(), vals.end()));

    // valueParamsOf 濾掉的那一筆（2026-11-15 實測）：value type 的 canonical 是
    // `wrap#(…)`，wrap 的引數是 error type，access 帶 fromForcedSpecialization。
    // 最外層是 wrap 這個 class 而不是 error type，所以過得了收集器的 isError() 守衛
    // 而被收進來。value type 和 ConfigDbAccess.h 在
    // fromForcedSpecialization 註解裡寫「沒量過」的 `wrapper#(T)` 形狀相同，但來路
    // 不同：那裡是呼叫直接寫 `uvm_config_db#(wrapper#(T))`，這裡是經 extends 把 T
    // 換成 `wrap#(<error>)`。
    // 2026-11-17 補量：哪一步造出這個特化、直寫的形狀收幾筆，都量了，見檔尾帶
    // `[wrap_error]` 的測試與 docs/log/2026-11-17.md 第 2 節。
    // 釘住它，不要讓過濾遮住它（backlog「被 error 參數污染的型別包在外層特化裡」；
    // 那一條若修掉守衛，下面的 index == 9 會紅，那是預期的）。
    // 它排在第一筆這件事有兩道互為冗餘的來源，單獨動一個測試不會紅（2026-11-15
    // mutation，docs/log/2026-11-15.md 第 13 節）：只把它的結構名稱改成排最後，綠；
    // 只把階段 1 延伸那圈反向走，綠；兩個一起改才紅。所以 extra[0] == 0 釘的是
    // 現況，單獨看不出排序鍵 2 有沒有壞。
    std::vector<size_t> extra;
    size_t index = 0;
    for (const auto& a : accesses) {
        if (!a.fieldName || *a.fieldName != "ord_wrapper_uninst")
            continue;
        if (firstValueParamOf(*a.valueType).empty())
            extra.push_back(index);
        ++index;
    }
    REQUIRE(index == 9);
    REQUIRE(extra.size() == 1);
    CHECK(extra[0] == 0);
    const ConfigDbAccess* forced = nullptr;
    for (const auto& a : accesses)
        if (a.fieldName && *a.fieldName == "ord_wrapper_uninst" &&
            firstValueParamOf(*a.valueType).empty()) {
            forced = &a;
            break;
        }
    REQUIRE(forced);
    CHECK(forced->fromForcedSpecialization);
    CHECK(forced->fromDefaultParameters);
    const auto& canon = forced->valueType->getCanonicalType();
    REQUIRE(canon.isClass());
    const auto& params = canon.as<slang::ast::ClassType>().genericParameters;
    REQUIRE(params.size() == 1);
    CHECK(params[0]->as<slang::ast::TypeParameterSymbol>().targetType.getType().isError());
}

// ===========================================================================
// 被 error 參數污染的型別包在外層特化裡（`wrap#(<error>)`）：2026-11-17 量測
// ===========================================================================
//
// 這一段是**量測結果的釘住**，不是規格。backlog「被 error 參數污染的型別包在外層
// 特化裡（`wrap#(<error>)`），會被收進模型」若修掉收集器的 isError() 守衛（只看最外層），
// 下面標註「argIsError」的斷言會紅，那是預期的，到時候改斷言、不是改守衛。
//
// 量到的機制（用暫時探針，已還原，沒進 repo）：
// - `base#(<error>)` 是**我們造的**：階段 2 對沒有特化的 generic class 呼叫
//   generic->getInvalidSpecialization()（ConfigDbCollector.cpp 的強迫特化那圈），走訪它時
//   `uvm_config_db#(wrap#(T))` 的 T 是 error，最外層是 wrap，過得了 isError() 守衛。
//   stage2-forced-INVALID。這一條的 fromDefaultParameters 是 false。
// - extends 形狀的 `base#(wrap#(<error>))` 是 **slang 造的、但由我們的強迫走訪觸發**：
//   階段 2 強迫 `mid#(<error>)`（invalid 特化，不進任何 map），走訪它時 slang 解析
//   `extends base#(wrap#(T))`（ClassSymbols.cpp handleExtends -> Lookup::findClass ->
//   getSpecializationImpl，ClassSymbols.cpp:1117-1118 的 uninstantiatedSpecMap.emplace），
//   於是 base 的 uninstantiatedSpecMap 從 0 變 1。這個條目在下一輪被「階段 1 的延伸」
//   （snapshotUninstantiatedLeaks 的 notOwn）走訪時收進來，帶 fromForcedSpecialization 與
//   fromDefaultParameters，所以兩個旗標分不出它是誰造的。
// - 型別的 toString() 印的是宣告時的參數名（`wrap#(p::base::T)`、`wrap#(p::mid::T)`），
//   **不會出現 `<error>` 字樣**；要看 genericParameters 的 targetType 才分得出是不是 error。
//   下面 "argIsError" 就是這個檢查的結果。

namespace {

/// 每筆 access 一行：value type 的 toString、canonical 的 toString、
/// wrap 的第一個型別引數是不是 error type、兩個旗標。依 results 的順序。
std::vector<std::string> describeWrapAccesses(const std::vector<ConfigDbAccess>& accesses,
                                              std::string_view field) {
    std::vector<std::string> out;
    for (const auto& a : accesses) {
        if (!a.fieldName || *a.fieldName != field)
            continue;
        const auto& canon = a.valueType->getCanonicalType();
        std::string arg = "noArg";
        if (canon.isClass()) {
            auto& ps = canon.as<slang::ast::ClassType>().genericParameters;
            if (!ps.empty() && ps[0]->kind == slang::ast::SymbolKind::TypeParameter)
                arg = ps[0]->as<slang::ast::TypeParameterSymbol>().targetType.getType().isError()
                          ? "argIsError"
                          : "argOK";
        }
        out.push_back(std::string("vt=") + std::string(a.valueType->toString()) +
                      " canon=" + std::string(canon.toString()) + " " + arg +
                      " forced=" + (a.fromForcedSpecialization ? "1" : "0") +
                      " def=" + (a.fromDefaultParameters ? "1" : "0"));
    }
    return out;
}

/// 直寫形狀：base 的 method 裡直接寫 `uvm_config_db#(wrap#(T))::OP`。
/// scenario：0 = 沒人特化；1 = 只在未實例化的 outer_c 裡被特化成 base#(cfg_t)；
/// 2 = 只有真實特化 base#(int)；3 = 2 加 1；4 = 只在 outer_c 裡被特化成 base#(U)（U 預設 int）。
std::string wrapDirectSource(const char* op, int scenario) {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_t; endclass
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              wrap#(T) v;
              uvm_config_db#(wrap#(T))::OP(null, "*", "fld", v);
            endfunction
          endclass
    )sv";
    src.replace(src.find("OP"), 2, op);
    if (scenario == 1 || scenario == 3 || scenario == 4)
        src += "class outer_c #(type U = int);\nfunction void g();\n  base#(" +
               std::string(scenario == 4 ? "U" : "cfg_t") + ") x;\nendfunction\nendclass\n";
    src += "endpackage\n";
    if (scenario == 2 || scenario == 3)
        src += "module tb;\n  import p::*;\n  base#(int) b;\nendmodule\n";
    return src;
}

/// extends 形狀（既有那條測試的最小版）：base 裡 `uvm_config_db#(T)::OP`，
/// mid extends base#(wrap#(T))，mid#(cfg_t) 只出現在未實例化的 outer_c 裡。
/// withReal：另加 module tb 裡的真實 mid#(int)。
std::string wrapExtendsSource(const char* op, bool withReal) {
    std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_t; endclass
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::OP(null, "*", "fld", v);
            endfunction
          endclass
          class mid #(type T) extends base#(wrap#(T)); endclass
          class outer_c #(type U = int);
            function void g();
              mid#(cfg_t) x;
            endfunction
          endclass
        endpackage
    )sv";
    src.replace(src.find("OP"), 2, op);
    if (withReal)
        src += "module tb;\n  import p::*;\n  mid#(int) m;\nendmodule\n";
    return src;
}

std::vector<std::string> wrapAccessesOf(std::string_view source) {
    auto compilation = compileWithStub(source);
    auto accesses = collectConfigDbAccesses(*compilation);
    return describeWrapAccesses(accesses, "fld");
}

} // namespace

TEST_CASE("直寫 uvm_config_db#(wrap#(T)) 的 get 與 set：base 在各種特化情境下各收幾筆",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 這是 2026-11-17 量到的現況，不是規格；backlog「被 error 參數污染的型別包在外層特化裡」
    // 若修掉守衛，標 argIsError 的列會消失、這裡會紅，那是預期的。
    // 列的順序也是量到的現況（真實特化在前、強迫的在後），不是承諾。
    for (const char* op : {"get", "set"}) {
        CAPTURE(op);
        SECTION(std::string("(a) 完全沒人特化：只有我們造的 base#(<error>)，引數是 error，不是預設特化 ") + op) {
            // 階段 2 的 getInvalidSpecialization() 那圈收到的；wrap 在最外層所以過了 isError() 守衛。
            CHECK(wrapAccessesOf(wrapDirectSource(op, 0)) ==
                  std::vector<std::string>{
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argIsError forced=1 def=0"});
        }
        SECTION(std::string("(b) 只在未實例化的 outer_c 裡被特化成 base#(cfg_t)：error 那筆被 D2 丟掉 ") + op) {
            // 先收到 base#(<error>) 那筆，之後 outer_c 的強迫走訪造出 base#(cfg_t)，
            // 下一輪的階段 1 延伸收到 argOK 那筆。收斂後的 D2 步驟丟掉前者，
            // 它對後者的重走只會撞 seen：最後只剩 argOK 的一筆。
            // （順序是讀碼。實測的只有：把 D2 的重走那圈停用，這條測試仍然綠，
            // 所以 argOK 那筆不是靠 D2 重走收進來的。docs/log/2026-11-17.md 第 7.2 節。）
            CHECK(wrapAccessesOf(wrapDirectSource(op, 1)) ==
                  std::vector<std::string>{
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argOK forced=1 def=1"});
        }
        SECTION(std::string("(c) 只有真實特化 base#(int)：一筆，不帶旗標 ") + op) {
            CHECK(wrapAccessesOf(wrapDirectSource(op, 2)) ==
                  std::vector<std::string>{
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argOK forced=0 def=0"});
        }
        SECTION(std::string("(c+b) 真實 base#(int) 加上 outer_c 裡的 base#(cfg_t)：兩筆，沒有 error ") + op) {
            CHECK(wrapAccessesOf(wrapDirectSource(op, 3)) ==
                  std::vector<std::string>{
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argOK forced=0 def=0",
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argOK forced=1 def=1"});
        }
        SECTION(std::string("(b') outer_c 裡寫 base#(U)，U 預設 int：value type 是 wrap#(int) ") + op) {
            CHECK(wrapAccessesOf(wrapDirectSource(op, 4)) ==
                  std::vector<std::string>{
                      "vt=wrap#(int) canon=wrap#(int) argOK forced=1 def=1"});
        }
    }
}

TEST_CASE("extends 形狀（base 寫 uvm_config_db#(T)，mid extends base#(wrap#(T))）的 get 與 set",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格；守衛修掉後 argIsError 那列會消失，這裡會紅，那是預期的。
    // 這是既有「uninstantiatedSpecMap 走訪：結構名稱遞迴進 wrapper…」那條的最小版，
    // 加上 set 與「另有真實特化」的對照組。
    for (const char* op : {"get", "set"}) {
        CAPTURE(op);
        SECTION(std::string("mid 只在未實例化的 outer_c 裡被特化：多一筆 argIsError，排第一 ") + op) {
            CHECK(wrapAccessesOf(wrapExtendsSource(op, false)) ==
                  std::vector<std::string>{
                      "vt=p::base::T canon=wrap#(p::mid::T) argIsError forced=1 def=1",
                      "vt=p::base::T canon=wrap#(p::mid::T) argOK forced=1 def=1"});
        }
        SECTION(std::string("對照組：mid 另有真實特化 mid#(int)，mid 不被強迫，沒有 argIsError ") + op) {
            CHECK(wrapAccessesOf(wrapExtendsSource(op, true)) ==
                  std::vector<std::string>{
                      "vt=p::base::T canon=wrap#(p::mid::T) argOK forced=0 def=0",
                      "vt=p::base::T canon=wrap#(p::mid::T) argOK forced=1 def=1"});
        }
    }
}

namespace {

/// 跑 registerFreeChecks 登記的全部檢查（001、004、005）再加 003（003 不在出貨清單，但它的守衛
/// 是本次要量的），回傳 "CODE@行" 的清單，依輸出順序。
std::vector<std::string> wrapDiagCodes(slang::ast::Compilation& compilation,
                                       std::vector<std::string>* messages = nullptr) {
    auto accesses = collectConfigDbAccesses(compilation);
    CheckRegistry registry;
    registerFreeChecks(registry);
    auto diags = registry.runAll(accesses);
    for (auto& d : checkConfigDbGetReturnIgnored(accesses))
        diags.push_back(std::move(d));
    std::vector<std::string> out;
    auto* sm = compilation.getSourceManager();
    for (auto& d : diags) {
        out.push_back(d.code + "@" + std::to_string(sm->getLineNumber(d.location)));
        if (messages)
            messages->push_back(d.message);
    }
    return out;
}

} // namespace

TEST_CASE("被 error 污染的特化會進哪些 CFGDB 診斷：直寫與 extends 形狀，get 與 set",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。重點：
    // - CFGDB-001／004 沒有任何一條，但**這條測試證明不了原因**（2026-11-17 冷讀 F1、F2，
    //   docs/log/2026-11-17.md 第 5 節）：
    //   - 001：每份 fixture 只有 get 或只有 set，同一個 field 沒有另一側，001 本來就不可能報。
    //     拿掉 isUnresolvedType 的遞迴（mutation M16）這條測試仍然綠。
    //     守得住的是檔尾「污染的 forced get 配真實的 kin set」與「引數指到沒送進編譯的 package」。
    //   - 004：field 是 "fld"，不是 pattern。004 不看型別也不看 forced，field 換成 "f*" 就會報
    //     （檔尾「搭配 pattern field」那一條）。
    // - CFGDB-005 會對那筆污染的 get 報，原因是這裡的 inst 一律寫 "*"。005 只看 inst 字串像不像
    //   pattern，不問 forced 旗標、不問型別（決策 31）。inst 換成 "" 就沒有 005（檔尾那一條）。
    //   extends real=0 的兩筆 005 是同一行，一筆來自 argIsError、一筆來自 argOK。這裡只比
    //   "CODE@行"，沒有比訊息。registry 輸出沒有去重，出口的去重在 MCP／LSP 那一層（決策 71）。
    // - CFGDB-003 只在 get 不帶 forced 時報（ConfigDbGetReturnIgnored.cpp 的 fromForcedSpecialization
    //   略過）：(a)(b)(b') 與 extends real=0 的 get 都是 forced，所以沒有 003。
    // - set 一律沒有診斷。
    using V = std::vector<std::string>;
    auto diagsOfSource = [](const std::string& src) {
        auto compilation = compileWithStub(src);
        return wrapDiagCodes(*compilation);
    };
    SECTION("直寫 get") {
        CHECK(diagsOfSource(wrapDirectSource("get", 0)) == V{"CFGDB-005@9"});
        CHECK(diagsOfSource(wrapDirectSource("get", 1)) == V{"CFGDB-005@9"});
        CHECK(diagsOfSource(wrapDirectSource("get", 2)) == V{"CFGDB-005@9", "CFGDB-003@9"});
        CHECK(diagsOfSource(wrapDirectSource("get", 3)) ==
              V{"CFGDB-005@9", "CFGDB-005@9", "CFGDB-003@9"});
        CHECK(diagsOfSource(wrapDirectSource("get", 4)) == V{"CFGDB-005@9"});
    }
    SECTION("直寫 set") {
        for (int sc = 0; sc <= 4; ++sc) {
            CAPTURE(sc);
            CHECK(diagsOfSource(wrapDirectSource("set", sc)).empty());
        }
    }
    SECTION("extends get") {
        CHECK(diagsOfSource(wrapExtendsSource("get", false)) == V{"CFGDB-005@9", "CFGDB-005@9"});
        CHECK(diagsOfSource(wrapExtendsSource("get", true)) ==
              V{"CFGDB-005@9", "CFGDB-005@9", "CFGDB-003@9"});
    }
    SECTION("extends set") {
        CHECK(diagsOfSource(wrapExtendsSource("set", false)).empty());
        CHECK(diagsOfSource(wrapExtendsSource("set", true)).empty());
    }
}

namespace {

/// 真實的 set／get 各一處（在 class user 裡，行 9、10），再附上一段「污染來源」。
std::string wrapRealGetSource(const char* realSetType, const char* realGetType,
                              const std::string& extra) {
    std::string s =
        "package p;\n  import uvm_pkg::*;\n  class cfg_t; endclass\n"
        "  class wrap #(type W = int); endclass\n"
        "  class user;\n    function void g();\n";
    s += std::string("      ") + realGetType + " w;\n";
    s += std::string("      ") + realSetType + " sv;\n";
    s += std::string("      uvm_config_db#(") + realSetType + ")::set(null, \"\", \"fld\", sv);\n";
    s += std::string("      void'(uvm_config_db#(") + realGetType + ")::get(null, \"\", \"fld\", w));\n";
    s += "    endfunction\n  endclass\n";
    s += extra;
    s += "endpackage\n";
    return s;
}

/// 污染來源一：直寫 set，base 完全沒人特化 => base#(<error>) 的 wrap#(<error>) set。
const char* const WrapPollutedDirectSet = R"sv(
  class base #(type T);
    function void f();
      wrap#(T) v;
      uvm_config_db#(wrap#(T))::set(null, "*", "fld", v);
    endfunction
  endclass
)sv";

/// 污染來源二：extends 形狀的 set => 多一筆 canonical 是 wrap#(<error>) 的 forced set。
const char* const WrapPollutedExtendsSet = R"sv(
  class base #(type T);
    function void f();
      T v;
      uvm_config_db#(T)::set(null, "*", "fld", v);
    endfunction
  endclass
  class mid #(type T) extends base#(wrap#(T)); endclass
  class outer_c #(type U = int);
    function void g();
      mid#(cfg_t) x;
    endfunction
  endclass
)sv";

/// 對照組：同樣是 forced 的直寫 set，但 value type 是乾淨的 wrap#(int)（base#(U)，U 預設 int）。
const char* const WrapForcedCleanSet = R"sv(
  class base #(type T);
    function void f();
      wrap#(T) v;
      uvm_config_db#(wrap#(T))::set(null, "*", "fld", v);
    endfunction
  endclass
  class outer_c #(type U = int);
    function void g();
      base#(U) x;
    endfunction
  endclass
)sv";

} // namespace

TEST_CASE("forced 的 wrap#(<error>) set 不會把真實 get 的 CFGDB-001 解釋掉，也不造成誤報",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。CFGDB-001 的 forcedSetsByField「只解釋、不指控」
    // 那條路會讓 forced 的 set 抵銷真實 get 的指控；污染的 set 沒有這個效果。
    // 對照組：同形狀但 value type 乾淨的 wrap#(int) forced set 會把指控解釋掉，所以 fixture
    // 打得到那條路。
    // **「沒效果」的原因這條測試分不出來**（2026-11-17 冷讀 F2）：污染的 set 先被
    // isUnresolvedType 略過；就算沒被略過，wrap#(<error>) 與 wrap#(int) 也不 isMatching，
    // 一樣解釋不了。拿掉 isUnresolvedType 的遞迴（mutation M16）這條測試仍然綠。
    // 003 會對 `void'(...)` 的真實 get 報（量到的現況，與本次主題無關）。
    using V = std::vector<std::string>;
    auto diagsOfSource = [](const std::string& src, std::vector<std::string>* messages = nullptr) {
        auto compilation = compileWithStub(src);
        return wrapDiagCodes(*compilation, messages);
    };
    const V withAccusation{"CFGDB-001@10", "CFGDB-003@10"};

    SECTION("基線：沒有污染來源，真實 set wrap#(string)／真實 get wrap#(int)") {
        std::vector<std::string> messages;
        CHECK(diagsOfSource(wrapRealGetSource("wrap#(string)", "wrap#(int)", ""), &messages) ==
              withAccusation);
        REQUIRE(messages.size() == 2);
        CHECK(messages[0] ==
              "uvm_config_db field \"fld\" is get as wrap#(int) but is only set as wrap#(string)");
    }
    SECTION("加上直寫的污染 set：診斷與基線逐字相同") {
        std::vector<std::string> messages;
        CHECK(diagsOfSource(wrapRealGetSource("wrap#(string)", "wrap#(int)", WrapPollutedDirectSet),
                            &messages) == withAccusation);
        REQUIRE(messages.size() == 2);
        CHECK(messages[0] ==
              "uvm_config_db field \"fld\" is get as wrap#(int) but is only set as wrap#(string)");
    }
    SECTION("加上 extends 形狀的污染 set：診斷與基線逐字相同") {
        CHECK(diagsOfSource(wrapRealGetSource("wrap#(string)", "wrap#(int)", WrapPollutedExtendsSet)) ==
              withAccusation);
    }
    SECTION("不相干型別（set string／get int、set cfg_t／get wrap#(int)）：加污染前後診斷相同") {
        const V stringInt{"CFGDB-001@10", "CFGDB-003@10"};
        CHECK(diagsOfSource(wrapRealGetSource("string", "int", "")) == stringInt);
        CHECK(diagsOfSource(wrapRealGetSource("string", "int", WrapPollutedDirectSet)) == stringInt);
        CHECK(diagsOfSource(wrapRealGetSource("string", "int", WrapPollutedExtendsSet)) == stringInt);
        // cfg_t 與 wrap#(int) 不同族（kin 不成立），本來就沒有 001。
        const V notKin{"CFGDB-003@10"};
        CHECK(diagsOfSource(wrapRealGetSource("cfg_t", "wrap#(int)", "")) == notKin);
        CHECK(diagsOfSource(wrapRealGetSource("cfg_t", "wrap#(int)", WrapPollutedDirectSet)) == notKin);
        CHECK(diagsOfSource(wrapRealGetSource("cfg_t", "wrap#(int)", WrapPollutedExtendsSet)) == notKin);
    }
    SECTION("對照組：乾淨的 forced wrap#(int) set 會把真實 get 的 001 解釋掉") {
        CHECK(diagsOfSource(wrapRealGetSource("wrap#(string)", "wrap#(int)", WrapForcedCleanSet)) ==
              V{"CFGDB-003@10"});
    }
    SECTION("污染的 set 確實被收進模型（不是 fixture 沒有造出它）") {
        auto compilation =
            compileWithStub(wrapRealGetSource("wrap#(string)", "wrap#(int)", WrapPollutedDirectSet));
        auto rows = describeWrapAccesses(collectConfigDbAccesses(*compilation), "fld");
        CHECK(std::count_if(rows.begin(), rows.end(),
                            [](const std::string& r) { return r.find("argIsError") != std::string::npos; }) ==
              1);
    }
}

// ===========================================================================
// 第二批量測（2026-11-17 冷讀後補）：pattern field、inst 字串、kin set、缺 package、預設值
// ===========================================================================

namespace {

/// 取代 fixture 裡第一個出現的 `from`（找不到就讓測試紅，不靜默略過）。
std::string wrapReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    auto pos = s.find(from);
    REQUIRE(pos != std::string::npos);
    s.replace(pos, from.size(), to);
    return s;
}

std::vector<std::string> wrapDiagsOf(const std::string& src,
                                     std::vector<std::string>* messages = nullptr) {
    auto compilation = compileWithStub(src);
    return wrapDiagCodes(*compilation, messages);
}

} // namespace

TEST_CASE("wrap#(<error>) 搭配 pattern field \"f*\"：get 與 set 的 CFGDB 診斷清單",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。
    using V = std::vector<std::string>;
    for (const char* op : {"get", "set"}) {
        CAPTURE(op);
        auto src = wrapReplaceOnce(wrapDirectSource(op, 0), "\"fld\"", "\"f*\"");
        if (std::string_view(op) == "get")
            CHECK(wrapDiagsOf(src) == V{"CFGDB-004@9", "CFGDB-005@9"});
        else
            CHECK(wrapDiagsOf(src) == V{"CFGDB-004@9"});
    }
    // 對照：field 是 "fld" 時沒有 004。
    CHECK(wrapDiagsOf(wrapDirectSource("set", 0)).empty());
    CHECK(wrapDiagsOf(wrapDirectSource("get", 0)) == V{"CFGDB-005@9"});
}

TEST_CASE("wrap#(<error>) 的 get 把 inst 從 \"*\" 換成 \"\"：CFGDB-005 靠 inst 字串",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。
    using V = std::vector<std::string>;
    const std::string star = "\"*\", \"fld\"";
    const std::string empty = "\"\", \"fld\"";
    SECTION("直寫 (a)") {
        CHECK(wrapDiagsOf(wrapReplaceOnce(wrapDirectSource("get", 0), star, empty)) == V{});
    }
    SECTION("直寫 (b)") {
        CHECK(wrapDiagsOf(wrapReplaceOnce(wrapDirectSource("get", 1), star, empty)) == V{});
    }
    SECTION("extends（只有 outer_c 裡的特化）") {
        CHECK(wrapDiagsOf(wrapReplaceOnce(wrapExtendsSource("get", false), star, empty)) == V{});
    }
}

TEST_CASE("污染的 forced get 配真實的 kin set（wrap#(string)）：沒有 CFGDB-001，get 確實被收進模型",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。
    const std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type W = int); endclass
          class user;
            function void g();
              wrap#(string) sv;
              uvm_config_db#(wrap#(string))::set(null, "", "fld", sv);
            endfunction
          endclass
          class base #(type T);
            function void f();
              wrap#(T) v;
              uvm_config_db#(wrap#(T))::get(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto rows = describeWrapAccesses(accesses, "fld");
    CHECK(rows == std::vector<std::string>{
                      "vt=wrap#(string) canon=wrap#(string) argOK forced=0 def=0",
                      "vt=wrap#(p::base::T) canon=wrap#(p::base::T) argIsError forced=1 def=0"});
    CHECK(wrapDiagCodes(*compilation) == std::vector<std::string>{});
}

TEST_CASE("引數指到沒送進編譯的 package：cfgc#(missing_pkg::t) 的 get 配 cfgc#(int) 的 set",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。這份 compilation 刻意帶 slang 編譯錯誤（missing_pkg 不存在）。
    const std::string src = R"sv(
        package p;
          import uvm_pkg::*;
          class cfgc #(type KEY_T = int); endclass
          class user;
            function void g();
              cfgc#(int) sv;
              cfgc#(missing_pkg::t) w;
              uvm_config_db#(cfgc#(int))::set(null, "", "fld", sv);
              void'(uvm_config_db#(cfgc#(missing_pkg::t))::get(null, "", "fld", w));
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto rows = describeWrapAccesses(accesses, "fld");
    CHECK(rows == std::vector<std::string>{
                      "vt=cfgc#(int) canon=cfgc#(int) argOK forced=0 def=0",
                      "vt=cfgc#(<error>) canon=cfgc#(<error>) argIsError forced=0 def=0"});
    CHECK(wrapDiagCodes(*compilation) == std::vector<std::string>{"CFGDB-003@10"});
}

TEST_CASE("型別參數有預設值 class base #(type T = int)，沒人特化：get 與 set 各收一筆預設特化",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 2026-11-17 量到的現況，不是規格。
    for (const char* op : {"get", "set"}) {
        CAPTURE(op);
        auto src = wrapReplaceOnce(wrapDirectSource(op, 0), "class base #(type T);",
                                   "class base #(type T = int);");
        CHECK(wrapAccessesOf(src) ==
              std::vector<std::string>{
                  "vt=wrap#(int) canon=wrap#(int) argOK forced=1 def=1"});
    }
}

TEST_CASE("extends 形狀的污染來源也確實被收進模型（argIsError 那筆存在）",
          "[config_db][collector][param_class][wrap_error][measured]") {
    // 補 "forced 的 wrap#(<error>) set…" 那條測試只對直寫來源做的「確實被收進」斷言。
    auto compilation =
        compileWithStub(wrapRealGetSource("wrap#(string)", "wrap#(int)", WrapPollutedExtendsSet));
    auto rows = describeWrapAccesses(collectConfigDbAccesses(*compilation), "fld");
    CHECK(std::count_if(rows.begin(), rows.end(),
                        [](const std::string& r) { return r.find("argIsError") != std::string::npos; }) ==
          1);
}
