// 端對端測試：真的起 darkfield-mcp 執行檔，不透過 McpServer 的 C++ API。
//
// O2 把「組出貨版檢查登記表」的責任放進 src/mcp/main.cpp：
// registerFreeChecks → McpServer(std::move(registry))。
// tests/McpTests.cpp 全部用 McpServer 的預設建構子或手動注入的 registry，
// 沒有任何測試真的跑過 main.cpp —— 拿掉 main.cpp 裡的 registerFreeChecks，
// 出貨的 darkfield-mcp 就不會跑任何檢查，但既有 ctest 全綠。這裡補上這道防線。

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <sys/wait.h>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "TestHelpers.h"

// const json 上取欄位不用 ["key"]：規則見 tests/McpTests.cpp「config_db_map 的 returnValueUse 欄位」那段註解。

using nlohmann::json;

namespace {

std::filesystem::path execTestTempDir() {
    auto dir = std::filesystem::temp_directory_path() / "darkfield_mcp_exec_tests";
    std::filesystem::create_directories(dir);
    return dir;
}

std::string writeExecTempFile(const std::string& name, std::string_view content) {
    auto path = execTestTempDir() / name;
    std::ofstream out(path, std::ios::trunc);
    out << content;
    out.close();
    return path.string();
}

/// 跑 darkfield-mcp 執行檔，餵進 requestLine（單行 JSON-RPC 請求），回傳
/// {exitCode, stdout 全文}。用暫存檔承接輸入，而不是直接對 popen 的管線寫，
/// 這樣 shell 端的 `<` 重導向就能把 EOF 正確交給子進程（darkfield-mcp 讀到
/// EOF 才結束）。
struct RunResult {
    int exitCode = -1;
    std::string output;
};

RunResult runMcpExecutable(const std::string& requestLine) {
    auto inputPath = execTestTempDir() / "request.jsonl";
    {
        std::ofstream in(inputPath, std::ios::trunc);
        in << requestLine << "\n";
    }

    // 路徑加單引號：建置目錄或暫存目錄含空白時，shell 才不會把它拆開。
    std::string command =
        "'" + std::string(DARKFIELD_MCP_PATH) + "' < '" + inputPath.string() + "'";

    RunResult result;
    FILE* pipe = popen(command.c_str(), "r");
    REQUIRE(pipe != nullptr);

    std::array<char, 4096> buffer{};
    size_t n = 0;
    while ((n = fread(buffer.data(), 1, buffer.size(), pipe)) > 0)
        result.output.append(buffer.data(), n);

    int status = pclose(pipe);
    result.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
}

/// stdout 是一行一則 JSON-RPC 訊息（main.cpp 的規約）；抓出含 "result" 且
/// 帶 structuredContent.diagnostics 的那一行，解析成 json。
json findAnalyzeResponse(const std::string& output) {
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.empty())
            continue;
        json j = json::parse(line);
        if (j.contains("result") && j["result"].contains("structuredContent") &&
            j["result"]["structuredContent"].contains("diagnostics"))
            return j;
    }
    FAIL("stdout 沒有找到 darkfield.analyze 的回應：" << output);
    return json();
}

} // namespace

// ---------------------------------------------------------------------------
// main.cpp 的組裝：真的起 darkfield-mcp 執行檔，確認 analyze 出口含出貨的全部
// 檢查（CFGDB-001 / 004 / 005）。這條守的是 main.cpp 裡
// registerFreeChecks(registry) 這一行有沒有真的被呼叫到——
// tests/McpTests.cpp 的等價測試全部繞過 main.cpp，直接用 McpServer 的預設
// 建構子或手動注入的 registry，測不到這裡。
// ---------------------------------------------------------------------------

TEST_CASE("darkfield-mcp 執行檔的 analyze 輸出含出貨的全部檢查（main.cpp 組裝）",
          "[mcp][e2e]") {
    auto stub = writeExecTempFile("uvm_pkg_for_exec_test.sv", darkfield::test::ConfigDbStub);
    auto user = writeExecTempFile("all_checks_exec.sv", R"sv(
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

    json request = {{"jsonrpc", "2.0"},
                    {"id", 1},
                    {"method", "tools/call"},
                    {"params",
                     {{"name", "darkfield.analyze"},
                      {"arguments", {{"files", json::array({stub, user})}}}}}};

    RunResult result = runMcpExecutable(request.dump());
    CHECK(result.exitCode == 0);

    json response = findAnalyzeResponse(result.output);
    REQUIRE(response["result"]["isError"] == false);
    auto diagnostics = response["result"]["structuredContent"]["diagnostics"];

    std::vector<std::string> codes;
    for (const auto& diag : diagnostics)
        codes.push_back(diag.at("code").get<std::string>());
    std::sort(codes.begin(), codes.end());

    CHECK(codes == std::vector<std::string>{"CFGDB-001", "CFGDB-004", "CFGDB-005"});
}
