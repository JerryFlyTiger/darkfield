// 走訪範圍：module / interface / program 內的 config_db 呼叫。
//
// 為什麼獨立成一檔：M1 的 collector 只走 compilation unit 與 getPackages()，
// **module 內的呼叫一筆都收不到**。45 個單元測試、五輪冷讀、28 條 mutation
// 都沒碰到它——因為那些驗的是「我們對 config_db 形狀的理解」，而缺口在走訪
// 範圍本身。這一檔守的就是走訪範圍，斷言全部以「收到幾筆」表述。
//
// 缺口的實證與嚴重性見 docs/log/2026-09-09.md 與
// tests/fixtures/config_db/README.md。

#include <algorithm>
#include <stdexcept>
#include <optional>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbTypeMismatch.h"
#include "model/ConfigDbCollector.h"
#include "slang/ast/Compilation.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/ast/types/Type.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

/// 指定 field 的呼叫共幾筆。**斷言用「幾筆」而不是「有沒有」**：去重寫錯時
/// 「有沒有」照樣成立，分不出收 1 筆與收 N 筆。
int countByField(const std::vector<ConfigDbAccess>& accesses, std::string_view field) {
    return static_cast<int>(std::count_if(accesses.begin(), accesses.end(),
                                          [&](const ConfigDbAccess& a) {
                                              return a.fieldName && *a.fieldName == field;
                                          }));
}

/// 指定 field 的所有呼叫，其 T **解完別名**後的字串形式（排序後）。
///
/// 一定要解別名：型別參數 T 的 toString() 是宣告端的名字（"sub.T"），int 與 byte
/// 兩個特化印出來一模一樣，用它比對等於什麼都沒驗到。CFGDB-001 本身比的是
/// Type::isMatching（ConfigDbTypeMismatch.cpp:131），那是解過別名的。
std::vector<std::string> typeNamesByField(const std::vector<ConfigDbAccess>& accesses,
                                          std::string_view field) {
    std::vector<std::string> names;
    for (const auto& access : accesses) {
        if (access.fieldName && *access.fieldName == field && access.valueType)
            names.push_back(access.valueType->getCanonicalType().toString());
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// 指定 field 的第一筆呼叫，找不到回 nullptr。
const ConfigDbAccess* findByField(const std::vector<ConfigDbAccess>& accesses,
                                  std::string_view field) {
    auto it = std::find_if(accesses.begin(), accesses.end(), [&](const ConfigDbAccess& a) {
        return a.fieldName && *a.fieldName == field;
    });
    return it == accesses.end() ? nullptr : &*it;
}

} // namespace

// ---------------------------------------------------------------------------
// 基本能力：module 內的呼叫要收得到
// ---------------------------------------------------------------------------

TEST_CASE("module 內 initial 塊的 set 與 class 的 get 都收得到", "[config_db][collector][module_scope]") {
    // 這是真實 testbench 最常見的形狀：頂層 module 的 initial 裡 set，
    // component 的 build_phase 裡 get。M1 對這個形狀是零命中。
    auto compilation = compileWithStub(R"sv(
        module tb;
          import uvm_pkg::*;

          class my_env;
            function void build();
              int n;
              void'(uvm_config_db#(int)::get(null, "", "n_items", n));
            endfunction
          endclass

          initial begin
            bit b;
            uvm_config_db#(bit)::set(null, "*", "n_items", b);
          end
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);

    CHECK(countByField(accesses, "n_items") == 2);

    auto diagnostics = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "CFGDB-001");
    CHECK(diagnostics[0].message.find("n_items") != std::string::npos);
}

TEST_CASE("巢狀實例化底下的呼叫也收得到", "[config_db][collector][module_scope]") {
    // 走訪必須遞迴進 instance body，而不是只看頂層那一層。
    auto compilation = compileWithStub(R"sv(
        module leaf;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "deep_key", n);
          end
        endmodule

        module mid;
          leaf u_leaf();
        endmodule

        module tb;
          mid u_mid();
        endmodule
    )sv");

    CHECK(countByField(collectConfigDbAccesses(*compilation), "deep_key") == 1);
}

TEST_CASE("interface 與 program 內的呼叫也收得到", "[config_db][collector][module_scope]") {
    // interface 是 virtual interface 慣用法的另一半；program 是 testbench 的
    // 另一種容器。兩者在 slang 都走 InstanceSymbol，不該只支援 module。
    auto compilation = compileWithStub(R"sv(
        interface my_if;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "if_key", n);
          end
        endinterface

        program my_prog;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "prog_key", n);
          end
        endprogram

        module tb;
          my_if   u_if();
          my_prog u_prog();
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    CHECK(countByField(accesses, "if_key") == 1);
    CHECK(countByField(accesses, "prog_key") == 1);
}

// ---------------------------------------------------------------------------
// 去重：一處原始碼一筆，除非特化不同
// ---------------------------------------------------------------------------

TEST_CASE("同一 module 實例化兩次時，同一處呼叫只收一筆", "[config_db][collector][module_scope]") {
    // 收兩筆的後果不只是難看：CFGDB-001 會把同一行拿去跟自己比，並在報告裡
    // 重複列出同一個位置。
    auto compilation = compileWithStub(R"sv(
        module sub;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "shared_key", n);
          end
        endmodule

        module tb;
          sub u0();
          sub u1();
        endmodule
    )sv");

    CHECK(countByField(collectConfigDbAccesses(*compilation), "shared_key") == 1);
}

TEST_CASE("同一 module 的不同參數特化各收一筆", "[config_db][collector][module_scope]") {
    // 去重的依據必須是 slang 的 canonical instance body，**不能是原始碼位置**：
    // 參數不同時 T 就不同，兩筆是不同的事實，合併會漏報型別不匹配。
    auto compilation = compileWithStub(R"sv(
        module sub #(parameter type T = int);
          import uvm_pkg::*;
          initial begin
            T v;
            uvm_config_db#(T)::set(null, "*", "param_key", v);
          end
        endmodule

        module tb;
          sub #(.T(int))  u0();
          sub #(.T(byte)) u1();
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(countByField(accesses, "param_key") == 2);
    CHECK(typeNamesByField(accesses, "param_key") == std::vector<std::string>{"byte", "int"});
}

TEST_CASE("package 內的呼叫不因加入 module 走訪而被重複收集",
          "[config_db][collector][module_scope]") {
    // 迴歸守衛：module 走訪是「加上去」的路徑，既有的 package / compilation
    // unit 路徑必須維持恰好一筆。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "*", "pkg_key", n);
            endfunction
          endclass
        endpackage

        module tb;
          import my_pkg::*;
          my_env e;
          initial e = new();
        endmodule
    )sv");

    CHECK(countByField(collectConfigDbAccesses(*compilation), "pkg_key") == 1);
}

TEST_CASE("沒有任何 module 時走訪仍正常退化", "[config_db][collector][module_scope]") {
    // 規格 §3.1：testbench 檔案常不在任何 top 之下。加入 getRoot() 之後這條
    // 不能反過來壞掉。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "*", "no_top_key", n);
            endfunction
          endclass
        endpackage
    )sv");

    CHECK(countByField(collectConfigDbAccesses(*compilation), "no_top_key") == 1);
}

TEST_CASE("同一巨集被叫兩次、折疊後的字串引數不同時各收一筆",
          "[config_db][collector][module_scope]") {
    // 去重鍵含 fieldName 的理由。**位置在這裡分不出兩筆**：巨集展開後
    // getFullyOriginalLoc 解回的是巨集**本體**裡 uvm_config_db 那個 token 的位置
    // （既有測試「巨集展開後的位置要解回實際寫下程式碼的檔案」驗過這件事），
    // 同一個巨集的兩次呼叫因此共用同一個位置、同一個 T、同一個 instName。
    //
    // 這條是 mutation 驅動補上的：把 fieldName 從去重鍵拿掉，原本 54 條測試
    // 無一失敗 —— 而那個 mutation 精確重現了「兩個不同的鍵被併成一筆」的缺陷。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
          `define SET_FIELD(F, VAL) uvm_config_db#(int)::set(null, "", F, VAL)
          `define SET_INST(I, VAL) uvm_config_db#(int)::set(null, I, "same_field", VAL)
          class my_env;
            function void build();
              int n;
              `SET_FIELD("first", n);
              `SET_FIELD("second", n);
              `SET_INST("agent0", n);
              `SET_INST("agent1", n);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 4);

    // 前提：同一個巨集的兩次呼叫確實落在同一個位置，否則這條測試守的是位置，
    // 不是 fieldName / instName。前提不成立時整條的意義就變了。
    CHECK(countByField(accesses, "first") == 1);
    CHECK(countByField(accesses, "second") == 1);
    REQUIRE(findByField(accesses, "first") != nullptr);
    REQUIRE(findByField(accesses, "second") != nullptr);
    CHECK(findByField(accesses, "first")->location == findByField(accesses, "second")->location);

    // instName 同理：同一位置、同一 field、同一 T，只有 inst_name 不同。
    CHECK(countByField(accesses, "same_field") == 2);
    std::vector<std::string> instNames;
    for (const auto& access : accesses) {
        if (access.fieldName && *access.fieldName == "same_field" && access.instName)
            instNames.push_back(*access.instName);
    }
    std::sort(instNames.begin(), instNames.end());
    CHECK(instNames == std::vector<std::string>{"agent0", "agent1"});
}

// ---------------------------------------------------------------------------
// 契約與已知死角：把只寫在註解裡的性質變成會跑的斷言
// ---------------------------------------------------------------------------

TEST_CASE("收集之後 compilation 已 finalize，再加 syntax tree 會丟例外",
          "[config_db][collector][module_scope]") {
    // collectConfigDbAccesses 走 getRoot()，那會 finalize 整個 compilation
    // （Compilation.h:344-349）。這條把「syntax tree 要先加完」這個呼叫端契約
    // 從註解變成斷言 —— 之後有人加新的呼叫端（例如 LSP 出口）踩到順序時，
    // 失敗形式是丟例外，不是靜默少收。
    auto compilation = compileWithStub(R"sv(
        package my_pkg;
          import uvm_pkg::*;
        endpackage
    )sv");

    collectConfigDbAccesses(*compilation);

    // 用 CHECK_THROWS_AS 而不是 CHECK_THROWS：後者任何例外都算數，日後某條
    // 不相關的路徑改丟別的例外時會靜默地照樣綠。
    // finalized 分支丟的是 std::logic_error（Compilation.cpp:166-173）。
    CHECK_THROWS_AS(compilation->addSyntaxTree(slang::syntax::SyntaxTree::fromText(
                        "module later; endmodule\n", std::string_view("later.sv"))),
                    std::logic_error);
}

TEST_CASE("已知死角：參數無預設值又未被實例化的 module 收不到", "[config_db][collector][module_scope]") {
    // slang 的 auto-top 偵測要求所有參數都有預設值（Compilation.cpp:319-331 的
    // isValidTop），因此這個 module 不會成為 top，body 從不具現，呼叫收不到。
    //
    // 這條斷言的是**目前的限制**，不是期望的行為。它變紅代表 slang 升級後行為
    // 改了（多半是變好），到時候把它改成 == 1 並更新 ConfigDbCollector.h 的註解。
    // 正對照不可省：只斷言 == 0 的話，走訪整個壞掉時這條照樣綠 —— 那就不是
    // 防線，只是重述現況。有預設值的那個 module 必須同時收得到。
    auto compilation = compileWithStub(R"sv(
        module needs_param #(parameter int WIDTH);
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "blind_spot_key", n);
          end
        endmodule

        module has_default #(parameter int WIDTH = 8);
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "control_key", n);
          end
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    CHECK(countByField(accesses, "blind_spot_key") == 0);
    CHECK(countByField(accesses, "control_key") == 1);
}

TEST_CASE("已知死角：沒有任何 module 包住的 bare interface 收不到",
          "[config_db][collector][module_scope]") {
    // interface 永遠不會單獨成為 top（Compilation.cpp:360-361 只挑 Module /
    // Program，與 LRM 一致）。同上：斷言的是限制，變紅代表上游行為改了。
    //
    // 對照組是上面「interface 與 program 內的呼叫也收得到」—— 那裡有 module 把
    // interface 實例化，就收得到。差別只在有沒有人實例化它。
    auto compilation = compileWithStub(R"sv(
        interface lonely_if;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "lonely_key", n);
          end
        endinterface

        // 同一份程式碼裡的正對照：被 module 實例化的 interface 收得到。
        interface used_if;
          import uvm_pkg::*;
          initial begin
            int n;
            uvm_config_db#(int)::set(null, "*", "used_key", n);
          end
        endinterface

        module tb;
          used_if u_if();
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    CHECK(countByField(accesses, "lonely_key") == 0);
    CHECK(countByField(accesses, "used_key") == 1);
}

// ---------------------------------------------------------------------------
// fixture 對照組：真實 UVM，兩檔內容等價、只差程式碼放在哪裡
// ---------------------------------------------------------------------------

namespace {

/// fixture 檔裡使用者來源的呼叫筆數。
int userAccessCount(const std::vector<ConfigDbAccess>& accesses) {
    return static_cast<int>(std::count_if(
        accesses.begin(), accesses.end(),
        [](const ConfigDbAccess& a) { return a.origin == SourceOrigin::User; }));
}

} // namespace

TEST_CASE("fixture：class 在 package 內時收到兩筆並報 CFGDB-001",
          "[real_uvm][module_scope][CFGDB-001]") {
    RealUvmCompilation compiled(RealUvmCompilation::FromFile{},
                                fixtureDir() / "config_db" / "package_scope_tb.sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    CHECK(userAccessCount(accesses) == 2);

    auto diagnostics = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "CFGDB-001");
    CHECK(diagnostics[0].message.find("num_agents") != std::string::npos);
    // 錨點必須落在 fixture 檔裡，不能指到 UVM 的原始碼。
    CHECK(compiled.isUserLocation(diagnostics[0].location));
}

TEST_CASE("fixture：class 在 module 內時同樣收到兩筆並報 CFGDB-001",
          "[real_uvm][module_scope][CFGDB-001]") {
    // 這一條就是 2026-09-09 端到端實測抓到的缺口：同樣的型別不匹配，只因為
    // 寫在 module 內就完全看不到。兩個 fixture 除了容器以外內容等價，因此
    // 這條與上一條的期望值必須一模一樣。
    RealUvmCompilation compiled(RealUvmCompilation::FromFile{},
                                fixtureDir() / "config_db" / "module_scope_tb.sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    CHECK(userAccessCount(accesses) == 2);

    auto diagnostics = checkConfigDbTypeMismatch(accesses);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == "CFGDB-001");
    CHECK(diagnostics[0].message.find("num_agents") != std::string::npos);
    CHECK(compiled.isUserLocation(diagnostics[0].location));
}
