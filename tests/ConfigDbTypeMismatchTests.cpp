// CFGDB-001 —— config_db set/get 型別不匹配。
// 規格：docs/design/01-config-db-check.md §2 CFGDB-001

#include <algorithm>
#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbGetReturnIgnored.h"
#include "analysis/ConfigDbTypeMismatch.h"
#include "slang/ast/Compilation.h"
#include <memory>
#include "model/ConfigDbCollector.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/text/SourceManager.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

std::vector<Diagnostic> analyze(std::string_view userCode) {
    auto compilation = compileWithStub(userCode);
    auto accesses = collectConfigDbAccesses(*compilation);
    return checkConfigDbTypeMismatch(accesses);
}

const ConfigDbAccess* findByField(const std::vector<ConfigDbAccess>& accesses,
                                  std::string_view field, ConfigDbOp op) {
    auto it = std::find_if(accesses.begin(), accesses.end(), [&](const ConfigDbAccess& a) {
        return a.op == op && a.fieldName && *a.fieldName == field;
    });
    return it == accesses.end() ? nullptr : &*it;
}

// 「預期不報」的測試共用（兄弟認領與 [kin] 負向測試）：列出某個 field 上某種操作的型別名（排序過）。
// 「不報」的前提若只鎖 get 側，把 set 刪掉或 field 名改掉之後根本沒有 set 可比，
// CFGDB-001 也是不報，測試就空洞地綠（2026-11-27 冷讀第五輪，mutation V7 實測）。
// forced 特化的 access 不算：檢查器略過 forced get，forced set 只拿來解釋、不參與認領，
// 算進來的話 fixture 改成 forced 時前提照過、被測路徑卻沒走到（冷讀第七輪，MF3u）。
std::vector<std::string> typesOn(const std::vector<ConfigDbAccess>& accesses, ConfigDbOp op,
                                 const std::string& field) {
    std::vector<std::string> r;
    for (const auto& a : accesses)
        if (a.op == op && a.valueType && a.fieldName == field && !a.fromForcedSpecialization)
            r.push_back(a.valueType->toString());
    std::sort(r.begin(), r.end());
    return r;
}
// typesOn 濾掉 forced，只擋住「原本的 access 變成 forced」這個方向。另一個方向是
// fixture 多出一筆型別相符的 forced set：它會走「解釋」路徑把 get 壓掉、認領根本沒走到，
// 而 typesOn 看不到它。所以前提另外要求該 field 上沒有任何 forced access（冷讀第八輪 F1，MF1）。
std::size_t forcedOn(const std::vector<ConfigDbAccess>& accesses, const std::string& field) {
    std::size_t n = 0;
    for (const auto& a : accesses)
        if (a.fieldName == field && a.fromForcedSpecialization)
            ++n;
    return n;
}
using Names = std::vector<std::string>;

} // namespace

// ---------------------------------------------------------------------------
// 收集器：取得 T
// ---------------------------------------------------------------------------

TEST_CASE("收集器在沒有 top-level module、class 從未實例化時仍能取得 T",
          "[config_db][collector]") {
    // 這是規格 §3.1 的迴歸守衛。整份程式碼沒有任何 module，my_env 也從未被
    // new 過。
    //
    // 注意這條**只覆蓋 slang 函式庫預設選項這條路徑**。LintMode 的行為由
    // 底下另一條專門的測試涵蓋 —— 不要以為這條守得住那個開關。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;

          class my_cfg;
            int n;
          endclass

          class my_env;
            function void build();
              my_cfg c;
              int    n;
              uvm_config_db#(my_cfg)::set(null, "agent0", "cfg", c);
              uvm_config_db#(int)::set(null, "agent0", "n_items", n);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 2);

    auto* cfg = findByField(accesses, "cfg", ConfigDbOp::Set);
    REQUIRE(cfg != nullptr);
    REQUIRE(cfg->valueType != nullptr);
    CHECK(cfg->valueType->name == "my_cfg");
    CHECK(cfg->instName == std::optional<std::string>{"agent0"});

    auto* items = findByField(accesses, "n_items", ConfigDbOp::Set);
    REQUIRE(items != nullptr);
    REQUIRE(items->valueType != nullptr);
    CHECK(items->valueType->isIntegral());
}

TEST_CASE("收集器同時收 set 與 get", "[config_db][collector]") {
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "n_items", n);
              void'(uvm_config_db#(int)::get(null, "", "n_items", n));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 2);
    CHECK(findByField(accesses, "n_items", ConfigDbOp::Set) != nullptr);
    CHECK(findByField(accesses, "n_items", ConfigDbOp::Get) != nullptr);
}

TEST_CASE("field_name 不是編譯期常數時跳過，不猜也不誤報",
          "[config_db][collector]") {
    // 規格 §3.2：鍵未知時該筆完全跳過，不產生診斷。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            string dynamic_name;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", dynamic_name, n);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    CHECK_FALSE(accesses[0].fieldName.has_value());

    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

// ---------------------------------------------------------------------------
// CFGDB-001 本身
// ---------------------------------------------------------------------------

TEST_CASE("型別一致時不報錯", "[config_db][CFGDB-001]") {
    CHECK(analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "agent0", "n_items", n);
              void'(uvm_config_db#(int)::get(null, "", "n_items", n));
            endfunction
          endclass
        endpackage
    )sv").empty());
}

TEST_CASE("set 與 get 型別不同時報 CFGDB-001", "[config_db][CFGDB-001]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "agent0", "n_items", n);
              void'(uvm_config_db#(string)::get(null, "", "n_items", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].severity == Severity::Error);
    // 訊息要同時說出兩個型別，否則使用者看不出差在哪
    CHECK(diags[0].message.find("n_items") != std::string::npos);
    CHECK(diags[0].message.find("int") != std::string::npos);
    CHECK(diags[0].message.find("string") != std::string::npos);
}

TEST_CASE("不同 field_name 各自獨立，不互相干擾", "[config_db][CFGDB-001]") {
    CHECK(analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", "count", n);
              void'(uvm_config_db#(int)::get(null, "", "count", n));
              uvm_config_db#(string)::set(null, "", "name", s);
              void'(uvm_config_db#(string)::get(null, "", "name", s));
            endfunction
          endclass
        endpackage
    )sv").empty());
}

TEST_CASE("只有 set 沒有 get 時不報 CFGDB-001", "[config_db][CFGDB-001]") {
    // 「set 了但沒人 get」是 CFGDB-002 的職責，不是 001 的。
    CHECK(analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "n_items", n);
            endfunction
          endclass
        endpackage
    )sv").empty());
}

TEST_CASE("同一 field_name 三種型別時每個衝突組合各報一次",
          "[config_db][CFGDB-001]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", "v", n);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
              void'(uvm_config_db#(int)::get(null, "", "v", n));
            endfunction
          endclass
        endpackage
    )sv");

    // set(int) 對上 get(string) 衝突；set(int) 對上 get(int) 不衝突。
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

// ---------------------------------------------------------------------------
// 型別比較的語意（mutation M3 揭露的缺口）
// ---------------------------------------------------------------------------

TEST_CASE("typedef 別名與原型別視為同一型別，不誤報", "[config_db][CFGDB-001]") {
    // 守住「型別比較是語意相等（isMatching），不是指標相等」這件事。
    //
    // 註：slang 的 generic 特化快取以 canonical type 為鍵
    // （ClassSymbols.cpp:1106 的 getCanonicalType()），因此 #(my_int_t) 與
    // #(int) 實際上會拿到同一個 specialization。這條測試把那個隱性依賴釘住 ——
    // 若日後 slang 改變快取策略，這裡會先亮。
    CHECK(analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          typedef int my_int_t;
          class my_env;
            function void build();
              my_int_t a;
              int      b;
              uvm_config_db#(my_int_t)::set(null, "", "v", a);
              void'(uvm_config_db#(int)::get(null, "", "v", b));
            endfunction
          endclass
        endpackage
    )sv").empty());
}

// ---------------------------------------------------------------------------
// 常數折疊的慢路徑（規格 §4.1 的第二層，先前完全沒有覆蓋）
// ---------------------------------------------------------------------------

TEST_CASE("field_name 是具名常數時仍能折疊出鍵", "[config_db][collector]") {
    // 先前所有測試的 field_name 都是字面字串，只走快路徑（StringLiteral）。
    // 這條走 eval() 慢路徑。折疊失敗會讓 fieldName 變成 nullopt，
    // 於是 CFGDB-001 不會報 —— 測試會失敗，缺口就被守住了。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          localparam string FIELD = "n_items";
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", FIELD, n);
              void'(uvm_config_db#(string)::get(null, "", "n_items", s));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto* setAccess = findByField(accesses, "n_items", ConfigDbOp::Set);
    REQUIRE(setAccess != nullptr);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

// ---------------------------------------------------------------------------
// 型別身分：不能用名稱當鍵（審查發現 1 的迴歸測試）
// ---------------------------------------------------------------------------

TEST_CASE("不同 package 的同名 class 是不同型別，不可塌縮", "[config_db][CFGDB-001]") {
    // slang 的 TypePrinter 對 ClassType 只印 type.name，不加 package 前綴
    // （TypePrinter.cpp:374-380）。若拿 toString() 當型別集合的身分鍵，
    // pkg_a::widget 與 pkg_b::widget 會被靜默視為同一型別，CFGDB-001 假陰性。
    //
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：pkg_b::widget 改成 pkg_a::widget
    // 的子類別。原本兩者互不相干、無繼承關係，在 kin 判準下 kinSets 會是空的
    // ——這條真陽性會被吃掉。改成同族（derived/base）配對之後，isMatching
    // 仍是 false（不同的具體型別），這條測試原本要守的「指標身分、不是名稱」
    // 一樣要靠 getBaseClass() 的指標鏈才能判斷這是同族，不能靠名稱。
    auto diags = analyze(R"sv(
        package pkg_a;
          class widget;
          endclass
        endpackage
        package pkg_b;
          class widget extends pkg_a::widget;
          endclass
        endpackage
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              pkg_a::widget a;
              pkg_b::widget b;
              uvm_config_db#(pkg_a::widget)::set(null, "", "w", a);
              void'(uvm_config_db#(pkg_b::widget)::get(null, "", "w", b));
            endfunction
          endclass
        endpackage
    )sv");

    // set 只有 pkg_a::widget，get 是 pkg_b::widget —— 兩者同名但不同型別，
    // 沒有任何型別相符的 set，應恰好報一次。
    //
    // 若型別身分用名稱判定，兩者會被視為相符而**完全不報** —— 這條守的就是
    // 那個假陰性。（2026-09-10 規則改成「有相符的 set 就不報」之後，原本的
    // fixture 是 set 兩種、get 其中一種，新規則下不再是缺陷，故改寫。）
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("不同 package 的同名 class 若無繼承關係，不算同族，不報",
          "[config_db][CFGDB-001][kin]") {
    // 上一條的原始版本：pkg_a::widget 與 pkg_b::widget 完全無關（同名、無
    // 繼承）。設計稿 09 §2.2：kinSets 為空視同「沒有 set」，不報。
    constexpr std::string_view code = R"sv(
        package pkg_a;
          class widget;
          endclass
        endpackage
        package pkg_b;
          class widget;
          endclass
        endpackage
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              pkg_a::widget a;
              pkg_b::widget b;
              uvm_config_db#(pkg_a::widget)::set(null, "", "w", a);
              void'(uvm_config_db#(pkg_b::widget)::get(null, "", "w", b));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：同一個 field，get 與 set 各一筆、型別不同，且沒有 forced access。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "w") == Names{"widget"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "w") == Names{"widget"});
        CHECK(forcedOn(accesses, "w") == 0);
        const ConfigDbAccess* get = findByField(accesses, "w", ConfigDbOp::Get);
        const ConfigDbAccess* set = findByField(accesses, "w", ConfigDbOp::Set);
        REQUIRE(get != nullptr);
        REQUIRE(set != nullptr);
        REQUIRE(get->valueType);
        REQUIRE(set->valueType);
        CHECK(!get->valueType->isMatching(*set->valueType));
    }
    CHECK(analyze(code).empty());
}

// ---------------------------------------------------------------------------
// 透過整個 class 的 typedef 別名呼叫（規格 §2 點名的 uvm_config_int 形狀）
// ---------------------------------------------------------------------------

TEST_CASE("透過 class 別名呼叫仍能辨識", "[config_db][CFGDB-001]") {
    // 真實 UVM 的 uvm_config_int 就是這個形狀：
    //   typedef uvm_config_db#(uvm_bitstream_t) uvm_config_int;  (uvm_config_db.svh:194)
    // 使用者寫 uvm_config_int::set(...)，collector 必須照樣認得。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          typedef uvm_config_db#(int) config_int_t;
          class my_env;
            function void build();
              int    n;
              string s;
              config_int_t::set(null, "", "v", n);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

// ---------------------------------------------------------------------------
// 診斷位置（規格 §4.2）
// ---------------------------------------------------------------------------

TEST_CASE("診斷位置指向呼叫本身", "[config_db][collector]") {
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "n_items", n);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].location.valid());

    auto* sourceManager = compilation->getSourceManager();
    REQUIRE(sourceManager != nullptr);
    std::string_view text = sourceManager->getSourceText(accesses[0].location.buffer());
    REQUIRE(accesses[0].location.offset() < text.size());
    CHECK(text.substr(accesses[0].location.offset(), 13) == "uvm_config_db");
}

// ---------------------------------------------------------------------------
// LintMode 下的實際行為（規格 §3.1）
// ---------------------------------------------------------------------------

TEST_CASE("LintMode 下仍能取得 T —— 因為走的是運算式而非 specializations()",
          "[config_db][collector]") {
    // 規格 §3.1 警告 LintMode 會讓 GenericClassDefSymbol::specializations() 看不到
    // 任何特化（特化被導進私有的 uninstantiatedSpecMap）。那個警告成立，但**不影響
    // 本 collector** —— 我們刻意走「走訪 method body 的運算式、直接讀 genericClass
    // 與 genericParameters」這條路，不使用 specializations() 列舉。
    //
    // 這條測試把上述設計選擇釘住：若日後有人為了效能改用 specializations() 列舉，
    // 這條會立刻壞掉，而錯誤訊息會直接指向原因。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "n_items", n);
            endfunction
          endclass
        endpackage
    )sv", /*lintMode=*/true);

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].valueType != nullptr);
    CHECK(accesses[0].valueType->isIntegral());
    CHECK(accesses[0].fieldName == std::optional<std::string>{"n_items"});
}

// ---------------------------------------------------------------------------
// 走訪覆蓋：不在 subroutine 底下的呼叫（審查發現 2 的迴歸測試）
// ---------------------------------------------------------------------------

TEST_CASE("欄位初始化運算式裡的呼叫不可漏收", "[config_db][collector]") {
    // 變數初始值是被 ASTVisitor 直接走訪的，不經過 SubroutineSymbol
    // （ASTVisitor.h:122-134）。曾經因為「呼叫端 symbol 為 null 就跳過」而
    // 讓這類呼叫整筆從分析中消失。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          int tmp;
          bit ok = uvm_config_db#(int)::get(null, "", "n_items", tmp);
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].op == ConfigDbOp::Get);
    CHECK(accesses[0].fieldName == std::optional<std::string>{"n_items"});
}

// ---------------------------------------------------------------------------
// 診斷輸出順序穩定性（審查發現 1：先前完全沒有覆蓋）
// ---------------------------------------------------------------------------

TEST_CASE("變數初始值裡的具名常數 field_name 仍能折疊", "[config_db][collector]") {
    // 原意是鑑別 handle(const VariableSymbol&)，**實測證明鑑別不到** —— 移除該
    // handler 這條仍然通過，因為 eval() 作用在已綁定的運算式上，求值環境用不到。
    //
    // 仍然保留：它釘住一個真實且獨立的行為組合 ——「變數初始值路徑」 ×
    // 「具名常數 field_name 走慢路徑」，這個組合先前沒有任何測試涵蓋。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          localparam string FIELD = "n_items";
          int tmp;
          bit ok = uvm_config_db#(int)::get(null, "", FIELD, tmp);
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].op == ConfigDbOp::Get);
    CHECK(accesses[0].fieldName == std::optional<std::string>{"n_items"});
}

TEST_CASE("排序不受宣告順序影響（鏡像測試）", "[config_db][CFGDB-001]") {
    // 上一條測試靠「zebra 先宣告、alpha 後宣告」讓配置順序與字典序相反，
    // 藉此讓排序邏輯可被觀測 —— 但那依賴「宣告順序 → 指標位址遞增」這個
    // BumpAllocator 的實作細節，換平台或建置設定可能不成立而變 flaky。
    //
    // 這條用鏡像寫法消除該假設：兩種宣告順序都必須得到同一個字典序輸出。
    // 不論指標順序與宣告順序的關係為何，只要兩者輸出一致且等於字典序，
    // 就證明排序是依名稱而非依位址。
    auto run = [](bool zebraFirst) {
        std::string classes = zebraFirst ? "class zebra; endclass class alpha; endclass"
                                         : "class alpha; endclass class zebra; endclass";
        return analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          )sv" + classes + R"sv(
          class my_env;
            function void build();
              zebra  z;
              alpha  a;
              string s;
              uvm_config_db#(zebra)::set(null, "", "v", z);
              uvm_config_db#(alpha)::set(null, "", "v", a);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");
    };

    // 2026-09-10 規則改為「有型別相符的 set 就不報」之後，這個情境從兩條診斷
    // 變成一條、把兩個 set 型別列在同一則訊息裡。要驗的性質沒變：那份清單的
    // 順序必須依名稱，不依記憶體位址。
    for (bool zebraFirst : {true, false}) {
        auto diags = run(zebraFirst);
        INFO("zebraFirst = " << zebraFirst);
        REQUIRE(diags.size() == 1);
        auto alphaPos = diags[0].message.find("alpha");
        auto zebraPos = diags[0].message.find("zebra");
        REQUIRE(alphaPos != std::string::npos);
        REQUIRE(zebraPos != std::string::npos);
        CHECK(alphaPos < zebraPos);
    }
}

// ---------------------------------------------------------------------------
// 使用者 / 函式庫來源的區分
// ---------------------------------------------------------------------------

TEST_CASE("衝突兩端都在函式庫裡時不報診斷", "[config_db][CFGDB-001]") {
    // 這段程式碼本身有明確的型別衝突（int set / string get）。差別只在它被
    // 指派給 SourceLibrary —— 使用者無從修改函式庫，報了也沒用。
    //
    // 下方的正控組用完全相同的程式碼、不指派 library，必須報一條。兩者並存
    // 才能證明「沒報」是因為來源判定生效，而不是因為根本沒有衝突。
    constexpr std::string_view code = R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", "v", n);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv";

    SECTION("指派給 library —— 不報") {
        LibraryCompilation compiled{code};
        auto accesses = collectConfigDbAccesses(*compiled.compilation);
        REQUIRE(accesses.size() == 2);
        for (const auto& access : accesses)
            CHECK(access.origin == SourceOrigin::Library);
        CHECK(checkConfigDbTypeMismatch(accesses).empty());
    }

    SECTION("正控組：同一段程式碼不指派 library —— 必須報一條") {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        REQUIRE(accesses.size() == 2);
        for (const auto& access : accesses)
            CHECK(access.origin == SourceOrigin::User);
        CHECK(checkConfigDbTypeMismatch(accesses).size() == 1);
    }
}

TEST_CASE("get 在函式庫、set 在使用者 —— 仍要報，並錨在 set",
          "[config_db][CFGDB-001]") {
    // 這是 pickUserAnchor 的第二個分支，先前完全沒有任何測試打到。
    // 語意上這是真實情境：UVM 內部以固定型別讀某個 field，使用者用錯型別去 set。
    // 可行動的修法在 set 端，所以錨點必須落在使用者的程式碼。
    MixedCompilation compiled{
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_reader;
            function void read();
              string s;
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void write();
              int n;
              uvm_config_db#(int)::set(null, "", "v", n);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto diags = checkConfigDbTypeMismatch(accesses);

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(compiled.isUserLocation(diags[0].location));
    CHECK(diags[0].message.find("(the get is in library code)") != std::string::npos);
    CHECK(diags[0].message.find("(all of these sets are in library code)") == std::string::npos);
}

TEST_CASE("同一 (field, type) 同時有函式庫與使用者呼叫時不可漏報",
          "[config_db][CFGDB-001]") {
    // 先前以「先出現者」當唯一代表，同時決定錨點與來源判定。函式庫那筆先出現時
    // 會讓整組衝突被誤判成「兩端都在函式庫」而完全不報 —— 使用者其實有一筆同型別
    // 的呼叫可以定位。這條守住「來源判定要看有沒有任何使用者來源」。
    MixedCompilation compiled{
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_code;
            function void go();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", "v", n);      // 與使用者同型別，且先出現
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_code;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "v", n);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto diags = checkConfigDbTypeMismatch(accesses);

    REQUIRE(diags.size() == 1);
    CHECK(compiled.isUserLocation(diags[0].location));
}

TEST_CASE("錨點只在同族 set 裡挑，不同族的使用者來源不能把它從『不報』救回來",
          "[config_db][CFGDB-001][kin]") {
    // 設計稿 09：setAnchorRep 只在 kinSetTypes 裡挑代表，不看整個 field 的
    // 全部 set。這裡 get（base_cfg）與同族的 set（derived_cfg）都只在函式庫
    // 出現、且彼此不 isMatching，所以理論上該報；但 get 與同族 set 都沒有
    // 使用者來源，兩端都沒有使用者能處理的位置，應該完全不報。
    //
    // 若把選代表的範圍改回「全部 setTypes」而不是「只在 kinSetTypes 裡」，
    // 這裡會找到 unrelated_cfg 那筆使用者來源的 set，讓 pickUserAnchor 誤把
    // 它當錨點，診斷就會被錯誤地生出來——這條測試就是要抓這個退化。
    MixedCompilation compiled{
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_cfg extends base_cfg; endclass
          class lib_code;
            function void go();
              derived_cfg d;
              base_cfg    b;
              uvm_config_db#(derived_cfg)::set(null, "", "k_anchor", d);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_anchor", b));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class unrelated_cfg; endclass
          class user_code;
            function void go();
              unrelated_cfg u;
              uvm_config_db#(unrelated_cfg)::set(null, "", "k_anchor", u);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    // 前提：get 與兩筆 set 都在 k_anchor 上，同族的 derived_cfg set 與 get 都在函式庫，
    // 不同族的 unrelated_cfg set 在使用者。少了這組前提，函式庫那筆 set 改了 field，
    // kinSetTypes 就變空、在挑錨點之前就跳過，測試照綠卻不再守錨點挑選（2026-11-30 冷讀第 1 項）。
    CHECK(typesOn(accesses, ConfigDbOp::Get, "k_anchor") == Names{"base_cfg"});
    CHECK(typesOn(accesses, ConfigDbOp::Set, "k_anchor") == Names{"derived_cfg", "unrelated_cfg"});
    CHECK(forcedOn(accesses, "k_anchor") == 0);
    const slang::ast::Type* baseType = nullptr;
    const slang::ast::Type* derivedType = nullptr;
    for (const auto& a : accesses) {
        if (a.fieldName != "k_anchor" || !a.valueType)
            continue;
        const auto name = a.valueType->toString();
        const bool user = name == "unrelated_cfg";
        CHECK(a.origin == (user ? SourceOrigin::User : SourceOrigin::Library));
        if (name == "base_cfg")
            baseType = a.valueType;
        else if (name == "derived_cfg")
            derivedType = a.valueType;
    }
    // 前提：derived_cfg 真的與 base_cfg 同族。拿掉 extends，kinSetTypes 同樣變空、
    // 在挑錨點之前就跳過（2026-11-30 冷讀第二輪 F1）。
    // 不用 isDerivedFrom：extends 查不到類別時 base 是 error 型別，isDerivedFrom 對它
    // 回傳 true，產品的 kin 卻是 false（冷讀第三輪 F1）。所以直接比對 base 本身。
    REQUIRE(baseType != nullptr);
    REQUIRE(derivedType != nullptr);
    REQUIRE(derivedType->getCanonicalType().isClass());
    const auto* directBase =
        derivedType->getCanonicalType().as<slang::ast::ClassType>().getBaseClass();
    REQUIRE(directBase != nullptr);
    CHECK(directBase->isMatching(*baseType));
    auto diags = checkConfigDbTypeMismatch(accesses);

    CHECK(diags.empty());
}

// ---------------------------------------------------------------------------
// 精準度：get 找得到型別相符的 set 時不得報
// （2026-09-10 對 OpenTitan 語料量測，誤報 11/11 的修法）
// ---------------------------------------------------------------------------

TEST_CASE("同一 field 被多個 agent 各自 set/get 時不報 —— OpenTitan 的真實形狀",
          "[config_db][CFGDB-001][precision]") {
    // 這是第一次對真實語料量測時 11 條誤報的最小重現。
    //
    // "cfg" 是 UVM 的通用慣例：每個 agent 都把自己的設定物件放在這個 field 底下，
    // **彼此靠 scope 區分**（set(this, "m_jtag_agent", "cfg", ...)），不是靠 field
    // name。舊規則不看 scope，於是把共用 "cfg" 的 set/get 兩兩相乘。
    //
    // 新規則：一個 get 只要**存在型別相符的 set**，就不報 —— 貼近 UVM 的查表
    // 語意，型別過濾發生在 uvm_resource_pool.svh:596-600。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class jtag_cfg;
          endclass
          class tl_cfg;
          endclass
          class pwm_cfg;
          endclass

          class env;
            function void build();
              jtag_cfg j; tl_cfg t; pwm_cfg p;
              uvm_config_db#(jtag_cfg)::set(null, "m_jtag_agent", "cfg", j);
              uvm_config_db#(tl_cfg)::set(null, "host_agent", "cfg", t);
              uvm_config_db#(pwm_cfg)::set(null, "m_pwm_monitor", "cfg", p);
            endfunction
          endclass

          class jtag_agent;
            function void build();
              jtag_cfg j;
              void'(uvm_config_db#(jtag_cfg)::get(null, "", "cfg", j));
            endfunction
          endclass

          class tl_agent;
            function void build();
              tl_cfg t;
              void'(uvm_config_db#(tl_cfg)::get(null, "", "cfg", t));
            endfunction
          endclass

          class pwm_monitor;
            function void build();
              pwm_cfg p;
              void'(uvm_config_db#(pwm_cfg)::get(null, "", "cfg", p));
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(diags.empty());
}

TEST_CASE("get 找不到任何型別相符的 set 時仍要報，並列出實際被 set 的型別",
          "[config_db][CFGDB-001][precision]") {
    // 精準度的另一邊：放寬規則之後**不能連真陽性一起放掉**。
    // 型別刻意命名成宣告順序與字典序相反，順序才可被觀測（沿用舊排序測試的設計）。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class zebra;
          endclass
          class alpha;
          endclass
          class my_env;
            function void build();
              zebra  z;
              alpha  a;
              string s;
              uvm_config_db#(zebra)::set(null, "", "v", z);
              uvm_config_db#(alpha)::set(null, "", "v", a);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("get as string") != std::string::npos);
    // 兩個 set 型別都要列出，且順序依名稱而非記憶體位址（宣告順序是 zebra 先）。
    auto alphaPos = diags[0].message.find("alpha");
    auto zebraPos = diags[0].message.find("zebra");
    REQUIRE(alphaPos != std::string::npos);
    REQUIRE(zebraPos != std::string::npos);
    CHECK(alphaPos < zebraPos);
}

TEST_CASE("同一 field 有相符與不相符的 get 時，只報不相符的那個",
          "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int    n;
              string s;
              uvm_config_db#(int)::set(null, "", "v", n);
              void'(uvm_config_db#(int)::get(null, "", "v", n));
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("get as string") != std::string::npos);
}

TEST_CASE("型別參數未解析的特化不參與比對", "[config_db][CFGDB-001][precision]") {
    // OpenTitan 語料裡出現 push_pull_agent_cfg#(<unset>,<unset>) —— 參數沒解出來
    // 的特化。那代表「我們其實不知道 T 是什麼」，比照 fieldName 的 nullopt：
    // 不知道就不下判斷，而不是拿去跟具體型別比。
    //
    // 這裡刻意用不存在的參數值製造未解析的特化，因此**會有編譯錯誤**；
    // 這條測試問的是「有編譯錯誤時我們會不會亂報」。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class param_cfg #(int W = 8);
          endclass
          class my_env;
            function void build();
              param_cfg #(DOES_NOT_EXIST) pc;
              string s;
              uvm_config_db#(param_cfg #(DOES_NOT_EXIST))::set(null, "", "v", pc);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");

    // 唯一的 set 型別無法判定 → 不能宣稱這個 get 拿不到值。
    CHECK(diags.empty());
}

TEST_CASE("多個 set 型別時，錨點代表要挑有使用者來源的那個",
          "[config_db][CFGDB-001][precision]") {
    // 冷讀指出「挑有使用者來源的 set 型別」那段迴圈沒有任何測試守著；實測把它
    // 刪掉（永遠用字典序第一個）76 條測試照樣全綠。這條把它補上。
    //
    // 情境刻意設計成「錨點代表選錯就整條診斷消失」：get 在函式庫（沒有使用者
    // 來源），所以錨點只能來自 set 側。字典序第一的 alpha 只在函式庫被 set，
    // 使用者 set 的是 zebra —— 若代表挑到 alpha，pickUserAnchor 兩端都沒有
    // 使用者來源而回 null，這條真陽性會被整個吞掉。
    MixedCompilation compiled{
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class alpha;
          endclass
          class zebra;
          endclass
          class lib_code;
            function void go();
              alpha  a;
              string s;
              uvm_config_db#(alpha)::set(null, "", "v", a);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          import lib_pkg::*;
          class user_code;
            function void go();
              zebra z;
              uvm_config_db#(zebra)::set(null, "", "v", z);
            endfunction
          endclass
        endpackage
        )sv"};

    auto diags = checkConfigDbTypeMismatch(collectConfigDbAccesses(*compiled.compilation));

    REQUIRE(diags.size() == 1);
    CHECK(compiled.isUserLocation(diags[0].location));
    // 有使用者來源的 set 存在時，不該說「set 在函式庫裡」。
    CHECK(diags[0].message.find("(all of these sets are in library code)") == std::string::npos);
}

TEST_CASE("全部 set 都在函式庫時，訊息要講明這件事", "[config_db][CFGDB-001][precision]") {
    // set 側的後綴先前**只有否定斷言**（在「不該出現」的情境下驗它沒出現）——
    // 那種情境下不論字串怎麼改、甚至整行刪掉，斷言都照樣通過。get 側的等價
    // 後綴有正向斷言，set 側從來沒有。由第二輪冷讀指出。
    //
    // 這裡讓 get 在使用者程式碼、兩個 set 型別全部在函式庫，後綴才會被觸發。
    MixedCompilation compiled{
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class alpha;
          endclass
          class zebra;
          endclass
          class lib_code;
            function void go();
              alpha a;
              zebra z;
              uvm_config_db#(alpha)::set(null, "", "v", a);
              uvm_config_db#(zebra)::set(null, "", "v", z);
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_code;
            function void go();
              string s;
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
        )sv"};

    auto diags = checkConfigDbTypeMismatch(collectConfigDbAccesses(*compiled.compilation));

    REQUIRE(diags.size() == 1);
    CHECK(compiled.isUserLocation(diags[0].location));
    CHECK(diags[0].message.find("(all of these sets are in library code)") != std::string::npos);
    // 反面：get 在使用者程式碼，不該被標成函式庫來源。
    CHECK(diags[0].message.find("(the get is in library code)") == std::string::npos);
}

TEST_CASE("T 解析不出來時整筆呼叫不會被收集", "[config_db][CFGDB-001][precision]") {
    // 這條記錄的是**實測到的實際行為**，不是原本想驗的東西。
    //
    // 原本寫的是「型別本身解析失敗時不參與比對」，用來守 isUnresolvedType 的
    // isError() 分支。實測（2026-09-11）：把該分支刪掉，78 條測試照樣全綠 ——
    // 因為 T 解析不出來時，那個呼叫運算式是 bad node，VisitFlags::AllGood 直接
    // 跳過，**連收集都不會發生**，根本走不到 isUnresolvedType。
    //
    // 也就是說我們安全的理由在收集器那一層，不在分析層的守衛。守衛留著（廉價、
    // 語意正確），但不能宣稱它是防線。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              string s;
              no_such_type x;
              uvm_config_db#(no_such_type)::set(null, "", "v", x);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    // 只收到 get 那一筆；set 那筆因為 T 解析不出來而完全沒進來。
    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].op == ConfigDbOp::Get);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("巢狀特化的未解析參數也要認出來", "[config_db][CFGDB-001][precision]") {
    // isUnresolvedType 第一版只看一層，並註明「更深層的未解析參數，其外層通常
    // 也會連帶解析失敗」——那個「通常」是錯的，由冷讀指出、實測重現：
    // outer#(inner#(<unset>)) 的外層自己解析得好好的（它的型別參數就是
    // inner#(<unset>) 這個型別，不是 ErrorType），於是被誤判成已解析而誤報。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class inner #(int W = 8);
          endclass
          class outer #(type T = int);
          endclass
          class my_env;
            function void build();
              string s;
              outer #(inner #(DOES_NOT_EXIST)) o;
              inner #(DOES_NOT_EXIST) i;
              uvm_config_db#(outer #(inner #(DOES_NOT_EXIST)))::set(null, "", "v", o);
              uvm_config_db#(inner #(DOES_NOT_EXIST))::set(null, "", "w", i);
              void'(uvm_config_db#(string)::get(null, "", "v", s));
              void'(uvm_config_db#(string)::get(null, "", "w", s));
            endfunction
          endclass
        endpackage
    )sv");

    // 內層那筆（"w"）第一版就會被略過；外層那筆（"v"）是這次補上的。
    CHECK(diags.empty());
}

// ---------------------------------------------------------------------------
// 參數化 class 的預設特化：T 是湊出來的，不可全信（2026-09-11）
// ---------------------------------------------------------------------------

TEST_CASE("預設特化來的 get 不產生 CFGDB-001，即使沒有任何相符的 set",
          "[config_db][CFGDB-001][param_class]") {
    // p_get 在整份程式碼裡**完全沒有任何人提到**，收集器是靠
    // getDefaultSpecialization() 湊出一份特化才看到 f() 裡的 get ——
    // 那份特化的 T 是 `type T = int` 的預設值，純粹是 slang 湊出來的。
    //
    // ⚠ 原本這裡寫了 `class holder; p_get#(bit) h; endclass`，以為成員變數宣告
    // 是 lazy 的所以不會具現。2026-09-11 改成「主走訪結束後才處理 generic class」
    // 之後那個前提失效了：**我們自己的走訪**走到 holder 的 h 時就會觸發
    // p_get#(bit) 具現，收集器因此改用那個真實特化（T 被明確指定為 bit），
    // 這條 get 的 int 就變成可信的、該與 string 的 set 衝突 —— 測試因此變紅。
    // 那是更正確的行為，錯的是測試前提。要驗「預設特化」就必須真的一個
    // 特化都沒有。
    //
    // writer 對同一個 field "k" 用 string 做了一筆真實的 set。若這條 get 沒被
    // 排除，它會被誤判成「get as int but only set as string」；標記生效後
    // 這條 get 整筆不參與比對，診斷應為空。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class p_get #(type T = int);
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "k", v));
            endfunction
          endclass

          class writer;
            function void w();
              string s;
              uvm_config_db#(string)::set(null, "", "k", s);
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(diags.empty());
}

TEST_CASE("診斷訊息不得列出用參數預設值湊出來的型別",
          "[config_db][CFGDB-001][param_class]") {
    // 決策 29 的契約測試。
    //
    // never_used 沒有任何人具現，決策 27 之後它走預設特化，CFG_T 被湊成
    // cfg_conjured —— **使用者原始碼裡沒有任何一處寫過 uvm_config_db#(cfg_conjured)**。
    // 那個字串若出現在診斷訊息的「but is only set as ...」裡，使用者拿它去
    // 全專案搜尋會一無所獲，訊息直接失去可信度。
    //
    // ⚠ **這條很可能一開始就是綠的，那也是有效的量測結果，不要事後改寫成
    // 「修好了」。** 強迫特化的 set 進的是 forcedSetsByField，而型別列舉只取自
    // setsByField（ConfigDbTypeMismatch.cpp:375-379 與 :492-501），兩者本來就
    // 不相通。2026-09-12 原型量到的訊息污染照現在的程式碼讀不出成因，成因
    // 已不可考（原型已還原不入庫）。這條的價值是把契約釘住：哪天有人讓
    // forced set 進入列舉，它會紅。
    //
    // 正例（cfg_real）必須仍然印得出來 —— 否則「不印湊出來的」會退化成
    // 「什麼都不印」，訊息一樣沒用，而那種退化不會被 diags.size() 抓到。
    //
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：cfg_real、cfg_other、cfg_conjured
    // 原本三者互不相干。cfg_real 是這條測試唯一要通過 kinSets 篩選、留在訊息
    // 裡的型別，改成 cfg_other 的基底類別，讓 kin(cfg_real, cfg_other) 成立
    // （derived/base）。cfg_conjured 刻意留著跟兩者都無關：它被排除在訊息外
    // 的原因要維持是「forcedSetsByField 與 setsByField 本來就不相通」，不是
    // kin 判準——這條測試守的是前者。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class cfg_conjured; endclass
          class cfg_real;     endclass
          class cfg_other extends cfg_real; endclass

          class never_used #(type CFG_T = cfg_conjured);
            function void f();
              CFG_T v;
              uvm_config_db#(CFG_T)::set(null, "*", "cfg", v);
            endfunction
          endclass

          class writer;
            function void w();
              cfg_real v;
              uvm_config_db#(cfg_real)::set(null, "*", "cfg", v);
            endfunction
          endclass

          class reader;
            function void r();
              cfg_other v;
              void'(uvm_config_db#(cfg_other)::get(null, "", "cfg", v));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("cfg_real") != std::string::npos);
    CHECK(diags[0].message.find("cfg_conjured") == std::string::npos);
}

TEST_CASE("預設特化來的 set 仍然能讓一個真實的 get 不誤報",
          "[config_db][CFGDB-001][param_class]") {
    // p_set 完全沒有任何人提到，收集器靠預設特化（T = int）看到裡面的 set。
    // reader 對同一個 field "k2" 做了一筆真實的 int get，診斷應為空。
    //
    // ⚠ 這條測試的鑑別力**很弱**，2026-09-11 mutation 實測確認：把 set 端
    // 的處理改成任何一種（照常計入／整筆跳過／記進 uncertain 集合），結果都是
    // 不報。因為只要 setsByField 沒有相符型別，get 就落進「完全沒有 set」分支
    // （CFGDB-002 的範圍）同樣不報。真正守著 uncertain-set 機制的是
    // ParameterizedClassCollectionTests.cpp 的「不可信的 set 與可信的 set
    // 並存時，整個 field 不下判斷」—— 那裡才有一筆可信的 set 讓兩條路徑分岔。
    // 保留這條是因為它釘住「預設特化來的 set 不會自己製造診斷」。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class p_set #(type T = int);
            function void f();
              int v;
              uvm_config_db#(int)::set(null, "", "k2", v);
            endfunction
          endclass

          class reader;
            function void r();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "k2", v));
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(diags.empty());
}

// ---------------------------------------------------------------------------
// macro 展開情境的位置解析（規格 §4.2）
// ---------------------------------------------------------------------------

TEST_CASE("巨集展開後的位置要解回實際寫下程式碼的檔案", "[config_db][collector]") {
    // 先前完全沒有 macro fixture —— 把 ConfigDbCollector 裡的 getFullyOriginalLoc()
    // 整段刪掉都不會有任何測試失敗，而它是規格 §4.2 明訂的需求。這條把防線補上。
    //
    // 兩種情況都涵蓋：呼叫寫在巨集**本體**裡、field_name 由巨集**引數**傳入。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          `define SET_N(VAL) uvm_config_db#(int)::set(null, "", "in_body", VAL)
          `define SET_FIELD(F, VAL) uvm_config_db#(int)::set(null, "", F, VAL)
          class my_env;
            function void build();
              int n;
              `SET_N(n);
              `SET_FIELD("from_arg", n);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 2);

    auto* sourceManager = compilation->getSourceManager();
    REQUIRE(sourceManager != nullptr);

    for (const auto& access : accesses) {
        INFO("fieldName = " << (access.fieldName ? *access.fieldName : "(nullopt)"));

        // 位置必須已完全解開，不能留在 macro expansion buffer 裡 —— 那種位置
        // 無法在編輯器裡點擊。
        CHECK_FALSE(sourceManager->isMacroLoc(access.location));
        CHECK(sourceManager->getFileName(access.location) == "user.sv");

        // 解開後應該指向實際寫下 uvm_config_db 那段文字的地方。
        std::string_view text = sourceManager->getSourceText(access.location.buffer());
        REQUIRE(access.location.offset() < text.size());
        CHECK(text.substr(access.location.offset(), 13) == "uvm_config_db");
    }

    // field_name 在兩種來源下都要能折疊：巨集本體裡的字面值、以及巨集引數。
    CHECK(findByField(accesses, "in_body", ConfigDbOp::Set) != nullptr);
    CHECK(findByField(accesses, "from_arg", ConfigDbOp::Set) != nullptr);
}

// ---------------------------------------------------------------------------
// kin 判準（設計稿 09 §2.1、§2.2）—— CFGDB-001 只在同族型別之間指控
// ---------------------------------------------------------------------------

TEST_CASE("vif：不同 interface 定義不算同族，不報", "[config_db][CFGDB-001][kin]") {
    constexpr std::string_view code = R"sv(
        interface a_if;
        endinterface
        interface b_if;
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual a_if av;
              virtual b_if bv;
              uvm_config_db#(virtual a_if)::set(null, "", "vif1", av);
              void'(uvm_config_db#(virtual b_if)::get(null, "", "vif1", bv));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 與 set 落在同一個 field、型別如下列斷言，且沒有 forced access。
    // 沒有這組前提時，改掉 set 的 field 名也會綠（backlog「[kin] 的負向測試沒有前提」）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "vif1") == Names{"b_if"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "vif1") == Names{"a_if"});
        CHECK(forcedOn(accesses, "vif1") == 0);
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("vif：同一個 interface 定義的不同參數化算同族，報且訊息只列同族",
          "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        interface p_if #(int W = 8);
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual p_if#(8)  s;
              virtual p_if#(16) g;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif2", s);
              void'(uvm_config_db#(virtual p_if#(16))::get(null, "", "vif2", g));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("vif2") != std::string::npos);
}

TEST_CASE("class：derived set、base get 算同族，報", "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_cfg extends base_cfg; endclass
          class my_env;
            function void build();
              derived_cfg d;
              base_cfg    b;
              uvm_config_db#(derived_cfg)::set(null, "", "k_db", d);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_db", b));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("class：base set、derived get 算同族，報", "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_cfg extends base_cfg; endclass
          class my_env;
            function void build();
              base_cfg    b;
              derived_cfg d;
              uvm_config_db#(base_cfg)::set(null, "", "k_bd", b);
              void'(uvm_config_db#(derived_cfg)::get(null, "", "k_bd", d));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("class：兩個無關的 class 不算同族，不報", "[config_db][CFGDB-001][kin]") {
    constexpr std::string_view code = R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class unrelated_a; endclass
          class unrelated_b; endclass
          class my_env;
            function void build();
              unrelated_a a;
              unrelated_b b;
              uvm_config_db#(unrelated_a)::set(null, "", "k_unrel", a);
              void'(uvm_config_db#(unrelated_b)::get(null, "", "k_unrel", b));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 與 set 落在同一個 field、型別如下列斷言，且沒有 forced access。
    // 沒有這組前提時，改掉 set 的 field 名也會綠（backlog「[kin] 的負向測試沒有前提」）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "k_unrel") == Names{"unrelated_b"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "k_unrel") == Names{"unrelated_a"});
        CHECK(forcedOn(accesses, "k_unrel") == 0);
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("class：同一個 generic class 的兩個特化算同族，報", "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class generic_cfg #(type T = int); endclass
          class my_env;
            function void build();
              generic_cfg#(int) gi;
              generic_cfg#(bit) gb;
              uvm_config_db#(generic_cfg#(int))::set(null, "", "k_generic", gi);
              void'(uvm_config_db#(generic_cfg#(bit))::get(null, "", "k_generic", gb));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("class：遞移繼承跨兩層（grandchild extends child extends base）仍算同族，報",
          "[config_db][CFGDB-001][kin]") {
    // isTransitiveBaseOf() 沿 getBaseClass() 迴圈往上走，理論上支援任意深度的
    // 繼承鏈。但先前所有 `extends` 測試都只有一層（derived extends base），
    // 「只走一層」的 mutation 一樣能讓全部測試綠燈通過。這條釘住至少兩層：
    // set 用 grandchild_cfg，get 用 base_cfg，中間隔著 child_cfg，兩者才算同族。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class child_cfg extends base_cfg; endclass
          class grandchild_cfg extends child_cfg; endclass
          class my_env;
            function void build();
              grandchild_cfg g;
              base_cfg       b;
              uvm_config_db#(grandchild_cfg)::set(null, "", "k_transitive", g);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_transitive", b));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("class：有同族相符的 set，另有不同族的 set 並存時，不報",
          "[config_db][CFGDB-001][kin]") {
    // kinSets 只看跟這個 get 同族的 set；同族裡有型別完全相符的（isMatching），
    // 不因為還有一個不同族的 set 存在就報。
    constexpr std::string_view code = R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class fam_base; endclass
          class other_fam; endclass
          class my_env;
            function void build();
              fam_base   f;
              other_fam  o;
              uvm_config_db#(fam_base)::set(null, "", "k_fam", f);
              uvm_config_db#(other_fam)::set(null, "", "k_fam", o);
              void'(uvm_config_db#(fam_base)::get(null, "", "k_fam", f));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 與 set 落在同一個 field、型別如下列斷言，且沒有 forced access。
    // 沒有這組前提時，改掉 set 的 field 名也會綠（backlog「[kin] 的負向測試沒有前提」）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "k_fam") == Names{"fam_base"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "k_fam") == Names{"fam_base", "other_fam"});
        CHECK(forcedOn(accesses, "k_fam") == 0);
        // 名稱擋不住 other_fam 改成 extends fam_base：那時兩者同族，已不是「不同族並存」（冷讀第 3 項）。
        const slang::ast::Type* famType = nullptr;
        const slang::ast::Type* otherType = nullptr;
        for (const auto& a : accesses) {
            if (a.op != ConfigDbOp::Set || a.fieldName != "k_fam" || !a.valueType)
                continue;
            (a.valueType->toString() == "fam_base" ? famType : otherType) = a.valueType;
        }
        REQUIRE(famType != nullptr);
        REQUIRE(otherType != nullptr);
        CHECK(!otherType->isDerivedFrom(*famType));
        CHECK(!famType->isDerivedFrom(*otherType));
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("混合：set int、get uvm_bitstream_t 仍要報（其餘桶維持現行行為）",
          "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          typedef logic [63:0] uvm_bitstream_t;
          class my_env;
            function void build();
              int              n;
              uvm_bitstream_t  bs;
              uvm_config_db#(int)::set(null, "", "k_bits", n);
              void'(uvm_config_db#(uvm_bitstream_t)::get(null, "", "k_bits", bs));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("混合：set string、get int 仍要報（其餘桶維持現行行為）",
          "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              string s;
              int    n;
              uvm_config_db#(string)::set(null, "", "k_str", s);
              void'(uvm_config_db#(int)::get(null, "", "k_str", n));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("混合：set class、get virtual interface 不算同族，不報",
          "[config_db][CFGDB-001][kin]") {
    constexpr std::string_view code = R"sv(
        interface some_if;
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class some_cfg; endclass
          class my_env;
            function void build();
              some_cfg     c;
              virtual some_if v;
              uvm_config_db#(some_cfg)::set(null, "", "k_mix", c);
              void'(uvm_config_db#(virtual some_if)::get(null, "", "k_mix", v));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 與 set 落在同一個 field、型別如下列斷言，且沒有 forced access。
    // 沒有這組前提時，改掉 set 的 field 名也會綠（backlog「[kin] 的負向測試沒有前提」）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "k_mix") == Names{"some_if"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "k_mix") == Names{"some_cfg"});
        CHECK(forcedOn(accesses, "k_mix") == 0);
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("訊息：同族與不同族的 set 並存時，只列同族", "[config_db][CFGDB-001][kin]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class msg_base;      endclass
          class msg_derived extends msg_base; endclass
          class msg_unrelated; endclass
          class my_env;
            function void build();
              msg_base      b;
              msg_unrelated u;
              msg_derived   d;
              uvm_config_db#(msg_base)::set(null, "", "k_msg", b);
              uvm_config_db#(msg_unrelated)::set(null, "", "k_msg", u);
              void'(uvm_config_db#(msg_derived)::get(null, "", "k_msg", d));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("msg_base") != std::string::npos);
    CHECK(diags[0].message.find("msg_unrelated") == std::string::npos);
}

TEST_CASE("語料形狀：參數化 base 的 sibling 特化，只有其中一個有 set 時，"
          "其餘特化不報",
          "[config_db][CFGDB-001][kin]") {
    // dv_base_agent#(CFG_T) 的簡化重現：三個互不相干的 cfg class（sibling，
    // 不共享繼承關係），只有 sib_z 有一筆真實的 set。sib_x、sib_y 的 get
    // 找不到任何同族的 set，kinSets 為空，視同「這個 field 根本沒有 set」，
    // 不報 —— 這正是 CFGDB-001 16 → 0 的那個誤報形狀。
    constexpr std::string_view code = R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class sib_x; endclass
          class sib_y; endclass
          class sib_z; endclass
          class my_env;
            function void build();
              sib_x x;
              sib_y y;
              sib_z z;
              uvm_config_db#(sib_z)::set(null, "", "cfg", z);
              void'(uvm_config_db#(sib_z)::get(null, "", "cfg", z));
              void'(uvm_config_db#(sib_x)::get(null, "", "cfg", x));
              void'(uvm_config_db#(sib_y)::get(null, "", "cfg", y));
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 與 set 落在同一個 field、型別如下列斷言，且沒有 forced access。
    // 沒有這組前提時，改掉 set 的 field 名也會綠（backlog「[kin] 的負向測試沒有前提」）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        CHECK(typesOn(accesses, ConfigDbOp::Get, "cfg") == Names{"sib_x", "sib_y", "sib_z"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "cfg") == Names{"sib_z"});
        CHECK(forcedOn(accesses, "cfg") == 0);
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("同一 (field, get 型別) 有兩個不同行的使用者 get 時，各報一筆",
          "[config_db][CFGDB-001][multi-get]") {
    // 2026-11-05 決策 70：每個不同的使用者 get 位置各自是一個失敗點。
    // 舊行為只在第一筆使用者 get 上報，錨點由呼叫收集順序決定。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              bit v;
              int n;
              uvm_config_db#(int)::set(null, "", "k", n);
              void'(uvm_config_db#(bit)::get(null, "", "k", v));
              void'(uvm_config_db#(bit)::get(null, "", "k", v));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 2);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[1].code == "CFGDB-001");
    CHECK(diags[0].location != diags[1].location);
    // 每一筆的訊息都要完整，不只第一筆：get／set 型別與來源旗標是逐錨點累加的
    // （log 2026-11-05 F2：只對第一個錨點累加時，第二筆變成 "is get as  but is only
    // set as " 而筆數與位置斷言照樣綠，M7、M8）。
    for (const Diagnostic& d : diags) {
        CHECK(d.message.find("is get as bit ") != std::string::npos);
        CHECK(d.message.find("only set as int") != std::string::npos);
        CHECK(d.message.find("library code") == std::string::npos);
    }
}

TEST_CASE("同一位置、同一 get 型別有多筆使用者 get（巨集 inst 引數不同）時只報一筆",
          "[config_db][CFGDB-001][multi-get]") {
    // log 2026-11-05 第 7 節 F-A：收集層去重鍵含 instName，同一個巨集用兩次、inst
    // 引數不同，會收成兩筆位置相同（巨集定義處）、型別相同的 get。決策 70 的多錨點
    // 迴圈會對同一位置走兩次，要靠 pending.getTypes.empty() 收斂成一筆。
    const std::string_view code = R"sv(
        `define GETK(i) void'(uvm_config_db#(bit)::get(null, i, "k", v));
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              bit v;
              int n;
              uvm_config_db#(int)::set(null, "", "k", n);
              `GETK("a")
              `GETK("b")
            endfunction
          endclass
        endpackage
    )sv";

    // 前提：真的收成兩筆同位置的 get，否則這條測試空轉。
    auto compilation = compileWithStub(code);
    auto accesses = collectConfigDbAccesses(*compilation);
    std::vector<const ConfigDbAccess*> gets;
    for (const ConfigDbAccess& a : accesses)
        if (a.op == ConfigDbOp::Get && a.fieldName && *a.fieldName == "k" && a.origin == SourceOrigin::User)
            gets.push_back(&a);
    REQUIRE(gets.size() == 2);
    REQUIRE(gets[0]->location == gets[1]->location);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("is get as bit but") != std::string::npos);
}

TEST_CASE("同一 (field, get 型別) 的多個使用者 get 依原始碼位置輸出",
          "[config_db][CFGDB-001][multi-get]") {
    // 決策 70：一個 getType 有多個錨點時依位置排序，不跟呼叫收集順序走。
    // 形狀（log 2026-11-05 F5）：module 寫在 package 前面，但收集器先走 package
    // 再走 top instance，所以收集順序是 package 那筆在前。不排序的話輸出順序與
    // 原始碼順序相反。
    auto diags = analyze(R"sv(
        module tb;
          import uvm_pkg::*;
          initial begin
            bit v;
            void'(uvm_config_db#(bit)::get(null, "", "k", v));
          end
        endmodule

        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              bit v;
              int n;
              uvm_config_db#(int)::set(null, "", "k", n);
              void'(uvm_config_db#(bit)::get(null, "", "k", v));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 2);
    CHECK(diags[0].location.buffer() == diags[1].location.buffer());
    CHECK(diags[0].location.offset() < diags[1].location.offset());
}

TEST_CASE("參數化 class 同一行在多個特化下仍合併成一筆",
          "[config_db][CFGDB-001][multi-get]") {
    // 決策 70 的對照：以位置為單位。同一行 get 在 T=bit、T=byte 兩個特化下各是一個
    // 技術上不同的事實，但呈現層只該出一筆（pendingByLocation）。
    // w() 另一行的 get(bit) 讓 bit 這個 getType 有兩個使用者 get，走到決策 70 的
    // 多錨點迴圈：參數化那行合併 bit 與 byte 成一筆，另一行只有 bit，共兩筆
    // （log 2026-11-05 F4）。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class p_get #(type T = int);
            function void f();
              T v;
              void'(uvm_config_db#(T)::get(null, "", "k", v));
            endfunction
          endclass

          class user;
            p_get#(bit)  a;
            p_get#(byte) b;
            function void w();
              int n;
              bit x;
              uvm_config_db#(int)::set(null, "", "k", n);
              void'(uvm_config_db#(bit)::get(null, "", "k", x));
            endfunction
          endclass
        endpackage
    )sv");

    REQUIRE(diags.size() == 2);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[1].code == "CFGDB-001");
    // 前提：兩個特化都真的收進來了（合併那筆同時列 bit 與 byte）。
    int merged = 0;
    int bitOnly = 0;
    for (const Diagnostic& d : diags) {
        const bool hasBit = d.message.find("bit") != std::string::npos;
        const bool hasByte = d.message.find("byte") != std::string::npos;
        if (hasBit && hasByte)
            ++merged;
        else if (hasBit)
            ++bitOnly;
    }
    CHECK(merged == 1);
    CHECK(bitOnly == 1);
}

// ---------------------------------------------------------------------------
// 兄弟認領（決策 78，設計稿 09 §2.4）
// ---------------------------------------------------------------------------

namespace {

/// 泛型 agent 在一行 get `virtual p_if#(W)`，共用於 S1、S2、S3。
constexpr std::string_view SiblingAgentDefs = R"sv(
        interface p_if #(int W = 8);
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
)sv";

} // namespace

TEST_CASE("兄弟認領 S1：語料形狀，泛型 get 的三個特化、set 認領其中兩個，不報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 語料 push_pull_agent.sv:27。set(8)、set(16) 各被 get(8)、get(16) 認領，
    // 沒有 set 的 get(32) 視同「沒有 set」（CFGDB-002 範圍，但它尚未實作）。
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class env;
            agent#(8)  a8;
            agent#(16) a16;
            agent#(32) a32;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
    )sv";
    // 前提：get 那一行在三個特化下各收到一筆，且位置相同（才是兄弟）。
    {
        auto compilation = compileWithStub(code);
        auto accesses = collectConfigDbAccesses(*compilation);
        std::vector<const ConfigDbAccess*> gets;
        for (const auto& a : accesses)
            if (a.op == ConfigDbOp::Get)
                gets.push_back(&a);
        REQUIRE(gets.size() == 3);
        CHECK(gets[0]->location == gets[1]->location);
        CHECK(gets[1]->location == gets[2]->location);
        // set 側：同一個 field 上有 8、16 兩種 set（被兄弟認領的那兩個）。
        CHECK(typesOn(accesses, ConfigDbOp::Get, "vif") ==
              Names{"p_if#(W=16)", "p_if#(W=32)", "p_if#(W=8)"});
        CHECK(typesOn(accesses, ConfigDbOp::Set, "vif") == Names{"p_if#(W=16)", "p_if#(W=8)"});
        CHECK(forcedOn(accesses, "vif") == 0);
    }
    CHECK(analyze(code).empty());
}

TEST_CASE("兄弟認領 S2：部分認領，訊息只列沒被認領的 set",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 具現 agent#(8)、agent#(32)；set p_if#(8)、p_if#(16)。get(32) 找不到相符，
    // p_if#(8) 被 get(8) 認領，剩 p_if#(16) 照報。
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class env;
            agent#(8)  a8;
            agent#(32) a32;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
    )sv";
    auto diags = analyze(code);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    // 型別在訊息裡印成 `p_if#(W=16)`（參數名=值）。
    CHECK(diags[0].message.find("p_if#(W=16)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") == std::string::npos);
}

TEST_CASE("兄弟認領 S3：泛型但只有一個特化，沒有兄弟，照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class env;
            agent#(32) a32;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(analyze(code).size() == 1);
}

TEST_CASE("兄弟認領 S4：非泛型 get，只有一個型別，照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    auto diags = analyze(R"sv(
        interface p_if #(int W = 8);
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual p_if#(32) g;
              virtual p_if#(8)  s;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s);
              void'(uvm_config_db#(virtual p_if#(32))::get(null, "", "vif", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.size() == 1);
}

TEST_CASE("兄弟認領 S5：只認同一個位置的兄弟，不同行的 get 不能認領",
          "[config_db][CFGDB-001][kin][sibling]") {
    auto diags = analyze(R"sv(
        interface p_if #(int W = 8);
        endinterface

        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual p_if#(8)  g8;
              virtual p_if#(32) g32;
              virtual p_if#(8)  s;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s);
              void'(uvm_config_db#(virtual p_if#(8))::get(null, "", "vif", g8));
              void'(uvm_config_db#(virtual p_if#(32))::get(null, "", "vif", g32));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("p_if#(W=32)") != std::string::npos);
}

TEST_CASE("兄弟認領 S6：get 整行在函式庫、set 在使用者，S1 形狀仍不報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 同一個位置的 origin 必相同，所以做不出「一半 user 一半 library」。
    // 這條驗證認領對 library 來源的 get 也成立（兄弟的 origin 不限）。
    // 不認領的話，get 在函式庫、set 在使用者會退而錨在 set 側而報出。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
          class lib_env;
            agent#(8)  a8;
            agent#(16) a16;
            agent#(32) a32;
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    // 前提：三個 get 特化都收進來了，且來自函式庫。
    int libGets = 0;
    for (const auto& a : accesses)
        if (a.op == ConfigDbOp::Get && a.origin == SourceOrigin::Library)
            ++libGets;
    CHECK(libGets == 3);
    // set 側：同一個 field 上有 8、16 兩種 set，都在使用者。
    CHECK(typesOn(accesses, ConfigDbOp::Get, "vif") ==
          Names{"p_if#(W=16)", "p_if#(W=32)", "p_if#(W=8)"});
    CHECK(typesOn(accesses, ConfigDbOp::Set, "vif") == Names{"p_if#(W=16)", "p_if#(W=8)"});
    CHECK(forcedOn(accesses, "vif") == 0);
    int userSets = 0;
    for (const auto& a : accesses)
        if (a.op == ConfigDbOp::Set && a.origin == SourceOrigin::User)
            ++userSets;
    CHECK(userSets == 2);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("兄弟認領 S7：已知代價，巨集本體兩處展開被當成兄弟而不報（記錄現況，不是期望）",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 決策 78 的代價 (2)：巨集本體解回同一個位置，兩處展開（int、byte）被當成
    // 兄弟，set 只有 int 時 byte 那處的錯誤被放掉。backlog 有條目
    // 「CFGDB-001 兄弟認領把巨集本體的兩處展開當成兄弟」。
    // 修掉那條 backlog 時，這條要翻成「報一筆」。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          `define GETV(T, v) void'(uvm_config_db#(T)::get(null, "", "k", v));
          class my_env;
            function void build();
              int  n;
              byte b;
              uvm_config_db#(int)::set(null, "", "k", n);
              `GETV(int, n);
              `GETV(byte, b);
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);
    // 前提：兩處展開各收到一筆 get，位置相同（解回巨集本體）。
    std::vector<const ConfigDbAccess*> gets;
    for (const auto& a : accesses)
        if (a.op == ConfigDbOp::Get)
            gets.push_back(&a);
    REQUIRE(gets.size() == 2);
    CHECK(gets[0]->location == gets[1]->location);
    // set 側：同一個 field 上只有 int 一種 set。
    CHECK(typesOn(accesses, ConfigDbOp::Get, "k") == Names{"byte", "int"});
    CHECK(typesOn(accesses, ConfigDbOp::Set, "k") == Names{"int"});
    CHECK(forcedOn(accesses, "k") == 0);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("兄弟認領 S9：同型別另一處沒有兄弟的 get 照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // S1 的形狀（泛型 agent 三個特化，set 有 8、16），另加一個非泛型 class 在
    // 另一行 get 同一個型別 p_if#(32)。泛型那行被兄弟認領，非泛型那行沒有兄弟，
    // 它的真錯誤不能被一起壓掉（認領要逐位置，不能以 get 型別為單位）。
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class other;
            function void build();
              virtual p_if#(32) g;
              void'(uvm_config_db#(virtual p_if#(32))::get(null, "", "vif", g)); // OTHER_GET
            endfunction
          endclass
          class env;
            agent#(8)  a8;
            agent#(16) a16;
            agent#(32) a32;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(code);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=8)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=16)") != std::string::npos);

    auto* sourceManager = compilation->getSourceManager();
    REQUIRE(sourceManager != nullptr);
    std::string_view text = sourceManager->getSourceText(diags[0].location.buffer());
    std::size_t lineEnd = text.find('\n', diags[0].location.offset());
    REQUIRE(lineEnd != std::string_view::npos);
    std::string_view rest = text.substr(diags[0].location.offset(), lineEnd - diags[0].location.offset());
    CHECK(rest.find("OTHER_GET") != std::string_view::npos);
}

TEST_CASE("兄弟認領 S8：forced get 不能當兄弟，get32 照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // agent#(32) 在 env 真實具現；agent#(16) 只出現在未具現的泛型 class body 裡
    // （forced 特化；寫 8 會撞上預設特化，收不到 forced）。set p_if#(16) 若被 forced get(16) 認領，get32 的錯誤會被壓掉。
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class env;
            agent#(32) a32;
            function void w();
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
          class dead #(type T = int);
            function void f();
              agent#(16) x;
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(code);
    auto accesses = collectConfigDbAccesses(*compilation);
    // 前提：有一筆 forced get，且和真實 get 同位置。
    const ConfigDbAccess* forced = nullptr;
    const ConfigDbAccess* real = nullptr;
    for (const auto& a : accesses) {
        if (a.op != ConfigDbOp::Get)
            continue;
        (a.fromForcedSpecialization ? forced : real) = &a;
    }
    REQUIRE(forced != nullptr);
    REQUIRE(real != nullptr);
    CHECK(forced->location == real->location);
    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=32)") != std::string::npos);
}

TEST_CASE("兄弟認領 S10：部分認領時，set 側錨點不選被認領的使用者 set",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 函式庫 generic agent 具現 8、32，沒有使用者 get。使用者 set p_if#(8)（被
    // get8 認領），函式庫自己 set p_if#(16)。get32 的 unclaimed 只剩函式庫那筆，
    // 兩端都沒有使用者來源，不報。錨點若選在被認領的使用者 set 上會誤報。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
          class lib_env;
            agent#(8)  a8;
            agent#(32) a32;
            function void w();
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    // 前提：兩個 get 特化都來自函式庫、沒有使用者 get；使用者 set 存在。
    int libGets = 0;
    int userGets = 0;
    int userSets = 0;
    for (const auto& a : accesses) {
        if (a.op == ConfigDbOp::Get)
            (a.origin == SourceOrigin::Library ? libGets : userGets)++;
        else if (a.origin == SourceOrigin::User)
            ++userSets;
    }
    int libSets = 0;
    for (const auto& a : accesses)
        if (a.op != ConfigDbOp::Get && a.origin == SourceOrigin::Library)
            ++libSets;
    CHECK(libGets == 2);
    CHECK(userGets == 0);
    CHECK(userSets == 1);
    CHECK(libSets == 1);
    // 兩筆 get 在同一個位置（同一行泛型 get 的兩個特化）。
    {
        std::vector<slang::SourceLocation> getLocs;
        for (const auto& a : accesses)
            if (a.op == ConfigDbOp::Get)
                getLocs.push_back(a.location);
        REQUIRE(getLocs.size() == 2);
        CHECK(getLocs[0] == getLocs[1]);
    }
    // 型別與 field：get 8、32；set 8（使用者，被認領）、16（函式庫，沒被認領）。只數
    // 筆數擋不住把函式庫 set 改成 8 或改 field：那時 get32 沒有剩下的 set，走不到
    // set 側錨點（2026-11-27 冷讀第六輪，Q10-pre、V10-pre）。
    CHECK(typesOn(accesses, ConfigDbOp::Get, "vif") == Names{"p_if#(W=32)", "p_if#(W=8)"});
    CHECK(typesOn(accesses, ConfigDbOp::Set, "vif") == Names{"p_if#(W=16)", "p_if#(W=8)"});
    CHECK(forcedOn(accesses, "vif") == 0);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("兄弟認領 S12：set 側錨點逐位置認領，另一處沒有兄弟的函式庫 get 照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // S9 的 set 側版本。get 全在函式庫、沒有使用者 get，所以 p_if#(32) 只能錨在
    // set 側。L1 是泛型 agent 的一行 get（特化 8、32），set p_if#(8) 被 get8 認領；
    // L2 是另一個非泛型函式庫 class 的 get，型別同為 p_if#(32)、沒有兄弟。
    // 若以 G 的所有位置聯集認領，L1 的兄弟會把 set8 一起從 L2 拿掉，真錯誤被壓掉。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v)); // L1_GET
            endfunction
          endclass
          class other;
            function void build();
              virtual p_if#(32) g;
              void'(uvm_config_db#(virtual p_if#(32))::get(null, "", "vif", g)); // L2_GET
            endfunction
          endclass
          class lib_env;
            agent#(8)  a8;
            agent#(32) a32;
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    // 前提：沒有使用者 get；p_if#(32) 的 get 出現在兩個不同位置；L1 有兄弟（同位置
    // 另有一個不同型別的 get）；set 是使用者來源。前提不成立時測試要紅。
    int userGets = 0;
    int userSets = 0;
    std::vector<std::pair<std::string, slang::SourceLocation>> getPairs; // (型別名, 位置)
    for (const auto& a : accesses) {
        if (a.op == ConfigDbOp::Get) {
            if (a.origin == SourceOrigin::User)
                ++userGets;
            std::string name = a.valueType ? a.valueType->toString() : std::string();
            if (std::find(getPairs.begin(), getPairs.end(), std::make_pair(name, a.location)) ==
                getPairs.end())
                getPairs.emplace_back(name, a.location);
        } else if (a.origin == SourceOrigin::User) {
            ++userSets;
        }
    }
    CHECK(userGets == 0);
    CHECK(userSets == 1);
    bool g32AtTwoLocations = false;
    bool l1HasSibling = false;
    std::vector<slang::SourceLocation> g32Locs;
    for (const auto& [name, loc] : getPairs)
        if (name.find("32") != std::string::npos)
            g32Locs.push_back(loc);
    if (g32Locs.size() == 2 && !(g32Locs[0] == g32Locs[1])) {
        g32AtTwoLocations = true;
        for (const auto& loc : g32Locs) {
            int typesHere = 0;
            for (const auto& [name, l] : getPairs)
                if (l == loc)
                    ++typesHere;
            if (typesHere >= 2)
                l1HasSibling = true;
        }
    }
    CHECK(g32AtTwoLocations);
    CHECK(l1HasSibling);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=32)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") != std::string::npos);
}

// 兄弟認領 S11/S13/S14/S15/S16 共用：數 get/set 的來源與 get 位置，前提不成立時測試要紅。
namespace {
struct SiblingPremises {
    int userGets = 0, libGets = 0, userSets = 0, libSets = 0;
    std::vector<slang::SourceLocation> getLocs;
};
SiblingPremises countSiblingPremises(const std::vector<ConfigDbAccess>& accesses) {
    SiblingPremises r;
    for (const auto& a : accesses) {
        const bool user = a.origin == SourceOrigin::User;
        if (a.op == ConfigDbOp::Get) {
            (user ? r.userGets : r.libGets)++;
            r.getLocs.push_back(a.location);
        } else {
            (user ? r.userSets : r.libSets)++;
        }
    }
    return r;
}
} // namespace

TEST_CASE("兄弟認領 S11：部分認領時，『全部在函式庫』判定只看剩下的 set",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 使用者來源的泛型 agent，get 有 8、32 兩個特化。使用者 set p_if#(8) 被 get8
    // 認領；函式庫 set p_if#(16) 沒被認領。get32 的訊息只列 16，而且剩下的 set 全在
    // 函式庫，要帶「all of these sets are in library code」。若判定看全部 set（含被認領
    // 的使用者 set），這句會漏掉。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class lib_writer;
            function void w();
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
          class user_env;
            agent#(8)  a8;
            agent#(32) a32;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto pre = countSiblingPremises(accesses);
    CHECK(pre.userSets == 1);
    CHECK(pre.libSets == 1);
    REQUIRE(pre.getLocs.size() == 2);
    CHECK(pre.getLocs[0] == pre.getLocs[1]);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=16)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") == std::string::npos);
    CHECK(diags[0].message.find("only set as p_if#(W=16)") != std::string::npos);
    CHECK(diags[0].message.find("(all of these sets are in library code)") != std::string::npos);
}

TEST_CASE("兄弟認領 S13：set 側錨點，沒有兄弟的位置 L2 排在 L1 前面也照報",
          "[config_db][CFGDB-001][kin][sibling]") {
    // S12 的順序對調：沒有兄弟的 other（L2）寫在泛型 agent（L1）前面。
    // 「只看第一個位置」這類實作不論哪個排前面都要被抓到。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class other;
            function void build();
              virtual p_if#(32) g;
              void'(uvm_config_db#(virtual p_if#(32))::get(null, "", "vif", g)); // L2_GET
            endfunction
          endclass
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v)); // L1_GET
            endfunction
          endclass
          class lib_env;
            agent#(8)  a8;
            agent#(32) a32;
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto pre = countSiblingPremises(accesses);
    CHECK(pre.userGets == 0);
    CHECK(pre.userSets == 1);
    // 三個 get：L2 一個、L1 兩個（8、32），共兩個不同位置，且 L2 在 L1 之前。
    REQUIRE(pre.getLocs.size() == 3);
    std::vector<slang::SourceLocation> distinct;
    for (const auto& l : pre.getLocs)
        if (std::find(distinct.begin(), distinct.end(), l) == distinct.end())
            distinct.push_back(l);
    REQUIRE(distinct.size() == 2);
    CHECK(distinct[0].offset() < distinct[1].offset());
    int atFirst = 0;
    for (const auto& l : pre.getLocs)
        if (l == distinct[0])
            ++atFirst;
    CHECK(atFirst == 1); // 排在前面的是沒有兄弟的 L2

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=32)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") != std::string::npos);
}

TEST_CASE("兄弟認領 S14：set 側錨點，兩種使用者 set 只有一種被認領，訊息只列沒被認領的",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 函式庫泛型 agent，get 有 8、32，沒有使用者 get。使用者 set p_if#(8)（被 get8
    // 認領）與 p_if#(16)（沒被認領）。get32 只能錨在 set 側，訊息只列 16。
    // 擋的是 else 分支裡 `if (unclaimedUnion.count(t))` 的過濾。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
          class lib_env;
            agent#(8)  a8;
            agent#(32) a32;
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto pre = countSiblingPremises(accesses);
    CHECK(pre.userGets == 0);
    CHECK(pre.libGets == 2);
    CHECK(pre.userSets == 2);
    CHECK(pre.libSets == 0);
    REQUIRE(pre.getLocs.size() == 2);
    CHECK(pre.getLocs[0] == pre.getLocs[1]);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("only set as p_if#(W=16)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") == std::string::npos);
}

TEST_CASE("兄弟認領 S15：後備錨點取沒被認領的 set，不取 kinSetTypes 的第一個",
          "[config_db][CFGDB-001][kin][sibling]") {
    // S10 的寬度改成被認領的使用者 set 依名稱排在前面：get 4、32，使用者 set
    // p_if#(4)（被 get4 認領），函式庫 set p_if#(8)（沒被認領）。kinSetTypes 依名稱
    // 是 [4, 8]，unclaimed 只有 [8]；pickSetAnchorRep 掃 unclaimed 找不到使用者
    // set，要落到後備那一行，回傳 8（函式庫）→ 兩端都沒有使用者來源，不報。
    // 後備若改成 kinSetTypes.front()（4，使用者來源）就會誤報。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v));
            endfunction
          endclass
          class lib_env;
            agent#(4)  a4;
            agent#(32) a32;
            function void w();
              virtual p_if#(8) s8;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(4) s4;
              uvm_config_db#(virtual p_if#(4))::set(null, "", "vif", s4);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto pre = countSiblingPremises(accesses);
    CHECK(pre.userGets == 0);
    CHECK(pre.libGets == 2);
    CHECK(pre.userSets == 1);
    CHECK(pre.libSets == 1);
    REQUIRE(pre.getLocs.size() == 2);
    CHECK(pre.getLocs[0] == pre.getLocs[1]);
    // 型別：get 4、32；set 4（使用者，被認領）、8（函式庫，沒被認領）。只數筆數擋不住
    // 把函式庫 set 改成 4：那時 get32 沒有剩下的 set，根本走不到後備錨點（V7）。
    CHECK(typesOn(accesses, ConfigDbOp::Get, "vif") == Names{"p_if#(W=32)", "p_if#(W=4)"});
    CHECK(typesOn(accesses, ConfigDbOp::Set, "vif") == Names{"p_if#(W=4)", "p_if#(W=8)"});
    CHECK(forcedOn(accesses, "vif") == 0);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("兄弟認領 S16：set 側錨點，兩個位置各剩不同的 set，訊息列兩者聯集",
          "[config_db][CFGDB-001][kin][sibling]") {
    // 函式庫泛型 agent#(W)（L1）具現 8、32；agent2#(W)（L2）具現 16、32。使用者 set
    // p_if#(8)、p_if#(16)，沒有使用者 get，所以 get32 只能錨在 set 側。
    // get32 在 L1 被兄弟 get8 認領 set8，剩 16；在 L2 被兄弟 get16 認領 set16，剩 8。
    // 訊息要列兩者的聯集。若只取第一個非空位置（或交集），會漏掉 16 或 8。
    MixedCompilation compiled{
        R"sv(
        interface p_if #(int W = 8);
        endinterface
        package lib_pkg;
          import uvm_pkg::*;
          class agent #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v)); // L1_GET
            endfunction
          endclass
          class agent2 #(int W = 8);
            function void build();
              virtual p_if#(W) v;
              void'(uvm_config_db#(virtual p_if#(W))::get(null, "", "vif", v)); // L2_GET
            endfunction
          endclass
          class lib_env;
            agent#(8)   a8;
            agent#(32)  a32;
            agent2#(16) b16;
            agent2#(32) b32;
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_writer;
            function void w();
              virtual p_if#(8) s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    // 前提：沒有使用者 get、使用者 set 2 筆；get32 在兩個不同位置，且兩個位置各有兄弟。
    auto pre = countSiblingPremises(accesses);
    CHECK(pre.userGets == 0);
    CHECK(pre.userSets == 2);
    std::vector<slang::SourceLocation> g32Locs;
    for (const auto& a : accesses)
        if (a.op == ConfigDbOp::Get && a.valueType &&
            a.valueType->toString().find("32") != std::string::npos)
            g32Locs.push_back(a.location);
    REQUIRE(g32Locs.size() == 2);
    CHECK(!(g32Locs[0] == g32Locs[1]));
    for (const auto& loc : g32Locs) {
        int atLoc = 0;
        for (const auto& l : pre.getLocs)
            if (l == loc)
                ++atLoc;
        CHECK(atLoc == 2); // get32 加上一個兄弟
    }
    // 前提：兩個位置的兄弟分別是 8 與 16。只數筆數擋不住把 a8 改成別的寬度：
    // 那時 get32 在 L1 沒有兄弟可認領、剩 {8,16}，L2 剩 {8}，聯集照樣是 {8,16}，
    // 本測試就測不到聯集（2026-11-27 冷讀第四輪，mutation P16 實測為綠）。
    std::vector<std::string> sibNames; // 每個 get32 位置上的兄弟型別名
    for (const auto& loc : g32Locs)
        for (const auto& a : accesses)
            if (a.op == ConfigDbOp::Get && a.valueType && a.location == loc &&
                a.valueType->toString().find("32") == std::string::npos)
                sibNames.push_back(a.valueType->toString());
    REQUIRE(sibNames.size() == 2);
    const bool firstIs8 = sibNames[0].find("W=8)") != std::string::npos;
    CHECK(sibNames[firstIs8 ? 0 : 1].find("W=8)") != std::string::npos);
    CHECK(sibNames[firstIs8 ? 1 : 0].find("W=16)") != std::string::npos);

    auto diags = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
    CHECK(diags[0].message.find("p_if#(W=16)") != std::string::npos);
    CHECK(diags[0].message.find("p_if#(W=8)") != std::string::npos);
}

// ---------------------------------------------------------------------------
// related：CFGDB-001 附上「is only set as」列出的 set 呼叫位置
//
// related 只能是既有判定的證據：同族、未被兄弟認領、非 forced 的 set。
// ---------------------------------------------------------------------------

namespace {

struct RelatedRun {
    std::unique_ptr<slang::ast::Compilation> compilation;
    std::vector<ConfigDbAccess> accesses;
    std::vector<Diagnostic> diags;

    explicit RelatedRun(std::string_view code) {
        compilation = compileWithStub(code);
        accesses = collectConfigDbAccesses(*compilation);
        diags = checkConfigDbTypeMismatch(accesses);
    }

    /// location 之後到第一個 ';' 為止的原始碼（用來認出是哪一行呼叫）。
    std::string callText(slang::SourceLocation loc) const {
        std::string_view text = compilation->getSourceManager()->getSourceText(loc.buffer());
        std::string_view rest = text.substr(loc.offset());
        return std::string(rest.substr(0, rest.find(';')));
    }

    bool startsAtConfigDb(slang::SourceLocation loc) const {
        std::string_view text = compilation->getSourceManager()->getSourceText(loc.buffer());
        return loc.offset() < text.size() && text.substr(loc.offset(), 13) == "uvm_config_db";
    }
};

} // namespace

TEST_CASE("related：單一型別不符，指向那個 set", "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              string s;
              uvm_config_db#(int)::set(null, "", "n_items", n);
              void'(uvm_config_db#(string)::get(null, "", "n_items", s));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    const auto& r = run.diags[0].related[0];
    CHECK(r.message == "set as int");
    CHECK(run.startsAtConfigDb(r.location));
    CHECK(run.callText(r.location).find("#(int)::set") != std::string::npos);
}

TEST_CASE("related：兩個不同型別的同族 set，依位置固定排序", "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class derived_b extends base_cfg; endclass
          class my_env;
            function void build();
              derived_a a;
              derived_b b;
              base_cfg  c;
              uvm_config_db#(derived_b)::set(null, "", "k_two", b);
              uvm_config_db#(derived_a)::set(null, "", "k_two", a);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_two", c));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 2);
    CHECK(run.diags[0].related[0].message == "set as derived_b");
    CHECK(run.diags[0].related[1].message == "set as derived_a");
    CHECK(run.startsAtConfigDb(run.diags[0].related[0].location));
    CHECK(run.startsAtConfigDb(run.diags[0].related[1].location));
    CHECK(run.callText(run.diags[0].related[0].location).find("#(derived_b)") !=
          std::string::npos);
    CHECK(run.callText(run.diags[0].related[1].location).find("#(derived_a)") !=
          std::string::npos);
}

TEST_CASE("related：同一型別兩個 set 位置，各一筆", "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class my_env;
            function void build();
              derived_a a;
              base_cfg  c;
              uvm_config_db#(derived_a)::set(null, "", "k_same", a);
              uvm_config_db#(derived_a)::set(null, "x", "k_same", a);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_same", c));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 2);
    CHECK(run.diags[0].related[0].message == "set as derived_a");
    CHECK(run.diags[0].related[1].message == "set as derived_a");
    CHECK(run.callText(run.diags[0].related[0].location).find("null, \"\"") != std::string::npos);
    CHECK(run.callText(run.diags[0].related[1].location).find("null, \"x\"") != std::string::npos);
}

TEST_CASE("related：被兄弟認領的 set 不出現", "[config_db][CFGDB-001][related][sibling]") {
    // 沿用兄弟認領 S2：set p_if#(8) 被 get(8) 認領，只剩 p_if#(16) 在訊息裡。
    std::string code(SiblingAgentDefs);
    code += R"sv(
          class env;
            agent#(8)  a8;
            agent#(32) a32;
            function void w();
              virtual p_if#(8)  s8;
              virtual p_if#(16) s16;
              uvm_config_db#(virtual p_if#(8))::set(null, "", "vif", s8);
              uvm_config_db#(virtual p_if#(16))::set(null, "", "vif", s16);
            endfunction
          endclass
        endpackage
    )sv";
    RelatedRun run(code);
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as p_if#(W=16)");
    CHECK(run.callText(run.diags[0].related[0].location).find("p_if#(16)") != std::string::npos);
}

TEST_CASE("related：不同族的 set 不出現", "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_cfg extends base_cfg; endclass
          class unrelated_c; endclass
          class my_env;
            function void build();
              base_cfg    b;
              unrelated_c u;
              derived_cfg d;
              uvm_config_db#(unrelated_c)::set(null, "", "k_fam", u);
              uvm_config_db#(base_cfg)::set(null, "", "k_fam", b);
              void'(uvm_config_db#(derived_cfg)::get(null, "", "k_fam", d));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as base_cfg");
}

TEST_CASE("related：forced 特化裡的 set 不出現", "[config_db][CFGDB-001][related]") {
    // 沿用「診斷訊息不得列出用參數預設值湊出來的型別」的形狀。
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class cfg_real;     endclass
          class cfg_other extends cfg_real; endclass
          // forced 型別與 get 型別同族但不相符：kin 篩不掉它，只有 forced 分流擋得住。
          class cfg_conjured extends cfg_other; endclass

          class never_used #(type CFG_T = cfg_conjured);
            function void f();
              CFG_T v;
              uvm_config_db#(CFG_T)::set(null, "*", "cfg", v);
            endfunction
          endclass

          class writer;
            function void w();
              cfg_real v;
              uvm_config_db#(cfg_real)::set(null, "*", "cfg", v);
            endfunction
          endclass

          class reader;
            function void r();
              cfg_other v;
              void'(uvm_config_db#(cfg_other)::get(null, "", "cfg", v));
            endfunction
          endclass
        endpackage
    )sv");
    // 前提：確有 forced set 存在，否則這條測不到 forced 路徑。
    CHECK(forcedOn(run.accesses, "cfg") > 0);
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as cfg_real");
    CHECK(run.callText(run.diags[0].related[0].location).find("#(cfg_real)") !=
          std::string::npos);
}

namespace {

/// 函式庫放 get 與 base_cfg 家族，使用者放 set：get 沒有使用者來源，錨點只能落在 set 側。
struct SetAnchoredRun {
    MixedCompilation compiled;
    std::vector<ConfigDbAccess> accesses;
    std::vector<Diagnostic> diags;

    SetAnchoredRun(std::string_view libraryCode, std::string_view userCode)
        : compiled(libraryCode, userCode) {
        accesses = collectConfigDbAccesses(*compiled.compilation);
        diags = checkConfigDbTypeMismatch(accesses);
    }

    std::string callText(slang::SourceLocation loc) const {
        std::string_view text = compiled.sourceManager.getSourceText(loc.buffer());
        std::string_view rest = text.substr(loc.offset());
        return std::string(rest.substr(0, rest.find(';')));
    }
};

} // namespace

TEST_CASE("related：錨在 set 側時不指向診斷自己的位置（有其他 set 時只列其他的）",
          "[config_db][CFGDB-001][related]") {
    SetAnchoredRun run(
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class lib_code;
            function void go();
              derived_a a;
              base_cfg  b;
              uvm_config_db#(derived_a)::set(null, "", "k_self", a);
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_self", b));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          import lib_pkg::*;
          class derived_b extends base_cfg; endclass
          class user_code;
            function void go();
              derived_b u;
              uvm_config_db#(derived_b)::set(null, "", "k_self", u);
            endfunction
          endclass
        endpackage
        )sv");
    // 前提：get 只在函式庫，所以錨點落在使用者的 set（診斷位置在使用者程式碼）。
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.compiled.isUserLocation(run.diags[0].location));
    REQUIRE(run.callText(run.diags[0].location).find("#(derived_b)") != std::string::npos);
    // related 只剩函式庫那筆 set；使用者那筆就是診斷本身，不重複指向。
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as derived_a (library code)");
    CHECK(run.diags[0].related[0].location != run.diags[0].location);
}

TEST_CASE("related：錨在 set 側、巨集本體兩個型別同一位置，related 不指向自己",
          "[config_db][CFGDB-001][related]") {
    SetAnchoredRun run(
        R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class derived_b extends base_cfg; endclass
          class lib_code;
            function void go();
              base_cfg b;
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_mac", b));
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package user_pkg;
          import uvm_pkg::*;
          import lib_pkg::*;
          `define SETK(T, v) uvm_config_db#(T)::set(null, "", "k_mac", v);
          class user_code;
            function void go();
              derived_a a;
              derived_b b;
              `SETK(derived_a, a)
              `SETK(derived_b, b)
            endfunction
          endclass
        endpackage
        )sv");
    // 前提：兩處展開各收到一筆 set、位置相同（解回巨集本體），而且就是診斷的位置。
    std::vector<const ConfigDbAccess*> sets;
    for (const auto& a : run.accesses)
        if (a.op == ConfigDbOp::Set && a.fieldName && *a.fieldName == "k_mac")
            sets.push_back(&a);
    REQUIRE(sets.size() == 2);
    REQUIRE(sets[0]->location == sets[1]->location);
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].location == sets[0]->location);
    CHECK(run.diags[0].related.empty());
}

TEST_CASE("related：同一位置的兩個不同型別併成一筆，名稱以 ', ' 連接",
          "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_b extends base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class gen #(type T = derived_b);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "", "k_gen", v);
            endfunction
          endclass
          class my_env;
            gen#(derived_b) gb;
            gen#(derived_a) ga;
            function void build();
              base_cfg c;
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_gen", c));
            endfunction
          endclass
        endpackage
    )sv");
    // 前提：同一行 set 被兩個特化各收一筆，位置相同、型別不同。
    std::vector<const ConfigDbAccess*> sets;
    for (const auto& a : run.accesses)
        if (a.op == ConfigDbOp::Set && a.fieldName && *a.fieldName == "k_gen")
            sets.push_back(&a);
    REQUIRE(sets.size() == 2);
    REQUIRE(sets[0]->location == sets[1]->location);
    REQUIRE(sets[0]->valueType != sets[1]->valueType);
    // 前提：derived_b 的型別指標比 derived_a 小，與顯示順序相反。分組內的型別
    // 來自以指標排序的 kinSetTypes，所以拿掉 related 分組裡的 std::sort，訊息
    // 會變成 "derived_b, derived_a"。前提不成立時這條測試就鑑別不到那個排序。
    const slang::ast::Type* typeA = nullptr;
    const slang::ast::Type* typeB = nullptr;
    for (const ConfigDbAccess* s : sets) {
        // valueType 是型別參數 T 的別名，toString 印的是別名；比 canonical 的名稱。
        const std::string name = s->valueType->getCanonicalType().toString();
        (name.ends_with("derived_a") ? typeA : typeB) = s->valueType;
    }
    REQUIRE(typeA);
    REQUIRE(typeB);
    REQUIRE(std::less<const slang::ast::Type*>{}(typeB, typeA));
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as derived_a, derived_b");
}

TEST_CASE("related：同一位置、同一型別名出現多次，訊息不重複型別名",
          "[config_db][CFGDB-001][related]") {
    RelatedRun run(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          `define SETK(i) uvm_config_db#(derived_a)::set(null, i, "k_dup", a);
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class my_env;
            function void build();
              derived_a a;
              base_cfg  c;
              `SETK("x")
              `SETK("y")
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_dup", c));
            endfunction
          endclass
        endpackage
    )sv");
    // 前提：同一個巨集用兩次（inst 引數不同），收成兩筆位置相同、型別相同的 set。
    std::vector<const ConfigDbAccess*> sets;
    for (const auto& a : run.accesses)
        if (a.op == ConfigDbOp::Set && a.fieldName && *a.fieldName == "k_dup")
            sets.push_back(&a);
    REQUIRE(sets.size() == 2);
    REQUIRE(sets[0]->location == sets[1]->location);
    REQUIRE(sets[0]->valueType == sets[1]->valueType);
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 1);
    CHECK(run.diags[0].related[0].message == "set as derived_a");
}

TEST_CASE("related：上限 10 筆，且是排序後的前 10", "[config_db][CFGDB-001][related]") {
    std::string code = R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class my_env;
            function void build();
              derived_a a;
              base_cfg  c;
    )sv";
    for (int i = 0; i < 12; ++i)
        code += "              uvm_config_db#(derived_a)::set(null, \"p" + std::to_string(i) +
                "\", \"k_many\", a);\n";
    code += R"sv(
              void'(uvm_config_db#(base_cfg)::get(null, "", "k_many", c));
            endfunction
          endclass
        endpackage
    )sv";
    RelatedRun run(code);
    // 前提：12 個 set 位置。
    std::vector<slang::SourceLocation> setLocs;
    for (const auto& a : run.accesses)
        if (a.op == ConfigDbOp::Set)
            setLocs.push_back(a.location);
    REQUIRE(setLocs.size() == 12);
    std::sort(setLocs.begin(), setLocs.end(),
              [](slang::SourceLocation x, slang::SourceLocation y) {
                  return x.offset() < y.offset();
              });
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].related.size() == 10);
    for (std::size_t i = 0; i < 10; ++i)
        CHECK(run.diags[0].related[i].location == setLocs[i]);
}

TEST_CASE("related：巨集以形式參數同時展開成 set 與 get，錨在 get 側時 related 不指向自己",
          "[config_db][CFGDB-001][related]") {
    // 2026-12-02 冷讀第三輪的探針轉正：`OP` 換成 set 與 get 各展開一次，兩筆呼叫的
    // 位置都是巨集本體裡的 uvm_config_db，彼此相等。診斷錨在 get，related 的候選
    // 只有那筆 set，而它就在診斷本身的位置，所以要被跳過。
    RelatedRun run(R"sv(
        `define CFG(OP, T, V) uvm_config_db#(T)::OP(null, "", "k_probe", V)
        package my_pkg;
          import uvm_pkg::*;
          class base_cfg; endclass
          class derived_a extends base_cfg; endclass
          class my_env;
            function void build();
              derived_a a;
              base_cfg c;
              `CFG(set, derived_a, a);
              void'(`CFG(get, base_cfg, c));
            endfunction
          endclass
        endpackage
    )sv");
    const ConfigDbAccess* get = nullptr;
    const ConfigDbAccess* set = nullptr;
    for (const auto& a : run.accesses)
        if (a.fieldName && *a.fieldName == "k_probe")
            (a.op == ConfigDbOp::Get ? get : set) = &a;
    REQUIRE(get);
    REQUIRE(set);
    REQUIRE(get->location == set->location);
    REQUIRE(run.diags.size() == 1);
    REQUIRE(run.diags[0].location == get->location);
    CHECK(run.diags[0].related.empty());
}

TEST_CASE("related：其他檢查的診斷 related 為空", "[config_db][CFGDB-003][related]") {
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "", "n", n));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);
    auto diags = checkConfigDbGetReturnIgnored(accesses);
    REQUIRE_FALSE(diags.empty());
    for (const auto& d : diags)
        CHECK(d.related.empty());
}

TEST_CASE("參數未解析的 virtual interface 不參與比對", "[config_db][CFGDB-001][precision]") {
    // 型別引數指到沒送進編譯的 package：virtual ifc2#(missing_pkg::t) 的 T 是 error。
    // 不知道就不下判斷，不能拿去跟 set 的型別比（會誤報 CFGDB-001）。
    // 這條測試會有編譯錯誤；問的是「有編譯錯誤時我們會不會亂報」。
    auto diags = analyze(R"sv(
        interface ifc2 #(type T = int);
        endinterface
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual ifc2#(int) s;
              virtual ifc2#(missing_pkg::t) g;
              uvm_config_db#(virtual ifc2#(int))::set(null, "", "vif_e", s);
              void'(uvm_config_db#(virtual ifc2#(missing_pkg::t))::get(null, "", "vif_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("值參數沒有值的 virtual interface 不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        interface pifc #(int W = 8);
        endinterface
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual pifc#(8) s;
              virtual pifc#(DOES_NOT_EXIST) g;
              uvm_config_db#(virtual pifc#(8))::set(null, "", "vif_v", s);
              void'(uvm_config_db#(virtual pifc#(DOES_NOT_EXIST))::get(null, "", "vif_v", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("元素未解析的 queue 不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef wrap#(missing_pkg::t) bad_q_t[$];
            function void build();
              bad_q_t b;
              int g;
              uvm_config_db#(bad_q_t)::set(null, "", "q_e", b);
              void'(uvm_config_db#(int)::get(null, "", "q_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("回歸：已解析的 virtual interface 與 queue 照常比對", "[config_db][CFGDB-001][precision]") {
    // 參數已給值的 virtual interface：同一 interface 不同參數化，照報。
    auto d1 = analyze(R"sv(
        interface rifc #(int W = 8);
        endinterface
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual rifc#(8)  s;
              virtual rifc#(16) g;
              uvm_config_db#(virtual rifc#(8))::set(null, "", "vif_r", s);
              void'(uvm_config_db#(virtual rifc#(16))::get(null, "", "vif_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(d1.size() == 1);
    CHECK(d1[0].code == "CFGDB-001");

    // 元素已解析的 queue：型別不合照報。
    auto d2 = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int q[$];
              string g;
              uvm_config_db#(int[$])::set(null, "", "q_r", q);
              void'(uvm_config_db#(string)::get(null, "", "q_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(d2.size() == 1);
    CHECK(d2[0].code == "CFGDB-001");
}

TEST_CASE("元素未解析的動態陣列不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef wrap#(missing_pkg::t) bad_d_t[];
            function void build();
              bad_d_t b;
              int g;
              uvm_config_db#(bad_d_t)::set(null, "", "d_e", b);
              void'(uvm_config_db#(int)::get(null, "", "d_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("元素未解析的關聯陣列不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef wrap#(missing_pkg::t) bad_a_t[int];
            function void build();
              bad_a_t b;
              int g;
              uvm_config_db#(bad_a_t)::set(null, "", "a_e", b);
              void'(uvm_config_db#(int)::get(null, "", "a_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("index 型別未解析的關聯陣列不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef wrap#(missing_pkg::t) idx_t;
            typedef int bad_i_t[idx_t];
            function void build();
              bad_i_t b;
              int g;
              uvm_config_db#(bad_i_t)::set(null, "", "i_e", b);
              void'(uvm_config_db#(int)::get(null, "", "i_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("回歸：wildcard 關聯陣列 int[*] 照常比對", "[config_db][CFGDB-001][precision]") {
    // 守 isUnresolvedType 對 aa.indexType 的 null guard。
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            typedef int w_t[*];
            function void build();
              w_t s;
              string g;
              uvm_config_db#(w_t)::set(null, "", "w_r", s);
              void'(uvm_config_db#(string)::get(null, "", "w_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("回歸：帶 parameter type 與 localparam 的 virtual interface 照常比對",
          "[config_db][CFGDB-001][precision]") {
    // 不帶 #() 與帶 #(.T(int)) 兩種寫法都是已解析，型別不合時照報。
    auto d1 = analyze(R"sv(
        interface pifc2 #(parameter type T = int, int W = 8);
          localparam int X = W*2;
        endinterface
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual pifc2 s;
              string g;
              uvm_config_db#(virtual pifc2)::set(null, "", "vif_p", s);
              void'(uvm_config_db#(string)::get(null, "", "vif_p", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(d1.size() == 1);
    CHECK(d1[0].code == "CFGDB-001");

    auto d2 = analyze(R"sv(
        interface pifc3 #(parameter type T = int, int W = 8);
          localparam int X = W*2;
        endinterface
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              virtual pifc3#(.T(int)) s;
              string g;
              uvm_config_db#(virtual pifc3#(.T(int)))::set(null, "", "vif_q", s);
              void'(uvm_config_db#(string)::get(null, "", "vif_q", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(d2.size() == 1);
    CHECK(d2[0].code == "CFGDB-001");
}

TEST_CASE("成員未解析的 unpacked struct 不參與比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef struct { wrap#(missing_pkg::t) x; } bad_s_t;
            function void build();
              bad_s_t b;
              int g;
              uvm_config_db#(bad_s_t)::set(null, "", "s_e", b);
              void'(uvm_config_db#(int)::get(null, "", "s_e", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("回歸：成員都已解析的 unpacked struct 照常比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef struct { wrap#(int) x; int y; } ok_s_t;
            function void build();
              ok_s_t s;
              string g;
              uvm_config_db#(ok_s_t)::set(null, "", "s_r", s);
              void'(uvm_config_db#(string)::get(null, "", "s_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("成員未解析的 unpacked struct 不參與比對——被污染的成員在中間",
          "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class my_env;
            typedef struct { int a; wrap#(missing_pkg::t) x; int z; } bad_s_t;
            function void build();
              bad_s_t b;
              int g;
              uvm_config_db#(bad_s_t)::set(null, "", "s_m", b);
              void'(uvm_config_db#(int)::get(null, "", "s_m", g));
            endfunction
          endclass
        endpackage
    )sv");
    CHECK(diags.empty());
}

TEST_CASE("回歸：已解析的動態陣列照常比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            typedef int ok_d_t[];
            function void build();
              ok_d_t d;
              string g;
              uvm_config_db#(ok_d_t)::set(null, "", "d_r", d);
              void'(uvm_config_db#(string)::get(null, "", "d_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("回歸：已解析的 fixed unpacked array 照常比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            typedef int ok_a_t[4];
            function void build();
              ok_a_t a;
              string g;
              uvm_config_db#(ok_a_t)::set(null, "", "a_r", a);
              void'(uvm_config_db#(string)::get(null, "", "a_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}

TEST_CASE("回歸：已解析的關聯陣列照常比對", "[config_db][CFGDB-001][precision]") {
    auto diags = analyze(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            typedef int ok_aa_t[string];
            function void build();
              ok_aa_t m;
              string g;
              uvm_config_db#(ok_aa_t)::set(null, "", "aa_r", m);
              void'(uvm_config_db#(string)::get(null, "", "aa_r", g));
            endfunction
          endclass
        endpackage
    )sv");
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-001");
}
