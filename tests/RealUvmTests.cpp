// 對**真實 UVM**（third_party/uvm，Accellera 1800.2 / 2020.3.1）的整合測試。
//
// 為什麼需要這一組：其餘測試全部使用 tests/TestHelpers.h 裡的簡化樁，那只
// 驗證了「我們對 uvm_config_db 形狀的理解」，沒有驗證 UVM 本身。真實 UVM 的
// set/get 會轉發給 uvm_config_db_implementation_t、到處是 macro、使用者慣用
// uvm_config_int 之類的 typedef —— 任何一項不成立，CFGDB-001 在真實程式碼上
// 就可能零命中，而樁測試依然全綠。
//
// 真實 UVM 用 slang 解析只需約 0.1 秒，成本低到沒有理由不做。

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "analysis/ConfigDbTypeMismatch.h"
#include "model/ConfigDbCollector.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/types/Type.h"
#include "slang/text/SourceManager.h"

using namespace darkfield;

// 與 UVM 一起編譯的輔助設施在 tests/TestHelpers.h —— module scope 的測試也用
// 同一份，兩邊各留一份會靜默分岔。
using darkfield::test::RealUvmCompilation;

TEST_CASE("真實 UVM 可被解析且無錯誤", "[real_uvm]") {
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
        endpackage
    )sv");

    auto& diagnostics = compiled.compilation->getAllDiagnostics();
    for (const auto& diag : diagnostics) {
        // 失敗時要看得出是哪一條診斷，否則升級 submodule 後只會看到
        // 「isError() == false」這種無從定位的訊息。
        INFO("diagnostic code = " << diag.code.getCode()
                                  << " at buffer " << diag.location.buffer().getId()
                                  << " offset " << diag.location.offset());
        CHECK(diag.isError() == false);
    }
}

TEST_CASE("真實 UVM 下能取得使用者呼叫的 T", "[real_uvm][collector]") {
    // 使用者程式碼刻意用上真實 UVM 的慣用形狀：繼承 uvm_component、
    // 用 `uvm_component_utils macro、以及 uvm_config_int 這個 typedef 別名。
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
          `include "uvm_macros.svh"

          class my_cfg extends uvm_object;
            `uvm_object_utils(my_cfg)
            function new(string name = "my_cfg"); super.new(name); endfunction
          endclass

          class my_env extends uvm_env;
            `uvm_component_utils(my_env)
            function new(string name, uvm_component parent); super.new(name, parent); endfunction

            virtual function void build_phase(uvm_phase phase);
              my_cfg c;
              int    n;
              uvm_config_db#(my_cfg)::set(this, "agent0", "cfg", c);
              uvm_config_db#(int)::set(this, "agent0", "n_items", 16);
              void'(uvm_config_db#(int)::get(this, "", "n_items", n));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);

    int userCfgSets = 0;
    for (const auto& access : accesses) {
        if (access.origin != SourceOrigin::User)
            continue;
        if (access.op == ConfigDbOp::Set && access.fieldName == std::optional<std::string>{"cfg"}) {
            ++userCfgSets;
            REQUIRE(access.valueType != nullptr);
            CHECK(access.valueType->toString().find("my_cfg") != std::string::npos);
        }
    }
    CHECK(userCfgSets == 1);
}

TEST_CASE("UVM 本體自己的 config_db 呼叫被判定為函式庫來源", "[real_uvm][collector]") {
    // UVM 內部確有真實呼叫，例如 uvm_root.svh:1143 以字面字串 "default_sequence"
    // 呼叫 uvm_config_db#(uvm_object_wrapper)::set。若不區分來源，這些會與使用者
    // 的 get 湊成無從修起的「衝突」。
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);

    REQUIRE_FALSE(accesses.empty());
    for (const auto& access : accesses)
        CHECK(access.origin == SourceOrigin::Library);
}

TEST_CASE("兩端都在函式庫裡的衝突不產生診斷", "[real_uvm][CFGDB-001]") {
    // 使用者程式碼完全沒有 config_db 呼叫，所以任何診斷都必然來自 UVM 內部
    // 彼此的組合 —— 那不是使用者能處理的問題，應該一條都不報。
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    CHECK(checkConfigDbTypeMismatch(accesses).empty());
}

TEST_CASE("使用者與 UVM 內部的型別衝突會報，且錨在使用者程式碼",
          "[real_uvm][CFGDB-001]") {
    // UVM 以 uvm_object_wrapper 設定 "default_sequence"（uvm_root.svh:1143）。
    // 使用者若用別的型別去讀同一個鍵，是真實且可行動的問題。
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
          `include "uvm_macros.svh"

          class my_env extends uvm_env;
            `uvm_component_utils(my_env)
            function new(string name, uvm_component parent); super.new(name, parent); endfunction

            virtual function void build_phase(uvm_phase phase);
              string s;
              void'(uvm_config_db#(string)::get(this, "", "default_sequence", s));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto diagnostics = checkConfigDbTypeMismatch(accesses);

    REQUIRE_FALSE(diagnostics.empty());
    bool found = false;
    for (const auto& diag : diagnostics) {
        if (diag.message.find("default_sequence") == std::string::npos)
            continue;
        found = true;
        CHECK(diag.code == "CFGDB-001");
        // 錨點必須在使用者的 buffer 裡，不能指到 UVM 的原始碼。
        CHECK(compiled.sourceManager.getLibraryFor(diag.location.buffer()) == nullptr);
        CHECK(diag.message.find("library code") != std::string::npos);
    }
    CHECK(found);
}

TEST_CASE("型別不符在 slang 眼裡與型別一致無從區分，只有 CFGDB-001 看得出來",
          "[real_uvm][CFGDB-001]") {
    // README 的比較表寫「slang 不報 config_db 型別不符」。這條把那句話從推論
    // 變成量測：兩份只差 get 的型別參數的程式碼，slang 在**使用者程式碼**上
    // 給出的診斷（所有嚴重度）逐條相同，整份編譯也沒有 error；差別只出現在
    // CFGDB-001。
    //
    // 只比使用者程式碼那一側，是因為 UVM 函式庫那一側的警告會隨具現出的
    // config_db 特化而變：2026-09-24 實測，型別一致那份反而多 6 條
    // DynamicCastConst（全在函式庫裡，5 次重跑一致）。那不是 slang 在講型別不符。
    // 拿掉這個過濾、改比整份編譯的診斷，這條會紅（2026-09-24 mutation 實測）。
    // 位置先解開 macro 展開再分類，是防守用的：這份程式碼下拿掉它不會變紅
    // （2026-09-24 mutation 實測），沒有證據顯示不解開就會分錯邊。
    auto makeCode = [](std::string_view getType) {
        std::string code(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
          `include "uvm_macros.svh"

          class my_env extends uvm_env;
            `uvm_component_utils(my_env)
            function new(string name, uvm_component parent); super.new(name, parent); endfunction

            virtual function void build_phase(uvm_phase phase);
              byte b;
              GET_T v;
              uvm_config_db#(byte)::set(this, "*", "threshold", b);
              void'(uvm_config_db#(GET_T)::get(this, "", "threshold", v));
            endfunction
          endclass
        endpackage
    )sv");
        // 以純字串替換產生兩份程式碼，不用 `define —— 兩份除了型別參數之外逐字相同。
        for (auto pos = code.find("GET_T"); pos != std::string::npos; pos = code.find("GET_T"))
            code.replace(pos, 5, getType);
        return code;
    };

    auto userDiagCodes = [](RealUvmCompilation& compiled) {
        std::vector<std::string> codes;
        for (const auto& d : compiled.compilation->getAllDiagnostics()) {
            auto location = compiled.sourceManager.getFullyOriginalLoc(d.location);
            if (compiled.isUserLocation(location))
                codes.push_back(std::string(slang::toString(d.code)));
        }
        std::sort(codes.begin(), codes.end());
        return codes;
    };
    auto countErrors = [](RealUvmCompilation& compiled) {
        int n = 0;
        for (const auto& d : compiled.compilation->getAllDiagnostics())
            if (d.isError())
                ++n;
        return n;
    };

    RealUvmCompilation matching(makeCode("byte"));
    RealUvmCompilation mismatched(makeCode("int"));

    // 先讀 slang 的診斷，再跑收集：收集有副作用（會具現特化），順序反過來
    // 量到的就不是「slang 自己怎麼看這份程式碼」。
    const auto matchingCodes = userDiagCodes(matching);
    const auto mismatchedCodes = userDiagCodes(mismatched);
    CHECK(countErrors(mismatched) == 0);
    CHECK(mismatchedCodes == matchingCodes);

    auto matchingDiags = checkConfigDbTypeMismatch(collectConfigDbAccesses(*matching.compilation));
    auto mismatchedDiags =
        checkConfigDbTypeMismatch(collectConfigDbAccesses(*mismatched.compilation));

    CHECK(matchingDiags.empty());
    REQUIRE(mismatchedDiags.size() == 1);
    CHECK(mismatchedDiags[0].code == "CFGDB-001");
    CHECK(mismatchedDiags[0].message.find("threshold") != std::string::npos);
}

TEST_CASE("展開從未被具現的參數化 class 不得新增任何編譯錯誤",
          "[real_uvm][collector]") {
    // 收集器對零特化的 generic class 會主動要一個特化，把 body 叫出來走
    // （否則參數化 class 裡的 config_db 呼叫一筆都看不到）。那會綁定原本不會
    // 被綁定的 method body，**而綁定會產生診斷**。
    //
    // 這條就是那個副作用的量測。真實 UVM 是依賴完整的，而且本身含大量從未被
    // 具現的參數化 class（uvm_sequence#(REQ,RSP)、uvm_resource#(T)、
    // uvm_config_db#(T) 等），是最好的對照組。
    //
    // 2026-09-11 的三個量測值，全部在這個 fixture 上取得：
    //
    //   getDefaultSpecialization()                         baseline=0  expanded=138
    //   getInvalidSpecialization()（未跳過 std、每輪重造）  baseline=0  expanded=5
    //   getInvalidSpecialization() + 兩個配套（現況）       baseline=0  expanded=0
    //
    // 那 138 條是 `unknown interface` / `unknown class or package` 這類，來自
    // 被強迫綁定、但依賴不在這次 compilation 裡的 body；invalid 特化
    // isUninstantiated = true（ClassSymbols.cpp:1070），slang 因此抑制它們。
    // 剩下的 5 條是同一條 WrongLanguageVersion 重複 5 次（std::weak_reference
    // 在 1800-2017 下必報，StdPackage.cpp:155；5 是收斂迴圈的輪數，因為
    // invalid 特化不進 specMap 所以每輪都重造一個）。兩個配套與理由見
    // ConfigDbCollector.cpp 的收斂迴圈。
    //
    // **這條測試對「漏收」沒有鑑別力**：把整段展開刪掉，它同樣是 0 == 0。
    // 守住「還是有在展開」的是 ParameterizedClassCollectionTests.cpp 的
    // 「未被實例化的 class」那幾條。
    //
    // 兩個獨立的 Compilation：collect 有副作用（會 finalize、會具現特化），
    // 不能在同一個上面量前後。
    constexpr std::string_view code = R"sv(
        package probe_pkg;
          import uvm_pkg::*;
        endpackage
    )sv";

    auto countErrors = [](const slang::Diagnostics& diags) {
        int n = 0;
        for (const auto& d : diags)
            if (d.isError())
                ++n;
        return n;
    };

    RealUvmCompilation baseline(code);
    const int baselineErrors = countErrors(baseline.compilation->getAllDiagnostics());

    RealUvmCompilation expanded(code);
    (void)darkfield::collectConfigDbAccesses(*expanded.compilation);
    const int expandedErrors = countErrors(expanded.compilation->getAllDiagnostics());

    INFO("baseline=" << baselineErrors << " expanded=" << expandedErrors);
    CHECK(baselineErrors == 0);
    CHECK(expandedErrors == baselineErrors);
}

TEST_CASE("分析階段（含訊息組裝）不得新增任何編譯錯誤", "[real_uvm][CFGDB-001]") {
    // 上面那條量的是 collectConfigDbAccesses 的副作用。這一條往後延一段，把
    // **checkConfigDbTypeMismatch** 也納進來 —— 2026-09-12 之後訊息組裝會呼叫
    // Scope::find（ConfigDbTypeMismatch.cpp 的 asTypeParameterAlias），而
    // Scope::find 會 ensureElaborated()（Scope.cpp:548）。
    //
    // 為什麼不是「走訪過了所以一定已經具現」就沒事：解鏈式型別參數時，遞迴會
    // 走到**中間層**那個別名（外層 class 的 OT 傳給內層 class 的 IT），而外層
    // 的特化 body 我們可能一次都沒走訪過 —— 那裡的 find 是真的可能觸發具現的。
    //
    // ⚠ fixture **必須真的有鏈**。第一版寫成 `my_agent #(type CFG_T = my_cfg)`
    // 直接綁具體型別，遞迴深度只有 1，根本沒有 alias-to-alias 的中間層 ——
    // 註解點名的風險形狀一個字都沒被建構出來。那是 2026-09-12 第二輪冷讀抓到
    // 的：測試守的東西與它自己聲稱守的東西不對應。現在的 outer_env#(OT) 把
    // OT 傳給 inner_agent#(IT)，typeName 解 IT → OT → my_cfg，中間那層的
    // parent scope 是 outer_env 的特化 body。
    //
    // 真實 UVM 是最好的對照組：它本身含大量鏈式參數化 class，而且依賴完整，
    // baseline 是 0。
    //
    // ⚠ **鑑別力的老實話**，分兩層講，因為這兩層被混為一談過一次：
    //
    // 1. **鏈是真的**（2026-09-12 探針實測，第三輪冷讀要求裁決）：typeName 的
    //    遞迴實際走 IT → outer_env::OT → my_cfg，depth 0 與 1 都是型別參數
    //    別名，第 2 層才落到 ClassType。修 fixture 之前只有 1 層。
    //
    // 2. **但污染量測的鑑別力一點都沒變。** 換 fixture 之後 M3（typeName 只解
    //    一層）確實讓這條測試變紅 —— 紅的是**尾巴那個字串比對**，不是上面兩個
    //    CHECK。探針逐條印出來：baselineErrors==0 PASSED、
    //    analyzedErrors==baselineErrors PASSED（0==0）、size()>=1 PASSED，
    //    只有 find("my_cfg") FAILED。這是必然的 —— typeName 只影響訊息文字，
    //    型別比對用的是指標（TypeByPointer），M3 動不了 diagnostics 的數量，
    //    更動不了編譯診斷數。
    //
    //    ⚠ 所以「換 fixture 讓這條測試的鑑別力提升了」這個說法**是高估的**，
    //    提升的是「遞迴真的走完整條鏈」這件事的證明。污染那兩個 CHECK 到今天
    //    為止，三輪冷讀加主對話都沒能設計出讓它們變紅的 mutation。
    //
    // 為什麼可能永遠設計不出來（第二、三輪冷讀各自獨立推導、結論一致）：
    // ConfigDbCollector 的收尾迴圈才 visit 特化，而 `inner_agent#(OT)` 這個
    // 特化能被建出來、讓 IT 的 target 指到 OT 的別名，前提是 outer_env 那個
    // 欄位宣告已經被解析過 —— 解析欄位型別正是 ensureElaborated() 在做的事。
    // 換句話說，**任何經由欄位巢狀被收集到的呼叫，它途經的每一層中間 scope
    // 都必然已經在收集階段被走訪過**，find() 只是第二次呼叫 idempotent 的
    // ensureElaborated()。
    //
    // **那仍然是假說**：兩輪冷讀都沒能窮舉繞過這條因果鏈的發現路徑
    // （extends、interface class dispatch、完整限定名稱查找、generate block）。
    // 所以這條測試是**迴歸守衛**，不是已證明的防線：哪天訊息組裝改成會碰更多
    // scope，這條會是第一個叫出來的東西。
    constexpr std::string_view code = R"sv(
        package probe_pkg;
          import uvm_pkg::*;
          class my_cfg; endclass
          class inner_agent #(type IT = my_cfg);
            IT cfg;
            function void f();
              void'(uvm_config_db#(IT)::get(null, "", "cfg", cfg));
            endfunction
          endclass
          class outer_env #(type OT = my_cfg);
            inner_agent#(OT) a;
          endclass
          class top_env;
            outer_env#(my_cfg) o;
            function void g();
              string s;
              uvm_config_db#(string)::set(null, "*", "cfg", s);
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

    RealUvmCompilation baseline(code);
    const int baselineErrors = countErrors(baseline.compilation->getAllDiagnostics());

    RealUvmCompilation analyzed(code);
    auto accesses = darkfield::collectConfigDbAccesses(*analyzed.compilation);
    auto diagnostics = darkfield::checkConfigDbTypeMismatch(accesses);
    const int analyzedErrors = countErrors(analyzed.compilation->getAllDiagnostics());

    INFO("baseline=" << baselineErrors << " analyzed=" << analyzedErrors
                     << " diagnostics=" << diagnostics.size());
    CHECK(baselineErrors == 0);
    CHECK(analyzedErrors == baselineErrors);
    // 前提：訊息組裝真的被走到了（否則 0 == 0 在「一條診斷都沒產生」時也成立，
    // 等於沒有鑑別力）。inner_agent 的 IT get 與 string set 是刻意構造的衝突。
    //
    // 尾巴那個 find("my_cfg") 同時證明**遞迴真的走完了整條鏈**：IT 只解一層會
    // 停在 `probe_pkg::outer_env::OT`，那個字串裡沒有 "my_cfg"。
    //
    // 原本這句寫的是「第二個 CHECK」，按本函式的 CHECK 序號讀會指到
    // analyzedErrors == baselineErrors —— 而探針實測那一條在 M3 之下是 PASSED。
    // 2026-09-12 第四輪冷讀指出用語含糊，改成直接點名。
    REQUIRE(diagnostics.size() >= 1);
    CHECK(diagnostics[0].message.find("my_cfg") != std::string::npos);
}

TEST_CASE("related 指向 UVM 內部的 set，訊息標 (library code)", "[real_uvm][CFGDB-001][related]") {
    // 同「使用者與 UVM 內部的型別衝突會報」的形狀：UVM 的 default_sequence set
    // 在 uvm_root.svh；使用者再自己 set 一次同型別，使用者來源要排在函式庫前面。
    RealUvmCompilation compiled(R"sv(
        package probe_pkg;
          import uvm_pkg::*;
          `include "uvm_macros.svh"

          class my_env extends uvm_env;
            `uvm_component_utils(my_env)
            function new(string name, uvm_component parent); super.new(name, parent); endfunction

            virtual function void build_phase(uvm_phase phase);
              string s;
              uvm_object_wrapper w;
              uvm_config_db#(uvm_object_wrapper)::set(this, "", "default_sequence", w);
              void'(uvm_config_db#(string)::get(this, "", "default_sequence", s));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto diagnostics = checkConfigDbTypeMismatch(accesses);

    const Diagnostic* diag = nullptr;
    for (const auto& d : diagnostics)
        if (d.message.find("default_sequence") != std::string::npos)
            diag = &d;
    REQUIRE(diag != nullptr);
    REQUIRE(diag->related.size() >= 2);

    // 前提：UVM 先於使用者檔案載入，所以函式庫 set 的 buffer id 比使用者小。
    // 產品排序是「使用者類在前」而不是 (buffer id, offset) 全域排序；若這個前提不成立
    // （使用者的 id 反而比較小），全域排序也會把使用者排在前面，下面的順序斷言
    // 就分不出「分類排序」與「單純依位置排序」，所以先把前提釘住。
    {
        const RelatedLocation* userRel = nullptr;
        const RelatedLocation* libRel = nullptr;
        for (const auto& r : diag->related) {
            if (r.message.find("(library code)") != std::string::npos)
                libRel = libRel ? libRel : &r;
            else
                userRel = userRel ? userRel : &r;
        }
        REQUIRE(userRel != nullptr);
        REQUIRE(libRel != nullptr);
        REQUIRE(userRel->location.buffer().getId() > libRel->location.buffer().getId());
    }

    // 使用者在前、函式庫在後；且兩類都出現。
    bool seenLibrary = false;
    bool userAfterLibrary = false;
    bool sawUser = false;
    bool sawUvmRoot = false;
    for (const auto& r : diag->related) {
        const bool isLib = r.message.find("(library code)") != std::string::npos;
        if (isLib) {
            seenLibrary = true;
            std::string_view text = compiled.sourceManager.getSourceText(r.location.buffer());
            CHECK(text.substr(r.location.offset(), 13) == "uvm_config_db");
            if (compiled.sourceManager.getFileName(r.location).find("uvm_root.svh") !=
                std::string_view::npos)
                sawUvmRoot = true;
        } else {
            sawUser = true;
            if (seenLibrary)
                userAfterLibrary = true;
        }
    }
    CHECK(sawUser);
    CHECK(seenLibrary);
    CHECK(sawUvmRoot);
    CHECK_FALSE(userAfterLibrary);
}
