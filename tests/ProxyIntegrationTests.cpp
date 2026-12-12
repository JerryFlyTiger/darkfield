// darkfield-lsp 的整合測試（設計稿 05 §5「整合測試」、§6 P3）：起真的 darkfield-lsp，
// 背後接假的 slang-server（tests/fake/fake_slang.cpp），從 client 那一側驅動。
//
// P3 只接 slang：分析程序還沒接（P4、P5），補全只問 slang。

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "proxy/Child.h"
#include "proxy/Framing.h"

// const json 上取欄位不用 ["key"]：規則見 tests/McpTests.cpp「config_db_map 的 returnValueUse 欄位」那段註解。

using namespace darkfield;
using json = nlohmann::ordered_json;
using namespace std::chrono_literals;

namespace {

constexpr auto kTimeout = 10s;

std::string rawFrame(const std::string& body) {
    return "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}

std::string frameOf(const json& j) {
    return rawFrame(j.dump());
}

json request(int id, const std::string& method, const json& params = json::object()) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
}

json notification(const std::string& method, const json& params = json::object()) {
    return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool processGone(pid_t pid) {
    auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (::kill(pid, 0) != 0 && errno == ESRCH)
            return true;
        ::usleep(10 * 1000);
    }
    return false;
}

/// 一個 client：起 darkfield-lsp，寫它的 stdin、讀它的 stdout。
class Session {
public:
    struct StuckSlang {};
    explicit Session(StuckSlang) : Session({}, true) {}

    /// 在 PATH 最前面放一個名叫 slang-server 的假 slang，照 extraArgs 啟動（決策 52：沒給
    /// --slang-server 就找 PATH）。
    struct SlangOnPath {};
    Session(SlangOnPath, std::vector<std::string> extraArgs)
        : Session(std::move(extraArgs), false, true) {}

    /// 接上真的 darkfield-analyzer（P5）。fault 設進 DF_ANALYZER_FAULT（空字串表示不注入）。
    /// 退避基準縮成 20 ms，重啟測試才不必等秒級的時間。
    struct WithAnalyzer {
        std::string fault;
        std::vector<std::string> extraArgs;
        /// false：不帶 --analyzer，讓 darkfield-lsp 自己找（同目錄，再來 PATH）。
        bool explicitPath = true;
        /// 空字串：用建置出來的 darkfield-lsp。
        std::string lspPath;
    };
    explicit Session(WithAnalyzer a)
        : Session(std::move(a.extraArgs), false, false, std::move(a.fault), a.explicitPath,
                  std::move(a.lspPath)) {}

    /// analyzerFault 為 nullopt 時不接分析程序（--no-analyzer）：P3 的測試都以此為前提。
    explicit Session(std::vector<std::string> extraArgs = {}, bool stuckSlang = false,
                     bool slangOnPath = false, std::optional<std::string> analyzerFault = std::nullopt,
                     bool explicitAnalyzerPath = true, std::string lspPath = "")
        : stuckSlang_(stuckSlang) {
        auto dir = std::filesystem::temp_directory_path() /
                   ("df-proxy-" + std::to_string(::getpid()) + "-" + std::to_string(counter_++));
        std::filesystem::create_directories(dir);
        dir_ = dir;
        if (slangOnPath) {
            std::filesystem::create_directories(dir / "bin");
            std::filesystem::create_symlink(FAKE_SLANG_PATH, dir / "bin" / "slang-server");
            const char* old = std::getenv("PATH");
            savedPath_ = old ? old : "";
            ::setenv("PATH", ((dir / "bin").string() + ":" + savedPath_).c_str(), 1);
            restorePath_ = true;
        }
        ::setenv("FAKE_SLANG_LOG", (dir / "slang-stdin.bin").c_str(), 1);
        ::setenv("FAKE_SLANG_PIDFILE", (dir / "slang.pid").c_str(), 1);
        if (stuckSlang_)
            ::setenv("FAKE_SLANG_STUCK", "1", 1);
        else
            ::unsetenv("FAKE_SLANG_STUCK");
        ::setenv("DF_ANALYZER_PIDFILE", (dir / "analyzer.pid").c_str(), 1);
        if (analyzerFault && !analyzerFault->empty())
            ::setenv("DF_ANALYZER_FAULT", analyzerFault->c_str(), 1);
        else
            ::unsetenv("DF_ANALYZER_FAULT");
        // slang 重啟的退避縮成 20 ms（§4.1）。要別的值的測試在 extraArgs 裡再給一次，後者生效。
        std::vector<std::string> argv{lspPath.empty() ? std::string(DARKFIELD_LSP_PATH) : lspPath,
                                      "--slang-backoff-ms", "20"};
        if (analyzerFault && explicitAnalyzerPath)
            argv.insert(argv.end(), {"--analyzer", DARKFIELD_ANALYZER_PATH});
        if (analyzerFault)
            argv.insert(argv.end(), {"--uvm-src", DARKFIELD_UVM_SRC_DIR, "--analyzer-backoff-ms", "20"});
        else
            argv.push_back("--no-analyzer");
        if (extraArgs.empty() && !slangOnPath)
            argv.insert(argv.end(), {"--slang-server", FAKE_SLANG_PATH});
        else
            argv.insert(argv.end(), extraArgs.begin(), extraArgs.end());
        auto spawned = ChildProcess::spawn(argv);
        if (restorePath_) // 子程序已經帶走 PATH，測試程序本身立刻還原
            ::setenv("PATH", savedPath_.c_str(), 1);
        REQUIRE(spawned.child);
        proxy_ = std::move(spawned.child);
    }

    ~Session() {
        proxy_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void send(const std::string& bytes) {
        size_t done = 0;
        while (done < bytes.size()) {
            ssize_t n = ::write(proxy_->stdinFd(), bytes.data() + done, bytes.size() - done);
            REQUIRE(n > 0);
            done += size_t(n);
        }
    }

    /// 讀下一則完整的 frame（原始位元組）。逾時或 EOF 回 nullopt。
    std::optional<FrameDecoder::Result> next(std::chrono::milliseconds timeout = kTimeout) {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            auto r = decoder_.next();
            if (r.status == FrameDecoder::Status::Message)
                return r;
            REQUIRE(r.status == FrameDecoder::Status::NeedMore);
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (left.count() <= 0)
                return std::nullopt;
            pollfd p{proxy_->stdoutFd(), POLLIN, 0};
            if (::poll(&p, 1, int(left.count())) <= 0)
                continue;
            char buf[65536];
            ssize_t n = ::read(proxy_->stdoutFd(), buf, sizeof(buf));
            if (n <= 0)
                return std::nullopt;
            decoder_.feed(std::string_view(buf, size_t(n)));
        }
    }

    json nextJson() {
        auto r = next();
        REQUIRE(r);
        return json::parse(r->body);
    }

    void closeStdin() { proxy_->closeStdin(); }
    void closeStdout() { proxy_->closeStdout(); }
    std::optional<int> waitExit() { return proxy_->waitFor(kTimeout); }
    std::string slangReceived() const { return readFile(dir_ / "slang-stdin.bin"); }

    /// 分析程序每次啟動寫一行 pid（DF_ANALYZER_PIDFILE）。
    std::vector<pid_t> analyzerPids() const {
        std::ifstream in(dir_ / "analyzer.pid");
        std::vector<pid_t> out;
        int pid = 0;
        while (in >> pid)
            out.push_back(pid_t(pid));
        return out;
    }

    /// 等到至少 atLeast 個分析程序寫了 pid，最多 timeout；逾時就回當下讀到的。分析程序在 main
    /// 開頭才寫，可能晚於代理回出的第一則訊息（2026-10-05 load 約 50 實測讀到 0 個；很可能是剛 link
    /// 的執行檔第一次執行的成本，間接證據見 docs/log/2026-10-09.md）。
    std::vector<pid_t> waitAnalyzerPids(size_t atLeast = 1,
                                        std::chrono::milliseconds timeout = std::chrono::seconds(10)) const {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (analyzerPids().size() < atLeast && std::chrono::steady_clock::now() < deadline)
            ::usleep(50 * 1000);
        return analyzerPids();
    }

    /// 讀訊息直到 pred 成立（回傳那一則）；讀到的其他訊息存進 seen()。逾時 REQUIRE 失敗。
    template <typename Pred>
    json waitFor(Pred pred, std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (true) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            REQUIRE(left.count() > 0);
            auto r = next(left);
            REQUIRE(r);
            json j = json::parse(r->body);
            if (pred(j))
                return j;
            seen_.push_back(j);
        }
    }
    const std::vector<json>& seen() const { return seen_; }
    const std::filesystem::path& dir() const { return dir_; }

    /// 在 PATH 最前面加一個目錄（spawn 之前設、之後還原；給「找 PATH 的 darkfield-analyzer」用）。
    static std::string prependPath(const std::filesystem::path& dir) {
        const char* old = std::getenv("PATH");
        std::string saved = old ? old : "";
        ::setenv("PATH", (dir.string() + ":" + saved).c_str(), 1);
        return saved;
    }

    /// 第一個 slang 的 pid。
    pid_t slangPid() const {
        auto pids = slangPids();
        return pids.empty() ? 0 : pids.front();
    }

    /// 每個啟動過的 slang 的 pid，依啟動順序（FAKE_SLANG_PIDFILE 一行一個）。
    std::vector<pid_t> slangPids() const {
        std::ifstream in(dir_ / "slang.pid");
        std::vector<pid_t> out;
        int pid = 0;
        while (in >> pid)
            out.push_back(pid_t(pid));
        return out;
    }

    /// initialize → 回應 → initialized → logMessage 通知。回傳 initialize 的回應。
    json handshake() {
        send(frameOf(request(1, "initialize", {{"processId", nullptr}, {"rootUri", nullptr},
                                               {"capabilities", json::object()}})));
        json init = nextJson();
        send(frameOf(notification("initialized")));
        json ready = nextJson();
        CHECK(ready["method"] == "window/logMessage");
        return init;
    }

private:
    static inline int counter_ = 0;
    bool stuckSlang_ = false;
    std::vector<json> seen_;
    bool restorePath_ = false;
    std::string savedPath_;
    std::filesystem::path dir_;
    std::unique_ptr<ChildProcess> proxy_;
    FrameDecoder decoder_;
};

} // namespace

TEST_CASE("darkfield-lsp: client 送的位元組原樣到達 slang", "[proxy][integration]") {
    Session s;
    std::vector<std::string> frames = {
        frameOf(request(1, "initialize", {{"capabilities", json::object()}})),
        frameOf(notification("initialized")),
        frameOf(request(2, "textDocument/hover",
                        {{"textDocument", {{"uri", "file:///a.sv"}}},
                         {"position", {{"line", 0}, {"character", 0}}}})),
        frameOf(notification("textDocument/didOpen",
                             {{"textDocument", {{"uri", "file:///a.sv"}, {"text", "中文 😀\r\n"}}}})),
        frameOf(request(3, "workspace/executeCommand",
                        {{"command", "slang.setBuildFile"}, {"arguments", json::array({"a.f"})}})),
        frameOf(request(4, "shutdown", nullptr)),
        frameOf(notification("exit", nullptr)),
    };
    std::string all;
    for (const auto& f : frames) {
        s.send(f);
        all += f;
    }
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
    CHECK(s.slangReceived() == all);
}

TEST_CASE("darkfield-lsp: client 宣告 utf-8 時，假 slang 收到的 initialize 不含 utf-8", "[proxy][integration][encoding]") {
    Session s;
    s.send(frameOf(request(1, "initialize",
                           {{"capabilities", {{"general", {{"positionEncodings", json::array({"utf-8", "utf-16"})}}}}}})));
    s.send(frameOf(notification("initialized")));
    s.send(frameOf(request(2, "shutdown", nullptr)));
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
    std::string received = s.slangReceived();
    CHECK(received.find("\"initialize\"") != std::string::npos);
    CHECK(received.find("utf-16") != std::string::npos);
    CHECK(received.find("utf-8\"") == std::string::npos);
}

TEST_CASE("darkfield-lsp: initialize 回應加上雙引號觸發字元，executeCommandProvider 不動",
          "[proxy][integration]") {
    Session s;
    json init = s.handshake();
    CHECK(init["id"] == 1);
    const json& caps = init["result"]["capabilities"];
    CHECK(caps.at("completionProvider").value("triggerCharacters", json()) == json::array({".", "\""}));
    CHECK(caps.at("executeCommandProvider").value("commands", json()) == json::array({"slang.setBuildFile"}));
    CHECK(init["result"]["serverInfo"]["name"] == "fake-slang");
}

TEST_CASE("darkfield-lsp: slang 的通知與回應原樣到達 client", "[proxy][integration]") {
    Session s;
    s.send(frameOf(request(1, "initialize", {{"capabilities", json::object()}})));
    s.next();
    s.send(frameOf(notification("initialized")));
    auto logMsg = s.next();
    REQUIRE(logMsg);
    // 假 slang 用 encodeFrame 送出（只有 Content-Length），代理轉出的位元組要一模一樣。
    json expectedLog{{"jsonrpc", "2.0"},
                     {"method", "window/logMessage"},
                     {"params", {{"type", 3}, {"message", "fake-slang ready"}}}};
    CHECK(logMsg->raw == encodeFrame(expectedLog.dump()));

    s.send(frameOf(request(2, "textDocument/hover", json::object())));
    auto hover = s.next();
    REQUIRE(hover);
    json expected{{"jsonrpc", "2.0"}, {"id", 2}, {"result", {{"echo", "textDocument/hover"}}}};
    CHECK(hover->raw == encodeFrame(expected.dump()));
}

TEST_CASE("darkfield-lsp: 還沒有分析程序時，補全只問 slang，結果原樣轉出", "[proxy][integration]") {
    Session s;
    s.handshake();
    s.send(frameOf(request(5, "textDocument/completion",
                           {{"textDocument", {{"uri", "file:///a.sv"}}},
                            {"position", {{"line", 0}, {"character", 0}}}})));
    auto r = s.next();
    REQUIRE(r);
    json expected{{"jsonrpc", "2.0"}, {"id", 5}, {"result", {{"echo", "textDocument/completion"}}}};
    CHECK(r->raw == encodeFrame(expected.dump()));
}

TEST_CASE("darkfield-lsp: 兩個方向同時有大訊息，不會互相卡死", "[proxy][integration]") {
    // 代理若用阻塞寫：卡在寫 client 的大訊息給 slang，slang 同時卡在寫大回應給代理。
    Session s;
    s.handshake();
    constexpr size_t kBig = 4 * 1024 * 1024; // 遠大於 pipe 緩衝（Linux 預設 64 KiB）
    // 先讓 slang 開始回一個大結果，再送一個大通知給 slang，最後才開始讀。
    s.send(frameOf(request(7, "fake/big", {{"size", kBig}})));
    s.send(frameOf(notification("textDocument/didOpen",
                                {{"textDocument", {{"uri", "file:///big.sv"},
                                                   {"text", std::string(kBig, 'y')}}}})));
    s.send(frameOf(request(8, "textDocument/hover", json::object())));
    json big = s.nextJson();
    CHECK(big["id"] == 7);
    CHECK(big["result"].get<std::string>().size() == kBig);
    json hover = s.nextJson();
    CHECK(hover["id"] == 8);
}

TEST_CASE("darkfield-lsp: shutdown 加 exit，代理以 slang 的 exit status 結束", "[proxy][integration]") {
    Session s;
    s.handshake();
    s.send(frameOf(request(9, "shutdown", nullptr)));
    CHECK(s.nextJson()["id"] == 9);
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-lsp: client 關掉 stdin，代理與 slang 都結束，不留孤兒", "[proxy][integration]") {
    Session s;
    s.handshake();
    pid_t slang = s.slangPid();
    REQUIRE(slang > 0);
    s.closeStdin();
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0); // 假 slang 讀到 EOF 以 0 結束
    CHECK(processGone(slang));
}

TEST_CASE("darkfield-lsp: initialize 之前 slang 就當掉，代理以它的 exit status 結束、不重啟",
          "[proxy][integration][restart]") {
    Session s;
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 7);
    CHECK(s.slangPids().size() == 1);
}

TEST_CASE("darkfield-lsp: shutdown 之後 slang 當掉，代理以它的 exit status 結束、不重啟",
          "[proxy][integration][restart]") {
    Session s;
    s.handshake();
    s.send(frameOf(request(9, "shutdown", nullptr)));
    CHECK(s.nextJson()["id"] == 9);
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 7);
    CHECK(s.slangPids().size() == 1);
}

TEST_CASE("darkfield-lsp: 找不到 slang-server，以 2 結束", "[proxy][integration]") {
    Session s({"--slang-server", "/nonexistent/slang-server-xyz"});
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 2);
}

TEST_CASE("darkfield-lsp: 不認得的參數，以 2 結束", "[proxy][integration]") {
    // 給一個能用的 slang：只給 --bogus 的話，忽略參數之後照樣因為 PATH 裡找不到 slang-server
    // 而以 2 結束，這條測試就分不出來（mutation P7 實測）。
    Session s({"--slang-server", FAKE_SLANG_PATH, "--bogus"});
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 2);
}

TEST_CASE("darkfield-lsp: client 送格式錯誤的 frame，代理以 1 結束，slang 不留孤兒", "[proxy][integration]") {
    Session s;
    s.handshake();
    pid_t slang = s.slangPid();
    s.send("Content-Length: abc\r\n\r\n{}");
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1);
    CHECK(processGone(slang));
}

TEST_CASE("darkfield-lsp: client 關掉讀端後代理寫 stdout，不被 SIGPIPE 殺掉", "[proxy][integration]") {
    // §1：代理不該死。寫到已關閉的 pipe 要當成 client 離開，正常收尾。
    Session s;
    s.handshake();
    pid_t slang = s.slangPid();
    s.closeStdout();
    s.send(frameOf(request(2, "textDocument/hover", json::object()))); // slang 的回應寫不出去
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0); // 被 SIGPIPE 殺掉會是 128 + 13
    CHECK(processGone(slang));
}

TEST_CASE("darkfield-lsp: 合法訊息與格式錯誤的 frame 同批到達，合法的仍送到 slang", "[proxy][integration]") {
    // P3 冷讀 #1（reviewer 實測）：原本 fatal 收尾時沒送完緩衝，這則合法請求直接消失。
    Session s;
    s.handshake();
    std::string hover = frameOf(request(2, "textDocument/hover", json::object()));
    s.send(hover + "Content-Length: abc\r\n\r\n{}"); // 同一次 write
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1);
    std::string received = s.slangReceived();
    CHECK(received.find(hover) != std::string::npos);
}

TEST_CASE("darkfield-lsp: slang 送來格式錯誤的 frame，之前的合法訊息仍送到 client", "[proxy][integration]") {
    Session s;
    s.handshake();
    s.send(frameOf(notification("fake/garbage")));
    json before = s.nextJson();
    CHECK(before["params"]["message"] == "before garbage");
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1);
}

TEST_CASE("darkfield-lsp: slang 卡住不讀時送來格式錯誤，給 client 的合法訊息仍送到", "[proxy][integration]") {
    // P3 第二輪冷讀 #1（reviewer 實測）：兩個 flush 共用一個期限，給 slang 的卡住就把期限吃光，
    // 給 client 的一個位元組都沒送。
    Session s{Session::StuckSlang{}};
    s.send(frameOf(notification("hello")) +
           frameOf(notification("textDocument/didOpen",
                                {{"textDocument", {{"uri", "file:///big.sv"},
                                                   {"text", std::string(200000, 'y')}}}})));
    json big = s.nextJson();
    CHECK(big["params"]["message"].get<std::string>().size() == 30000);
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1);
}

TEST_CASE("darkfield-lsp: 沒給 --slang-server，在 PATH 找 slang-server", "[proxy][integration]") {
    Session s(Session::SlangOnPath{}, {});
    json init = s.handshake();
    CHECK(init["result"]["serverInfo"]["name"] == "fake-slang");
}

TEST_CASE("darkfield-lsp: --slang-server 沒給路徑，以 2 結束", "[proxy][integration]") {
    // PATH 裡放一個能用的 slang-server：缺值被當成「沒給」時代理會正常啟動，測試才分得出來
    // （同 mutation P7 的教訓）。
    Session s(Session::SlangOnPath{}, {"--slang-server"});
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 2);
}

TEST_CASE("darkfield-lsp: client 卡住不讀時 client 送來格式錯誤，給 slang 的合法訊息仍送到", "[proxy][integration]") {
    // P3 第三輪冷讀 #2：「兩個方向各自有獨立的期限」原本沒有測試證明（mutation P17 實測全綠）。
    // client 不讀 stdout，給 client 的緩衝卡住，把 client 那邊的 flush 期限用光；給 slang 的
    // 合法請求仍要用自己的期限送到。
    Session s;
    s.handshake();
    s.send(frameOf(request(7, "fake/big", {{"size", 4 * 1024 * 1024}}))); // 回應塞滿給 client 的 pipe
    ::usleep(300 * 1000); // 讓代理把 slang 的大回應收進 toClient_
    std::string hover = frameOf(request(2, "textDocument/hover", json::object()));
    s.send(hover + "Content-Length: abc\r\n\r\n{}");
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1);
    CHECK(s.slangReceived().find(hover) != std::string::npos);
}

// ---- P5：接上分析程序（設計稿 05 §2.1、§4、§5）----

namespace {

const std::string kSetFile = R"sv(package pa;
  import uvm_pkg::*;
  class env_c;
    function void build();
      uvm_config_db#(int)::set(null, "*", "vif_key", 1);
    endfunction
  endclass
endpackage
)sv";

// CFGDB-001 真陽性（設計稿 08 §5）：同一個 field，set 是 int、get 是 bit。形狀同
// tests/AnalyzerTests.cpp 的 mismatchFile()，這裡的編譯連結 slang 的是 darkfield-analyzer
// 子程序而不是這個測試執行檔（darkfield_proxy_tests 不連結 slang，見 tests/CMakeLists.txt），
// 所以在這裡另外複製一份形狀相同的產生器。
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

// 第 5 行（0 起算）停在 field 名稱字串裡。
const std::string kGetFile = "package pb;\n"
                             "  import uvm_pkg::*;\n"
                             "  class drv_c extends uvm_component;\n"
                             "    function void build();\n"
                             "      int v;\n"
                             "      uvm_config_db#(int)::get(this, \"\", \"vi\n"
                             "    endfunction\n"
                             "  endclass\n"
                             "endpackage\n";

void openDocs(Session& s) {
    s.send(frameOf(notification("textDocument/didOpen",
                                {{"textDocument", {{"uri", "file:///ws/a.sv"}, {"languageId", "systemverilog"},
                                                   {"version", 1}, {"text", kSetFile}}}})));
    s.send(frameOf(notification("textDocument/didOpen",
                                {{"textDocument", {{"uri", "file:///ws/b.sv"}, {"languageId", "systemverilog"},
                                                   {"version", 1}, {"text", kGetFile}}}})));
}

json completeAt(Session& s, int id) {
    s.send(frameOf(request(id, "textDocument/completion",
                           {{"textDocument", {{"uri", "file:///ws/b.sv"}}},
                            {"position", {{"line", 5}, {"character", 200}}}})));
    return s.waitFor([&](const json& j) { return j.value("id", json()) == id; });
}

/// Darkfield 在 field 名稱位置回的候選之一。hasDarkfieldItem 與檢查標記的迴圈共用，避免只改一邊而迴圈空轉。
constexpr const char* kDarkfieldLabel = "vif_key";

bool hasDarkfieldItem(const json& response) {
    const json& r = response.at("result");
    if (!r.is_array())
        return false;
    for (const json& item : r)
        if (item.value("label", "") == kDarkfieldLabel)
            return true;
    return false;
}

/// 重試補全，直到出現 Darkfield 的候選（分析程序要先編完）。回傳下一個可用的 id。
/// hit 不為空指標時，把命中的那份 response 存進去。
int waitForDarkfield(Session& s, int id, json* hit = nullptr) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        json response = completeAt(s, id++);
        if (hasDarkfieldItem(response)) {
            if (hit)
                *hit = response;
            return id;
        }
        ::usleep(100 * 1000);
    }
    FAIL("30 秒內沒有出現 Darkfield 的候選");
    return id;
}

bool isAnalyzerGiveUp(const json& j) {
    return j.value("method", "") == "window/logMessage" &&
           j.at("params").value("message", "").find("不再重啟") != std::string::npos;
}

} // namespace

TEST_CASE("darkfield-lsp: 接上分析程序，field 名稱字串裡回 Darkfield 的候選", "[proxy][integration][analyzer]") {
    Session s{Session::WithAnalyzer{}};
    s.handshake();
    openDocs(s);
    json hit;
    int id = waitForDarkfield(s, 100, &hit);
    // Darkfield 的候選帶 data.darkfield（boolean true），RTLume 靠它分辨來源。
    // hit 是 waitForDarkfield 命中的那份，命中條件就是含 kDarkfieldLabel，所以不再另外檢查「有找到」。
    REQUIRE(hit["result"].is_array());
    for (const json& it : hit["result"])
        if (it.value("label", "") == kDarkfieldLabel)
            CHECK(it.value("data", json()) == json{{"darkfield", true}});
    // slang 的其他功能照常
    s.send(frameOf(request(id, "textDocument/hover", json::object())));
    CHECK(s.waitFor([&](const json& j) { return j.value("id", json()) == id; })["result"]["echo"] ==
          "textDocument/hover");
    s.send(frameOf(request(id + 1, "shutdown", nullptr)));
    s.waitFor([&](const json& j) { return j.value("id", json()) == id + 1; });
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-lsp: 分析程序被 SIGKILL，轉送照常、補全退回 slang，重啟後重送文件", "[proxy][integration][analyzer]") {
    Session s{Session::WithAnalyzer{}};
    s.handshake();
    openDocs(s);
    int id = waitForDarkfield(s, 100);
    auto pids = s.analyzerPids();
    REQUIRE(pids.size() == 1);
    REQUIRE(::kill(pids[0], SIGKILL) == 0);

    // hover 仍然有回應
    s.send(frameOf(request(id, "textDocument/hover", json::object())));
    CHECK(s.waitFor([&](const json& j) { return j.value("id", json()) == id; })["result"]["echo"] ==
          "textDocument/hover");
    // 重啟後重送了文件（df/initialize + didOpen），重新編完又有 Darkfield 的候選
    waitForDarkfield(s, id + 1);
    CHECK(s.analyzerPids().size() >= 2);
}

TEST_CASE("darkfield-lsp: 分析程序每次補全都當掉，代理不死、slang 的回應全部到達，5 次後不再重啟",
          "[proxy][integration][analyzer]") {
    Session s{Session::WithAnalyzer{"crash-on-complete"}};
    s.handshake();
    openDocs(s);
    for (int i = 0; i < 10; ++i) {
        json r = completeAt(s, 200 + i);
        CHECK(r["result"]["echo"] == "textDocument/completion"); // slang 的結果原樣
        ::usleep(100 * 1000); // 讓退避到期、分析程序重啟
    }
    // 放棄時用 window/logMessage 記一行
    bool gaveUp = std::any_of(s.seen().begin(), s.seen().end(), isAnalyzerGiveUp);
    if (!gaveUp)
        s.waitFor(isAnalyzerGiveUp, std::chrono::seconds(5));
    CHECK(s.analyzerPids().size() == 5);
    // 代理仍然活著、正常結束
    s.send(frameOf(request(300, "shutdown", nullptr)));
    s.waitFor([](const json& j) { return j.value("id", json()) == 300; });
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-lsp: 代理合併 slang 與 Darkfield 的診斷，沒問題的文件原樣轉送",
          "[proxy][integration][analyzer][lsp_diagnostics]") {
    // 設計稿 08 §5：假 slang 在 didOpen 後送一筆固定診斷，真的分析程序另外編出 CFGDB-001。
    ::setenv("FAKE_SLANG_DIAGNOSTICS", "1", 1);
    struct UnsetGuard {
        ~UnsetGuard() { ::unsetenv("FAKE_SLANG_DIAGNOSTICS"); }
    } unsetGuard;

    Session s{Session::WithAnalyzer{}};
    s.handshake();
    s.send(frameOf(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///ws/m.sv"}, {"languageId", "systemverilog"}, {"version", 1},
                           {"text", mismatchFile("pProxyMerge")}}}})));
    s.send(frameOf(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///ws/clean.sv"}, {"languageId", "systemverilog"}, {"version", 1},
                           {"text", "package clean_pkg;\nendpackage\n"}}}})));

    // 期待的 fake slang 通知（見 tests/fake/fake_slang.cpp 的 FAKE_SLANG_DIAGNOSTICS 分支），
    // 用來比對「沒有 Darkfield 診斷的文件收到的 raw 與假 slang 送出的完全相同」。
    auto fakeSlangNoteFor = [](const std::string& uri) {
        return json{{"jsonrpc", "2.0"},
                    {"method", "textDocument/publishDiagnostics"},
                    {"params",
                     {{"uri", uri},
                      {"version", 1},
                      {"diagnostics",
                       json::array({{{"range",
                                      {{"start", {{"line", 0}, {"character", 0}}},
                                       {"end", {{"line", 0}, {"character", 1}}}}},
                                     {"severity", 1},
                                     {"message", "fake-slang-diag"}}})}}}};
    };

    std::optional<FrameDecoder::Result> cleanFrame;
    std::optional<FrameDecoder::Result> mergedFrame;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((!cleanFrame || !mergedFrame) && std::chrono::steady_clock::now() < deadline) {
        auto r = s.next(std::chrono::milliseconds(500));
        if (!r)
            continue;
        json j = json::parse(r->body);
        if (j.value("method", "") != "textDocument/publishDiagnostics")
            continue;
        const json& diags = j["params"]["diagnostics"];
        std::string uri = j["params"].value("uri", "");
        if (uri == "file:///ws/clean.sv" && !cleanFrame)
            cleanFrame = r;
        if (uri == "file:///ws/m.sv" && diags.is_array() && diags.size() >= 2)
            mergedFrame = r;
    }
    REQUIRE(cleanFrame);
    REQUIRE(mergedFrame);

    CHECK(cleanFrame->raw == encodeFrame(fakeSlangNoteFor("file:///ws/clean.sv").dump()));

    json merged = json::parse(mergedFrame->body);
    CHECK_FALSE(merged["params"].contains("version"));
    bool hasFakeSlang = false, hasCfgdb = false;
    for (const auto& d : merged["params"]["diagnostics"]) {
        if (d.value("message", "") == "fake-slang-diag")
            hasFakeSlang = true;
        if (d.value("code", "") == "CFGDB-001") {
            hasCfgdb = true;
            // relatedInformation 經代理原樣轉送：指向同檔第 5 行（0 起算）的 set。
            REQUIRE(d.contains("relatedInformation"));
            REQUIRE(d["relatedInformation"].size() == 1);
            const json& rel = d["relatedInformation"][0];
            CHECK(rel["location"]["uri"] == "file:///ws/m.sv");
            CHECK(rel["location"]["range"]["start"]["line"] == 5);
            CHECK_FALSE(rel.value("message", "").empty());
        }
    }
    CHECK(hasFakeSlang);
    CHECK(hasCfgdb);
}

TEST_CASE("darkfield-lsp: 分析程序放棄前已送過合併通知，放棄後重送不含 CFGDB-001",
          "[proxy][integration][analyzer][lsp_diagnostics]") {
    // 設計稿 08 D7：沿用「分析程序每次補全都當掉…5 次後不再重啟」的手法（上面那條測試），
    // 差別是先讓第一個分析程序有機會編完一次（不送任何補全請求，只等背景編譯），
    // 拿到含 CFGDB-001 的通知之後，再用同樣的 crash-on-complete 手法逼它放棄。
    Session s{Session::WithAnalyzer{"crash-on-complete"}};
    s.handshake();
    s.send(frameOf(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///ws/m.sv"}, {"languageId", "systemverilog"}, {"version", 1},
                           {"text", mismatchFile("pProxyGiveUp")}}}})));

    auto hasCfgdb001 = [](const json& j) {
        if (j.value("method", "") != "textDocument/publishDiagnostics")
            return false;
        if (j.at("params").value("uri", "") != "file:///ws/m.sv")
            return false;
        for (const auto& d : j.at("params").at("diagnostics"))
            if (d.value("code", "") == "CFGDB-001")
                return true;
        return false;
    };
    s.waitFor(hasCfgdb001, std::chrono::seconds(30)); // 放棄前先收到含 CFGDB-001 的通知

    for (int i = 0; i < 10; ++i) {
        completeAt(s, 500 + i);
        ::usleep(100 * 1000); // 讓退避到期、分析程序重啟
    }
    bool gaveUp = std::any_of(s.seen().begin(), s.seen().end(), isAnalyzerGiveUp);
    if (!gaveUp)
        s.waitFor(isAnalyzerGiveUp, std::chrono::seconds(5));
    CHECK(s.analyzerPids().size() == 5);

    // 放棄之後重送：同一個 uri 再出現一則不含 CFGDB-001 的通知。
    auto clearedOfCfgdb001 = [](const json& j) {
        if (j.value("method", "") != "textDocument/publishDiagnostics")
            return false;
        if (j.at("params").value("uri", "") != "file:///ws/m.sv")
            return false;
        for (const auto& d : j.at("params").at("diagnostics"))
            if (d.value("code", "") == "CFGDB-001")
                return false;
        return true;
    };
    bool alreadyCleared = std::any_of(s.seen().begin(), s.seen().end(), clearedOfCfgdb001);
    if (!alreadyCleared)
        s.waitFor(clearedOfCfgdb001, std::chrono::seconds(5));
}

TEST_CASE("darkfield-lsp: 分析程序不回應，補全在期限後回 slang 的結果", "[proxy][integration][analyzer]") {
    Session s{Session::WithAnalyzer{"hang-on-complete"}};
    s.handshake();
    openDocs(s);
    // 先等分析程序寫了 pid 才送補全，後面的「不重啟」才知道要盯哪一個程序。mutation H2 實測：
    // 第一個分析程序在 150 ms 期限到時可能還沒寫 pid（E2 系列單獨跑這條時，實測成因是剛 link 的執行檔
    // 第一次執行要幾百 ms；電池裡判 MISMATCH 那次沒有歸因。見 docs/log/2026-10-09.md），
    // 被收掉後 pid 檔只剩重啟後那一個，
    // 數量與存活兩道檢查都會過。
    auto pids = s.waitAnalyzerPids();
    REQUIRE(pids.size() == 1);
    for (int i = 0; i < 3; ++i) {
        auto start = std::chrono::steady_clock::now();
        json r = completeAt(s, 400 + i);
        CHECK(r["result"]["echo"] == "textDocument/completion");
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    }
    // 沒回應不等於死掉，不重啟。這是鎖定現況，不是設計定案：卡住不偵測是已知限制，
    // 見 docs/backlog.md「分析程序卡住（活著但不回應）時不會被偵測或重啟」，那邊改了這裡要一起改。
    // 重啟的退避只有 20 ms，給第二個 pid 2 秒現形（mutation H2）：不等的話，補全 2、3 落在
    // 退避期間由 slang 當場回，新程序還沒寫 pid 就檢查完了。
    CHECK(s.waitAnalyzerPids(2, std::chrono::seconds(2)).size() == 1);
    // 第一個分析程序仍然活著：不靠第二個多快寫 pid。要放在等待之後，被收掉的程序回收前
    // 是殭屍，kill(pid, 0) 仍會成功。
    CHECK(::kill(pids[0], 0) == 0);
}

TEST_CASE("darkfield-lsp: 找不到分析程序，照常轉送，5 次後放棄", "[proxy][integration][analyzer]") {
    Session s{Session::WithAnalyzer{"", {"--analyzer", "/nonexistent/darkfield-analyzer-xyz",
                                         "--slang-server", FAKE_SLANG_PATH}}};
    s.handshake();
    s.waitFor(isAnalyzerGiveUp, std::chrono::seconds(10));
    s.send(frameOf(request(5, "textDocument/completion",
                           {{"textDocument", {{"uri", "file:///ws/b.sv"}}},
                            {"position", {{"line", 0}, {"character", 0}}}})));
    CHECK(s.waitFor([](const json& j) { return j.value("id", json()) == 5; })["result"]["echo"] ==
          "textDocument/completion");
}

TEST_CASE("darkfield-lsp: 沒給 --analyzer，用同目錄的 darkfield-analyzer", "[proxy][integration][analyzer]") {
    // 第一輪冷讀 #2：使用者實際執行時走的就是這條路，原本沒有測試。
    Session s{Session::WithAnalyzer{"", {}, /*explicitPath=*/false}};
    s.handshake();
    openDocs(s);
    waitForDarkfield(s, 100);
    CHECK(s.analyzerPids().size() == 1);
}

TEST_CASE("darkfield-lsp: 同目錄沒有 darkfield-analyzer，找 PATH", "[proxy][integration][analyzer]") {
    // 把 darkfield-lsp 複製到一個沒有 darkfield-analyzer 的目錄（複製而非 symlink：
    // 兩個平台都會解開 symlink（Linux /proc/self/exe、macOS realpath），找到的就又是建置目錄）。
    // PATH 上放一個 darkfield-analyzer。
    auto dir = std::filesystem::temp_directory_path() / ("df-lsp-copy-" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir / "lsp");
    std::filesystem::create_directories(dir / "bin");
    std::filesystem::copy_file(DARKFIELD_LSP_PATH, dir / "lsp" / "darkfield-lsp",
                               std::filesystem::copy_options::overwrite_existing);
    std::filesystem::create_symlink(DARKFIELD_ANALYZER_PATH, dir / "bin" / "darkfield-analyzer");
    // 還原 PATH、刪暫存目錄都掛在解構子：REQUIRE 失敗（例如複製的執行檔起不來）時也要做，
    // 否則同一個測試程序裡後面的測試都會帶著被改過的 PATH（P5 第二輪冷讀 #1）。
    struct Restore {
        std::string path;
        std::filesystem::path dir;
        ~Restore() {
            ::setenv("PATH", path.c_str(), 1);
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } restore{Session::prependPath(dir / "bin"), dir};
    // 複本先空跑一次再進 Session。macOS 第一次執行新的執行檔前，syspolicyd 要先做 Gatekeeper
    // 掃描，而所有程序的掃描排同一條隊伍、一次一個：前面排著別的慢掃描時（2026-10-10 實測單次
    // 13–25 秒），這個複本要等整條隊伍，Session 的 10 秒逾時不夠。同一個檔案掃過就不再掃，所以
    // 在這裡付掉，上限放寬到 90 秒（ctest 每條 120 秒）。實測見 docs/log/2026-10-10.md。
    {
        // 給能用的 slang，理由同「不認得的參數，以 2 結束」：只給 --bogus 的話，忽略參數之後
        // 也可能因為 PATH 找不到 slang-server 而以 2 結束，exit 2 就分不出來。
        auto warm = ChildProcess::spawn(
            {(dir / "lsp" / "darkfield-lsp").string(), "--slang-server", FAKE_SLANG_PATH, "--bogus"});
        REQUIRE(warm.child);
        warm.child->closeStdin(); // 萬一沒擋下 --bogus 而開始轉送，讀到 EOF 也會結束
        auto code = warm.child->waitFor(std::chrono::seconds(90));
        {
            INFO("空跑複本 90 秒沒結束：Gatekeeper 掃描隊伍異常地長，或複本卡住");
            REQUIRE(code);
        }
        CHECK(*code == 2); // 複本確實跑起來，並拒絕了不認得的參數
    }
    Session s{Session::WithAnalyzer{"", {}, /*explicitPath=*/false, (dir / "lsp" / "darkfield-lsp").string()}};
    ::setenv("PATH", restore.path.c_str(), 1); // 子程序已經帶走 PATH
    s.handshake();
    CHECK(s.waitAnalyzerPids().size() == 1);
}

namespace {
/// 「沒給 --analyzer 時，同目錄優先於 PATH」的共用骨架：PATH 最前面放一個假的 darkfield-analyzer
/// （被叫到就寫 marker、exit 1），再啟動 darkfield-lsp。
/// bareName：true 時 PATH 另外加上 darkfield-lsp 所在目錄，以裸名稱 "darkfield-lsp" 啟動；
/// false 時在暫存目錄放 symlink 指向建置出來的 darkfield-lsp，用 symlink 的絕對路徑啟動。
void runSiblingAnalyzerCase(bool bareName) {
    auto dir = std::filesystem::temp_directory_path() /
               ((bareName ? "df-lsp-bare-" : "df-lsp-symlink-") + std::to_string(::getpid()));
    std::filesystem::create_directories(dir / "fake");
    auto marker = dir / "fake-analyzer-called";
    {
        std::ofstream sh(dir / "fake" / "darkfield-analyzer");
        sh << "#!/bin/sh\ntouch '" << marker.string() << "'\nexit 1\n";
    }
    std::filesystem::permissions(dir / "fake" / "darkfield-analyzer",
                                 std::filesystem::perms::owner_all);
    std::string lspPath = "darkfield-lsp";
    std::string extraPath;
    if (bareName) {
        extraPath = std::filesystem::path(DARKFIELD_LSP_PATH).parent_path().string();
    }
    else {
        std::filesystem::create_directories(dir / "link");
        std::filesystem::create_symlink(DARKFIELD_LSP_PATH, dir / "link" / "darkfield-lsp");
        lspPath = (dir / "link" / "darkfield-lsp").string();
    }
    // 還原 PATH、刪暫存目錄掛在解構子（同上一條測試的理由）。
    struct Restore {
        std::string path;
        std::filesystem::path dir;
        ~Restore() {
            ::setenv("PATH", path.c_str(), 1);
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } restore{Session::prependPath(dir / "fake"), dir};
    if (!extraPath.empty())
        ::setenv("PATH", ((dir / "fake").string() + ":" + extraPath + ":" + restore.path).c_str(), 1);
    Session s{Session::WithAnalyzer{"", {}, /*explicitPath=*/false, lspPath}};
    ::setenv("PATH", restore.path.c_str(), 1); // 子程序已經帶走 PATH
    s.handshake();
    CHECK(s.waitAnalyzerPids().size() == 1);
    CHECK_FALSE(std::filesystem::exists(marker)); // PATH 上的假分析程序不該被叫到
}
} // namespace

TEST_CASE("darkfield-lsp: 以裸名稱從 PATH 啟動，用同目錄的 darkfield-analyzer，不是 PATH 上較前面的",
          "[proxy][integration][analyzer]") {
    runSiblingAnalyzerCase(/*bareName=*/true);
}

TEST_CASE("darkfield-lsp: 以 symlink 啟動，用實體檔所在目錄的 darkfield-analyzer",
          "[proxy][integration][analyzer]") {
    runSiblingAnalyzerCase(/*bareName=*/false);
}

TEST_CASE("darkfield-lsp: 分析程序相關旗標缺值或格式錯誤，以 2 結束", "[proxy][integration]") {
    // 第一輪冷讀 #3。每一列前面都給能用的 --slang-server：參數被誤收時代理會正常啟動而不結束。
    for (std::vector<std::string> bad : {std::vector<std::string>{"--analyzer"},
                                         {"--uvm-src"},
                                         {"--analyzer-backoff-ms"},
                                         {"--analyzer-backoff-ms", "abc"},
                                         {"--analyzer-backoff-ms", "-5"},
                                         {"--analyzer-backoff-ms", "10x"}}) {
        std::vector<std::string> args{"--slang-server", FAKE_SLANG_PATH};
        args.insert(args.end(), bad.begin(), bad.end());
        INFO(bad.front() + (bad.size() > 1 ? " " + bad[1] : ""));
        Session s(args);
        auto code = s.waitExit();
        REQUIRE(code);
        CHECK(*code == 2);
    }
}

// ---- slang 重啟（設計稿 05 §4.1，決策 49，P5b） ----

namespace {

/// 測試期間設一個環境變數（子程序在建構 Session 時帶走），離開時還原。
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        const char* old = std::getenv(name);
        if (old)
            saved_ = old;
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (saved_)
            ::setenv(name_, saved_->c_str(), 1);
        else
            ::unsetenv(name_);
    }

private:
    const char* name_;
    std::optional<std::string> saved_;
};

json didOpen(const std::string& uri, const std::string& text) {
    return notification("textDocument/didOpen",
                        {{"textDocument", {{"uri", uri}, {"languageId", "systemverilog"}, {"version", 1}, {"text", text}}}});
}

bool isErrorFor(const json& j, int id) {
    return j.contains("id") && j.at("id") == id && j.contains("error") && j.at("error").value("code", json()) == -32803;
}

} // namespace

TEST_CASE("darkfield-lsp: slang 當掉，等它的請求回 RequestFailed，代理重啟它並重送狀態",
          "[proxy][integration][restart]") {
    Session s;
    s.handshake();
    s.send(frameOf(didOpen("file:///ws/a.sv", "module a; endmodule")));
    json build{{"command", "slang.setBuildFile"}, {"arguments", json::array({"/ws/build.f"})}};
    s.send(frameOf(request(5, "workspace/executeCommand", build)));
    CHECK(s.nextJson()["id"] == 5);
    s.send(frameOf(request(6, "fake/hang")));
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));

    s.waitFor([](const json& j) { return isErrorFor(j, 6); });
    // 新的 slang 收到 initialized 時送的 logMessage：重送序列走完了
    s.waitFor([](const json& j) { return j.value("method", "") == "window/logMessage"; });
    REQUIRE(s.slangPids().size() == 2);

    // 之後的請求照常由新的 slang 回答
    s.send(frameOf(request(7, "textDocument/hover", json::object())));
    json hover = s.waitFor([](const json& j) { return j.contains("id") && j.at("id") == 7; });
    CHECK(hover["result"] == json{{"echo", "textDocument/hover"}});

    // client 沒看到第二份 initialize 回應，也沒看到重送的 executeCommand 的回應
    for (const json& j : s.seen())
        CHECK_FALSE((j.contains("result") && j.at("result").is_object() && j.at("result").contains("capabilities")));
    for (const json& j : s.seen())
        CHECK_FALSE((j.contains("result") && j.at("result") == json{{"echo", "workspace/executeCommand"}}));

    // 新的 slang 收到的：initialize、initialized、didOpen（目前內容）、setBuildFile，依序
    std::string received = s.slangReceived();
    auto second = received.find("darkfield-restart-1");
    REQUIRE(second != std::string::npos);
    std::string tail = received.substr(second);
    auto posInitialized = tail.find("\"method\":\"initialized\"");
    auto posOpen = tail.find("module a; endmodule");
    auto posBuild = tail.find("/ws/build.f");
    CHECK(posInitialized != std::string::npos);
    CHECK(posOpen != std::string::npos);
    CHECK(posBuild != std::string::npos);
    CHECK(posInitialized < posOpen);
    CHECK(posOpen < posBuild);
    CHECK(processGone(s.slangPids()[0]));

    s.send(frameOf(request(9, "shutdown", nullptr)));
    s.waitFor([](const json& j) { return j.contains("id") && j.at("id") == 9; });
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
}

TEST_CASE("darkfield-lsp: slang 每次重啟都立刻崩潰，5 次後放棄、showMessage，代理不死",
          "[proxy][integration][restart]") {
    ScopedEnv crash("FAKE_SLANG_CRASH_ON_RESTART", "1");
    Session s;
    s.handshake();
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    json note = s.waitFor([](const json& j) { return j.value("method", "") == "window/showMessage"; });
    CHECK(note["params"]["type"] == 1);
    CHECK(s.slangPids().size() == 5); // 第一個加上 4 次重啟，全部死了

    // 放棄後：請求當場回錯誤，shutdown 回 null，exit 讓代理以 0 結束
    s.send(frameOf(request(10, "textDocument/hover", json::object())));
    s.waitFor([](const json& j) { return isErrorFor(j, 10); });
    s.send(frameOf(request(11, "shutdown", nullptr)));
    json down = s.waitFor([](const json& j) { return j.contains("id") && j.at("id") == 11; });
    CHECK(down.at("result").is_null());
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
    CHECK(s.slangPids().size() == 5);
    for (pid_t pid : s.slangPids())
        CHECK(processGone(pid));
}

TEST_CASE("darkfield-lsp: 放棄重啟後 client 直接關掉 stdin，代理以 1 結束", "[proxy][integration][restart]") {
    ScopedEnv crash("FAKE_SLANG_CRASH_ON_RESTART", "1");
    Session s;
    s.handshake();
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    s.waitFor([](const json& j) { return j.value("method", "") == "window/showMessage"; });
    s.closeStdin();
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 1); // 沒有 shutdown 就離開（LSP 3.17 exit）
}

TEST_CASE("darkfield-lsp: 等重啟期間 client 送 shutdown 與 exit，代理回 null 並以 0 結束、不再重啟",
          "[proxy][integration][restart]") {
    Session s({"--slang-backoff-ms", "60000", "--slang-server", FAKE_SLANG_PATH});
    s.handshake();
    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    REQUIRE(processGone(s.slangPid()));
    s.send(frameOf(request(12, "shutdown", nullptr)));
    json down = s.waitFor([](const json& j) { return j.contains("id") && j.at("id") == 12; });
    CHECK(down.at("result").is_null());
    s.send(frameOf(notification("exit", nullptr)));
    auto code = s.waitExit();
    REQUIRE(code);
    CHECK(*code == 0);
    CHECK(s.slangPids().size() == 1);
}

TEST_CASE("darkfield-lsp: 重啟後 slang 重複的動態註冊不轉給 client，重送期間的 showMessage 改成 logMessage",
          "[proxy][integration][restart]") {
    ScopedEnv reg("FAKE_SLANG_REGISTER", "1");
    ScopedEnv warn("FAKE_SLANG_WARN", "1");
    Session s;
    s.send(frameOf(request(1, "initialize", {{"processId", nullptr}, {"rootUri", nullptr},
                                             {"capabilities", json::object()}})));
    // 第一次啟動的警告照常跳給使用者
    s.waitFor([](const json& j) { return j.value("method", "") == "window/showMessage"; });
    s.waitFor([](const json& j) { return j.contains("id") && j.at("id") == 1; });
    s.send(frameOf(notification("initialized")));
    json first = s.waitFor([](const json& j) { return j.value("method", "") == "client/registerCapability"; });
    s.send(frameOf(json{{"jsonrpc", "2.0"}, {"id", first["id"]}, {"result", nullptr}}));
    s.waitFor([](const json& j) { return j.value("method", "") == "window/logMessage"; });

    s.send(frameOf(notification("fake/crash", {{"code", 7}})));
    json warning = s.waitFor([](const json& j) { return j.value("method", "") == "window/logMessage"; });
    CHECK(warning["params"]["message"] == "fake-slang version warning");
    json ready = s.waitFor([](const json& j) { return j.value("method", "") == "window/logMessage"; });
    CHECK(ready["params"]["message"] == "fake-slang ready");
    REQUIRE(s.slangPids().size() == 2);
    for (const json& j : s.seen()) {
        CHECK(j.value("method", "") != "client/registerCapability");
        CHECK(j.value("method", "") != "window/showMessage");
    }
    // 代理替 client 回了新 slang 的註冊請求。回應可能還在路上（看到 ready 不代表假 slang 已經
    // 讀到它），等它出現在紀錄裡，上限 10 秒（PS14 實測撞到的競態）。
    auto answered = [&] {
        std::string received = s.slangReceived();
        auto at = received.find("darkfield-restart-1");
        return at != std::string::npos &&
               received.find("{\"jsonrpc\":\"2.0\",\"id\":0,\"result\":null}", at) != std::string::npos;
    };
    auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!answered() && std::chrono::steady_clock::now() < deadline)
        ::usleep(10 * 1000);
    CHECK(answered());
}

namespace {

// 同 tests/AnalyzerTests.cpp 的 noMismatchFile()：set/get 型別一致，沒有 CFGDB-001。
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

/// uri 的 publishDiagnostics，含（wantCfgdb001 = true）或不含 CFGDB-001。
bool diagNoteFor(const json& j, const std::string& uri, bool wantCfgdb001) {
    if (j.value("method", "") != "textDocument/publishDiagnostics")
        return false;
    if (j.at("params").value("uri", "") != uri)
        return false;
    bool has = false;
    for (const auto& d : j.at("params").at("diagnostics"))
        if (d.value("code", "") == "CFGDB-001")
            has = true;
    return has == wantCfgdb001;
}

void openMismatchPair(Session& s) {
    s.send(frameOf(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///ws/m.sv"}, {"languageId", "systemverilog"}, {"version", 1},
                           {"text", mismatchFile("pRestartFix", "cfg_key")}}}})));
    s.send(frameOf(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///ws/m2.sv"}, {"languageId", "systemverilog"}, {"version", 1},
                           {"text", mismatchFile("pRestartFix2", "cfg_key2")}}}})));
}

void fixMDotSv(Session& s) {
    s.send(frameOf(notification(
        "textDocument/didChange",
        {{"textDocument", {{"uri", "file:///ws/m.sv"}, {"version", 2}}},
         {"contentChanges", json::array({{{"text", noMismatchFile("pRestartFix", "cfg_key")}}})}})));
}

} // namespace

TEST_CASE("darkfield-lsp: 對照組：分析程序沒死，didChange 修掉 CFGDB-001 後 client 收到清空",
          "[proxy][integration][analyzer][lsp_diagnostics]") {
    Session s{Session::WithAnalyzer{"", {"--slang-server", FAKE_SLANG_PATH, "--analyzer-backoff-ms", "2000"}}};
    s.handshake();
    openMismatchPair(s);
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m.sv", true); }, std::chrono::seconds(30));
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m2.sv", true); }, std::chrono::seconds(30));

    fixMDotSv(s);
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m.sv", false); }, std::chrono::seconds(30));
}

TEST_CASE("darkfield-lsp: 分析程序死掉期間 didChange 修掉 CFGDB-001，重啟後 client 仍應收到清空",
          "[proxy][integration][analyzer][lsp_diagnostics]") {
    Session s{Session::WithAnalyzer{"", {"--slang-server", FAKE_SLANG_PATH, "--analyzer-backoff-ms", "2000"}}};
    s.handshake();
    openMismatchPair(s);
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m.sv", true); }, std::chrono::seconds(30));
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m2.sv", true); }, std::chrono::seconds(30));
    const size_t mark = s.seen().size();

    auto pids = s.analyzerPids();
    REQUIRE(pids.size() == 1);
    REQUIRE(::kill(pids[0], SIGKILL) == 0);
    ::usleep(500 * 1000);
    fixMDotSv(s);
    // 退避 2000 ms：didChange 送出時新程序還沒起來（只有被殺的那個 pid）。
    REQUIRE(s.analyzerPids().size() == 1);

    // 正向同步信號：新程序編完並推播，m2 的 CFGDB-001 在 kill 之後再出現。
    s.waitFor([](const json& j) { return diagNoteFor(j, "file:///ws/m2.sv", true); }, std::chrono::seconds(30));
    CHECK(s.analyzerPids().size() >= 2);

    // 再排空約 2 秒（自己收，不用 waitFor，因為沒有訊息是正常結果）。
    std::vector<json> late;
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < until) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
        if (left.count() <= 0)
            break;
        auto r = s.next(left);
        if (!r)
            continue;
        late.push_back(json::parse(r->body));
    }

    bool cleared = false;
    for (size_t i = mark; i < s.seen().size(); ++i)
        cleared = cleared || diagNoteFor(s.seen()[i], "file:///ws/m.sv", false);
    for (const json& j : late)
        cleared = cleared || diagNoteFor(j, "file:///ws/m.sv", false);
    CHECK(cleared); // kill 之後 client 應收到 m.sv 不含 CFGDB-001 的通知
}
