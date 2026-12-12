// 走訪的 recall 缺口：AST 節點壞掉時，好的呼叫跟著消失。
//
// 兩個**獨立**機制，2026-09-12 由 architect 從 slang 原始碼追出、主對話用本檔
// 的探針複驗。它們疊在一起造成語料上一條使用者看得見的誤報
// （`alert_esc_agent.sv:32` 被報成「沒有相符的 set」，而 `cip_base_env.sv:90`
// 就是型別完全相符的 set）。
//
// **M1 —— 強迫 invalid 特化讓 body 根本沒被建出來。**
//   零特化的參數化 class 我們會叫 getInvalidSpecialization()，四個型別參數全被
//   設成 error type（symbols/ParameterBuilder.cpp 的 forceInvalidValues）。於是
//   型別為 CFG_T 的成員（`CFG_T cfg;`）也是 error type，而
//   `foreach (cfg.names[i])` 在 statements/LoopStatements.cpp:294-317 的
//   buildLoopDims 遇到 arrayRef.bad() 直接 return nullptr，呼叫端
//   symbols/BlockSymbols.cpp:317-326 就 createInvalid() —— 造出來的
//   InvalidStatement 裡**沒有任何真實 statement**。
//   **那些呼叫在 AST 裡從來不存在，任何走訪策略都救不回來。**
//
// **M2 —— begin...end 的 badness 會向上污染整塊。**
//   Statement.cpp:732-754 的 BlockStatement::fromSyntax 有 `anyBad |= stmt.bad()`，
//   一條壞掉就整塊 badStmt。ASTVisitor.h:109-111 的 `if (t.bad()) return;`
//   於是把整塊連同裡面所有好的呼叫一起丟掉。
//   對比 Statement.cpp:360-383 的 bindItems（function body 最外層那一圈）——
//   它**不傳播** badness，壞的 statement 只有自己被跳過。
//
//   ⚠ 這個對比正是 2026-09-12 調查時九條探針全部「收得到」的原因：探針都把
//   壞東西放在 function body 頂層，走的是 bindItems 那條不傳播的路。真實程式碼
//   裡壞東西幾乎都在某個 begin...end 內。**探針問對了問題，但問錯了位置。**

#include <algorithm>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "model/ConfigDbCollector.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/types/Type.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

int countByField(const std::vector<ConfigDbAccess>& accesses, std::string_view field) {
    return static_cast<int>(std::count_if(accesses.begin(), accesses.end(),
                                          [&](const ConfigDbAccess& a) {
                                              return a.fieldName && *a.fieldName == field;
                                          }));
}

/// 零特化的參數化 class，四個呼叫分別處於四種位置。
/// R1 與 R3 共用它 —— 差別只在 R3 多一個真實特化。
constexpr std::string_view ParamEnvCode = R"sv(
    package p;
      import uvm_pkg::*;
      class agent_cfg; endclass
      class env_cfg;
        agent_cfg acfg;
        string    names[$];
        int       n;
      endclass
      class base_env #(type CFG_T = env_cfg);
        CFG_T cfg;
        function void build_phase();
          uvm_config_db#(agent_cfg)::set(null, "a", "arg_uses_cfg", cfg.acfg);
          uvm_config_db#(agent_cfg)::set(null, "b", "no_cfg",       null);
          foreach (cfg.names[i]) begin
            uvm_config_db#(agent_cfg)::set(null, "c", "in_foreach_cfg", null);
          end
          if (cfg.n > 0) begin
            uvm_config_db#(agent_cfg)::set(null, "d", "in_if_cfg", null);
          end
        endfunction
      endclass
    endpackage
)sv";

} // namespace

// ---------------------------------------------------------------------------
// M2：begin...end 的 badness 傳播
// ---------------------------------------------------------------------------

TEST_CASE("begin 區塊內一條壞 statement 不得吃掉整塊的 config_db 呼叫",
          "[config_db][collector][bad_node]") {
    // 這條與參數化 class 完全無關，也與 UVM 無關 —— 是通用的 recall 缺口。
    // 在 LSP 單檔場景（依賴必然不完整）它會系統性地吃掉大片程式碼。
    auto compilation = compileWithStub(R"sv(
        package p2;
          import uvm_pkg::*;
          class plain_c;
            int k;
            function void f();
              if (k > 0) begin
                uvm_config_db#(int)::set(null, "e", "block_with_bad_sibling", 1);
                k = missing_pkg::some_func();
              end
              uvm_config_db#(int)::set(null, "f", "top_level_sibling", 1);
              k = missing_pkg::other_func();
              if (k > 0) begin
                uvm_config_db#(int)::set(null, "h", "clean_block", 1);
              end
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 這兩條在修法前就綠 —— 它們是對照組，證明「壞 statement 存在」本身不會
    // 讓整個 function body 消失，缺口專屬於 begin...end。
    CHECK(countByField(accesses, "top_level_sibling") == 1);
    CHECK(countByField(accesses, "clean_block") == 1);
    // 這條是修法的目標。
    CHECK(countByField(accesses, "block_with_bad_sibling") == 1);
}

TEST_CASE("for 的 header 綁定失敗時，本體裡的 config_db 呼叫仍收得到",
          "[config_db][collector][bad_node]") {
    // slang 11.0.0（7ddf4059f）在 for 的 header 有錯時直接 `return badStmt(comp, nullptr)`，
    // **根本不 bind 本體**，InvalidStatement 的 child 是空的，下潛也救不回來。
    // 上游 1c9da2c712（issue #1890）改成一律 bind 本體、再以 badStmt(comp, result) 包住，
    // child 就是那個 for，handle(InvalidStatement&) 的下潛於是拿得到本體裡的呼叫。
    //
    // 語料上的形狀是 `hw/ip/edn/dv/env/edn_env.sv:28`：`` i < `NUM_END_POINTS `` 的巨集
    // 沒定義，header 變成 `i < ;`，`:32` 的 set 在升級前一直沒被收到（2026-09-18 實測）。
    // 同一個上游修正也修掉了 slang 的斷言當機（docs/backlog.md「slang 11.0.0 的斷言當機」）。
    //
    // 兩種讓 header 壞掉的方式都驗：未定義巨集（語料的形狀）與未宣告的識別字。
    auto compilation = compileWithStub(R"sv(
        package p5;
          import uvm_pkg::*;
          class c;
            function void f();
              for (int i = 0; i < `NO_SUCH_MACRO; i++) begin
                uvm_config_db#(int)::set(null, "*", "in_for_undefined_macro", i);
              end
              for (int i = 0; i < no_such_name; i++) begin
                uvm_config_db#(int)::set(null, "*", "in_for_undeclared_name", i);
              end
              for (int i = 0; i < 4; i++) begin
                uvm_config_db#(int)::set(null, "*", "in_for_good_header", i);
              end
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 對照：header 正常的 for 本來就收得到。沒有它，下面兩條在「整個 fixture
    // 沒被走到」時也會紅，分不出是哪一種失敗。
    CHECK(countByField(accesses, "in_for_good_header") == 1);
    CHECK(countByField(accesses, "in_for_undefined_macro") == 1);
    CHECK(countByField(accesses, "in_for_undeclared_name") == 1);
}

// ---------------------------------------------------------------------------
// M1：零特化時走哪一種特化（決策 27）
// ---------------------------------------------------------------------------

TEST_CASE("使用者來源的零特化參數化 class 走預設特化，foreach 裡的呼叫收得到",
          "[config_db][collector][bad_node][param_class]") {
    // **這條在 2026-09-13 之前是「已知限制」，斷言 in_foreach_cfg == 0。**
    //
    // 舊的限制是這樣來的：沒有人特化 base_env，我們只能強迫 invalid 特化，
    // 於是 cfg 是 error type。四個呼叫裡，下潛 bad 節點的修法（2026-09-12）
    // 救回了兩個：
    //
    //   - arg_uses_cfg（引數是 cfg.acfg）：運算式 bad，但 InvalidExpression
    //     包著真正的 CallExpression，下潛就拿得到。
    //   - in_if_cfg（`if (cfg.n > 0) begin ... end`）：條件式 bad，但區塊本身
    //     被包在 InvalidStatement 裡，child 還在。
    //
    // **只有 foreach 是真的沒有節點**：LoopStatements.cpp:294-317 的
    // buildLoopDims 遇到 arrayRef.bad() 直接 return nullptr，BlockSymbols.cpp:317-326
    // 的呼叫端就 createInvalid() —— 造出來的是一個裡面沒有任何真實 statement 的
    // 殼，下潛下去也什麼都沒有。那個 set 在 AST 裡從來不存在。
    //
    // 決策 27 換掉的正是這條鏈的**第一環**：使用者來源的零特化 class 改走
    // getDefaultSpecialization()，cfg 因此是真實型別 env_cfg，loop dims 建得
    // 起來，foreach 的 body 真的存在。**不是靠更聰明的走訪救回來的。**
    //
    // compileWithStub 不指派任何 SourceLibrary（TestHelpers.h），所以這裡的
    // base_env 判定為使用者來源。函式庫來源那一半由下一條測試守。
    auto compilation = compileWithStub(ParamEnvCode);
    auto accesses = collectConfigDbAccesses(*compilation);

    // 對照：不碰 cfg 的本來就收得到。沒有它，下面三條在「整個 fixture 沒被
    // 走到」時也會過，等於沒有鑑別力。
    CHECK(countByField(accesses, "no_cfg") == 1);

    // 2026-09-12 下潛 bad 節點救回來的兩條。走預設特化之後它們根本不再是
    // bad node，但仍然必須收得到 —— 換機制不可以換掉既有的 recall。
    CHECK(countByField(accesses, "arg_uses_cfg") == 1);
    CHECK(countByField(accesses, "in_if_cfg") == 1);

    // 決策 27 要修的那一條。語料上 `cip_base_env.sv:78` 與 `:90` 是同一個形狀，
    // 兩個都在 `foreach (cfg.xxx[i])` 裡。
    CHECK(countByField(accesses, "in_foreach_cfg") == 1);
}

TEST_CASE("函式庫來源的零特化參數化 class 維持 invalid 特化，foreach 仍然收不到",
          "[config_db][collector][bad_node][param_class]") {
    // 決策 27 的**另一半**，而且是這次修法唯一的護欄：預設特化會真的去綁定
    // body，依賴不在這次 compilation 裡時就冒出 `unknown class or package`
    // 這類編譯錯誤。2026-09-11 在真實 UVM 上量到 138 條，全部來自 UVM 內部的
    // 零特化 generic class —— 限定使用者來源之後那 138 條一條都沒回來。
    // 沒有這條測試，把限定條件拿掉不會有任何測試變紅（RealUvmTests 的污染
    // 測試是另一個角度，但它驗的是「有沒有新錯誤」，不驗「走了哪條路」）。
    //
    // ⚠ **這條同時錨定 handle(InvalidStatement&) 的 null 檢查。**
    // foreach 失敗走的 createInvalid() 造出的正是 child == nullptr 的
    // InvalidStatement::Instance，拿掉那個 null 檢查這條會 SEGFAULT
    // （2026-09-12 實測，Mf mutation 的紅榜裡有它）。上面那條測試改走預設特化
    // 之後**就不再產生那個節點了**，錨點必須搬到這裡來，否則守衛會在沒有任何
    // 測試告警的情況下裸奔。
    MixedCompilation compiled{ParamEnvCode, R"sv(
        package user_p;
        endpackage
    )sv"};
    auto accesses = collectConfigDbAccesses(*compiled.compilation);

    CHECK(countByField(accesses, "no_cfg") == 1);
    CHECK(countByField(accesses, "arg_uses_cfg") == 1);
    CHECK(countByField(accesses, "in_if_cfg") == 1);

    // 仍然拿不到的那一條 —— 函式庫來源不走預設特化。
    CHECK(countByField(accesses, "in_foreach_cfg") == 0);
}


TEST_CASE("對照組：有真實特化時，依賴 CFG_T 的呼叫全部收得到",
          "[config_db][collector][bad_node]") {
    // 上面那條限制的成因是**零特化**，不是「參數化 class 的 body 收不到」——
    // 同一份程式碼只多一個 `extends base_env#(env_cfg)`，四條全部收得到。
    //
    // 這條測試的存在理由：沒有它，上面那條的三個 == 0 會被誤讀成「參數化
    // class 裡碰 cfg 的呼叫收不到」，而真正的條件窄得多。
    std::string code(ParamEnvCode);
    code.insert(code.rfind("endpackage"),
                "  class real_env extends base_env#(env_cfg); endclass\n");

    auto compilation = compileWithStub(code);
    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "no_cfg") == 1);
    CHECK(countByField(accesses, "arg_uses_cfg") == 1);
    CHECK(countByField(accesses, "in_foreach_cfg") == 1);
    CHECK(countByField(accesses, "in_if_cfg") == 1);
}

// ---------------------------------------------------------------------------
// 以下兩條出自 2026-09-12 對這批修法的冷讀 —— 它指出下潛**新開的風險面**
// 沒有任何測試守住
// ---------------------------------------------------------------------------

TEST_CASE("強迫特化的 body 裡，T 就是那個 error 參數的呼叫不得被收進來",
          "[config_db][collector][bad_node]") {
    // 冷讀指出：上面三條測試的 config_db 型別全部是 `agent_cfg`（具體、永不
    // 出錯），所以它們**碰不到**這批修法真正擴大的風險面 ——
    // `uvm_config_db#(CFG_T)` 寫在強迫 invalid 特化的 body 裡，T 本身就是被
    // 強迫成 error 的那個類別參數。
    //
    // 這種呼叫在下潛之前**完全不可達**（整個運算式是 bad node，走訪階段就
    // 跳過了）；下潛之後它變成可達，唯一擋住它的是 tryCollect 的
    // `valueType->isError()` 守衛。
    //
    // 機制（冷讀從 slang 原始碼追出，主對話複驗）：T 是 error 時，set 的值
    // 引數經 ConversionExpression.cpp 的 convertAssignment、get 的 inout 引數
    // 經 Expression.cpp 的 bindRefArg，兩條路都會在 isError() 時 badExpr 包住
    // 整個 CallExpression。所以下潛一定會走到它們。
    //
    // 兩個位置都要驗：begin...end 內（M2 那條路）與 function body 頂層。
    //
    // ⚠ **2026-09-13（決策 27）之後，這條必須用函式庫來源的 fixture。**
    // 原本用 compileWithStub，而它不指派任何 SourceLibrary，於是 base_env 現在
    // 被判成使用者來源、改走預設特化，CFG_T 是真實的 env_cfg —— **根本不會有
    // error type**，這條測試就變成在驗一個不存在的情境（而且會紅）。
    // 守衛本身仍然需要：函式庫來源的零特化 class 維持 invalid 特化，那條路上
    // T 就是 error。把 fixture 搬到 library 這一側，錨點才跟著機制走。
    MixedCompilation compiled{R"sv(
        package p3;
          import uvm_pkg::*;
          class env_cfg;
            int n;
          endclass
          class base_env #(type CFG_T = env_cfg);
            CFG_T cfg;
            function void build();
              if (cfg.n > 0) begin
                uvm_config_db#(CFG_T)::set(null, "*", "cfg_typed_in_block", cfg);
              end
              uvm_config_db#(CFG_T)::set(null, "*", "cfg_typed_top", cfg);
            endfunction
          endclass
        endpackage
    )sv",
                              R"sv(
        package user_p3;
        endpackage
    )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);

    CHECK(countByField(accesses, "cfg_typed_in_block") == 0);
    CHECK(countByField(accesses, "cfg_typed_top") == 0);
    // 而且不是「整筆收進來但型別是 error」—— 一筆都不該有。
    for (const auto& a : accesses)
        CHECK_FALSE(a.valueType->isError());
}

TEST_CASE("變數預設值綁定失敗不得讓走訪崩潰或中斷",
          "[config_db][collector][bad_node]") {
    // 冷讀指出 handle(const InvalidExpression&) 的 null 檢查沒有專屬測試。
    //
    // ⚠ 這段註解的第一版照抄了冷讀「唯一觸發來源是
    // symbols/VariableSymbols.cpp 的 InvalidExpression::Instance」的說法，
    // **查證之後是錯的**（第二輪冷讀指出）：那一處是 RecursiveDefinition，
    // 只在函式**形參**預設值自我參照時觸發，與這個 fixture 無關。
    // 這個 fixture（class 成員變數初始化呼叫未宣告的函式）走的是
    // `Expression::bindLookupResult` 在 `!symbol` 時的
    // `badExpr(comp, nullptr)`（source/ast/Expression.cpp:1106-1107）——
    // 那裡明確傳 nullptr 當 child。
    //
    // 這條同時驗兩件事：解參考 nullptr 不會崩潰（拿掉 null 檢查就會），
    // 以及走訪不會因此中斷（後面的呼叫照樣收得到）。
    auto compilation = compileWithStub(R"sv(
        package p4;
          import uvm_pkg::*;
          class c;
            int x = no_such_func();
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_after_bad_default", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    CHECK(countByField(accesses, "k_after_bad_default") == 1);
}

// ---------------------------------------------------------------------------
// 補全的前提：編輯中（打到一半）的檔案進了 Compilation，別的檔案的 set 還在嗎？
// （docs/design/04-config-db-completion.md §4、§6 S0）
//
// 這組是**探針**：結果只決定 LSP 轉接層要「每次編譯都重建 index」還是
// 「只在沒有語法錯的那次更新」，不影響補全核心的 API。
// ---------------------------------------------------------------------------

namespace {

/// 樁 + 兩個使用者檔案。A 是完整的 set，B 是編輯中的檔案。
std::unique_ptr<slang::ast::Compilation> compileTwoFiles(std::string_view fileA,
                                                         std::string_view fileB) {
    auto compilation = std::make_unique<slang::ast::Compilation>();
    compilation->addSyntaxTree(
        slang::syntax::SyntaxTree::fromText(ConfigDbStub, std::string_view("uvm_stub.sv")));
    compilation->addSyntaxTree(
        slang::syntax::SyntaxTree::fromText(fileA, std::string_view("a.sv")));
    compilation->addSyntaxTree(
        slang::syntax::SyntaxTree::fromText(fileB, std::string_view("b.sv")));
    return compilation;
}

constexpr std::string_view CompleteSetFile = R"sv(
    package pa;
      import uvm_pkg::*;
      class env_c;
        function void build();
          uvm_config_db#(int)::set(null, "*", "from_file_a", 1);
        endfunction
      endclass
    endpackage
)sv";

} // namespace

TEST_CASE("探針：另一個檔案打到一半停在 get 的 field 字串裡，本檔的 set 仍收得到",
          "[completion][collector][bad_node]") {
    SECTION("B 在游標處截斷（檔案結尾就是未結尾的字串）") {
        auto compilation = compileTwoFiles(CompleteSetFile, R"sv(
    package pb;
      import uvm_pkg::*;
      class drv_c extends uvm_component;
        function void build();
          int v;
          uvm_config_db#(int)::get(this, "", ")sv");
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(countByField(accesses, "from_file_a") == 1);
    }

    SECTION("B 在檔案中間被改壞，游標之後還有原本的程式碼") {
        auto compilation = compileTwoFiles(CompleteSetFile, R"sv(
    package pb;
      import uvm_pkg::*;
      class drv_c extends uvm_component;
        function void build();
          int v;
          uvm_config_db#(int)::get(this, "", "
          uvm_config_db#(int)::set(null, "*", "after_cursor_in_b", 2);
        endfunction
      endclass
    endpackage
)sv");
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(countByField(accesses, "from_file_a") == 1);
    }
}

TEST_CASE("探針：同一個檔案裡，打到一半的 get 之前與之後的 set 收不收得到",
          "[completion][collector][bad_node]") {
    // 不是 §6 S0 要求的斷言（那一條問的是「別的檔案」），而是順手量的現況：
    // 轉接層若要用「本檔其他地方的 set」當候選，就得知道這個。
    // 斷言寫成**觀測值**：這組的目的是記錄，不是守住某個行為。行為改變
    // （例如 slang 升級改了錯誤復原）時這裡會變紅，那時更新觀測值與 §4 即可。
    auto compilation = compileWithStub(R"sv(
    package pc;
      import uvm_pkg::*;
      class other_c;
        function void f();
          uvm_config_db#(int)::set(null, "*", "same_file_other_class", 1);
        endfunction
      endclass
      class drv_c extends uvm_component;
        function void build();
          int v;
          uvm_config_db#(int)::set(null, "*", "same_file_before_cursor", 1);
          uvm_config_db#(int)::get(this, "", "
          uvm_config_db#(int)::set(null, "*", "same_file_after_cursor", 2);
        endfunction
      endclass
    endpackage
)sv");
    auto accesses = collectConfigDbAccesses(*compilation);
    CHECK(countByField(accesses, "same_file_other_class") == 1);
    CHECK(countByField(accesses, "same_file_before_cursor") == 1);
    // 2026-09-21 實測為 0：未結尾的字串在行尾結束，但引數列沒有收尾，下一行的
    // `uvm_config_db#(int)::set(...)` 被 parser 當成同一個 get 的後續引數吞掉。
    // 這是 parser 的錯誤復原行為，不是 collector 的缺口。轉接層要知道：編輯中
    // 的檔案，游標之後緊接的呼叫可能暫時消失。
    CHECK(countByField(accesses, "same_file_after_cursor") == 0);
}
