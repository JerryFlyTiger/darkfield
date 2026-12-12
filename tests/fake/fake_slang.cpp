// 假的 slang-server，給 darkfield-lsp 的整合測試用（設計稿 05 §5「整合測試」）。
// 照固定腳本回應，不連結 slang。
//
// - 環境變數 FAKE_SLANG_LOG：把從 stdin 收到的**原始位元組**逐字 append 進這個檔案，
//   測試用它驗證「原樣轉送」。append：代理重啟 slang（§4.1）時兩個 slang 的輸入都留著。
// - initialize → 回一份固定的 capabilities（含 completionProvider、executeCommandProvider）。
// - initialized → 送一則 window/logMessage 通知（驗證 slang→client 的原樣轉送）。
// - shutdown → 回 null。exit → 以 0 結束。
// - fake/big（請求）→ 回一個長度為 params.size 的字串（驗證大訊息不會卡死）。
// - fake/crash（通知）→ 以 params.code 立刻結束，不回任何東西（模擬當掉）。
// - fake/hang（請求）→ 永遠不回（驗證 slang 死掉時等待中的請求回錯誤）。
// - fake/garbage（通知）→ 同一次 write 送出一則合法的 window/logMessage，緊接著一個格式錯誤的 frame。
// - 其他請求 → 回 {"echo": method}。其他通知 → 不理。
// - 環境變數 FAKE_SLANG_PIDFILE：啟動時把自己的 pid 以一行 append 進去，測試用它確認沒有留下
//   孤兒、數代理重啟了幾次 slang。
// - 環境變數 FAKE_SLANG_CRASH_ON_RESTART=1：pid 檔裡已經有別的 pid（也就是自己是被重啟的）時，
//   一啟動就以 5 結束。模擬「重啟後立刻崩潰」。
// - 環境變數 FAKE_SLANG_REGISTER=1：收到 initialized 時先送一則 client/registerCapability 請求
//   （id 0、註冊 id 固定，同 slang-server SlangServer.cpp:323），再送 logMessage。
// - 環境變數 FAKE_SLANG_WARN=1：回 initialize 之前先送一則 window/showMessage
//   （同 slang-server SlangServer.cpp:222 的 client 版本警告）。
// - 環境變數 FAKE_SLANG_STUCK=1：收到第一批位元組後停 300 ms（讓代理把 client 後續的大訊息
//   堆進緩衝），然後同一次 write 送出一則 30000 字元的合法 window/logMessage 加一個格式錯誤的
//   frame，之後**不再讀 stdin**，睡 30 秒才結束。模擬「slang 卡住不讀、又送出錯誤 frame」。
// - 環境變數 FAKE_SLANG_DIAGNOSTICS=1：收到 textDocument/didOpen 之後，送一則
//   textDocument/publishDiagnostics，帶開啟的 uri 與一筆固定診斷（message "fake-slang-diag"、
//   帶 version 欄位），模擬 slang 自己也會送診斷（設計稿 08 §5 整合測試）。
// - stdin EOF → 以 0 結束。

#include <cstdio>
#include <cstdlib>
#include <string>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "proxy/Framing.h"

using json = nlohmann::ordered_json;

namespace {

void writeAll(const std::string& bytes) {
    size_t done = 0;
    while (done < bytes.size()) {
        ssize_t n = ::write(STDOUT_FILENO, bytes.data() + done, bytes.size() - done);
        if (n <= 0)
            std::_Exit(10);
        done += size_t(n);
    }
}

void send(const json& message) {
    writeAll(darkfield::encodeFrame(message.dump()));
}

void respond(const json& id, json result) {
    send(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
}

} // namespace

int main() {
    if (const char* path = std::getenv("FAKE_SLANG_PIDFILE")) {
        bool restarted = false;
        if (FILE* f = std::fopen(path, "r")) {
            int pid = 0;
            restarted = std::fscanf(f, "%d", &pid) == 1;
            std::fclose(f);
        }
        if (FILE* f = std::fopen(path, "a")) {
            std::fprintf(f, "%d\n", int(::getpid()));
            std::fclose(f);
        }
        if (restarted && std::getenv("FAKE_SLANG_CRASH_ON_RESTART"))
            std::_Exit(5);
    }
    FILE* log = nullptr;
    if (const char* path = std::getenv("FAKE_SLANG_LOG"))
        log = std::fopen(path, "ab");

    darkfield::FrameDecoder decoder;
    char buf[65536];
    if (std::getenv("FAKE_SLANG_STUCK")) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0 && log) {
            std::fwrite(buf, 1, size_t(n), log);
            std::fflush(log);
        }
        ::usleep(300 * 1000);
        json big{{"jsonrpc", "2.0"},
                 {"method", "window/logMessage"},
                 {"params", {{"type", 3}, {"message", std::string(30000, 'z')}}}};
        writeAll(darkfield::encodeFrame(big.dump()) + "Content-Length: abc\r\n\r\n{}");
        ::sleep(30);
        return 0;
    }
    while (true) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n <= 0)
            break;
        if (log) {
            std::fwrite(buf, 1, size_t(n), log);
            std::fflush(log);
        }
        decoder.feed(std::string_view(buf, size_t(n)));
        while (true) {
            auto frame = decoder.next();
            if (frame.status != darkfield::FrameDecoder::Status::Message)
                break;
            json msg = json::parse(frame.body, nullptr, false);
            if (msg.is_discarded() || !msg.is_object() || !msg.contains("method"))
                continue;
            std::string method = msg["method"].get<std::string>();
            bool isRequest = msg.contains("id");
            if (method == "exit")
                return 0;
            if (method == "fake/crash")
                std::_Exit(msg["params"].value("code", 3));
            if (method == "fake/garbage") {
                json ok{{"jsonrpc", "2.0"},
                        {"method", "window/logMessage"},
                        {"params", {{"type", 3}, {"message", "before garbage"}}}};
                writeAll(darkfield::encodeFrame(ok.dump()) + "Content-Length: abc\r\n\r\n{}");
                continue;
            }
            if (method == "initialized") {
                if (std::getenv("FAKE_SLANG_REGISTER"))
                    send(json{{"jsonrpc", "2.0"},
                              {"id", 0},
                              {"method", "client/registerCapability"},
                              {"params",
                               {{"registrations", json::array({{{"id", "slang-server-file-watcher"},
                                                                {"method", "workspace/didChangeWatchedFiles"}}})}}}});
                send(json{{"jsonrpc", "2.0"},
                          {"method", "window/logMessage"},
                          {"params", {{"type", 3}, {"message", "fake-slang ready"}}}});
                continue;
            }
            if (!isRequest) {
                if (method == "textDocument/didOpen" && std::getenv("FAKE_SLANG_DIAGNOSTICS")) {
                    std::string uri = msg["params"]["textDocument"]["uri"].get<std::string>();
                    send(json{{"jsonrpc", "2.0"},
                              {"method", "textDocument/publishDiagnostics"},
                              {"params",
                               {{"uri", uri},
                                {"version", 1},
                                {"diagnostics",
                                 json::array({{{"range",
                                                {{"start", {{"line", 0}, {"character", 0}}},
                                                 {"end", {{"line", 0}, {"character", 1}}}}},
                                               {"severity", 1},
                                               {"message", "fake-slang-diag"}}})}}}});
                }
                continue;
            }
            if (method == "fake/hang")
                continue;
            if (method == "initialize") {
                if (std::getenv("FAKE_SLANG_WARN"))
                    send(json{{"jsonrpc", "2.0"},
                              {"method", "window/showMessage"},
                              {"params", {{"type", 2}, {"message", "fake-slang version warning"}}}});
                respond(msg["id"],
                        {{"capabilities",
                          {{"completionProvider", {{"triggerCharacters", json::array({"."})}}},
                           {"executeCommandProvider", {{"commands", json::array({"slang.setBuildFile"})}}}}},
                         {"serverInfo", {{"name", "fake-slang"}}}});
            }
            else if (method == "shutdown") {
                respond(msg["id"], nullptr);
            }
            else if (method == "fake/big") {
                respond(msg["id"], std::string(msg["params"].value("size", size_t(0)), 'x'));
            }
            else {
                respond(msg["id"], {{"echo", method}});
            }
        }
    }
    return 0;
}
