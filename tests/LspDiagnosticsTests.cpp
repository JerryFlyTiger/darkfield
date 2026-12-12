// snapshotLspDiagnostics 的表格測試（設計稿 08 §2.2、§5）：range 換算與檔案對應。
// 不經 Analyzer——直接餵 slang::SourceManager 與 darkfield::Diagnostic。

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "Diagnostic.h"
#include "lsp/Analyzer.h"
#include "lsp/LspDiagnostics.h"
#include "model/FileNames.h"
#include "slang/text/SourceManager.h"

using namespace darkfield;

namespace {

const std::string kPath = "/ws/t.sv";
const std::string kUri = "file:///ws/t.sv";

/// 組一份只含一個 uri 的 uriByPath，鍵的正規化方式與 snapshotLspDiagnostics 內部一致。
std::map<std::string, std::string> uriByPathFor(const std::string& path, const std::string& uri) {
    return {{weaklyCanonicalAbsolute(std::filesystem::path(path)), uri}};
}

/// 在一份 SourceManager 裡塞一筆 offset 處的診斷，回傳快照結果。
LspDiagnosticsByUri snapshotOne(std::string_view text, size_t offset,
                                const std::map<std::string, std::string>& uriByPath,
                                Severity severity = Severity::Error) {
    slang::SourceManager sm;
    auto buffer = sm.assignText(kPath, text);
    Diagnostic diag;
    diag.code = "TEST-1";
    diag.severity = severity;
    diag.message = "測試訊息";
    diag.location = slang::SourceLocation(buffer.id, offset);
    return snapshotLspDiagnostics(std::span(&diag, 1), sm, uriByPath);
}

} // namespace

struct Row {
    std::string_view description;
    std::string_view text;
    size_t offset;
    Utf16Position expectedStart;
    Utf16Position expectedEnd;
};

// range.start 是 offset 換算的 UTF-16 位置；range.end 是同一行往後吃完
// [A-Za-z0-9_$] 的位置（設計稿 08 §2.2）。
const std::vector<Row> kRows = {
    // ASCII：錨點在識別字開頭。
    {"ASCII", "int get_x;\n", 4, {0, 4}, {0, 9}},
    // 行首有中文註解：第二行的位置不受第一行的多位元組字元影響。
    {"行首中文註解", "// 中文\nxx;\n", 10, {1, 0}, {1, 2}},
    // 行首有 emoji（surrogate pair）：同一行裡，emoji 佔 2 個 UTF-16 code unit。
    {"emoji（surrogate pair）", "  \xF0\x9F\x98\x80get_e;\n", 6, {0, 4}, {0, 9}},
    // CRLF：行尾是 "\r\n"，第二行的位置從行首重新算起。
    {"CRLF", "class c;\r\n  int get_f;\r\nendclass\r\n", 16, {1, 6}, {1, 11}},
    // 錨點在識別字中間：range 仍然吃完剩下的識別字字元，不回頭。
    {"錨點在識別字中間", "int get_g;\n", 6, {0, 6}, {0, 9}},
    // 錨點在行尾（換行字元本身）：换行不是識別字字元，start == end。
    {"錨點在行尾", "int get_j;\n", 10, {0, 10}, {0, 10}},
    // reviewer F3：識別字字元類別含 '$'（[A-Za-z0-9_$]），"get_$x" 要整段吃完，
    // 不能在 '$' 處提前截斷。
    {"識別字含 $", "int get_$x;\n", 4, {0, 4}, {0, 10}},
};

TEST_CASE("snapshotLspDiagnostics: range 換算", "[lsp_diagnostics]") {
    for (const Row& row : kRows) {
        INFO(row.description);
        auto uriByPath = uriByPathFor(kPath, kUri);
        auto result = snapshotOne(row.text, row.offset, uriByPath);
        REQUIRE(result.count(kUri) == 1);
        REQUIRE(result.at(kUri).size() == 1);
        const LspDiagnostic& diag = result.at(kUri)[0];
        CHECK(diag.code == "TEST-1");
        CHECK(diag.message == "測試訊息");
        CHECK(diag.range.start == row.expectedStart);
        CHECK(diag.range.end == row.expectedEnd);
    }
}

TEST_CASE("snapshotLspDiagnostics: 檔案不在 uriByPath 就丟掉這筆", "[lsp_diagnostics]") {
    // uriByPath 只認得另一個路徑，kPath 這份文件的診斷（例如 include 進來的檔案、
    // .darkfield.json 裡沒開啟的檔案）不出現。
    auto uriByPath = uriByPathFor("/elsewhere/other.sv", "file:///elsewhere/other.sv");
    auto result = snapshotOne("int get_x;\n", 4, uriByPath);
    CHECK(result.empty());
}

TEST_CASE("snapshotLspDiagnostics: severity 三種對應", "[lsp_diagnostics]") {
    auto uriByPath = uriByPathFor(kPath, kUri);
    CHECK(snapshotOne("int get_x;\n", 4, uriByPath, Severity::Error).at(kUri)[0].severity == 1);
    CHECK(snapshotOne("int get_x;\n", 4, uriByPath, Severity::Warning).at(kUri)[0].severity == 2);
    CHECK(snapshotOne("int get_x;\n", 4, uriByPath, Severity::Info).at(kUri)[0].severity == 3);
}

TEST_CASE("toLspJson: 欄位形狀（設計稿 08 §2.2）", "[lsp_diagnostics]") {
    LspDiagnostic diag;
    diag.code = "CFGDB-001";
    diag.severity = 1;
    diag.message = "message";
    diag.range = LspRange{{1, 2}, {1, 7}};

    nlohmann::json j = toLspJson(diag);
    CHECK(j["code"] == "CFGDB-001");
    CHECK(j["severity"] == 1);
    CHECK(j["message"] == "message");
    CHECK(j["source"] == "darkfield");
    CHECK(j["range"]["start"] == nlohmann::json{{"line", 1}, {"character", 2}});
    CHECK(j["range"]["end"] == nlohmann::json{{"line", 1}, {"character", 7}});
}

// ---- related（relatedInformation）----

namespace {

/// 兩個檔案 + 一筆診斷（在 t.sv）帶 related。related 的 SourceLocation 由呼叫端組。
struct RelatedFixture {
    slang::SourceManager sm;
    slang::BufferID main;
    slang::BufferID other;
    RelatedFixture() {
        main = sm.assignText(kPath, "int get_x;\n").id;
        other = sm.assignText("/ws/other dir/o.sv", "\n  set_y;\n").id;
    }
    LspDiagnosticsByUri run(std::vector<RelatedLocation> related,
                            const std::map<std::string, std::string>& uriByPath) {
        Diagnostic diag;
        diag.code = "TEST-1";
        diag.message = "m";
        diag.location = slang::SourceLocation(main, 4);
        diag.related = std::move(related);
        return snapshotLspDiagnostics(std::span(&diag, 1), sm, uriByPath);
    }
};

} // namespace

TEST_CASE("snapshotLspDiagnostics: related 指向已開啟檔案用 client 的原始 uri", "[lsp_diagnostics]") {
    RelatedFixture f;
    // 原始 uri 刻意與 pathToUri 的輸出不同（大小寫的 %XX 與 localhost）。
    const std::string rawUri = "file://localhost/ws/other%20dir/o.sv";
    std::map<std::string, std::string> uriByPath = uriByPathFor(kPath, kUri);
    uriByPath[weaklyCanonicalAbsolute(std::filesystem::path("/ws/other dir/o.sv"))] = rawUri;

    auto result = f.run({{slang::SourceLocation(f.other, 3), "set here"}}, uriByPath);
    REQUIRE(result.at(kUri).size() == 1);
    const auto& related = result.at(kUri)[0].related;
    REQUIRE(related.size() == 1);
    CHECK(related[0].uri == rawUri);
    CHECK(related[0].message == "set here");
    CHECK(related[0].range.start == Utf16Position{1, 2});
    CHECK(related[0].range.end == Utf16Position{1, 7});
}

TEST_CASE("snapshotLspDiagnostics: related 指向未開啟檔案用 file:// URI", "[lsp_diagnostics]") {
    RelatedFixture f;
    auto result = f.run({{slang::SourceLocation(f.other, 3), "set here"}},
                        uriByPathFor(kPath, kUri));
    REQUIRE(result.at(kUri).size() == 1);
    const auto& related = result.at(kUri)[0].related;
    REQUIRE(related.size() == 1);
    CHECK(related[0].uri == "file:///ws/other%20dir/o.sv");
    CHECK(related[0].range.start == Utf16Position{1, 2});
    CHECK(related[0].range.end == Utf16Position{1, 7});
}

TEST_CASE("snapshotLspDiagnostics: related 位置無效就跳過該筆", "[lsp_diagnostics]") {
    RelatedFixture f;
    auto result = f.run({{slang::SourceLocation(), "invalid"},
                         {slang::SourceLocation(f.other, 3), "ok"}},
                        uriByPathFor(kPath, kUri));
    REQUIRE(result.at(kUri).size() == 1); // 診斷本身保留
    const auto& related = result.at(kUri)[0].related;
    REQUIRE(related.size() == 1);
    CHECK(related[0].message == "ok");
}

TEST_CASE("snapshotLspDiagnostics: related 不同檔案、range 相同，兩筆都保留", "[lsp_diagnostics]") {
    RelatedFixture f;
    auto third = f.sm.assignText("/ws/third.sv", "\n  set_y;\n").id;
    // other 與 third 的內容相同，offset 3 換算出同一個 range，只有 uri 不同。
    auto result = f.run({{slang::SourceLocation(f.other, 3), "in other"},
                         {slang::SourceLocation(third, 3), "in third"}},
                        uriByPathFor(kPath, kUri));
    const auto& related = result.at(kUri)[0].related;
    REQUIRE(related.size() == 2);
    CHECK(related[0].range == related[1].range);
    CHECK(related[0].uri == "file:///ws/other%20dir/o.sv");
    CHECK(related[1].uri == "file:///ws/third.sv");
}

TEST_CASE("snapshotLspDiagnostics: related 依 (uri, range) 去重", "[lsp_diagnostics]") {
    RelatedFixture f;
    // 同一路徑再塞一個 BufferID（include 又當根檔案的情形）。
    auto other2 = f.sm.assignText("/ws/other dir/./o.sv", "\n  set_y;\n").id;
    REQUIRE(other2 != f.other);
    auto result = f.run({{slang::SourceLocation(f.other, 3), "first"},
                         {slang::SourceLocation(other2, 3), "dup"},
                         {slang::SourceLocation(f.other, 0), "second"}},
                        uriByPathFor(kPath, kUri));
    const auto& related = result.at(kUri)[0].related;
    REQUIRE(related.size() == 2);
    CHECK(related[0].message == "first");
    CHECK(related[1].message == "second");
}

TEST_CASE("toLspJson: related 的完整形狀", "[lsp_diagnostics]") {
    LspDiagnostic diag;
    diag.code = "CFGDB-001";
    diag.message = "message";
    diag.related.push_back({"file:///a.sv", LspRange{{3, 4}, {3, 9}}, "set here"});

    nlohmann::json j = toLspJson(diag);
    REQUIRE(j.contains("relatedInformation"));
    CHECK(j["relatedInformation"] ==
          nlohmann::json::array({nlohmann::json{
              {"location",
               {{"uri", "file:///a.sv"},
                {"range",
                 {{"start", {{"line", 3}, {"character", 4}}},
                  {"end", {{"line", 3}, {"character", 9}}}}}}},
              {"message", "set here"}}}));
}

TEST_CASE("toLspJson: 沒有 related 就沒有 relatedInformation 欄位", "[lsp_diagnostics]") {
    LspDiagnostic diag;
    CHECK_FALSE(toLspJson(diag).contains("relatedInformation"));
}

TEST_CASE("pathToUri: 編碼與來回轉換", "[lsp_diagnostics]") {
    CHECK(pathToUri("/a/b.sv") == "file:///a/b.sv");
    CHECK(pathToUri("/a b/c.sv") == "file:///a%20b/c.sv");
    CHECK(pathToUri("/a/c中.sv") == "file:///a/c%E4%B8%AD.sv");
    CHECK(pathToUri("/a/x#y?z%w.sv") == "file:///a/x%23y%3Fz%25w.sv");
    CHECK(pathToUri("/a-b_c.d~e/f.sv") == "file:///a-b_c.d~e/f.sv");
    CHECK_FALSE(pathToUri(""));
    CHECK_FALSE(pathToUri("rel/a.sv"));

    for (const char* p : {"/a/b.sv", "/a b/c.sv", "/a/c中.sv", "/a/x#y?z%w.sv", "/a/\xF0\x9F\x98\x80.sv"}) {
        INFO(p);
        auto uri = pathToUri(p);
        REQUIRE(uri);
        CHECK(uriToPath(*uri) == std::filesystem::path(p));
    }
}
