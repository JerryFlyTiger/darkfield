// ConfigDbCompletion：site + index → 排序好的候選清單
// （docs/design/04-config-db-completion.md §3.3、§5、§6 S3）。

#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "CursorMarker.h"
#include "TestHelpers.h"
#include "lsp/CompletionSite.h"
#include "lsp/ConfigDbCompletion.h"
#include "model/ConfigDbCollector.h"
#include "model/ConfigDbKeyIndex.h"
#include "slang/ast/Compilation.h"

using namespace darkfield;
using namespace darkfield::test;

namespace {

/// 手工建一筆 entry，欄位帶預設值，測試只需覆寫關心的部分。
ConfigDbKeyEntry makeEntry(ConfigDbOp op, std::string fieldName, std::string resolvedTypeName,
                           std::string file = "env.sv", size_t line = 1,
                           SourceOrigin origin = SourceOrigin::User,
                           bool fromForcedSpecialization = false,
                           bool fromDefaultParameters = false, std::string typeName = "") {
    ConfigDbKeyEntry entry;
    entry.op = op;
    entry.fieldName = std::move(fieldName);
    entry.resolvedTypeName = resolvedTypeName;
    entry.typeName = typeName.empty() ? resolvedTypeName : typeName;
    // 補全計數的去重鍵是 (realPath, offset, op, typeName, fieldName, instName)。realPath／
    // offset 預設跟著 file／line：位置不同的 entry 就是不同的呼叫；要模擬「同一個呼叫被
    // 收兩次」的測試再自己覆寫這兩欄。instName 預設 nullopt。
    entry.realPath = file;
    entry.offset = line;
    entry.file = std::move(file);
    entry.line = line;
    entry.origin = origin;
    entry.fromForcedSpecialization = fromForcedSpecialization;
    entry.fromDefaultParameters = fromDefaultParameters;
    return entry;
}

CompletionSite fieldNameSite(std::optional<ConfigDbOp> op, std::string typedPrefix = "",
                             std::string typeArgumentText = "") {
    CompletionSite site;
    site.kind = CompletionSiteKind::FieldName;
    site.op = op;
    site.typedPrefix = std::move(typedPrefix);
    site.typeArgumentText = std::move(typeArgumentText);
    return site;
}

CompletionSite typeArgumentSite(std::string typedPrefix = "") {
    CompletionSite site;
    site.kind = CompletionSiteKind::TypeArgument;
    site.typedPrefix = std::move(typedPrefix);
    return site;
}

const CompletionCandidate* findByLabel(const std::vector<CompletionCandidate>& candidates,
                                       std::string_view label) {
    for (const auto& c : candidates) {
        if (c.label == label)
            return &c;
    }
    return nullptr;
}

} // namespace

TEST_CASE("completeConfigDb: None site 回傳空", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int"));

    CompletionSite site; // 預設 kind == None
    auto result = completeConfigDb(site, index);
    CHECK(result.empty());
}

TEST_CASE("completeConfigDb: 對向規則——Get site 只見 set", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "from_set", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "from_get", "int"));

    auto result = completeConfigDb(fieldNameSite(ConfigDbOp::Get), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "from_set");
}

TEST_CASE("completeConfigDb: 對向規則——Set site 只見 get", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "from_set", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "from_get", "int"));

    auto result = completeConfigDb(fieldNameSite(ConfigDbOp::Set), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "from_get");
}

TEST_CASE("completeConfigDb: 對向規則——op nullopt 兩邊都見", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "from_set", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "from_get", "int"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    CHECK(result.size() == 2);
    CHECK(findByLabel(result, "from_set") != nullptr);
    CHECK(findByLabel(result, "from_get") != nullptr);
}

TEST_CASE("completeConfigDb: 前綴過濾，大小寫敏感", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "cfg_a", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "Cfg_b", "int"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "cfg"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "cfg_a");
}

TEST_CASE("completeConfigDb: FieldName 去重——同名同型三筆合併，occurrences=3", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "a.sv", 1));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "b.sv", 2));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "c.sv", 3));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "k");
    CHECK(result[0].occurrences == 3);
}

TEST_CASE("completeConfigDb: FieldName 去重——同名不同型分開成兩個候選", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "string"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    CHECK(result.size() == 2);
}

TEST_CASE("completeConfigDb: TypeArgument 去重——不同 field 同型合併成一個候選", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_a", "my_cfg"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_b", "my_cfg"));

    auto result = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "my_cfg");
    CHECK(result[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: fromDefaultParameters 進 FieldName", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "guessed_t", "a.sv", 1,
                                      SourceOrigin::User, false, /*fromDefaultParameters=*/true));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "k");
}

TEST_CASE("completeConfigDb: fromDefaultParameters 不進 TypeArgument，旗標 false 的對照組要進",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k_guessed", "guessed_t", "a.sv", 1,
                                      SourceOrigin::User, false, /*fromDefaultParameters=*/true));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k_real", "real_t", "b.sv", 1,
                                      SourceOrigin::User, false, /*fromDefaultParameters=*/false));

    auto result = completeConfigDb(typeArgumentSite(), index);
    CHECK(findByLabel(result, "guessed_t") == nullptr);
    CHECK(findByLabel(result, "real_t") != nullptr);
}

TEST_CASE("completeConfigDb: typeResolved 為 false 不進 TypeArgument，但進 FieldName；true 的對照組要進",
          "[completion]") {
    ConfigDbKeyIndex index;
    auto polluted = makeEntry(ConfigDbOp::Set, "k_polluted", "wrap#(<error>)", "a.sv", 1);
    polluted.typeResolved = false;
    index.entries.push_back(polluted);
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k_ok", "real_t", "b.sv", 1));

    auto typeArg = completeConfigDb(typeArgumentSite(), index);
    CHECK(findByLabel(typeArg, "wrap#(<error>)") == nullptr);
    CHECK(findByLabel(typeArg, "real_t") != nullptr);

    auto field = completeConfigDb(fieldNameSite(std::nullopt), index);
    CHECK(findByLabel(field, "k_polluted") != nullptr);
    CHECK(findByLabel(field, "k_ok") != nullptr);
}

TEST_CASE("completeConfigDb: fromForcedSpecialization 不降權", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k_forced", "int", "a.sv", 1,
                                      SourceOrigin::User, /*fromForcedSpecialization=*/true));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k_normal", "int", "b.sv", 1,
                                      SourceOrigin::User, /*fromForcedSpecialization=*/false));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 2);
    // 排序鍵（typeMatches/origin/occurrences/label）不看 fromForcedSpecialization，
    // 兩者其餘欄位相同，所以照字典序排列：k_forced 在 k_normal 之前。
    CHECK(result[0].label == "k_forced");
    CHECK(result[1].label == "k_normal");
}

TEST_CASE("completeConfigDb: typeMatches——resolvedTypeName 相符", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "", "my_cfg"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].typeMatches);
}

TEST_CASE("completeConfigDb: typeMatches——typeName 相符", "[completion]") {
    ConfigDbKeyIndex index;
    ConfigDbKeyEntry entry = makeEntry(ConfigDbOp::Set, "k", "alias_t");
    entry.typeName = "raw_written_t";
    index.entries.push_back(entry);

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "", "raw_written_t"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].typeMatches);
}

TEST_CASE("completeConfigDb: typeMatches——都不符", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "", "other_t"), index);
    REQUIRE(result.size() == 1);
    CHECK_FALSE(result[0].typeMatches);
}

TEST_CASE("completeConfigDb: typeMatches 排最前，即使 occurrences 少、origin 是 Library",
         "[completion]") {
    ConfigDbKeyIndex index;
    // 不相符但 occurrences 多、origin User。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "popular", "other_t", "a.sv", 1,
                                      SourceOrigin::User));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "popular", "other_t", "b.sv", 2,
                                      SourceOrigin::User));
    // 相符但只有一筆、origin Library。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "matching", "my_cfg", "lib.svh", 1,
                                      SourceOrigin::Library));

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "", "my_cfg"), index);
    REQUIRE(result.size() == 2);
    CHECK(result[0].label == "matching");
    CHECK(result[0].typeMatches);
    CHECK(result[1].label == "popular");
}

TEST_CASE("completeConfigDb: 排序鍵——typeMatches 優先於 origin", "[completion]") {
    ConfigDbKeyIndex index;
    // User，但不相符。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "user_no_match", "other_t", "a.sv", 1,
                                      SourceOrigin::User));
    // Library，但相符。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "lib_match", "my_cfg", "lib.svh", 1,
                                      SourceOrigin::Library));

    auto result = completeConfigDb(fieldNameSite(std::nullopt, "", "my_cfg"), index);
    REQUIRE(result.size() == 2);
    CHECK(result[0].label == "lib_match");
    CHECK(result[1].label == "user_no_match");
}

TEST_CASE("completeConfigDb: 排序鍵——origin 優先於 occurrences", "[completion]") {
    ConfigDbKeyIndex index;
    // Library，occurrences 多。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "lib_popular", "int", "lib.svh", 1,
                                      SourceOrigin::Library));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "lib_popular", "int", "lib.svh", 2,
                                      SourceOrigin::Library));
    // User，occurrences 少。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "user_rare", "int", "a.sv", 1,
                                      SourceOrigin::User));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 2);
    CHECK(result[0].label == "user_rare");
    CHECK(result[1].label == "lib_popular");
}

TEST_CASE("completeConfigDb: 排序鍵——occurrences 優先於 label", "[completion]") {
    ConfigDbKeyIndex index;
    // label 字典序在後（z），但 occurrences 多。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "z_popular", "int", "a.sv", 1));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "z_popular", "int", "b.sv", 2));
    // label 字典序在前（a），但 occurrences 少。
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "a_rare", "int", "c.sv", 1));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 2);
    CHECK(result[0].label == "z_popular");
    CHECK(result[1].label == "a_rare");
}

TEST_CASE("completeConfigDb: Library 候選排在 User 之後，detail 標明", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "lib_key", "int", "uvm_root.svh", 42,
                                      SourceOrigin::Library));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].origin == SourceOrigin::Library);
    CHECK(result[0].detail.find("UVM library") != std::string::npos);
}

TEST_CASE("completeConfigDb: 代表位置——User 優先於 Library，即使 Library 先進 index",
         "[completion]") {
    // F3：isBetterRepresentative 若把 `return candidateUser;` 反過來寫成
    // `return !candidateUser;`，Library 會被誤判成「比較好的代表」。用 Library
    // 先插入、User 後插入來確保不是插入順序剛好讓它綠。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "lib.svh", 1,
                                      SourceOrigin::Library));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "user.sv", 99,
                                      SourceOrigin::User));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].detail.find("user.sv:99") != std::string::npos);
}

TEST_CASE("completeConfigDb: 代表位置——User 優先於 Library，User 先進 index",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "user.sv", 99,
                                      SourceOrigin::User));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "lib.svh", 1,
                                      SourceOrigin::Library));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].detail.find("user.sv:99") != std::string::npos);
}

TEST_CASE("completeConfigDb: 代表位置——同檔案不同行，取行號較小者", "[completion]") {
    // F3：isBetterRepresentative 若把 `candidate.line < current.line` 反過來，
    // 這條會挑到行號較大的那筆。
    // 行號故意選 3 與 12：「env.sv:12」不含「env.sv:3」這個子字串（反過來也
    // 不含），用 std::string::find 判斷才不會被數字前綴誤判成通過
    // （曾實測 50/5 那組會被 "env.sv:50" 包含 "env.sv:5" 掩蓋掉，mutation 測不出來）。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "env.sv", 12,
                                      SourceOrigin::User));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "env.sv", 3,
                                      SourceOrigin::User));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].detail.find("env.sv:3") != std::string::npos);
    CHECK(result[0].detail.find("env.sv:12") == std::string::npos);
}

TEST_CASE("completeConfigDb: detail 含檔名 basename、行號、另有 N 處", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int",
                                      "/abs/path/to/env.sv", 42));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int",
                                      "/abs/path/to/other.sv", 7));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].detail.find("env.sv:42") != std::string::npos);
    CHECK(result[0].detail.find("另有 1 處") != std::string::npos);
}

// ---- occurrences 以 (realPath, offset, op, typeName, fieldName, instName) 去重（backlog「補全的 occurrences 在 include 又當根檔案時灌大」）----

TEST_CASE("completeConfigDb: FieldName 計數——同 realPath 同 offset 的兩筆只算一處", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "a.sv", 5, SourceOrigin::User));
    ConfigDbKeyEntry dup = makeEntry(ConfigDbOp::Set, "k", "int", "a_shown.sv", 5, SourceOrigin::Library);
    dup.realPath = "a.sv";
    dup.offset = 5;
    index.entries.push_back(dup);

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
    CHECK(result[0].detail.find("另有") == std::string::npos);
}

TEST_CASE("completeConfigDb: TypeArgument 計數——同 realPath 同 offset 的兩筆只算一處",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "a.sv", 5));
    ConfigDbKeyEntry dup = makeEntry(ConfigDbOp::Set, "k", "my_cfg", "a_shown.sv", 5);
    dup.realPath = "a.sv";
    dup.offset = 5;
    index.entries.push_back(dup);

    auto result = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
    CHECK(result[0].detail.find("另有") == std::string::npos);
}

TEST_CASE("completeConfigDb: 計數——同 realPath 不同 offset 算兩處，同 offset 不同 realPath 也算兩處",
         "[completion]") {
    {
        ConfigDbKeyIndex index;
        ConfigDbKeyEntry a = makeEntry(ConfigDbOp::Set, "k", "int");
        ConfigDbKeyEntry b = makeEntry(ConfigDbOp::Set, "k", "int");
        a.realPath = b.realPath = "same.sv";
        a.offset = 10;
        b.offset = 20;
        index.entries.push_back(a);
        index.entries.push_back(b);
        auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].occurrences == 2);
        auto typeResult = completeConfigDb(typeArgumentSite(), index);
        REQUIRE(typeResult.size() == 1);
        CHECK(typeResult[0].occurrences == 2);
    }
    {
        ConfigDbKeyIndex index;
        ConfigDbKeyEntry a = makeEntry(ConfigDbOp::Set, "k", "int");
        ConfigDbKeyEntry b = makeEntry(ConfigDbOp::Set, "k", "int");
        a.realPath = "x.sv";
        b.realPath = "y.sv";
        a.offset = b.offset = 10;
        index.entries.push_back(a);
        index.entries.push_back(b);
        auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].occurrences == 2);
        auto typeResult = completeConfigDb(typeArgumentSite(), index);
        REQUIRE(typeResult.size() == 1);
        CHECK(typeResult[0].occurrences == 2);
    }
}

TEST_CASE("completeConfigDb: 計數——同位置同 field 同型、instName 不同算兩處（巨集多次呼叫）",
         "[completion]") {
    // 巨集展開位置共用 (realPath, offset)，只靠 instName 分開（見
    // ModuleScopeCollectionTests「同一巨集被叫兩次」）。
    ConfigDbKeyIndex index;
    ConfigDbKeyEntry a = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    ConfigDbKeyEntry b = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    a.instName = "agent0";
    b.instName = "agent1";
    index.entries.push_back(a);
    index.entries.push_back(b);

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
    auto typeResult = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(typeResult.size() == 1);
    CHECK(typeResult[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: 計數——instName 一筆 nullopt、一筆有值算兩處", "[completion]") {
    ConfigDbKeyIndex index;
    ConfigDbKeyEntry a = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    ConfigDbKeyEntry b = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    b.instName = "agent1";
    index.entries.push_back(a);
    index.entries.push_back(b);

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: 計數——instName 一筆 nullopt、一筆空字串算兩處", "[completion]") {
    ConfigDbKeyIndex index;
    ConfigDbKeyEntry a = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    ConfigDbKeyEntry b = makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3);
    b.instName = "";
    index.entries.push_back(a);
    index.entries.push_back(b);

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: FieldName 計數——只差 fromDefaultParameters 的兩筆算一處",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3, SourceOrigin::User,
                                      false, true));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
}

TEST_CASE("completeConfigDb: 計數——同位置同 field 同型、op 不同（op 未知的 site）算兩處",
         "[completion]") {
    // site.op 為 nullopt 時 set／get 進同一群組，op 在鍵裡。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "k", "int", "m.svh", 3));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: 計數——同位置同 field、typeName 不同算兩處（同群組的 resolvedTypeName 相同）",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3,
                                      SourceOrigin::User, false, false, "t_a"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "m.svh", 3,
                                      SourceOrigin::User, false, false, "t_b"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

// TypeArgument 出口也要守 op 與 typeName（第三輪冷讀第 4 項）：上面兩條只走 FieldName，
// 若 TypeArgument 那邊自建鍵少掉這兩欄，沒有其他測試會紅。
TEST_CASE("completeConfigDb: TypeArgument 計數——同位置同 field 同型、op 不同算兩處",
          "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "k", "my_cfg", "m.svh", 3));

    auto result = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

TEST_CASE("completeConfigDb: TypeArgument 計數——同位置同 field、typeName 不同算兩處（resolvedTypeName 相同）",
          "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3,
                                      SourceOrigin::User, false, false, "t_a"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3,
                                      SourceOrigin::User, false, false, "t_b"));

    auto result = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 2);
}

// origin 與 fromForcedSpecialization 不進鍵，TypeArgument 出口也要守（第四輪冷讀 F4）：
// FieldName 那邊有專屬測試，TypeArgument 這邊原本兩筆 origin、旗標都相同。
TEST_CASE("completeConfigDb: TypeArgument 計數——同位置只差 origin 與 fromForcedSpecialization 的兩筆算一處",
          "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3,
                                      SourceOrigin::User, false));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3,
                                      SourceOrigin::Library, true));

    auto result = completeConfigDb(typeArgumentSite(), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
}

// TypeArgument 的群組以 label 分，不是以 resolvedTypeName 分（第五輪冷讀 F1）：裸名 my_cfg
// 在 prefix pkg::my_c 下補回限定路徑，label 和 pkg::my_cfg 相同，落在同一群組。callKey 不含
// resolvedTypeName，所以同位置、同 typeName 的這兩筆只算一處（MCP 會分兩列）。
TEST_CASE("completeConfigDb: TypeArgument 計數——同位置同 typeName、resolvedTypeName 不同但 label 相同算一處",
          "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "my_cfg", "m.svh", 3,
                                      SourceOrigin::User, false, false, "T"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "pkg::my_cfg", "m.svh", 3,
                                      SourceOrigin::User, false, false, "T"));

    auto result = completeConfigDb(typeArgumentSite("pkg::my_c"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "pkg::my_cfg");
    CHECK(result[0].occurrences == 1);
}

TEST_CASE("completeConfigDb: 計數——同位置只有 fromForcedSpecialization 不同，仍算一處", "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "a.sv", 5, SourceOrigin::User,
                                      /*fromForcedSpecialization=*/false));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int", "a.sv", 5, SourceOrigin::User,
                                      /*fromForcedSpecialization=*/true));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
}

TEST_CASE("completeConfigDb: 計數——同位置 User 與 Library 兩筆算一處，hasUser 與代表位置照舊",
         "[completion]") {
    // 重複的 entry 仍然參與 hasUser／代表位置的計算，只是不加計數。Library 先進 index。
    ConfigDbKeyIndex index;
    ConfigDbKeyEntry lib = makeEntry(ConfigDbOp::Set, "k", "int", "lib_view.svh", 7,
                                     SourceOrigin::Library);
    ConfigDbKeyEntry user = makeEntry(ConfigDbOp::Set, "k", "int", "user_view.sv", 7,
                                      SourceOrigin::User);
    lib.realPath = user.realPath = "p.sv";
    lib.offset = user.offset = 7;
    index.entries.push_back(lib);
    index.entries.push_back(user);

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].occurrences == 1);
    CHECK(result[0].origin == SourceOrigin::User);
    CHECK(result[0].detail.find("UVM library") == std::string::npos);
    CHECK(result[0].detail.find("user_view.sv:7") != std::string::npos);
}

TEST_CASE("completeConfigDb: 排序——同位置重複的群組不會因灌大的計數排到前面", "[completion]") {
    // X：兩筆同位置（一處）。Y：兩筆不同位置（兩處）。label 故意讓 X 字典序在前：
    // 灌大時兩者 occurrences 同為 2，X 靠 label 排前面；去重後 Y(2) 在 X(1) 前面。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "x_dup", "int", "a.sv", 1));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "x_dup", "int", "a.sv", 1));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "y_two", "int", "b.sv", 1));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "y_two", "int", "b.sv", 2));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 2);
    CHECK(result[0].label == "y_two");
    CHECK(result[1].label == "x_dup");
}

TEST_CASE("completeConfigDb: op 為 nullopt 且群組同時有 set 與 get，detail 看得出來",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "k", "int"));
    index.entries.push_back(makeEntry(ConfigDbOp::Get, "k", "int"));

    auto result = completeConfigDb(fieldNameSite(std::nullopt), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].detail.find("set") != std::string::npos);
    CHECK(result[0].detail.find("get") != std::string::npos);
}

TEST_CASE("completeConfigDb: TypeArgument 前綴過濾——package 限定名（修復輪 2 G1）",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "pkg::my_cfg"));

    CHECK_FALSE(completeConfigDb(typeArgumentSite("my_c"), index).empty());
    CHECK_FALSE(completeConfigDb(typeArgumentSite("pkg::my_c"), index).empty());
    CHECK_FALSE(completeConfigDb(typeArgumentSite("pkg::"), index).empty());
    CHECK(completeConfigDb(typeArgumentSite("other::my_c"), index).empty());
    CHECK(completeConfigDb(typeArgumentSite("cfg"), index).empty());
}

TEST_CASE("completeConfigDb: TypeArgument label——裸名 resolvedTypeName，限定路徑補回 label（修復輪 3 H1）",
         "[completion]") {
    // resolvedTypeName 是裸名（直接引用 class，TypePrinter 不印前綴）：
    // 使用者已打的限定路徑（typedPrefix 含 "::"）要補回候選 label，否則插入後
    // 的程式碼在沒有 import 該 package 時編不過。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "my_cfg"));

    {
        auto result = completeConfigDb(typeArgumentSite("pkg::my_c"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "pkg::my_cfg");
    }
    {
        auto result = completeConfigDb(typeArgumentSite("my_c"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "my_cfg");
    }
    {
        auto result = completeConfigDb(typeArgumentSite("pkg::"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "pkg::my_cfg");
    }
    CHECK(completeConfigDb(typeArgumentSite("pkg::x"), index).empty());
}

TEST_CASE("completeConfigDb: TypeArgument label——限定 resolvedTypeName，只整串比對（修復輪 3 H1）",
         "[completion]") {
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "pkg::my_cfg"));

    {
        auto result = completeConfigDb(typeArgumentSite("my_c"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "pkg::my_cfg");
    }
    {
        auto result = completeConfigDb(typeArgumentSite("pkg::my_c"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "pkg::my_cfg");
    }
    CHECK(completeConfigDb(typeArgumentSite("other::my_c"), index).empty());
    CHECK(completeConfigDb(typeArgumentSite("cfg"), index).empty());
}

TEST_CASE("completeConfigDb: TypeArgument 去重——最終 label 相同的裸名與 typedef 合併（修復輪 4 K1）",
         "[completion]") {
    // 裸名 "my_cfg"、typedef "pkg::my_cfg" 兩筆 resolvedTypeName 不同，但
    // prefix "pkg::my_c" 命中時（規則 1）兩者最終 label 都是 "pkg::my_cfg"——
    // 去重鍵若還是 resolvedTypeName 會回傳兩個 label 相同的候選。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_a", "my_cfg"));
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_b", "pkg::my_cfg"));

    {
        auto result = completeConfigDb(typeArgumentSite("pkg::my_c"), index);
        REQUIRE(result.size() == 1);
        CHECK(result[0].label == "pkg::my_cfg");
        CHECK(result[0].occurrences == 2);
    }
    {
        // 對照：prefix 不含 "::"，兩者各自命中規則 1/2，label 不同，不合併。
        auto result = completeConfigDb(typeArgumentSite("my_c"), index);
        REQUIRE(result.size() == 2);
        CHECK(findByLabel(result, "my_cfg") != nullptr);
        CHECK(findByLabel(result, "pkg::my_cfg") != nullptr);
    }
}

TEST_CASE("completeConfigDb: TypeArgument label——qualifiedPrefix 補回多層限定路徑要用 rfind（修復輪 4 K3）",
         "[completion]") {
    // qualifiedPrefix 若改用 find（第一個 "::"）而不是 rfind（最後一個），
    // prefix "a::b::my_c" 補回裸名 label 時會切成 "a::" + "my_cfg"，
    // 丟掉使用者已打的 "b::" 那一段。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "my_cfg"));

    auto result = completeConfigDb(typeArgumentSite("a::b::my_c"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "a::b::my_cfg");
}

TEST_CASE("completeConfigDb: TypeArgument label——規則 3 只在 resolvedTypeName 未限定時適用（修復輪 4 K3）",
         "[completion]") {
    // resolvedTypeName 已經帶限定路徑（typedef 印出的 "my_pkg::cfg"）時，規則 3
    // 的守衛 `!typeQualified` 要擋下它。prefix 是 "other::my"：規則 1 不命中
    // （"my_pkg::cfg" 不以 "other::my" 開頭），但 prefix 的最後一段 "my" 正好是
    // "my_pkg::cfg" 整串的開頭——拿掉守衛時規則 3 會命中，產生
    // "other::my_pkg::cfg" 這種重複限定的候選。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "my_pkg::cfg"));

    CHECK(completeConfigDb(typeArgumentSite("other::my"), index).empty());
}

TEST_CASE("completeConfigDb: TypeArgument label——多層限定路徑用 rfind 取最後一段（修復輪 3 H1）",
         "[completion]") {
    // 守住 rfind：用 find 的話 tail 會切成 "b::my_cfg"，"my_c" 就命中不了。
    ConfigDbKeyIndex index;
    index.entries.push_back(makeEntry(ConfigDbOp::Set, "field_one", "a::b::my_cfg"));

    auto result = completeConfigDb(typeArgumentSite("my_c"), index);
    REQUIRE(result.size() == 1);
    CHECK(result[0].label == "a::b::my_cfg");
}

TEST_CASE("completeConfigDb: 端到端——package 限定型別，typedPrefix 只打最後一段也能命中（修復輪 2 G1）",
         "[completion]") {
    // 實測（修復輪 2）：slang 的 Type::toString()（third_party/slang
    // source/ast/types/TypePrinter.cpp ClassType::visit）對一般 class 型別
    // 從不印 package 前綴，只有 typedef（TypeAliasType::visit）在
    // skipTypeDefs=true 時才會印 getLexicalPath(parentScope) + 別名名稱。
    // 所以要重現 G1 的現況（resolvedTypeName 帶 "pkg::" 前綴），型別要透過
    // package 內的 typedef 引用，直接 `class my_cfg; endclass` 引用印出來
    // 只有 "my_cfg"，不會觸發這個 bug。
    auto compilation = compileWithStub(R"sv(
        package pkg;
          import uvm_pkg::*;
          class my_cfg_impl; endclass
          typedef my_cfg_impl my_cfg;
        endpackage
        package p2;
          import uvm_pkg::*;
          class env_c;
            function void build();
              pkg::my_cfg v;
              uvm_config_db#(pkg::my_cfg)::set(null, "*", "field_one", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    REQUIRE_FALSE(index.entries.empty());
    // 實際印出來的值（斷言用實際值，不猜格式）：resolvedTypeName == "pkg::my_cfg"。
    CHECK(index.entries[0].resolvedTypeName == "pkg::my_cfg");

    auto marked = R"(uvm_config_db#(my_c▮)";
    MarkedCursor cursor = splitCursor(marked);
    auto site = classifyCompletionSite(cursor.text, cursor.offset);
    REQUIRE(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(cursor.text.substr(site.replaceBegin, site.replaceEnd - site.replaceBegin) == "my_c");

    auto result = completeConfigDb(site, index);
    REQUIRE_FALSE(result.empty());
    // 實際印出來看 resolvedTypeName 長什麼樣（斷言用實際值，不猜格式）。
    CHECK(result[0].label == index.entries[0].resolvedTypeName);
}

TEST_CASE("completeConfigDb: 端到端——真的 SV 編譯、收集、建 index、分類、補全", "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package p;
          import uvm_pkg::*;
          class my_cfg; endclass
          class env_c;
            function void build();
              my_cfg v;
              uvm_config_db#(my_cfg)::set(null, "*", "field_one", v);
              uvm_config_db#(my_cfg)::set(null, "*", "field_two", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());

    auto marked = R"(uvm_config_db#(my_cfg)::get(this, "", "field▮)";
    MarkedCursor cursor = splitCursor(marked);
    auto site = classifyCompletionSite(cursor.text, cursor.offset);
    REQUIRE(site.kind == CompletionSiteKind::FieldName);

    auto result = completeConfigDb(site, index);
    REQUIRE_FALSE(result.empty());
    CHECK(result[0].label == "field_one");
    CHECK(result[0].typeMatches);
}

TEST_CASE("completeConfigDb: 端到端——直接引用 class，補全後整段文字不變／限定路徑補回（修復輪 3 H1/H2）",
         "[completion]") {
    // 直接引用 class：resolvedTypeName 是裸名 "my_cfg"（third_party/slang
    // TypePrinter.cpp ClassType::visit 不印前綴）。
    auto compilation = compileWithStub(R"sv(
        package pkg;
          import uvm_pkg::*;
          class my_cfg; endclass
          class env_c;
            function void build();
              my_cfg v;
              uvm_config_db#(pkg::my_cfg)::set(null, "*", "field_one", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    REQUIRE_FALSE(index.entries.empty());
    CHECK(index.entries[0].resolvedTypeName == "my_cfg");

    auto applyFirstCandidate = [&](std::string_view marked) -> std::string {
        MarkedCursor cursor = splitCursor(marked);
        auto site = classifyCompletionSite(cursor.text, cursor.offset);
        auto result = completeConfigDb(site, index);
        if (result.empty())
            return {};
        std::string text(cursor.text);
        return text.substr(0, site.replaceBegin) + result[0].label + text.substr(site.replaceEnd);
    };

    CHECK(applyFirstCandidate(R"(uvm_config_db#(pkg::my_c▮)") == "uvm_config_db#(pkg::my_cfg");
    CHECK(applyFirstCandidate(R"(uvm_config_db#(my_c▮)") == "uvm_config_db#(my_cfg");
}

TEST_CASE("completeConfigDb: 端到端——typedef 限定路徑帶空白，補全後整段文字正確（修復輪 3 H2）",
         "[completion]") {
    auto compilation = compileWithStub(R"sv(
        package pkg;
          import uvm_pkg::*;
          class my_cfg_impl; endclass
          typedef my_cfg_impl my_cfg;
        endpackage
        package p2;
          import uvm_pkg::*;
          class env_c;
            function void build();
              pkg::my_cfg v;
              uvm_config_db#(pkg::my_cfg)::set(null, "*", "field_one", v);
            endfunction
          endclass
        endpackage
    )sv");

    auto accesses = collectConfigDbAccesses(*compilation);
    auto index = buildConfigDbKeyIndex(accesses, *compilation->getSourceManager());
    REQUIRE_FALSE(index.entries.empty());
    CHECK(index.entries[0].resolvedTypeName == "pkg::my_cfg");

    auto marked = R"(uvm_config_db#(pkg :: my_c▮)";
    MarkedCursor cursor = splitCursor(marked);
    auto site = classifyCompletionSite(cursor.text, cursor.offset);
    REQUIRE(site.kind == CompletionSiteKind::TypeArgument);
    CHECK(site.typedPrefix == "pkg::my_c");

    auto result = completeConfigDb(site, index);
    REQUIRE_FALSE(result.empty());
    CHECK(result[0].label == "pkg::my_cfg");

    std::string text(cursor.text);
    std::string applied =
        text.substr(0, site.replaceBegin) + result[0].label + text.substr(site.replaceEnd);
    CHECK(applied == "uvm_config_db#(pkg::my_cfg");
}
