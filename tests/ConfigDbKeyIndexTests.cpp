// ConfigDbKeyIndex：config_db 呼叫的純字串快照，給補全用
// （docs/design/04-config-db-completion.md §3.1、§5）。

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "TestHelpers.h"
#include "model/ConfigDbCollector.h"
#include "lsp/CompletionSite.h"
#include "lsp/ConfigDbCompletion.h"
#include "model/ConfigDbKeyIndex.h"
#include "slang/ast/Compilation.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

const ConfigDbKeyEntry* findByField(const ConfigDbKeyIndex& index, std::string_view field) {
    for (const auto& e : index.entries) {
        if (e.fieldName == field)
            return &e;
    }
    return nullptr;
}

int countByField(const ConfigDbKeyIndex& index, std::string_view field) {
    return static_cast<int>(std::count_if(index.entries.begin(), index.entries.end(),
                                          [&](const ConfigDbKeyEntry& e) {
                                              return e.fieldName == field;
                                          }));
}

} // namespace

TEST_CASE("基本的 set 呼叫進 index，欄位齊全", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class my_cfg; endclass
          class env_c;
            function void build();
              my_cfg v;
              uvm_config_db#(my_cfg)::set(null, "*", "k_set", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    const ConfigDbKeyEntry* entry = findByField(index, "k_set");
    REQUIRE(entry != nullptr);
    CHECK(entry->op == ConfigDbOp::Set);
    CHECK(entry->typeName.find("my_cfg") != std::string::npos);
    CHECK(entry->resolvedTypeName.find("my_cfg") != std::string::npos);
    CHECK(entry->line > 0);
    REQUIRE_FALSE(entry->file.empty());
    CHECK(std::filesystem::path(entry->file).is_absolute());
    CHECK(entry->origin == SourceOrigin::User);
    REQUIRE(entry->instName.has_value());
    CHECK(*entry->instName == "*");
}

TEST_CASE("基本的 get 呼叫進 index，欄位齊全", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class my_cfg; endclass
          class env_c;
            function void build();
              my_cfg v;
              void'(uvm_config_db#(my_cfg)::get(null, "*", "k_get", v));
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    const ConfigDbKeyEntry* entry = findByField(index, "k_get");
    REQUIRE(entry != nullptr);
    CHECK(entry->op == ConfigDbOp::Get);
    CHECK(entry->line > 0);
    REQUIRE_FALSE(entry->file.empty());
    CHECK(std::filesystem::path(entry->file).is_absolute());
}

TEST_CASE("同一個鍵 set 兩次，index 有兩筆——不去重", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            function void build();
              int a, b;
              uvm_config_db#(int)::set(null, "*", "k_dup", a);
              uvm_config_db#(int)::set(null, "*", "k_dup", b);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    CHECK(countByField(index, "k_dup") == 2);
}

TEST_CASE("fieldName 無法折疊（變數）時不進 index", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            string dynamic_name;
            function void build();
              int v;
              uvm_config_db#(int)::set(null, "*", dynamic_name, v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 1);
    REQUIRE_FALSE(accesses[0].fieldName.has_value());

    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    CHECK(index.entries.empty());
}

TEST_CASE("fieldName 是 pattern 時不進 index，非 pattern 的對照組要進", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            function void build();
              int a, b, c;
              uvm_config_db#(int)::set(null, "*", "*_cfg", a);
              uvm_config_db#(int)::set(null, "*", "/re/", b);
              uvm_config_db#(int)::set(null, "*", "vif.clk", c);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    REQUIRE(accesses.size() == 3);

    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    CHECK(findByField(index, "*_cfg") == nullptr);
    CHECK(findByField(index, "/re/") == nullptr);
    CHECK(findByField(index, "vif.clk") != nullptr);
    CHECK(index.entries.size() == 1);
}

TEST_CASE("Library 來源的呼叫進 index，origin 標記正確", "[completion]") {
    MixedCompilation compiled{
        R"sv(
        package libp;
          import uvm_pkg::*;
          class env_c;
            function void build();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_lib", v);
            endfunction
          endclass
        endpackage
        )sv",
        R"sv(
        package userp;
          import uvm_pkg::*;
          class env_c;
            function void build();
              int v;
              uvm_config_db#(int)::set(null, "*", "k_user", v);
            endfunction
          endclass
        endpackage
        )sv"};

    auto accesses = collectConfigDbAccesses(*compiled.compilation);
    auto index = buildConfigDbKeyIndex(accesses, compiled.sourceManager);

    const ConfigDbKeyEntry* lib = findByField(index, "k_lib");
    REQUIRE(lib != nullptr);
    CHECK(lib->origin == SourceOrigin::Library);

    const ConfigDbKeyEntry* user = findByField(index, "k_user");
    REQUIRE(user != nullptr);
    CHECK(user->origin == SourceOrigin::User);
}

TEST_CASE("fromForcedSpecialization 與 fromDefaultParameters 旗標原樣抄進 entry", "[completion]") {
    // 形狀比照 ParameterizedClassCollectionTests.cpp「使用者來源走預設特化時，
    // 兩個旗標分別表達兩件不同的事」：base_c 沒人具現，兩個 set 都是 forced，
    // 且都走預設特化；real_c 有真實特化（holder extends real_c#(cfg_b)），
    // 兩個旗標都該是 false。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_a; endclass
          class cfg_b; endclass

          class base_c #(type CFG_T = cfg_a);
            function void f();
              CFG_T pv;
              uvm_config_db#(CFG_T)::set(null, "*", "k_param", pv);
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
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    const ConfigDbKeyEntry* param = findByField(index, "k_param");
    REQUIRE(param != nullptr);
    CHECK(param->fromForcedSpecialization);
    CHECK(param->fromDefaultParameters);
    CHECK(param->typeResolved);

    const ConfigDbKeyEntry* real = findByField(index, "k_real");
    REQUIRE(real != nullptr);
    CHECK_FALSE(real->fromForcedSpecialization);
    CHECK_FALSE(real->fromDefaultParameters);
    CHECK(real->typeResolved);
}

TEST_CASE("resolvedTypeName 與 typeName 不同時，兩個欄位分別紀錄", "[completion]") {
    // 形狀比照 TypeNamePrintingTests.cpp「型別參數被指定成 typedef 時，印使用者
    // 寫的那個 typedef」：agent_c 的型別參數 T 被指定成 alias_cfg_t，
    // typeName（toString）印的是型別參數別名自己的 scope+name，
    // resolvedTypeName 印的是它實際被指定成的 typedef。
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class real_cfg; endclass
          typedef real_cfg alias_cfg_t;
          class other_cfg; endclass
          class agent_c #(type T = other_cfg);
            T cfg;
            function void f();
              uvm_config_db#(T)::set(null, "*", "k_alias", cfg);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(alias_cfg_t) a;
        endmodule
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    const ConfigDbKeyEntry* entry = findByField(index, "k_alias");
    REQUIRE(entry != nullptr);
    CHECK(entry->typeName != entry->resolvedTypeName);
    CHECK(entry->typeName.find("agent_c") != std::string::npos);
    CHECK(entry->resolvedTypeName.find("alias_cfg_t") != std::string::npos);
}

TEST_CASE("index 建好後銷毀 Compilation，字串內容仍可讀", "[completion]") {
    // §3.1：回傳值不含任何 slang 指標，可以活得比 Compilation 久。這條測試
    // 只有在 ASan 下才有牙齒（本專案目前沒開 ASan）——沒有 ASan 時，讀取
    // 已釋放的記憶體不保證觀察到任何症狀，這條測試因此只是文件化這個保證，
    // 不是可靠的回歸守衛。
    ConfigDbKeyIndex index;
    {
        auto compilation = compileWithStub(R"sv(
            package p;
              import uvm_pkg::*;
              class env_c;
                function void build();
                  int v;
                  uvm_config_db#(int)::set(null, "*", "k_after_free", v);
                endfunction
              endclass
            endpackage
        )sv");

        auto accesses = collectConfigDbAccesses(*compilation);
        index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
        // compilation 在這個 scope 結束時銷毀，帶走它的 SourceManager。
    }

    const ConfigDbKeyEntry* entry = findByField(index, "k_after_free");
    REQUIRE(entry != nullptr);
    CHECK(entry->typeName.find("int") != std::string::npos);
    REQUIRE_FALSE(entry->file.empty());
}

TEST_CASE("realPath 與 offset 取自呼叫位置的 buffer 路徑與 offset", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            function void build();
              uvm_config_db#(int)::set(null, "*", "k_identity", 1);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto& sourceManager = *compilation->getSourceManager();
    auto index = buildConfigDbKeyIndex(accesses, sourceManager);

    const ConfigDbKeyEntry* entry = findByField(index, "k_identity");
    REQUIRE(entry != nullptr);
    const ConfigDbAccess* access = nullptr;
    for (const auto& a : accesses) {
        if (a.fieldName && *a.fieldName == "k_identity")
            access = &a;
    }
    REQUIRE(access != nullptr);
    CHECK(entry->realPath == sourceManager.getFullPath(access->location.buffer()).string());
    CHECK_FALSE(entry->realPath.empty());
    CHECK(entry->offset == access->location.offset());
    CHECK(entry->offset > 0);
}

TEST_CASE("有 `line 的檔案：file 與 line 跟著 `line 變，realPath 與 offset 不變", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            function void build();
              uvm_config_db#(int)::set(null, "*", "k_plain", 1);
`line 500 "shown_elsewhere.sv" 0
              uvm_config_db#(int)::set(null, "*", "k_remapped", 1);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    const ConfigDbKeyEntry* plain = findByField(index, "k_plain");
    const ConfigDbKeyEntry* remapped = findByField(index, "k_remapped");
    REQUIRE(plain != nullptr);
    REQUIRE(remapped != nullptr);
    CHECK(plain->file.find("shown_elsewhere.sv") == std::string::npos);
    CHECK(remapped->file.find("shown_elsewhere.sv") != std::string::npos);
    CHECK(remapped->line >= 500);
    // 身分不跟著 `line：兩筆在同一個真實檔案，offset 依實際位置遞增。
    CHECK(remapped->realPath == plain->realPath);
    CHECK(remapped->realPath.find("shown_elsewhere.sv") == std::string::npos);
    CHECK(remapped->offset > plain->offset);
}

TEST_CASE("同一巨集展開兩次、instName 不同：realPath 與 offset 相同，instName 分開，補全算兩處",
         "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          `define SET_INST(I) uvm_config_db#(int)::set(null, I, "k_macro", 1)
          class env_c;
            function void build();
              `SET_INST("agent0");
              `SET_INST("agent1");
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    std::vector<const ConfigDbKeyEntry*> hits;
    for (const auto& e : index.entries) {
        if (e.fieldName == "k_macro")
            hits.push_back(&e);
    }
    REQUIRE(hits.size() == 2);
    CHECK(hits[0]->realPath == hits[1]->realPath);
    CHECK(hits[0]->offset == hits[1]->offset);
    REQUIRE(hits[0]->instName.has_value());
    REQUIRE(hits[1]->instName.has_value());
    CHECK(*hits[0]->instName != *hits[1]->instName);
    std::set<std::string> insts{*hits[0]->instName, *hits[1]->instName};
    CHECK(insts == std::set<std::string>{"agent0", "agent1"});

    CompletionSite site;
    site.kind = CompletionSiteKind::FieldName;
    auto result = completeConfigDb(site, index);
    const CompletionCandidate* found = nullptr;
    for (const auto& c : result) {
        if (c.label == "k_macro")
            found = &c;
    }
    REQUIRE(found != nullptr);
    CHECK(found->occurrences == 2);
    CHECK(found->detail.find("另有 1 處") != std::string::npos);
}

// backlog「補全可能把被污染的型別當成型別引數候選」（2026-12-07）的實測。
// 修之前 completeTypeArgument 排除湊出來的型別只看 fromDefaultParameters；
// 被 error 參數污染、旗標卻是 false 的列（直寫 `uvm_config_db#(wrap#(T))`，
// 或型別引數指到沒送進編譯的 package）會漏進 TypeArgument 候選（實測兩條紅）。
// 修法：ConfigDbKeyEntry::typeResolved（isUnresolvedType，model/TypeNames.h），
// completeTypeArgument 跳過 false 的 entry。
namespace {

std::vector<std::string> completionLabels(std::string_view source, CompletionSiteKind kind) {
    auto compilation = compileWithStub(source);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    CompletionSite site;
    site.kind = kind;
    std::vector<std::string> labels;
    for (const auto& c : completeConfigDb(site, index))
        labels.push_back(c.label);
    return labels;
}

/// 失敗時印出所有 label，方便看漏進來的是什麼。
void infoLabels(const std::vector<std::string>& labels) {
    for (const auto& l : labels)
        UNSCOPED_INFO("label: " << l);
}

bool hasLabel(const std::vector<std::string>& labels, std::string_view label) {
    return std::find(labels.begin(), labels.end(), label) != labels.end();
}

} // namespace

TEST_CASE("TypeArgument 不收被 error 參數污染的型別——直寫 uvm_config_db#(wrap#(T))",
          "[completion]") {
    // base 沒有任何特化，階段 2 強迫 base#(<error>)，走訪到的 wrap#(T) 的 T 是 error。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              wrap#(T) v;
              uvm_config_db#(wrap#(T))::set(null, "*", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    // 正向前提：這一筆有進 index（FieldName 補全看得到鍵名），否則下面是空轉的綠。
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("wrap") == std::string::npos);
}

TEST_CASE("TypeArgument 不收被 error 參數污染的型別——型別引數指到沒送進編譯的 package",
          "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class agent_cfg #(type W = int); endclass
          class env_c;
            function void build();
              agent_cfg#(missing_pkg::item_t) v;
              uvm_config_db#(agent_cfg#(missing_pkg::item_t))::set(null, "*", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("agent_cfg") == std::string::npos);
}

TEST_CASE("TypeArgument 對照組——base 有真實特化時，直寫 uvm_config_db#(wrap#(T)) 的候選要留",
          "[completion]") {
    // 與上面第一條同形，只多一個真實特化 base#(int)：wrap#(T) 的 T 解析得出來，
    // 證明排除不是把所有 wrap 都擋掉。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              wrap#(T) v;
              uvm_config_db#(wrap#(T))::set(null, "*", "fld", v);
            endfunction
          endclass
        endpackage
        module tb;
          p::base#(int) b;
        endmodule
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    // 目前 label 印成 `wrap#(p::base::T)`：resolvedTypeName 不解巢狀別名，是既有限制
    // （見 backlog「resolvedTypeName 不解巢狀別名」）。斷言刻意不釘這個字串，
    // 只要求有 wrap#( 開頭的候選，且沒有任何 <error>。
    bool hasWrap = false;
    for (const auto& l : labels)
        if (l.rfind("wrap#(", 0) == 0)
            hasWrap = true;
    CHECK(hasWrap);
    // 此 fixture 下這個迴圈黑箱打不到（label 本來就不含 <error>），只是防呆。
    for (const auto& l : labels)
        CHECK(l.find("<error>") == std::string::npos);
    // index 層：至少有一筆 wrap#( 開頭且 typeResolved == true 的 entry。
    {
        auto compilation = compileWithStub(src);
        auto accesses = collectConfigDbAccesses(*compilation);
        auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
        bool resolvedWrap = false;
        for (const auto& e : index.entries)
            if (e.resolvedTypeName.rfind("wrap#(", 0) == 0 && e.typeResolved)
                resolvedWrap = true;
        CHECK(resolvedWrap);
    }
}

TEST_CASE("TypeArgument 不收被 error 參數污染的型別——value 參數未解析的 class",
          "[completion]") {
    // 走 isUnresolvedType 的 SymbolKind::Parameter 分支：pcfg 的 int N 拿到
    // 不存在的識別字，getValue().bad()。實測（臨時印出）該分支被打到，bad=1。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class pcfg #(int N = 1); endclass
          class env_c;
            function void build();
              pcfg#(DOES_NOT_EXIST) v;
              uvm_config_db#(pcfg#(DOES_NOT_EXIST))::set(null, "*", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("pcfg") == std::string::npos);
}

// 被污染的型別（backlog「任何遞迴深度遇到 canonical 不是 class 的型別……」）：
// isUnresolvedType 對 queue／動態／關聯／unpacked 陣列遞迴元素型別，對 unpacked
// struct／union 遞迴每個成員型別，對 virtual interface 遞迴進 interface 的參數。以下測試斷言這些候選不得進 TypeArgument。
TEST_CASE("TypeArgument 不收被污染的型別——外層是 queue", "[completion]") {
    // base 沒有任何特化，階段 2 強迫 base#(<error>)，q_t 是 wrap#(T)[$]。
    // 前提：base 的 T 不能有預設值：有預設值就有預設特化，帶 fromDefaultParameters
    // 被排除，候選為空（2026-12-08 探針實測）。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef wrap#(T) q_t[$];
            function void f();
              q_t v;
              uvm_config_db#(q_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    CHECK_FALSE(hasLabel(labels, "p::base::q_t"));
    for (const auto& l : labels)
        CHECK(l.find("q_t") == std::string::npos);
    // index 層：fld 那筆 entry 被判成未解析。
    {
        auto compilation = compileWithStub(src);
        auto accesses = collectConfigDbAccesses(*compilation);
        auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
        bool found = false;
        for (const auto& e : index.entries)
            if (e.fieldName == "fld") {
                found = true;
                CHECK_FALSE(e.typeResolved);
            }
        CHECK(found);
    }
}

TEST_CASE("TypeArgument 不收被污染的型別——外層是 unpacked array", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef wrap#(T) a_t[4];
            function void f();
              a_t v;
              uvm_config_db#(a_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("a_t") == std::string::npos);
    // index 層：fld 那筆 entry 被判成未解析。
    {
        auto compilation = compileWithStub(src);
        auto accesses = collectConfigDbAccesses(*compilation);
        auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
        bool found = false;
        for (const auto& e : index.entries)
            if (e.fieldName == "fld") {
                found = true;
                CHECK_FALSE(e.typeResolved);
            }
        CHECK(found);
    }
}

TEST_CASE("TypeArgument 不收被污染的型別——virtual interface 的型別引數未解析",
          "[completion]") {
    // 型別引數指到沒送進編譯的 package（missing_pkg::t），ifc2 的 T 是 error。
    // OpenTitan key_sideload_agent.sv:22 是同形狀的真實例子（log 2026-11-17）。
    const std::string_view src = R"sv(
        interface ifc2 #(type T = int);
        endinterface
        package p;
          import uvm_pkg::*;
          class agent;
            function void f();
              virtual ifc2#(missing_pkg::t) v;
              uvm_config_db#(virtual ifc2#(missing_pkg::t))::get(null, "", "vif2", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "vif2"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    CHECK_FALSE(hasLabel(labels, "ifc2#(T=<error>)"));
    for (const auto& l : labels)
        CHECK(l.find("ifc2") == std::string::npos);
    {
        auto compilation = compileWithStub(src);
        auto accesses = collectConfigDbAccesses(*compilation);
        auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
        bool found = false;
        for (const auto& e : index.entries)
            if (e.fieldName == "vif2") {
                found = true;
                CHECK_FALSE(e.typeResolved);
            }
        CHECK(found);
    }
}

TEST_CASE("TypeArgument 不收被污染的型別——virtual interface 指到未特化的 class 型別參數",
          "[completion]") {
    // 探針形狀：base 沒有特化，virtual ifc#(T) 的 T 指到 base 的型別參數。
    const std::string_view src = R"sv(
        interface ifc #(type T = int);
        endinterface
        package p;
          import uvm_pkg::*;
          class base #(type T);
            function void f();
              virtual ifc#(T) v;
              uvm_config_db#(virtual ifc#(T))::get(null, "", "vif", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "vif"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("ifc") == std::string::npos);
}

TEST_CASE("TypeArgument 不收被污染的型別——巢在 class 型別引數裡的 virtual interface 與 queue",
          "[completion]") {
    // backlog P1：非參數化 class 內，外層 agent_cfg 是 class，它的型別引數在
    // 遞迴深度 1 是 canonical 非 class 的被污染型別。
    const std::string_view src = R"sv(
        interface ifc2 #(type T = int);
        endinterface
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class agent_cfg #(type T = int); endclass
          class env_c;
            typedef wrap#(missing_pkg::t) q_t[$];
            function void f();
              agent_cfg#(virtual ifc2#(missing_pkg::t)) v1;
              agent_cfg#(q_t) v2;
              uvm_config_db#(agent_cfg#(virtual ifc2#(missing_pkg::t)))::set(null, "*", "n1", v1);
              uvm_config_db#(agent_cfg#(q_t))::set(null, "*", "n2", v2);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "n1"));
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "n2"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels) {
        CHECK(l.find("agent_cfg") == std::string::npos);
        CHECK(l.find("ifc2") == std::string::npos);
        CHECK(l.find("q_t") == std::string::npos);
    }
}

TEST_CASE("TypeArgument 仍收已解析的 queue 與 virtual interface", "[completion]") {
    // 回歸：元素已解析的 queue、參數已給值的 virtual interface 仍判成已解析。
    const std::string_view src = R"sv(
        interface ifc #(int W = 8);
        endinterface
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class env_c;
            typedef wrap#(int) q_t[$];
            function void f();
              q_t v;
              virtual ifc#(32) vi;
              uvm_config_db#(q_t)::set(null, "", "rq", v);
              uvm_config_db#(virtual ifc#(32))::get(null, "", "rv", vi);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    int seen = 0;
    for (const auto& e : index.entries)
        if (e.fieldName == "rq" || e.fieldName == "rv") {
            ++seen;
            CHECK(e.typeResolved);
        }
    CHECK(seen == 2);
}

TEST_CASE("TypeArgument 不收被污染的型別——外層是動態陣列", "[completion]") {
    // base 的 T 無預設值（有預設值會有預設特化而被排除，見 queue 那條）。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef wrap#(T) d_t[];
            function void f();
              d_t v;
              uvm_config_db#(d_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("d_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 不收被污染的型別——外層是關聯陣列（元素被污染）", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef wrap#(T) a_t[int];
            function void f();
              a_t v;
              uvm_config_db#(a_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("a_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 不收被污染的型別——關聯陣列的 index 型別被污染", "[completion]") {
    // 元素 int 已解析，只有 index 是被污染的 class。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef wrap#(T) idx_t;
            typedef int ai_t[idx_t];
            function void f();
              ai_t v;
              uvm_config_db#(ai_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("ai_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 仍收 wildcard 關聯陣列 int[*]（indexType 為 null）", "[completion]") {
    // 守 isUnresolvedType 對 aa.indexType 的 null guard：wildcard 沒有 index 型別。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class env_c;
            typedef int w_t[*];
            function void f();
              w_t v;
              uvm_config_db#(w_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 仍收帶 parameter type 與 localparam 的 virtual interface",
          "[completion]") {
    // 回歸：interface 有 `parameter type T = int` 與 `localparam int X = W*2`，
    // 不帶 #() 與帶 #(.T(int)) 兩種寫法都是已解析。
    const std::string_view src = R"sv(
        interface ifc #(parameter type T = int, int W = 8);
          localparam int X = W*2;
        endinterface
        package p;
          import uvm_pkg::*;
          class env_c;
            function void f();
              virtual ifc v1;
              virtual ifc#(.T(int)) v2;
              uvm_config_db#(virtual ifc)::set(null, "", "va", v1);
              uvm_config_db#(virtual ifc#(.T(int)))::set(null, "", "vb", v2);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    int seen = 0;
    for (const auto& e : index.entries)
        if (e.fieldName == "va" || e.fieldName == "vb") {
            ++seen;
            CHECK(e.typeResolved);
        }
    CHECK(seen == 2);
}

TEST_CASE("TypeArgument 不收被污染的型別——unpacked struct 的成員被污染", "[completion]") {
    // base 的 T 無預設值，struct 成員 T x 是未特化的型別參數。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef struct { wrap#(T) x; } s_t;
            function void f();
              s_t v;
              uvm_config_db#(s_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("s_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 不收被污染的型別——unpacked union 的成員被污染", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef union { wrap#(T) x; int y; } u_t;
            function void f();
              u_t v;
              uvm_config_db#(u_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("u_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 仍收成員都已解析的 unpacked struct", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class env_c;
            typedef struct { wrap#(int) x; int y; } s_t;
            function void f();
              s_t v;
              uvm_config_db#(s_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 仍收成員都已解析的 unpacked union", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class env_c;
            typedef union { wrap#(int) x; int y; } u_t;
            function void f();
              u_t v;
              uvm_config_db#(u_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 不收被污染的型別——unpacked struct 被污染的成員在中間", "[completion]") {
    // 前後成員都已解析：只看第一個成員、或遇已解析成員就停的實作都會漏掉。
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef struct { int a; wrap#(T) x; int z; } s_t;
            function void f();
              s_t v;
              uvm_config_db#(s_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("s_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}

TEST_CASE("TypeArgument 不收被污染的型別——unpacked union 被污染的成員在中間", "[completion]") {
    const std::string_view src = R"sv(
        package p;
          import uvm_pkg::*;
          class wrap #(type T = int); endclass
          class base #(type T);
            typedef union { int a; wrap#(T) x; int z; } u_t;
            function void f();
              u_t v;
              uvm_config_db#(u_t)::set(null, "", "fld", v);
            endfunction
          endclass
        endpackage
    )sv";
    CHECK(hasLabel(completionLabels(src, CompletionSiteKind::FieldName), "fld"));
    auto labels = completionLabels(src, CompletionSiteKind::TypeArgument);
    infoLabels(labels);
    for (const auto& l : labels)
        CHECK(l.find("u_t") == std::string::npos);
    auto compilation = compileWithStub(src);
    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    bool found = false;
    for (const auto& e : index.entries)
        if (e.fieldName == "fld") {
            found = true;
            CHECK_FALSE(e.typeResolved);
        }
    CHECK(found);
}
