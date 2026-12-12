// dedupeDiagnostics（決策 71）：同路徑、同 offset、同碼、同訊息去重。

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "Diagnostic.h"
#include "analysis/DiagnosticDedup.h"
#include "slang/text/SourceManager.h"

using namespace darkfield;

namespace {

Diagnostic makeDiag(std::string code, std::string message, slang::SourceLocation loc) {
    Diagnostic d;
    d.code = std::move(code);
    d.severity = Severity::Error;
    d.message = std::move(message);
    d.location = loc;
    return d;
}

/// 同一個實體檔案 readSource 兩次：兩個不同 BufferID、同路徑（include 又當根檔案的形狀）。
struct TwoBuffers {
    std::filesystem::path path;
    slang::SourceManager sm;
    slang::BufferID first, second;
    TwoBuffers() {
        path = std::filesystem::temp_directory_path() /
               ("df-dedup-" + std::to_string(::getpid()) + ".sv");
        std::ofstream(path) << "package p;\nendpackage\n// 0123456789\n";
        auto a = sm.readSource(path, /*library=*/nullptr);
        auto b = sm.readSource(path, /*library=*/nullptr);
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        first = a->id;
        second = b->id;
    }
    ~TwoBuffers() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("dedupeDiagnostics：前提——同一檔案兩次 readSource 是不同 BufferID、同路徑", "[dedupe]") {
    TwoBuffers t;
    CHECK(t.first != t.second);
    CHECK(t.sm.getFullPath(t.first) == t.sm.getFullPath(t.second));
}

TEST_CASE("dedupeDiagnostics：同路徑、同 offset、同碼、同訊息只留第一筆", "[dedupe]") {
    TwoBuffers t;
    auto out = dedupeDiagnostics({makeDiag("C-1", "m", {t.first, 5}), makeDiag("C-1", "m", {t.second, 5})}, t.sm);
    REQUIRE(out.size() == 1);
    CHECK(out[0].location.buffer() == t.first);
}

TEST_CASE("dedupeDiagnostics：只差訊息、碼或 offset 都保留", "[dedupe]") {
    TwoBuffers t;
    CHECK(dedupeDiagnostics({makeDiag("C-1", "m", {t.first, 5}), makeDiag("C-1", "n", {t.second, 5})}, t.sm).size() == 2);
    CHECK(dedupeDiagnostics({makeDiag("C-1", "m", {t.first, 5}), makeDiag("C-2", "m", {t.second, 5})}, t.sm).size() == 2);
    CHECK(dedupeDiagnostics({makeDiag("C-1", "m", {t.first, 5}), makeDiag("C-1", "m", {t.second, 6})}, t.sm).size() == 2);
}

TEST_CASE("dedupeDiagnostics：順序不變，重複的那筆被拿掉", "[dedupe]") {
    TwoBuffers t;
    auto out = dedupeDiagnostics({makeDiag("X", "m", {t.first, 1}), makeDiag("Y", "m", {t.first, 2}),
                                  makeDiag("X", "m", {t.second, 1}), makeDiag("Z", "m", {t.second, 3})},
                                 t.sm);
    REQUIRE(out.size() == 3);
    CHECK(out[0].code == "X");
    CHECK(out[1].code == "Y");
    CHECK(out[2].code == "Z");
}

// NoLocation 的 BufferID 不是 0，valid() 為真，但不是檔案位置（2026-11-05 mutation E4 實測得知）。
TEST_CASE("dedupeDiagnostics：不是檔案位置（NoLocation、預設建構）不去重", "[dedupe]") {
    slang::SourceManager sm;
    REQUIRE(slang::SourceLocation::NoLocation.valid());
    auto out = dedupeDiagnostics({makeDiag("X", "m", slang::SourceLocation::NoLocation),
                                  makeDiag("X", "m", slang::SourceLocation::NoLocation)},
                                 sm);
    CHECK(out.size() == 2);
    out = dedupeDiagnostics({makeDiag("X", "m", slang::SourceLocation()),
                             makeDiag("X", "m", slang::SourceLocation())},
                            sm);
    CHECK(out.size() == 2);
}

// 兩個不同巨集展開 buffer 的 offset 都從 0 起算、getFullPath 都是空字串；
// 不擋 isFileLoc 就會被當成同一個位置併掉。
TEST_CASE("dedupeDiagnostics：不同巨集展開位置不去重", "[dedupe]") {
    TwoBuffers t;
    slang::SourceLocation orig{t.first, 5};
    slang::SourceRange range{orig, orig + 3};
    auto m1 = t.sm.createExpansionLoc(orig, range, std::string_view("M1"));
    auto m2 = t.sm.createExpansionLoc(orig, range, std::string_view("M2"));
    REQUIRE(t.sm.isMacroLoc(m1));
    REQUIRE(t.sm.isMacroLoc(m2));
    REQUIRE(m1.buffer() != m2.buffer());
    REQUIRE(m1.offset() == m2.offset());
    auto out = dedupeDiagnostics({makeDiag("X", "m", m1), makeDiag("X", "m", m2)}, t.sm);
    CHECK(out.size() == 2);
}

// assignText 不給路徑時命名為 <unnamed_bufferN>，每個都不同；這條守的是「鍵含路徑」
// （2026-11-05 mutation M7：鍵拿掉路徑時這條變紅）。
TEST_CASE("dedupeDiagnostics：不同路徑、同 offset、同碼、同訊息都保留", "[dedupe]") {
    slang::SourceManager sm;
    auto a = sm.assignText("abc def");
    auto b = sm.assignText("abc def");
    REQUIRE(sm.getFullPath(a.id) != sm.getFullPath(b.id));
    auto out = dedupeDiagnostics({makeDiag("X", "m", {a.id, 1}), makeDiag("X", "m", {b.id, 1})}, sm);
    CHECK(out.size() == 2);
}
