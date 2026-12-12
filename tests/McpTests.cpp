// MCP server —— 協定層與兩支 tool。
// 規格：docs/design/03-mcp-server.md

#include <filesystem>
#include <fstream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <algorithm>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include "TestHelpers.h"
#include "analysis/CheckRegistry.h"
#include "mcp/Protocol.h"

using namespace darkfield;
using namespace darkfield::mcp;
using nlohmann::json;

namespace {

/// UVM 的 src 目錄，由 CMake 以 DARKFIELD_UVM_SRC_DIR 傳入
/// （與 RealUvmTests.cpp 共用同一個編譯定義）。
std::filesystem::path uvmSrcDir() {
    return std::filesystem::path(DARKFIELD_UVM_SRC_DIR);
}

/// McpTests 專用的暫存目錄：MCP 的輸入是**檔案路徑**，不是像其餘測試那樣直接
/// 餵文字給 SyntaxTree::fromText，所以這裡需要真的落地成檔案。
std::filesystem::path mcpTestTempDir() {
    auto dir = std::filesystem::temp_directory_path() / "darkfield_mcp_tests";
    std::filesystem::create_directories(dir);
    return dir;
}

std::string writeTempFile(const std::string& name, std::string_view content) {
    auto path = mcpTestTempDir() / name;
    std::ofstream out(path, std::ios::trunc);
    out << content;
    out.close();
    return path.string();
}

/// 送一則請求、解析回應。回應保證存在（呼叫端應只用在有 id 的請求上）。
json call(McpServer& server, const json& request) {
    auto response = server.handleLine(request.dump());
    REQUIRE(response.has_value());
    return json::parse(*response);
}

json toolCallRequest(int id, std::string_view toolName, const json& arguments) {
    return json{{"jsonrpc", "2.0"},
               {"id", id},
               {"method", "tools/call"},
               {"params", {{"name", toolName}, {"arguments", arguments}}}};
}

/// 路徑裡是否含有 `..` 這個目錄元素（未收斂）。
///
/// 第三輪冷讀發現的缺口：`is_absolute()` 加 `.filename() == 期望檔名` 兩條
/// 斷言都不會被「路徑中間夾著沒收斂的 `..`」戳破 —— `fs::absolute()` 不做這件
/// 事，那是 `lexically_normal()` 的職責。刻意走 `std::filesystem::path` 逐段
/// 比對，不用字串 `find("..")`：後者會誤判檔名本身就含有 `..` 的合法情況
/// （例如 `foo..bar.sv`），逐段比對只認完整的 `..` 目錄元素。
bool hasDotDotComponent(const std::filesystem::path& path) {
    for (const auto& part : path) {
        if (part == "..")
            return true;
    }
    return false;
}

/// O2 注入接縫測試專用的假檢查：不看 accesses，固定吐一筆帶有可辨識 code
/// 的診斷。用來證明 analyze 真的跑的是注入進 McpServer 的 registry，不是
/// renderAnalyze 自己另外建的一份（那份寫法在 O2 之前存在過）。
std::vector<Diagnostic> fakeInjectedCheck(std::span<const ConfigDbAccess>) {
    Diagnostic diag;
    diag.code = "FAKE-INJECTED";
    diag.severity = Severity::Warning;
    diag.message = "O2 注入接縫測試用的假診斷";
    return {diag};
}

} // namespace

// ---------------------------------------------------------------------------
// 1. initialize 回傳客戶端請求的版本
// ---------------------------------------------------------------------------

TEST_CASE("initialize 回傳客戶端請求的版本", "[mcp][protocol]") {
    McpServer server;

    json request = {{"jsonrpc", "2.0"},
                    {"id", 0},
                    {"method", "initialize"},
                    {"params",
                     {{"protocolVersion", "2025-11-25"},
                      {"capabilities", json::object()},
                      {"clientInfo", {{"name", "test"}, {"version", "0"}}}}}};

    json response = call(server, request);
    CHECK(response["id"] == 0);
    REQUIRE(response.contains("result"));
    CHECK(response["result"]["protocolVersion"] == "2025-11-25");
    // §1.3 明確警告：2025-11-25 沒有 resultType，那是 2026-07-28 才有的。
    CHECK_FALSE(response["result"].contains("resultType"));

    // §1.3：客戶端要求我們不支援的版本時，回我們自己支援的版本，不是照抄客戶端。
    json unsupportedRequest = request;
    unsupportedRequest["id"] = 1;
    unsupportedRequest["params"]["protocolVersion"] = "2026-07-28";
    json unsupportedResponse = call(server, unsupportedRequest);
    CHECK(unsupportedResponse["result"]["protocolVersion"] == "2025-11-25");
}

// ---------------------------------------------------------------------------
// 2. 未知 method 回 -32601，且不是帶 isError 的成功結果
// ---------------------------------------------------------------------------

TEST_CASE("未知 method 回 -32601", "[mcp][protocol]") {
    McpServer server;
    json response = call(server, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "totally/unknown"}});

    CHECK_FALSE(response.contains("result"));
    REQUIRE(response.contains("error"));
    CHECK(response["error"]["code"] == -32601);
}

// ---------------------------------------------------------------------------
// 3. 未知 tool 名稱回 protocol error
// ---------------------------------------------------------------------------

TEST_CASE("未知 tool 名稱回 protocol error", "[mcp][protocol]") {
    McpServer server;
    json response =
        call(server, toolCallRequest(3, "darkfield.no_such_tool", {{"files", json::array()}}));

    REQUIRE(response.contains("error"));
    CHECK_FALSE(response.contains("result"));
}

// ---------------------------------------------------------------------------
// 4. 檔案不存在回 isError: true 而非 protocol error（兩個方向都要試）
// ---------------------------------------------------------------------------

TEST_CASE("檔案不存在回 isError:true 而非 protocol error", "[mcp][tools]") {
    McpServer server;

    SECTION("方向一：檔案不存在 —— isError:true，不是 protocol error") {
        json response = call(
            server, toolCallRequest(4, "darkfield.analyze",
                                    {{"files", json::array({"/no/such/path/does_not_exist.sv"})}}));

        CHECK_FALSE(response.contains("error"));
        REQUIRE(response.contains("result"));
        CHECK(response["result"]["isError"] == true);
    }

    SECTION("方向二：檔案存在且合法 —— 不會被誤標成 isError") {
        auto stub = writeTempFile("valid_uvm_pkg.sv", darkfield::test::ConfigDbStub);
        json response =
            call(server, toolCallRequest(5, "darkfield.analyze", {{"files", json::array({stub})}}));

        REQUIRE(response.contains("result"));
        CHECK(response["result"]["isError"] == false);
    }
}

// ---------------------------------------------------------------------------
// 5. 有語法錯誤的輸入：compileErrors 非空，且 isError == false
// ---------------------------------------------------------------------------

TEST_CASE("語法錯誤的輸入回報 compileErrors，工具本身不算失敗", "[mcp][tools]") {
    auto badFile = writeTempFile("syntax_error.sv", R"sv(
        module m;
          int x
          int y;
        endmodule
    )sv");

    McpServer server;
    json response =
        call(server, toolCallRequest(6, "darkfield.analyze", {{"files", json::array({badFile})}}));

    REQUIRE(response.contains("result"));
    CHECK(response["result"]["isError"] == false);
    REQUIRE(response["result"].contains("structuredContent"));
    CHECK_FALSE(response["result"]["structuredContent"]["compileErrors"].empty());
}

// ---------------------------------------------------------------------------
// 6. 輸出的每一行都是合法 JSON，且不含裸換行
// ---------------------------------------------------------------------------

TEST_CASE("輸出不含裸換行，且是合法 JSON", "[mcp][protocol]") {
    McpServer server;

    // method 名稱本身帶換行字元 —— 會被塞進錯誤訊息裡。若序列化時沒有正確跳脫，
    // 輸出就會出現裸換行。
    json request = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "weird\nmethod\nname"}};
    auto response = server.handleLine(request.dump());

    REQUIRE(response.has_value());
    CHECK(response->find('\n') == std::string::npos);
    CHECK_NOTHROW(json::parse(*response));
}

// ---------------------------------------------------------------------------
// 7. fieldName 無法折疊時輸出 null 而非空字串
// ---------------------------------------------------------------------------

TEST_CASE("fieldName 無法折疊時輸出 null，不是空字串", "[mcp][tools]") {
    auto stub = writeTempFile("uvm_pkg_for_null_field.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("unfoldable_field.sv", R"sv(
        package user_pkg;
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

    McpServer server;
    json response = call(server, toolCallRequest(8, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 1);
    CHECK(accesses[0].at("fieldName").is_null());
    CHECK_FALSE(accesses[0].at("fieldName").is_string());
}

TEST_CASE("analyze 出口同時吐出 CFGDB-001 / 004 / 005", "[mcp][tools]") {
    // 檢查寫好了但沒接到出口 = 沒交付。這條守的是**接線**，不是檢查邏輯本身
    // （那些在 tests/ConfigDbWildcardTests.cpp）。新增檢查時如果忘了接進
    // renderAnalyze，這裡會紅。
    //
    // CFGDB-003 刻意不在這份清單裡（決策 34：語料實測全誤報，理由見
    // src/mcp/Tools.cpp 的 renderAnalyze 註解）。fixture 裡兩個 get() 都寫成
    // void'(...)，如果有人手滑把 checkConfigDbGetReturnIgnored 重新接回
    // renderAnalyze，下面的反向斷言會抓到。
    auto stub = writeTempFile("uvm_pkg_for_all_checks.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("all_checks.sv", R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int  n;
              byte b;
              // CFGDB-001：同一個 field 用 int set、用 byte get
              uvm_config_db#(int)::set(null, "", "mismatched", n);
              void'(uvm_config_db#(byte)::get(null, "", "mismatched", b));
              // CFGDB-004：field_name 裡的萬用字元
              uvm_config_db#(int)::set(null, "", "cfg_*", n);
              // CFGDB-005：get 端 inst_name 裡的萬用字元
              void'(uvm_config_db#(int)::get(null, "agent*", "plain", n));
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(9, "darkfield.analyze",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];

    std::vector<std::string> codes;
    for (const auto& diag : diagnostics)
        codes.push_back(diag.value("code", json()).get<std::string>());
    std::sort(codes.begin(), codes.end());

    // 這個**嚴格相等**比較同時守兩件事：三條檢查都有接上（正向），以及
    // CFGDB-003 刻意不出貨（反向，決策 34）—— fixture 裡兩個 get() 都寫成
    // void'(...)，手滑把 checkConfigDbGetReturnIgnored 接回 renderAnalyze 就會
    // 多出兩筆，codes 從 3 變 5，這一行自己就會紅（2026-09-20 mutation 實測）。
    // 不要把它弱化成「包含」類的比較，那會讓反向那一半靜默消失。
    CHECK(codes == std::vector<std::string>{"CFGDB-001", "CFGDB-004", "CFGDB-005"});

    // 嚴重度也要一路傳到出口：兩條新檢查是 warning，不是 error。
    for (const auto& diag : diagnostics) {
        INFO("code = " << diag.value("code", json()).get<std::string>());
        if (diag.value("code", json()) == "CFGDB-001")
            CHECK(diag.value("severity", json()) == "error");
        else
            CHECK(diag.value("severity", json()) == "warning");
    }
}

TEST_CASE("analyze 出口：檔案被 include 又當根檔案，CFGDB-001 只報一筆（決策 71）", "[mcp][tools][dedupe]") {
    // b.sv 被 a_dedupe_pkg.sv include，同時也是根檔案：兩個 BufferID、共用一份 FileData。
    auto stub = writeTempFile("uvm_pkg_for_dedupe.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_dedupe.sv", R"sv(
        package pb_dedupe;
          import uvm_pkg::*;
          class my_env;
            function void build();
              byte v;
              uvm_config_db#(int)::set(null, "", "k", 1);
              void'(uvm_config_db#(byte)::get(null, "", "k", v));
            endfunction
          endclass
        endpackage
    )sv");
    auto a = writeTempFile("a_dedupe_pkg.sv", "`include \"b_dedupe.sv\"\npackage pa_dedupe; endpackage\n");

    McpServer server;
    json response = call(server, toolCallRequest(11, "darkfield.analyze",
                                                 {{"files", json::array({stub, a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];
    int n = 0;
    for (const auto& diag : diagnostics)
        if (diag.value("code", json()) == "CFGDB-001")
            ++n;
    CHECK(n == 1);
}

TEST_CASE("compileErrors：語法錯誤的檔案被 include 又當根檔案，只報一筆（決策 72）",
          "[mcp][tools][dedupe]") {
    // 兩棵語法樹各 parse 一次 b.sv，slang 的 parse 診斷不跨 BufferID 去重。
    // 兩種根檔案順序都要成立：去重保留第一筆，順序不該影響筆數。
    auto b = writeTempFile("b_syntax_dedupe.sv", "package pb_syntax;\n"
                                                 "  class c;\n"
                                                 "    int x\n"
                                                 "    int y;\n"
                                                 "  endclass\n"
                                                 "endpackage\n");
    auto a = writeTempFile("a_syntax_dedupe_pkg.sv",
                           "`include \"b_syntax_dedupe.sv\"\npackage pa_syntax; endpackage\n");
    const bool includerFirst = GENERATE(true, false);
    json files = includerFirst ? json::array({a, b}) : json::array({b, a});

    McpServer server;
    json response = call(server, toolCallRequest(12, "darkfield.analyze", {{"files", files}}));
    REQUIRE(response["result"]["isError"] == false);
    auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
    REQUIRE(compileErrors.size() == 1);
    // 留下來的那一筆，碼、訊息、位置都要是原本那筆，不是只有筆數對。
    CHECK(compileErrors[0]["code"] == "ExpectedToken");
    CHECK(compileErrors[0]["message"] == "expected ';'");
    CHECK(std::filesystem::path(compileErrors[0]["file"].get<std::string>()).filename() ==
          "b_syntax_dedupe.sv");
    CHECK(compileErrors[0]["line"] == 3);
    CHECK(compileErrors[0]["column"] == 10);
}

TEST_CASE("compileErrors：語意錯誤的檔案被 include 又當根檔案，只報一筆（決策 72）",
          "[mcp][tools][dedupe]") {
    // 語意診斷走另一條路（elaboration），與 parse 診斷分開驗。
    auto b = writeTempFile("b_semantic_dedupe.sv", "package pb_semantic;\n"
                                                   "  class c;\n"
                                                   "    function void f();\n"
                                                   "      undeclared_thing = 1;\n"
                                                   "    endfunction\n"
                                                   "  endclass\n"
                                                   "endpackage\n");
    auto a = writeTempFile("a_semantic_dedupe_pkg.sv",
                           "`include \"b_semantic_dedupe.sv\"\npackage pa_semantic; endpackage\n");

    McpServer server;
    json response = call(server, toolCallRequest(13, "darkfield.analyze",
                                                 {{"files", json::array({a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
    REQUIRE(compileErrors.size() == 1);
    CHECK(compileErrors[0]["code"] == "UndeclaredIdentifier");
    CHECK(compileErrors[0]["line"] == 4);
}

TEST_CASE("compileErrors：同碼同訊息但不同位置的錯誤不會被併掉（決策 72）",
          "[mcp][tools][dedupe]") {
    // 防過度去重：兩行同樣的錯誤，在 include 又當根檔案的形狀下剛好 4 筆收斂成 2 筆。
    auto b = writeTempFile("b_twolines_dedupe.sv", "package pb_twolines;\n"
                                                   "  class c;\n"
                                                   "    function void f();\n"
                                                   "      undeclared_thing = 1;\n"
                                                   "      undeclared_thing = 2;\n"
                                                   "    endfunction\n"
                                                   "  endclass\n"
                                                   "endpackage\n");
    auto a = writeTempFile("a_twolines_dedupe_pkg.sv",
                           "`include \"b_twolines_dedupe.sv\"\npackage pa_twolines; endpackage\n");

    McpServer server;
    json response = call(server, toolCallRequest(14, "darkfield.analyze",
                                                 {{"files", json::array({a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
    REQUIRE(compileErrors.size() == 2);
    CHECK(compileErrors[0]["line"] == 4);
    CHECK(compileErrors[1]["line"] == 5);
}

TEST_CASE("compileErrors：巨集展開兩次的同一個錯誤落在定義處同一位置，併成一筆（決策 72）",
          "[mcp][tools][dedupe]") {
    // getFullyOriginalLoc 把兩次展開都解回巨集定義內的同一個字元。兩筆輸出逐字相同，
    // 使用者分不出來，消失的只有發生次數。這是去重的副作用，鎖住以免之後被當成缺陷。
    auto file = writeTempFile("macro_twice_dedupe.sv", "`define USE_BAD undeclared_in_macro = 1;\n"
                                                       "package p_macro_twice;\n"
                                                       "  class c;\n"
                                                       "    function void f();\n"
                                                       "      `USE_BAD\n"
                                                       "      `USE_BAD\n"
                                                       "    endfunction\n"
                                                       "  endclass\n"
                                                       "endpackage\n");

    McpServer server;
    json response =
        call(server, toolCallRequest(15, "darkfield.analyze", {{"files", json::array({file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
    REQUIRE(compileErrors.size() == 1);
    CHECK(compileErrors[0]["line"] == 1);
    CHECK(compileErrors[0]["column"] == 17);
}

namespace {

/// config_db_map 裡 `fieldName == field` 的列。
std::vector<json> accessesOfField(const json& response, const std::string& field) {
    std::vector<json> rows;
    for (const auto& row : response.at("result").at("structuredContent").at("accesses"))
        if (row.value("fieldName", json()) == field)
            rows.push_back(row);
    return rows;
}

} // namespace

TEST_CASE("config_db_map：檔案被 include 又當根檔案，同一個呼叫只回一筆（決策 73）",
          "[mcp][tools][dedupe]") {
    // b 被 a include，同時也是根檔案：兩個 BufferID，收集層從兩棵語法樹各看到一次。
    auto stub = writeTempFile("uvm_pkg_for_map_dedupe.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_dedupe.sv", R"sv(
        package pb_map_dedupe;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int v;
              uvm_config_db#(int)::set(null, "", "map_k", 1);
              void'(uvm_config_db#(int)::get(null, "", "map_k", v));
            endfunction
          endclass
        endpackage
    )sv");
    auto a = writeTempFile("a_map_dedupe_pkg.sv",
                           "`include \"b_map_dedupe.sv\"\npackage pa_map_dedupe; endpackage\n");

    auto rootOrder = GENERATE_COPY(json::array({stub, a, b}), json::array({stub, b, a}));

    McpServer server;
    json response =
        call(server, toolCallRequest(70, "darkfield.config_db_map", {{"files", rootOrder}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "map_k");
    REQUIRE(rows.size() == 2);
    std::set<std::string> ops;
    for (const auto& row : rows)
        ops.insert(row.value("op", json()).get<std::string>());
    CHECK(ops == std::set<std::string>{"get", "set"});
}

TEST_CASE("config_db_map：同形狀下不同位置的呼叫不會被併掉（決策 73）", "[mcp][tools][dedupe]") {
    // 防過度去重：兩行逐字相同的 set，在 include 又當根檔案時剛好 4 筆收斂成 2 筆。
    auto stub = writeTempFile("uvm_pkg_for_map_twolines.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_twolines.sv", "package pb_map_twolines;\n"
                                                "  import uvm_pkg::*;\n"
                                                "  class c;\n"
                                                "    function void f();\n"
                                                "      uvm_config_db#(int)::set(null, \"\", \"two_k\", 1);\n"
                                                "      uvm_config_db#(int)::set(null, \"\", \"two_k\", 1);\n"
                                                "    endfunction\n"
                                                "  endclass\n"
                                                "endpackage\n");
    auto a = writeTempFile("a_map_twolines_pkg.sv",
                           "`include \"b_map_twolines.sv\"\npackage pa_map_twolines; endpackage\n");

    McpServer server;
    json response = call(server, toolCallRequest(71, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "two_k");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["line"] != rows[1]["line"]);
}

TEST_CASE("config_db_map：同一行在不同特化下型別不同，兩筆都留（決策 73）",
          "[mcp][tools][dedupe]") {
    // 同路徑、同 offset，只差型別欄位。鍵若只看位置就會把其中一個特化吃掉。
    auto stub = writeTempFile("uvm_pkg_for_map_spec.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_spec.sv", R"sv(
        package p_map_spec;
          import uvm_pkg::*;
          class c #(type T = int);
            function void f();
              T v;
              uvm_config_db#(T)::set(null, "", "spec_k", v);
            endfunction
          endclass
          class user;
            c#(byte) x;
            c#(longint) y;
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(72, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "spec_k");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].at("line") == rows[1].at("line"));
    CHECK(rows[0].at("column") == rows[1].at("column"));
    std::set<std::string> types;
    for (const auto& row : rows)
        types.insert(row.value("resolvedTypeName", json()).get<std::string>());
    CHECK(types == std::set<std::string>{"byte", "longint"});
}

TEST_CASE("config_db_map：`line 讓兩列看起來一樣，實際是兩個呼叫時不併（決策 73）",
          "[mcp][tools][dedupe]") {
    // 輸出的 file／line 跟著 `line 走，逐字相同不代表是同一個呼叫。
    // 鍵另外帶真實路徑與 offset，就是為了分開這兩種情形。
    auto stub = writeTempFile("uvm_pkg_for_map_line.sv", darkfield::test::ConfigDbStub);
    auto body = [](const std::string& pkg) {
        return "package " + pkg + ";\n"
               "  import uvm_pkg::*;\n"
               "  class c;\n"
               "    function void f();\n"
               "`line 7 \"shared_map_line.sv\" 0\n"
               "      uvm_config_db#(int)::set(null, \"\", \"line_k\", 1);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };

    SECTION("兩個實體檔案，offset 相同，只有路徑不同") {
        // 套件名等長，兩個檔案的 offset 才會相同。
        auto p = writeTempFile("map_line_p.sv", body("p_map_line"));
        auto q = writeTempFile("map_line_q.sv", body("q_map_line"));
        McpServer server;
        json response = call(server, toolCallRequest(73, "darkfield.config_db_map",
                                                     {{"files", json::array({stub, p, q})}}));
        REQUIRE(response["result"]["isError"] == false);
        auto rows = accessesOfField(response, "line_k");
        REQUIRE(rows.size() == 2);
        CHECK(rows[0] == rows[1]);
    }

    SECTION("同一個檔案，兩個呼叫的 `line 相同，只有 offset 不同") {
        auto file = writeTempFile("map_line_same.sv",
                                  "package p_map_line_same;\n"
                                  "  import uvm_pkg::*;\n"
                                  "  class c;\n"
                                  "    function void f();\n"
                                  "`line 7 \"shared_map_line.sv\" 0\n"
                                  "      uvm_config_db#(int)::set(null, \"\", \"line_k\", 1);\n"
                                  "`line 7 \"shared_map_line.sv\" 0\n"
                                  "      uvm_config_db#(int)::set(null, \"\", \"line_k\", 1);\n"
                                  "    endfunction\n"
                                  "  endclass\n"
                                  "endpackage\n");
        McpServer server;
        json response = call(server, toolCallRequest(74, "darkfield.config_db_map",
                                                     {{"files", json::array({stub, file})}}));
        REQUIRE(response["result"]["isError"] == false);
        auto rows = accessesOfField(response, "line_k");
        REQUIRE(rows.size() == 2);
        CHECK(rows[0] == rows[1]);
    }
}

TEST_CASE("config_db_map：同一個呼叫在兩棵樹只有旗標不同時，併成一列且旗標各取 AND（決策 74）",
          "[mcp][tools][dedupe]") {
    // a 裡的 c 被特化過，根檔案 b 裡的 c 沒有人特化，走預設特化。
    // 兩列其他欄位逐字相同，只差旗標，併成一列，兩個旗標各取 AND（決策 74）。
    // 兩種根檔案順序都跑，結果都要是 (false,false)。實測兩種順序 (true,true) 都後到，
    // 所以這條抓不到「第一列勝出」，那個錯法由「forced 列先到」那條抓。
    bool aFirst = GENERATE(true, false);
    CAPTURE(aFirst);
    auto stub = writeTempFile("uvm_pkg_for_map_flags.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_flags.sv", R"sv(
        import uvm_pkg::*;
        class c_map_flags #(type T = int);
          function void f();
            uvm_config_db#(int)::set(null, "", "flag_k", 1);
          endfunction
        endclass
    )sv");
    auto a = writeTempFile("a_map_flags_pkg.sv", "`include \"b_map_flags.sv\"\n"
                                                 "class user_map_flags;\n"
                                                 "  c_map_flags#(byte) x;\n"
                                                 "endclass\n");

    McpServer server;
    json files = aFirst ? json::array({stub, a, b}) : json::array({stub, b, a});
    json response =
        call(server, toolCallRequest(75, "darkfield.config_db_map", {{"files", files}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "flag_k");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["fromForcedSpecialization"] == false);
    CHECK(rows[0]["fromDefaultParameters"] == false);
}

TEST_CASE("config_db_map：單棵語法樹內同一形狀，旗標不同的列併成一列（決策 74）",
          "[mcp][tools][dedupe]") {
    // 對應語料 dv_base_env.sv:50 的 `uvm_config_db#(virtual clk_rst_if)`。要出現兩筆，兩個條件都要成立：
    // - 特化落在 uninstantiatedSpecMap 且帶具體型別：dead 從沒被具現，它的 base#(byte) 才收到
    //   (true,true)（決策 32 D1）。寫成 extends base#(U) 不行，強迫時 U 是 error。
    // - T 是 virtual interface：每個特化各有一個 Type 指標，AccessKey 擋不下。換成 int 指標相同，
    //   收集層就去重了，這條測試會在修改前也是綠的。
    auto stub = writeTempFile("uvm_pkg_for_map_single.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_single.sv", R"sv(
        interface single_ifc (input clk);
        endinterface
        import uvm_pkg::*;
        class base_single #(type T = int);
          function void f();
            virtual single_ifc v;
            uvm_config_db#(virtual single_ifc)::set(null, "", "single_k", v);
          endfunction
        endclass
        class dead_single #(type U = int) extends base_single #(byte);
        endclass
        class leaf_single extends base_single #(shortint);
        endclass
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(76, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "single_k");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["fromForcedSpecialization"] == false);
    CHECK(rows[0]["fromDefaultParameters"] == false);
}

TEST_CASE("config_db_map：forced 列先到、真實列後到時，併完兩個旗標也是 false（決策 74）",
          "[mcp][tools][dedupe]") {
    // 守住 AND 不是「第一列勝出」。其他測試都是真實列先到，「第一列勝出」的錯法它們抓不到。
    // if (0) 裡的 base#(byte) 在 uninstantiatedSpecMap，第一輪就走到，收到 (true,true)。
    // base#(shortint) 寫在 gen 的 method body，gen 的 body 走訪時才綁定，輪到下一輪才走到。
    auto stub = writeTempFile("uvm_pkg_for_map_order.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_order.sv", R"sv(
        interface order_ifc (input clk);
        endinterface
        import uvm_pkg::*;
        class base_order #(type T = int);
          function void f();
            virtual order_ifc v;
            uvm_config_db#(virtual order_ifc)::set(null, "", "order_k", v);
          endfunction
        endclass
        class gen_order #(type T = int);
          function void g();
            base_order#(shortint) x;
          endfunction
        endclass
        class leaf_order;
          gen_order#(int) g;
        endclass
        module m_order;
          if (0) begin
            base_order#(byte) y;
          end
        endmodule
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(79, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "order_k");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["fromForcedSpecialization"] == false);
    CHECK(rows[0]["fromDefaultParameters"] == false);
}

TEST_CASE("config_db_map：多個呼叫點各自併回自己那一列，順序維持第一次出現（決策 74）",
          "[mcp][tools][dedupe]") {
    // forced 那一輪先留下 multi_a、multi_mid、multi_b，真實那一輪 multi_a、multi_b 再各來一筆。
    // 併到最後一列（而不是自己那一列）的話 multi_a 會留 true。
    // multi_mid 是 int，收集層只留一筆，不會併，用來分辨順序：只有全部都併時，
    // 「併完移到尾端」才會剛好還原順序。它的旗標不斷言，見 backlog「收集層先到者贏」。
    auto stub = writeTempFile("uvm_pkg_for_map_multi.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_multi.sv", R"sv(
        interface multi_ifc (input clk);
        endinterface
        import uvm_pkg::*;
        class base_multi #(type T = int);
          function void f();
            virtual multi_ifc v;
            uvm_config_db#(virtual multi_ifc)::set(null, "", "multi_a", v);
            uvm_config_db#(int)::set(null, "", "multi_mid", 1);
            uvm_config_db#(virtual multi_ifc)::set(null, "", "multi_b", v);
          endfunction
        endclass
        class gen_multi #(type T = int);
          function void g();
            base_multi#(shortint) x;
          endfunction
        endclass
        class leaf_multi;
          gen_multi#(int) g;
        endclass
        module m_multi;
          if (0) begin
            base_multi#(byte) y;
          end
        endmodule
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(80, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    std::vector<std::string> order;
    for (const auto& row : response["result"]["structuredContent"]["accesses"])
        order.push_back(row.value("fieldName", json()).get<std::string>());
    CHECK(order == std::vector<std::string>{"multi_a", "multi_mid", "multi_b"});
    for (const char* field : {"multi_a", "multi_b"}) {
        CAPTURE(field);
        auto rows = accessesOfField(response, field);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0]["fromForcedSpecialization"] == false);
        CHECK(rows[0]["fromDefaultParameters"] == false);
    }
}

TEST_CASE("config_db_map：fieldName 折疊結果不同的列不併（決策 74、決策 31）",
          "[mcp][tools][dedupe]") {
    // 真實特化折出字串。forced 特化引用類別參數，依決策 31 不折疊，輸出 null。
    // 兩列說的話不同，不算「只差旗標」。
    auto stub = writeTempFile("uvm_pkg_for_map_fold.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_fold.sv", R"sv(
        import uvm_pkg::*;
        class base_fold #(parameter string K = "dflt");
          function void f();
            uvm_config_db#(int)::set(null, "", K, 1);
          endfunction
        endclass
        class dead_fold #(type U = int) extends base_fold #("dead_v");
        endclass
        class leaf_fold extends base_fold #("real_v");
        endclass
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(81, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    const auto& rows = response["result"]["structuredContent"]["accesses"];
    REQUIRE(rows.size() == 2);
    auto real = accessesOfField(response, "real_v");
    REQUIRE(real.size() == 1);
    CHECK(real[0]["fromForcedSpecialization"] == false);
    CHECK(real[0]["fromDefaultParameters"] == false);
    CHECK(accessesOfField(response, "dead_v").empty());

    std::vector<json> unfolded;
    for (const auto& row : rows)
        if (row.at("fieldName").is_null())
            unfolded.push_back(row);
    REQUIRE(unfolded.size() == 1);
    CHECK(unfolded[0]["fromForcedSpecialization"] == true);
    CHECK(unfolded[0]["fromDefaultParameters"] == true);
}

TEST_CASE("config_db_map：同一個巨集展開位置、只差 instName 的列不併（決策 74）",
          "[mcp][tools][dedupe]") {
    // 巨集裡的呼叫，位置都解到巨集定義處，offset 相同，所以鍵要靠 instName 分開。
    auto stub = writeTempFile("uvm_pkg_for_map_inst.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_inst.sv", R"sv(
        `define SET_INST(I, F) uvm_config_db#(int)::set(null, I, F, 1)
        import uvm_pkg::*;
        class c_map_inst;
          function void f();
            `SET_INST("inst_a", "inst_k");
            `SET_INST("inst_b", "inst_k");
          endfunction
        endclass
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(82, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "inst_k");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].at("line") == rows[1].at("line"));
    CHECK(rows[0].at("column") == rows[1].at("column"));
    CHECK(rows[0]["instName"] != rows[1]["instName"]);
}

TEST_CASE("config_db_map：兩個旗標各取各的 AND，不會互相錯接（決策 74）",
          "[mcp][tools][dedupe]") {
    // 其他測試的兩列都是 (true,true) 和 (false,false)，兩個旗標同步，錯接觀測不到。
    // a 裡 inner 的特化在 if (0) 內，收到 (true,true)。根檔案 b 裡的 inner 沒有人特化，
    // T 也沒有預設值，走 invalid 特化，收到 (true,false)。AND 之後是 (true,false)。
    auto stub = writeTempFile("uvm_pkg_for_map_cross.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_cross.sv", R"sv(
        import uvm_pkg::*;
        class inner_cross #(type T);
          function void f();
            uvm_config_db#(int)::set(null, "", "cross_k", 1);
          endfunction
        endclass
    )sv");
    auto a = writeTempFile("a_map_cross_pkg.sv", "`include \"b_map_cross.sv\"\n"
                                                 "module m_map_cross;\n"
                                                 "  if (0) begin\n"
                                                 "    inner_cross#(byte) y;\n"
                                                 "  end\n"
                                                 "endmodule\n");

    McpServer server;
    json response = call(server, toolCallRequest(83, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "cross_k");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["fromForcedSpecialization"] == true);
    CHECK(rows[0]["fromDefaultParameters"] == false);
}

TEST_CASE("config_db_map：單棵語法樹內型別不同的列不併，各自保留原本的旗標（決策 74）",
          "[mcp][tools][dedupe]") {
    // 對應語料 dv_base_env.sv:28：T 是類別參數，真實特化解出 shortint (false,false)，
    // 死掉的 class 裡的特化解出 byte (true,true)。
    auto stub = writeTempFile("uvm_pkg_for_map_single_types.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_single_types.sv", R"sv(
        import uvm_pkg::*;
        class base_single_types #(type T = int);
          function void f();
            T v;
            uvm_config_db#(T)::set(null, "", "single_types_k", v);
          endfunction
        endclass
        class dead_single_types #(type U = int) extends base_single_types #(byte);
        endclass
        class leaf_single_types extends base_single_types #(shortint);
        endclass
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(78, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "single_types_k");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["resolvedTypeName"] != rows[1]["resolvedTypeName"]);
    for (const auto& row : rows) {
        bool expected = row.value("resolvedTypeName", json()) == "byte";
        CAPTURE(row.value("resolvedTypeName", json()));
        CHECK(row.value("fromForcedSpecialization", json()) == expected);
        CHECK(row.value("fromDefaultParameters", json()) == expected);
    }
}

TEST_CASE("config_db_map：型別不同的列不併，各自保留原本的旗標（決策 74）",
          "[mcp][tools][dedupe]") {
    // 對應語料 dv_base_env.sv:28：值型別是類別參數 T，兩個特化解出不同型別。
    // a 裡 c 被特化成 byte (false,false)，根檔案 b 裡的 c 沒有人特化，走預設特化
    // int (true,true)。resolvedTypeName 不同，列就不併，AND 不能漏到別列。
    auto stub = writeTempFile("uvm_pkg_for_map_types.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_types.sv", R"sv(
        import uvm_pkg::*;
        class c_map_types #(type T = int);
          function void f();
            T v;
            uvm_config_db#(T)::set(null, "", "types_k", v);
          endfunction
        endclass
    )sv");
    auto a = writeTempFile("a_map_types_pkg.sv", "`include \"b_map_types.sv\"\n"
                                                 "class user_map_types;\n"
                                                 "  c_map_types#(byte) x;\n"
                                                 "endclass\n");

    McpServer server;
    json response = call(server, toolCallRequest(77, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "types_k");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["resolvedTypeName"] != rows[1]["resolvedTypeName"]);
    for (const auto& row : rows) {
        bool expected = row.value("resolvedTypeName", json()) == "int";
        CAPTURE(row.value("resolvedTypeName", json()));
        CHECK(row.value("fromForcedSpecialization", json()) == expected);
        CHECK(row.value("fromDefaultParameters", json()) == expected);
    }
}

TEST_CASE("config_db_map：同一個片段被 include 兩次，逐字相同的呼叫只回一筆（決策 73）",
          "[mcp][tools][dedupe]") {
    // 範圍不限於 include 又當根檔案：同一個檔案只要有兩個 BufferID，鍵就會併。
    // 兩個 class 共用同一段原始碼，呼叫只寫了一次，兩列也逐字相同。
    auto stub = writeTempFile("uvm_pkg_for_map_shared.sv", darkfield::test::ConfigDbStub);
    writeTempFile("map_shared_body.svh", "function void f();\n"
                                         "  uvm_config_db#(int)::set(null, \"\", \"shared_k\", 1);\n"
                                         "endfunction\n");
    auto file = writeTempFile("map_shared_pkg.sv", "package p_map_shared;\n"
                                                   "  import uvm_pkg::*;\n"
                                                   "  class c1;\n"
                                                   "`include \"map_shared_body.svh\"\n"
                                                   "  endclass\n"
                                                   "  class c2;\n"
                                                   "`include \"map_shared_body.svh\"\n"
                                                   "  endclass\n"
                                                   "endpackage\n");

    McpServer server;
    json response = call(server, toolCallRequest(77, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    CHECK(accessesOfField(response, "shared_k").size() == 1);
}

TEST_CASE("config_db_map：同一個呼叫在兩棵樹的 `line 不同時，兩列都留（決策 73）",
          "[mcp][tools][dedupe]") {
    // 路徑與 offset 相同，只有輸出的 file、line 不同。鍵的整列要包含位置欄位才分得開。
    auto stub = writeTempFile("uvm_pkg_for_map_ctx.sv", darkfield::test::ConfigDbStub);
    auto b = writeTempFile("b_map_ctx.sv", "import uvm_pkg::*;\n"
                                           "class c_map_ctx;\n"
                                           "  function void f();\n"
                                           "`ifdef DIFF_CTX_MAP\n"
                                           "`line 50 \"ctx_map.sv\" 0\n"
                                           "`endif\n"
                                           "    uvm_config_db#(int)::set(null, \"\", \"ctx_k\", 1);\n"
                                           "  endfunction\n"
                                           "endclass\n");
    auto a = writeTempFile("a_map_ctx_pkg.sv",
                           "`define DIFF_CTX_MAP\n`include \"b_map_ctx.sv\"\n");

    McpServer server;
    json response = call(server, toolCallRequest(78, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, a, b})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "ctx_k");
    REQUIRE(rows.size() == 2);
    std::set<int> lines;
    for (const auto& row : rows)
        lines.insert(row.value("line", json()).get<int>());
    // `line 50 設的是下一行，也就是 `endif 那行，呼叫在 51。
    CHECK(lines == std::set<int>{7, 51});
}

TEST_CASE("config_db_map：field 名含非法 UTF-8 時正常回傳（決策 73）", "[mcp][tools][dedupe]") {
    // SV 的 \xff 跳脫會折疊成 0xFF 這個位元組。去重鍵若用 json 的 dump()，這裡會丟例外。
    // 回應由 Protocol.cpp 的 dumpLine 序列化，該位元組輸出時換成 U+FFFD。
    auto stub = writeTempFile("uvm_pkg_for_map_utf8.sv", darkfield::test::ConfigDbStub);
    auto file = writeTempFile("map_utf8.sv", R"sv(
        package p_map_utf8;
          import uvm_pkg::*;
          class c;
            function void f();
              uvm_config_db#(int)::set(null, "", "bad\xff", 1);
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(76, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, file})}}));
    REQUIRE(response["result"]["isError"] == false);
    CHECK(accessesOfField(response, "bad\xEF\xBF\xBD").size() == 1);
}

TEST_CASE("disabledChecks 傳入後該碼消失，其他碼還在", "[mcp][tools][suppression]") {
    // 設計稿 09 §3.2：disabledChecks 在 registry.runAll 之後套用（applySuppressions）。
    auto stub = writeTempFile("uvm_pkg_for_disabled_checks.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("disabled_checks.sv", R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int  n;
              byte b;
              // CFGDB-001：同一個 field 用 int set、用 byte get
              uvm_config_db#(int)::set(null, "", "mismatched", n);
              void'(uvm_config_db#(byte)::get(null, "", "mismatched", b));
              // CFGDB-004：field_name 裡的萬用字元
              uvm_config_db#(int)::set(null, "", "cfg_*", n);
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(
        server, toolCallRequest(10, "darkfield.analyze",
                               {{"files", json::array({stub, user})},
                                {"disabledChecks", json::array({"CFGDB-001"})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];

    std::vector<std::string> codes;
    for (const auto& diag : diagnostics)
        codes.push_back(diag.value("code", json()).get<std::string>());
    std::sort(codes.begin(), codes.end());
    CHECK(codes == std::vector<std::string>{"CFGDB-004"});
}

TEST_CASE("不傳 disabledChecks 時行為不變", "[mcp][tools][suppression]") {
    auto stub = writeTempFile("uvm_pkg_for_no_disabled_checks.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("no_disabled_checks.sv", R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int  n;
              byte b;
              uvm_config_db#(int)::set(null, "", "mismatched", n);
              void'(uvm_config_db#(byte)::get(null, "", "mismatched", b));
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(11, "darkfield.analyze",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0]["code"] == "CFGDB-001");
}

TEST_CASE("tools/list 的 inputSchema 含 disabledChecks 欄位", "[mcp][tools][suppression]") {
    // 修復輪 F5：設計稿 09 §3.2 要求 darkfield.analyze / config_db_map 的
    // inputSchema 都要加 disabledChecks，但先前沒有任何測試檢查 schema 內容，
    // 刪掉 Protocol.cpp 裡新增的那一行不會讓任何測試變紅。
    McpServer server;
    json response = call(server, {{"jsonrpc", "2.0"}, {"id", 60}, {"method", "tools/list"}});
    auto tools = response["result"]["tools"];
    REQUIRE(tools.size() == 2);
    for (const auto& tool : tools) {
        REQUIRE(tool.at("inputSchema").at("properties").contains("disabledChecks"));
        CHECK(tool.at("inputSchema").at("properties").at("disabledChecks").at("type") == "array");
    }
}

TEST_CASE("analyze 用的是注入 McpServer 的 registry，不是自己另外建一份",
          "[mcp][tools][check_registry]") {
    // O2（設計稿 06 §8）加的注入接縫：McpServer(registry) → ToolExecutor(registry)
    // → renderAnalyze(unit, registry)。這裡故意只塞一個假檢查、不塞
    // registerFreeChecks，若 renderAnalyze 內部還留著自己 new 一份
    // registerFreeChecks 的舊寫法，輸出會多出 CFGDB-001/004/005，這條就會紅。
    CheckRegistry registry;
    registry.add({"FAKE-INJECTED", fakeInjectedCheck});

    auto stub = writeTempFile("uvm_pkg_for_injection_test.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("injection_target.sv", R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              uvm_config_db#(int)::set(null, "", "plain", n);
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server(std::move(registry));
    json response = call(server, toolCallRequest(200, "darkfield.analyze",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];

    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0]["code"] == "FAKE-INJECTED");
}

// ---------------------------------------------------------------------------
// 8. libraryFiles 指派的檔案，其 access 標成 library
// ---------------------------------------------------------------------------

TEST_CASE("libraryFiles 指派的檔案其 access 標成 library", "[mcp][tools]") {
    auto stub = writeTempFile("uvm_pkg_for_library_test.sv", darkfield::test::ConfigDbStub);
    auto libraryFile = writeTempFile("lib_code.sv", R"sv(
        package lib_pkg;
          import uvm_pkg::*;
          class lib_comp;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "lib_field", n);
            endfunction
          endclass
        endpackage
    )sv");
    auto userFile = writeTempFile("user_code_for_library_test.sv", R"sv(
        package user_pkg;
          import uvm_pkg::*;
          class user_comp;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "user_field", n);
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(9, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, userFile})},
                                                  {"libraryFiles", json::array({libraryFile})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];

    bool foundLibField = false;
    bool foundUserField = false;
    for (const auto& access : accesses) {
        if (access.value("fieldName", json()) == "lib_field") {
            foundLibField = true;
            CHECK(access.value("origin", json()) == "library");
        }
        if (access.value("fieldName", json()) == "user_field") {
            foundUserField = true;
            CHECK(access.value("origin", json()) == "user");
        }
    }
    CHECK(foundLibField);
    CHECK(foundUserField);
}

// ---------------------------------------------------------------------------
// config_db_map 新增欄位：resolvedTypeName / fromForcedSpecialization /
// fromDefaultParameters（milestone/mcp-type-fields）。
//
// `typeName` 印的是型別參數的別名（例如 `agent_c::T`），使用者看不出那是哪一個
// cfg class；`resolvedTypeName` 解出實際型別，與診斷訊息那一側
// 呼叫同一支 model/TypeNames.h 的 resolvedTypeName()。兩個旗標對應
// ConfigDbAccess.h 的 fromForcedSpecialization / fromDefaultParameters，先前
// 完全沒有序列化到 MCP 出口。
// ---------------------------------------------------------------------------

TEST_CASE("resolvedTypeName 解出型別參數實際被指定的型別", "[mcp][tools][type-fields]") {
    auto stub = writeTempFile("uvm_pkg_for_type_fields_a.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_fields_a.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_x; endclass
          class cfg_y; endclass
          class agent_c #(type T = cfg_x);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "cfg", cfg));
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_y) a1;
        endmodule
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(11, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 1);
    const auto& access = accesses[0];

    // 舊欄位不能被這次改動動到：typeName 仍印別名本身。
    CHECK(access.value("typeName", json()).get<std::string>().find("agent_c::T") != std::string::npos);
    // 新欄位解出實際被指定的型別。
    CHECK(access.value("resolvedTypeName", json()) == "cfg_y");

    CHECK(access.value("fromForcedSpecialization", json()).is_boolean());
    CHECK(access.value("fromDefaultParameters", json()).is_boolean());
    CHECK(access.value("fromForcedSpecialization", json()) == false);
    CHECK(access.value("fromDefaultParameters", json()) == false);
}

TEST_CASE("從未具現的參數化 class：兩個旗標都標成 true，型別解成預設值",
          "[mcp][tools][type-fields]") {
    auto stub = writeTempFile("uvm_pkg_for_type_fields_b.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_fields_b.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_x; endclass
          class dead_c #(type T = cfg_x);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "cfg", cfg));
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(12, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 1);
    const auto& access = accesses[0];

    CHECK(access.value("fromForcedSpecialization", json()) == true);
    CHECK(access.value("fromDefaultParameters", json()) == true);
    CHECK(access.value("resolvedTypeName", json()) == "cfg_x");
}

TEST_CASE("型別參數沒有預設值時退回 invalid 特化：只標 forced，不標 default",
          "[mcp][tools][type-fields]") {
    // 用來抓「兩個旗標序列化時對調」：形狀取自
    // ParameterizedClassCollectionTests.cpp 的「型別參數沒有預設值時，退回
    // invalid 特化且不得標記 fromDefaultParameters」。
    auto stub = writeTempFile("uvm_pkg_for_type_fields_c.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_fields_c.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class nodef_c #(type T);
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", "cfg", v));
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(13, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 1);
    const auto& access = accesses[0];

    CHECK(access.value("fromForcedSpecialization", json()) == true);
    CHECK(access.value("fromDefaultParameters", json()) == false);
}

// ---------------------------------------------------------------------------
// config_db_map 的 returnValueUse 欄位（CFGDB-003 的四態，見決策 34、35）。
//
// 實測 mutation：拿掉 Tools.cpp renderConfigDbMap 裡 `j["returnValueUse"] = ...`
// 那一行序列化，0 條既有測試變紅——這條補上那道防線。
//
// 欄位用 `.value(key, json())` 取，不用 `access["key"]`：nlohmann 的 const
// operator[] 在 key 不存在時只有一個裸 assert（json.hpp 的 JSON_ASSERT），
// 在帶 NDEBUG 的建置類型下是 no-op，接著會解參考 end() —— 未定義行為，不保證
// 讓測試變紅。`.value()` 讓「欄位不見了」在任何建置類型下都有定義：得到 null，
// 接著是 CHECK 失敗，或是後面的 `.get<T>()` 丟 type_error（test case 中止，一樣是紅）。
//
// 2026-11-22 起，本檔 const json 上取欄位一律不用 `["key"]`。
//   - 預設用 `.value(key, json())`，拿來和具體值做 `==` 比較。欄位不見時得到
//     null，`==` 不成立。
//   - 欄位不見會讓判斷成立的地方（`.is_null()`、`!=`、左右兩邊都是取出來的
//     欄位）與巢狀鏈改用 `.at(key)`：欄位不見時丟例外，Catch2 判失敗。
//     這些地方用 `.value()` 的話，欄位不見會被當成 null 而通過。
// 非 const 的 json（例如 `json response = call(...)`）可以用 `["key"]`：非 const 的
// operator[] 在 key 不存在時插入 null（整數索引超出陣列長度時也一樣），沒有
// 未定義行為。但斷言本身接受 null 的地方（`.is_null()`、`.empty()`、
// `!….contains()`、`CHECK_FALSE(….is_string())`、`!= 常數`、左右兩邊都是
// 取出來的欄位的 `==`），欄位不見也會通過。2026-11-23 起這些地方用
// `.at(key)`／`.at(索引)`。沒有全改：同一個測試裡已有更強的斷言守住同一個
// 欄位的沒有改，另有幾處沒辦法量也沒有改。
// 改了哪些、哪些沒改、實測結果在 docs/log/2026-11-23.md。
// ---------------------------------------------------------------------------

TEST_CASE("config_db_map 的 returnValueUse 欄位覆蓋 not-applicable / discarded / used 三種形狀",
          "[mcp][tools]") {
    auto stub = writeTempFile("uvm_pkg_for_return_value_use.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("return_value_use.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class my_env;
            function void build();
              int n;
              bit ok;
              // set 回傳 void，「有沒有被丟棄」對它沒有意義。
              uvm_config_db#(int)::set(null, "", "set_field", n);
              // void'(...) 明確丟棄回傳值。
              void'(uvm_config_db#(int)::get(null, "", "discarded_field", n));
              // 回傳值被 if 條件用掉。
              if (uvm_config_db#(int)::get(null, "", "used_field", n)) ok = 1;
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(20, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 3);

    bool foundSet = false, foundDiscarded = false, foundUsed = false;
    for (const auto& access : accesses) {
        if (access.value("fieldName", json()) == "set_field") {
            foundSet = true;
            CHECK(access.value("returnValueUse", json()) == "not-applicable");
        }
        if (access.value("fieldName", json()) == "discarded_field") {
            foundDiscarded = true;
            CHECK(access.value("returnValueUse", json()) == "discarded");
        }
        if (access.value("fieldName", json()) == "used_field") {
            foundUsed = true;
            CHECK(access.value("returnValueUse", json()) == "used");
        }
    }
    CHECK(foundSet);
    CHECK(foundDiscarded);
    CHECK(foundUsed);
}

TEST_CASE("analyze 與 config_db_map 對同一筆 get 的型別說法一致",
          "[mcp][tools][type-fields]") {
    auto stub = writeTempFile("uvm_pkg_for_type_fields_d.sv", darkfield::test::ConfigDbStub);
    // 2026-09-28（設計稿 09 §2.1 kin 判準）：cfg_z 改成 cfg_y 的子類別。原本
    // 兩者互不相干，get 端解出 cfg_y、set 端是 cfg_z，kinSets 會是空的，
    // 這條真陽性會被吃掉。
    auto user = writeTempFile("type_fields_d.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_y; endclass
          class cfg_z extends cfg_y; endclass
          class agent_c #(type T = cfg_y);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "cfg", cfg));
            endfunction
          endclass
          class env_c;
            function void g();
              cfg_z v;
              uvm_config_db#(cfg_z)::set(null, "*", "cfg", v);
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_y) a1;
          env_c e;
        endmodule
    )sv");

    McpServer server;
    json mapResponse = call(server, toolCallRequest(14, "darkfield.config_db_map",
                                                    {{"files", json::array({stub, user})}}));
    REQUIRE(mapResponse["result"]["isError"] == false);
    auto accesses = mapResponse["result"]["structuredContent"]["accesses"];

    std::string resolvedGetType;
    bool foundGet = false;
    for (const auto& access : accesses) {
        if (access.value("op", json()) == "get") {
            resolvedGetType = access.value("resolvedTypeName", std::string());
            foundGet = true;
        }
    }
    REQUIRE(foundGet);
    CHECK(resolvedGetType == "cfg_y");

    json analyzeResponse = call(server, toolCallRequest(15, "darkfield.analyze",
                                                        {{"files", json::array({stub, user})}}));
    REQUIRE(analyzeResponse["result"]["isError"] == false);
    auto diagnostics = analyzeResponse["result"]["structuredContent"]["diagnostics"];
    REQUIRE_FALSE(diagnostics.empty());

    std::string combinedMessages;
    for (const auto& diag : diagnostics)
        combinedMessages += diag.value("message", json()).get<std::string>() + "\n";

    CHECK(combinedMessages.find(resolvedGetType) != std::string::npos);
    CHECK(combinedMessages.find("agent_c::T") == std::string::npos);
}

TEST_CASE("先呼叫 config_db_map 再 analyze，compileErrors 與單獨 analyze 完全相同",
          "[mcp][tools][type-fields][real_uvm]") {
    // 2026-09-15 冷讀提出：renderConfigDbMap 對**全部** access 呼叫
    // resolvedTypeName，不像分析層先用 isUnresolvedType 過濾（2026-12-10 起 map 也會呼叫
    // isUnresolvedType，但只用來算 typeResolved，不過濾列）。而
    // resolvedTypeName 內部的 Scope::find 會 ensureElaborated()（Scope.cpp:548）。
    // 分析層那條路徑的副作用由 RealUvmTests.cpp 的「分析階段（含訊息組裝）不得
    // 新增任何編譯錯誤」量過，MCP 這條沒有。
    //
    // 兩個出口共用暖快取的同一份 CompiledUnit，所以污染會跨工具傳遞：先 map
    // 再 analyze 的 compileErrors 若多出東西，agent 會以為檔案沒編起來。
    //
    // fixture 照抄 RealUvmTests.cpp 那條的鏈式形狀（IT → OT → my_cfg），並加
    // 一個從未被具現、型別參數沒有預設值的 nest_c（走 invalid 特化）。它的
    // `uvm_config_db#(w_t)`（`typedef wrapper#(T) w_t`）canonical 是
    // `wrapper#(<error>)`，最外層不是 error ⇒ 收集層收得進來、帶 forced；而
    // 分析層會先被 isUnresolvedType 與 forced get 的略過規則擋掉，**只有 MCP
    // 路徑會拿它呼叫 resolvedTypeName**。w_t 是 TypeAlias，會進解析迴圈並在
    // asTypeParameterAlias 裡做 Scope::find —— 正是要量的那個副作用。
    //
    // 2026-09-15 第二輪冷讀抓到：第一版用的是 `typedef T alias_t;`，那筆的
    // canonical 就是 error，在收集層就被擋掉，**從來沒進過模型**（探針實測）。
    // 所以下面加了一條存在性斷言，fixture 再死掉會直接變紅。
    //
    // ⚠ 鑑別力的老實話：2026-09-15 語料實測，先 map 再 analyze 與單獨 analyze 的
    // compileErrors（389 條）與 diagnostics **逐字相同**。這條是迴歸守衛，
    // 寫下時沒有已知會讓它變紅的真實缺陷形狀。
    constexpr std::string_view code = R"sv(
        package type_fields_order_pkg;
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
          class wrapper #(type W = int); endclass
          class nest_c #(type T);
            typedef wrapper#(T) w_t;
            function void k();
              w_t a;
              void'(uvm_config_db#(w_t)::get(null, "", "nest_typedef", a));
            endfunction
          endclass
        endpackage
    )sv";
    auto probe = writeTempFile("type_fields_order_probe.sv", code);
    json arguments = {{"files", json::array({probe})},
                      {"includeDirs", json::array({uvmSrcDir().string()})},
                      {"libraryFiles", json::array({(uvmSrcDir() / "uvm_pkg.sv").string()})}};

    McpServer alone;
    json aloneResponse = call(alone, toolCallRequest(16, "darkfield.analyze", arguments));
    REQUIRE(aloneResponse["result"]["isError"] == false);
    const json& aloneContent = aloneResponse["result"]["structuredContent"];

    McpServer ordered;
    json mapResponse = call(ordered, toolCallRequest(17, "darkfield.config_db_map", arguments));
    REQUIRE(mapResponse["result"]["isError"] == false);
    // map 真的走過了鏈式解析、也真的收到了只有 MCP 路徑會解析的那筆：
    // 少了任何一筆，這條測試量的就不是它聲稱的東西。
    bool resolvedChain = false;
    bool collectedNested = false;
    for (const auto& access : mapResponse["result"]["structuredContent"]["accesses"]) {
        if (access.value("fieldName", json()) == "cfg" && access.value("op", json()) == "get" &&
            access.value("resolvedTypeName", json()) == "my_cfg")
            resolvedChain = true;
        if (access.value("fieldName", json()) == "nest_typedef" && access.value("fromForcedSpecialization", json()) == true)
            collectedNested = true;
    }
    CHECK(resolvedChain);
    CHECK(collectedNested);

    json orderedResponse = call(ordered, toolCallRequest(18, "darkfield.analyze", arguments));
    REQUIRE(orderedResponse["result"]["isError"] == false);
    const json& orderedContent = orderedResponse["result"]["structuredContent"];

    CHECK(orderedContent.at("compileErrors") == aloneContent.at("compileErrors"));
    CHECK(orderedContent.at("diagnostics") == aloneContent.at("diagnostics"));
}

TEST_CASE("typeResolved：virtual interface 參數的預設值有錯時為 false，之後的 analyze 輸出不變",
          "[mcp][tools][type-resolved][real_uvm]") {
    // 守 vif 的值參數分支：MCP 層第一條 virtual interface 的 typeResolved 測試（決策 82、83）。
    // 型別參數分支不歸這條守：拿掉它時這條綠，由 CFGDB-001／TypeArgument 補全的既有測試守
    // （設計稿 03 §7 #33；這條守的值參數分支是 #34）。
    // interface 的 W 預設值引用不存在的識別字；get 的型別是 `virtual ifc`，field 名是
    // 函式參數（非常數字串，CFGDB-001 會跳過，只有 map 路徑會對它呼叫 isUnresolvedType）。
    //
    // 後半「map 之後 analyze 不變」對「map 多求值」看不到，不能當「map 多求值不會加診斷」的證據。
    // 讀碼（冷讀第三輪 F1）：建立 `virtual ifc` 型別時 InstanceCacheKey 的建構子就對每個
    // interface 參數求值（值參數 getValue()、型別參數 getType()），結果有快取；收集層在
    // analyze 與 map 兩條路都先跑，所以 isUnresolvedType 的 getValue() 只會命中快取。
    // 實測：vif 分支不求值時這條照樣綠（log 2026-12-10 1.7 R1，§7 #32）；前面塞 100 個錯誤時
    // 單獨 analyze 仍含這筆（log 1.15 K2 實測：hasFatalErrors() 為 true、compileErrors 101 筆；
    // 讀碼 Compilation.cpp:1507-1508：因此 elaboration 被跳過，virtualIfaceInstances 迴圈沒跑）。存在性斷言證明單獨
    // analyze 已含這筆。後半已實測能抓的是「map 路徑注入不同的診斷」，與 §7 #22 同類
    // （注入時這條紅在 compileErrors 比對，log 1.11）。
    constexpr std::string_view code = R"sv(
        interface ifc #(parameter int W = no_such_ident);
        endinterface
        package vif_err_pkg;
          import uvm_pkg::*;
          class vif_user;
            function void f(string n);
              virtual ifc v;
              void'(uvm_config_db#(virtual ifc)::get(null, "", n, v));
            endfunction
          endclass
        endpackage
    )sv";
    auto probe = writeTempFile("vif_param_error_probe.sv", code);
    json arguments = {{"files", json::array({probe})},
                      {"includeDirs", json::array({uvmSrcDir().string()})},
                      {"libraryFiles", json::array({(uvmSrcDir() / "uvm_pkg.sv").string()})}};

    McpServer alone;
    json aloneResponse = call(alone, toolCallRequest(41, "darkfield.analyze", arguments));
    REQUIRE(aloneResponse["result"]["isError"] == false);
    const json& aloneContent = aloneResponse["result"]["structuredContent"];
    REQUIRE(aloneContent.at("compileErrors").dump().find("no_such_ident") != std::string::npos);

    McpServer ordered;
    json mapResponse = call(ordered, toolCallRequest(42, "darkfield.config_db_map", arguments));
    REQUIRE(mapResponse["result"]["isError"] == false);
    bool foundVif = false;
    for (const auto& access : mapResponse["result"]["structuredContent"]["accesses"]) {
        if (access.value("origin", json()) != "user" || access.value("op", json()) != "get")
            continue;
        if (access.value("typeName", json()).get<std::string>().find("ifc") == std::string::npos)
            continue;
        foundVif = true;
        CHECK(access.value("typeResolved", json()) == false);
    }
    CHECK(foundVif);

    json orderedResponse = call(ordered, toolCallRequest(43, "darkfield.analyze", arguments));
    REQUIRE(orderedResponse["result"]["isError"] == false);
    const json& orderedContent = orderedResponse["result"]["structuredContent"];

    CHECK(orderedContent.at("compileErrors") == aloneContent.at("compileErrors"));
    CHECK(orderedContent.at("diagnostics") == aloneContent.at("diagnostics"));
}

// ---------------------------------------------------------------------------
// milestone/forced-param-strings —— M1：forced 特化裡由參數湊出來的 field，
// MCP 出口要吐 null，不是湊出來的字串。fixture 形狀與
// ConfigDbWildcardTests.cpp 的 R1 相同。規格：docs/log/2026-09-15.md「里程碑二」。
// ---------------------------------------------------------------------------

TEST_CASE("M1：forced 特化裡引用類別參數的 field，config_db_map 吐 null",
          "[mcp][tools][forced-param]") {
    auto stub = writeTempFile("uvm_pkg_for_forced_param_m1.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("forced_param_m1.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class dead_r1 #(string P = "x*");
            function void f();
              int v;
              void'(uvm_config_db#(int)::get(null, "", P, v));
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(20, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE(accesses.size() == 1);
    const auto& access = accesses[0];

    CHECK(access.value("fromForcedSpecialization", json()) == true);
    CHECK(access.at("fieldName").is_null());
}

// ---------------------------------------------------------------------------
// 9. 吃真實 UVM：config_db_map 至少收到 UVM 內部那筆 library 來源的呼叫
// ---------------------------------------------------------------------------

TEST_CASE("真實 UVM 下 config_db_map 收到函式庫來源的呼叫", "[mcp][tools][real_uvm]") {
    auto probe = writeTempFile("real_uvm_probe.sv", R"sv(
        package probe_pkg;
          import uvm_pkg::*;
        endpackage
    )sv");

    McpServer server;
    json response = call(
        server,
        toolCallRequest(10, "darkfield.config_db_map",
                        {{"files", json::array({probe})},
                         {"includeDirs", json::array({uvmSrcDir().string()})},
                         {"libraryFiles", json::array({(uvmSrcDir() / "uvm_pkg.sv").string()})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto accesses = response["result"]["structuredContent"]["accesses"];
    REQUIRE_FALSE(accesses.empty());

    bool foundLibraryAccess = false;
    for (const auto& access : accesses) {
        if (access.value("origin", json()) == "library")
            foundLibraryAccess = true;
    }
    CHECK(foundLibraryAccess);
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #1：畸形但型別不符的欄位不得讓進程崩潰
// ---------------------------------------------------------------------------
//
// 三條都是實測坐實的崩潰（原本 exit 134 / SIGABRT）：nlohmann 的
// `json::value<T>(key, default)` 在欄位存在但型別不是 T 時丟 type_error.302；
// `.value()` 本身在 *this 不是物件時丟 type_error.306。畸形/惡意輸入的欄位
// 型別完全不可信任，一則這樣的訊息就能拖死整個常駐進程。

TEST_CASE("欄位型別不符不會讓進程崩潰，且回應合法", "[mcp][protocol][crash]") {
    McpServer server;

    // ⚠ 2026-09 修復輪的教訓：光斷言「有合法回應、進程沒死」守不住這裡的主修法
    // （getStringOr/getObjectOr）——handleLine 外層還有一道 `catch (json::exception)`
    // 防禦深度，就算把主修法整個拿掉，例外一樣會被那道網接住、序列化成合法的
    // `-32603 internal error`，於是「有回應、能 parse」這種弱斷言完全看不出差異。
    // 這正是 CLAUDE.md 記載的「兩個修法互為冗餘，單一 mutation 觀察不到」——
    // 每個情境都必須斷言**具體該有的錯誤語意**，並且明確排除 -32603，
    // 才能證明是主修法生效、不是被最後一道網接住。

    SECTION("initialize：params.protocolVersion 是數字，不是字串") {
        json request = {{"jsonrpc", "2.0"},
                        {"id", 100},
                        {"method", "initialize"},
                        {"params", {{"protocolVersion", 123}}}};
        auto response = server.handleLine(request.dump());
        REQUIRE(response.has_value());
        json j = json::parse(*response); // 不拋例外就是本測試的第一道防線
        // 型別不符時退化成「當作沒給」，回我們支援的版本 —— 不是 protocol error，
        // 因為 initialize 本來就該對不合作的客戶端也給出可用的回應。
        REQUIRE(j.contains("result"));
        CHECK(j["result"]["protocolVersion"] == "2025-11-25");
        // 明確排除「被外層安全網接住」這個混淆結果：那樣會是 error/-32603，
        // 沒有 result。
        CHECK_FALSE(j.contains("error"));
    }

    SECTION("initialize：params 本身是陣列，不是物件") {
        json request = {{"jsonrpc", "2.0"},
                        {"id", 101},
                        {"method", "initialize"},
                        {"params", json::array({1, 2})}};
        auto response = server.handleLine(request.dump());
        REQUIRE(response.has_value());
        json j = json::parse(*response);
        // 同上：params 不是物件時也該退化成「當作沒給」，正常協商出我們支援的
        // 版本 —— 不是被外層安全網接住的 -32603。
        REQUIRE(j.contains("result"));
        CHECK(j["result"]["protocolVersion"] == "2025-11-25");
        CHECK_FALSE(j.contains("error"));
    }

    SECTION("tools/call：params.name 是數字，不是字串") {
        json request = {{"jsonrpc", "2.0"},
                        {"id", 102},
                        {"method", "tools/call"},
                        {"params", {{"name", 42}}}};
        auto response = server.handleLine(request.dump());
        REQUIRE(response.has_value());
        json j = json::parse(*response);
        // name 型別不符等同「認不出合法的 tool 名稱」，是 protocol error —
        // 具體是 -32602（unknown tool），不是被外層安全網接住的 -32603。
        // 只斷言「有 error、沒有 result」守不住這裡：被安全網接住一樣滿足
        // 這兩個條件，這正是修復輪暴露的真缺口。
        REQUIRE(j.contains("error"));
        CHECK_FALSE(j.contains("result"));
        CHECK(j["error"]["code"] == -32602);
        CHECK(j["error"]["code"] != -32603);
    }

    // 崩潰之後（如果真的崩潰的話）不會有下一行；證明進程仍活著、狀態正常，
    // 不是「這次沒死但已經壞掉」。
    json followUp = call(server, {{"jsonrpc", "2.0"}, {"id", 103}, {"method", "tools/list"}});
    REQUIRE(followUp.contains("result"));
    CHECK(followUp["result"]["tools"].size() == 2);
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #2：compileErrors 的位置要解開 macro 展開
// ---------------------------------------------------------------------------

TEST_CASE("compileErrors 的位置解開巨集展開，不是巨集內部座標", "[mcp][tools]") {
    // 規格 §4.2 的既有先例：SourceManager::getColumnNumber 不解 macro location
    // （getLineNumber/getFileName 會），沒有先呼叫 getFullyOriginalLoc 就會拿到
    // column == 0 —— 這正是修復前的實測症狀。ConfigDbCollector.cpp:107 早就
    // 避開這個坑，compileErrors 的渲染路徑先前漏了。
    const std::string macroCallLine = "  `BAD(z)";
    std::string content =
        "`define BAD(x) int x int y\nmodule m;\n" + macroCallLine + "\nendmodule\n";
    auto macroFile = writeTempFile("macro_syntax_error.sv", content);

    McpServer server;
    json response = call(
        server, toolCallRequest(30, "darkfield.analyze", {{"files", json::array({macroFile})}}));

    REQUIRE(response["result"]["isError"] == false);
    auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
    REQUIRE_FALSE(compileErrors.empty());

    // 找出錨在巨集呼叫那一行（原始檔案第 3 行）的錯誤 —— 位置有解開才會落在
    // 呼叫處那一行；沒解開的話仍然是非零但也可能剛好對得上（弱斷言),所以連
    // line 都要核對，不能只看 column。
    bool foundAtCallSite = false;
    for (const auto& err : compileErrors) {
        if (err.at("line") != 3)
            continue;
        foundAtCallSite = true;

        int column = err.value("column", json()).get<int>();
        CHECK(column != 0); // 修復前的症狀：column 恆為 0

        // column 必須對得上巨集呼叫處的真實字元位置：引數 z 後面那個字元
        // （右括號）在原始檔案第 3 行裡的 1-based 欄位 —— 不是隨便非零就算過。
        auto zPos = macroCallLine.find('z');
        REQUIRE(zPos != std::string::npos);
        int expectedColumn = static_cast<int>(zPos) + 2; // 1-based，z 後面那個字元
        CHECK(column == expectedColumn);
        REQUIRE(static_cast<size_t>(column - 1) < macroCallLine.size());
        CHECK(macroCallLine[static_cast<size_t>(column - 1)] == ')');
    }
    CHECK(foundAtCallSite);
}

// ---------------------------------------------------------------------------
// 第二輪冷讀 #1：file 欄位一律是絕對路徑，與呼叫端傳的是相對還是絕對無關
// ---------------------------------------------------------------------------
//
// 上一輪回報「SourceManager 內部的 weakly_canonical 已經把這件事處理好了」
// 是錯的：那段 weakly_canonical 只算內部查找用的 absPath，**顯示用的檔名**
// 另外走 fs::proximate（相對於目前工作目錄），實測會吐出一串 `../..`。
// 這裡直接斷言 fs::path(...).is_absolute()，不是「有包含檔名」這種弱斷言。

TEST_CASE("file 欄位一律是絕對路徑，不論輸入是相對或絕對路徑", "[mcp][tools]") {
    McpServer server;

    // 用有語法錯誤的 fixture（前一條測試已經驗證過位置解析正確），確保一定
    // 有 compileErrors 可以檢查 file 欄位。相對路徑那組把呼叫端的工作目錄
    // 換成暫存目錄，餵一個純檔名。
    auto errorFile = writeTempFile("abs_path_syntax_error.sv", R"sv(
        module m;
          int x
          int y;
        endmodule
    )sv");
    REQUIRE(std::filesystem::path(errorFile).is_absolute());

    SECTION("錯誤檔案：輸入絕對路徑，file 欄位仍是絕對路徑") {
        json response = call(
            server, toolCallRequest(71, "darkfield.analyze", {{"files", json::array({errorFile})}}));
        REQUIRE(response["result"]["isError"] == false);
        auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
        REQUIRE_FALSE(compileErrors.empty());
        for (const auto& err : compileErrors) {
            std::string file = err.value("file", json()).get<std::string>();
            INFO("file = " << file);
            CHECK(std::filesystem::path(file).is_absolute());
            // 不能只斷言「絕對」，還要確認真的是解析回同一個檔案 —— 不是隨便
            // 一個絕對路徑就算過。
            CHECK(std::filesystem::path(file).filename() ==
                  std::filesystem::path(errorFile).filename());
            // 也不能只看 filename()：路徑中間夾著沒收斂的 `..` 一樣能通過上面
            // 兩條斷言，必須另外核對路徑本身有沒有收斂。
            CHECK_FALSE(hasDotDotComponent(std::filesystem::path(file)));
        }
    }

    SECTION("錯誤檔案：輸入相對路徑，file 欄位仍是絕對路徑") {
        // 把 errorFile 的路徑拆成「目錄」與「檔名」，傳純檔名進去，並把 server
        // 呼叫端的請求路徑改成相對於該目錄 —— 用 chdir 模擬 agent 從那個目錄
        // 啟動 server 的情境（規格 §9 未決 1：相對路徑相對於 server 的工作
        // 目錄）。
        auto errorPath = std::filesystem::path(errorFile);
        auto previousCwd = std::filesystem::current_path();
        std::filesystem::current_path(errorPath.parent_path());
        std::string relativeName = errorPath.filename().string();

        json response;
        try {
            response = call(server, toolCallRequest(72, "darkfield.analyze",
                                                    {{"files", json::array({relativeName})}}));
        }
        catch (...) {
            std::filesystem::current_path(previousCwd);
            throw;
        }
        std::filesystem::current_path(previousCwd);

        REQUIRE(response["result"]["isError"] == false);
        auto compileErrors = response["result"]["structuredContent"]["compileErrors"];
        REQUIRE_FALSE(compileErrors.empty());
        for (const auto& err : compileErrors) {
            std::string file = err.value("file", json()).get<std::string>();
            INFO("file = " << file);
            CHECK(std::filesystem::path(file).is_absolute());
            CHECK(std::filesystem::path(file).filename() == relativeName);
            CHECK_FALSE(hasDotDotComponent(std::filesystem::path(file)));
        }
    }
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #3：ping 必須實作（MCP 規格：接收方 MUST 回應）
// ---------------------------------------------------------------------------

TEST_CASE("ping 回空 result，不是 method not found", "[mcp][protocol]") {
    McpServer server;
    json response = call(server, {{"jsonrpc", "2.0"}, {"id", 40}, {"method", "ping"}});

    CHECK_FALSE(response.contains("error"));
    REQUIRE(response.contains("result"));
    CHECK(response["result"].is_object());
    CHECK(response["result"].empty());
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #4：裸換行防線要覆蓋所有回應路徑，不是只有 -32601 那條
// ---------------------------------------------------------------------------
//
// 先前的測試只餵「method 名稱帶 \n」，走 -32601 錯誤路徑，而那條路徑驗的性質是
// dump() 免費保證的，沒有測到「萬一某條路徑改用 dump(N) 之類的 pretty print」
// 這種退化。這裡把同一斷言套到 initialize、tools/list、tools/call 成功、
// tools/call 的 isError、以及另一種 protocol error 上。

namespace {
void checkSingleLineJson(const std::optional<std::string>& response) {
    REQUIRE(response.has_value());
    CHECK(response->find('\n') == std::string::npos);
    CHECK_NOTHROW(json::parse(*response));
}
} // namespace

TEST_CASE("所有回應路徑都不含裸換行", "[mcp][protocol]") {
    McpServer server;

    SECTION("initialize：客戶端送進來的 protocolVersion 帶換行") {
        json request = {{"jsonrpc", "2.0"},
                        {"id", 50},
                        {"method", "initialize"},
                        {"params", {{"protocolVersion", "weird\nversion"}}}};
        checkSingleLineJson(server.handleLine(request.dump()));
    }

    SECTION("tools/list：靜態內容的基準線") {
        checkSingleLineJson(
            server.handleLine(json{{"jsonrpc", "2.0"}, {"id", 51}, {"method", "tools/list"}}.dump()));
    }

    SECTION("tools/call 的 isError：錯誤訊息裡帶著使用者輸入的路徑，路徑帶換行") {
        json request = toolCallRequest(
            52, "darkfield.analyze", {{"files", json::array({"/no/such\npath/with_newline.sv"})}});
        auto response = server.handleLine(request.dump());
        checkSingleLineJson(response);
        json j = json::parse(*response);
        CHECK(j["result"]["isError"] == true);
    }

    SECTION("tools/call 成功：structuredContent 裡的 file 欄位帶換行") {
        // 檔案路徑本身可以合法包含換行字元（POSIX 只禁 NUL 和 '/'）；
        // SourceManager::getFileName 會原樣回傳解析後的絕對路徑，因此 file
        // 欄位可能帶換行 —— 這是比「method 名稱帶換行」更貼近真實情境的觸發點。
        auto dirWithNewline = mcpTestTempDir() / "weird\nsubdir";
        std::filesystem::create_directories(dirWithNewline);
        auto filePath = dirWithNewline / "ok.sv";
        {
            std::ofstream out(filePath, std::ios::trunc);
            out << darkfield::test::ConfigDbStub;
        }

        json request =
            toolCallRequest(53, "darkfield.analyze", {{"files", json::array({filePath.string()})}});
        auto response = server.handleLine(request.dump());
        checkSingleLineJson(response);
        json j = json::parse(*response);
        CHECK(j["result"]["isError"] == false);
    }

    SECTION("protocol error：未知 tool 名稱帶換行") {
        json request = toolCallRequest(54, "darkfield.no_such\ntool", {{"files", json::array()}});
        auto response = server.handleLine(request.dump());
        checkSingleLineJson(response);
        json j = json::parse(*response);
        REQUIRE(j.contains("error"));
    }
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #5：暖快取 —— 命中要能被確定性地觀察到
// ---------------------------------------------------------------------------
//
// 不用耗時比較（不穩定）。改用內容訊號：先編出含 v1_field 的結果、在磁碟上把
// 同一個檔案換成含 v2_field 的內容、但完全不改變 ToolInput 再呼叫一次 ——
// 命中快取的話會拿到*舊*結果（v1_field），這既證明了快取真的被使用，也同時
// 印證 §9 未決 2 記錄在案的限制（不偵測 mtime）。最後用不同的輸入證明快取不是
// 整個壞掉、卡在同一個答案，而是確實依鍵區分。

TEST_CASE("暖快取命中：相同輸入重複呼叫拿到舊結果，不同輸入立刻反映新內容",
          "[mcp][tools][cache]") {
    auto stub = writeTempFile("uvm_pkg_for_cache_test.sv", darkfield::test::ConfigDbStub);
    auto target = writeTempFile("cache_target.sv", R"sv(
        package pkg_v1;
          import uvm_pkg::*;
          class comp_v1;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "v1_field", n);
            endfunction
          endclass
        endpackage
    )sv");

    McpServer server;
    json input = {{"files", json::array({stub, target})}};

    // 第一次呼叫：拿到 v1_field。
    json first = call(server, toolCallRequest(60, "darkfield.config_db_map", input));
    REQUIRE(first["result"]["isError"] == false);
    auto firstFields = first["result"]["structuredContent"]["accesses"];
    REQUIRE(firstFields.size() == 1);
    CHECK(firstFields[0]["fieldName"] == "v1_field");

    // 磁碟上的內容換成 v2_field，但 ToolInput（files 陣列）完全沒變。
    {
        std::ofstream out(target, std::ios::trunc);
        out << R"sv(
        package pkg_v2;
          import uvm_pkg::*;
          class comp_v2;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "v2_field", n);
            endfunction
          endclass
        endpackage
    )sv";
    }

    // 第二次呼叫：完全相同的輸入。命中快取的話應該還是 v1_field（舊結果），
    // 不會注意到磁碟上已經換成 v2_field —— 這正是快取生效的確定性訊號。
    json second = call(server, toolCallRequest(61, "darkfield.config_db_map", input));
    REQUIRE(second["result"]["isError"] == false);
    auto secondFields = second["result"]["structuredContent"]["accesses"];
    REQUIRE(secondFields.size() == 1);
    CHECK(secondFields[0]["fieldName"] == "v1_field"); // 舊結果 —— 證明真的命中快取

    // 換一個不同的輸入（不同檔名，內容是新寫的 v2 版本）：快取不是壞掉卡死在
    // 同一個答案，鍵不同就會確實重編，拿到目前磁碟上的內容。
    auto otherTarget = writeTempFile("cache_target_v2_copy.sv", R"sv(
        package pkg_v2_copy;
          import uvm_pkg::*;
          class comp_v2_copy;
            function void go();
              int n;
              uvm_config_db#(int)::set(null, "", "v2_field", n);
            endfunction
          endclass
        endpackage
    )sv");
    json differentInput = {{"files", json::array({stub, otherTarget})}};
    json third = call(server, toolCallRequest(62, "darkfield.config_db_map", differentInput));
    REQUIRE(third["result"]["isError"] == false);
    auto thirdFields = third["result"]["structuredContent"]["accesses"];
    REQUIRE(thirdFields.size() == 1);
    CHECK(thirdFields[0]["fieldName"] == "v2_field");
}

// ---------------------------------------------------------------------------
// 修復輪 2026-09 #6：頂層不是 JSON 物件時要回 -32600，不能靜默吞掉
// ---------------------------------------------------------------------------

TEST_CASE("頂層非物件的訊息回 -32600，不是被當成 notification 吞掉", "[mcp][protocol]") {
    McpServer server;

    for (std::string_view raw : {"[1,2,3]", "\"just a string\"", "42", "null", "true"}) {
        INFO("raw = " << raw);
        auto response = server.handleLine(raw);
        REQUIRE(response.has_value()); // 修復前：這裡是 nullopt（被靜默吞掉）
        json j = json::parse(*response);
        REQUIRE(j.contains("error"));
        CHECK(j["error"]["code"] == -32600);
    }
}

// ---------------------------------------------------------------------------
// 第三輪冷讀 #2：makeInternalErrorLine 是純函式，卻沒有任何測試直接呼叫它
// ---------------------------------------------------------------------------
//
// main.cpp 的兩處呼叫點都是「例外真的逃出 handleLine」才會走到，正常測試打不
// 到；但這個函式本身不依賴任何例外情境，是可以直接呼叫、直接斷言的純函式，
// 沒有理由沒有防線。

TEST_CASE("makeInternalErrorLine 產生合法的 -32603 JSON-RPC error", "[mcp][protocol]") {
    // 訊息裡刻意帶換行 —— 同時驗證「id 是 null、code 是 -32603、message 原樣
    // 帶出」與「輸出是不含裸換行的單行 JSON」。
    std::string line = McpServer::makeInternalErrorLine("boom\nwith a newline");

    CHECK(line.find('\n') == std::string::npos);
    CHECK_NOTHROW(json::parse(line));

    json j = json::parse(line);
    REQUIRE(j.contains("error"));
    CHECK(j.at("id").is_null());
    CHECK(j["error"]["code"] == -32603);
    CHECK(j["error"]["message"] == "boom\nwith a newline");
}

// ---------------------------------------------------------------------------
// 第四輪冷讀：非法 UTF-8 會讓「最後一道網」自己丟例外
// ---------------------------------------------------------------------------
//
// nlohmann 預設 `error_handler_t::strict`：字串含非法 UTF-8 時 `.dump()` 會丟
// `type_error(316)`。這正好打在防線本身 —— catch 區塊或 makeInternalErrorLine
// 裡若還用裸 `.dump()`，序列化失敗會直接逃出所有防禦、變成 `std::terminate`。
// 這不是理論情境：`resolveAbsoluteFileName`（model/FileNames.h）處理的路徑來自檔案
// 系統、不經過 JSON parser 驗證，而檔名沒有編碼保證。

TEST_CASE("makeInternalErrorLine 對含非法 UTF-8 的訊息不會丟例外", "[mcp][protocol]") {
    // 0xFF 不是任何合法 UTF-8 序列的起始位元組。
    std::string messageWithBadUtf8 = "boom \xFF at the end";

    std::string line;
    CHECK_NOTHROW(line = McpServer::makeInternalErrorLine(messageWithBadUtf8));

    CHECK(line.find('\n') == std::string::npos);
    CHECK_NOTHROW(json::parse(line));

    json j = json::parse(line);
    REQUIRE(j.contains("error"));
    CHECK(j["error"]["code"] == -32603);
}

// 這裡原本應該再補一條「走完整 handleLine 路徑、訊息含非法 UTF-8」的測試
// （例如讓 tool 讀一個檔名含非法位元組的路徑）。實測這條路在目前的平台
// （macOS + APFS）走不通，兩個環節都會先擋下來，記錄如下：
//
// 1. 檔名本身含非法 UTF-8 位元組：APFS 直接拒絕建立這樣的檔案
//    （驗證：`open(b"bad_utf8_\xff.sv", "wb")` → `OSError: [Errno 92]
//    Illegal byte sequence`），連 fixture 都寫不出來。
// 2. 想從 JSON-RPC 請求本身夾帶非法 UTF-8（例如用 `\uD800` 這種孤立
//    surrogate）：nlohmann 的 parser 在**解析請求**這一步就先擋下來
//    （`parse_error.101`：「surrogate U+D800..U+DBFF must be followed by
//    U+DC00..U+DFFF」），根本進不到我們的程式碼。
// 3. 讓來源檔案的*內容*（不是檔名）含非法位元組：實測 slang 對這種情況給的
//    是固定的 "UTF-8 sequence in source text..." 訊息，**不會把原始位元組
//    嵌回訊息文字**，所以走這條路產生不出含非法 UTF-8 的輸出可以拿來測。
//
// 因此這個環境下能重現的入口只有 makeInternalErrorLine 直接呼叫（上面那條）
// ——它是所有「main 最後一道網」與「handleLine 內層 catch」共用的同一個
// dumpLine 實作，覆蓋到它等同覆蓋到那些路徑的序列化行為。

// 被 error 參數污染的型別包在外層特化裡（`wrap#(<error>)`）：config_db_map 印出什麼。
// 2026-11-17 量到的現況，不是規格；backlog「被 error 參數污染的型別包在外層特化裡」若把
// 收集器的 isError() 守衛改成遞迴，這條測試會紅，那是預期的（2026-11-17 mutation M1 實測紅）。
// M1 下逐列量到的（log 2026-11-17 第 7.2 節）：extends 的 get、set 兩列不變（兩筆在出口併成一列，
// 決策 74，少掉 argIsError 那筆後輸出相同）；direct_a 的 get 變成 0 列。當時 REQUIRE 在那裡中止，
// 後面的列沒有量到（2026-12-10 起 extends 兩列分開，表格列序已不同，這段只是歷史紀錄）。
// 冷讀的讀碼推論是那幾列裡只有 direct_a 的 set 會變。
namespace {
std::string wrapMapSource(const char* kind, const char* op) {
    std::string s;
    if (std::string(kind) == "extends") {
        s = R"sv(
        package pm;
          import uvm_pkg::*;
          class cfg_t; endclass
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              T v;
              uvm_config_db#(T)::OP(null, "*", "fld", v);
            endfunction
          endclass
          class mid #(type T) extends base#(wrap#(T)); endclass
          class outer_c #(type U = int);
            function void g();
              mid#(cfg_t) x;
            endfunction
          endclass
        endpackage
        )sv";
    } else {
        s = R"sv(
        package pm;
          import uvm_pkg::*;
          class cfg_t; endclass
          class wrap #(type W = int); endclass
          class base #(type T);
            function void f();
              wrap#(T) v;
              uvm_config_db#(wrap#(T))::OP(null, "*", "fld", v);
            endfunction
          endclass
        )sv";
        if (std::string(kind) == "direct_b" || std::string(kind) == "direct_d")
            s += "class outer_c #(type U = int);\nfunction void g();\n  base#(cfg_t) x;\nendfunction\nendclass\n";
        s += "endpackage\n";
        if (std::string(kind) == "direct_c" || std::string(kind) == "direct_d")
            s += "module tb;\n  import pm::*;\n  base#(int) b;\nendmodule\n";
    }
    s.replace(s.find("OP"), 2, op);
    return s;
}
} // namespace

TEST_CASE("config_db_map：被 error 污染的 wrap 特化印出什麼（extends 與直寫形狀）",
          "[mcp][tools][wrap_error][measured]") {
    // 量到的重點：
    // - 輸出任何地方都沒有 `<error>` 字樣：型別的 toString() 印的是宣告時的參數名。
    // - extends 形狀：收集層有兩筆（一筆 argIsError、一筆 argOK），出口依決策 73／74 併成一列
    //   （除了兩個旗標以外逐字相同），旗標 AND 之後仍是 (true, true)，看不出被污染。
    //   2026-12-10 起 typeResolved 進鍵：兩筆只差它，不再併，extends 輸出兩列（false、true）。
    // - resolvedTypeName 也印宣告時的參數名（`wrap#(pm::mid::T)`），沒有解成 cfg_t。
    // - 直寫 (a)（沒人特化）那一列的 fromDefaultParameters 是 false，(b) 是 true。
    auto stub = writeTempFile("uvm_pkg_for_wrap_map.sv", darkfield::test::ConfigDbStub);
    struct Expected {
        const char* kind;
        const char* op;
        const char* typeName;
        const char* resolvedTypeName;
        bool forced;
        bool def;
        // 每一列的 typeResolved，依出口列序。只差 typeResolved 的列不併（決策 73／74）。
        std::vector<bool> resolved;
    };
    const Expected expected[] = {
        // extends：收集層兩筆（argIsError 那筆 typeResolved=false、argOK 那筆 true），
        // 現在只差 typeResolved，不再併成一列。2026-12-10 實測先 false 後 true。
        {"extends", "get", "pm::base::T", "wrap#(pm::mid::T)", true, true, {false, true}},
        {"extends", "set", "pm::base::T", "wrap#(pm::mid::T)", true, true, {false, true}},
        {"direct_a", "get", "wrap#(pm::base::T)", "wrap#(pm::base::T)", true, false, {false}},
        {"direct_a", "set", "wrap#(pm::base::T)", "wrap#(pm::base::T)", true, false, {false}},
        {"direct_b", "get", "wrap#(pm::base::T)", "wrap#(pm::base::T)", true, true, {true}},
        {"direct_b", "set", "wrap#(pm::base::T)", "wrap#(pm::base::T)", true, true, {true}},
        // 有真實特化 base#(int) 時，真實那筆與 outer_c 裡 base#(cfg_t) 那筆併成一列，旗標 AND 成 false。
        {"direct_c", "get", "wrap#(pm::base::T)", "wrap#(pm::base::T)", false, false, {true}},
        {"direct_d", "set", "wrap#(pm::base::T)", "wrap#(pm::base::T)", false, false, {true}},
    };
    int id = 900;
    for (const auto& e : expected) {
        CAPTURE(e.kind, e.op);
        auto f = writeTempFile(std::string("wrap_map_") + e.kind + "_" + e.op + ".sv",
                               wrapMapSource(e.kind, e.op));
        McpServer server;
        json response = call(server, toolCallRequest(id++, "darkfield.config_db_map",
                                                     {{"files", json::array({stub, f})}}));
        REQUIRE(response["result"]["isError"] == false);
        CHECK(response["result"]["structuredContent"].dump().find("<error>") == std::string::npos);
        auto rows = accessesOfField(response, "fld");
        REQUIRE(rows.size() == e.resolved.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            CAPTURE(i);
            CHECK(rows[i]["op"] == e.op);
            CHECK(rows[i]["typeName"] == e.typeName);
            CHECK(rows[i]["resolvedTypeName"] == e.resolvedTypeName);
            CHECK(rows[i]["fromForcedSpecialization"] == e.forced);
            CHECK(rows[i]["fromDefaultParameters"] == e.def);
            CHECK(rows[i]["typeResolved"] == e.resolved[i]);
            CHECK(rows[i]["origin"] == "user");
            CHECK(rows[i]["line"] == 9);
            CHECK(rows[i]["column"] == 15);
        }
    }
}

// ---------------------------------------------------------------------------
// typeResolved（milestone/mcp-type-resolved）：每列 access 的 `typeResolved` =
// !isUnresolvedType(valueType)（決策 25／81／82）。false 時 agent 不該信任型別字串。
// ---------------------------------------------------------------------------

TEST_CASE("typeResolved：已解析的普通型別為 true", "[mcp][tools][type-resolved]") {
    auto stub = writeTempFile("uvm_pkg_for_type_resolved_a.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_resolved_a.sv", R"sv(
        package p;
          import uvm_pkg::*;
          class cfg_x; endclass
          class cfg_y; endclass
          class agent_c #(type T = cfg_x);
            T cfg;
            function void f();
              void'(uvm_config_db#(T)::get(null, "", "cfg", cfg));
            endfunction
          endclass
        endpackage

        module tb;
          import p::*;
          agent_c#(cfg_y) a1;
        endmodule
    )sv");

    McpServer server;
    json response = call(server, toolCallRequest(31, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "cfg");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].value("typeResolved", json()).is_boolean());
    CHECK(rows[0].value("typeResolved", json()) == true);
}

namespace {
// 從未具現的 nest_c#(type T)（無預設值），沒有任何地方特化它。
std::string typeResolvedNestSource(const std::string& body) {
    std::string s = R"sv(
        package pn;
          import uvm_pkg::*;
          class wrapper #(type X = int); endclass
          class nest_c #(type T);
            BODY
          endclass
        endpackage
    )sv";
    s.replace(s.find("BODY"), 4, body);
    return s;
}
} // namespace

TEST_CASE("typeResolved：從未具現 class 裡包著未解析參數的型別為 false（backlog 探針）",
          "[mcp][tools][type-resolved]") {
    auto stub = writeTempFile("uvm_pkg_for_type_resolved_b.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_resolved_b.sv", typeResolvedNestSource(R"sv(
            typedef wrapper#(T) w_t;
            function void f();
              w_t v1;
              wrapper#(T) v2;
              uvm_config_db#(w_t)::set(null, "*", "alias_k", v1);
              uvm_config_db#(wrapper#(T))::set(null, "*", "direct_k", v2);
            endfunction
    )sv"));

    McpServer server;
    json response = call(server, toolCallRequest(32, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));
    REQUIRE(response["result"]["isError"] == false);
    for (const char* field : {"alias_k", "direct_k"}) {
        CAPTURE(field);
        auto rows = accessesOfField(response, field);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].value("typeResolved", json()).is_boolean());
        CHECK(rows[0].value("typeResolved", json()) == false);
    }
}

TEST_CASE("typeResolved：被污染型別包在 queue 裡也是 false（決策 82）",
          "[mcp][tools][type-resolved]") {
    auto stub = writeTempFile("uvm_pkg_for_type_resolved_c.sv", darkfield::test::ConfigDbStub);
    auto user = writeTempFile("type_resolved_c.sv", typeResolvedNestSource(R"sv(
            typedef wrapper#(T) q_t[$];
            function void f();
              q_t v;
              uvm_config_db#(q_t)::set(null, "*", "queue_k", v);
            endfunction
    )sv"));

    McpServer server;
    json response = call(server, toolCallRequest(33, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, user})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "queue_k");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].value("typeResolved", json()).is_boolean());
    CHECK(rows[0].value("typeResolved", json()) == false);
}

TEST_CASE("typeResolved：只差 typeResolved 的兩列不併", "[mcp][tools][type-resolved]") {
    // extends 形狀（見 wrap_error 測試）：同一呼叫位置、typeName／resolvedTypeName／兩旗標
    // 都逐字相同，只有 typeResolved 不同（false 先、true 後）。
    auto stub = writeTempFile("uvm_pkg_for_type_resolved_d.sv", darkfield::test::ConfigDbStub);
    auto f = writeTempFile("type_resolved_d.sv", wrapMapSource("extends", "get"));
    McpServer server;
    json response = call(server, toolCallRequest(34, "darkfield.config_db_map",
                                                 {{"files", json::array({stub, f})}}));
    REQUIRE(response["result"]["isError"] == false);
    auto rows = accessesOfField(response, "fld");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["typeResolved"] == false);
    CHECK(rows[1]["typeResolved"] == true);
    CHECK(rows[0]["typeName"] == rows[1]["typeName"]);
    CHECK(rows[0]["resolvedTypeName"] == rows[1]["resolvedTypeName"]);
    CHECK(rows[0]["line"] == rows[1]["line"]);
    CHECK(rows[0]["column"] == rows[1]["column"]);
}
