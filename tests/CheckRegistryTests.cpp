// CheckRegistry —— 取代 renderAnalyze() 原本寫死的檢查清單（設計稿
// docs/design/06-open-core-plan.md §3 第 1 點）。
//
// 這裡只測登記表本身的行為：登記順序、串接方式、空表；不重複測各條檢查的
// 診斷內容（那些已經在 ConfigDbTypeMismatchTests.cpp、ConfigDbWildcardTests.cpp
// 裡覆蓋了）。

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "analysis/CheckRegistry.h"

using namespace darkfield;

namespace {

std::vector<Diagnostic> makeOne(std::string_view code) {
    Diagnostic diag;
    diag.code = std::string(code);
    return {diag};
}

std::vector<Diagnostic> fakeCheckA(std::span<const ConfigDbAccess>) {
    return makeOne("FAKE-A");
}

std::vector<Diagnostic> fakeCheckB(std::span<const ConfigDbAccess>) {
    return makeOne("FAKE-B");
}

} // namespace

TEST_CASE("registerFreeChecks: 登記的 code 依序正好是 001、004、005，不含 003",
          "[check_registry]") {
    CheckRegistry registry;
    registerFreeChecks(registry);

    auto entries = registry.entries();
    REQUIRE(entries.size() == 3);
    CHECK(entries[0].code == "CFGDB-001");
    CHECK(entries[1].code == "CFGDB-004");
    CHECK(entries[2].code == "CFGDB-005");

    for (const auto& entry : entries)
        CHECK(entry.code != "CFGDB-003");
}

TEST_CASE("CheckRegistry::runAll 依登記順序串接各檢查的輸出", "[check_registry]") {
    CheckRegistry registry;
    registry.add({"FAKE-A", fakeCheckA});
    registry.add({"FAKE-B", fakeCheckB});

    std::vector<ConfigDbAccess> accesses;
    auto diagnostics = registry.runAll(accesses);

    REQUIRE(diagnostics.size() == 2);
    CHECK(diagnostics[0].code == "FAKE-A");
    CHECK(diagnostics[1].code == "FAKE-B");
}

TEST_CASE("CheckRegistry::runAll 空註冊表回傳空", "[check_registry]") {
    CheckRegistry registry;
    std::vector<ConfigDbAccess> accesses;
    CHECK(registry.runAll(accesses).empty());
}
