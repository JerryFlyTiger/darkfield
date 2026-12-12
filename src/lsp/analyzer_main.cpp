// darkfield-analyzer —— LSP 代理的分析程序（設計稿 05 §0、§3.2、§3.3）。連結 slang。
//
//   darkfield-analyzer [--uvm-src DIR]
//
// stdin/stdout 是代理，Content-Length framing（§3.2，與 LSP 相同）。stderr 是 log。
// 處理邏輯在 Analyzer（Analyzer.h）；這裡只做 I/O 與背景編譯的執行緒。
//
// 執行緒：
// - 主執行緒讀 stdin、交給 Analyzer::handle、把回應寫到 stdout。只有它寫 stdout。
// - 編譯執行緒：文件有變動、而且安靜了 kDebounce 之後，呼叫 Analyzer::recompile。
//   補全永遠不等編譯（§3.3）：handle 用手上最後一份 index。
// 測試用的環境變數（設計稿 05 §5 的故障注入）：
// - DF_ANALYZER_FAULT=crash-on-start：一啟動就以 3 結束。
// - DF_ANALYZER_FAULT=crash-on-complete：收到 df/complete 就以 3 結束，不回應。
// - DF_ANALYZER_FAULT=hang-on-complete：收到 df/complete 就不再回應任何東西（不結束）。
// - DF_ANALYZER_FAULT=throw-on-publish：CompileWorker 要推播診斷之前，先丟一個
//   std::runtime_error（reviewer F1 的回歸測試用，不必真的湊出一段讓
//   nlohmann::json::dump() 丟例外的診斷內容）。
// - DF_ANALYZER_FAULT=throw-on-publish-once：同上，但只在批次裡第一個 uri 丟一次，
//   之後的 uri 正常推播（reviewer F1-partial-batch-loss 的回歸測試用：驗證同一批次
//   裡一個 uri 推播失敗不會讓後面的 uri 整個不被嘗試）。
// - DF_ANALYZER_PIDFILE：啟動時把 pid 寫進這個檔案（附加一行），測試用它 kill 分析程序。
//
// stdin EOF：通知編譯執行緒結束、等它把正在跑的那次編譯做完，以 0 結束。還在安靜計時、
// 沒開始的那次編譯直接放棄（沒有人會用到它的結果）。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "lsp/Analyzer.h"
#include "proxy/Framing.h"

using namespace darkfield;

namespace {

constexpr auto kDebounce = std::chrono::milliseconds(200);

void log(const std::string& message) {
    std::cerr << "darkfield-analyzer: " << message << std::endl;
}

// 主執行緒（回應 df/complete 等）與 CompileWorker（推播 df/publishDiagnostics）共用 stdout，
// 一則訊息要在鎖內一次寫完，避免交錯（設計稿 08 §3.2）。
std::mutex stdoutMutex_;

bool writeAll(const std::string& bytes) {
    std::lock_guard lock(stdoutMutex_);
    size_t done = 0;
    while (done < bytes.size()) {
        ssize_t n = ::write(STDOUT_FILENO, bytes.data() + done, bytes.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        done += size_t(n);
    }
    return true;
}

/// 把一筆變動的診斷組成 df/publishDiagnostics 通知並寫到 stdout（設計稿 08 §3.1）。
/// 呼叫端（CompileWorker::run，背景執行緒）不接受例外逃逸：序列化或寫入失敗
/// 都只記一行 log，維持與 Analyzer::handle() 一致的『任何輸入都不丟例外』慣例
/// （reviewer F1／F2）。
void publishDiagnostics(const std::string& uri, const std::vector<LspDiagnostic>& diagnostics) {
    nlohmann::json diagArray = nlohmann::json::array();
    for (const auto& diag : diagnostics)
        diagArray.push_back(toLspJson(diag));
    nlohmann::json notification = {
        {"jsonrpc", "2.0"},
        {"method", "df/publishDiagnostics"},
        {"params", {{"uri", uri}, {"diagnostics", diagArray}}},
    };
    if (!writeAll(encodeFrame(notification.dump())))
        log("推播 df/publishDiagnostics 失敗（stdout 已斷）：" + uri);
}

class CompileWorker {
public:
    explicit CompileWorker(Analyzer& analyzer) : analyzer_(analyzer), thread_([this] { run(); }) {}

    ~CompileWorker() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    /// 文件有變動：重設安靜計時。
    void poke() {
        {
            std::lock_guard lock(mutex_);
            lastChange_ = std::chrono::steady_clock::now();
            pending_ = true;
        }
        cv_.notify_all();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        while (!stop_) {
            if (!pending_) {
                cv_.wait(lock);
                continue;
            }
            auto due = lastChange_ + kDebounce;
            if (std::chrono::steady_clock::now() < due) {
                cv_.wait_until(lock, due);
                continue;
            }
            pending_ = false;
            lock.unlock();
            if (analyzer_.dirty()) {
                try {
                    auto start = std::chrono::steady_clock::now();
                    analyzer_.recompile();
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start);
                    size_t entries = analyzer_.indexSnapshot().entries.size();
                    log("編譯完成：" + std::to_string(entries) + " 筆 config_db 鍵，" +
                        std::to_string(ms.count()) + " ms");
                    // 有 .darkfield.json 時不會自動加 uvm-core（決策 41）。忘了列它的話，
                    // 補全會一直是空的，這行提示是唯一的線索（P4 第一輪冷讀 #7）。
                    if (auto hint = analyzer_.emptyIndexHint())
                        log(*hint);
                    // 2b 分格計數，給語料對照腳本抓（格式見 docs/log/2026-10-30.md 接手點）。
                    if (auto line = analyzer_.unknownDirectiveCellsLine())
                        log(*line);
                }
                catch (const std::exception& e) {
                    log(std::string("編譯失敗：") + e.what());
                }
                // recompile() 回來之後（含丟例外的路徑：那時 lspDiags_ 沒換，
                // didOpen 排入的強制回報會等到成功編譯才生效；didClose 排入的空清單
                // 仍會在這裡回報一次，其餘沒有變動）推播這一輪有變動的診斷（設計稿 08 §3.2）。
                // publishDiagnostics() 內部會呼叫 nlohmann::json::dump()；萬一序列化丟出
                // 例外，這裡是背景執行緒，沒人接住就會 std::terminate() 整個程序（reviewer F1）。
                // try/catch 包在單一 uri 內、不是包在整個迴圈外層：批次裡某個 uri 推播失敗
                // 不該讓後面還沒送的 uri 這一輪就完全不被嘗試（reviewer F1-partial-batch-loss）。
                static const bool throwOnPublish = [] {
                    const char* f = std::getenv("DF_ANALYZER_FAULT");
                    return f && std::string(f) == "throw-on-publish";
                }();
                static const bool throwOnPublishOnce = [] {
                    const char* f = std::getenv("DF_ANALYZER_FAULT");
                    return f && std::string(f) == "throw-on-publish-once";
                }();
                static std::atomic<bool> publishOnceFired{false};
                for (const auto& [uri, diagnostics] : analyzer_.takeChangedDiagnostics()) {
                    try {
                        if (throwOnPublish)
                            throw std::runtime_error("注入的推播故障（測試用）");
                        if (throwOnPublishOnce && !publishOnceFired.exchange(true))
                            throw std::runtime_error("注入的推播故障（測試用，只丟一次）");
                        publishDiagnostics(uri, diagnostics);
                    }
                    catch (const std::exception& e) {
                        log(std::string("推播診斷失敗：") + e.what());
                    }
                }
            }
            lock.lock();
        }
    }

    Analyzer& analyzer_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool pending_ = false;
    std::chrono::steady_clock::time_point lastChange_;
    std::thread thread_;
};

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);

    AnalyzerOptions options;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--uvm-src") {
            if (i + 1 >= argc) {
                log("--uvm-src 後面要接目錄");
                return 2;
            }
            options.uvmSourceDir = std::filesystem::path(argv[++i]);
        }
        else {
            log("不認得的參數：" + arg);
            return 2;
        }
    }

    if (const char* path = std::getenv("DF_ANALYZER_PIDFILE")) {
        if (std::FILE* f = std::fopen(path, "a")) {
            std::fprintf(f, "%d\n", int(::getpid()));
            std::fclose(f);
        }
    }
    std::string fault = std::getenv("DF_ANALYZER_FAULT") ? std::getenv("DF_ANALYZER_FAULT") : "";
    if (fault == "crash-on-start")
        std::_Exit(3);
    bool hung = false;

    Analyzer analyzer(std::move(options));
    CompileWorker worker(analyzer);
    FrameDecoder decoder;
    char buf[65536];
    while (true) {
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        decoder.feed(std::string_view(buf, size_t(n)));
        while (true) {
            FrameDecoder::Result frame = decoder.next();
            if (frame.status == FrameDecoder::Status::NeedMore)
                break;
            if (frame.status == FrameDecoder::Status::Error) {
                log("代理送來格式錯誤的訊息：" + frame.error);
                return 1;
            }
            if (hung)
                continue;
            if (!fault.empty() && frame.body.find("\"df/complete\"") != std::string::npos) {
                if (fault == "crash-on-complete")
                    std::_Exit(3);
                if (fault == "hang-on-complete") {
                    hung = true;
                    continue;
                }
            }
            uint64_t before = analyzer.changeCount();
            for (const std::string& reply : analyzer.handle(frame.body)) {
                if (!writeAll(encodeFrame(reply)))
                    return 1;
            }
            // 只有文件變動才重設安靜計時。補全請求也重設的話，連續補全會讓編譯永遠
            // 等不到安靜（P4 整合測試實測）。
            if (analyzer.changeCount() != before)
                worker.poke();
        }
    }
    return 0;
}
