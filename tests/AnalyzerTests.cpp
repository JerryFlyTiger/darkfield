// Analyzer（darkfield-analyzer 的處理核心）單元測試：直接呼叫 handle／recompile，不經 stdio
// （設計稿 05 §5「Analyzer：直接呼叫處理函式」）。另有一條起真的 darkfield-analyzer 的整合測試。
//
// 用真實 UVM（DARKFIELD_UVM_SRC_DIR）當 uvm-core：沒有 .darkfield.json 時的預設（決策 41、53）。

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <slang/diagnostics/ParserDiags.h>
#include <slang/diagnostics/PreprocessorDiags.h>
#include <slang/syntax/SyntaxPrinter.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

#include "lsp/Analyzer.h"
#include "model/FileNames.h"
#include "proxy/Child.h"
#include "proxy/Framing.h"

// const json 上取欄位不用 ["key"]：規則見 tests/McpTests.cpp「config_db_map 的 returnValueUse 欄位」那段註解。

using namespace darkfield;
using json = nlohmann::ordered_json;

namespace {

AnalyzerOptions uvmOptions() {
    AnalyzerOptions options;
    options.uvmSourceDir = std::filesystem::path(DARKFIELD_UVM_SRC_DIR);
    return options;
}

std::string notification(const std::string& method, const json& params) {
    return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}}.dump();
}

std::string request(int id, const std::string& method, const json& params) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump();
}

void open(Analyzer& a, const std::string& uri, const std::string& text) {
    CHECK(a.handle(notification("df/didOpen", {{"textDocument",
                                                 {{"uri", uri}, {"languageId", "systemverilog"},
                                                  {"version", 1}, {"text", text}}}}))
              .empty());
}

void replaceAll(Analyzer& a, const std::string& uri, const std::string& text, int version) {
    CHECK(a.handle(notification("df/didChange",
                                {{"textDocument", {{"uri", uri}, {"version", version}}},
                                 {"contentChanges", json::array({{{"text", text}}})}}))
              .empty());
}

/// df/complete 的 result。
json complete(Analyzer& a, const std::string& uri, uint32_t line, uint32_t character) {
    auto out = a.handle(request(9, "df/complete",
                                {{"uri", uri},
                                 {"position", {{"line", line}, {"character", character}}},
                                 {"requestId", 1}}));
    REQUIRE(out.size() == 1);
    json r = json::parse(out[0]);
    CHECK(r["id"] == 9);
    return r["result"];
}

std::vector<std::string> labels(const json& result) {
    std::vector<std::string> out;
    for (const json& item : result.at("items"))
        out.push_back(item.at("label").get<std::string>());
    return out;
}

bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

int countField(const ConfigDbKeyIndex& index, const std::string& field) {
    return int(std::count_if(index.entries.begin(), index.entries.end(),
                             [&](const ConfigDbKeyEntry& e) { return e.fieldName == field; }));
}

const std::string kSetFile = R"sv(package pa;
  import uvm_pkg::*;
  class my_cfg; endclass
  class env_c;
    function void build();
      my_cfg c;
      uvm_config_db#(int)::set(null, "*", "vif_key", 1);
      uvm_config_db#(my_cfg)::set(null, "*", "cfg_key", c);
    endfunction
  endclass
endpackage
)sv";

// 第 5 行（0 起算）：註解裡有中文，UTF-16 與 byte offset 不同。
const std::string kGetFile = "package pb;\n"
                             "  import uvm_pkg::*;\n"
                             "  class drv_c extends uvm_component;\n"
                             "    function void build();\n"
                             "      int v;\n"
                             "      /* 中文 */ uvm_config_db#(int)::get(this, \"\", \"vi\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "endpackage\n";

// LSP 診斷測試用（設計稿 08 §5 第二項）：同一個 field，set 是 int、get 是 bit
// → CFGDB-001 真陽性，錨在 get 那一行。pkg 參數讓同一份 Analyzer 可以同時開好幾份
// （package 名稱在同一次編譯裡不能重複）。field 參數：2026-11-05 起（決策 70）CFGDB-001 對
// 每個不同的使用者 get 位置各報一筆，兩份文件用同一個 field 也是各出一筆
// （src/analysis/ConfigDbTypeMismatch.cpp）。更早的版本以 (field, get 型別) 全域去重、只留
// 一個錨點，那時兩份文件要各自出診斷必須換 field 名稱；現有測試的換名保留，但已不是必要。
std::string mismatchFile(const std::string& pkg, const std::string& field = "cfg_key") {
    return "package " + pkg + ";\n"
          "  import uvm_pkg::*;\n"
          "  class drv_c extends uvm_component;\n"
          "    function void build();\n"
          "      bit v;\n"
          "      uvm_config_db#(int)::set(null, \"*\", \"" + field + "\", 1);\n"
          "      void'(uvm_config_db#(bit)::get(this, \"\", \"" + field + "\", v));\n"
          "    endfunction\n"
          "  endclass\n"
          "endpackage\n";
}

// 同一個 field，set/get 型別一致：沒有 CFGDB-001。
std::string noMismatchFile(const std::string& pkg, const std::string& field = "cfg_key") {
    return "package " + pkg + ";\n"
          "  import uvm_pkg::*;\n"
          "  class drv_c extends uvm_component;\n"
          "    function void build();\n"
          "      int v;\n"
          "      uvm_config_db#(int)::set(null, \"*\", \"" + field + "\", 1);\n"
          "      void'(uvm_config_db#(int)::get(this, \"\", \"" + field + "\", v));\n"
          "    endfunction\n"
          "  endclass\n"
          "endpackage\n";
}

// 打到一半：get( 沒結尾，字串吞掉後面的內容，語法錯誤（同「同檔補回」測試的手法）。
std::string brokenGetFile(const std::string& pkg, const std::string& field = "cfg_key") {
    return "package " + pkg + ";\n"
          "  import uvm_pkg::*;\n"
          "  class drv_c extends uvm_component;\n"
          "    function void build();\n"
          "      bit v;\n"
          "      uvm_config_db#(int)::set(null, \"*\", \"" + field + "\", 1);\n"
          "      void'(uvm_config_db#(bit)::get(this, \"\", \"" + field + "\n"
          "    endfunction\n"
          "  endclass\n"
          "endpackage\n";
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        path = std::filesystem::temp_directory_path() /
               ("df-analyzer-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& name, const std::string& text) const {
        std::ofstream(path / name, std::ios::binary) << text;
    }
    std::string uri(const std::string& name) const { return "file://" + (path / name).string(); }
    static inline int counter = 0;
};

/// 暫時把 fd 2 接到一個暫存檔，等 ChildProcess::spawn() 之後再復原：spawn 當下子程序
/// 已經拿到自己的 fd 表拷貝，復原自己的不會影響它——子程序的 stderr 直接寫到那個檔。
/// ChildProcess 不接管 stderr（Child.h 的註解），這是唯一能在測試裡讀到它 log 的辦法。
/// reviewer F1／F2 的回歸測試用。
struct StderrCapture {
    int saved;
    std::filesystem::path path;
    StderrCapture() : saved(::dup(STDERR_FILENO)) {
        path = std::filesystem::temp_directory_path() /
               ("df-analyzer-stderr-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
        int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        REQUIRE(fd >= 0);
        ::dup2(fd, STDERR_FILENO);
        ::close(fd);
    }
    ~StderrCapture() {
        ::dup2(saved, STDERR_FILENO);
        ::close(saved);
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    std::string read() const {
        std::ifstream f(path, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    static inline int counter = 0;
};

/// 輪詢等到 capture 裡出現 needle，逾時回 false。取代固定 sleep_for(800ms)：
/// 在 ctest -j8 的 CPU 競爭下，固定 sleep 可能蓋不過 kDebounce 加編譯時間，
/// 造成程式碼正確、測試卻紅的假陰性（reviewer F1-F2-fixed-sleep-flakiness）。
bool waitForLog(const StderrCapture& capture, const std::string& needle,
                std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (capture.read().find(needle) != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (std::chrono::steady_clock::now() < deadline);
    return capture.read().find(needle) != std::string::npos;
}

} // namespace

TEST_CASE("Analyzer: uriToPath", "[analyzer]") {
    CHECK(uriToPath("file:///a/b.sv") == std::filesystem::path("/a/b.sv"));
    CHECK(uriToPath("file:///a%20b/c%E4%B8%AD.sv") == std::filesystem::path("/a b/c中.sv"));
    CHECK_FALSE(uriToPath("untitled:Untitled-1"));
    CHECK_FALSE(uriToPath("file://host/a.sv"));
    CHECK_FALSE(uriToPath("file:///bad%zz"));
    CHECK_FALSE(uriToPath("file:///trunc%4"));
}

TEST_CASE("Analyzer: readProjectConfig", "[analyzer]") {
    TempDir dir;
    CHECK(std::holds_alternative<std::nullopt_t>(readProjectConfig(dir.path)));

    dir.write(".darkfield.json", R"({"files":["a.sv","/abs/b.sv"],"includeDirs":["inc"],"defines":["X=1"]})");
    auto ok = readProjectConfig(dir.path);
    REQUIRE(std::holds_alternative<CompileInput>(ok));
    const auto& input = std::get<CompileInput>(ok);
    CHECK(input.files == std::vector<std::filesystem::path>{dir.path / "a.sv", "/abs/b.sv"});
    CHECK(input.includeDirs == std::vector<std::filesystem::path>{dir.path / "inc"});
    CHECK(input.defines == std::vector<std::string>{"X=1"});
    CHECK(input.libraryFiles.empty());
    // disabledChecks 沒寫在檔案裡時是空的（設計稿 09 §3.2）。
    CHECK(input.disabledChecks.empty());

    for (std::string bad : {"{not json", "[1]", R"({"files":"a.sv"})", R"({"defines":[1]})"}) {
        INFO(bad);
        dir.write(".darkfield.json", bad);
        CHECK(std::holds_alternative<std::string>(readProjectConfig(dir.path)));
    }
}

TEST_CASE("Analyzer: readProjectConfig 解析 disabledChecks", "[analyzer]") {
    TempDir dir;

    dir.write(".darkfield.json",
             R"({"files":["a.sv"],"disabledChecks":["CFGDB-005","CFGDB-001"]})");
    auto ok = readProjectConfig(dir.path);
    REQUIRE(std::holds_alternative<CompileInput>(ok));
    CHECK(std::get<CompileInput>(ok).disabledChecks ==
         std::vector<std::string>{"CFGDB-005", "CFGDB-001"});

    // 型別不對（不是字串陣列）時忽略這個欄位，其他欄位不受影響——不像其餘欄位
    // 那樣讓整份 .darkfield.json 判成格式錯誤（設計稿 09 §3.2）。
    dir.write(".darkfield.json", R"({"files":["a.sv"],"disabledChecks":"CFGDB-001"})");
    auto ignored = readProjectConfig(dir.path);
    REQUIRE(std::holds_alternative<CompileInput>(ignored));
    const auto& input = std::get<CompileInput>(ignored);
    CHECK(input.disabledChecks.empty());
    CHECK(input.files == std::vector<std::filesystem::path>{dir.path / "a.sv"});

    // 陣列本身是陣列，但元素混雜非字串型別，依規格仍不是「字串陣列」，
    // 整個欄位要被忽略（結果應為空），不是逐元素過濾後部分生效。
    dir.write(".darkfield.json",
             R"({"files":["a.sv"],"disabledChecks":["CFGDB-001",42]})");
    auto mixed = readProjectConfig(dir.path);
    REQUIRE(std::holds_alternative<CompileInput>(mixed));
    CHECK(std::get<CompileInput>(mixed).disabledChecks.empty());
}

TEST_CASE("Analyzer: field 名稱字串裡回 replace，候選來自別的檔案的 set", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    open(a, "file:///ws/b.sv", kGetFile);
    CHECK(a.dirty());
    a.recompile();
    CHECK_FALSE(a.dirty());

    // "vi 之後：`      /* 中文 */ uvm_config_db#(int)::get(this, "", "vi` 的 UTF-16 長度
    std::string line = "      /* 中文 */ uvm_config_db#(int)::get(this, \"\", \"vi";
    uint32_t cursor = 0;
    for (size_t i = 0; i < line.size(); ++i)
        if ((static_cast<unsigned char>(line[i]) & 0xC0) != 0x80)
            ++cursor; // 這一行只有 BMP 字元：每個字元 1 個 code unit
    json r = complete(a, "file:///ws/b.sv", 5, cursor);
    CHECK(r["kind"] == "replace");
    REQUIRE(contains(labels(r), "vif_key"));
    const json& item = r["items"][0];
    CHECK(item.value("label", json()) == "vif_key");
    CHECK(item.at("textEdit").value("newText", json()) == "vif_key");
    // 取代範圍是字串內容：從 " 之後（vi 的開頭）到游標
    CHECK(item.at("textEdit").at("range").value("start", json()) == json{{"line", 5}, {"character", cursor - 2}});
    CHECK(item.at("textEdit").at("range").value("end", json()) == json{{"line", 5}, {"character", cursor}});
}

TEST_CASE("Analyzer: 候選的欄位帶齊，不吃 slang 的 itemDefaults", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    open(a, "file:///ws/b.sv", kGetFile);
    a.recompile();
    json r = complete(a, "file:///ws/b.sv", 5, 200); // character 超過行長：夾到行尾，也就是游標
    REQUIRE(!r["items"].empty());
    const json& item = r["items"][0];
    CHECK(item.value("insertTextFormat", json()) == 1);
    CHECK(item.value("insertTextMode", json()) == 1);
    CHECK(item.value("commitCharacters", json()) == json::array());
    CHECK(item.at("filterText") == item.at("label"));
    CHECK(item.value("sortText", json()) == "000000");
    CHECK(item.contains("detail"));
    // RTLume 靠 data.darkfield 分辨來源，嚴格比對 boolean true。
    CHECK(item.value("data", json()) == json{{"darkfield", true}});
}

TEST_CASE("Analyzer: 型別引數位置回 merge", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    std::string typing = "package pc;\n"
                         "  import uvm_pkg::*;\n"
                         "  class drv_c extends uvm_component;\n"
                         "    function void build();\n"
                         "      uvm_config_db#(my_c\n"
                         "    endfunction\n"
                         "  endclass\n"
                         "endpackage\n";
    open(a, "file:///ws/c.sv", typing);
    a.recompile();
    json r = complete(a, "file:///ws/c.sv", 4, uint32_t(std::string("      uvm_config_db#(my_c").size()));
    CHECK(r["kind"] == "merge");
    auto ls = labels(r);
    CHECK(std::any_of(ls.begin(), ls.end(), [](const std::string& l) {
        return l.find("my_cfg") != std::string::npos;
    }));
    REQUIRE(!r["items"].empty());
    for (const json& it : r["items"])
        CHECK(it.value("data", json()) == json{{"darkfield", true}});
}

TEST_CASE("Analyzer: 多個候選時每一項都帶 data.darkfield（field 與型別引數位置）", "[analyzer]") {
    // 前提：候選 >= 2，否則「每一項」的迴圈是空轉。空 prefix 不過濾候選。
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    std::string field = "package pf;\n"
                        "  import uvm_pkg::*;\n"
                        "  class drv_c extends uvm_component;\n"
                        "    function void build();\n"
                        "      int v;\n"
                        "      uvm_config_db#(int)::get(this, \"\", \"\n"
                        "    endfunction\n"
                        "  endclass\n"
                        "endpackage\n";
    std::string typeArg = "package pt;\n"
                          "  import uvm_pkg::*;\n"
                          "  class drv_c extends uvm_component;\n"
                          "    function void build();\n"
                          "      uvm_config_db#(\n"
                          "    endfunction\n"
                          "  endclass\n"
                          "endpackage\n";
    open(a, "file:///ws/f.sv", field);
    open(a, "file:///ws/t.sv", typeArg);
    a.recompile();
    json fr = complete(a, "file:///ws/f.sv", 5, 200);
    CHECK(fr["kind"] == "replace");
    REQUIRE(fr["items"].size() >= 2);
    for (const json& it : fr["items"])
        CHECK(it.value("data", json()) == json{{"darkfield", true}});
    json tr = complete(a, "file:///ws/t.sv", 4, 200);
    CHECK(tr["kind"] == "merge");
    REQUIRE(tr["items"].size() >= 2);
    for (const json& it : tr["items"])
        CHECK(it.value("data", json()) == json{{"darkfield", true}});
}

TEST_CASE("Analyzer: 不在 config_db 位置、沒開啟的文件、參數不對，回 notMine", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    a.recompile();
    CHECK(complete(a, "file:///ws/a.sv", 0, 3)["kind"] == "notMine");
    CHECK(complete(a, "file:///ws/nope.sv", 0, 0)["kind"] == "notMine");
    for (json params : {json(nullptr), json{{"uri", 3}}, json{{"uri", "file:///ws/a.sv"}},
                        json{{"uri", "file:///ws/a.sv"}, {"position", {{"line", -1}, {"character", 0}}}}}) {
        INFO(params.dump());
        auto out = a.handle(request(4, "df/complete", params));
        REQUIRE(out.size() == 1);
        json r = json::parse(out[0]);
        CHECK(r["id"] == 4);
        CHECK(r["result"]["kind"] == "notMine");
    }
}

TEST_CASE("Analyzer: 還沒編譯過時，field 名稱位置回佔位項目，帶 incomplete", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/b.sv", kGetFile);
    json r = complete(a, "file:///ws/b.sv", 5, 200);
    CHECK(r["kind"] == "replace");
    // 第一次 recompile() 還沒跑過：空清單跟「真的沒有鍵」分不出來，帶 incomplete 讓代理告訴
    // 編輯器之後打字再問一次（P6 e2e）。但 VS Code（completionModel.ts:105）只在
    // items.length > 0 時才看 incomplete，空清單會被忽略——所以要有一個佔位項目頂著。
    CHECK(r["incomplete"] == true);
    REQUIRE(r["items"].size() == 1);
    const json& item = r["items"][0];
    CHECK(item.value("label", json()) == "Darkfield：索引建立中…");
    CHECK(item.value("data", json()) == json{{"darkfield", true}});
    // 已打了 "vi：選到佔位項目時文字原樣不動（newText/filterText 等於已打的那段）。
    CHECK(item.at("textEdit").value("newText", json()) == "vi");
    CHECK(item.value("filterText", json()) == "vi");
    // range 起點是字串開頭（開頭引號之後），終點是游標
    CHECK(item.at("textEdit").at("range").value("start", json()) ==
          json{{"line", 5}, {"character", item.at("textEdit").at("range").at("end").at("character").get<int>() - 2}});
}

TEST_CASE("Analyzer: 還沒編譯過時，field 名稱位置、游標在字串開頭，佔位項目 newText 是空字串",
          "[analyzer]") {
    Analyzer a(uvmOptions());
    std::string typing = "package pd;\n"
                         "  import uvm_pkg::*;\n"
                         "  class drv_c extends uvm_component;\n"
                         "    function void build();\n"
                         "      uvm_config_db#(int)::get(this, \"\", \"\n"
                         "    endfunction\n"
                         "  endclass\n"
                         "endpackage\n";
    open(a, "file:///ws/d.sv", typing);
    uint32_t cursor = uint32_t(std::string("      uvm_config_db#(int)::get(this, \"\", \"").size());
    json r = complete(a, "file:///ws/d.sv", 4, cursor);
    CHECK(r["kind"] == "replace");
    REQUIRE(r["items"].size() == 1);
    const json& item = r["items"][0];
    CHECK(item.at("textEdit").value("newText", json()) == "");
    CHECK(item.value("filterText", json()) == "");
    CHECK(item.at("textEdit").at("range").at("start") == item.at("textEdit").at("range").at("end"));
}

TEST_CASE("Analyzer: 還沒編譯過時，游標在字串中間，佔位項目不動游標右邊的字", "[analyzer]") {
    // 真的候選項取代整段字串（replaceEnd 是字串結尾）；佔位項目的 newText 只有游標左邊那段，
    // 範圍若也到字串結尾，選到它會把游標右邊的 "cd" 刪掉。範圍要停在游標。
    Analyzer a(uvmOptions());
    std::string head = "      uvm_config_db#(int)::get(this, \"\", \"ab";
    std::string typing = "package pe;\n"
                         "  import uvm_pkg::*;\n"
                         "  class drv_c extends uvm_component;\n"
                         "    function void build();\n"
                         "      int v;\n" +
                         head + "cd\", v);\n" +
                         "    endfunction\n"
                         "  endclass\n"
                         "endpackage\n";
    open(a, "file:///ws/e.sv", typing);
    uint32_t cursor = uint32_t(head.size());
    json r = complete(a, "file:///ws/e.sv", 5, cursor);
    CHECK(r["kind"] == "replace");
    REQUIRE(r["items"].size() == 1);
    const json& item = r["items"][0];
    CHECK(item.value("label", json()) == "Darkfield：索引建立中…");
    CHECK(item.at("textEdit").value("newText", json()) == "ab");
    CHECK(item.value("filterText", json()) == "ab");
    CHECK(item.at("textEdit").at("range").value("start", json()) == json{{"line", 5}, {"character", cursor - 2}});
    CHECK(item.at("textEdit").at("range").value("end", json()) == json{{"line", 5}, {"character", cursor}});
}

TEST_CASE("Analyzer: 還沒編譯過時，型別引數位置回 merge，帶 incomplete", "[analyzer]") {
    Analyzer a(uvmOptions());
    std::string typing = "package pc;\n"
                         "  import uvm_pkg::*;\n"
                         "  class drv_c extends uvm_component;\n"
                         "    function void build();\n"
                         "      uvm_config_db#(my_c\n"
                         "    endfunction\n"
                         "  endclass\n"
                         "endpackage\n";
    open(a, "file:///ws/c.sv", typing);
    json r = complete(a, "file:///ws/c.sv", 4, uint32_t(std::string("      uvm_config_db#(my_c").size()));
    CHECK(r["kind"] == "merge");
    CHECK(r.at("items").empty());
    CHECK(r["incomplete"] == true);
}

TEST_CASE("Analyzer: 編譯過之後，即使 0 筆鍵，也不帶 incomplete，也沒有佔位項目", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/b.sv", kGetFile);
    a.recompile();
    json r = complete(a, "file:///ws/b.sv", 5, 200);
    CHECK(r["kind"] == "replace");
    CHECK_FALSE(r.contains("incomplete"));
    CHECK(r.at("items").empty());
}

TEST_CASE("Analyzer: 第一次編譯丟例外之後，也不帶 incomplete，也沒有佔位項目", "[analyzer]") {
    // analyzer_main 的編譯執行緒 catch 住只 log，不會再跑出一個乾淨的第一次；
    // 例外路徑若不算「第一次結束」，補全會永遠停在佔位項目。
    AnalyzerOptions options = uvmOptions();
    options.beforeCompile = [] { throw std::runtime_error("注入的編譯失敗"); };
    Analyzer a(options);
    open(a, "file:///ws/b.sv", kGetFile);
    CHECK_THROWS_AS(a.recompile(), std::runtime_error);
    json r = complete(a, "file:///ws/b.sv", 5, 200);
    CHECK(r["kind"] == "replace");
    CHECK_FALSE(r.contains("incomplete"));
    CHECK(r.at("items").empty());
}

TEST_CASE("Analyzer: 其他訊息", "[analyzer]") {
    Analyzer a(uvmOptions());
    // 不認得的請求：MethodNotFound
    auto out = a.handle(request(5, "df/whatever", json::object()));
    REQUIRE(out.size() == 1);
    CHECK(json::parse(out[0])["error"]["code"] == -32601);
    // 通知、壞 JSON、回應：沒有輸出，不崩潰
    CHECK(a.handle(notification("df/whatever", json::object())).empty());
    CHECK(a.handle("{not json").empty());
    CHECK(a.handle(R"({"jsonrpc":"2.0","id":1,"result":null})").empty());
    CHECK(a.handle(notification("df/didOpen", {{"textDocument", "x"}})).empty());
    CHECK(a.handle(notification("df/didChange", {{"textDocument", {{"uri", "file:///x.sv"}}},
                                                 {"contentChanges", 5}}))
              .empty());
    CHECK(a.handle(notification("df/didSave", json::object())).empty());
    CHECK_FALSE(a.dirty());
    // df/initialize 是請求：回 {}
    out = a.handle(request(6, "df/initialize", {{"rootUri", nullptr}}));
    REQUIRE(out.size() == 1);
    CHECK(json::parse(out[0])["result"] == json::object());
}

TEST_CASE("Analyzer: incremental didChange 反映到下一次編譯", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 1);
    // 把 "vif_key" 改成 "vif_new"：第 6 行（0 起算）
    std::string line6 = "      uvm_config_db#(int)::set(null, \"*\", \"vif_key\", 1);";
    uint32_t col = uint32_t(line6.find("vif_key"));
    CHECK(a.handle(notification(
                       "df/didChange",
                       {{"textDocument", {{"uri", "file:///ws/a.sv"}, {"version", 2}}},
                        {"contentChanges",
                         json::array({{{"range", {{"start", {{"line", 6}, {"character", col + 4}}},
                                                  {"end", {{"line", 6}, {"character", col + 7}}}}},
                                       {"text", "new"}}})}}))
              .empty());
    CHECK(a.dirty());
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 0);
    CHECK(countField(a.indexSnapshot(), "vif_new") == 1);
}

TEST_CASE("Analyzer: didClose 之後，那個文件的 entries 在下一次編譯消失", "[analyzer]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", kSetFile);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 1);
    CHECK(a.handle(notification("df/didClose", {{"textDocument", {{"uri", "file:///ws/a.sv"}}}})).empty());
    CHECK(a.dirty());
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 0);
}

TEST_CASE("Analyzer: didClose 的 params 不是物件時不拋例外（JSON-RPC 通知可省略 params）",
          "[analyzer]") {
    // reviewer F1：params.value("textDocument", json()) 在 params 非物件時會拋 nlohmann
    // type_error 306。df/didClose 分支要比照 stringField()／DocumentMessages.cpp::member()
    // 先檢查 is_object() 再存取欄位。
    Analyzer a(uvmOptions());
    CHECK_NOTHROW(a.handle(std::string(json{{"jsonrpc", "2.0"}, {"method", "df/didClose"}}.dump())));
    CHECK(a.handle(notification("df/didClose", json())).empty());
    CHECK(a.handle(notification("df/didClose", json::array())).empty());
    CHECK(a.handle(notification("df/didClose", "not-an-object")).empty());
    // 上面四條都用 notification()（無 id），若不加 is_object() 守衛，例外會被外層
    // try/catch 吃掉，isRequest 為 false 所以看不出差異——四條全部測不出這個修法。
    // 帶 id 的請求才會在未修版本觸發 catch 區塊誤送出 notMine 回應；修好之後應仍是空。
    CHECK(a.handle(request(1, "df/didClose", json::array())).empty());
}

TEST_CASE("Analyzer: 同檔補回——打到一半吞掉後面的 set 時，沿用上一份", "[analyzer]") {
    // 設計稿 05 §3.3、04 §4：未結尾的 get 會把下一行的 set 吞成自己的引數
    // （BadNodeRecallTests「探針：同一個檔案裡…」實測）。
    auto file = [](const std::string& getLine, bool withSet) {
        return std::string("package pd;\n"
                           "  import uvm_pkg::*;\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n") +
               getLine + "\n" +
               (withSet ? "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 2);\n" : "") +
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));", true));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);

    // 打到一半：set 被吞掉，但文件有語法錯誤 → 補回上一份的
    replaceAll(a, "file:///ws/d.sv", file("      uvm_config_db#(int)::get(this, \"\", \"", true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);

    // 語法正確、真的刪掉 set → 不補回
    replaceAll(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));", false), 3);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 0);
}

TEST_CASE("Analyzer: 同檔補回——前一棵樹打到一半，不影響後一棵樹真的刪掉的 set", "[analyzer]") {
    // 第五輪冷讀 A46：hasError 若跨樹洩漏，語法正確的 b.sv 會被誤補回。
    // 沒有設定檔時根檔案依路徑排序，a.sv 在 b.sv 前面；兩棵樹各自獨立解析。
    auto good = [](bool withSet) {
        return std::string("package pb;\n  import uvm_pkg::*;\n  class cb extends uvm_component;\n"
                           "    function void build();\n") +
               (withSet ? "      uvm_config_db#(int)::set(null, \"*\", \"in_b\", 1);\n" : "") +
               "    endfunction\n  endclass\nendpackage\n";
    };
    auto broken = [](bool half) {
        return std::string("package pa;\n  import uvm_pkg::*;\n  class ca extends uvm_component;\n"
                           "    function void build();\n      int v;\n") +
               (half ? "      uvm_config_db#(int)::get(this, \"\", \"\n"
                     : "      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));\n") +
               "    endfunction\n  endclass\nendpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", broken(false));
    open(a, "file:///ws/b.sv", good(true));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_b") == 1);

    // a.sv 打到一半，b.sv 真的刪掉 set
    replaceAll(a, "file:///ws/a.sv", broken(true), 2);
    replaceAll(a, "file:///ws/b.sv", good(false), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "in_b") == 0);
}

TEST_CASE("Analyzer: 同檔補回——另一個檔案有同一個鍵時，打到一半的檔案被吞掉的 set 仍補得回來", "[analyzer]") {
    // dev/mutate-proxy.py 的 X1：補回段算「這一輪還在的份數」時只能算同一個檔案的 entries。
    // 若把別的檔案的同鍵 entry 也算進去，a.sv 被吞掉的那一筆會被當成「還在」而不補回，兩筆剩一筆。
    // 鍵是 (op, fieldName, resolvedTypeName)，兩個檔案的 set 三項都相同。
    auto other = std::string("package pb;\n  import uvm_pkg::*;\n  class cb extends uvm_component;\n"
                             "    function void build();\n"
                             "      uvm_config_db#(int)::set(null, \"*\", \"same_key\", 1);\n"
                             "    endfunction\n  endclass\nendpackage\n");
    auto typing = [](bool half) {
        return std::string("package pa;\n  import uvm_pkg::*;\n  class ca extends uvm_component;\n"
                           "    function void build();\n      int v;\n") +
               (half ? "      uvm_config_db#(int)::get(this, \"\", \"\n"
                     : "      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));\n") +
               "      uvm_config_db#(int)::set(null, \"*\", \"same_key\", 2);\n"
               "    endfunction\n  endclass\nendpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", typing(false));
    open(a, "file:///ws/b.sv", other);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "same_key") == 2);

    // a.sv 打到一半，它的 set 被吞掉；b.sv 沒動，它的同鍵 set 還在這一輪的 index 裡。
    replaceAll(a, "file:///ws/a.sv", typing(true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "same_key") == 2);
}

TEST_CASE("Analyzer: 同檔補回——兩個檔案同時打到一半、同一個鍵時，各自計數，不拿前一個檔案多出來的份數抵後一個檔案",
          "[analyzer]") {
    // dev/mutate-proxy.py 的 V7：補回段「這一輪還在的份數」要每個 broken 檔案各自從零算。
    // 若跨檔共用計數，a.sv 這一輪多出來的那一份會留在計數裡，b.sv 被吞掉的那一筆被當成「還在」而不補回。
    // broken 是 std::set<std::string>，依路徑排序，a.sv 先處理。鍵是 (op, fieldName, resolvedTypeName)。
    const std::string set = "      uvm_config_db#(int)::set(null, \"*\", \"same_key\", 1);\n";
    auto file = [&](const std::string& pkg, int setsBefore, bool half, bool setAfter) {
        std::string text = "package " + pkg + ";\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                           "    function void build();\n      int v;\n";
        for (int i = 0; i < setsBefore; ++i)
            text += set;
        text += half ? "      uvm_config_db#(int)::get(this, \"\", \"\n"
                     : "      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));\n";
        if (setAfter)
            text += set;
        return text + "    endfunction\n  endclass\nendpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", file("pa", 1, false, false));
    open(a, "file:///ws/b.sv", file("pb", 0, false, true));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "same_key") == 2);

    // 兩個檔案都打到一半。a.sv 在斷點前多了一筆（兩筆都還在這一輪的 index）；b.sv 的那一筆在斷點後，被吞掉。
    // a.sv：這一輪 2 筆、上一輪 1 筆，不補。b.sv：這一輪 0 筆、上一輪 1 筆，補回 1 筆。共 3 筆。
    replaceAll(a, "file:///ws/a.sv", file("pa", 2, true, false), 2);
    replaceAll(a, "file:///ws/b.sv", file("pb", 0, true, true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "same_key") == 3);
}

TEST_CASE("Analyzer: 同檔補回——只有 warning、沒有語法錯誤時，真的刪掉的 set 不補回", "[analyzer]") {
    // 第五輪冷讀 A22：broken 判斷只認 isError()。重複定義巨集是預處理 warning（RedefiningMacro），
    // 若 warning 也算錯誤，語法正確的文件會被當成打到一半而補回。
    auto file = [](bool withSet) {
        return std::string("`define X 1\n`define X 2\n"
                           "package pw;\n  import uvm_pkg::*;\n  class cw extends uvm_component;\n"
                           "    function void build();\n") +
               (withSet ? "      uvm_config_db#(int)::set(null, \"*\", \"in_w\", 1);\n" : "") +
               "    endfunction\n  endclass\nendpackage\n";
    };
    // 前置：獨立 parse 同樣的文字，證明 tree 的 diagnostics 有 RedefiningMacro warning 而沒有 error。
    {
        auto tree = slang::syntax::SyntaxTree::fromText(file(false));
        REQUIRE(tree);
        bool hasRedefinition = false;
        for (const slang::Diagnostic& d : tree->diagnostics()) {
            REQUIRE_FALSE(d.isError());
            if (d.code == slang::diag::RedefiningMacro)
                hasRedefinition = true;
        }
        REQUIRE(hasRedefinition);
    }
    Analyzer a(uvmOptions());
    open(a, "file:///ws/w.sv", file(true));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_w") == 1);

    replaceAll(a, "file:///ws/w.sv", file(false), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "in_w") == 0);
}

TEST_CASE("Analyzer: .darkfield.json——只編列出的檔案，已開啟的用編輯器裡的內容", "[analyzer]") {
    TempDir dir;
    std::string uvm = DARKFIELD_UVM_SRC_DIR;
    dir.write(".darkfield.json", json{{"files", json::array({"top.sv", "other.sv"})},
                                      {"libraryFiles", json::array({uvm + "/uvm_pkg.sv"})},
                                      {"includeDirs", json::array({uvm})}}
                                     .dump());
    auto setFile = [](const std::string& pkg, const std::string& key) {
        return "package " + pkg + ";\n  import uvm_pkg::*;\n  class c;\n    function void f();\n"
               "      uvm_config_db#(int)::set(null, \"*\", \"" + key + "\", 1);\n"
               "    endfunction\n  endclass\nendpackage\n";
    };
    dir.write("top.sv", setFile("pt", "disk_key"));
    dir.write("other.sv", setFile("po", "other_key"));
    dir.write("unlisted.sv", setFile("pu", "unlisted_key"));

    Analyzer a(AnalyzerOptions{}); // 沒有 uvmSourceDir：設定檔自己列 UVM
    auto out = a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
    REQUIRE(out.size() == 1);
    CHECK(a.configError().empty());
    open(a, dir.uri("top.sv"), setFile("pt", "mem_key")); // 還沒存檔的修改
    open(a, "file:///elsewhere/x.sv", setFile("px", "not_in_config"));
    a.recompile();
    auto index = a.indexSnapshot();
    CHECK(countField(index, "mem_key") == 1);
    CHECK(countField(index, "disk_key") == 0);
    CHECK(countField(index, "other_key") == 1);     // 列了、沒開：讀磁碟
    CHECK(countField(index, "unlisted_key") == 0);  // 沒列：不編
    CHECK(countField(index, "not_in_config") == 0); // 開了但沒列：不編
}

// ---- 開啟的檔案被 include（backlog「只被 include 的開啟檔案」「已被別的根檔案 include 過」）----

namespace {

std::string projectConfig(const json& files, const json& libraryFiles = json::array()) {
    std::string uvm = DARKFIELD_UVM_SRC_DIR;
    json lib = libraryFiles;
    lib.push_back(uvm + "/uvm_pkg.sv");
    return json{{"files", files}, {"libraryFiles", lib}, {"includeDirs", json::array({uvm})}}.dump();
}

void initialize(Analyzer& a, const TempDir& dir) {
    auto out = a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
    REQUIRE(out.size() == 1);
    REQUIRE(a.configError().empty());
}

// 被 include 進 package 的 class 檔：沒有 package、沒有 import，靠 includer 提供。
std::string includedClass(const std::string& key) {
    return "class inc_c;\n  function void f();\n"
           "    uvm_config_db#(int)::set(null, \"*\", \"" + key + "\", 1);\n"
           "  endfunction\nendclass\n";
}

// 自成一個 package 的檔案：被 include 也能當根檔案。
std::string selfContained(const std::string& pkg, const std::string& key) {
    return "package " + pkg + ";\n  import uvm_pkg::*;\n  class c;\n    function void f();\n"
           "      uvm_config_db#(int)::set(null, \"*\", \"" + key + "\", 1);\n"
           "    endfunction\n  endclass\nendpackage\n";
}

const ConfigDbKeyEntry* findField(const ConfigDbKeyIndex& index, const std::string& field) {
    for (const ConfigDbKeyEntry& e : index.entries)
        if (e.fieldName == field)
            return &e;
    return nullptr;
}

} // namespace

TEST_CASE("Analyzer: .darkfield.json——只被 include 的開啟檔案，用編輯器裡的內容", "[analyzer][include]") {
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pk;\n  import uvm_pkg::*;\n`include \"cls.sv\"\nendpackage\n");
    dir.write("cls.sv", includedClass("disk_key"));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("cls.sv"), includedClass("mem_key")); // 還沒存檔的修改
    a.recompile();
    auto index = a.indexSnapshot();
    CHECK(countField(index, "mem_key") == 1);
    CHECK(countField(index, "disk_key") == 0);
}

TEST_CASE("Analyzer: .darkfield.json——只被 include 的開啟檔案，函式庫／使用者來源由 includer 決定",
          "[analyzer][include]") {
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"user_pkg.sv"}), json::array({"lib_pkg.sv"})));
    dir.write("user_pkg.sv", "package pu;\n  import uvm_pkg::*;\n`include \"user_cls.sv\"\nendpackage\n");
    dir.write("lib_pkg.sv", "package pl;\n  import uvm_pkg::*;\n`include \"lib_cls.sv\"\nendpackage\n");
    dir.write("user_cls.sv", includedClass("user_disk"));
    dir.write("lib_cls.sv", includedClass("lib_disk"));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("user_cls.sv"), includedClass("user_mem"));
    open(a, dir.uri("lib_cls.sv"), includedClass("lib_mem"));
    a.recompile();
    auto index = a.indexSnapshot();
    const ConfigDbKeyEntry* user = findField(index, "user_mem");
    const ConfigDbKeyEntry* lib = findField(index, "lib_mem");
    REQUIRE(user != nullptr);
    REQUIRE(lib != nullptr);
    CHECK(user->origin == SourceOrigin::User);
    CHECK(lib->origin == SourceOrigin::Library);
}

TEST_CASE("Analyzer: .darkfield.json——開啟的根檔案已被排在前面的根檔案 include 過，仍然編得起來",
          "[analyzer][include]") {
    // 順序要對：includer（a_pkg.sv）排在被 include 的 b.sv 前面。反過來這條測試會空轉通過。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"a_pkg.sv", "b.sv"})));
    dir.write("a_pkg.sv", "`include \"b.sv\"\n" + selfContained("pa", "a_key"));
    dir.write("b.sv", selfContained("pb", "disk_key"));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("b.sv"), selfContained("pb", "mem_key"));
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    CHECK(countField(index, "a_key") == 1);
    CHECK(countField(index, "mem_key") == 2); // include 一份、當根檔案一份
    CHECK(countField(index, "disk_key") == 0);
}

TEST_CASE("Analyzer: 沒有設定檔——開啟的檔案被路徑排在前面的開啟檔案 include，仍然編得起來",
          "[analyzer][include]") {
    // 沒有設定檔時開啟的檔案依完整路徑排序當根檔案：a_pkg.sv 在 b.sv 前面。
    // b.sv 磁碟上也要有：沒有的話修之前 include 讀不到、不進快取，不會重現。
    TempDir dir;
    dir.write("b.sv", selfContained("pb", "disk_key"));
    std::string aText = "`include \"b.sv\"\n" + selfContained("pa", "a_key");
    dir.write("a_pkg.sv", aText);

    Analyzer a(uvmOptions());
    open(a, dir.uri("a_pkg.sv"), aText);
    open(a, dir.uri("b.sv"), selfContained("pb", "mem_key"));
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    CHECK(countField(index, "a_key") == 1);
    CHECK(countField(index, "mem_key") == 2); // include 一份、當根檔案一份
    CHECK(countField(index, "disk_key") == 0);
}

namespace {

// 在 c_use.sv（開啟、未存檔的片段）的 get 位置補全，回傳 mem_key 那個候選的 detail。
// 候選 JSON 不帶 occurrences，「（另有 N 處）」就是它在 detail 上的可見形式。
std::string memKeyDetail(Analyzer& a, const TempDir& dir) {
    json r = complete(a, dir.uri("c_use.sv"), 5, 200);
    REQUIRE(r["kind"] == "replace");
    std::string detail;
    int found = 0;
    for (const json& it : r["items"]) {
        if (it.value("label", json()) == "mem_key") {
            detail = it.at("detail").get<std::string>();
            ++found;
        }
    }
    REQUIRE(found == 1);
    return detail;
}

} // namespace

const std::string kGetSite = "package pf;\n"
                             "  import uvm_pkg::*;\n"
                             "  class drv_c extends uvm_component;\n"
                             "    function void build();\n"
                             "      int v;\n"
                             "      uvm_config_db#(int)::get(this, \"\", \"\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "endpackage\n";

TEST_CASE("Analyzer: .darkfield.json——include 又當根檔案的呼叫，補全只算一處",
          "[analyzer][include]") {
    TempDir dir;
    dir.write(".darkfield.json",
              projectConfig(json::array({"a_pkg.sv", "b.sv", "c_use.sv"})));
    dir.write("a_pkg.sv", "`include \"b.sv\"\n" + selfContained("pa", "a_key"));
    dir.write("b.sv", selfContained("pb", "disk_key"));
    dir.write("c_use.sv", kGetSite);

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("b.sv"), selfContained("pb", "mem_key"));
    open(a, dir.uri("c_use.sv"), kGetSite);
    CHECK_NOTHROW(a.recompile());
    // 前提：索引本身不去重，兩筆 entry 同 realPath 同 offset。
    auto index = a.indexSnapshot();
    REQUIRE(countField(index, "mem_key") == 2);
    std::vector<const ConfigDbKeyEntry*> memEntries;
    for (const ConfigDbKeyEntry& e : index.entries)
        if (e.fieldName == "mem_key")
            memEntries.push_back(&e);
    CHECK(memEntries[0]->realPath == memEntries[1]->realPath);
    CHECK(memEntries[0]->offset == memEntries[1]->offset);
    CHECK(memKeyDetail(a, dir).find("另有") == std::string::npos);
}

TEST_CASE("Analyzer: 沒有設定檔——include 又當根檔案的呼叫，補全只算一處", "[analyzer][include]") {
    TempDir dir;
    dir.write("b.sv", selfContained("pb", "disk_key"));
    std::string aText = "`include \"b.sv\"\n" + selfContained("pa", "a_key");
    dir.write("a_pkg.sv", aText);
    dir.write("c_use.sv", kGetSite);

    Analyzer a(uvmOptions());
    open(a, dir.uri("a_pkg.sv"), aText);
    open(a, dir.uri("b.sv"), selfContained("pb", "mem_key"));
    open(a, dir.uri("c_use.sv"), kGetSite);
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE(countField(index, "mem_key") == 2);
    std::vector<const ConfigDbKeyEntry*> memEntries;
    for (const ConfigDbKeyEntry& e : index.entries)
        if (e.fieldName == "mem_key")
            memEntries.push_back(&e);
    CHECK(memEntries[0]->realPath == memEntries[1]->realPath);
    CHECK(memEntries[0]->offset == memEntries[1]->offset);
    CHECK(memKeyDetail(a, dir).find("另有") == std::string::npos);
}

TEST_CASE("Analyzer: .darkfield.json——同時列在 files 與 libraryFiles 的檔案，開啟與否結果一致",
          "[analyzer][include]") {
    // 沒開啟時每次 addFile 各讀一次，files 那份是使用者來源、libraryFiles 那份是函式庫來源。
    // 開啟時要一樣，而不是第二次 assignText 丟例外。
    auto origins = [](bool openIt) {
        TempDir dir;
        dir.write(".darkfield.json", projectConfig(json::array({"both.sv"}), json::array({"both.sv"})));
        dir.write("both.sv", selfContained("pboth", openIt ? "disk_key" : "the_key"));
        Analyzer a(AnalyzerOptions{});
        initialize(a, dir);
        if (openIt)
            open(a, dir.uri("both.sv"), selfContained("pboth", "the_key"));
        a.recompile();
        std::vector<SourceOrigin> out;
        for (const ConfigDbKeyEntry& e : a.indexSnapshot().entries)
            if (e.fieldName == "the_key")
                out.push_back(e.origin);
        std::sort(out.begin(), out.end());
        return out;
    };
    std::vector<SourceOrigin> closed = origins(false);
    // 絕對值也要釘住：只比 opened == closed，兩邊同樣錯（例如 readSource 丟掉 library）就看不出來。
    CHECK(closed == std::vector<SourceOrigin>{SourceOrigin::User, SourceOrigin::Library});
    std::vector<SourceOrigin> opened;
    CHECK_NOTHROW(opened = origins(true));
    CHECK(opened == closed);
}

TEST_CASE("Analyzer: .darkfield.json——只列在 libraryFiles 的開啟檔案，仍是函式庫來源", "[analyzer][include]") {
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array(), json::array({"lib_only.sv"})));
    dir.write("lib_only.sv", selfContained("plo", "disk_key"));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("lib_only.sv"), selfContained("plo", "mem_key"));
    a.recompile();
    auto index = a.indexSnapshot();
    CHECK(countField(index, "disk_key") == 0);
    const ConfigDbKeyEntry* e = findField(index, "mem_key");
    REQUIRE(e != nullptr);
    CHECK(e->origin == SourceOrigin::Library);
}

TEST_CASE("Analyzer: 同檔補回——只開啟被 include 的檔案、它打到一半，沒開啟的 includer 的 entries 補得回來",
          "[analyzer][include]") {
    // 冷讀第一輪 F1：只被 include 的開啟檔案現在會進編譯，打到一半時會吞掉 includer 後面的 set。
    // includer 沒開啟：根檔案要靠「樹裡有開啟的檔案」才進 broken（第六輪冷讀 #1 的規則：
    // 樹裡有錯誤、樹裡有開啟的檔案，根檔案和所有開啟的檔案進 broken，不看錯誤落在哪）。
    // 三種打到一半：未結尾的字串、少了 `);`（這兩種的錯誤都落在 inc.svh，第二輪冷讀 #1）；
    // 未結尾的巨集引數（吞掉 includer 其餘部分當引數，錯誤只落在 includer 的檔尾，第三輪冷讀 #1）。
    std::string halfTyped = GENERATE(std::string("      uvm_config_db#(int)::get(this, \"\", \"\n"),
                                     std::string("      uvm_config_db#(int)::get(this, \"\", \"x\", v\n"),
                                     std::string("      `W(1\n"));
    CAPTURE(halfTyped);
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"inc.svh\"\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"after_include\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    dir.write("inc.svh", "      int ok;\n");
    // 開啟的文字多一個 set：前置檢查證明 include 真的解析到、而且用的是編輯器裡的文字（磁碟上沒有）。
    const std::string openText = "      int ok;\n      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n";

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, openText);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_inc") == 1);
    REQUIRE(countField(a.indexSnapshot(), "after_include") == 1);

    replaceAll(a, uri, halfTyped, 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "after_include") == 1);
}

TEST_CASE("Analyzer: 同檔補回——開啟的檔案在第二層 include，打到一半時根檔案的 entries 補得回來",
          "[analyzer][include]") {
    // 第四輪冷讀 #5：openFilesInTree 靠 getIncludeDirectives() 涵蓋巢狀 include（讀 slang 原始碼的結論），這條釘住它。
    // 未結尾的巨集引數：錯誤只落在根檔案的檔尾，開啟的 inc.svh 自己沒有錯誤。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"mid.svh\"\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"after_include\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    dir.write("mid.svh", "`include \"inc.svh\"\n");
    dir.write("inc.svh", "      int ok;\n");
    // 開啟的文字多一個 set：前置檢查證明 include 真的解析到、而且用的是編輯器裡的文字（磁碟上沒有）。
    const std::string openText = "      int ok;\n      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n";

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, openText);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_inc") == 1);
    REQUIRE(countField(a.indexSnapshot(), "after_include") == 1);

    replaceAll(a, uri, "      `W(1\n", 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "after_include") == 1);
}

TEST_CASE("Analyzer: 沒有設定檔——開著 uvm_pkg.sv 時只編一份，UVM 內部仍是函式庫來源", "[analyzer][include]") {
    // 冷讀第一輪 F3：開啟的檔案與 uvmSourceDir 的根檔案是同一個，原本編兩份、其中一份算使用者來源。
    std::filesystem::path uvmPkg = std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / "uvm_pkg.sv";
    std::ifstream f(uvmPkg);
    std::stringstream ss;
    ss << f.rdbuf();
    REQUIRE_FALSE(ss.str().empty());
    Analyzer a(uvmOptions());
    open(a, "file://" + uvmPkg.string(), ss.str());
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE_FALSE(index.entries.empty());
    for (const ConfigDbKeyEntry& e : index.entries)
        CHECK(e.origin == SourceOrigin::Library);

    // 只編一份：和沒開啟時的份數相同（只檢查來源抓不到「函式庫來源編兩份」，第二輪冷讀 #9）。
    Analyzer baseline(uvmOptions());
    baseline.recompile();
    CHECK(index.entries.size() == baseline.indexSnapshot().entries.size());
}

namespace {
std::string readUvmFile(const std::filesystem::path& rel) {
    std::ifstream f(std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / rel);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
} // namespace

TEST_CASE("Analyzer: 沒有設定檔——開著 uvm_component.svh（磁碟原文）不產生使用者來源", "[analyzer][include]") {
    // 正向測試：修之前也是綠的（.svh 單獨當根檔案解析不到 uvm_config_db），不是核心防線；
    // 核心防線是下面開 uvm.sv 與 uvmSourceDir 底下不存在的檔案那幾條（第 1 輪冷讀 F2）。
    // backlog「開著 uvmSourceDir 底下的檔案時編兩份」（2026-10-06 include-open-files 第二輪冷讀 #5）。
    std::filesystem::path svh = std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / "base" / "uvm_component.svh";
    std::string text = readUvmFile("base/uvm_component.svh");
    REQUIRE_FALSE(text.empty());
    Analyzer a(uvmOptions());
    open(a, "file://" + svh.string(), text);
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE_FALSE(index.entries.empty());
    for (const ConfigDbKeyEntry& e : index.entries)
        CHECK(e.origin == SourceOrigin::Library);
    Analyzer baseline(uvmOptions());
    baseline.recompile();
    CHECK(index.entries.size() == baseline.indexSnapshot().entries.size());
}

TEST_CASE("Analyzer: 沒有設定檔——開著非根的 uvmSourceDir 底下檔案，include 讀到編輯器文字", "[analyzer][include]") {
    // 守的是 include 拿到 buffer 文字（+1 筆、來源是函式庫），不守「只編一份」（第 1 輪冷讀 F2）。
    std::filesystem::path svh = std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / "base" / "uvm_component.svh";
    std::string text = readUvmFile("base/uvm_component.svh");
    const std::string anchor = "  wrapper = new;\n";
    auto pos = text.find(anchor);
    REQUIRE(pos != std::string::npos);
    REQUIRE(text.find(anchor, pos + 1) == std::string::npos);
    text.insert(pos, "  uvm_config_db#(int)::set(null, \"*\", \"df_probe_key_from_buffer\", 1);\n");
    Analyzer a(uvmOptions());
    open(a, "file://" + svh.string(), text);
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE(countField(index, "df_probe_key_from_buffer") == 1);
    for (const ConfigDbKeyEntry& e : index.entries)
        CHECK(e.origin == SourceOrigin::Library);
    Analyzer baseline(uvmOptions());
    baseline.recompile();
    CHECK(index.entries.size() == baseline.indexSnapshot().entries.size() + 1);
}

TEST_CASE("Analyzer: 沒有設定檔——開著 uvmSourceDir 底下的 uvm.sv（它 include uvm_pkg.sv）不編兩份", "[analyzer][include]") {
    std::filesystem::path top = std::filesystem::path(DARKFIELD_UVM_SRC_DIR) / "uvm.sv";
    std::string text = readUvmFile("uvm.sv");
    REQUIRE_FALSE(text.empty());
    Analyzer a(uvmOptions());
    open(a, "file://" + top.string(), text);
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE_FALSE(index.entries.empty());
    for (const ConfigDbKeyEntry& e : index.entries)
        CHECK(e.origin == SourceOrigin::Library);
    Analyzer baseline(uvmOptions());
    baseline.recompile();
    REQUIRE_FALSE(baseline.indexSnapshot().entries.empty());
    CHECK(index.entries.size() == baseline.indexSnapshot().entries.size());
}

namespace {
std::string dfProbeUserPkg() {
    return "package df_probe_pkg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
           "    function void f();\n"
           "      uvm_config_db#(int)::set(null, \"*\", \"df_probe_user_key\", 1);\n"
           "    endfunction\n  endclass\nendpackage\n";
}
} // namespace

TEST_CASE("Analyzer: 沒有設定檔——uvmSourceDir 底下不存在的檔案不當根檔案（沒被 include 到的不編）", "[analyzer][include]") {
    // 第 1 輪冷讀 F1：已接受取捨的釘子，修之前它是 User 根檔案（count 為 1）。檔案不必存在於磁碟。
    Analyzer a(uvmOptions());
    open(a, "file://" + std::string(DARKFIELD_UVM_SRC_DIR) + "/df_probe_user.sv", dfProbeUserPkg());
    CHECK_NOTHROW(a.recompile());
    CHECK(countField(a.indexSnapshot(), "df_probe_user_key") == 0);
}

TEST_CASE("Analyzer: 沒有設定檔——路徑前綴要帶分隔符（uvmSourceDir 同名前綴的兄弟目錄仍是根檔案）", "[analyzer][include]") {
    Analyzer a(uvmOptions());
    open(a, "file://" + std::string(DARKFIELD_UVM_SRC_DIR) + "2/df_probe_user.sv", dfProbeUserPkg());
    CHECK_NOTHROW(a.recompile());
    auto index = a.indexSnapshot();
    REQUIRE(countField(index, "df_probe_user_key") == 1);
    for (const ConfigDbKeyEntry& e : index.entries)
        if (e.fieldName == "df_probe_user_key")
            CHECK(e.origin == SourceOrigin::User);
}

TEST_CASE("Analyzer: 沒有設定檔——uvmSourceDir 是 symlink 路徑，仍認得底下的開啟檔案（normalName）", "[analyzer][include]") {
    // 開啟檔案的名稱經 weakly_canonical 解開 symlink，uvmDir 不經同一個正規化就永遠對不上
    // （第 1 輪冷讀 F1(3)；含 .. 的路徑 lexically_relative 會剛好抵銷，抓不到，所以改用 symlink）。
    TempDir dir;
    std::filesystem::path link = dir.path / "uvmlink";
    std::filesystem::create_directory_symlink(std::filesystem::path(DARKFIELD_UVM_SRC_DIR), link);
    AnalyzerOptions opts = uvmOptions();
    opts.uvmSourceDir = link;
    Analyzer a(opts);
    open(a, "file://" + std::string(DARKFIELD_UVM_SRC_DIR) + "/df_probe_user.sv", dfProbeUserPkg());
    CHECK_NOTHROW(a.recompile());
    CHECK(countField(a.indexSnapshot(), "df_probe_user_key") == 0);
}

TEST_CASE("Analyzer: 同檔補回——樹裡沒有開啟的檔案、磁碟上的 include 檔壞了，不補回", "[analyzer][include]") {
    // 樹裡沒有開啟的檔案，根檔案就不進 broken（有錯誤也一樣）。沒人在打字時，磁碟上的內容就是真的。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"inc.svh\"\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"after_include\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    // 兩種壞法，各自檢查被吞的那一筆：
    // - inc.svh 只剩打壞的 get：吞掉 pkg.sv 的 after_include（樹裡沒有開啟的檔案，根檔案不能進 broken）。
    // - 打壞的 get 後面還有 inc.svh 自己的 set：parser 在那筆的 `;` 恢復，被吞的是 in_inc
    //   （錯誤所在的檔案沒開啟，不能進 broken，第三輪冷讀 #9；新規則下同樣因為樹裡沒有開啟的檔案）。
    auto [brokenInc, swallowed] = GENERATE(table<std::string, std::string>({
        {"      uvm_config_db#(int)::get(this, \"\", \"\n", "after_include"},
        {"      uvm_config_db#(int)::get(this, \"\", \"\n"
         "      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n",
         "in_inc"},
    }));
    CAPTURE(swallowed);
    dir.write("inc.svh", "      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n");

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), swallowed) == 1);

    dir.write("inc.svh", brokenInc);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), swallowed) == 0);
}

TEST_CASE("Analyzer: 同檔補回——只開啟被 include 的檔案、它打到一半，它自己被吞掉的 entries 補得回來",
          "[analyzer][include]") {
    // 第三輪冷讀 #3：樹裡開啟的 include 檔自己也進 broken（新規則：根檔案加樹裡所有開啟的檔案）。
    // F1 那條的 inc.svh 沒有自己的 entry，守不住這一層。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    auto inc = [](bool broken) {
        return std::string(broken ? "      uvm_config_db#(int)::get(this, \"\", \"\n" : "") +
               "      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n";
    };
    dir.write("inc.svh", inc(false));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, inc(false));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_inc") == 1);

    replaceAll(a, uri, inc(true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "in_inc") == 1);
}

TEST_CASE("Analyzer: 同檔補回——開啟的 include 檔打出未結尾的巨集引數，錯誤只落在 includer，它自己的 entries 也補得回來",
          "[analyzer][include]") {
    // 第六輪冷讀 #1：未結尾的巨集引數把 inc.svh 其餘部分連同 includer 吞成引數，錯誤只落在 includer 的檔尾，
    // inc.svh 自己沒有錯誤。正在打字的是 inc.svh，它被吞掉的 in_inc 也要補回。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string setLine = "      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n";
    dir.write("inc.svh", "      int ok;\n");

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, setLine);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_inc") == 1);

    replaceAll(a, uri, "      `W(1\n" + setLine, 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "in_inc") == 1);
}

TEST_CASE("Analyzer: T-first：第一輪就有未知巨集（讀不到的 include 原本定義的巨集，沒吃引數），放行，真的刪掉的 set 不補回",
          "[analyzer][include]") {
    // 這條原本釘住方案 a 的保守面（2026-10-15 冷讀 F1）：讀不到的 header 若原本定義了巨集，之後每個使用處都報
    // UnknownDirective（Preprocessor_macros.cpp），它不在白名單，整棵樹照方案 a 進 broken、真的刪掉的 set 仍被補回。
    // 2a 收窄白名單後翻轉：`MACRO_FROM_MISSING 沒吃引數 → 放行，診斷照常重算、不補回
    // （docs/log/2026-10-20.md 第 5 節 T-first：第一輪就有未知巨集，放行且不補回）。
    // 對照「同檔補回——樹裡的 error 只有 CouldNotOpenIncludeFile 時…」：同一個編輯，結果同樣是不補回。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"missing.svh\"\n"
                        "      `MACRO_FROM_MISSING\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string keep = "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 1);\n";
    const std::string gone = "      uvm_config_db#(int)::set(null, \"*\", \"deleted_now\", 1);\n";
    dir.write("inc.svh", keep + gone);

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, keep + gone);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "deleted_now") == 1);
    // 前置檢查：樹裡有 CouldNotOpenIncludeFile，也有 UnknownDirective（沒吃引數，收窄後放行），沒有別的 error。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        size_t errors = 0;
        size_t missing = 0;
        size_t unknown = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError())
                continue;
            ++errors;
            if (d.code == slang::diag::CouldNotOpenIncludeFile)
                ++missing;
            if (d.code == slang::diag::UnknownDirective)
                ++unknown;
        }
        REQUIRE(errors == 2);
        REQUIRE(missing == 1);
        REQUIRE(unknown == 1);
    }

    replaceAll(a, uri, keep, 2); // inc.svh 語法正確，真的刪掉 deleted_now
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);
    CHECK(countField(a.indexSnapshot(), "deleted_now") == 0); // 放行：不補回
}

TEST_CASE("Analyzer: 白名單前提——CouldNotOpenIncludeFile 不吞 token，拿掉那行 include 的 token 序列完全相同",
          "[analyzer][include]") {
    // 方案 c（docs/log/2026-10-15.md）的前提：樹裡的 error 全是 CouldNotOpenIncludeFile 時，
    // 這一輪的 entries 與診斷就是看得到的內容的真實結果，不必補回也不必凍結。
    // slang 讀不到檔案時只 addDiag、不 pushSource（Preprocessor.cpp handleIncludeDirective），
    // 這條實測：每個位置，有那行 include 與拿掉那行的 token 序列（含 missing token）相同，
    // （skipped token 是 trivia，setIncludeTrivia(false) 下不印；有 skipped token 一定伴隨 error，由 error 數守住。）
    // 前者恰好一筆 error 且是 CouldNotOpenIncludeFile，後者沒有 error。
    // slang 升級改了這個行為時，這條會紅，白名單就要重新檢討。
    const std::string inc = "`include \"missing.svh\"";
    const std::string sys = "`include <missing.svh>";
    struct Case {
        std::string withInclude;
        std::string without;
    };
    auto body = [](const std::string& at1, const std::string& at2, const std::string& at3,
                   const std::string& at4) {
        return at1 + "\npackage pg;\n  import uvm_pkg::*;\n" + at2 +
               "\n  class c extends uvm_component;\n" + at3 +
               "\n    int a;\n    function void f();\n      int x;\n" + at4 +
               "\n      x = 1;\n    endfunction\n  endclass\nendpackage\nmodule m; endmodule\n";
    };
    const std::vector<Case> cases = {
        {body(inc, "", "", ""), body("", "", "", "")},   // 編譯單元層級
        {body("", inc, "", ""), body("", "", "", "")},   // package 裡
        {body("", "", inc, ""), body("", "", "", "")},   // class 本體裡
        {body("", "", "", inc), body("", "", "", "")},   // 函式本體、敘述之間
        {body("", "", "", inc + " x = 2;"), body("", "", "", " x = 2;")}, // 同一行後面還有 token
        {body("", "", sys, ""), body("", "", "", "")},   // 系統形式 <...>
    };
    auto tokens = [](const slang::syntax::SyntaxTree& tree) {
        return slang::syntax::SyntaxPrinter()
            .setIncludeTrivia(false)
            .setIncludeMissing(true)
            .print(tree)
            .str();
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        INFO("case " << i);
        auto with = slang::syntax::SyntaxTree::fromText(cases[i].withInclude);
        auto without = slang::syntax::SyntaxTree::fromText(cases[i].without);
        int errors = 0;
        int missing = 0;
        for (const slang::Diagnostic& d : with->diagnostics()) {
            if (!d.isError())
                continue;
            ++errors;
            if (d.code == slang::diag::CouldNotOpenIncludeFile)
                ++missing;
        }
        CHECK(errors == 1);
        CHECK(missing == 1);
        int withoutErrors = 0;
        for (const slang::Diagnostic& d : without->diagnostics())
            withoutErrors += d.isError() ? 1 : 0;
        CHECK(withoutErrors == 0);
        CHECK(tokens(*with) == tokens(*without));
    }
}

TEST_CASE("Analyzer: slang 行為紀錄——UnknownDirective 在巨集本體或 include 檔結尾時，會吞掉使用處後面的 (…)",
          "[analyzer][include]") {
    // 草案二 T-edge（docs/log/2026-10-20.md 第 5 節；結果與決定見 docs/log/2026-10-23.md）。
    // 未知巨集後面緊接 `(` 時，slang 把整段 `(…)` 當成引數吃掉（Preprocessor_macros.cpp
    // handleTopLevelMacro 的 peek(OpenParenthesis)）。未知巨集是巨集本體或 include 檔的最後一個 token 時，
    // peek 越過邊界，吃掉使用處或 includer 的 `(…)`。那是使用者看不到的吞噬，而且錯誤集合看不出來
    // （只有一筆 UnknownDirective），所以白名單不能只看 error 種類，要收窄成「沒吃引數，或 ( 與 ) 都和未知巨集
    // 同 buffer 且未知巨集不是展開位置」（探針見下一條 TEST_CASE）。
    // 這條記錄 slang 目前的行為，做法比照 T-wl：slang 升級改了這個行為時它會紅，提醒重新檢討收窄條件。
    // 判準：token 序列等於 removeAll 型（`(x)` 也拿掉），不等於 keepArgs 型（只拿掉未知巨集、`(x)` 保留）。
    // `foo (x);` 與 `foo ;` 都是合法的敘述，被吞時錯誤數不變，由 token 序列判。
    auto tokens = [](const slang::syntax::SyntaxTree& tree) {
        return slang::syntax::SyntaxPrinter()
            .setIncludeTrivia(false)
            .setIncludeMissing(true)
            .print(tree)
            .str();
    };
    struct Errors {
        int total = 0;
        int unknown = 0;
    };
    auto errorsOf = [](slang::syntax::SyntaxTree& tree) {
        Errors e;
        for (const slang::Diagnostic& d : tree.diagnostics()) {
            if (!d.isError())
                continue;
            ++e.total;
            if (d.code == slang::diag::UnknownDirective)
                ++e.unknown;
        }
        return e;
    };

    SECTION("變體 1：物件式包裝巨集的本體以未知巨集結尾") {
        auto src = [](const std::string& body, const std::string& use) {
            return "`define W " + body + "\nmodule m;\n  initial begin\n    `W " + use +
                   ";\n  end\nendmodule\n";
        };
        auto subject = slang::syntax::SyntaxTree::fromText(src("foo `UNKNOWN_M", "(x)"));
        auto keepArgs = slang::syntax::SyntaxTree::fromText(src("foo", "(x)"));
        auto removeAll = slang::syntax::SyntaxTree::fromText(src("foo", ""));
        Errors s = errorsOf(*subject);
        CHECK(s.total == 1);
        CHECK(s.unknown == 1);
        CHECK(errorsOf(*keepArgs).total == 0);
        CHECK(tokens(*subject) == tokens(*removeAll));
        CHECK(tokens(*subject) != tokens(*keepArgs));
    }

    SECTION("變體 2：include 檔以未知巨集結尾") {
        // 三份各用獨立 TempDir：預設 SourceManager 以路徑永久快取，同目錄改寫同名檔會讀到舊內容。
        auto tree = [](const TempDir& dir, const std::string& inc, const std::string& use) {
            dir.write("inc.svh", inc + "\n");
            dir.write("top.sv", "module m;\n  initial begin\n`include \"inc.svh\"\n    " + use +
                                    ";\n  end\nendmodule\n");
            auto t = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
            REQUIRE(t);
            return t.value();
        };
        TempDir subjectDir;
        TempDir keepArgsDir;
        TempDir removeAllDir;
        auto subject = tree(subjectDir, "    foo `UNKNOWN_M", "(x)");
        auto keepArgs = tree(keepArgsDir, "    foo", "(x)");
        auto removeAll = tree(removeAllDir, "    foo", "");
        Errors s = errorsOf(*subject);
        CHECK(s.total == 1);
        CHECK(s.unknown == 1);
        CHECK(errorsOf(*keepArgs).total == 0);
        CHECK(tokens(*subject) == tokens(*removeAll));
        CHECK(tokens(*subject) != tokens(*keepArgs));
    }
}

TEST_CASE("Analyzer: T-wl：slang 行為紀錄——未知巨集後接平衡 (…) 時引數被吞、等於整個巨集呼叫不存在；未結尾與運算式位置另有白名單外 error",
          "[analyzer][include]") {
    // 草案二 T-wl（依據 docs/log/2026-10-18.md 第 1 節探針表、docs/log/2026-10-20.md 第 5 節 T-wl）。
    // 每個 SECTION 對應探針表一列。比照「白名單前提——CouldNotOpenIncludeFile 不吞 token…」的做法。
    // slang 升級改了這個行為時它會紅，提醒重新檢討「白名單收窄」。
    // keepArgs：只拿掉未知巨集、保留引數；removeAll：連引數一起拿掉。
    auto tokens = [](const slang::syntax::SyntaxTree& tree) {
        return slang::syntax::SyntaxPrinter()
            .setIncludeTrivia(false)
            .setIncludeMissing(true)
            .print(tree)
            .str();
    };
    struct Errors {
        int total = 0;
        int unknown = 0;
        int other = 0; // 非 UnknownDirective 的 error 筆數
        std::vector<slang::DiagCode> codes;
    };
    auto errorsOf = [](slang::syntax::SyntaxTree& tree) {
        Errors e;
        for (const slang::Diagnostic& d : tree.diagnostics()) {
            if (!d.isError())
                continue;
            ++e.total;
            e.codes.push_back(d.code);
            if (d.code == slang::diag::UnknownDirective)
                ++e.unknown;
            else
                ++e.other;
        }
        return e;
    };
    // keepArgs 要能是合法程式，所以巨集接在 function 名稱之後，引數就是參數列。
    auto classBody = [](const std::string& use) {
        return "class c;\n  int a;\n  extern function void f" + use + ";\n  int b;\nendclass\n";
    };
    auto classMember = [](const std::string& use) {
        return "class c;\n  int a;\n  " + use + "\n  int b;\nendclass\n";
    };
    auto stmt = [](const std::string& use) {
        return "module m;\n  initial begin\n    int a;\n    " + use + "\n  end\nendmodule\n";
    };
    auto expr = [](const std::string& use) {
        return "module m;\n  int y = " + use + ";\nendmodule\n";
    };
    auto unit = [](const std::string& use) { return "int a;\nmodule m" + use + ";\nendmodule\n"; };

    // 平衡引數：只有 UnknownDirective（expectedUnknown 筆），token 序列等於 removeAll、不等於 keepArgs。
    auto balanced = [&](const std::string& subjectText, const std::string& keepText,
                        const std::string& removeText, int expectedUnknown,
                        bool keepArgsValid = true, bool distinctFromKeep = true) {
        auto subject = slang::syntax::SyntaxTree::fromText(subjectText);
        auto keepArgs = slang::syntax::SyntaxTree::fromText(keepText);
        auto removeAll = slang::syntax::SyntaxTree::fromText(removeText);
        Errors s = errorsOf(*subject);
        CHECK(s.total == expectedUnknown);
        CHECK(s.unknown == expectedUnknown);
        if (keepArgsValid)
            CHECK(errorsOf(*keepArgs).total == 0);
        CHECK(tokens(*subject) == tokens(*removeAll));
        if (distinctFromKeep)
            CHECK(tokens(*subject) != tokens(*keepArgs));
    };
    // 另有白名單外 error：UnknownDirective 在內，且含指定的碼。
    auto hasCode = [](const Errors& e, slang::DiagCode code) { return std::find(e.codes.begin(), e.codes.end(), code) != e.codes.end(); };

    SECTION("class 本體：`UNK 單獨（兩條都等於，沒吞）") {
        // 探針表第 1 列
        auto subject = slang::syntax::SyntaxTree::fromText(classBody("`UNKNOWN_M"));
        auto keepArgs = slang::syntax::SyntaxTree::fromText(classBody(""));
        auto removeAll = slang::syntax::SyntaxTree::fromText(classBody(""));
        Errors s = errorsOf(*subject);
        CHECK(s.total == 1);
        CHECK(s.unknown == 1);
        CHECK(errorsOf(*keepArgs).total == 0);
        CHECK(tokens(*subject) == tokens(*keepArgs));
        CHECK(tokens(*subject) == tokens(*removeAll));
    }

    SECTION("class 本體：`UNK(x)") {
        // 探針表第 2 列
        balanced(classBody("`UNKNOWN_M(int x)"), classBody("(int x)"), classBody(""), 1);
    }

    SECTION("class 本體：`UNK (x)") {
        // 探針表第 2 列
        balanced(classBody("`UNKNOWN_M (int x)"), classBody("(int x)"), classBody(""), 1);
    }

    SECTION("class 本體：`UNK 換行 (x)") {
        // 探針表第 2 列
        balanced(classBody("`UNKNOWN_M\n  (int x)"), classBody("\n  (int x)"), classBody(""), 1);
    }

    SECTION("class 本體：`UNK(x 未結尾") {
        // 探針表第 3 列：另有 ExpectedToken ×2
        auto subject = slang::syntax::SyntaxTree::fromText(classBody("`UNKNOWN_M(int x"));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedToken));
        CHECK(s.other == 2);
        CHECK(std::count(s.codes.begin(), s.codes.end(), slang::diag::ExpectedToken) == 2);
    }

    SECTION("敘述：`UNK(\"id\", $sformatf(...), LOW)") {
        // 探針表第 4 列
        const std::string args = "(\"id\", $sformatf(\"%0d\", b), LOW)";
        balanced(stmt("foo `UNKNOWN_M" + args + ";"), stmt("foo " + args + ";"), stmt("foo ;"), 1);
    }

    SECTION("敘述：`UNK(req, { a == 1; })") {
        // 探針表第 5 列
        const std::string args = "(req, { a == 1; })";
        balanced(stmt("foo `UNKNOWN_M" + args + ";"), stmt("foo " + args + ";"), stmt("foo ;"), 1,
                 false); // keepArgs 的 (req, { a == 1; }) 在任何位置都不是合法程式
    }

    SECTION("敘述：`UNK 換行 (a) = 1;") {
        // 探針表第 6 列：另有 ExpectedStatement。表上寫「都不等」，實測等於 removeAll（2026-10-27）：
        // 換行後的 (a) 仍被吞，和表下方結論「換行也被吞」一致；兩邊剩下的 = 1 都成了 skipped token（trivia，不印）。
        // 這列另有白名單外 error，本來就判 broken，token 比較只是記錄 slang 行為。
        auto subject = slang::syntax::SyntaxTree::fromText(stmt("`UNKNOWN_M\n    (a) = 1;"));
        auto keepArgs = slang::syntax::SyntaxTree::fromText(stmt("\n    (a) = 1;"));
        auto removeAll = slang::syntax::SyntaxTree::fromText(stmt("\n    = 1;"));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedStatement));
        CHECK(tokens(*subject) != tokens(*keepArgs));
        CHECK(tokens(*subject) == tokens(*removeAll));
    }

    SECTION("運算式：int y = `UNK(1);") {
        // 探針表第 7 列：另有 ExpectedExpression，且等於 removeAll
        auto subject = slang::syntax::SyntaxTree::fromText(expr("`UNKNOWN_M(1)"));
        auto removeAll = slang::syntax::SyntaxTree::fromText(expr(""));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedExpression));
        CHECK(tokens(*subject) == tokens(*removeAll));
    }

    SECTION("運算式：換行版") {
        // 探針表第 7 列
        auto subject = slang::syntax::SyntaxTree::fromText(expr("`UNKNOWN_M\n  (1)"));
        auto removeAll = slang::syntax::SyntaxTree::fromText(expr(""));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedExpression));
        CHECK(tokens(*subject) == tokens(*removeAll));
    }

    SECTION("運算式：不帶括號版") {
        // 探針表第 7 列
        auto subject = slang::syntax::SyntaxTree::fromText(expr("`UNKNOWN_M"));
        auto removeAll = slang::syntax::SyntaxTree::fromText(expr(""));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedExpression));
        CHECK(tokens(*subject) == tokens(*removeAll));
    }

    SECTION("編譯單元：`UNK(x)") {
        // 探針表第 8 列
        balanced(unit("`UNKNOWN_M(input int x)"), unit("(input int x)"), unit(""), 1);
    }

    SECTION("class 本體：`includ \"x.svh\"") {
        // 探針表第 9 列：另有 ExpectedMember，不比 token
        auto subject = slang::syntax::SyntaxTree::fromText(classMember("`includ \"x.svh\""));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedMember));
    }

    SECTION("class 本體：`ifde X … `endif") {
        // 探針表第 10 列：另有 ExpectedMember、UnexpectedConditionalDirective，不比 token
        auto subject = slang::syntax::SyntaxTree::fromText(classMember("`ifde X\n  int z;\n`endif"));
        Errors s = errorsOf(*subject);
        CHECK(s.unknown >= 1);
        CHECK(hasCode(s, slang::diag::ExpectedMember));
        CHECK(hasCode(s, slang::diag::UnexpectedConditionalDirective));
    }

    SECTION("class 本體：`uvm_object_utils_begin(c) `uvm_field_int(…) `uvm_object_utils_end") {
        // 探針表第 11 列：UnknownDirective ×3，等於 removeAll
        balanced(classMember("`uvm_object_utils_begin(c)\n  `uvm_field_int(a, UVM_ALL_ON)\n  `uvm_object_utils_end"),
                 classMember("(c)\n  (a, UVM_ALL_ON)\n  "), classMember(""), 3,
                 false, false); // keepArgs 的 (c) 在 class 本體不是合法程式，被當 skipped token（trivia），與 removeAll 同序列
    }
}

TEST_CASE("Analyzer: 探針——吃了引數的未知巨集，樹裡拿得到 directive 是否展開位置與 ( 的 buffer",
          "[analyzer][include]") {
    // 草案二收窄條件（docs/log/2026-10-20.md 第 3 節「白名單收窄」、docs/log/2026-10-23.md 第 6–8 節）的前提探針：
    // (1) 未知巨集 token 來自巨集本體或巨集引數時，SourceManager::isMacroLoc 為真（引數時 isMacroArgLoc 也為真）；
    // (2) 吃掉的引數掛在 MacroUsageSyntax::args，openParen、closeParen 的 buffer 拿得到。
    // 收窄條件用到 macroLoc、hasArgs、sameBuffer、closeSameBuffer（closeSameBuffer 是冷讀第九輪 #3 加的）。
    // macroArgLoc 條件沒用到，只給實作順序第 2 步分「本體類」「引數類」用。
    struct Usage {
        int count = 0;
        bool macroLoc = false;
        bool macroArgLoc = false;
        bool hasArgs = false;
        bool sameBuffer = false;
        bool closeSameBuffer = false;
        // 冷讀第十六輪 #2：找到的 MacroUsage 若在 SkippedTokens 裡，記那個 trivia 有幾個 token、
        // 它掛在第幾個（從 0 起）。不在 SkippedTokens 裡時兩個都是 -1。
        int skippedCount = -1;
        int skippedIndex = -1;
    };
    struct Finder : slang::syntax::SyntaxVisitor<Finder> {
        const slang::SourceManager* sm = nullptr;
        Usage usage;
        int curSkippedCount = -1;
        int curSkippedIndex = -1;
        void visitToken(slang::parsing::Token token) {
            for (const slang::parsing::Trivia& t : token.trivia()) {
                // 冷讀第十四輪 F1：被 parser 跳過的 token 收在 SkippedTokens trivia，掛在它們上面的
                // MacroUsage 要下探才走得到（docs/log/2026-10-23.md 第 17 節，2026-10-25 使用者決定下探）。
                if (t.kind == slang::parsing::TriviaKind::SkippedTokens) {
                    auto skippedTokens = t.getSkippedTokens();
                    int savedCount = curSkippedCount;
                    int savedIndex = curSkippedIndex;
                    curSkippedCount = int(skippedTokens.size());
                    for (size_t i = 0; i < skippedTokens.size(); ++i) {
                        curSkippedIndex = int(i);
                        visitToken(skippedTokens[i]);
                    }
                    curSkippedCount = savedCount;
                    curSkippedIndex = savedIndex;
                    continue;
                }
                if (t.kind != slang::parsing::TriviaKind::Directive)
                    continue;
                auto* node = t.syntax();
                if (node->kind != slang::syntax::SyntaxKind::MacroUsage)
                    continue;
                auto& mu = node->as<slang::syntax::MacroUsageSyntax>();
                if (mu.directive.valueText() != "`UNKNOWN_M")
                    continue;
                ++usage.count;
                usage.skippedCount = curSkippedCount;
                usage.skippedIndex = curSkippedIndex;
                auto buffer = mu.directive.location().buffer();
                usage.macroLoc = sm->isMacroLoc(mu.directive.location());
                usage.macroArgLoc = sm->isMacroArgLoc(mu.directive.location());
                usage.hasArgs = mu.args != nullptr;
                if (mu.args) {
                    usage.sameBuffer = mu.args->openParen.location().buffer() == buffer;
                    usage.closeSameBuffer = mu.args->closeParen.location().buffer() == buffer;
                }
            }
        }
    };
    auto probe = [](const slang::syntax::SyntaxTree& tree) {
        Finder f;
        f.sm = &tree.sourceManager();
        tree.root().visit(f);
        return f.usage;
    };

    SECTION("變體 1：巨集本體以未知巨集結尾、( 在使用處") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define W foo `UNKNOWN_M\nmodule m;\n  initial begin\n    `W (x);\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK_FALSE(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("變體 2：include 檔以未知巨集結尾、( 在 includer") {
        TempDir dir;
        dir.write("inc.svh", "    foo `UNKNOWN_M\n");
        dir.write("top.sv", "module m;\n  initial begin\n`include \"inc.svh\"\n    (x);\n  end\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK_FALSE(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("對照：一般寫法，未知巨集與 ( 同檔、非展開") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "module m;\n  initial begin\n    `UNKNOWN_M(\"ID\", \"msg\", UVM_LOW)\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("可讀包裝巨集本體裡帶引數的未知巨集：引數也在本體裡，仍是展開位置") {
        // 收窄條件的代價（docs/log/2026-10-20.md 第 4 節「本體類」）：例如本體寫 `uvm_error(...)` 而 UVM 看不到。
        // `(` 沒有越過邊界，但未知巨集是展開位置，收窄條件會把它判成吞噬型。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define D(msg) `UNKNOWN_M(\"ID\", msg)\nmodule m;\n  initial begin\n    `D(\"hi\");\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("已知巨集的實際引數裡帶引數的未知巨集：( 在使用處，仍是展開位置") {
        // 收窄條件的代價（docs/log/2026-10-20.md 第 4 節「引數類」）：例如 `uvm_info("T", `STR(x), UVM_LOW)，
        // 外層看得到、內層看不到。引數 token 代入時各自有 isMacroArg 的展開 entry（Preprocessor_macros.cpp:604）。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define W(a) a\nmodule m;\n  initial begin\n    `W(`UNKNOWN_M(\"ID\", \"msg\"));\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("反例：本體以「未知巨集 (」結尾，( 同 buffer 但 ) 與引數在使用處") {
        // 冷讀 F1（docs/log/2026-10-23.md 第 8 節）：只看「( 同 buffer」會放行這個吞噬。
        // 現在「) 同 buffer」與「不是展開位置」都擋得下它（docs/log/2026-10-20.md 第 3 節）。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define OPEN `UNKNOWN_M(\nmodule m;\n  initial begin\n    `OPEN \"ID\", \"msg\");\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("實際引數裡的未知巨集，引數裡又有已知巨集：) 不同 buffer") {
        // 冷讀第九輪 #1（docs/log/2026-10-23.md 第 9 節）：同一次展開的 token 不一定共用 buffer。
        // adjustLoc（Preprocessor_macros.cpp:697-709）在 token 的原始 buffer 切換時另開 entry，
        // `ONE 展開出的 x 讓後面的 ) 落在新的 entry。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define ONE x\n`define W(a) a\nmodule m;\n  initial begin\n    `W(`UNKNOWN_M(`ONE));\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("反例：include 檔以「未知巨集 (a,」結尾，) 與後半引數在 includer") {
        // 冷讀第九輪 #3：( 同 buffer、不是展開位置，兩個條件都放行，但 includer 的 `b)` 被吃。
        TempDir dir;
        dir.write("inc.svh", "    foo `UNKNOWN_M(a,\n");
        dir.write("top.sv", "module m;\n  initial begin\n`include \"inc.svh\"\n    b);\n  end\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("一般寫法、引數裡有已知巨集：) 仍同 buffer") {
        // 冷讀第九輪 #3 的代價面：若把「) 也同 buffer」加進條件，這種寫法不能被誤擋。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define ONE x\nmodule m;\n  initial begin\n    `UNKNOWN_M(\"ID\", `ONE);\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("沒有引數：未知巨集後面直接接 ;") {
        // 冷讀第九輪 #4：前面的 SECTION 都有引數，這裡補 args == nullptr。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "module m;\n  initial begin\n    `UNKNOWN_M;\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK_FALSE(u.hasArgs);
    }

    SECTION("沒有引數：巨集本體只有未知巨集，使用處接 ;") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define N `UNKNOWN_M\nmodule m;\n  initial begin\n    `N;\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK_FALSE(u.hasArgs);
    }

    SECTION("空的 ()：args 不是 nullptr") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "module m;\n  initial begin\n    `UNKNOWN_M();\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    // 冷讀第九輪 #5：未知巨集與 ( 之間夾了 directive 時，peek(OpenParenthesis) 看到的是 directive
    // 不是 (（docs/log/2026-10-20.md 第 4 節「未知巨集與 ( 之間夾著空的 include…」那條的讀碼推論），所以不吃引數。
    SECTION("中間夾展開成空的巨集：不吃引數") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define EMPTY\nmodule m;\n  initial begin\n    `UNKNOWN_M `EMPTY (x);\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.hasArgs);
    }

    SECTION("中間夾條件編譯：不吃引數") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "module m;\n  initial begin\n    `UNKNOWN_M\n`ifdef X\n`endif\n    (x);\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.hasArgs);
    }

    SECTION("中間夾空的 include：不吃引數") {
        TempDir dir;
        dir.write("empty.svh", "");
        dir.write("top.sv",
                  "module m;\n  initial begin\n    `UNKNOWN_M\n`include \"empty.svh\"\n    (x);\n  end\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK_FALSE(u.hasArgs);
    }

    // 「( 與 ) 都同 buffer」裡 openParen 那半讀碼推論多餘（docs/log/2026-10-20.md 第 3 節）的前提：
    // ( 不能由夾在中間的巨集或 include 提供。
    SECTION("中間夾展開成 ( 的巨集：不吃引數") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define LP (\nmodule m;\n  initial begin\n    `UNKNOWN_M `LP x);\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK_FALSE(u.hasArgs);
    }

    SECTION("中間夾內容是 ( 的 include：不吃引數") {
        TempDir dir;
        dir.write("lp.svh", "(\n");
        dir.write("top.sv",
                  "module m;\n  initial begin\n    `UNKNOWN_M\n`include \"lp.svh\"\n    x);\n  end\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK_FALSE(u.hasArgs);
    }

    // 冷讀第十一輪 F1、F2（docs/log/2026-10-23.md 第 13 節）：實作順序第 2 步分格時，
    // 這兩種寫法的旗標分不分得開誤擋與真吞噬。
    SECTION("誤擋：本體是「未知巨集 引數」，( 與 ) 都由使用者在使用處給") {
        // 只吃使用者自己放在 `CALL(...)` 裡的 ("ID", "msg")，不越過使用者的邊界。
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define CALL(args) `UNKNOWN_M args\nmodule m;\n  initial begin\n    `CALL((\"ID\", \"msg\"));\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK_FALSE(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK_FALSE(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    SECTION("真吞噬：OPEN 放在已知巨集的實際引數裡，吃掉使用處多的那個 )") {
        auto tree = slang::syntax::SyntaxTree::fromText(
            "`define OPEN `UNKNOWN_M(\n`define W(a, b) a b\nmodule m;\n  initial begin\n    `W(`OPEN \"ID\", \"msg\") );\n  end\nendmodule\n");
        Usage u = probe(*tree);
        CHECK(u.count == 1);
        CHECK(u.macroLoc);
        CHECK(u.macroArgLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK_FALSE(u.closeSameBuffer);
    }

    // 冷讀第十二輪 #1（docs/log/2026-10-23.md 第 15 節）：檔尾的未知巨集掛在 EndOfFile 的 trivia。
    // 只有 fromText 走 Parser::parseGuess（SyntaxTree.cpp:83）。開頭是成員時 parseGuess 只解析一個成員就回傳
    // （Parser.cpp:25-31），解析完已到檔尾（isDone）就以它當 root，EOF 不在樹裡；還有別的成員才退回 guess 為假重來。
    // 單一語句、單一運算式同理（本 TEST_CASE 最後兩個 SECTION）。Analyzer 用 fromBuffer（guess 為假），root 一律是
    // CompilationUnit。
    SECTION("檔尾、單一成員、fromFile：EOF 的 trivia 走得到") {
        TempDir dir;
        dir.write("top.sv", "module m;\nendmodule\n`UNKNOWN_M(1)\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(tree.value()->root().kind == slang::syntax::SyntaxKind::CompilationUnit);
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK_FALSE(u.macroLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("檔尾、單一成員、fromText：root 是 module，EOF 的 trivia 走不到") {
        auto tree = slang::syntax::SyntaxTree::fromText("module m;\nendmodule\n`UNKNOWN_M(1)\n");
        CHECK(tree->root().kind == slang::syntax::SyntaxKind::ModuleDeclaration);
        Usage u = probe(*tree);
        CHECK(u.count == 0);
    }

    // 冷讀第十四輪 F1（docs/log/2026-10-23.md 第 17 節）：out-of-block 方法前的 qualifier 只報 warning
    // （QualifiersOnOutOfBlock）就被 skipToken 收進 SkippedTokens trivia（Parser_members.cpp:430-441），
    // 樹裡沒有別的 error。走樹不下探 SkippedTokens 時找到 0 筆，下探後找到 1 筆。
    // 斷言唯一的 error 是 UnknownDirective（F1 (e)）。
    auto errorCount = [](slang::syntax::SyntaxTree& tree) {
        int n = 0;
        for (auto& d : tree.diagnostics())
            if (d.isError())
                ++n;
        return n;
    };
    auto hasDiag = [](slang::syntax::SyntaxTree& tree, slang::DiagCode code) {
        for (auto& d : tree.diagnostics())
            if (d.code == code)
                return true;
        return false;
    };
    auto onlyUnknownDirective = [&](slang::syntax::SyntaxTree& tree) {
        return errorCount(tree) == 1 && hasDiag(tree, slang::diag::UnknownDirective);
    };
    SECTION("被跳過的 qualifier 只有 warning：MacroUsage 在 SkippedTokens 裡，下探才走得到") {
        TempDir dir;
        dir.write("top.sv", "`UNKNOWN_M(1)\nprotected function void f();\nendfunction\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        // 冷讀第十五輪 F3 (b)：確認 protected 真的走了 qualifier 跳過的路徑。
        CHECK(hasDiag(*tree.value(), slang::diag::QualifiersOnOutOfBlock));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == 1);
        CHECK(u.skippedIndex == 0);
        CHECK_FALSE(u.macroLoc);
        CHECK(u.hasArgs);
        CHECK(u.sameBuffer);
        CHECK(u.closeSameBuffer);
    }

    SECTION("對照：同上拿掉 qualifier，MacroUsage 不在 SkippedTokens 裡") {
        TempDir dir;
        dir.write("top.sv", "`UNKNOWN_M(1)\nfunction void f();\nendfunction\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        CHECK_FALSE(hasDiag(*tree.value(), slang::diag::QualifiersOnOutOfBlock));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == -1);
        CHECK(u.skippedIndex == -1);
    }

    // 冷讀第十五輪 F2：兩個 qualifier 都被跳過，MacroUsage 掛在第二個被跳過的 token（protected）上。
    // 守「下探走過每一個被跳過的 token」，不只第一個。
    SECTION("被跳過兩個 qualifier：MacroUsage 在第二個被跳過的 token 上") {
        TempDir dir;
        dir.write("top.sv", "local `UNKNOWN_M(1) protected function void f();\nendfunction\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        CHECK(hasDiag(*tree.value(), slang::diag::QualifiersOnOutOfBlock));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == 2);
        CHECK(u.skippedIndex == 1);
    }

    // 冷讀第十六輪 #1：上一個 SECTION 的鏡像，MacroUsage 掛在第一個被跳過的 token（local）上。
    // 兩個合起來守「不只最後一個」也守「不只第一個」。
    SECTION("被跳過兩個 qualifier：MacroUsage 在第一個被跳過的 token 上") {
        TempDir dir;
        dir.write("top.sv", "`UNKNOWN_M(1) local protected function void f();\nendfunction\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        CHECK(hasDiag(*tree.value(), slang::diag::QualifiersOnOutOfBlock));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == 2);
        CHECK(u.skippedIndex == 0);
    }

    // 冷讀第十七輪 #1：同一個 token 上 SkippedTokens 在前、MacroUsage 在後。守「下探完要還原、
    // 繼續處理同一個 token 其餘的 trivia」。
    SECTION("被跳過的 qualifier 後面，同一個 token 上還有 MacroUsage：不在 SkippedTokens 裡") {
        TempDir dir;
        dir.write("top.sv", "local `UNKNOWN_M(1) function void f();\nendfunction\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        CHECK(hasDiag(*tree.value(), slang::diag::QualifiersOnOutOfBlock));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == -1);
        CHECK(u.skippedIndex == -1);
    }

    // 冷讀第十三輪 #2 的例子：多出來的 ) 被當成 parse error 跳過，未知巨集掛在它上面。下探後走得到。
    SECTION("被跳過的 ) 有別的 error：MacroUsage 在 SkippedTokens 裡，下探才走得到") {
        TempDir dir;
        dir.write("top.sv", "module m;\n`UNKNOWN_M(1) )\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(hasDiag(*tree.value(), slang::diag::UnknownDirective));
        CHECK(errorCount(*tree.value()) >= 2);
        // 冷讀第十六輪 #3：留著反向斷言，守 onlyUnknownDirective 的 errorCount == 1 那半。
        CHECK_FALSE(onlyUnknownDirective(*tree.value()));
        Usage u = probe(*tree.value());
        CHECK(u.count == 1);
        CHECK(u.skippedCount == 1);
        CHECK(u.skippedIndex == 0);
        CHECK(u.hasArgs);
    }

    // 冷讀第十四輪 F3：fromText 在單一運算式、單一語句時 root 不是 CompilationUnit，EOF 不在樹裡
    // （Parser.cpp:33-60 的 parseGuess、SyntaxTree.cpp:166-169）。
    SECTION("檔尾、單一運算式、fromText：root 是運算式，找到 0 筆") {
        auto tree = slang::syntax::SyntaxTree::fromText("1 + 2\n`UNKNOWN_M(1)\n");
        // 冷讀第十五輪 F3 (a)：確認未知巨集真的被處理（拿掉它這個 SECTION 就不再有意義）。
        CHECK(onlyUnknownDirective(*tree));
        CHECK(tree->root().kind != slang::syntax::SyntaxKind::CompilationUnit);
        Usage u = probe(*tree);
        CHECK(u.count == 0);
    }

    SECTION("檔尾、單一語句、fromText：root 是語句，找到 0 筆") {
        auto tree = slang::syntax::SyntaxTree::fromText("begin end\n`UNKNOWN_M(1)\n");
        CHECK(onlyUnknownDirective(*tree));
        CHECK(tree->root().kind == slang::syntax::SyntaxKind::SequentialBlockStatement);
        Usage u = probe(*tree);
        CHECK(u.count == 0);
    }

    // 冷讀第十五輪 F1（讀碼推論，這兩個 SECTION 是實測紀錄）：其他預處理指令取運算元時，前面的未知巨集
    // 掛在運算元 token 的 trivia 上，那個 token 住在指令自己的 Directive trivia 節點裡（例如
    // Preprocessor.cpp:1052、1096-1120 的 timescale、:1188 的 undef）。Finder 不進入非 MacroUsage 的
    // Directive 節點，所以找到 0 筆，樹裡又沒有別的 error。下探 SkippedTokens 也補不到這一類。
    SECTION("已知缺口：`timescale 的運算元前面的未知巨集，找到 0 筆") {
        TempDir dir;
        dir.write("top.sv", "`timescale `UNKNOWN_M 1ns / 1ps\nmodule m;\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        Usage u = probe(*tree.value());
        CHECK(u.count == 0);
    }

    SECTION("已知缺口：`undef 的運算元前面的未知巨集，找到 0 筆") {
        TempDir dir;
        dir.write("top.sv", "`undef `UNKNOWN_M FOO\nmodule m;\nendmodule\n");
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string());
        REQUIRE(tree);
        CHECK(onlyUnknownDirective(*tree.value()));
        Usage u = probe(*tree.value());
        CHECK(u.count == 0);
    }
}

TEST_CASE("Analyzer: 同檔補回——樹裡的 error 只有 CouldNotOpenIncludeFile 時，真的刪掉的 set 不補回",
          "[analyzer][include]") {
    // 方案 c（docs/log/2026-10-15.md）。原本是第七輪冷讀 F1 的「已接受的取捨」（方案 a：真的刪掉的 set 永遠被補回）。
    // pkg.sv 在磁碟上 include 一個不存在的檔案（永久的 CouldNotOpenIncludeFile 錯誤），樹裡就一直有這一筆 error。
    // 它不吞 token（見測試「白名單前提——…」），樹裡的 error 全在白名單內，所以這棵樹不進 broken：
    // 使用者正在編輯、語法正確的 inc.svh 刪掉的 set 就是真的刪了，不補回。這條只斷言 entries。
    // 診斷那半由測試「LSP 診斷——樹裡的 error 只有根檔案的 CouldNotOpenIncludeFile 時，開啟的 include 檔照常重算診斷」釘住（不是這一條）。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"missing.svh\"\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string keep = "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 1);\n";
    const std::string gone = "      uvm_config_db#(int)::set(null, \"*\", \"deleted_now\", 1);\n";
    dir.write("inc.svh", keep + gone);
    // 編輯器文字多一筆磁碟上沒有的 set：若 Analyzer 改讀磁碟，editor_only 不會出現，前置 REQUIRE 就會紅。
    const std::string editorOnly = "      uvm_config_db#(int)::set(null, \"*\", \"editor_only\", 1);\n";

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, keep + gone + editorOnly);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "editor_only") == 1);
    REQUIRE(countField(a.indexSnapshot(), "deleted_now") == 1);
    // 前置檢查：樹裡確實有 CouldNotOpenIncludeFile 錯誤（沒有它，這條就不是在測這個取捨）。
    // 獨立 parse 磁碟上的 pkg.sv：和 Analyzer 看到的是同一份根檔案內容。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        size_t errors = 0;
        size_t missing = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError())
                continue;
            ++errors;
            if (d.code == slang::diag::CouldNotOpenIncludeFile)
                ++missing;
        }
        // 恰好一筆 error 且是 CouldNotOpenIncludeFile：否則樹裡有白名單外的 error，會退回方案 a，這條就不成立。
        REQUIRE(errors == 1);
        REQUIRE(missing == 1);
    }

    replaceAll(a, uri, keep + editorOnly, 2); // inc.svh 語法正確，真的刪掉 deleted_now
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);
    CHECK(countField(a.indexSnapshot(), "editor_only") == 1);
    CHECK(countField(a.indexSnapshot(), "deleted_now") == 0); // 不補回：真的刪掉了
}

TEST_CASE("Analyzer: LSP 診斷——樹裡的 error 只有根檔案的 CouldNotOpenIncludeFile 時，開啟的 include 檔照常重算診斷",
          "[analyzer][include]") {
    // 方案 c（docs/log/2026-10-15.md）。第十一輪冷讀 F2 原本把這條當「已接受的取捨」：
    // pkg.sv 在編輯器裡多 include 一個不存在的 missing.svh（永久錯誤，落在根檔案 pkg.sv），
    // 樹裡一直有錯誤，inc.svh 即使語法正確也進 broken，診斷凍結。
    // 現在樹裡的 error 只有 CouldNotOpenIncludeFile（白名單，不吞 token），這棵樹不補回也不凍結，
    // inc.svh 照常重算（entries 同樣不補回，見上一條）。
    // （樹裡一開始就有永久錯誤的情況見下一條；這裡分兩步是為了先有一份 CFGDB-001。）
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    const std::string pkgHead = "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                                "    function void f();\n"
                                "      bit v;\n";
    const std::string pkgTail = "    endfunction\n  endclass\nendpackage\n";
    const std::string pkgGood = pkgHead + "`include \"inc.svh\"\n" + pkgTail;
    const std::string pkgBad = pkgHead + "`include \"missing.svh\"\n`include \"inc.svh\"\n" + pkgTail;
    const std::string setLine = "      uvm_config_db#(int)::set(null, \"*\", \"cfg_inc\", 1);\n";
    const std::string getLine = "      void'(uvm_config_db#(bit)::get(this, \"\", \"cfg_inc\", v));\n";
    dir.write("pkg.sv", pkgGood);
    dir.write("inc.svh", setLine);

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string pkgUri = dir.uri("pkg.sv");
    std::string uri = dir.uri("inc.svh");
    open(a, pkgUri, pkgGood);
    open(a, uri, setLine + getLine);
    a.recompile();
    {
        auto changed = a.takeChangedDiagnostics();
        const decltype(changed[0].second)* got = nullptr;
        for (auto& [k, v] : changed)
            if (k == uri) got = &v;
        REQUIRE(got != nullptr);
        REQUIRE(got->size() == 1);
        REQUIRE((*got)[0].code == "CFGDB-001");
    }

    // 前置檢查：編輯後的 pkg.sv 確實有 CouldNotOpenIncludeFile 錯誤，而且恰好一筆、指向 missing.svh。
    // fromText 要帶 pkg.sv 的真實路徑，inc.svh 才找得到；沒帶的話 inc.svh 也會是 CouldNotOpenIncludeFile，
    // 會把前置撐綠（第十二輪 #3）。
    {
        const std::string pkgPath = (dir.path / "pkg.sv").string();
        auto tree = slang::syntax::SyntaxTree::fromText(std::string_view(pkgBad), std::string_view("pkg.sv"),
                                                        std::string_view(pkgPath));
        size_t couldNotOpen = 0;
        size_t offset = 0;
        for (const slang::Diagnostic& d : tree->diagnostics()) {
            if (d.code == slang::diag::CouldNotOpenIncludeFile && d.isError()) {
                couldNotOpen++;
                offset = d.location.offset();
            }
        }
        REQUIRE(couldNotOpen == 1);
        size_t missingAt = pkgBad.find("\"missing.svh\"");
        REQUIRE(missingAt != std::string::npos);
        // 診斷落在 `include "missing.svh" 那個檔名記號上（含引號），不是 inc.svh 那行。
        CHECK(offset >= missingAt);
        CHECK(offset < missingAt + std::string("\"missing.svh\"").size());
    }
    replaceAll(a, pkgUri, pkgBad, 2);
    a.recompile();
    {
        // 這一步守的是「CFGDB-001 原樣留著」：pkg.sv 加了 missing.svh 之後 inc.svh 的重算結果不變，
        // 所以變動清單不含 inc.svh（第十二輪 #4）。
        auto changed = a.takeChangedDiagnostics();
        bool sawInc = false;
        for (auto& [k, v] : changed)
            if (k == uri) sawInc = true;
        CHECK_FALSE(sawInc);
    }

    // 語法正確、拿掉 get 那行：重算的話 CFGDB-001 消失，inc.svh 回報空清單（方案 a 會凍結，一直留著）。
    replaceAll(a, uri, setLine, 2);
    a.recompile();
    {
        auto changed = a.takeChangedDiagnostics();
        bool sawEmpty = false;
        for (auto& [k, v] : changed)
            if (k == uri && v.empty()) sawEmpty = true;
        CHECK(sawEmpty);
    }
}

namespace {

// include 轉換偵測測試共用（docs/log/2026-10-18.md §4）。pkg.sv 是開啟的根檔案，
// 裡面有一個 set(int)、一個 get(bit)；get 靠 include 進來的檔案裡的 set(bit) 配對。
std::string transitionPkg(const std::string& top, const std::string& includeLines,
                          const std::string& getType = "bit") {
    return top + "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                 "    function void f();\n"
                 "      bit v;\n"
                 "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                 "      void'(uvm_config_db#(" + getType + ")::get(this, \"\", \"k\", v));\n" +
           includeLines + "    endfunction\n  endclass\nendpackage\n";
}

// 前置檢查用：pkg.sv 這份文字的樹裡 error 的診斷碼（fromText 帶真實路徑，include 相對它解析）。
std::vector<slang::DiagCode> pkgTreeErrors(const TempDir& dir, const std::string& text) {
    const std::string pkgPath = (dir.path / "pkg.sv").string();
    slang::SourceManager sm; // 每次呼叫一個新的：預設的 SourceManager 不准同一路徑 assign 兩次
    auto tree = slang::syntax::SyntaxTree::fromText(std::string_view(text), sm, std::string_view("pkg.sv"),
                                                    std::string_view(pkgPath));
    std::vector<slang::DiagCode> codes;
    for (const slang::Diagnostic& d : tree->diagnostics())
        if (d.isError())
            codes.push_back(d.code);
    return codes;
}

// 樹裡的 error 恰好 n 筆、全是 CouldNotOpenIncludeFile（否則測的不是白名單這條路徑）。
void requireOnlyCouldNotOpen(const TempDir& dir, const std::string& text, size_t n) {
    auto codes = pkgTreeErrors(dir, text);
    REQUIRE(codes.size() == n);
    for (auto code : codes)
        REQUIRE(code == slang::diag::CouldNotOpenIncludeFile);
}

struct IncludeTransitionRig {
    TempDir dir;
    Analyzer a{AnalyzerOptions{}};
    std::string pkgUri;
    int version = 1;

    IncludeTransitionRig(const std::string& pkgGood,
                         const std::vector<std::pair<std::string, std::string>>& files) {
        dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
        dir.write("pkg.sv", pkgGood);
        for (const auto& [name, text] : files)
            dir.write(name, text);
        initialize(a, dir);
        pkgUri = dir.uri("pkg.sv");
        open(a, pkgUri, pkgGood);
        a.recompile();
        REQUIRE(step0() == 0); // 好狀態：配對，沒有 CFGDB-001
    }

    // 這一輪 takeChangedDiagnostics() 裡 pkg.sv 的 CFGDB-001 個數（凍結沿用上一輪 → 沒有變動 → 0）。
    int step0() {
        int n = 0;
        for (auto& [k, v] : a.takeChangedDiagnostics())
            if (k == pkgUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        ++n;
        return n;
    }

    int step(const std::string& text) {
        replaceAll(a, pkgUri, text, ++version);
        a.recompile();
        return step0();
    }
};

const std::string kIncSet = "      uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n";

} // namespace

TEST_CASE("Analyzer: LSP 診斷——include 檔名打到一半變成讀不到時，includer 凍結，不出假診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // pkg.sv 的 `include "inc.svh" 打到一半變成 "inc.sv"：磁碟上沒有 inc.sv，只報 CouldNotOpenIncludeFile
    // （白名單，不吞 token）。inc.svh 裡的 SB 因為讀不到而暫時消失，若照常重算，pkg.sv 的 G 失去配對，
    // 會出假的 CFGDB-001。草案一（docs/log/2026-10-18.md §4）偵測「讀得到→讀不到」的轉換，
    // 把這棵樹放進 broken：診斷沿用上一輪。這條取代原本「已接受的代價」那條。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0); // 凍結：沒有假診斷
    // 改回讀得到的同時做一個會產生新診斷的編輯（get 改 longint，沒有 set(longint)）：
    // 解凍照常重算才會出現 CFGDB-001；若還凍結，是 0。
    CHECK(rig.step(transitionPkg("", "`include \"inc.svh\"\n", "longint")) >= 1);
    // 注意：inc.svh 沒開啟，它的 entries 不在補回範圍（Analyzer.cpp 補回段的註解），這裡不檢查。
}

TEST_CASE("Analyzer: LSP 診斷——include 檔名維持打錯時，在別處編輯仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    const std::string badEdited = transitionPkg("// 別處編輯\n", "`include \"inc.sv\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, badEdited, 1);

    CHECK(rig.step(bad) == 0);
    CHECK(rig.step(badEdited) == 0); // 基準沒更新：仍在轉換中
}

TEST_CASE("Analyzer: LSP 診斷——include 檔名從一個讀不到的換成另一個讀不到的，仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    const std::string bad2 = transitionPkg("", "`include \"inc.s\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad2, 1);

    CHECK(rig.step(bad) == 0);
    CHECK(rig.step(bad2) == 0);
}

TEST_CASE("Analyzer: LSP 診斷——includer 有兩行 include，上方插入一行可讀的、同時把後一行打錯，仍凍結（不看序位）",
          "[analyzer][include][lsp_diagnostics]") {
    // get(bit) 靠 b.svh 的 set(bit) 配對；a.svh 的 set 是別的鍵。插入 c.svh 讓 B 的序位位移。
    const std::string good = transitionPkg("", "`include \"a.svh\"\n`include \"b.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"c.svh\"\n`include \"a.svh\"\n`include \"b.sv\"\n");
    IncludeTransitionRig rig(good, {{"a.svh", "      uvm_config_db#(int)::set(null, \"*\", \"ka\", 1);\n"},
                                    {"b.svh", kIncSet},
                                    {"c.svh", "// c\n"}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0);
}

TEST_CASE("Analyzer: LSP 診斷——刪掉整行 include 不凍結，出現真的 CFGDB-001",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string removed = transitionPkg("", "");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, removed, 0);

    CHECK(rig.step(removed) >= 1); // 沒有 set(bit) 了，真的不配對
}

TEST_CASE("Analyzer: LSP 診斷——檔名先清成空字串（白名單外的 error）再打成一個字，仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string empty = transitionPkg("", "`include \"\"\n");
    const std::string typed = transitionPkg("", "`include \"i\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    {
        // 第一輪有 ExpectedIncludeFileName（本來就 broken），第二輪只剩 CouldNotOpen。
        auto first = pkgTreeErrors(rig.dir, empty);
        REQUIRE(std::count(first.begin(), first.end(), slang::diag::ExpectedIncludeFileName) >= 1);
        requireOnlyCouldNotOpen(rig.dir, typed, 1);
    }

    CHECK(rig.step(empty) == 0);
    CHECK(rig.step(typed) == 0); // 第一輪沒更新基準，第二輪判定轉換中
}

TEST_CASE("Analyzer: LSP 診斷——新增一行讀不到的 include（原本的不動）不凍結，同一次編輯造成的真診斷會出現",
          "[analyzer][include][lsp_diagnostics]") {
    // 凍結與照常重算要看得出差別：同一次編輯把 get 的型別改成 longint，沒有任何 set(longint)，
    // 照常重算會出 CFGDB-001；若被誤凍結就看不到。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string added = transitionPkg("", "`include \"inc.svh\"\n`include \"missing.svh\"\n", "longint");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, added, 1);

    CHECK(rig.step(added) >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——磁碟上的 include 檔被刪掉（指令文字不變）不凍結，出現真的 CFGDB-001",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, good, 0); // 刪之前讀得到
    REQUIRE(std::filesystem::remove(rig.dir.path / "inc.svh"));
    requireOnlyCouldNotOpen(rig.dir, good, 1);

    replaceAll(rig.a, rig.pkgUri, good + "\n", ++rig.version); // 文字等價的一次編輯，觸發重算
    rig.a.recompile();
    CHECK(rig.step0() >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——巢狀 includer：中間層檔案裡的 include 打錯，pkg.sv 凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // pkg.sv include mid.svh，mid.svh include inc.svh（有 set(bit)）。使用者開啟 mid.svh 並把 inc.svh 打成 inc.sv。
    // includer 的鍵是 mid.svh（不是樹根 pkg.sv）。凍結：pkg.sv 的 get(bit) 失去配對也不出假診斷；
    // 照常重算會出 CFGDB-001。
    const std::string pkgText = transitionPkg("", "`include \"mid.svh\"\n");
    const std::string midGood = "`include \"inc.svh\"\n";
    const std::string midBad = "`include \"inc.sv\"\n";
    IncludeTransitionRig rig(pkgText, {{"mid.svh", midGood}, {"inc.svh", kIncSet}});
    {
        // 前置：mid.svh 在磁碟上是打錯的版本時，樹裡 error 只有 CouldNotOpenIncludeFile。
        TempDir pre;
        pre.write("mid.svh", midBad);
        pre.write("inc.svh", kIncSet);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string midUri = rig.dir.uri("mid.svh");
    open(rig.a, midUri, midGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);

    replaceAll(rig.a, midUri, midBad, 2);
    rig.a.recompile();
    CHECK(rig.step0() == 0); // 凍結；重算的話 >= 1

    replaceAll(rig.a, midUri, midGood, 3);
    rig.a.recompile();
    CHECK(rig.step0() == 0); // 解凍，真實結果也是配對
}

TEST_CASE("Analyzer: LSP 診斷——同一檔案 include 兩次同名檔案，打壞其中一行，凍結（份數減少，名字沒消失）",
          "[analyzer][include][lsp_diagnostics]") {
    // a.svh 沒有 include guard，兩份都有效。打壞第二行後 a.svh 這一輪仍在 R 裡（份數 2 → 1），
    // 只有「看份數」的規則會判定轉換。可觀測性：同一次編輯把 get 改成 longint（沒有任何 set(longint)），
    // 照常重算會出 CFGDB-001（>= 1）；凍結則沒有。若實作改成只看名字是否消失，這條會紅。
    const std::string good = transitionPkg("", "`include \"a.svh\"\n`include \"a.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"a.svh\"\n`include \"a.sv\"\n", "longint");
    IncludeTransitionRig rig(good, {{"a.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0);
}

TEST_CASE("Analyzer: LSP 診斷——跨 includer 隔離：X 少一行可讀的 include、Y 多一行讀不到的，同一輪不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // pkg.sv include x.svh 與 y.svh，兩個都開啟。x.svh include p.svh（有 set(bit)）。
    // 同一輪：x.svh 刪掉那行（X 的 R 減少、U 不變），y.svh 新增 missing.svh（Y 的 U 增加、R 不減）。
    // 逐 includer 判斷：沒有任何一個 includer 同時 R 減少又 U 增加 → 照常重算，p.svh 的 set 真的沒了，
    // 出現 CFGDB-001。若實作改成全樹加總（R 減少且 U 增加），這條會被凍結而變成 0。
    const std::string pkgText = transitionPkg("", "`include \"x.svh\"\n`include \"y.svh\"\n");
    const std::string xGood = "`include \"p.svh\"\n";
    const std::string xNew = "// x\n";
    const std::string yGood = "// y\n";
    const std::string yNew = "`include \"missing.svh\"\n";
    IncludeTransitionRig rig(pkgText, {{"x.svh", xGood}, {"y.svh", yGood}, {"p.svh", kIncSet}});
    {
        TempDir pre;
        pre.write("x.svh", xNew);
        pre.write("y.svh", yNew);
        pre.write("p.svh", kIncSet);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string xUri = rig.dir.uri("x.svh");
    const std::string yUri = rig.dir.uri("y.svh");
    open(rig.a, xUri, xGood);
    open(rig.a, yUri, yGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);

    replaceAll(rig.a, xUri, xNew, 2);
    replaceAll(rig.a, yUri, yNew, 2);
    rig.a.recompile();
    CHECK(rig.step0() >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——includer 刪掉一行可讀的 include、別行仍可讀，不凍結（U 沒增加）",
          "[analyzer][include][lsp_diagnostics]") {
    // includer 刪行後仍在 current 裡，才會走到「U 增加」的比較（整個 includer 消失的情形不走到）。
    // 守 N3（拿掉 U 條件）與 N3b（<= 改 <：U 相等、R 減少）：兩者都會把這一輪判成轉換而凍結。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n`include \"b.svh\"\n");
    const std::string removed = transitionPkg("", "`include \"b.svh\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"b.svh", "// b\n"}});
    requireOnlyCouldNotOpen(rig.dir, removed, 0);

    CHECK(rig.step(removed) >= 1); // set(bit) 真的沒了；凍結的話 0
}

TEST_CASE("Analyzer: LSP 診斷——可讀的檔名換成另一個可讀的檔名，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // inc.svh 從 R 消失，但 U 沒有增加（inc2.svh 讀得到）。守 N3。
    // get 改 longint 讓重算看得出來（inc2.svh 只有 set(bit)）。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string swapped = transitionPkg("", "`include \"inc2.svh\"\n", "longint");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"inc2.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, swapped, 0);

    CHECK(rig.step(swapped) >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——#pragma once 的第二次 include（buffer 無效但不是讀不到）不算 U 增加",
          "[analyzer][include][lsp_diagnostics]") {
    // 基準：once.svh 一次、b.svh 一次。編輯：once.svh 變兩次（第二次 buffer 無效，沒有 CouldNotOpen），
    // 同時刪掉 b.svh 那行。真實 U 沒增加 → 照常重算（set(bit) 沒了，>= 1）。
    // 若讀不讀得到改用 !inc.buffer.id（N7），第二次 once 被算成讀不到 → U 增加且 b.svh 份數減少 → 凍結。
    const std::string good = transitionPkg("", "`include \"once.svh\"\n`include \"b.svh\"\n");
    const std::string edited = transitionPkg("", "`include \"once.svh\"\n`include \"once.svh\"\n");
    IncludeTransitionRig rig(good, {{"once.svh", "`pragma once\n// once\n"}, {"b.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, edited, 0);

    CHECK(rig.step(edited) >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——`line 改了 getFileName：兩個 includer 不會因同名被合成一個",
          "[analyzer][include][lsp_diagnostics]") {
    // 同「跨 includer 隔離」，但 x.svh、y.svh 的 include 之前都有 `line 1 "fake.sv" 0，
    // getFileName 兩者都是 fake.sv，getFullPath 不同。includer 鍵若用 getFileName（N8），
    // X 的 R 減少與 Y 的 U 增加合在同一筆 → 凍結（變 0）。
    const std::string kLine = "`line 1 \"fake.sv\" 0\n";
    const std::string pkgText = transitionPkg("", "`include \"x.svh\"\n`include \"y.svh\"\n");
    const std::string xGood = kLine + "`include \"p.svh\"\n";
    const std::string xNew = kLine + "// x\n";
    const std::string yGood = kLine + "// y\n";
    const std::string yNew = kLine + "`include \"missing.svh\"\n";
    IncludeTransitionRig rig(pkgText, {{"x.svh", xGood}, {"y.svh", yGood}, {"p.svh", kIncSet}});
    {
        TempDir pre;
        pre.write("x.svh", xNew);
        pre.write("y.svh", yNew);
        pre.write("p.svh", kIncSet);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string xUri = rig.dir.uri("x.svh");
    const std::string yUri = rig.dir.uri("y.svh");
    open(rig.a, xUri, xGood);
    open(rig.a, yUri, yGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);

    replaceAll(rig.a, xUri, xNew, 2);
    replaceAll(rig.a, yUri, yNew, 2);
    rig.a.recompile();
    CHECK(rig.step0() >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——根檔案開頭有 `line，include 打錯仍凍結（`line 在第二行，不影響凍結）",
          "[analyzer][include][lsp_diagnostics]") {
    // `line 放在第二行。放在第一行的情形見下面「`line 第一行——」四條（2026-11-18 修）。
    const std::string kLine = "// c\n`line 1 \"fake.sv\" 0\n";
    const std::string good = transitionPkg(kLine, "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg(kLine, "`include \"inc.sv\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0);
}

// 以下六條（標籤 [line_directive]）：五條 `line 在檔案**第一行**，一條在檔案中間（docs/backlog.md「開啟的 include 檔有 `line 時，整棵樹跳過 broken 與凍結」）。
// getFileName(buffer, 0) 這時已經是 fake.sv；樹裡「哪些檔案開啟」與補回的比對都要用真實路徑。
TEST_CASE("Analyzer: `line 第一行——根檔案第一行就是 `line，include 打錯仍凍結",
          "[analyzer][include][lsp_diagnostics][line_directive]") {
    const std::string kLine = "`line 1 \"fake.sv\" 0\n";
    const std::string good = transitionPkg(kLine, "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg(kLine, "`include \"inc.sv\"\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0); // 凍結：沒有假診斷
    // 解凍對照：改回讀得到，同時 get 改 longint，照常重算才會出現 CFGDB-001。
    CHECK(rig.step(transitionPkg(kLine, "`include \"inc.svh\"\n", "longint")) >= 1);
}

TEST_CASE("Analyzer: `line 第一行——開啟的 include 檔第一行就是 `line，它自己的 include 打錯仍凍結",
          "[analyzer][include][lsp_diagnostics][line_directive]") {
    // 同「轉換中開啟的 include 檔也凍結」，但 mid.svh 第一行是 `line。
    const std::string kLine = "`line 1 \"fake.sv\" 0\n";
    const std::string incText = "      uvm_config_db#(bit)::set(null, \"*\", \"m\", 1);\n" + kIncSet;
    const std::string midGet = kLine + "      uvm_config_db#(int)::set(null, \"*\", \"m\", 1);\n"
                                       "      void'(uvm_config_db#(bit)::get(this, \"\", \"m\", v));\n";
    const std::string midGood = midGet + "`include \"inc.svh\"\n";
    const std::string midBad = midGet + "`include \"inc.sv\"\n";
    const std::string pkgText = transitionPkg("", "`include \"mid.svh\"\n");
    IncludeTransitionRig rig(pkgText, {{"mid.svh", midGood}, {"inc.svh", incText}});
    {
        TempDir pre;
        pre.write("mid.svh", midBad);
        pre.write("inc.svh", incText);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string midUri = rig.dir.uri("mid.svh");
    auto midCount = [&]() {
        int n = 0;
        for (auto& [k, v] : rig.a.takeChangedDiagnostics())
            if (k == midUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        ++n;
        return n;
    };
    open(rig.a, midUri, midGood);
    rig.a.recompile();
    REQUIRE(midCount() == 0); // 基準：一切讀得到

    replaceAll(rig.a, midUri, midBad, 2);
    rig.a.recompile();
    CHECK(midCount() == 0); // 凍結

    // 解凍對照：include 改回讀得到，同時把 get 改成 longint（沒有 set(longint)），要出現 CFGDB-001。
    std::string midLong = midGood;
    const std::string from = "uvm_config_db#(bit)::get";
    midLong.replace(midLong.find(from), from.size(), "uvm_config_db#(longint)::get");
    replaceAll(rig.a, midUri, midLong, 3);
    rig.a.recompile();
    CHECK(midCount() >= 1);
}

TEST_CASE("Analyzer: `line 第一行——根檔案第一行就是 `line，打到一半吞掉的 set 補得回來",
          "[analyzer][line_directive]") {
    // 同「同檔補回——打到一半吞掉後面的 set 時，沿用上一份」，但第一行是 `line：
    // entries 的 file 欄位跟著 `line 變成 fake.sv，補回要用 realPath 比對才找得到。
    auto file = [](const std::string& getLine, bool withSet) {
        return std::string("`line 1 \"fake.sv\" 0\n"
                           "package pd;\n"
                           "  import uvm_pkg::*;\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n") +
               getLine + "\n" +
               (withSet ? "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 2);\n" : "") +
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));", true));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);

    replaceAll(a, "file:///ws/d.sv", file("      uvm_config_db#(int)::get(this, \"\", \"", true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);

    // 語法正確、真的刪掉 set → 不補回
    replaceAll(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));", false), 3);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 0);
}

TEST_CASE("Analyzer: `line 第一行——斷點前還在的 set 不重複補回，斷點後被吞的 set 補得回來",
          "[analyzer][line_directive]") {
    // 第一輪冷讀 F2：補回段「這一輪還在的份數」那一側也要比 realPath。
    // 那一側比不到時 present 是空的，上一份 index 的 entries 全部補回，還在的 keep_a 會變成兩份。
    auto file = [](const std::string& getLine) {
        return std::string("`line 1 \"fake.sv\" 0\n"
                           "package pd;\n"
                           "  import uvm_pkg::*;\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n"
                           "      uvm_config_db#(int)::set(null, \"*\", \"keep_a\", 1);\n") +
               getLine + "\n" +
               "      uvm_config_db#(int)::set(null, \"*\", \"keep_b\", 2);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));"));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_a") == 1);
    REQUIRE(countField(a.indexSnapshot(), "keep_b") == 1);

    replaceAll(a, "file:///ws/d.sv", file("      uvm_config_db#(int)::get(this, \"\", \""), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_a") == 1);
    CHECK(countField(a.indexSnapshot(), "keep_b") == 1);
}

TEST_CASE("Analyzer: `line 在檔案中間——之後被吞掉的 set 補得回來（補回比 realPath，不比 file）",
          "[analyzer][line_directive]") {
    // `line 在第二行以後：根檔案名不受影響（位置 0 在 `line 之前），但 `line 之後的 entries 的 file 是 fake.sv。
    auto file = [](const std::string& getLine) {
        return std::string("package pd;\n"
                           "  import uvm_pkg::*;\n"
                           "`line 1 \"fake.sv\" 0\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n") +
               getLine + "\n" +
               "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 2);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/d.sv", file("      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));"));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);

    replaceAll(a, "file:///ws/d.sv", file("      uvm_config_db#(int)::get(this, \"\", \""), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);
}

TEST_CASE("Analyzer: `line 第一行——開啟的 include 檔第一行就是 `line，它打到一半時自己被吞掉的 entries 補得回來",
          "[analyzer][include][line_directive]") {
    // 同「同檔補回——只開啟被 include 的檔案、它打到一半，它自己被吞掉的 entries 補得回來」，但 inc.svh 第一行是 `line。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    auto inc = [](bool broken) {
        return std::string("`line 1 \"fake.sv\" 0\n") +
               (broken ? "      uvm_config_db#(int)::get(this, \"\", \"\n" : "") +
               "      uvm_config_db#(int)::set(null, \"*\", \"in_inc\", 1);\n";
    };
    dir.write("inc.svh", inc(false));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, inc(false));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "in_inc") == 1);

    replaceAll(a, uri, inc(true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "in_inc") == 1);
}

TEST_CASE("Analyzer: LSP 診斷——轉換中開啟的 include 檔也凍結：mid.svh 自己的 include 打錯，不出假診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // pkg.sv include mid.svh（開啟），mid.svh 有 set(int, "m")、get(bit, "m") 並 include inc.svh（提供 set(bit, "m")）。
    // mid.svh 裡的 include 打成 inc.sv：讀不到而轉換中，樹裡開啟的 mid.svh 也要凍結（broken 含 open 檔），
    // 否則 mid.svh 的 get 只剩型別不符的 set(int)，出假的 CFGDB-001。pkg.sv 的診斷不計入。
    const std::string incText = "      uvm_config_db#(bit)::set(null, \"*\", \"m\", 1);\n" + kIncSet;
    const std::string midGet = "      uvm_config_db#(int)::set(null, \"*\", \"m\", 1);\n"
                               "      void'(uvm_config_db#(bit)::get(this, \"\", \"m\", v));\n";
    const std::string midGood = midGet + "`include \"inc.svh\"\n";
    const std::string midBad = midGet + "`include \"inc.sv\"\n";
    const std::string pkgText = transitionPkg("", "`include \"mid.svh\"\n");
    IncludeTransitionRig rig(pkgText, {{"mid.svh", midGood}, {"inc.svh", incText}});
    {
        TempDir pre;
        pre.write("mid.svh", midBad);
        pre.write("inc.svh", incText);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string midUri = rig.dir.uri("mid.svh");
    auto midCount = [&]() {
        int n = 0;
        for (auto& [k, v] : rig.a.takeChangedDiagnostics())
            if (k == midUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        ++n;
        return n;
    };
    open(rig.a, midUri, midGood);
    rig.a.recompile();
    REQUIRE(midCount() == 0); // 基準：一切讀得到

    replaceAll(rig.a, midUri, midBad, 2);
    rig.a.recompile();
    CHECK(midCount() == 0); // 凍結
}

TEST_CASE("Analyzer: LSP 診斷——轉換中沒開啟的根檔案也進 broken：ifdef 被讀不到的 include 關掉的 set 補得回來",
          "[analyzer][include][lsp_diagnostics]") {
    // 冷讀 F1：轉換路徑的 broken.insert(treeFiles[t]) 要有測試守住。
    // 根檔案 r.sv 沒開啟，只在磁碟上；mid.svh 開啟並 include defs.svh（定義 GUARD）。
    // mid.svh 的 include 改成讀不到的 defs.sv：GUARD 沒定義，r.sv 的 ifdef 把 "z" 的 set 關掉，
    // 樹只有 CouldNotOpen（轉換）。r.sv 要進 broken，它的 "z" 才由上一份 index 補回。
    const std::string rText = "`include \"mid.svh\"\n"
                              "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                              "    function void f();\n"
                              "`ifdef GUARD\n"
                              "      uvm_config_db#(int)::set(null, \"*\", \"z\", 1);\n"
                              "`endif\n"
                              "    endfunction\n  endclass\nendpackage\n";
    const std::string midGood = "`include \"defs.svh\"\n";
    const std::string midBad = "`include \"defs.sv\"\n";

    // 前置（第三批冷讀 #2）：另一個目錄放 midBad 版本。
    // 樹裡只有一筆 CouldNotOpen（走轉換路徑，不是提早分支），而且沒有補回時 "z" 真的不見。
    {
        TempDir probe;
        probe.write(".darkfield.json", projectConfig(json::array({"r.sv"})));
        probe.write("r.sv", rText);
        probe.write("defs.svh", "`define GUARD\n");
        probe.write("mid.svh", midBad);
        requireOnlyCouldNotOpen(probe, rText, 1);
        Analyzer fresh(AnalyzerOptions{});
        initialize(fresh, probe);
        open(fresh, probe.uri("mid.svh"), midBad);
        fresh.recompile();
        REQUIRE(countField(fresh.indexSnapshot(), "z") == 0);
    }

    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"r.sv"})));
    dir.write("r.sv", rText);
    dir.write("defs.svh", "`define GUARD\n");

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string midUri = dir.uri("mid.svh");
    open(a, midUri, midGood);
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "z") == 1); // 基準：一切讀得到

    replaceAll(a, midUri, midBad, 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "z") == 1);
}

TEST_CASE("Analyzer: LSP 診斷——巨集本體裡的 include 歸到定義巨集的檔案，兩個定義檔不會合成一筆",
          "[analyzer][include][lsp_diagnostics]") {
    // d.svh 定義 D1（本體 include p.svh），e.svh 定義 E2（本體一開始是空的）。pkg.sv 在函式裡展開兩者。
    // 同一次編輯：D1 本體清空（D 的 R 減少、U 不變），E2 本體加上 include missing.svh（E 的 U 增加）。
    // 逐 includer 判斷：沒有任何一個 includer 同時 R 減少又 U 增加 → 照常重算（set(bit) 真的沒了）。
    // 巨集位置的 getFullPath 是空字串；includer 鍵若不經 getFullyOriginalLoc（N8b），兩者都歸到 ""，
    // 合成一筆 → 凍結（變 0）。
    const std::string pkgText =
        transitionPkg("", "`include \"d.svh\"\n`include \"e.svh\"\n`D1\n`E2\n");
    const std::string dGood = "`define D1 `include \"p.svh\"\n";
    const std::string dNew = "`define D1\n";
    const std::string eGood = "`define E2\n";
    const std::string eNew = "`define E2 `include \"missing.svh\"\n";
    IncludeTransitionRig rig(pkgText, {{"d.svh", dGood}, {"e.svh", eGood}, {"p.svh", kIncSet}});
    {
        TempDir pre;
        pre.write("d.svh", dNew);
        pre.write("e.svh", eNew);
        pre.write("p.svh", kIncSet);
        requireOnlyCouldNotOpen(pre, pkgText, 1);
    }
    const std::string dUri = rig.dir.uri("d.svh");
    const std::string eUri = rig.dir.uri("e.svh");
    open(rig.a, dUri, dGood);
    open(rig.a, eUri, eGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);

    replaceAll(rig.a, dUri, dNew, 2);
    replaceAll(rig.a, eUri, eNew, 2);
    rig.a.recompile();
    CHECK(rig.step0() >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——基準整份取代：刪光 includer 所有 include 之後新增讀不到的，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // good（includer 有 inc.svh）→ 刪光（基準整份取代，pkg.sv 不在基準裡）→ 新增 missing.svh。
    // 逐 includer 合併（N6）會讓舊的 pkg.sv 項目留在基準裡：inc.svh 份數減少且 U 增加 → 凍結。
    // get 改 longint 讓第三輪重算與凍結（沿用第二輪的 bit 診斷）看得出差別。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string removed = transitionPkg("", "");
    const std::string added = transitionPkg("", "`include \"missing.svh\"\n", "longint");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, removed, 0);
    requireOnlyCouldNotOpen(rig.dir, added, 1);

    CHECK(rig.step(removed) >= 1);
    CHECK(rig.step(added) >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——轉換發生時樹裡沒有開啟的檔案，基準照常更新；之後開啟根檔案第一輪不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 根 pkg.sv 沒開啟（只有磁碟），開著無關的 z.sv 觸發重算。磁碟上的 include 檔名打錯那一輪是轉換，
    // 但樹裡沒有開啟的檔案：基準照常更新成打錯的版本。之後開啟 pkg.sv（內容同磁碟），第一輪沒有轉換 →
    // 照常重算，出現 CFGDB-001（>= 1）。若轉換中不檢查開啟檔案、基準停在舊版（N9），開啟後第一輪
    // 判成轉換 → 凍結，第一次就壞的文件沒有上一輪，診斷是空的（0）。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", good);
    dir.write("inc.svh", kIncSet);
    dir.write("z.sv", "// z\n");
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string zUri = dir.uri("z.sv");
    open(a, zUri, "// z\n");
    a.recompile(); // 基準：pkg.sv include inc.svh（讀得到）
    a.takeChangedDiagnostics();

    dir.write("pkg.sv", bad);
    requireOnlyCouldNotOpen(dir, bad, 1);
    replaceAll(a, zUri, "// z2\n", 2);
    a.recompile(); // 轉換，但樹裡沒有開啟的檔案
    a.takeChangedDiagnostics();

    const std::string pkgUri = dir.uri("pkg.sv");
    open(a, pkgUri, bad);
    a.recompile();
    int n = 0;
    for (auto& [k, v] : a.takeChangedDiagnostics())
        if (k == pkgUri)
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n;
    CHECK(n >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——ifdef 切換造成的 R 減少且 U 增加會凍結（已接受的保守取捨，不是目標行為）",
          "[analyzer][include][lsp_diagnostics]") {
    // 這條釘住已知行為（log 2026-10-18 冷讀 F4：轉換狀態是黏的）。拿掉 `define USE_A 後，ifdef 改走 else 分支：
    // a.svh 從 R 消失、b_missing.svh 讀不到 → U + 1，被判成轉換而凍結。真實結果其實是 CFGDB-001
    // （a.svh 的 set 不再被 include），這裡接受它暫時不出現。這是已接受的取捨，不是目標行為；
    // 若日後改良偵測，這條要跟著改。
    const std::string lines = "`ifdef USE_A\n`include \"a.svh\"\n`else\n`include \"b_missing.svh\"\n`endif\n";
    const std::string good = transitionPkg("`define USE_A\n", lines);
    const std::string bad = transitionPkg("", lines);
    IncludeTransitionRig rig(good, {{"a.svh", kIncSet}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);

    CHECK(rig.step(bad) == 0);
}

TEST_CASE("Analyzer: LSP 診斷——第一輪就沒有基準：pkg.sv 一開始就是打錯的 include，不凍結，出現 CFGDB-001",
          "[analyzer][include][lsp_diagnostics]") {
    // 已知限制：重啟後的第一輪沒有上一輪可比，不偵測轉換。基準為空 → 不凍結 → 照常重算。
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", bad);
    dir.write("inc.svh", kIncSet);
    requireOnlyCouldNotOpen(dir, bad, 1);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string uri = dir.uri("pkg.sv");
    open(a, uri, bad);
    a.recompile();
    int n = 0;
    for (auto& [k, v] : a.takeChangedDiagnostics())
        if (k == uri)
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n;
    CHECK(n >= 1);
}

TEST_CASE("Analyzer: LSP 診斷——先寫 include 後建檔：新增讀不到的 include 與之後建檔都照常重算，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 新增一行 include（U 增加、R 沒有減少）不是轉換；之後檔案建立（U 減少）也不是。
    // 可觀測性：兩輪都把 get 改成 longint。第一輪沒有 set(longint)，照常重算會出 CFGDB-001；
    // 第二輪 new.svh 建立後帶 set(longint)，照常重算讓 CFGDB-001 消失，pkg.sv 會以「零個 CFGDB-001」
    // 出現在變動清單（凍結則不會出現在清單裡）。
    const std::string good = transitionPkg("", "", "int");
    const std::string step1 = transitionPkg("", "`include \"new.svh\"\n", "longint");
    const std::string step2 = step1 + "\n";
    IncludeTransitionRig rig(good, {});
    requireOnlyCouldNotOpen(rig.dir, step1, 1);

    CHECK(rig.step(step1) >= 1);

    rig.dir.write("new.svh", "      uvm_config_db#(longint)::set(null, \"*\", \"k\", 1);\n");
    requireOnlyCouldNotOpen(rig.dir, step2, 0);
    replaceAll(rig.a, rig.pkgUri, step2, ++rig.version);
    rig.a.recompile();
    bool sawPkg = false;
    int n = 0;
    for (auto& [k, v] : rig.a.takeChangedDiagnostics())
        if (k == rig.pkgUri) {
            sawPkg = true;
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n;
        }
    CHECK(sawPkg);
    CHECK(n == 0);
}

TEST_CASE("Analyzer: LSP 診斷——解凍後基準更新：之後的轉換拿新基準判斷，刪整行不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // good → bad（凍結）→ good2（解凍，基準換成含 extra.svh 的新版）→ bad2（extra.svh 打錯，凍結，
    // 只有新基準裡有 extra.svh 才判得出；get 改 longint 讓凍結與重算看得出差別）→ 刪掉整行 include
    // （R 減少、U 不增加，不凍結，出現真的 CFGDB-001）。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"inc.sv\"\n");
    const std::string good2 = transitionPkg("", "`include \"inc.svh\"\n`include \"extra.svh\"\n");
    const std::string bad2 = transitionPkg("", "`include \"inc.svh\"\n`include \"extra.sv\"\n", "longint");
    const std::string removed = transitionPkg("", "");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"extra.svh", "// extra\n"}});
    requireOnlyCouldNotOpen(rig.dir, bad, 1);
    requireOnlyCouldNotOpen(rig.dir, good2, 0);
    requireOnlyCouldNotOpen(rig.dir, bad2, 1);
    requireOnlyCouldNotOpen(rig.dir, removed, 0);

    CHECK(rig.step(bad) == 0);
    CHECK(rig.step(good2) == 0);
    CHECK(rig.step(bad2) == 0);      // 重算的話 >= 1（longint 沒有 set）
    CHECK(rig.step(removed) >= 1);   // 凍結的話 0
}

TEST_CASE("Analyzer: LSP 診斷——第一次編譯時根檔案就有永久錯誤，開啟的 include 檔第一次就拿到診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // 方案 c：pkg.sv 在磁碟上 include 不存在的 missing.svh（永久錯誤在根檔案），樹裡的 error 全在白名單，
    // 不凍結。舊行為（方案 a）：inc.svh 第一輪就進 broken，沒有上一輪可沿用，診斷是空的。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "`include \"missing.svh\"\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string setLine = "      uvm_config_db#(int)::set(null, \"*\", \"cfg_inc\", 1);\n";
    const std::string getLine = "      void'(uvm_config_db#(bit)::get(this, \"\", \"cfg_inc\", v));\n";
    dir.write("inc.svh", setLine);
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        size_t couldNotOpen = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics())
            if (d.code == slang::diag::CouldNotOpenIncludeFile && d.isError())
                couldNotOpen++;
        REQUIRE(couldNotOpen == 1);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, setLine + getLine);
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    const decltype(changed[0].second)* got = nullptr;
    for (auto& [k, v] : changed)
        if (k == uri) got = &v;
    REQUIRE(got != nullptr);
    REQUIRE(got->size() == 1);
    CHECK((*got)[0].code == "CFGDB-001");
}

TEST_CASE("Analyzer: LSP 診斷——inc.svh 第一個 token 是 `W(1 時也凍結，沿用上一輪的診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // 方案 c（docs/log/2026-10-15.md）。config 模式，pkg.sv 開頭 `define W(a, b) a。
    // inc.svh 最前面打 `W(1：整份 inc.svh 被吞成巨集引數，ExpectedToken 落在「前一個 token」，
    // 也就是 pkg.sv 的 include 前一行，另有 NotEnoughMacroArgs 在 pkg.sv 檔尾。
    // 這兩筆 error 都不在白名單（不是 CouldNotOpenIncludeFile），樹裡有開啟的 inc.svh，
    // 所以照方案 a：根檔案與樹裡所有開啟的檔案都凍結，inc.svh 沿用上一輪的 CFGDB-001，不會暫時消失。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "`include \"inc.svh\"\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string good = "      if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n";
    dir.write("inc.svh", good);

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, good);
    a.recompile();
    {
        auto changed = a.takeChangedDiagnostics();
        const decltype(changed[0].second)* got = nullptr;
        for (auto& [k, v] : changed)
            if (k == uri) got = &v;
        REQUIRE(got != nullptr);
        REQUIRE(got->size() == 1);
        REQUIRE((*got)[0].code == "CFGDB-001");
    }

    replaceAll(a, uri, "`W(1\n" + good, 2);
    a.recompile();
    {
        // 凍結沿用上一輪：跟上次送出的一樣，沒有變動可回報；若診斷變空，inc.svh 會出現在變動清單裡。
        auto changed = a.takeChangedDiagnostics();
        bool sawInc = false;
        for (auto& [k, v] : changed)
            if (k == uri) sawInc = true;
        CHECK_FALSE(sawInc);
    }
}

TEST_CASE("Analyzer: LSP 診斷——中間層 includer 在 `W(1 打到一半時不出假診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // 中間層情境（docs/log/2026-10-14.md S4，方案 c 下由「樹裡有白名單外的 error」一律凍結守住）。
    // pkg.sv：SI（int 的 "k"）後 include mid.svh；
    // mid.svh：G、include inc.svh、SB（bit 的 "k"）；inc.svh 在 `v = 0;` 後打 `W(1。
    // ExpectedToken 落在 inc.svh（前一個 token），NotEnoughMacroArgs 在 pkg.sv 檔尾；mid.svh 自己沒有錯誤。
    // mid.svh 後半的 SB 被吞掉、前半的 G 還在，不凍結的話 mid.svh 會對 pkg.sv 的 SI 出現假的 CFGDB-001。
    // 樹裡所有開啟的檔案（inc.svh、mid.svh）與根檔案 pkg.sv 都凍結才擋得住；只凍結錯誤所在檔案擋不住。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "`include \"mid.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string midText = "      if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n"
                                "`include \"inc.svh\"\n"
                                "      uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n";
    const std::string incGood = "      v = 0;\n";
    const std::string incHalf = "      v = 0;\n`W(1\n";
    dir.write("mid.svh", midText);
    dir.write("inc.svh", incHalf); // 磁碟上就是打到一半的內容，前置檢查用

    // 前置檢查：打到一半的狀態下，樹裡有錯誤，但沒有一筆落在 mid.svh（也不是 mid.svh 的語法問題）。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        const slang::SourceManager& sm = tree.value()->sourceManager();
        size_t errors = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError() || !d.location.valid())
                continue;
            errors++;
            std::string name(sm.getFileName(sm.getFullyOriginalLoc(d.location)));
            CHECK(std::filesystem::path(name).filename() != "mid.svh");
        }
        REQUIRE(errors > 0);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string midUri = dir.uri("mid.svh");
    std::string incUri = dir.uri("inc.svh");
    auto midHasCfgdb = [&]() {
        auto changed = a.takeChangedDiagnostics();
        for (auto& [k, v] : changed)
            if (k == midUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        return true;
        return false;
    };
    open(a, midUri, midText);
    open(a, incUri, incGood);
    a.recompile();
    CHECK_FALSE(midHasCfgdb()); // 正確狀態：get 與 SB 配對，沒有診斷

    replaceAll(a, incUri, incHalf, 2);
    a.recompile();
    CHECK_FALSE(midHasCfgdb()); // 打到一半：mid.svh 凍結，沒有假的 CFGDB-001
}

TEST_CASE("Analyzer: LSP 診斷——錯誤落在巨集 token 時，使用處的 include 檔也凍結，`W(1 打到一半不出假診斷",
          "[analyzer][include][lsp_diagnostics]") {
    // 錯誤落在巨集 token 的情境（docs/log/2026-10-14.md 第 8 列）：ExpectedToken 落在前一個 token 的結尾，
    // 前一個 token 若來自巨集展開（`M 的 `;`），錯誤位置的定義處在 pkg.sv，使用處在 inc.svh。
    // 方案 c 不看錯誤落在哪：樹裡有白名單外的 error，開啟的 inc.svh 一律凍結，
    // 被吞掉後半、前半還在的 inc.svh 才不會對 pkg.sv 的 SI 出現假的 CFGDB-001。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "`define M v = 0;\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "`include \"inc.svh\"\n"
                        "      uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string incGood = "      if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n"
                                "`M\n";
    const std::string incHalf = incGood + "`W(1\n";
    dir.write("inc.svh", incHalf); // 磁碟上就是打到一半的內容，前置檢查用

    // 前置檢查：至少一筆錯誤落在巨集位置，定義處不在 inc.svh、使用處在 inc.svh。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        const slang::SourceManager& sm = tree.value()->sourceManager();
        bool found = false;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError() || !d.location.valid())
                continue;
            std::string orig(sm.getFileName(sm.getFullyOriginalLoc(d.location)));
            std::string expanded(sm.getFileName(sm.getFullyExpandedLoc(d.location)));
            INFO("code=" << d.code.getCode() << " macro=" << sm.isMacroLoc(d.location)
                         << " orig=" << orig << " expanded=" << expanded);
            if (sm.isMacroLoc(d.location) &&
                std::filesystem::path(orig).filename() != "inc.svh" &&
                std::filesystem::path(expanded).filename() == "inc.svh")
                found = true;
        }
        CHECK(found);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string incUri = dir.uri("inc.svh");
    auto incHasCfgdb = [&]() {
        auto changed = a.takeChangedDiagnostics();
        for (auto& [k, v] : changed)
            if (k == incUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        return true;
        return false;
    };
    open(a, incUri, incGood);
    a.recompile();
    CHECK_FALSE(incHasCfgdb()); // 正確狀態：get 與 SB 配對，沒有診斷

    replaceAll(a, incUri, incHalf, 2);
    a.recompile();
    CHECK_FALSE(incHasCfgdb()); // 打到一半：inc.svh 凍結，沒有假的 CFGDB-001
}

TEST_CASE("Analyzer: LSP 診斷——未結尾的 `ifdef 把略過帶過 include 邊界，錯誤只落在 includer，開啟的 include 檔仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 方案 c 的回歸（docs/log/2026-10-14.md F1 探針，b′ 在這裡出假診斷）：
    // slang 的條件編譯堆疊整個預處理器共用，inc.svh 的未結尾 `ifdef NOPE_UNDEF 會一路略過到 pkg.sv 的 `endif，
    // 錯誤只落在 pkg.sv，inc.svh 後半的 SB 被吞掉、前半的 G 還在。
    // 不凍結的話 inc.svh 會對 pkg.sv 的 SI 出現假的 CFGDB-001。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "`ifndef GUARD_X\n`define GUARD_X\n"
                        "`include \"inc.svh\"\n"
                        "`endif\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string g = "      if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n";
    const std::string sb = "      uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n";
    const std::string incGood = g + sb;
    const std::string incHalf = g + "`ifdef NOPE_UNDEF\n" + sb;
    dir.write("inc.svh", incHalf); // 磁碟上就是打到一半的內容，前置檢查用

    // 前置檢查：樹裡有 error，全部落在 pkg.sv，沒有一筆在 inc.svh（否則情境不成立）。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        const slang::SourceManager& sm = tree.value()->sourceManager();
        size_t errors = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError() || !d.location.valid())
                continue;
            errors++;
            INFO("code=" << d.code.getCode());
            CHECK(std::filesystem::path(std::string(sm.getFileName(d.location))).filename() == "pkg.sv");
            CHECK(std::filesystem::path(std::string(sm.getFileName(sm.getFullyOriginalLoc(d.location)))).filename() ==
                  "pkg.sv");
            CHECK(std::filesystem::path(std::string(sm.getFileName(sm.getFullyExpandedLoc(d.location)))).filename() ==
                  "pkg.sv");
        }
        REQUIRE(errors > 0);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string incUri = dir.uri("inc.svh");
    auto incHasCfgdb = [&]() {
        auto changed = a.takeChangedDiagnostics();
        for (auto& [k, v] : changed)
            if (k == incUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        return true;
        return false;
    };
    open(a, incUri, incGood);
    a.recompile();
    CHECK_FALSE(incHasCfgdb()); // 正確狀態：get 與 SB 配對，沒有診斷

    replaceAll(a, incUri, incHalf, 2);
    a.recompile();
    CHECK_FALSE(incHasCfgdb()); // 打到一半：inc.svh 凍結，沒有假的 CFGDB-001
}

TEST_CASE("Analyzer: LSP 診斷——編譯單元層級的 include 檔打 `W(1，錯誤只落在 includer，開啟的 include 檔仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 方案 c 的回歸（docs/log/2026-10-14.md F2 探針，b′ 在這裡出假診斷）：
    // pkg.sv 開頭 `define W(a, b) a、含 SI 的 package、編譯單元層級 include tb.svh、之後一個沒有 set 的 class。
    // tb.svh 的 T1 含 G、T2 含 SB，在 T1 後插 `W(1：T2 被吞到 pkg.sv 檔尾，錯誤都落在 pkg.sv。
    // 不凍結的話 tb.svh 會對 pkg.sv 的 SI 出現假的 CFGDB-001。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n"
                        "`include \"tb.svh\"\n"
                        "class tail_c extends uvm_component;\nendclass\n");
    const std::string head = "import uvm_pkg::*;\n";
    const std::string t1 = "class t1 extends uvm_component;\n"
                           "  function void f();\n    bit v;\n"
                           "    if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n"
                           "  endfunction\nendclass\n";
    const std::string t2 = "class t2 extends uvm_component;\n"
                           "  function void f();\n"
                           "    uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n"
                           "  endfunction\nendclass\n";
    const std::string tbGood = head + t1 + t2;
    const std::string tbHalf = head + t1 + "`W(1\n" + t2;
    dir.write("tb.svh", tbHalf); // 磁碟上就是打到一半的內容，前置檢查用

    // 前置檢查：樹裡有 error，全部落在 pkg.sv，沒有一筆在 tb.svh（否則情境不成立）。
    {
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        const slang::SourceManager& sm = tree.value()->sourceManager();
        size_t errors = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError() || !d.location.valid())
                continue;
            errors++;
            INFO("code=" << d.code.getCode());
            CHECK(std::filesystem::path(std::string(sm.getFileName(d.location))).filename() == "pkg.sv");
            CHECK(std::filesystem::path(std::string(sm.getFileName(sm.getFullyOriginalLoc(d.location)))).filename() ==
                  "pkg.sv");
            CHECK(std::filesystem::path(std::string(sm.getFileName(sm.getFullyExpandedLoc(d.location)))).filename() ==
                  "pkg.sv");
        }
        REQUIRE(errors > 0);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string tbUri = dir.uri("tb.svh");
    auto tbHasCfgdb = [&]() {
        auto changed = a.takeChangedDiagnostics();
        for (auto& [k, v] : changed)
            if (k == tbUri)
                for (auto& d : v)
                    if (d.code == "CFGDB-001")
                        return true;
        return false;
    };
    open(a, tbUri, tbGood);
    a.recompile();
    CHECK_FALSE(tbHasCfgdb()); // 正確狀態：get 與 T2 的 set 配對，沒有診斷

    replaceAll(a, tbUri, tbHalf, 2);
    a.recompile();
    CHECK_FALSE(tbHasCfgdb()); // 打到一半：tb.svh 凍結，沒有假的 CFGDB-001
}

TEST_CASE("Analyzer: 白名單碼與吞噬型錯誤同時存在時退回方案 a：診斷凍結、被吞掉的 set 補回",
          "[analyzer][include][lsp_diagnostics]") {
    // 方案 c：樹裡只要有一筆白名單外的 error，整棵樹照方案 a。
    // pkg.sv 在磁碟上 include 不存在的 missing.svh（白名單內，不吞 token），
    // 開啟的 inc.svh 最前面打 `W(1（吞噬型，整份 inc.svh 被吞）。
    // 錯誤實作「樹裡有任何一筆白名單碼就跳過」會把整棵樹當成不吞 token：
    // inc.svh 的 CFGDB-001 暫時消失，swallowed_key 也補不回來，兩個斷言都會紅。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "`define W(a, b) a\n"
                        "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "`include \"missing.svh\"\n"
                        "`include \"inc.svh\"\n"
                        "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string good = "      if (!uvm_config_db#(bit)::get(this, \"\", \"k\", v)) ;\n"
                             "      uvm_config_db#(int)::set(null, \"*\", \"swallowed_key\", 1);\n";
    dir.write("inc.svh", good);

    // 前置檢查：打到一半的 inc.svh 在磁碟上時，樹裡同時有 CouldNotOpenIncludeFile 與白名單外的 error。
    {
        dir.write("inc.svh", "`W(1\n" + good);
        auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "pkg.sv").string());
        REQUIRE(tree);
        size_t missing = 0;
        size_t other = 0;
        for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
            if (!d.isError() || !d.location.valid())
                continue;
            (d.code == slang::diag::CouldNotOpenIncludeFile ? missing : other)++;
        }
        REQUIRE(missing == 1);
        REQUIRE(other > 0);
        dir.write("inc.svh", good);
    }

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    open(a, uri, good);
    a.recompile();
    {
        auto changed = a.takeChangedDiagnostics();
        const decltype(changed[0].second)* got = nullptr;
        for (auto& [k, v] : changed)
            if (k == uri) got = &v;
        REQUIRE(got != nullptr);
        REQUIRE(got->size() == 1);
        REQUIRE((*got)[0].code == "CFGDB-001");
    }
    REQUIRE(countField(a.indexSnapshot(), "swallowed_key") == 1);

    replaceAll(a, uri, "`W(1\n" + good, 2);
    a.recompile();
    {
        auto changed = a.takeChangedDiagnostics();
        bool sawInc = false;
        for (auto& [k, v] : changed)
            if (k == uri) sawInc = true;
        CHECK_FALSE(sawInc); // 凍結：沿用上一輪的 CFGDB-001，沒有變動
    }
    CHECK(countField(a.indexSnapshot(), "swallowed_key") == 1); // 被吞掉的 set 補回
}

TEST_CASE("Analyzer: .darkfield.json——開啟的根檔案路徑無法 canonical 化時仍然編進去", "[analyzer][include]") {
    // 自我指向的 symlink 讓 weakly_canonical 出錯（ELOOP）。normalName 退回原路徑，
    // readSource 的 openCached 則回 error：根檔案必須直接用預先 assign 的 buffer，不能再經 readSource。
    TempDir dir;
    std::filesystem::create_symlink(dir.path / "loop", dir.path / "loop");
    std::error_code ec;
    std::filesystem::weakly_canonical(dir.path / "loop" / "x.sv", ec);
    if (!ec)
        SKIP("這台機器的 stdlib 對 symlink 迴圈不報錯，測不到這個分支");
    // 寫成 ./loop/x.sv：原始字串與 normalName 的退回值不同，Root.name 用錯就對不上（第二輪冷讀 #3）。
    dir.write(".darkfield.json", projectConfig(json::array({"./loop/x.sv"})));

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("loop/x.sv"), selfContained("px", "mem_key"));
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "mem_key") == 1);
}

TEST_CASE("Analyzer: .darkfield.json 格式錯誤時記下錯誤，退回預設", "[analyzer]") {
    TempDir dir;
    dir.write(".darkfield.json", "{broken");
    Analyzer a(uvmOptions());
    a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
    CHECK_FALSE(a.configError().empty());
    open(a, "file:///ws/a.sv", kSetFile);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 1);
}

TEST_CASE("darkfield-analyzer: 經 stdio 補全，背景編譯後出現候選", "[analyzer][integration]") {
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };

    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);
    send(notification("df/didOpen", {{"textDocument", {{"uri", "file:///ws/a.sv"}, {"version", 1}, {"text", kSetFile}}}}));
    send(notification("df/didOpen", {{"textDocument", {{"uri", "file:///ws/b.sv"}, {"version", 1}, {"text", kGetFile}}}}));

    bool found = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (int id = 10; !found && std::chrono::steady_clock::now() < deadline; ++id) {
        send(request(id, "df/complete", {{"uri", "file:///ws/b.sv"},
                                         {"position", {{"line", 5}, {"character", 200}}},
                                         {"requestId", 1}}));
        json r = next();
        // didOpen 後第一次編譯每份開啟的文件各推一則（空的）df/publishDiagnostics 通知，可能夾在
        // 回應之前；這條測試只看補全回應，跳過通知。
        while (r.contains("method"))
            r = next();
        CHECK(r["id"] == id);
        CHECK(r["result"]["kind"] == "replace");
        found = contains(labels(r["result"]), "vif_key");
        if (!found)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(found);

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-analyzer: 不認得的參數，以 2 結束", "[analyzer][integration]") {
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--bogus"});
    REQUIRE(spawned.child);
    auto code = spawned.child->waitFor(std::chrono::seconds(10));
    REQUIRE(code);
    CHECK(*code == 2);
}

TEST_CASE("darkfield-analyzer: 經 stdio，df/didOpen 之後不送任何請求，背景編譯完自己推播診斷",
          "[analyzer][integration][lsp_diagnostics]") {
    // 設計稿 08 §3.2、§5：主動推播不必靠 client 來問。
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };

    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);
    send(notification("df/didOpen",
                       {{"textDocument", {{"uri", "file:///ws/m.sv"}, {"version", 1},
                                          {"text", mismatchFile("pmStdio")}}}}));
    // 不送任何請求，只等推播。
    json note = next();
    CHECK(note.value("method", "") == "df/publishDiagnostics");
    CHECK(note["params"]["uri"] == "file:///ws/m.sv");
    REQUIRE(note["params"]["diagnostics"].is_array());
    REQUIRE_FALSE(note["params"]["diagnostics"].empty());
    CHECK(note["params"]["diagnostics"][0]["code"] == "CFGDB-001");

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-analyzer: 推播診斷時丟例外不會讓程序當掉（reviewer F1）",
          "[analyzer][integration][lsp_diagnostics]") {
    // CompileWorker::run() 在既有 try/catch 之外呼叫 publishDiagnostics() 的話，任何例外
    // 會從背景執行緒逃逸，觸發 std::terminate()，讓整個 darkfield-analyzer SIGABRT
    // （未修版本：exit code 128+6=134）。DF_ANALYZER_FAULT=throw-on-publish 在真的呼叫
    // publishDiagnostics() 之前注入一個 std::runtime_error，不必湊出一段真的會讓
    // nlohmann::json::dump() 丟例外的診斷內容。
    StderrCapture capture;
    ::setenv("DF_ANALYZER_FAULT", "throw-on-publish", 1);
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    ::unsetenv("DF_ANALYZER_FAULT");
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };

    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);
    send(notification("df/didOpen",
                       {{"textDocument", {{"uri", "file:///ws/m2.sv"}, {"version", 1},
                                          {"text", mismatchFile("pmThrow")}}}}));
    // 注入故障之後這次編譯不會有推播；輪詢等 log 出現，不猜 kDebounce（200ms）加編譯
    // 時間要多久（reviewer F1-F2-fixed-sleep-flakiness）。
    REQUIRE(waitForLog(capture, "推播診斷失敗"));
    // 未修版本：上面那次背景執行緒 std::terminate() 已經讓整個程序（含主執行緒）死掉，
    // 下面這個請求永遠不會有回應，next() 會在 20 秒後 REQUIRE 逾時失敗。
    send(request(2, "df/complete", {{"uri", "file:///ws/nope.sv"},
                                    {"position", {{"line", 0}, {"character", 0}}},
                                    {"requestId", 1}}));
    json r2 = next();
    CHECK(r2["id"] == 2);
    CHECK(r2["result"]["kind"] == "notMine");

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code);
    CHECK(*code == 0);
    CHECK(capture.read().find("推播診斷失敗") != std::string::npos);
}

TEST_CASE("darkfield-analyzer: 同一批次裡一個 uri 推播失敗，不影響同批次其他 uri 推播"
          "（reviewer F1-partial-batch-loss）",
          "[analyzer][integration][lsp_diagnostics]") {
    // F1 原本的修法把 try/catch 包在整個 for 迴圈外層：批次裡第一個 uri 一丟例外，
    // 迴圈就整個中止，後面的 uri 這一輪完全不會被嘗試推播——但 takeChangedDiagnostics()
    // 已經把它們標成「已送」，除非之後內容又變動，否則永遠不會再補送。這裡讓兩份文件
    // 在同一個 debounce 視窗內變動，逼 recompile 這一輪同時看到兩個 uri 有變動診斷；
    // DF_ANALYZER_FAULT=throw-on-publish-once 只在批次裡第一個 uri（按 uri 字串排序，
    // m4a 在 m4b 之前）丟一次例外，驗證 m4b 仍然收得到推播。
    StderrCapture capture;
    ::setenv("DF_ANALYZER_FAULT", "throw-on-publish-once", 1);
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    ::unsetenv("DF_ANALYZER_FAULT");
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };

    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);
    // 兩份文件緊接著開，落在同一個 debounce 視窗內，讓 recompile 這一輪同時看到兩者。
    send(notification("df/didOpen",
                       {{"textDocument", {{"uri", "file:///ws/m4a.sv"}, {"version", 1},
                                          {"text", mismatchFile("pm4a", "cfg_key_a")}}}}));
    send(notification("df/didOpen",
                       {{"textDocument", {{"uri", "file:///ws/m4b.sv"}, {"version", 1},
                                          {"text", mismatchFile("pm4b", "cfg_key_b")}}}}));
    // m4a 這一輪推播失敗（注入故障），m4b 仍然要收到推播——不是迴圈整個中止。
    json note = next();
    CHECK(note.value("method", "") == "df/publishDiagnostics");
    CHECK(note["params"]["uri"] == "file:///ws/m4b.sv");
    REQUIRE(note["params"]["diagnostics"].is_array());
    REQUIRE_FALSE(note["params"]["diagnostics"].empty());

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code);
    CHECK(*code == 0);
    CHECK(capture.read().find("推播診斷失敗") != std::string::npos);
}

TEST_CASE("darkfield-analyzer: stdout 已斷時推播失敗只記 log，不會卡住或當掉（reviewer F2）",
          "[analyzer][integration][lsp_diagnostics]") {
    // publishDiagnostics() 原本忽略 writeAll() 的回傳值：stdout 管線斷掉時推播無聲遺失，
    // 沒有任何 log 線索。修法是失敗時記一行 log。這裡把「讀 child stdout 的那一端」關掉，
    // 模擬管線斷掉（子程序那端的 write() 會拿到 EPIPE），觸發第一次推播失敗、記 log；
    // 之後正常結束（不因此卡住或當掉）。本測試只驗證這一點，沒有驗證「下一次推播」
    // 是否成功——技術上也做不到，因為讀端已經被我們關掉了（reviewer F2-test-title-overclaim）。
    StderrCapture capture;
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };

    // 讀走 df/initialize 的回應之後，才關掉 stdout（免得答覆自己先卡在 pipe 緩衝區裡）。
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };
    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);

    child.closeStdout(); // 我們這端的讀口關掉 → 子程序那端的 write() 之後會 EPIPE

    send(notification("df/didOpen",
                       {{"textDocument", {{"uri", "file:///ws/m3.sv"}, {"version", 1},
                                          {"text", mismatchFile("pmBrokenPipe")}}}}));
    // 輪詢等背景執行緒真的嘗試推播、踩到斷掉的 stdout（reviewer F1-F2-fixed-sleep-flakiness：
    // 不猜 kDebounce 加編譯時間要多久）。
    REQUIRE(waitForLog(capture, "推播 df/publishDiagnostics 失敗"));

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code); // 沒卡住、也沒被 SIGABRT／SIGPIPE 殺掉（SIGPIPE 在 main() 已 ignore）
    CHECK(*code == 0); // 這一次推播失敗之後，本測試沒有再送第二次 didOpen 去驗證「下一次
                        // 推播」是否成功；只驗證了失敗這次不會讓程序卡住或當掉
                        // （reviewer F2-test-title-overclaim）。
}

TEST_CASE("Analyzer: changeCount 只在文件變動時增加，補全請求不算", "[analyzer]") {
    Analyzer a(uvmOptions());
    uint64_t c0 = a.changeCount();
    open(a, "file:///ws/b.sv", kGetFile);
    uint64_t c1 = a.changeCount();
    CHECK(c1 > c0);
    complete(a, "file:///ws/b.sv", 5, 200);
    CHECK(a.changeCount() == c1);
    a.handle(notification("df/didSave", json::object()));
    CHECK(a.changeCount() == c1);
}

// ---- P4 第一輪冷讀 ----

TEST_CASE("Analyzer: didOpen、didChange 沒帶 version 仍然生效", "[analyzer]") {
    // #1（reviewer 實測）：原本先用 value() 判斷、再用 operator[] 取值，鍵不存在時 operator[]
    // 插入 null 後 get 丟例外，整則通知被靜默吞掉。
    Analyzer a(uvmOptions());
    CHECK(a.handle(notification("df/didOpen",
                                {{"textDocument", {{"uri", "file:///ws/a.sv"}, {"text", "package e; endpackage\n"}}}}))
              .empty());
    CHECK(a.dirty());
    CHECK(a.handle(notification("df/didChange",
                                {{"textDocument", {{"uri", "file:///ws/a.sv"}}},
                                 {"contentChanges", json::array({{{"text", kSetFile}}})}}))
              .empty());
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "vif_key") == 1);
}

TEST_CASE("Analyzer: uriToPath 接受 file://localhost/", "[analyzer]") {
    // RFC 8089 §2：authority 為空或 localhost 都是本機檔案。
    CHECK(uriToPath("file://localhost/a/b.sv") == std::filesystem::path("/a/b.sv"));
    CHECK_FALSE(uriToPath("file://otherhost/a/b.sv"));
}

TEST_CASE("Analyzer: df/initialize 沒有 rootUri 時用 workspaceFolders、再用 rootPath", "[analyzer]") {
    TempDir dir;
    dir.write(".darkfield.json", "{broken"); // 讀到了就會有 configError，用它判斷根目錄選對沒有
    {
        Analyzer a(uvmOptions());
        a.handle(request(1, "df/initialize",
                         {{"rootUri", nullptr},
                          {"workspaceFolders", json::array({{{"uri", "file://" + dir.path.string()}, {"name", "w"}}})}}));
        CHECK_FALSE(a.configError().empty());
    }
    {
        Analyzer a(uvmOptions());
        a.handle(request(1, "df/initialize", {{"rootPath", dir.path.string()}}));
        CHECK_FALSE(a.configError().empty());
    }
}

TEST_CASE("Analyzer: 同檔補回——同一次編輯新增一筆、吞掉一筆，兩筆都要在", "[analyzer]") {
    // #2b：原本只比筆數，新增與吞掉互相抵消時不補回；補回時又整批換回上一份，丟掉新增的。
    auto file = [](bool added, bool broken) {
        return std::string("package pf;\n"
                           "  import uvm_pkg::*;\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n"
                           "      uvm_config_db#(int)::set(null, \"*\", \"before_err\", 4);\n") +
               (added ? "      uvm_config_db#(int)::set(null, \"*\", \"added_now\", 3);\n" : "") +
               (broken ? "      uvm_config_db#(int)::get(this, \"\", \"\n"
                       : "      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));\n") +
               "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 2);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/f.sv", file(false, false));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);

    replaceAll(a, "file:///ws/f.sv", file(true, true), 2);
    a.recompile();
    auto index = a.indexSnapshot();
    CHECK(countField(index, "keep_me") == 1);    // 被吞掉的補回來
    CHECK(countField(index, "added_now") == 1);  // 新增的不被整批換掉
    CHECK(countField(index, "before_err") == 1); // 兩份都有的不重複加（mutation A17 原本抓不到）
}

TEST_CASE("Analyzer: 同檔補回——錯誤出在 include 進來的檔案，外層檔案也算打到一半", "[analyzer]") {
    // #2a：reviewer 推測錯誤在 include 的檔案時，外層檔案被吞掉的 entries 補不回來。實測不成立，
    // 修之前就是綠的（log 2026-09-26）：parser 吃到外層的 set 才報錯，錯誤也落在外層，外層自己就進 broken。
    // 這條現在承重「根檔案開著」那一臂：電池 A18（拿掉該臂）實測會讓這條紅（第七輪）。
    TempDir dir;
    auto outer = [](const std::string& key) {
        return "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
               "    function void f();\n"
               "`include \"inc.svh\"\n"
               "      uvm_config_db#(int)::set(null, \"*\", \"" + key + "\", 1);\n"
               "    endfunction\n  endclass\nendpackage\n";
    };
    dir.write("inc.svh", "      int ok;\n");
    Analyzer a(uvmOptions());
    std::string uri = dir.uri("outer.sv");
    open(a, uri, outer("after_include"));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "after_include") == 1);

    // include 的檔案在磁碟上被改壞（未結尾的 get 吞掉外層接下來的 set）
    dir.write("inc.svh", "      uvm_config_db#(int)::get(this, \"\", \"\n");
    replaceAll(a, uri, outer("after_include"), 2); // 觸發重編
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "after_include") == 1);
}

TEST_CASE("Analyzer: 同檔補回——文件路徑經過 symlink 時仍然補得回來", "[analyzer]") {
    // P6 本機發現：slang 的 cacheBuffer 用 fs::proximate 算檔名，會解開 symlink；
    // 已開啟文件的鍵原本照 URI 原樣記，兩邊對不上，broken 永遠是空的。
    // macOS 的 /var 是 /private/var 的 symlink，上一條測試在 macOS 因此一直是紅的。
    TempDir dir;
    std::filesystem::path link = dir.path.string() + "-link";
    std::filesystem::create_directory_symlink(dir.path, link);
    struct RemoveLink {
        std::filesystem::path p;
        ~RemoveLink() { std::error_code ec; std::filesystem::remove(p, ec); }
    } removeLink{link};

    auto file = [](bool broken) {
        return std::string("package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                           "    function void f();\n") +
               (broken ? "      uvm_config_db#(int)::get(this, \"\", \"\n" : "") +
               "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 1);\n"
               "    endfunction\n  endclass\nendpackage\n";
    };
    Analyzer a(uvmOptions());
    std::string uri = "file://" + (link / "f.sv").string();
    dir.write("f.sv", file(false));
    open(a, uri, file(false));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);

    replaceAll(a, uri, file(true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);
}


// ---- P4 第二輪冷讀 ----

TEST_CASE("Analyzer: 同檔補回——同一個鍵 set 兩次、只有後一次被吞，補回後仍是兩筆", "[analyzer]") {
    // #1：差集合併原本只記「有沒有」。前一次還在，就不補被吞掉的後一次。
    auto file = [](bool broken) {
        return std::string("package ph;\n"
                           "  import uvm_pkg::*;\n"
                           "  class drv_c extends uvm_component;\n"
                           "    function void build();\n"
                           "      int v;\n"
                           "      uvm_config_db#(int)::set(null, \"*\", \"dup\", 1);\n") +
               (broken ? "      uvm_config_db#(int)::get(this, \"\", \"\n"
                       : "      void'(uvm_config_db#(int)::get(this, \"\", \"x\", v));\n") +
               "      uvm_config_db#(int)::set(null, \"*\", \"dup\", 2);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/h.sv", file(false));
    a.recompile();
    REQUIRE(countField(a.indexSnapshot(), "dup") == 2);
    replaceAll(a, "file:///ws/h.sv", file(true), 2);
    a.recompile();
    CHECK(countField(a.indexSnapshot(), "dup") == 2);
}

TEST_CASE("Analyzer: uriToPath 的 localhost 不分大小寫", "[analyzer]") {
    CHECK(uriToPath("file://LOCALHOST/a.sv") == std::filesystem::path("/a.sv"));
    CHECK(uriToPath("file://LocalHost/a.sv") == std::filesystem::path("/a.sv"));
    CHECK_FALSE(uriToPath("file://localhostx/a.sv"));
    // 邊界（第三輪冷讀 #6）：沒有路徑的 localhost 不是檔案；只有 / 是根目錄。
    CHECK_FALSE(uriToPath("file://localhost"));
    CHECK(uriToPath("file://localhost/") == std::filesystem::path("/"));
}

TEST_CASE("Analyzer: 0 筆提示只在有 .darkfield.json 時出現", "[analyzer]") {
    // #2：原本任何一次 0 筆都提示，沒有設定檔時是噪音。
    {
        Analyzer a(uvmOptions());
        open(a, "file:///ws/empty.sv", "package e; endpackage\n");
        a.recompile();
        CHECK_FALSE(a.emptyIndexHint()); // 沒送 df/initialize：沒有設定檔，不提示
    }
    {
        Analyzer a(AnalyzerOptions{}); // 沒有設定檔、也沒有 uvm：0 筆，但不提示
        open(a, "file:///ws/empty.sv", "package e; endpackage\n");
        a.recompile();
        CHECK(a.indexSnapshot().entries.empty());
        CHECK_FALSE(a.emptyIndexHint());
    }
    {
        TempDir dir;
        dir.write(".darkfield.json", R"({"files":["top.sv"]})"); // 忘了列 uvm-core
        dir.write("top.sv", "package t; endpackage\n");
        Analyzer a(uvmOptions());
        a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
        a.recompile();
        CHECK(a.indexSnapshot().entries.empty());
        auto hint = a.emptyIndexHint();
        REQUIRE(hint);
        CHECK(hint->find("uvm-core") != std::string::npos);
    }
    {
        // 有設定檔、也列了 uvm-core：有 entries，不提示（第三輪冷讀 #2：原本三個子案例都沒走到
        // 「有設定檔、entries 非空」這一支）。
        TempDir dir;
        std::string uvm = DARKFIELD_UVM_SRC_DIR;
        dir.write(".darkfield.json", json{{"files", json::array({"top.sv"})},
                                          {"libraryFiles", json::array({uvm + "/uvm_pkg.sv"})},
                                          {"includeDirs", json::array({uvm})}}
                                         .dump());
        dir.write("top.sv", "package t; endpackage\n");
        Analyzer a(AnalyzerOptions{});
        a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
        a.recompile();
        CHECK_FALSE(a.indexSnapshot().entries.empty());
        CHECK_FALSE(a.emptyIndexHint());
    }
}

// ---------------------------------------------------------------------------
// LSP 診斷（設計稿 08 §2、§5 第二項）
// ---------------------------------------------------------------------------

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 真陽性，range 落在 get 那一行", "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m.sv", mismatchFile("pm1"));
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    REQUIRE(changed[0].second.size() == 1);
    CHECK(changed[0].second[0].code == "CFGDB-001");
    CHECK(changed[0].second[0].range.start.line == 6); // get 那一行（0 起算）
}

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 的 related 指向 set 所在的行（同檔）", "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m.sv", mismatchFile("prel1"));
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    REQUIRE(changed[0].second.size() == 1);
    const auto& related = changed[0].second[0].related;
    REQUIRE(related.size() == 1);
    CHECK(related[0].uri == "file:///ws/m.sv");
    CHECK(related[0].range.start.line == 5); // set 那一行（0 起算）
}

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 的 related 跨檔：set 在 A、get 在 B，uri 等於 A 的 uri",
          "[analyzer][lsp_diagnostics]") {
    const std::string setFile =
        "package prel_a;\n"
        "  import uvm_pkg::*;\n"
        "  class setter_c extends uvm_component;\n"
        "    function void build();\n"
        "      uvm_config_db#(int)::set(null, \"*\", \"xk\", 1);\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    const std::string getFile =
        "package prel_b;\n"
        "  import uvm_pkg::*;\n"
        "  class getter_c extends uvm_component;\n"
        "    function void build();\n"
        "      bit v;\n"
        "      void'(uvm_config_db#(bit)::get(this, \"\", \"xk\", v));\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    Analyzer a(uvmOptions());
    open(a, "file:///ws/prel_a.sv", setFile);
    open(a, "file:///ws/prel_b.sv", getFile);
    a.recompile();
    std::vector<LspDiagnostic> onB;
    for (auto& [uri, diags] : a.takeChangedDiagnostics())
        if (uri == "file:///ws/prel_b.sv")
            for (auto& d : diags)
                if (d.code == "CFGDB-001")
                    onB.push_back(d);
    REQUIRE(onB.size() == 1);
    REQUIRE(onB[0].related.size() == 1);
    CHECK(onB[0].related[0].uri == "file:///ws/prel_a.sv");
    CHECK(onB[0].related[0].range.start.line == 4);
}

TEST_CASE("Analyzer: LSP 診斷——只有 set 檔的行號變動，get 檔的診斷因 related 改變而重發",
          "[analyzer][lsp_diagnostics]") {
    // A 檔含 get（診斷在 A）、B 檔含 set（related 指向 B）。只動 B：A 的 range 不變，
    // 只有 related 的行號變，所以 A 要出現在 takeChangedDiagnostics()。
    const std::string getFile =
        "package prel_e;\n"
        "  import uvm_pkg::*;\n"
        "  class getter_c extends uvm_component;\n"
        "    function void build();\n"
        "      bit v;\n"
        "      void'(uvm_config_db#(bit)::get(this, \"\", \"xk\", v));\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    auto setFile = [](bool blankBeforeSet) {
        return std::string("package prel_f;\n"
                           "  import uvm_pkg::*;\n"
                           "  class setter_c extends uvm_component;\n"
                           "    function void build();\n") +
               (blankBeforeSet ? "\n" : "") +
               "      uvm_config_db#(int)::set(null, \"*\", \"xk\", 1);\n"
               "    endfunction\n"
               "  endclass\n"
               "endpackage\n";
    };
    auto cfgdbOn = [](Analyzer& a, const std::string& uri) {
        std::vector<LspDiagnostic> found;
        for (auto& [u, diags] : a.takeChangedDiagnostics())
            if (u == uri)
                for (auto& d : diags)
                    if (d.code == "CFGDB-001")
                        found.push_back(d);
        return found;
    };
    Analyzer a(uvmOptions());
    open(a, "file:///ws/prel_get.sv", getFile);
    open(a, "file:///ws/prel_set.sv", setFile(false));
    a.recompile();
    auto first = cfgdbOn(a, "file:///ws/prel_get.sv");
    REQUIRE(first.size() == 1);
    REQUIRE(first[0].related.size() == 1);
    REQUIRE(first[0].related[0].uri == "file:///ws/prel_set.sv");
    const auto line0 = first[0].related[0].range.start.line;
    (void)a.takeChangedDiagnostics(); // 清空變動

    replaceAll(a, "file:///ws/prel_set.sv", setFile(true), 2);
    a.recompile();
    auto second = cfgdbOn(a, "file:///ws/prel_get.sv");
    REQUIRE(second.size() == 1);
    CHECK(second[0].range == first[0].range); // get 檔本身沒動
    REQUIRE(second[0].related.size() == 1);
    CHECK(second[0].related[0].range.start.line == line0 + 1);
}

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 的 related 指向沒開啟的檔案時用 file:// URI",
          "[analyzer][lsp_diagnostics]") {
    // set 在 lib.sv（設定檔的 files 裡、沒開啟），get 在開啟的 get.sv。
    TempDir dir;
    const std::string setText =
        "package prel_c;\n"
        "  import uvm_pkg::*;\n"
        "  class setter_c extends uvm_component;\n"
        "    function void build();\n"
        "      uvm_config_db#(int)::set(null, \"*\", \"xk\", 1);\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    const std::string getText =
        "package prel_d;\n"
        "  import uvm_pkg::*;\n"
        "  class getter_c extends uvm_component;\n"
        "    function void build();\n"
        "      bit v;\n"
        "      void'(uvm_config_db#(bit)::get(this, \"\", \"xk\", v));\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    dir.write(".darkfield.json", projectConfig(json::array({"lib.sv", "get.sv"})));
    dir.write("lib.sv", setText);
    dir.write("get.sv", getText);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("get.sv"), getText);
    a.recompile();
    std::vector<LspDiagnostic> found;
    for (auto& [uri, diags] : a.takeChangedDiagnostics())
        if (uri == dir.uri("get.sv"))
            for (auto& d : diags)
                if (d.code == "CFGDB-001")
                    found.push_back(d);
    REQUIRE(found.size() == 1);
    REQUIRE(found[0].related.size() == 1);
    CHECK(found[0].related[0].uri.starts_with("file://"));
    CHECK(uriToPath(found[0].related[0].uri) ==
          std::filesystem::path(weaklyCanonicalAbsolute(dir.path / "lib.sv")));
    CHECK(found[0].related[0].range.start.line == 4);
}

namespace {
// 決策 70 測試用：兩個檔案各自 set(int) "k"、get(bit) "k"，回傳每個 URI 的 CFGDB-001 range 起始行。
std::map<std::string, std::vector<int>> cfgdbLines(Analyzer& a) {
    std::map<std::string, std::vector<int>> r;
    for (auto& [uri, diags] : a.takeChangedDiagnostics())
        for (auto& d : diags)
            if (d.code == "CFGDB-001")
                r[uri].push_back(static_cast<int>(d.range.start.line));
    return r;
}

// 在 get 行（第 7 行，1 起算）行尾加 ignore。
std::string withIgnore(std::string text) {
    const std::string get = "\"k\", v));\n";
    size_t at = text.find(get);
    text.insert(at + get.size() - 1, " // darkfield: ignore CFGDB-001");
    return text;
}
} // namespace

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 兩個檔案各自的 get 各報一筆（有設定檔，兩種順序）",
          "[analyzer][lsp_diagnostics]") {
    for (auto order : {std::vector<std::string>{"p.sv", "q.sv"}, std::vector<std::string>{"q.sv", "p.sv"}}) {
        TempDir dir;
        dir.write(".darkfield.json", projectConfig(json(order)));
        dir.write("p.sv", mismatchFile("pp", "k"));
        dir.write("q.sv", mismatchFile("pq", "k"));
        Analyzer a(AnalyzerOptions{});
        initialize(a, dir);
        open(a, dir.uri("p.sv"), mismatchFile("pp", "k"));
        open(a, dir.uri("q.sv"), mismatchFile("pq", "k"));
        a.recompile();
        auto lines = cfgdbLines(a);
        REQUIRE(lines[dir.uri("p.sv")].size() == 1);
        REQUIRE(lines[dir.uri("q.sv")].size() == 1);
        CHECK(lines[dir.uri("p.sv")][0] == 6);
        CHECK(lines[dir.uri("q.sv")][0] == 6);
    }
}

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 兩個檔案各自的 get 各報一筆（無設定檔）",
          "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/p.sv", mismatchFile("pp", "k"));
    open(a, "file:///ws/q.sv", mismatchFile("pq", "k"));
    a.recompile();
    auto lines = cfgdbLines(a);
    REQUIRE(lines["file:///ws/p.sv"].size() == 1);
    REQUIRE(lines["file:///ws/q.sv"].size() == 1);
    CHECK(lines["file:///ws/p.sv"][0] == 6);
    CHECK(lines["file:///ws/q.sv"][0] == 6);
}

TEST_CASE("Analyzer: LSP 診斷——CFGDB-001 ignore 只壓自己那一檔，不壓別檔的 get",
          "[analyzer][lsp_diagnostics]") {
    for (bool ignoreInP : {true, false}) {
        TempDir dir;
        dir.write(".darkfield.json", projectConfig(json::array({"p.sv", "q.sv"})));
        const std::string pText = ignoreInP ? withIgnore(mismatchFile("pp", "k")) : mismatchFile("pp", "k");
        const std::string qText = ignoreInP ? mismatchFile("pq", "k") : withIgnore(mismatchFile("pq", "k"));
        dir.write("p.sv", pText);
        dir.write("q.sv", qText);
        Analyzer a(AnalyzerOptions{});
        initialize(a, dir);
        open(a, dir.uri("p.sv"), pText);
        open(a, dir.uri("q.sv"), qText);
        a.recompile();
        auto lines = cfgdbLines(a);
        CHECK(lines[dir.uri("p.sv")].size() == (ignoreInP ? 0u : 1u));
        CHECK(lines[dir.uri("q.sv")].size() == (ignoreInP ? 1u : 0u));
    }
}

namespace {
// 決策 71 測試用：b.sv 被 a_pkg.sv include，同時自己也是根檔案（兩個 BufferID、共用一份 FileData）。
// a_pkg.sv 的路徑排序在 b.sv 前面（同 :812 那條測試的要求）。
std::string includerOfB() { return "`include \"b.sv\"\n" + selfContained("pa", "a_key"); }
} // namespace

TEST_CASE("Analyzer: LSP 診斷——決策 71：include 又當根檔案的 CFGDB-001 只報一筆（有設定檔）",
          "[analyzer][lsp_diagnostics][dedupe]") {
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"a_pkg.sv", "b.sv"})));
    dir.write("a_pkg.sv", includerOfB());
    dir.write("b.sv", mismatchFile("pb", "k"));
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("a_pkg.sv"), includerOfB());
    open(a, dir.uri("b.sv"), mismatchFile("pb", "k"));
    a.recompile();
    auto lines = cfgdbLines(a);
    REQUIRE(lines[dir.uri("b.sv")].size() == 1);
    CHECK(lines[dir.uri("b.sv")][0] == 6);
}

TEST_CASE("Analyzer: LSP 診斷——決策 71：include 又當根檔案的 CFGDB-001 只報一筆（無設定檔）",
          "[analyzer][lsp_diagnostics][dedupe]") {
    TempDir dir;
    dir.write("a_pkg.sv", includerOfB());
    dir.write("b.sv", mismatchFile("pb", "k"));
    Analyzer a(uvmOptions());
    open(a, dir.uri("a_pkg.sv"), includerOfB());
    open(a, dir.uri("b.sv"), mismatchFile("pb", "k"));
    a.recompile();
    auto lines = cfgdbLines(a);
    REQUIRE(lines[dir.uri("b.sv")].size() == 1);
    CHECK(lines[dir.uri("b.sv")][0] == 6);
}

TEST_CASE("Analyzer: LSP 診斷——決策 71：include 又當根檔案，ignore 兩份都壓掉",
          "[analyzer][lsp_diagnostics][dedupe]") {
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"a_pkg.sv", "b.sv"})));
    const std::string bText = withIgnore(mismatchFile("pb", "k"));
    dir.write("a_pkg.sv", includerOfB());
    dir.write("b.sv", bText);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("a_pkg.sv"), includerOfB());
    open(a, dir.uri("b.sv"), bText);
    a.recompile();
    auto lines = cfgdbLines(a);
    CHECK(lines[dir.uri("b.sv")].size() == 0);
}

TEST_CASE("Analyzer: LSP 診斷——決策 71：include 又當根檔案的 CFGDB-004 / 005 各只報一筆",
          "[analyzer][lsp_diagnostics][dedupe]") {
    const std::string bText =
        "package pb;\n  import uvm_pkg::*;\n  class c;\n    function void f();\n"
        "      int n;\n"
        "      uvm_config_db#(int)::set(null, \"\", \"cfg_*\", n);\n"
        "      void'(uvm_config_db#(int)::get(null, \"agent*\", \"plain\", n));\n"
        "    endfunction\n  endclass\nendpackage\n";
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"a_pkg.sv", "b.sv"})));
    dir.write("a_pkg.sv", includerOfB());
    dir.write("b.sv", bText);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    open(a, dir.uri("a_pkg.sv"), includerOfB());
    open(a, dir.uri("b.sv"), bText);
    a.recompile();
    std::map<std::string, int> counts;
    for (auto& [uri, diags] : a.takeChangedDiagnostics())
        if (uri == dir.uri("b.sv"))
            for (auto& d : diags)
                ++counts[d.code];
    CHECK(counts["CFGDB-004"] == 1);
    CHECK(counts["CFGDB-005"] == 1);
}

TEST_CASE("Analyzer: LSP 診斷——沒改東西第二次 recompile 回空（變動偵測）", "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m.sv", mismatchFile("pm2"));
    a.recompile();
    REQUIRE(a.takeChangedDiagnostics().size() == 1);
    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——改成沒有問題的內容回該 URI 與空陣列", "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m.sv", mismatchFile("pm3"));
    a.recompile();
    REQUIRE(a.takeChangedDiagnostics().size() == 1);

    replaceAll(a, "file:///ws/m.sv", noMismatchFile("pm3"), 2);
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    CHECK(changed[0].second.empty());
}

TEST_CASE("Analyzer: LSP 診斷——didClose 回該 URI 與空陣列，之後不再出現", "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m.sv", mismatchFile("pm4"));
    a.recompile();
    REQUIRE(a.takeChangedDiagnostics().size() == 1);

    CHECK(a.handle(notification("df/didClose", {{"textDocument", {{"uri", "file:///ws/m.sv"}}}}))
              .empty());
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    CHECK(changed[0].second.empty());

    // 之後不再出現：文件已關閉，下一輪 recompile 也不會再算出它，沒有變動可回報。
    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——didOpen 後第一次編譯即使沒有診斷也回報一次空清單，第二次不再回報",
          "[analyzer][lsp_diagnostics]") {
    // 分析程序重啟後 lspDiagsSent_ 是空的；沒有這一次強制回報，代理端（Router D4）
    // 不會清掉 client 上重啟前留下的舊診斷。
    Analyzer a(uvmOptions());
    open(a, "file:///ws/clean.sv", noMismatchFile("pm_open_clean"));
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/clean.sv");
    CHECK(changed[0].second.empty());

    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——兩份文件各有問題，只有一份改動時只回那一份",
          "[analyzer][lsp_diagnostics]") {
    // field 名稱不同：寫這條時 CFGDB-001 以 (field, get 型別) 全域去重，同名會被折成一筆。
    // 2026-11-05 起（決策 70）同名也各報一筆，換名保留但已不是必要（見 mismatchFile 的註解）。
    Analyzer a(uvmOptions());
    open(a, "file:///ws/m1.sv", mismatchFile("pm5a", "cfg_key_1"));
    open(a, "file:///ws/m2.sv", mismatchFile("pm5b", "cfg_key_2"));
    a.recompile();
    REQUIRE(a.takeChangedDiagnostics().size() == 2);

    replaceAll(a, "file:///ws/m1.sv", noMismatchFile("pm5a", "cfg_key_1"), 2);
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m1.sv");
    CHECK(changed[0].second.empty());
}

TEST_CASE("Analyzer: LSP 診斷——broken 沿用上一輪，第一次就壞則回報一次空清單", "[analyzer][lsp_diagnostics]") {
    // 第一次就壞：沒有上一輪可沿用，診斷是空的。didOpen 排了強制回報，所以第一次仍回報
    // 該 uri 與空清單（重啟後清掉 client 上的舊診斷用）；第二次沒有變動，不再回報。
    {
        Analyzer a(uvmOptions());
        open(a, "file:///ws/broken1.sv", brokenGetFile("pb1"));
        a.recompile();
        auto changed = a.takeChangedDiagnostics();
        REQUIRE(changed.size() == 1);
        CHECK(changed[0].first == "file:///ws/broken1.sv");
        CHECK(changed[0].second.empty());
        a.recompile();
        CHECK(a.takeChangedDiagnostics().empty());
    }

    // 先有一輪好的（真陽性），接著打到一半：沿用上一輪，不是空的
    // ——taken 之後跟上次送出的一樣，沒有變動可回報。
    {
        Analyzer a(uvmOptions());
        open(a, "file:///ws/broken2.sv", mismatchFile("pb2"));
        a.recompile();
        REQUIRE(a.takeChangedDiagnostics().size() == 1);

        replaceAll(a, "file:///ws/broken2.sv", brokenGetFile("pb2"), 2);
        a.recompile();
        CHECK(a.takeChangedDiagnostics().empty());
    }
}

TEST_CASE("Analyzer: LSP 診斷——開啟的 include 檔打到一半，沿用上一輪的診斷", "[analyzer][include]") {
    // 第十輪冷讀 F2：開啟的 include 檔進 broken 後，診斷凍結沒有測試（電池 A53 全綠）。
    // 這條的編輯本身會讓 CFGDB-001 消失（拿掉 get 那行），所以沒有凍結的話診斷會變空。
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                        "    function void f();\n"
                        "      bit v;\n"
                        "`include \"inc.svh\"\n"
                        "    endfunction\n  endclass\nendpackage\n");
    const std::string setLine = "      uvm_config_db#(int)::set(null, \"*\", \"cfg_inc\", 1);\n";
    const std::string getLine = "      void'(uvm_config_db#(bit)::get(this, \"\", \"cfg_inc\", v));\n";
    dir.write("inc.svh", setLine);

    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    std::string uri = dir.uri("inc.svh");
    auto diagsOf = [&](const std::string& u) {
        auto changed = a.takeChangedDiagnostics();
        decltype(changed[0].second) out;
        for (auto& [k, v] : changed)
            if (k == u) out = v;
        return out;
    };
    open(a, uri, setLine + getLine);
    a.recompile();
    auto first = diagsOf(uri);
    REQUIRE(first.size() == 1);
    REQUIRE(first[0].code == "CFGDB-001");

    // 打到一半：get 那行拿掉（沒有凍結的話 CFGDB-001 會消失），同時留下未結尾的字串。
    replaceAll(a, uri, setLine + "      $display(\"oops\n", 2);
    a.recompile();
    // 沿用上一輪：跟上次送出的一樣，沒有變動可回報；若診斷變空，inc.svh 會出現在變動清單裡。
    // 直接檢查變動清單不含 inc.svh（diagsOf 找不到 uri 也回空，分不出「沒變動」和「變成空」）。
    {
        auto changed = a.takeChangedDiagnostics();
        bool sawInc = false;
        for (auto& [k, v] : changed)
            if (k == uri) sawInc = true;
        CHECK_FALSE(sawInc);
    }

    // 語法修好、仍沒有 get：凍結解除，診斷變空（證明「消失」在沒錯誤時真的會發生）。
    replaceAll(a, uri, setLine, 3);
    a.recompile();
    auto cleared = a.takeChangedDiagnostics();
    bool sawEmpty = false;
    for (auto& [k, v] : cleared)
        if (k == uri && v.empty()) sawEmpty = true;
    CHECK(sawEmpty);
}

TEST_CASE("Analyzer: LSP 診斷—— .darkfield.json 列了但沒開啟的檔案有問題不出現",
          "[analyzer][lsp_diagnostics]") {
    TempDir dir;
    std::string uvm = DARKFIELD_UVM_SRC_DIR;
    dir.write(".darkfield.json", json{{"files", json::array({"top.sv"})},
                                      {"libraryFiles", json::array({uvm + "/uvm_pkg.sv"})},
                                      {"includeDirs", json::array({uvm})}}
                                     .dump());
    dir.write("top.sv", mismatchFile("pm7"));

    Analyzer a(AnalyzerOptions{});
    auto out = a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
    REQUIRE(out.size() == 1);
    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——beforeCompile 丟例外回空，且之前的內容不變",
          "[analyzer][lsp_diagnostics]") {
    AnalyzerOptions options = uvmOptions();
    bool shouldThrow = false;
    options.beforeCompile = [&shouldThrow] {
        if (shouldThrow)
            throw std::runtime_error("注入的編譯失敗");
    };
    Analyzer a(options);
    open(a, "file:///ws/m.sv", mismatchFile("pm8"));
    a.recompile();
    REQUIRE(a.takeChangedDiagnostics().size() == 1); // 消耗掉這一輪，lspDiagsSent_ 記住它

    shouldThrow = true;
    replaceAll(a, "file:///ws/m.sv", noMismatchFile("pm8"), 2);
    CHECK_THROWS_AS(a.recompile(), std::runtime_error);
    // lspDiags_ 沒換：跟上次送出的一樣，沒有變動可回報——若換了（不論換成新內容或清空），
    // 這裡都會不是空的。
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——didOpen 後第一次編譯就丟例外，不回報；成功編譯後才回報（有診斷）",
          "[analyzer][lsp_diagnostics]") {
    AnalyzerOptions options = uvmOptions();
    bool shouldThrow = true;
    options.beforeCompile = [&shouldThrow] {
        if (shouldThrow)
            throw std::runtime_error("注入的編譯失敗");
    };
    Analyzer a(options);
    open(a, "file:///ws/m.sv", mismatchFile("pf1a"));
    CHECK_THROWS_AS(a.recompile(), std::runtime_error);
    CHECK(a.takeChangedDiagnostics().empty()); // 沒編成功，不能把 didOpen 當成「空」回報

    shouldThrow = false;
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    REQUIRE(changed[0].second.size() == 1);
    CHECK(changed[0].second[0].code == "CFGDB-001");
}

TEST_CASE("Analyzer: LSP 診斷——didOpen 後第一次編譯就丟例外，不回報；成功編譯後回報一次空清單",
          "[analyzer][lsp_diagnostics]") {
    AnalyzerOptions options = uvmOptions();
    bool shouldThrow = true;
    options.beforeCompile = [&shouldThrow] {
        if (shouldThrow)
            throw std::runtime_error("注入的編譯失敗");
    };
    Analyzer a(options);
    open(a, "file:///ws/m.sv", noMismatchFile("pf1b"));
    CHECK_THROWS_AS(a.recompile(), std::runtime_error);
    CHECK(a.takeChangedDiagnostics().empty());

    shouldThrow = false;
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    CHECK(changed[0].second.empty());
    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——編譯快照之後才到的 didOpen，這輪不回報，下一輪編譯後才回報",
          "[analyzer][lsp_diagnostics]") {
    AnalyzerOptions options = uvmOptions();
    Analyzer* self = nullptr;
    bool injectOnce = false;
    options.beforeCompile = [&] {
        if (!injectOnce)
            return;
        injectOnce = false;
        // 快照已拍完、docsMutex_ 已放掉：這份 didOpen 不在這一輪的快照裡。
        open(*self, "file:///ws/late.sv", noMismatchFile("pf3late"));
    };
    Analyzer a(options);
    self = &a;
    open(a, "file:///ws/m.sv", noMismatchFile("pf3m"));
    injectOnce = true;
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    for (const auto& [uri, diags] : changed)
        CHECK(uri != "file:///ws/late.sv");

    a.recompile();
    changed = a.takeChangedDiagnostics();
    bool seen = false;
    for (const auto& [uri, diags] : changed)
        if (uri == "file:///ws/late.sv") {
            seen = true;
            CHECK(diags.empty());
        }
    CHECK(seen);
}

TEST_CASE("Analyzer: LSP 診斷——didOpen 還沒等到成功編譯就 didClose，之後不再回報第二次空清單",
          "[analyzer][lsp_diagnostics]") {
    // didClose 要把 didOpen 排的強制回報一起移除；沒移除的話，下一次成功編譯會替已關閉的
    // 文件再推一次空清單。
    AnalyzerOptions options = uvmOptions();
    bool shouldThrow = true;
    options.beforeCompile = [&shouldThrow] {
        if (shouldThrow)
            throw std::runtime_error("注入的編譯失敗");
    };
    Analyzer a(options);
    open(a, "file:///ws/m.sv", noMismatchFile("pf5"));
    CHECK_THROWS_AS(a.recompile(), std::runtime_error);
    CHECK(a.takeChangedDiagnostics().empty());

    CHECK(a.handle(notification("df/didClose", {{"textDocument", {{"uri", "file:///ws/m.sv"}}}}))
              .empty());
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == "file:///ws/m.sv");
    CHECK(changed[0].second.empty());

    shouldThrow = false;
    a.recompile();
    CHECK(a.takeChangedDiagnostics().empty());
}

TEST_CASE("Analyzer: LSP 診斷——沒套用的 didOpen（text 不是字串）不排強制回報",
          "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    a.handle(notification("df/didOpen", {{"textDocument",
                                           {{"uri", "file:///ws/bad.sv"}, {"languageId", "systemverilog"},
                                            {"version", 1}, {"text", 42}}}}));
    a.recompile();
    for (const auto& [uri, diags] : a.takeChangedDiagnostics())
        CHECK(uri != "file:///ws/bad.sv");
}

TEST_CASE("Analyzer: LSP 診斷——文件路徑經過 symlink 時仍然送得到該 URI",
          "[analyzer][lsp_diagnostics]") {
    // reviewer F2：對照 701 行「同檔補回——文件路徑經過 symlink 時仍然補得回來」——
    // 那條守的是 index_／ConfigDbKeyIndex，這條守 lspDiags_／uriByPath 這條新查表路徑。
    // 8 條既有 lsp_diagnostics 測試都用假造、不存在的 file:///ws/*.sv 路徑，
    // weakly_canonical 對不存在的路徑幾乎是無操作，測不出兩處呼叫端（normalName()／
    // snapshotLspDiagnostics）分岔的情形。macOS 的 /var 是 /private/var 的 symlink。
    TempDir dir;
    std::filesystem::path link = dir.path.string() + "-link";
    std::filesystem::create_directory_symlink(dir.path, link);
    struct RemoveLink {
        std::filesystem::path p;
        ~RemoveLink() { std::error_code ec; std::filesystem::remove(p, ec); }
    } removeLink{link};

    Analyzer a(uvmOptions());
    std::string uri = "file://" + (link / "m.sv").string();
    dir.write("m.sv", mismatchFile("pm9"));
    open(a, uri, mismatchFile("pm9"));
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].first == uri);
    REQUIRE(changed[0].second.size() == 1);
    CHECK(changed[0].second[0].code == "CFGDB-001");
}

// ---------------------------------------------------------------------------
// 抑制機制接上 LSP 診斷（設計稿 08 §2.1、09 §3.2；C1）
// ---------------------------------------------------------------------------

namespace {
bool anyDiagnosticHasCode(
    const std::vector<std::pair<std::string, std::vector<LspDiagnostic>>>& changed,
    const std::string& code) {
    for (const auto& [uri, diags] : changed)
        for (const auto& d : diags)
            if (d.code == code)
                return true;
    return false;
}
} // namespace

TEST_CASE("Analyzer: LSP 診斷—— .darkfield.json 的 disabledChecks 壓掉該碼",
          "[analyzer][lsp_diagnostics]") {
    TempDir dir;
    std::string uvm = DARKFIELD_UVM_SRC_DIR;
    dir.write(".darkfield.json", json{{"files", json::array({"m.sv"})},
                                      {"libraryFiles", json::array({uvm + "/uvm_pkg.sv"})},
                                      {"includeDirs", json::array({uvm})},
                                      {"disabledChecks", json::array({"CFGDB-001"})}}
                                     .dump());
    Analyzer a(AnalyzerOptions{}); // 沒有 uvmSourceDir：設定檔自己列 UVM
    auto out = a.handle(request(1, "df/initialize", {{"rootUri", "file://" + dir.path.string()}}));
    REQUIRE(out.size() == 1);
    CHECK(a.configError().empty());
    open(a, dir.uri("m.sv"), mismatchFile("pmSup1")); // 設定檔列了 m.sv，用編輯器裡的內容
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    CHECK_FALSE(anyDiagnosticHasCode(changed, "CFGDB-001"));
}

TEST_CASE("Analyzer: LSP 診斷——darkfield: ignore 同行註解壓掉該碼",
          "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    std::string text =
        "package pmSup2;\n"
        "  import uvm_pkg::*;\n"
        "  class drv_c extends uvm_component;\n"
        "    function void build();\n"
        "      bit v;\n"
        "      uvm_config_db#(int)::set(null, \"*\", \"cfg_key\", 1);\n"
        "      void'(uvm_config_db#(bit)::get(this, \"\", \"cfg_key\", v)); "
        "// darkfield: ignore CFGDB-001\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    open(a, "file:///ws/msup2.sv", text);
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    CHECK_FALSE(anyDiagnosticHasCode(changed, "CFGDB-001"));
}

TEST_CASE("Analyzer: LSP 診斷——darkfield: ignore 上一行整行註解壓掉該碼",
          "[analyzer][lsp_diagnostics]") {
    Analyzer a(uvmOptions());
    std::string text =
        "package pmSup3;\n"
        "  import uvm_pkg::*;\n"
        "  class drv_c extends uvm_component;\n"
        "    function void build();\n"
        "      bit v;\n"
        "      uvm_config_db#(int)::set(null, \"*\", \"cfg_key\", 1);\n"
        "      // darkfield: ignore\n"
        "      void'(uvm_config_db#(bit)::get(this, \"\", \"cfg_key\", v));\n"
        "    endfunction\n"
        "  endclass\n"
        "endpackage\n";
    open(a, "file:///ws/msup3.sv", text);
    a.recompile();
    auto changed = a.takeChangedDiagnostics();
    CHECK_FALSE(anyDiagnosticHasCode(changed, "CFGDB-001"));
}

// ---------------------------------------------------------------------------------------------
// 草案二 2a：白名單收窄測試（docs/log/2026-10-20.md 第 5 節「白名單收窄測試（Analyzer 層，2026-10-23）」）。
// UnknownDirective 只有「沒吃引數，或 ( 與 ) 都和未知巨集同 buffer 且未知巨集不是展開位置」才放行，
// 其餘（吞噬型、找不到對應 MacroUsageSyntax）判 broken：診斷凍結、被吞掉的 entry 補回。
// TEST_CASE 名稱的 T-ID 後面接全形冒號當結尾分隔：mutation 腳本用子字串比對，T-narrow-inc 是 T-narrow-incopen 的前綴，
// T-narrow-noargs 是 T-narrow-noargs-arg 的前綴。
// ---------------------------------------------------------------------------------------------

namespace {

// 開啟的 pkg.sv（透過 IncludeTransitionRig）：兩種狀態都保留 set(int) "k"（比照 transitionPkg），
// get(bit) "k" 靠 set(bit) "k" 配對，另有 set(int) "keep_me"。
// withSets 為假時拿掉 set(bit) "k" 與 set(int) "keep_me"：只剩 set(int) "k" 對 get(bit) "k"，
// 照常重算會出 CFGDB-001（型別不匹配）；keep_me 的 entry 消失，凍結時被補回。
// usage 放在 get 之後、set(bit) 之前；top 在 package 之前；tail 在 endpackage 之後。
std::string narrowPkg(const std::string& top, const std::string& usage, bool withSets,
                      const std::string& tail = "") {
    return top + "package pg;\n  import uvm_pkg::*;\n  class c extends uvm_component;\n"
                 "    function void f();\n"
                 "      bit v;\n"
                 "      uvm_config_db#(int)::set(null, \"*\", \"k\", 1);\n"
                 "      void'(uvm_config_db#(bit)::get(this, \"\", \"k\", v));\n" +
           usage +
           (withSets ? "      uvm_config_db#(bit)::set(null, \"*\", \"k\", 1);\n"
                       "      uvm_config_db#(int)::set(null, \"*\", \"keep_me\", 1);\n"
                     : "") +
           "    endfunction\n  endclass\nendpackage\n" + tail;
}

// 前置檢查用：把文字寫成實體檔後 fromFile（root 是 CompilationUnit，檔尾 trivia 走得到，同 Analyzer 的 fromBuffer）。
std::vector<slang::DiagCode> fileTreeErrors(const TempDir& dir, const std::string& text) {
    dir.write("tree.sv", text);
    slang::SourceManager sm; // 新的 SourceManager：預設的以路徑永久快取
    auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "tree.sv").string(), sm);
    std::vector<slang::DiagCode> codes;
    if (!tree)
        return codes;
    for (const slang::Diagnostic& d : tree.value()->diagnostics())
        if (d.isError())
            codes.push_back(d.code);
    return codes;
}

// 樹裡 error 恰好 n 筆、全是 UnknownDirective（否則判 broken 可能是別的 error 造成，測不到收窄條件）。
// n 是 UnknownDirective 的筆數（每個未知巨集使用處一筆；T-narrow-mixed 有兩筆同名的）。
void requireOnlyUnknownDirective(const std::vector<slang::DiagCode>& codes, size_t n = 1) {
    REQUIRE(codes.size() == n);
    for (auto code : codes)
        REQUIRE(code == slang::diag::UnknownDirective);
}

int narrowKeepCount(IncludeTransitionRig& rig) { return countField(rig.a.indexSnapshot(), "keep_me"); }

// 開啟的檔案，第一輪乾淨、第二輪 usage（與 top、tail）進來同時拿掉兩個 set。
// 判 broken：診斷凍結（沒有 CFGDB-001，step == 0 有判別力：放行時壞狀態會出 CFGDB-001）、keep_me 補回。
void expectBrokenOpen(const std::string& top, const std::string& usage, size_t unknownCount = 1) {
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    REQUIRE(narrowKeepCount(rig) == 1);
    const std::string bad = narrowPkg(top, usage, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad), unknownCount);
    CHECK(rig.step(bad) == 0);
    CHECK(narrowKeepCount(rig) == 1);
}

// 判放行：診斷照常重算（step >= 1：壞狀態是 set(int) "k" 對 get(bit) "k"，會出 CFGDB-001）、keep_me 不補回。
void expectPassOpen(const std::string& top, const std::string& usage, const std::string& tail = "") {
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    REQUIRE(narrowKeepCount(rig) == 1);
    const std::string bad = narrowPkg(top, usage, false, tail);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad));
    CHECK(rig.step(bad) >= 1);
    CHECK(narrowKeepCount(rig) == 0);
}

// T-narrow-macro、T-narrow-mixed 共用：物件式包裝巨集 W 的本體以未知巨集結尾，使用處 W 後接 (x)，( 被吞。
const std::string kNarrowDefW = "`define W foo `UNKNOWN_M\n";
const std::string kNarrowSwallow = "      `W (x);\n";
// 同檔一般寫法的 UnknownDirective：( 與 ) 同 buffer、不是展開位置、吃了引數 → 放行。
const std::string kNarrowPlain = "      `UNKNOWN_M(\"a\");\n";

// 具名常數（T-narrow-gap 與探針 SECTION「已知缺口：`timescale…」字面相同，手工 mutation 的目標字串要帶常數名稱）。
const std::string kNarrowGapTimescaleLine = "`timescale `UNKNOWN_M 1ns / 1ps\n";
const std::string kNarrowGapGetType = "longint";

} // namespace

TEST_CASE("Analyzer: T-narrow-macro：包裝巨集本體以未知巨集結尾、使用處接 (x)，吞噬，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // T-edge 變體 1 的寫法放進開啟的檔案。守收窄條件對吞噬型的判斷（M2g、M2g-2；M2e 單獨不紅，被 ( 與 ) 同 buffer 擋下）。
    expectBrokenOpen(kNarrowDefW, kNarrowSwallow);
}

TEST_CASE("Analyzer: T-narrow-inc：include 檔以未知巨集結尾、includer 下一個 token 是 (x)，吞噬，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // T-edge 變體 2：include 檔與 includer 都是實體檔。get(bit) 靠 inc.svh 的 set(bit) 配對；
    // 第二步拿掉那行 include、改 include w.svh（以 `foo `UNKNOWN_M` 結尾）後接 (x)。
    // 照常重算會出 CFGDB-001；判 broken 則凍結（M2g、M2g-2；M2f 加 M2m 同時做才單獨殺它）。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"w.svh\"\n    (x);\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"w.svh", "    foo `UNKNOWN_M\n"}});
    requireOnlyUnknownDirective(pkgTreeErrors(rig.dir, bad));
    CHECK(rig.step(bad) == 0);
}

TEST_CASE("Analyzer: T-narrow-ok：同檔一般寫法的未知巨集吃了引數，仍放行，不補回",
          "[analyzer][include][lsp_diagnostics]") {
    // `uvm_info("ID", "msg", UVM_LOW)：pkg.sv 沒有 `include "uvm_macros.svh"（巨集只在本棵樹內可見），未知名稱。
    // ( 與 ) 都同 buffer、不是展開位置，雖然吃了引數仍放行。守 M2h（吃了引數一律算吞噬型）。
    // T-row1、T-row6 也落在這條路徑；這條專門斷言「吃了引數仍放行」。
    expectPassOpen("", "      `uvm_info(\"ID\", \"msg\", UVM_LOW);\n");
}

TEST_CASE("Analyzer: T-narrow-body：可讀包裝巨集本體裡帶引數的未知巨集，展開位置，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 第 4 節「收窄的代價」本體類的固定測試。守 M2e（拿掉「不是展開位置」）。
    // 「不是展開位置」使用者 2026-11-02 決定保留（log 2026-11-01 第 12 節、設計稿 08 §2.3「不受影響」）。
    // 拿掉的話這條反轉成放行，而巨集本體裡的 `X(...) 打錯會從凍結改成照常重算。
    expectBrokenOpen("`define D(msg) `UNKNOWN_M(\"ID\", msg)\n", "      `D(\"hi\");\n");
}

TEST_CASE("Analyzer: T-narrow-arg：已知巨集的實際引數裡帶引數的未知巨集，展開位置，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 引數類的固定測試，理由同 T-narrow-body（冷讀 F2）。守 M2e。
    expectBrokenOpen("`define W(a) a\n", "      `W(`UNKNOWN_M(\"ID\", \"msg\"));\n");
}

TEST_CASE("Analyzer: T-narrow-open：本體以「未知巨集 (」結尾、使用處補 )，( 同 buffer 但 ) 被吃，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 探針的 OPEN 反例放進開啟的檔案（冷讀 F1）。「不是展開位置」與「) 同 buffer」都擋得下它，
    // 單一 mutation 殺不到，要 M2e 加 M2m 同時做。
    expectBrokenOpen("`define OPEN `UNKNOWN_M(\n", "      `OPEN \"ID\", \"msg\");\n");
}

TEST_CASE("Analyzer: T-narrow-incopen：include 檔以「未知巨集 (a,」結尾、includer 下一行 b);，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 兩個都是實體檔。( 同 buffer、不是展開位置，只有「) 同 buffer」擋得下（第九輪 #3）。守 M2m。
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"w.svh\"\n    b);\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"w.svh", "    foo `UNKNOWN_M(a,\n"}});
    requireOnlyUnknownDirective(pkgTreeErrors(rig.dir, bad));
    CHECK(rig.step(bad) == 0);
}

TEST_CASE("Analyzer: T-narrow-mixed：同一棵樹兩筆同名未知巨集，先放行再吞噬，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 守「以位置逐筆配對、任一筆吞噬就整棵 broken」（冷讀 F3）。
    expectBrokenOpen(kNarrowDefW, kNarrowPlain + kNarrowSwallow, 2);
}

TEST_CASE("Analyzer: T-narrow-mixed：同一棵樹兩筆同名未知巨集，先吞噬再放行，判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 兩種先後順序各測一次，同上。
    expectBrokenOpen(kNarrowDefW, kNarrowSwallow + kNarrowPlain, 2);
}

TEST_CASE("Analyzer: T-narrow-noargs：未知巨集沒吃引數、是展開位置，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // 巨集本體只有未知巨集，使用處接 ;（T-nested 的情況）。args == nullptr 優先於「不是展開位置」。
    expectPassOpen("`define N `UNKNOWN_M\n", "      `N;\n");
}

TEST_CASE("Analyzer: T-narrow-noargs-arg：已知巨集的實際引數裡沒吃引數的未知巨集，是展開位置，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // 引數類的放行對照，對應 T-narrow-arg（docs/log/2026-10-26.md 第 25 節 D、第 27 節實驗 1）。
    // T-narrow-noargs 的未知巨集在巨集本體，不是引數位置，守不到「沒吃引數就不看位置」的引數那半邊。
    // 守 M-arg（沒吃引數時改看 !isMacroArgLoc）：只有這條紅。
    expectPassOpen("`define W(a) a\n", "      `W(`UNKNOWN_M);\n");
}

TEST_CASE("Analyzer: T-narrow-pertree：兩棵樹各帶一筆該放行的未知巨集，兩棵都照常重算",
          "[analyzer][include][lsp_diagnostics]") {
    // 2a 冷讀 R6（docs/log/2026-10-26.md 第 7、8 節）。守「每棵樹各自走樹建表」：表若跨樹共用（NWF2），
    // 後走的那棵查的是先走那棵的位置，查不到 → 判 broken、凍結。兩棵都斷言，所以與樹的先後順序無關。
    // q.sv 把 package、key、keep 欄位都換名（log 2026-10-29 第 2、3、5 節）：
    // - key：實測不換名時，只有一個檔案出 CFGDB-001，另一個沒有診斷。對調 p、q 順序，沒診斷的檔案跟著換。
    //   「單位是 (field, 型別)」是讀碼推論。2026-11-05 起（決策 70）換名已不是必要：
    //   實測拿掉這條與 -blocked 的 key 換名，全部測試仍綠（log 2026-11-05 第 6 節 TN）。換名保留。
    // - keep：設計理由，沒有量過。分開才知道是哪一棵補回了。
    // - package：設計理由，沒有量過。讓兩個檔案的 package 不重名。實測只量過未 mutation、p、q 順序，拿掉換名仍綠。
    //   套 NWF2 時拿掉是否仍紅，沒有量過。
    auto renamed = [](std::string s) {
        for (auto [from, to] : {std::pair<std::string, std::string>{"package pg;", "package pq;"},
                                {"\"k\"", "\"k2\""},
                                {"keep_me", "keep_me2"}})
            for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
                s.replace(at, from.size(), to);
        return s;
    };
    const std::string pGood = narrowPkg("", "", true);
    const std::string qGood = renamed(pGood);
    const std::string pBad = narrowPkg("", kNarrowPlain, false);
    const std::string qBad = renamed(pBad);

    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"p.sv", "q.sv"})));
    dir.write("p.sv", pGood);
    dir.write("q.sv", qGood);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string pUri = dir.uri("p.sv");
    const std::string qUri = dir.uri("q.sv");
    open(a, pUri, pGood);
    open(a, qUri, qGood);
    // 這一輪 takeChangedDiagnostics() 裡各檔案的 CFGDB-001 個數。
    auto cfgdb = [&] {
        std::map<std::string, int> n;
        for (auto& [k, v] : a.takeChangedDiagnostics())
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n[k];
        return n;
    };
    a.recompile();
    REQUIRE(cfgdb().empty()); // 好狀態：兩棵都配對
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);
    REQUIRE(countField(a.indexSnapshot(), "keep_me2") == 1);

    requireOnlyUnknownDirective(fileTreeErrors(dir, pBad));
    requireOnlyUnknownDirective(fileTreeErrors(dir, qBad));
    replaceAll(a, pUri, pBad, 2);
    replaceAll(a, qUri, qBad, 2);
    a.recompile();
    auto n = cfgdb();
    CHECK(n[pUri] >= 1);
    CHECK(n[qUri] >= 1);
    CHECK(countField(a.indexSnapshot(), "keep_me") == 0);
    CHECK(countField(a.indexSnapshot(), "keep_me2") == 0);
}

TEST_CASE("Analyzer: T-narrow-pertree-blocked：前一棵樹有被擋的未知巨集，後一棵乾淨的樹照常重算",
          "[analyzer][include][lsp_diagnostics]") {
    // 守 blockedUnknown 每棵樹各自重置：若跨樹殘留，p 之後的 q 會被一併判 broken、凍結、keep_me2 補不回。
    // p 是被擋型（kNarrowDefW 加 kNarrowSwallow，跨 buffer 展開），q 沒有 UnknownDirective、真的拿掉兩個 set。
    // 換名理由同 T-narrow-pertree。
    auto renamed = [](std::string s) {
        for (auto [from, to] : {std::pair<std::string, std::string>{"package pg;", "package pq;"},
                                {"\"k\"", "\"k2\""},
                                {"keep_me", "keep_me2"}})
            for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
                s.replace(at, from.size(), to);
        return s;
    };
    const std::string pGood = narrowPkg("", "", true);
    const std::string qGood = renamed(pGood);
    const std::string pBad = narrowPkg(kNarrowDefW, kNarrowSwallow, false);
    const std::string qBad = renamed(narrowPkg("", "", false));

    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"p.sv", "q.sv"})));
    dir.write("p.sv", pGood);
    dir.write("q.sv", qGood);
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string pUri = dir.uri("p.sv");
    const std::string qUri = dir.uri("q.sv");
    open(a, pUri, pGood);
    open(a, qUri, qGood);
    auto cfgdb = [&] {
        std::map<std::string, int> n;
        for (auto& [k, v] : a.takeChangedDiagnostics())
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n[k];
        return n;
    };
    a.recompile();
    REQUIRE(cfgdb().empty());
    REQUIRE(countField(a.indexSnapshot(), "keep_me") == 1);
    REQUIRE(countField(a.indexSnapshot(), "keep_me2") == 1);

    requireOnlyUnknownDirective(fileTreeErrors(dir, pBad));
    replaceAll(a, pUri, pBad, 2);
    replaceAll(a, qUri, qBad, 2);
    a.recompile();
    auto n = cfgdb();
    CHECK(n[pUri] == 0);  // p 判 broken，凍結，不重算
    CHECK(n[qUri] >= 1);  // q 照常重算
    CHECK(countField(a.indexSnapshot(), "keep_me") == 1);  // p 凍結：沒被刪
    CHECK(countField(a.indexSnapshot(), "keep_me2") == 0); // q 重算：被刪的 set 不補回
}

TEST_CASE("Analyzer: T-narrow-eof：檔尾的未知巨集 `UNKNOWN_M(1)，放行，不凍結不補回",
          "[analyzer][include][lsp_diagnostics]") {
    // 第十四輪 F2。第一輪乾淨（rig 建構式），第二輪在檔尾加 `UNKNOWN_M(1)，同時拿掉兩個 set（會改變診斷）。
    // 單輪分不出 broken 與放行。守「走樹走到 EndOfFile 的 trivia」（M2i-walk）。
    expectPassOpen("", "", "`UNKNOWN_M(1)\n");
}

TEST_CASE("Analyzer: T-narrow-skipped：被跳過的 qualifier 上的未知巨集，放行，不凍結不補回",
          "[analyzer][include][lsp_diagnostics]") {
    // 第十四輪 F1。寫法同探針的 qualifier SECTION（`UNKNOWN_M(1) 換行接 protected function void f();），
    // 兩輪做法比照 T-narrow-eof。前置斷言（在 helper）：樹裡唯一的 error 是 UnknownDirective，
    // protected 只是 warning。守「走樹下探 SkippedTokens」（M2i-skip）。
    expectPassOpen("`UNKNOWN_M(1)\nprotected function void f();\nendfunction\n", "");
}

TEST_CASE("Analyzer: T-narrow-skipped-after：被跳過的 qualifier 後面的未知巨集，放行，不凍結不補回",
          "[analyzer][include][lsp_diagnostics]") {
    // 2a 冷讀 F1。local 被跳過，成為 function 的 trivia 裡的 SkippedTokens，未知巨集在它後面、同一個 token 的
    // trivia 裡。守「下探 SkippedTokens 之後繼續處理同一個 token 其餘的 trivia」（Analyzer.cpp 收集器的
    // continue 改成 return 或 break 時，這筆找不到 → broken）。探針 SECTION「被跳過的 qualifier 後面」的 Analyzer 層版本。
    expectPassOpen("local `UNKNOWN_M(1) function void f();\nendfunction\n", "");
}

TEST_CASE("Analyzer: T-narrow-gap：`timescale 運算元前的未知巨集（走樹找不到），判 broken，includer 凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 第十六輪 #10。三步比照「include 檔名打到一半變成讀不到時，includer 凍結，不出假診斷」。
    // 第二步 top 加一行 `timescale `UNKNOWN_M 1ns / 1ps（樹裡唯一的 error 是 UnknownDirective，
    // 但 Analyzer 層找不到對應 MacroUsageSyntax），同時把 get 型別改 longint（會產生 CFGDB-001）。
    // 第三步拿掉 timescale 行、保留 longint，是對照：證明第二步的編輯真的會產生診斷，凍結不是空洞通過。
    // 守 M2i（找不到對應 MacroUsageSyntax 時算白名單內）。
    // 前置斷言與三步都用 CHECK，不呼叫內部是 REQUIRE 的 helper，同一次執行才看得到「第二步紅、第三步綠」的分布。
    const std::string inc = "`include \"inc.svh\"\n";
    IncludeTransitionRig rig(transitionPkg("", inc), {{"inc.svh", kIncSet}});
    const std::string step2 = transitionPkg(kNarrowGapTimescaleLine, inc, kNarrowGapGetType);
    CHECK(pkgTreeErrors(rig.dir, step2) == std::vector<slang::DiagCode>{slang::diag::UnknownDirective});
    CHECK(rig.step(step2) == 0);
    CHECK(rig.step(transitionPkg("", inc, kNarrowGapGetType)) >= 1);
}

TEST_CASE("Analyzer: T-coexist：UnknownDirective 與吞噬型錯誤同時存在時，仍判 broken",
          "[analyzer][include][lsp_diagnostics]") {
    // 同檔一筆放行型 UnknownDirective，加上 `W(1 未結尾（白名單外的吞噬型 error）。
    // 錯誤實作若因 UnknownDirective 放行就整棵放行，會出 CFGDB-001 且 keep_me 補不回。
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    REQUIRE(narrowKeepCount(rig) == 1);
    const std::string bad = narrowPkg("`define W(a, b) a\n", kNarrowPlain + "      `W(1\n", false);
    auto codes = fileTreeErrors(rig.dir, bad);
    REQUIRE(codes.size() >= 2);
    REQUIRE(std::find(codes.begin(), codes.end(), slang::diag::UnknownDirective) != codes.end());
    CHECK(rig.step(bad) == 0);
    CHECK(narrowKeepCount(rig) == 1);
}

// ---------------------------------------------------------------------------------------------
// 草案二 2b：UnknownDirective 分格計數（docs/log/2026-10-20.md 第 3 節實作順序第 2 步、docs/log/2026-10-23.md 接手點 2b）。
// 八格依序：找不到、正確擋下、跨buffer展開、無法分辨、本體類、引數類、放行沒吃引數、放行同buffer。
// 只數「沒有其他白名單外 error」的樹裡的 UnknownDirective，每次 recompile 歸零。
// 情境的 SV 原文沿用 T-narrow-*。TEST_CASE 名稱的 T-ID 後面接全形冒號當結尾分隔（理由同上）。
// ---------------------------------------------------------------------------------------------

namespace {

// 八格各自的筆數 → 預期的完整一行（格式逐字固定）。
std::string cellsLine(const std::array<int, 8>& n) {
    return "UnknownDirective 分格：找不到=" + std::to_string(n[0]) + " 正確擋下=" + std::to_string(n[1]) +
           " 跨buffer展開=" + std::to_string(n[2]) + " 無法分辨=" + std::to_string(n[3]) +
           " 本體類=" + std::to_string(n[4]) + " 引數類=" + std::to_string(n[5]) +
           " 放行沒吃引數=" + std::to_string(n[6]) + " 放行同buffer=" + std::to_string(n[7]);
}

// 開啟的 pkg.sv 第二步改成 narrowPkg(top, usage, false)，回傳這一輪的分格行。
std::optional<std::string> cellsAfterOpen(const std::string& top, const std::string& usage) {
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    rig.step(narrowPkg(top, usage, false));
    return rig.a.unknownDirectiveCellsLine();
}

// 預設的 AnalyzerOptions 之外，兩個檔案各一棵樹的設定。
struct TwoTreeRig {
    TempDir dir;
    Analyzer a{AnalyzerOptions{}};
    TwoTreeRig(const std::string& p, const std::string& q) {
        dir.write(".darkfield.json", projectConfig(json::array({"p.sv", "q.sv"})));
        dir.write("p.sv", p);
        dir.write("q.sv", q);
        initialize(a, dir);
        open(a, dir.uri("p.sv"), p);
        open(a, dir.uri("q.sv"), q);
        a.recompile();
    }
};

} // namespace

TEST_CASE("Analyzer: T-cells-notfound：`timescale 運算元前的未知巨集走樹找不到，計入找不到",
          "[analyzer]") {
    const std::string inc = "`include \"inc.svh\"\n";
    IncludeTransitionRig rig(transitionPkg("", inc), {{"inc.svh", kIncSet}});
    rig.step(transitionPkg(kNarrowGapTimescaleLine, inc, kNarrowGapGetType));
    CHECK(rig.a.unknownDirectiveCellsLine() == cellsLine({1, 0, 0, 0, 0, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-blocked：include 檔以未知巨集結尾、includer 下一個 token 是 (x)，計入正確擋下",
          "[analyzer]") {
    const std::string good = transitionPkg("", "`include \"inc.svh\"\n");
    const std::string bad = transitionPkg("", "`include \"w.svh\"\n    (x);\n");
    IncludeTransitionRig rig(good, {{"inc.svh", kIncSet}, {"w.svh", "    foo `UNKNOWN_M\n"}});
    rig.step(bad);
    CHECK(rig.a.unknownDirectiveCellsLine() == cellsLine({0, 1, 0, 0, 0, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-crossbuffer：包裝巨集本體以未知巨集結尾、使用處接 (x)，計入跨buffer展開",
          "[analyzer]") {
    CHECK(cellsAfterOpen(kNarrowDefW, kNarrowSwallow) == cellsLine({0, 0, 1, 0, 0, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-indistinguishable：本體以「未知巨集 (」結尾、使用處補 )，計入無法分辨",
          "[analyzer]") {
    CHECK(cellsAfterOpen("`define OPEN `UNKNOWN_M(\n", "      `OPEN \"ID\", \"msg\");\n") ==
          cellsLine({0, 0, 0, 1, 0, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-body：包裝巨集本體裡帶引數的未知巨集，計入本體類", "[analyzer]") {
    CHECK(cellsAfterOpen("`define D(msg) `UNKNOWN_M(\"ID\", msg)\n", "      `D(\"hi\");\n") ==
          cellsLine({0, 0, 0, 0, 1, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-arg：已知巨集的實際引數裡帶引數的未知巨集，計入引數類", "[analyzer]") {
    CHECK(cellsAfterOpen("`define W(a) a\n", "      `W(`UNKNOWN_M(\"ID\", \"msg\"));\n") ==
          cellsLine({0, 0, 0, 0, 0, 1, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-passnoargs：未知巨集沒吃引數，計入放行沒吃引數", "[analyzer]") {
    CHECK(cellsAfterOpen("`define N `UNKNOWN_M\n", "      `N;\n") == cellsLine({0, 0, 0, 0, 0, 0, 1, 0}));
}

TEST_CASE("Analyzer: T-cells-passsame：同檔一般寫法吃了引數，計入放行同buffer", "[analyzer]") {
    CHECK(cellsAfterOpen("", kNarrowPlain) == cellsLine({0, 0, 0, 0, 0, 0, 0, 1}));
}

TEST_CASE("Analyzer: T-cells-none：沒有 UnknownDirective，回 nullopt", "[analyzer]") {
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    CHECK_FALSE(rig.a.unknownDirectiveCellsLine().has_value());
    rig.step(narrowPkg("", "", false));
    CHECK_FALSE(rig.a.unknownDirectiveCellsLine().has_value());
}

TEST_CASE("Analyzer: T-cells-othererror：樹裡另有白名單外 error，該樹的 UnknownDirective 不計入",
          "[analyzer]") {
    // 同 T-coexist：一筆放行型 UnknownDirective 加 `W(1 未結尾（ExpectedToken）。
    const std::string top = "`define W(a, b) a\n";
    const std::string usage = kNarrowPlain;
    const std::string bad = usage + "      `W(1\n";
    // 前置檢查一：拿掉 `W(1，同 usage 的放行型 UnknownDirective 有被計入。
    REQUIRE(cellsAfterOpen(top, usage) == cellsLine({0, 0, 0, 0, 0, 0, 0, 1}));
    // 前置檢查二：被測的那份文字裡確實同時有 UnknownDirective 與別的 error（不是只剩 error）。
    TempDir dir;
    auto codes = fileTreeErrors(dir, narrowPkg(top, bad, false));
    REQUIRE(std::find(codes.begin(), codes.end(), slang::diag::UnknownDirective) != codes.end());
    REQUIRE(std::any_of(codes.begin(), codes.end(), [](auto c) { return c != slang::diag::UnknownDirective; }));
    CHECK_FALSE(cellsAfterOpen(top, bad).has_value());
}

TEST_CASE("Analyzer: T-cells-twoblocked：同一棵樹兩筆被擋的 UnknownDirective，該格是 2（不 break）",
          "[analyzer]") {
    CHECK(cellsAfterOpen(kNarrowDefW, kNarrowSwallow + kNarrowSwallow) ==
          cellsLine({0, 0, 2, 0, 0, 0, 0, 0}));
}

TEST_CASE("Analyzer: T-cells-reset：連續 recompile 兩次，第二次的計數不累加", "[analyzer]") {
    IncludeTransitionRig rig(narrowPkg("", "", true), {});
    rig.step(narrowPkg("", kNarrowPlain, false));
    REQUIRE(rig.a.unknownDirectiveCellsLine() == cellsLine({0, 0, 0, 0, 0, 0, 0, 1}));
    rig.step(narrowPkg("", kNarrowPlain + "\n", false));
    CHECK(rig.a.unknownDirectiveCellsLine() == cellsLine({0, 0, 0, 0, 0, 0, 0, 1}));
    rig.step(narrowPkg("", "", false)); // 之後沒有 UnknownDirective → 歸零回 nullopt
    CHECK_FALSE(rig.a.unknownDirectiveCellsLine().has_value());
}

TEST_CASE("Analyzer: T-cells-twotrees：兩棵樹各一筆，計數是兩棵的和", "[analyzer]") {
    auto renamePkg = [](std::string q) {
        for (size_t at = q.find("package pg;"); at != std::string::npos; at = q.find("package pg;"))
            q.replace(at, 11, "package pq;");
        return q;
    };
    SECTION("落在不同格") {
        const std::string p = narrowPkg("", kNarrowPlain, true);
        const std::string q = renamePkg(narrowPkg("`define N `UNKNOWN_M\n", "      `N;\n", true));
        TwoTreeRig rig(p, q);
        CHECK(rig.a.unknownDirectiveCellsLine() == cellsLine({0, 0, 0, 0, 0, 0, 1, 1}));
    }
    SECTION("落在同一格，該格是 2（加總不是取最大值）") {
        const std::string p = narrowPkg("", kNarrowPlain, true);
        const std::string q = renamePkg(p);
        TwoTreeRig rig(p, q);
        CHECK(rig.a.unknownDirectiveCellsLine() == cellsLine({0, 0, 0, 0, 0, 0, 0, 2}));
    }
}

TEST_CASE("Analyzer: T-cells-blockedfirst：被擋的 UnknownDirective 在前、白名單外 error 在後，該樹不計入",
          "[analyzer]") {
    // 順序與 T-cells-othererror 相同（UnknownDirective 在前、其他 error 在後），差在 UnknownDirective 是被擋型。
    // 被擋型若又 break（NC1），後面的 `V(1 看不到，這棵樹會被計入；放行型本來就不 break，打不到這條。
    const std::string top = kNarrowDefW + "`define V(a, b) a\n";
    const std::string usage = kNarrowSwallow;
    const std::string bad = usage + "      `V(1\n";
    // 前置檢查一：拿掉後面的 error，同 usage 的被擋型 UnknownDirective 有被計入（跨buffer展開=1）。
    REQUIRE(cellsAfterOpen(top, usage) == cellsLine({0, 0, 1, 0, 0, 0, 0, 0}));
    // 前置檢查二：被測的那份文字裡確實同時有 UnknownDirective 與別的 error（不是只剩 error）。
    TempDir dir;
    auto codes = fileTreeErrors(dir, narrowPkg(top, bad, false));
    REQUIRE(std::find(codes.begin(), codes.end(), slang::diag::UnknownDirective) != codes.end());
    REQUIRE(std::any_of(codes.begin(), codes.end(), [](auto c) { return c != slang::diag::UnknownDirective; }));
    CHECK_FALSE(cellsAfterOpen(top, bad).has_value());
}

TEST_CASE("darkfield-analyzer: T-cells-stderr：分析程序編譯完成後在 stderr 印分格行",
          "[analyzer][integration][lsp_diagnostics]") {
    // analyzer_main 印分格行這一步，其他測試都不看 analyzer_main 印出的分格行（補這條之前 NC10 實跑全綠）。
    // fixture：同檔一般寫法 `UNKNOWN_M("a")，落在放行同buffer。
    StderrCapture capture;
    auto spawned = ChildProcess::spawn({DARKFIELD_ANALYZER_PATH, "--uvm-src", DARKFIELD_UVM_SRC_DIR});
    REQUIRE(spawned.child);
    auto& child = *spawned.child;
    auto send = [&](const std::string& body) {
        std::string frame = encodeFrame(body);
        REQUIRE(::write(child.stdinFd(), frame.data(), frame.size()) == ssize_t(frame.size()));
    };
    FrameDecoder decoder;
    auto next = [&]() -> json {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (true) {
            auto r = decoder.next();
            if (r.status == FrameDecoder::Status::Message)
                return json::parse(r.body);
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{child.stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(child.stdoutFd(), buf, sizeof(buf));
            REQUIRE(n > 0);
            decoder.feed(std::string_view(buf, size_t(n)));
        }
    };

    send(request(1, "df/initialize", {{"rootUri", nullptr}}));
    CHECK(next()["id"] == 1);
    send(notification("df/didOpen", {{"textDocument", {{"uri", "file:///ws/cells.sv"},
                                                       {"version", 1},
                                                       {"text", narrowPkg("", kNarrowPlain, true)}}}}));
    REQUIRE(waitForLog(capture, "darkfield-analyzer: " + cellsLine({0, 0, 0, 0, 0, 0, 0, 1}) + "\n"));

    child.closeStdin();
    auto code = child.waitFor(std::chrono::seconds(20));
    REQUIRE(code);
    CHECK(*code == 0);
}

// ---------------------------------------------------------------------------------------------
// 草案二第 3 步：macro 述語的行為測試（docs/log/2026-10-20.md 第 5 節「行為測試」T-row1~6、T-Ronly、T-count）。
// 全是開啟的 pkg.sv，兩輪：第一輪好狀態（有 set 配對、沒有 CFGDB-001，存下基準）；第二輪做該列的巨集編輯，
// 同時拿掉兩個 set，放行時會出 CFGDB-001，凍結時 step == 0 而且 keep_me 補回。
// 「看得到 UVM」＝巨集在樹裡解析得到：用本地 `define 同名巨集代替真的 UVM（不 import 真的 uvm_macros）。
// 「看不到 UVM」＝不定義。
// TEST_CASE 名稱的 T-ID 後面接全形冒號當結尾分隔（mutation 腳本以子字串比對）。
// ---------------------------------------------------------------------------------------------

namespace {

// 看得到 UVM：本地定義 uvm_info（本體空，使用處展開成空，後面的 ; 是空語句）。
const std::string kRowDefUvmInfo = "`define uvm_info(ID, MSG, VERB)\n";
const std::string kRowUvmInfoUse = "      `uvm_info(\"T\", \"m\", UVM_LOW);\n";
// 本地有效巨集 LOCAL，兩輪份數不變，給「看不到 UVM」的 fixture 用（M8：`<` 改 `<=` 才殺得到）。
const std::string kRowDefLocal = "`define LOCAL(x)\n";
const std::string kRowLocalUse = "      `LOCAL(1);\n";

// 第一輪 good、第二輪 bad（同時拿掉兩個 set）。frozen 為真：凍結（step == 0、keep_me 補回）；
// 為假：放行（step >= 1、keep_me 不補回）。codes 的前置斷言由呼叫端先做。
void runMacroRow(IncludeTransitionRig& rig, const std::string& bad, bool frozen) {
    REQUIRE(narrowKeepCount(rig) == 1);
    if (frozen) {
        CHECK(rig.step(bad) == 0);
        CHECK(narrowKeepCount(rig) == 1);
    } else {
        CHECK(rig.step(bad) >= 1);
        CHECK(narrowKeepCount(rig) == 0);
    }
}

// 好狀態樹裡 error 恰好 goodUnknownCount 筆 UnknownDirective（白名單內，才會建基準；0 即沒有 error），
// 壞狀態恰好 unknownCount 筆 UnknownDirective，然後跑兩輪。
// 好狀態的前置斷言只是必要條件：吞噬型的 UnknownDirective 格仍不建基準，這裡分不出來
// （現行 fixture 都帶同 buffer 引數，放行），由 M5、M6 等殺得到這些測試的 mutation 間接守。
void expectMacroRow(const std::string& goodTop, const std::string& goodUsage, const std::string& badTop,
                    const std::string& badUsage, bool frozen, size_t unknownCount = 1, size_t goodUnknownCount = 0) {
    const std::string good = narrowPkg(goodTop, goodUsage, true);
    IncludeTransitionRig rig(good, {});
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, good), goodUnknownCount);
    const std::string bad = narrowPkg(badTop, badUsage, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad), unknownCount);
    runMacroRow(rig, bad, frozen);
}

} // namespace

TEST_CASE("Analyzer: T-row1：看不到 UVM，新寫 `uvm_warning，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // K 有新名稱，但 R 沒有減少（LOCAL 兩輪都是 1 份）。M8（< 改 <=）下 R 相等也判減少，這條會紅。
    expectMacroRow(kRowDefLocal, kRowLocalUse, kRowDefLocal,
                   kRowLocalUse + "      `uvm_warning(\"T\", \"m\", UVM_LOW);\n", false);
}

TEST_CASE("Analyzer: T-row2：看得到 UVM，`uvm_info 打成 `uvm_inf，凍結",
          "[analyzer][include][lsp_diagnostics]") {
    expectMacroRow(kRowDefUvmInfo, kRowUvmInfoUse, kRowDefUvmInfo,
                   "      `uvm_inf(\"T\", \"m\", UVM_LOW);\n", true);
}

TEST_CASE("Analyzer: T-row3：`define FOO 改名，使用處 `FOO 還在，凍結",
          "[analyzer][include][lsp_diagnostics]") {
    expectMacroRow("`define FOO\n", "      `FOO;\n", "`define BAR\n", "      `FOO;\n", true);
}

TEST_CASE("Analyzer: T-row4：include 檔名打錯，被打錯的檔定義的巨集仍被使用，凍結（兩個述語同時成立）",
          "[analyzer][include][lsp_diagnostics]") {
    // d.svh 定義 D1，pkg.sv 使用 `D1。打錯成 d.sv：include 述語（unreadable 增加、d.svh 份數減少）成立；
    // R(D1) 1 -> 0、K 出現新名稱 `D1，macro 述語也成立。兩個各自都會凍結，單獨拿掉任一個這條仍綠。
    const std::string goodUse = "`include \"d.svh\"\n      `D1;\n";
    const std::string badUse = "`include \"d.sv\"\n      `D1;\n";
    const std::string goodPkg = narrowPkg("", goodUse, true);
    IncludeTransitionRig rig(goodPkg, {{"d.svh", "`define D1\n"}});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg("", badUse, false);
    auto codes = fileTreeErrors(rig.dir, bad);
    REQUIRE(codes.size() == 2);
    CHECK(std::count(codes.begin(), codes.end(), slang::diag::CouldNotOpenIncludeFile) == 1);
    CHECK(std::count(codes.begin(), codes.end(), slang::diag::UnknownDirective) == 1);
    runMacroRow(rig, bad, true);
}

TEST_CASE("Analyzer: T-row5：看得到 UVM，新打一個從沒出現過的巨集名稱，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // R 不變（uvm_info 一份），K 有新名稱。
    expectMacroRow(kRowDefUvmInfo, kRowUvmInfoUse, kRowDefUvmInfo,
                   kRowUvmInfoUse + "      `uvm_brand_new(\"T\");\n", false);
}

TEST_CASE("Analyzer: T-row6：看不到 UVM，`uvm_info 改成 `uvm_inf（兩個都未知），放行",
          "[analyzer][include][lsp_diagnostics]") {
    // `uvm_info 在基準的 K 裡，`uvm_inf 是新名稱，但 R（LOCAL）不變。
    expectMacroRow(kRowDefLocal, kRowLocalUse + "      `uvm_info(\"T\", \"m\", UVM_LOW);\n", kRowDefLocal,
                   kRowLocalUse + "      `uvm_inf(\"T\", \"m\", UVM_LOW);\n", false, 1, 1);
}

TEST_CASE("Analyzer: T-Ronly：刪一個有效巨集使用，沒有新未知名稱，放行",
          "[analyzer][include][lsp_diagnostics]") {
    const std::string two = kRowLocalUse + "      `LOCAL(2);\n";
    const std::string good = narrowPkg(kRowDefLocal, two, true);
    IncludeTransitionRig rig(good, {});
    REQUIRE(fileTreeErrors(rig.dir, good).empty()); // 好狀態沒有 error，才會建基準（MP1 探針守這條）
    const std::string bad = narrowPkg(kRowDefLocal, kRowLocalUse, false);
    REQUIRE(fileTreeErrors(rig.dir, bad).empty());
    runMacroRow(rig, bad, false);
}

TEST_CASE("Analyzer: T-count：同一個有效巨集用兩次，打壞其中一個成新名稱（份數 2 -> 1），凍結",
          "[analyzer][include][lsp_diagnostics]") {
    expectMacroRow(kRowDefLocal, kRowLocalUse + "      `LOCAL(2);\n", kRowDefLocal,
                   kRowLocalUse + "      `LOCL(2);\n", true);
}

// ---------------------------------------------------------------------------------------------
// macro 述語第二批（docs/log/2026-10-20.md 第 5 節「行為測試」）。
// ---------------------------------------------------------------------------------------------

namespace {

// 未知巨集使用（沒有定義，會報 UnknownDirective）。每個名稱各一個常數，fixture 字面只出現一次（手工 mutation 要靠字串唯一）。
const std::string kRowUseWarning = "      `uvm_warning(\"T\", \"m\", UVM_LOW);\n"; // K 的 P
const std::string kRowUseQq = "      `uvm_qq(\"T\");\n";                          // 另一個未知名稱 Q
const std::string kRowUsePp = "      `uvm_pp(\"T\");\n";
const std::string kRowLocalUse2 = "      `LOCAL(2);\n";
const std::string kRowIncludeD = "`include \"d.svh\"\n";
const std::string kRowUseD1 = "      `D1;\n";
// T-F2：LOCAL 不吃引數（本體空），只出現在包裝巨集 W 的引數裡。
const std::string kF2Def = "`define W(x) x\n`define LOCAL\n";
const std::string kF2UseGood = "      `W(`LOCAL);\n";
const std::string kF2UseBad = "      `W(`LOCL);\n";

} // namespace

TEST_CASE("Analyzer: T-Rname：R 總數不變但 LOCAL 份數減少，加上新未知名稱 LOCL，凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 好狀態 R={LOCAL:1}；壞狀態 LOCAL(1) 打成 LOCL（LOCAL 份數 1 -> 0），另補一個 LOCB 使用，R 總數仍是 1。
    // 守 M32（R 名稱塌成常數）：塌成常數後總數不變，不判 R 減少，這條會紅。
    expectMacroRow(kRowDefLocal + "`define LOCB(x)\n", kRowLocalUse, kRowDefLocal + "`define LOCB(x)\n",
                   "      `LOCL(1);\n      `LOCB(1);\n", true);
}

TEST_CASE("Analyzer: T-Rup：R 增加並出現新的未知名稱，不算 R 減少，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // 守 M33（R 的比較 `<` 改 `!=`）：改成 `!=` 後 R 增加也判為不同，加上新 K 會誤凍結，這條會紅。
    expectMacroRow(kRowDefLocal, kRowLocalUse, kRowDefLocal, kRowLocalUse + kRowLocalUse2 + kRowUseWarning, false);
}

TEST_CASE("Analyzer: T-F5in：有效使用蓋成已在基準 K 的名稱，沒有新名稱，放行",
          "[analyzer][include][lsp_diagnostics]") {
    // 基準 K={`uvm_warning}，LOCAL 兩份。第二輪 LOCAL(2) 蓋成 `uvm_warning：R(LOCAL) 2 -> 1，K 集合不變。
    // M5（拿掉「新名稱」條件）下凍結，這條紅。M9（K 大小比較）下集合大小不變，這條仍綠。
    expectMacroRow(kRowDefLocal, kRowLocalUse + kRowLocalUse2 + kRowUseWarning, kRowDefLocal,
                   kRowLocalUse + kRowUseWarning + kRowUseWarning, false, 2, 1);
}

TEST_CASE("Analyzer: T-F5new：有效使用蓋成本 includer 第一次出現的名稱（另一個 includer 已有同名），凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // pkg.sv 基準 K={`uvm_pp}；q.svh（另一個 includer）已有 `uvm_qq。第二輪 pkg.sv 的 LOCAL(2) 蓋成 `uvm_qq：
    // 對 pkg.sv 是新名稱。M10（K 改整樹聯集）下 `uvm_qq 已在聯集 -> 不凍結，紅。
    // M11（K 名稱一律同一常數）下基準與這一輪同為 {常數} -> 不凍結，紅（基準 K 已有 P 才殺得到）。
    const std::string inc = "`include \"q.svh\"\n";
    const std::string goodPkg = narrowPkg(kRowDefLocal, inc + kRowLocalUse + kRowLocalUse2 + kRowUsePp, true);
    IncludeTransitionRig rig(goodPkg, {{"q.svh", kRowUseQq}});
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, goodPkg), 2); // 好狀態只有 pp、q.svh 的 qq，才會建基準
    const std::string bad = narrowPkg(kRowDefLocal, inc + kRowLocalUse + kRowUsePp + kRowUseQq, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad), 3); // pp、pkg 的 qq、q.svh 的 qq
    runMacroRow(rig, bad, true);
}

TEST_CASE("Analyzer: T-undef：刪掉 `undef FOO 同時新增未知巨集，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // FOO 在 `undef 當下已定義。`undef 不是巨集使用，不計入 R。M13（不過濾 `undef，把它也計進 R）下基準的 R 多一份 `undef，
    // 壞狀態拿掉它就判 R 減少，加上新名稱 -> 凍結，紅。
    expectMacroRow("`define FOO\n`undef FOO\n", "", "`define FOO\n", kRowUseWarning, false);
}

TEST_CASE("Analyzer: T-F4：刪掉提供巨集的整行 include、使用仍在，凍結（只靠 macro 述語）",
          "[analyzer][include][lsp_diagnostics]") {
    // 刪的是整行 include，不是打錯：沒有 CouldNotOpenIncludeFile，include 述語（要 unreadable 增加）不成立。
    const std::string goodPkg = narrowPkg("", kRowIncludeD + kRowUseD1, true);
    IncludeTransitionRig rig(goodPkg, {{"d.svh", "`define D1\n"}});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg("", kRowUseD1, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad));
    runMacroRow(rig, bad, true);
}

TEST_CASE("Analyzer: T-F2：巨集只出現在別的巨集引數裡，打壞它，放行（R 看不到引數裡的巢狀巨集，文件性質的已知缺口）",
          "[analyzer][include][lsp_diagnostics]") {
    // 引數裡的 `LOCAL 不在 getMacroRefs() 的頂層使用，R 沒有減少（W 兩輪都是 1 份），macro 述語不成立。
    // `LOCAL 不吃引數，打成 `LOCL 後 UnknownDirective 沒吃引數，白名單收窄放行（不走 broken 路徑）。
    // 結果只取決於 macro 述語：放行是缺口（真實應該凍結）。沒有產品程式碼可守，只記錄目前行為。
    expectMacroRow(kF2Def, kF2UseGood, kF2Def, kF2UseBad, false);
}

TEST_CASE("Analyzer: T-cross：X 的 R 減少、Y 有新未知名稱，不凍結（述語逐 includer）",
          "[analyzer][include][lsp_diagnostics]") {
    // X=pkg.sv：LOCAL 2 -> 1。Y=g.svh：`GATE 定義被拿掉，`ifndef 區塊裡的 `uvm_qq 變成展開而報 UnknownDirective。
    // 同一個 includer 沒有同時成立。M12（R、K 都改整樹）或 M28（BufferID 快取共用一格）下合成一個 includer -> 凍結，紅。
    const std::string gate = "`define GATE\n";
    const std::string inc = "`include \"g.svh\"\n";
    const std::string goodPkg = narrowPkg(gate + kRowDefLocal, inc + kRowLocalUse + kRowLocalUse2, true);
    IncludeTransitionRig rig(goodPkg,
                             {{"g.svh", "`ifndef GATE\n" + kRowUseQq + "`endif\n"}});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg(kRowDefLocal, inc + kRowLocalUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad));
    runMacroRow(rig, bad, false);
}

TEST_CASE("Analyzer: T-mixA：刪一行可讀且不含巨集的 include，同輪新寫未知巨集，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 同一個 includer：include 檔份數減少（但沒有 unreadable 增加），K 有新名稱（但 R 沒有減少）。
    // M20（把兩套述語的條件各取一半相 AND）下凍結，紅。
    // plain.svh 只放註解：原本放 `int unused;`，被 include 到函式裡的敘述之後，是白名單外 error，
    // 好狀態那一輪就沒建基準，M20 判不到，這條無論如何都綠（2026-11-03 M20 MISMATCH 實測）。
    const std::string good = narrowPkg("", "`include \"plain.svh\"\n", true);
    IncludeTransitionRig rig(good, {{"plain.svh", "      // plain\n"}});
    REQUIRE(fileTreeErrors(rig.dir, good).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg("", kRowUseWarning, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad));
    runMacroRow(rig, bad, false);
}

TEST_CASE("Analyzer: T-mixB：刪一個有效巨集使用，同輪新增讀不到的 include，不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 同一個 includer：R(LOCAL) 2 -> 1（但沒有新未知名稱），unreadable 增加（但沒有 include 檔份數減少）。
    // M21（macro R 減少 AND include unreadable 增加）下凍結，紅。
    const std::string goodPkg = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg(kRowDefLocal, "`include \"missing.svh\"\n" + kRowLocalUse, false);
    auto codes = fileTreeErrors(rig.dir, bad);
    REQUIRE(codes.size() == 1);
    REQUIRE(codes[0] == slang::diag::CouldNotOpenIncludeFile);
    runMacroRow(rig, bad, false);
}

TEST_CASE("Analyzer: T-K-update：正常輪要更新 K（放行後的新名稱成為下一輪基準），不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 第一步：新寫 `uvm_warning（R 沒減少），放行，K={`uvm_warning} 成為基準。
    // 第二步：LOCAL(2) 蓋成 `uvm_warning（R 減少，但名稱已在基準 K），放行。M30（正常輪保留舊 K）下第二步凍結，紅。
    // 第二步在頂端多一行註解讓診斷行號位移：凍結時診斷沿用上一輪，沒有變動 -> 0；放行時才有變動。
    const std::string goodPkg = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string step1 = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2 + kRowUseWarning, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step1));
    REQUIRE(narrowKeepCount(rig) == 1);
    CHECK(rig.step(step1) >= 1);
    CHECK(narrowKeepCount(rig) == 0);

    const std::string step2 =
        narrowPkg("// 第二步\n" + kRowDefLocal, kRowLocalUse + kRowUseWarning + kRowUseWarning, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step2), 2);
    CHECK(rig.step(step2) >= 1);
}

// ---------------------------------------------------------------------------------------------
// macro 述語第 2b 批：T-R-update、T-frozen-hold、T-broken-hold、T-noopen、T-swap、T-sticky、T-line（macro 版）、
// T-nested-freeze（docs/log/2026-10-20.md 第 5 節「行為測試」）。
// ---------------------------------------------------------------------------------------------

namespace {

// 打錯的 uvm_info（這批專用的名稱，與 T-row2/T-row6 的字面不重複）。
const std::string kRowUvmInxUse = "      `uvm_inx(\"T\", \"m\", UVM_LOW);\n";
// 打錯的 LOCAL（T-sticky 專用，與 T-count 的 `LOCL 字面不重複）。
const std::string kRowLoklUse = "      `LOKL(2);\n";
// 白名單外 error（括號沒結尾）。
const std::string kRowUnbalanced = "      int bh = (1;\n";

} // namespace

TEST_CASE("Analyzer: T-R-update：正常輪要更新 R（放行後的份數成為下一輪基準），不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 第一步：刪一個有效使用（R 2 -> 1），沒有新名稱，放行，基準 R(LOCAL)=1。
    // 第二步：新增本 includer 第一次出現的未知名稱，LOCAL 仍是 1 份。基準若停在 R=2（正常輪沒更新 R），
    // 第二步 R 看起來減少又有新名稱 -> 凍結。放行才有 CFGDB-001。
    // 第二步在頂端多一行註解讓診斷行號位移：凍結時診斷沿用上一輪 -> 0；放行時才有變動。
    const std::string goodPkg = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string step1 = narrowPkg(kRowDefLocal, kRowLocalUse, false);
    REQUIRE(fileTreeErrors(rig.dir, step1).empty());
    REQUIRE(narrowKeepCount(rig) == 1);
    CHECK(rig.step(step1) >= 1);
    CHECK(narrowKeepCount(rig) == 0);

    const std::string step2 = narrowPkg("// 第二步\n" + kRowDefLocal, kRowLocalUse + kRowUseWarning, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step2));
    CHECK(rig.step(step2) >= 1);
    CHECK(narrowKeepCount(rig) == 0);
}

TEST_CASE("Analyzer: T-frozen-hold：macro 述語凍結後在別處編輯，仍凍結（基準整份保留）",
          "[analyzer][include][lsp_diagnostics]") {
    // 第一步由 macro 述語凍結：`uvm_info 變 `uvm_inx（樹 error 只有 UnknownDirective，不是 broken 路徑）。
    // 第二步別處編輯（頂端加註解），打錯仍在。基準若在凍結輪被這一輪取代（M14、M14a、M14b），第二步 R 沒有再減少 -> 放行，紅。
    // 每一步的判別力：好狀態沒有 CFGDB-001，凍結 -> 0，放行 -> >= 1。
    const std::string goodPkg = narrowPkg(kRowDefUvmInfo, kRowUvmInfoUse, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string step1 = narrowPkg(kRowDefUvmInfo, kRowUvmInxUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step1));
    CHECK(rig.step(step1) == 0);
    CHECK(narrowKeepCount(rig) == 1);

    const std::string step2 = narrowPkg("// 別處\n" + kRowDefUvmInfo, kRowUvmInxUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step2));
    CHECK(rig.step(step2) == 0);
    CHECK(narrowKeepCount(rig) == 1);
}

TEST_CASE("Analyzer: T-broken-hold：macro 述語凍結後經過白名單外 error 再補平衡，仍凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 第一步 macro 述語凍結（樹 error 只有 UnknownDirective）。第二步多一個沒結尾的括號（白名單外 error，broken 路徑，
    // 保留舊基準）。第三步補平衡，打錯仍在。第二步若不保留舊基準（M15）或用不完整的這一輪更新（M15b），
    // 第三步沒有基準可比或 R 沒再減少 -> 放行，紅。
    // 判別力：第一、三步凍結 0 對放行 >= 1。第二步 broken 與凍結都是 0，這一步本身分不出來，由第三步間接守。
    const std::string goodPkg = narrowPkg(kRowDefUvmInfo, kRowUvmInfoUse, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string step1 = narrowPkg(kRowDefUvmInfo, kRowUvmInxUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step1));
    CHECK(rig.step(step1) == 0);

    const std::string step2 = narrowPkg(kRowDefUvmInfo, kRowUvmInxUse + kRowUnbalanced, false);
    auto codes2 = fileTreeErrors(rig.dir, step2);
    REQUIRE(std::count_if(codes2.begin(), codes2.end(), [](auto c) { return c != slang::diag::UnknownDirective; }) >= 1);
    CHECK(rig.step(step2) == 0);

    const std::string step3 = narrowPkg("// 補平衡\n" + kRowDefUvmInfo, kRowUvmInxUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step3));
    CHECK(rig.step(step3) == 0);
    CHECK(narrowKeepCount(rig) == 1);
}

TEST_CASE("Analyzer: T-noopen：轉換發生時樹裡沒有開啟的檔案，基準照常更新；之後開啟根檔案第一輪不凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // macro 版的「沒有開啟檔案」。pkg.sv 只在磁碟，開著無關的 z.sv 觸發重算。磁碟上 `uvm_info 打成 `uvm_inx 那一輪
    // 是 macro 轉換，但樹裡沒有開啟的檔案：基準照常更新成打錯的版本。之後開啟 pkg.sv（內容同磁碟），第一輪沒有轉換 ->
    // 照常重算，出現 CFGDB-001。M17（沒有開啟檔案也保留舊基準）下開啟後第一輪判成轉換 -> 凍結 -> 0，紅。
    const std::string good = narrowPkg(kRowDefUvmInfo, kRowUvmInfoUse, true);
    const std::string bad = narrowPkg(kRowDefUvmInfo, kRowUvmInxUse, false);
    TempDir dir;
    dir.write(".darkfield.json", projectConfig(json::array({"pkg.sv"})));
    dir.write("pkg.sv", good);
    dir.write("z.sv", "// z\n");
    Analyzer a(AnalyzerOptions{});
    initialize(a, dir);
    const std::string zUri = dir.uri("z.sv");
    open(a, zUri, "// z\n");
    a.recompile(); // 基準：`uvm_info 一份
    a.takeChangedDiagnostics();

    dir.write("pkg.sv", bad);
    requireOnlyUnknownDirective(fileTreeErrors(dir, bad));
    replaceAll(a, zUri, "// z2\n", 2);
    a.recompile(); // 轉換，但樹裡沒有開啟的檔案
    a.takeChangedDiagnostics();

    const std::string pkgUri = dir.uri("pkg.sv");
    open(a, pkgUri, bad);
    a.recompile();
    int n = 0;
    for (auto& [k, v] : a.takeChangedDiagnostics())
        if (k == pkgUri)
            for (auto& d : v)
                if (d.code == "CFGDB-001")
                    ++n;
    CHECK(n >= 1);
    CHECK(countField(a.indexSnapshot(), "keep_me") == 0);
}

TEST_CASE("Analyzer: T-swap：未知名稱互換（K 大小不變）加上同輪 R 減少，凍結",
          "[analyzer][include][lsp_diagnostics]") {
    // 基準 K={`uvm_pp}，LOCAL 兩份。同一輪刪一個 LOCAL 使用，並把 `uvm_pp 改成本 includer 第一次出現的 `uvm_qq，
    // K 大小仍是 1。M9（K 大小比較）下不算新名稱 -> 放行，紅。
    // 靠 macro 述語凍結（樹 error 只有 UnknownDirective）。單步，判別力：凍結 0 對放行 >= 1。
    const std::string goodPkg = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2 + kRowUsePp, true);
    IncludeTransitionRig rig(goodPkg, {});
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, goodPkg)); // 好狀態只有 pp，才會建基準
    const std::string bad = narrowPkg(kRowDefLocal, kRowLocalUse + kRowUseQq, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, bad));
    runMacroRow(rig, bad, true);
}

TEST_CASE("Analyzer: T-sticky：凍結期間累積的編輯，打錯修好後仍凍結（黏住）",
          "[analyzer][include][lsp_diagnostics]") {
    // 基準 R(LOCAL)=2、K={}。第一步 `LOCAL(2) 打成 `LOKL(2)：R 減少又有新名稱，macro 述語凍結，基準整份保留。
    // 第二步打錯仍在，再刪另一個有效使用（滾動基準下 R 是 1 -> 0、`LOKL 已在 K -> 放行，M14 紅）。
    // 第三步把打錯換成別的第一次出現的名稱（`uvm_pp）：原因修好了，但相對保留的基準仍 R 減少又有新名稱 -> 凍結。
    // 每一步判別力：好狀態沒有 CFGDB-001，凍結 0 對放行 >= 1。第二步頂端加註解。
    const std::string goodPkg = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLocalUse2, true);
    IncludeTransitionRig rig(goodPkg, {});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string step1 = narrowPkg(kRowDefLocal, kRowLocalUse + kRowLoklUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step1));
    CHECK(rig.step(step1) == 0);

    const std::string step2 = narrowPkg("// 第二步\n" + kRowDefLocal, kRowLoklUse, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step2));
    CHECK(rig.step(step2) == 0);

    const std::string step3 = narrowPkg("// 第三步\n" + kRowDefLocal, kRowUsePp, false);
    requireOnlyUnknownDirective(fileTreeErrors(rig.dir, step3));
    CHECK(rig.step(step3) == 0);
    CHECK(narrowKeepCount(rig) == 1);
}

TEST_CASE("Analyzer: T-line（macro 版）：`line 改了 getFileName，兩個 includer 的 R、K 不會因同名被合成一個",
          "[analyzer][include][lsp_diagnostics]") {
    // x.svh、y.svh 的內容之前都有 `line 1 "fake.sv" 0，getFileName 兩者都是 fake.sv，完整路徑不同。
    // X 的 R 減少（沒有新名稱），Y 有新未知名稱（R 沒減少）：逐 includer 都不成立。includer 鍵若用 getFileName（M27），
    // 兩者合成一筆 -> 凍結 -> 0，紅。若 include 路徑也走同一個共用鍵函式，草案一的 include 版也會紅，這條冗餘但無害。
    const std::string kLine = "`line 1 \"fake.sv\" 0\n";
    const std::string inc = "`include \"x.svh\"\n`include \"y.svh\"\n";
    const std::string xGood = kLine + kRowLocalUse + kRowLocalUse2;
    const std::string xNew = kLine + kRowLocalUse;
    const std::string yGood = kLine + "// y\n";
    const std::string yNew = kLine + kRowUseQq;
    const std::string goodPkg = narrowPkg(kRowDefLocal, inc, true);
    IncludeTransitionRig rig(goodPkg, {{"x.svh", xGood}, {"y.svh", yGood}});
    REQUIRE(fileTreeErrors(rig.dir, goodPkg).empty()); // 好狀態沒有 error，才會建基準
    const std::string bad = narrowPkg(kRowDefLocal, inc, false);
    {
        TempDir pre;
        pre.write("x.svh", xNew);
        pre.write("y.svh", yNew);
        requireOnlyUnknownDirective(fileTreeErrors(pre, bad));
    }
    const std::string xUri = rig.dir.uri("x.svh");
    const std::string yUri = rig.dir.uri("y.svh");
    open(rig.a, xUri, xGood);
    open(rig.a, yUri, yGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);

    replaceAll(rig.a, xUri, xNew, 2);
    replaceAll(rig.a, yUri, yNew, 2);
    CHECK(rig.step(bad) >= 1);
    CHECK(narrowKeepCount(rig) == 0);
}

namespace {

// T-nested-freeze：五項都在 nest.svh。B 在 A 的本體裡；V 的本體含 config_db::set。
const std::string kNestGood =
    "`define B\n`define A `B\n"
    "`define V uvm_config_db#(int)::set(null, \"*\", \"nest_v\", 1)\n"
    "      `A;\n      `V;\n";
// B 改名（`B 在 A 展開時變未知，A 的本體剩 `B 消失後的空內容，仍文法合法），且刪掉 `V 的使用。
const std::string kNestEdited =
    "`define B2\n`define A `B\n"
    "`define V uvm_config_db#(int)::set(null, \"*\", \"nest_v\", 1)\n"
    "      `A;\n";

} // namespace

TEST_CASE("Analyzer: T-nested-freeze：巢狀巨集的未知名稱歸屬被 include 的檔案，nest.svh 開啟，凍結並補回 V 的 entry",
          "[analyzer][include][lsp_diagnostics]") {
    // nest.svh 裡 B 改名（`A 展開時 `B 變未知名稱，位置在 A 的本體，歸屬 nest.svh）同輪刪掉 `V 的使用（R 減少）。
    // 靠 macro 述語凍結：樹 error 改前 0 筆、改後只有 UnknownDirective，A 的本體在 `B 消失後仍文法合法，不走 broken 路徑。
    // nest.svh 開啟（補回只對 broken 裡的檔案，nest_v 的 entry 在 nest.svh）。
    // M22（述語恆 false）紅；M25（鍵函式不經 getFullyOriginalLoc，K 歸到展開 buffer）紅。
    const std::string inc = "`include \"nest.svh\"\n";
    IncludeTransitionRig rig(narrowPkg("", inc, true), {{"nest.svh", kNestGood}});
    const std::string bad = narrowPkg("", inc, false);
    {
        TempDir before;
        before.write("nest.svh", kNestGood);
        requireOnlyUnknownDirective(fileTreeErrors(before, narrowPkg("", inc, true)), 0);
        TempDir after;
        after.write("nest.svh", kNestEdited);
        requireOnlyUnknownDirective(fileTreeErrors(after, bad));
    }
    const std::string nestUri = rig.dir.uri("nest.svh");
    open(rig.a, nestUri, kNestGood);
    rig.a.recompile();
    REQUIRE(rig.step0() == 0);
    REQUIRE(countField(rig.a.indexSnapshot(), "nest_v") == 1);

    replaceAll(rig.a, nestUri, kNestEdited, 2);
    CHECK(rig.step(bad) == 0);
    CHECK(countField(rig.a.indexSnapshot(), "nest_v") == 1);
    CHECK(narrowKeepCount(rig) == 1);
}

// ---------------------------------------------------------------------------------------------
// macro 述語第三批：前提測試（docs/log/2026-10-20.md 第 5 節「前提測試」）。
// 這一批全是 slang 行為紀錄：斷言的是實測值，slang 升級改了行為會紅，要回頭檢討 R/K 的依據。
// ---------------------------------------------------------------------------------------------

namespace {

// T-nested：nest.svh 的 A 本體裡有未知巨集 `B；top.sv 的使用處 `A。
const std::string kNestPremiseInc = "`define A `B\n";
const std::string kNestPremiseTop =
    "`include \"nest.svh\"\nmodule m;\n  initial begin\n    `A;\n  end\nendmodule\n";
// F2 / F3：getMacroRefs 的內容。LOCAL 不吃引數，只出現在 W 的實際引數裡。
const std::string kRefsNestedArg =
    "`define W(x) x\n`define LOCAL\nmodule m;\n  initial begin\n    `W(`LOCAL);\n  end\nendmodule\n";
const std::string kRefsUndefOnly = "`define FOO\n`undef FOO\nmodule m;\nendmodule\n";
const std::string kRefsUseThenUndef = "`define FOO\n`FOO\n`undef FOO\nmodule m;\nendmodule\n";
// config_db 引數位置、型別參數位置的未知巨集（用 UVM 編進 Analyzer，另用 fromText 查樹的 error）。
const std::string kPremiseSetUnknownArg = "uvm_config_db#(int)::set(null, \"*\", `UNKNOWN_M, 1);";
const std::string kPremiseSetUnknownType = "uvm_config_db#(`UNKNOWN_T)::set(null, \"*\", \"kt\", 1);";

std::string premiseConfigPkg(const std::string& call) {
    return "package p;\n  import uvm_pkg::*;\n  class c;\n    function void f();\n      " + call +
           "\n    endfunction\n  endclass\nendpackage\n";
}

// 純 fromText 的樹：error 的診斷碼。
std::vector<slang::DiagCode> textTreeErrors(const std::string& text) {
    slang::SourceManager sm;
    auto tree = slang::syntax::SyntaxTree::fromText(std::string_view(text), sm);
    std::vector<slang::DiagCode> codes;
    for (const slang::Diagnostic& d : tree->diagnostics())
        if (d.isError())
            codes.push_back(d.code);
    return codes;
}

// getMacroRefs 的（SyntaxKind，MacroUsage 的名稱）清單，非 MacroUsage 名稱留空。
std::vector<std::pair<slang::syntax::SyntaxKind, std::string>> macroRefKinds(const std::string& text) {
    slang::SourceManager sm;
    auto tree = slang::syntax::SyntaxTree::fromText(std::string_view(text), sm);
    std::vector<std::pair<slang::syntax::SyntaxKind, std::string>> out;
    for (const slang::parsing::MacroRefMetadata& ref : tree->getMacroRefs()) {
        std::string name;
        if (ref.syntax->kind == slang::syntax::SyntaxKind::MacroUsage)
            name = std::string(ref.syntax->as<slang::syntax::MacroUsageSyntax>().directive.valueText());
        out.emplace_back(ref.syntax->kind, name);
    }
    return out;
}

// 只取使用者來源（排除 UVM 函式庫自己的 entry）。
std::vector<ConfigDbKeyEntry> userEntriesOf(const std::string& text) {
    Analyzer a(uvmOptions());
    open(a, "file:///ws/a.sv", text);
    a.recompile();
    std::vector<ConfigDbKeyEntry> out;
    for (const ConfigDbKeyEntry& e : a.indexSnapshot().entries)
        if (e.origin == SourceOrigin::User)
            out.push_back(e);
    return out;
}

} // namespace

TEST_CASE("Analyzer: T-nested：可讀包裝巨集本體裡的巢狀未知巨集，報 1 筆 UnknownDirective，位置歸屬定義它的 nest.svh",
          "[analyzer][include]") {
    // 行為紀錄（slang 升級改了會紅）。T-nested-freeze 的凍結推論依賴：K 的鍵經 getFullyOriginalLoc 後是 nest.svh。
    TempDir dir;
    dir.write("nest.svh", kNestPremiseInc);
    dir.write("top.sv", kNestPremiseTop);
    slang::SourceManager sm;
    auto tree = slang::syntax::SyntaxTree::fromFile((dir.path / "top.sv").string(), sm);
    REQUIRE(tree);
    size_t errors = 0;
    size_t unknown = 0;
    for (const slang::Diagnostic& d : tree.value()->diagnostics()) {
        if (!d.isError())
            continue;
        ++errors;
        if (d.code != slang::diag::UnknownDirective)
            continue;
        ++unknown;
        CHECK(sm.isMacroLoc(d.location)); // 位置在巨集展開的 buffer
        auto original = sm.getFullyOriginalLoc(d.location);
        CHECK(original.buffer() != d.location.buffer());
        CHECK(sm.getFullPath(original.buffer()).filename() == "nest.svh");
        REQUIRE(!d.args.empty());
        const auto* name = std::get_if<std::string>(&d.args[0]);
        REQUIRE(name);
        CHECK(*name == "`B");
    }
    CHECK(errors == 1);
    CHECK(unknown == 1);
}

TEST_CASE("Analyzer: F2 前提：getMacroRefs() 只有頂層的 `W，不含它引數裡的巢狀有效巨集 `LOCAL", "[analyzer]") {
    // 行為紀錄。T-F2 的缺口（R 看不到引數裡的巢狀巨集）依賴這一條。
    auto refs = macroRefKinds(kRefsNestedArg);
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].first == slang::syntax::SyntaxKind::MacroUsage);
    CHECK(refs[0].second == "`W");
}

TEST_CASE("Analyzer: F3 前提：getMacroRefs() 含 `undef，種類是 UndefDirective 不是 MacroUsage，R 只收 MacroUsage 所以不算", "[analyzer]") {
    // 行為紀錄。Analyzer 的 R 收集處只收 SyntaxKind::MacroUsage（見 Analyzer.cpp 的 getMacroRefs 迴圈）。
    auto onlyUndef = macroRefKinds(kRefsUndefOnly);
    REQUIRE(onlyUndef.size() == 1);
    CHECK(onlyUndef[0].first == slang::syntax::SyntaxKind::UndefDirective);
    CHECK(onlyUndef[0].second.empty());

    auto usedThenUndef = macroRefKinds(kRefsUseThenUndef);
    REQUIRE(usedThenUndef.size() == 2);
    CHECK(usedThenUndef[0].first == slang::syntax::SyntaxKind::MacroUsage);
    CHECK(usedThenUndef[0].second == "`FOO");
    CHECK(usedThenUndef[1].first == slang::syntax::SyntaxKind::UndefDirective);
    size_t usages = 0;
    for (const auto& [kind, name] : usedThenUndef)
        if (kind == slang::syntax::SyntaxKind::MacroUsage)
            ++usages;
    CHECK(usages == 1); // R 的份數只有那一次使用
}

TEST_CASE("Analyzer: 前提——config_db 引數位置的未知巨集：樹裡唯一的 error 是 1 筆 UnknownDirective，這筆 set 抽不到",
          "[analyzer]") {
    // 行為紀錄。未知巨集 `UNKNOWN_M 沒吃引數（後面是 `,`），token 被拿掉後該引數變空，編譯端不產生這筆 set。
    // 對 macro 述語：K 會收到 `UNKNOWN_M，而 set 消失 → 這是使用者打壞 field 名稱巨集的典型形狀。
    const std::string text = premiseConfigPkg(kPremiseSetUnknownArg);
    auto codes = textTreeErrors(text);
    REQUIRE(codes.size() == 1);
    CHECK(codes[0] == slang::diag::UnknownDirective);
    CHECK(userEntriesOf(text).empty());
}

TEST_CASE("Analyzer: 前提（F6）——config_db 型別參數位置的未知巨集：樹裡唯一的 error 是 1 筆 UnknownDirective，型別退成預設的 int",
          "[analyzer]") {
    // 行為紀錄。#(`UNKNOWN_T) 的 token 被拿掉變成 #()，uvm_config_db 自己的 T 預設值（實測 resolvedTypeName 是 int）生效，
    // 於是這筆 set 以 int 進模型；fromDefaultParameters 為假（該旗標指外層 class 的預設特化，不是這個）。
    const std::string text = premiseConfigPkg(kPremiseSetUnknownType);
    auto codes = textTreeErrors(text);
    REQUIRE(codes.size() == 1);
    CHECK(codes[0] == slang::diag::UnknownDirective);
    auto entries = userEntriesOf(text);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].fieldName == "kt");
    CHECK(entries[0].resolvedTypeName == "int");
    CHECK_FALSE(entries[0].fromDefaultParameters);
}
