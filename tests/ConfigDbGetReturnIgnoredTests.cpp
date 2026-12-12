// CFGDB-003（uvm_config_db::get 的回傳值被丟棄）。
// 規格：docs/log/2026-09-20.md「## 規格」一節（S1–S4）。
//
// get() 回傳 bit：沒設定時回 0，值不變。`void'(get(...))` 或裸呼叫 `get(...);`
// 把這個回傳值丟掉，等於放棄「有沒有設定成功」的唯一訊號——沒設定會被當成
// 0/null，錯誤點離現場很遠。

#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbGetReturnIgnored.h"
#include "model/ConfigDbCollector.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

std::vector<Diagnostic> getReturnIgnored(std::string_view userCode) {
    auto compilation = compileWithStub(userCode);
    return checkConfigDbGetReturnIgnored(collectConfigDbAccesses(*compilation));
}

/// 把一段 class body 包成可編譯的 package，簽章與 ConfigDbWildcardTests.cpp
/// 的 inPackage 相同。
std::string inPackage(std::string_view body) {
    return "package my_pkg;\n  import uvm_pkg::*;\n  class my_env;\n    function void build();\n"
           "      int n;\n" +
           std::string(body) + "\n    endfunction\n  endclass\nendpackage\n";
}

} // namespace

TEST_CASE("CFGDB-003：void'(get(...)) 要報", "[config_db][CFGDB-003]") {
    auto diags =
        getReturnIgnored(inPackage(R"sv(      void'(uvm_config_db#(int)::get(null, "", "n", n));)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-003");
    CHECK(diags[0].severity == Severity::Warning);
}

TEST_CASE("CFGDB-003：裸呼叫 get(...); 要報", "[config_db][CFGDB-003]") {
    auto diags = getReturnIgnored(inPackage(R"sv(      uvm_config_db#(int)::get(null, "", "n", n);)sv"));

    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-003");
}

TEST_CASE("CFGDB-003：if (!get(...)) 不報", "[config_db][CFGDB-003]") {
    auto diags = getReturnIgnored(
        inPackage(R"sv(      if (!uvm_config_db#(int)::get(null, "", "n", n)) n = 0;)sv"));

    CHECK(diags.empty());
}

TEST_CASE("CFGDB-003：x = get(...) 不報", "[config_db][CFGDB-003]") {
    auto diags = getReturnIgnored(inPackage(R"sv(
      bit ok;
      ok = uvm_config_db#(int)::get(null, "", "n", n);)sv"));

    CHECK(diags.empty());
}

TEST_CASE("CFGDB-003：set(...) 一筆都不報（守的是檢查層的 op 過濾，不是 NotApplicable 分類本身）",
          "[config_db][CFGDB-003]") {
    // checkConfigDbGetReturnIgnored 一進迴圈就 `if (access.op != ConfigDbOp::Get) continue;`，
    // set 呼叫根本沒被看到 returnValueUse 分支——這條測試守的是那道 op 過濾，
    // 「set 的 returnValueUse 真的是 NotApplicable」由下面直接走收集器的測試守著。
    auto diags = getReturnIgnored(inPackage(R"sv(      uvm_config_db#(int)::set(null, "", "n", n);)sv"));

    CHECK(diags.empty());
}

TEST_CASE("CFGDB-003：void'(f(g())) 形狀，內層的 get 不報（只認直接子運算式）",
          "[config_db][CFGDB-003]") {
    // f() 是使用者自訂 function，接住 get 的回傳值當引數傳出去——那是「有被用」，
    // 不是丟棄。get 只是 f() 呼叫運算式樹裡的**孫節點**，不是 ExpressionStatement
    // 的直接子運算式。
    auto diags = getReturnIgnored(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function bit f(bit x);
              return x;
            endfunction
            function void build();
              int n;
              void'(f(uvm_config_db#(int)::get(null, "", "n", n)));
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(diags.empty());
}

TEST_CASE("CFGDB-003：函式庫來源的 void'(get(...)) 不報", "[config_db][CFGDB-003]") {
    MixedCompilation compiled(R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_env;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "", "n", n));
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
              void'(uvm_config_db#(int)::get(null, "", "user_n", n));
            endfunction
          endclass
        endpackage
    )sv");

    auto diags = checkConfigDbGetReturnIgnored(collectConfigDbAccesses(*compiled.compilation));

    REQUIRE(diags.size() == 1);
    CHECK(compiled.isUserLocation(diags[0].location));
}

TEST_CASE("CFGDB-003：forced 特化裡的 void'(get(...)) 不報", "[config_db][CFGDB-003]") {
    // dead_c 沒有任何人具現過——強迫走訪出的這一行永遠不會執行，
    // 與 CFGDB-001 對 get 整筆略過同一個理由（決策 24）。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class dead_c #(type T = int);
            function void f();
              T v;
              void'(uvm_config_db#(int)::get(null, "", "f", v));
            endfunction
          endclass
        endpackage
    )sv");
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    REQUIRE(accesses[0].fromForcedSpecialization);

    CHECK(checkConfigDbGetReturnIgnored(accesses).empty());
}

TEST_CASE("CFGDB-003：引數個數錯誤的 void'(get(...)) 標成 Unknown（決策 35）",
          "[config_db][CFGDB-003]") {
    // slang 的 CallExpression::fromArgs 在引數綁定失敗時把整個 CallExpression 包進
    // InvalidExpression（見 ConfigDbCollector.cpp 的註解），內層真正
    // ExpressionStatement 的 .syntax 永遠是 null。若收集器沒解開這層 wrapper，
    // 位址比對會失敗，導致整筆被誤標成 Used（漏報）——這條測試直接走收集器，
    // 繞過 checkConfigDbGetReturnIgnored 只看 Get 的過濾，斷言標記本身正確。
    auto compilation = compileWithStub(
        inPackage(R"sv(      void'(uvm_config_db#(int)::get("only_one_arg"));)sv"));
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].returnValueUse == ReturnValueUse::Unknown);
}

TEST_CASE("CFGDB-003：引數個數錯誤的裸呼叫 get(...); 標成 Unknown（決策 35）",
          "[config_db][CFGDB-003]") {
    auto compilation =
        compileWithStub(inPackage(R"sv(      uvm_config_db#(int)::get("only_one_arg");)sv"));
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].returnValueUse == ReturnValueUse::Unknown);
}

TEST_CASE("CFGDB-003：set(...) 的 returnValueUse 是 NotApplicable（不是靠 op 過濾守住）",
          "[config_db][CFGDB-003]") {
    // 上面「set(...) 一筆都不報」那條走的是 checkConfigDbGetReturnIgnored，它一進迴圈
    // 就 `if (access.op != ConfigDbOp::Get) continue;`——set 根本沒被檢查到
    // returnValueUse 分支，那條測試守的是「op 過濾」，不是「NotApplicable 這個分類
    // 本身算對」。這裡直接走收集器，繞過檢查層，斷言分類本身。
    auto compilation =
        compileWithStub(inPackage(R"sv(      uvm_config_db#(int)::set(null, "", "n", n);)sv"));
    auto accesses = collectConfigDbAccesses(*compilation);

    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].returnValueUse == ReturnValueUse::NotApplicable);
}

TEST_CASE("CFGDB-003：去重 —— 同一位置不會出現兩種標記", "[config_db][CFGDB-003]") {
    // 同一個 (location, op, type, field, inst) 鍵在兩個不同 module 實例裡被走訪
    // 兩次，AccessKey 不含 returnValueUse——如果標記推導不是純粹依賴語句形狀，
    // 兩次走訪可能給出不同的標記，而 dedup 會靜默保留先到的那一次。這條測試釘住
    // S2 的推論：同一處原始碼、任何走訪順序，標記都必須一致，因此永遠只收一筆
    // 而且該報。
    auto diags = getReturnIgnored(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env #(int ID = 0);
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "", "n", n));
            endfunction
          endclass
        endpackage

        module tb;
          import my_pkg::*;
          my_env#(0) a;
          my_env#(1) b;
        endmodule
    )sv");

    // 兩個實例的 get 呼叫落在**同一行原始碼**（同一個泛型 class body），
    // 依存取層的去重規則（AccessKey 以位置為鍵）收斂成一筆。
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == "CFGDB-003");
}
