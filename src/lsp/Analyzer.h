#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "lsp/DocumentStore.h"
#include "lsp/LspDiagnostics.h"
#include "model/ConfigDbKeyIndex.h"

// darkfield-analyzer 的處理核心（設計稿 05 §3.2、§3.3，決策 41、53）。連結 slang。
//
// 協定：代理送來 df/* 訊息（JSON-RPC 文字），這裡回要送回代理的訊息。
// - df/initialize：記住 workspace 根目錄、讀 `.darkfield.json`。回 `{}`。
// - df/didOpen、df/didChange、df/didClose：參數照抄 LSP 的，更新文件內容，標記要重新編譯。
// - df/complete：`{uri, position, requestId}` → `{kind: notMine|replace|merge, items}`。
//   用手上最後一份 index，**不等編譯**（§3.3）。
//
// 執行緒：handle() 與 recompile() 可以在不同執行緒呼叫（analyzer_main 讓 recompile 在背景跑）。
// 文件與 index 各有自己的鎖；recompile 編譯時不持有鎖。

namespace darkfield {

/// `file://` URI → 絕對路徑（解 percent-encoding）。不是本機檔案（其他 scheme、帶 host）回 nullopt。
std::optional<std::filesystem::path> uriToPath(std::string_view uri);

/// 編譯輸入。格式同 MCP 工具的 files、libraryFiles、includeDirs、defines（決策 41）。
struct CompileInput {
    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> libraryFiles;
    std::vector<std::filesystem::path> includeDirs;
    std::vector<std::string> defines;
    /// 要壓掉的診斷碼（設計稿 09 §3.2）。本里程碑只解析並保存——分析程序
    /// 真正拿它呼叫 applySuppressions 是設計稿 08 的事（見該稿 §7）。
    std::vector<std::string> disabledChecks;
};

/// 讀 `root/.darkfield.json`。沒有這個檔回 nullopt；格式錯誤回錯誤訊息。相對路徑以 root 為準。
std::variant<std::nullopt_t, CompileInput, std::string> readProjectConfig(
    const std::filesystem::path& root);

struct AnalyzerOptions {
    /// uvm-core 的 `src` 目錄。沒有 `.darkfield.json` 時編它的 uvm_pkg.sv（決策 41、53）。
    std::optional<std::filesystem::path> uvmSourceDir;
    /// 測試用：recompile() 拍完快照、開始編譯前呼叫。可以丟例外，模擬編譯中途失敗
    /// （自然輸入觸發不了，見 log 2026-09-27）。正常執行不設。
    std::function<void()> beforeCompile;
};

class Analyzer {
public:
    explicit Analyzer(AnalyzerOptions options) : options_(std::move(options)) {}

    /// 處理一則 df/* 訊息。回傳要送回代理的訊息（每則是一個 JSON 文字），可能為空。
    /// 任何輸入都不丟例外：請求一律有回應（壞掉的 df/complete 回 notMine）。
    std::vector<std::string> handle(std::string_view body);

    /// 有沒有還沒反映到 index 的文件變動。
    bool dirty() const;

    /// 文件變動的次數（每次 didOpen、didChange、didClose、initialize 加一）。
    /// 事件迴圈用它判斷這則訊息有沒有改到文件：只有改到才重設編譯的安靜計時，
    /// 補全請求不算（否則連續補全會讓編譯永遠等不到安靜）。
    uint64_t changeCount() const;

    /// 用目前的文件內容重新編譯，換上新的 index（含 §3.3 的同檔補回）。
    void recompile();

    /// 目前的 index（測試用）。
    ConfigDbKeyIndex indexSnapshot() const;

    /// 最後一次讀 `.darkfield.json` 的錯誤（沒有錯誤是空字串）。
    std::string configError() const;

    /// 有 `.darkfield.json`、index 卻一筆都沒有時的提示（設定檔模式不自動加 uvm-core，決策 41）。
    /// 其他情況回 nullopt。
    std::optional<std::string> emptyIndexHint() const;

    /// 這一輪 recompile 的 UnknownDirective 分格計數（八格總和為 0 回 nullopt）。
    /// 只數沒有其他白名單外 error 的樹（docs/log/2026-10-23.md 接手點 2b）。
    /// 計數沒加鎖：只能由呼叫 recompile() 的同一執行緒在 recompile() 之後呼叫；handle() 路徑不可呼叫。
    std::optional<std::string> unknownDirectiveCellsLine() const;

    /// 取出自上次呼叫以來有變動的 URI 與其目前的診斷（空向量代表清空）。取出即視為已送
    /// （設計稿 08 §2.4）。
    std::vector<std::pair<std::string, std::vector<LspDiagnostic>>> takeChangedDiagnostics();

private:
    std::string handleComplete(const std::string& idJson, const std::string& paramsJson);

    AnalyzerOptions options_;

    mutable std::mutex docsMutex_;
    DocumentStore documents_;
    std::optional<std::filesystem::path> root_;
    std::optional<CompileInput> config_;
    std::string configError_;
    uint64_t generation_ = 0;         // 每次文件變動 +1
    uint64_t compiledGeneration_ = 0; // 最後一次編譯用的 generation

    mutable std::mutex indexMutex_;
    ConfigDbKeyIndex index_;
    // 第一次 recompile() 是否已經「結束」（不論成功或丟例外）；決定 handleComplete 要不要帶
    // incomplete、要不要回佔位項目。recompile() 用 RAII guard 在函式結束時設定，例外路徑也會設。
    bool firstCompileDone_ = false;

    // LSP 診斷（設計稿 08 §2.4）：與 index_ 同一把鎖（indexMutex_）、同一個臨界區換新。
    LspDiagnosticsByUri lspDiags_;     // 這一輪算出的（稀疏：沒有診斷的 uri 不出現）
    LspDiagnosticsByUri lspDiagsSent_; // 上次 takeChangedDiagnostics() 送出的內容
    // didClose 時排進來的 uri：即使 lspDiags_／lspDiagsSent_ 都已經沒有它（兩者在 didClose
    // 時一起被清掉），也要在下一次 takeChangedDiagnostics() 強制回報一次空清單
    // （代理端也會清，兩邊都做是為了讓分析程序單獨測得到，§2.4）。
    std::set<std::string> pendingEmptyDiagnostics_;
    // didOpen（有套用）時記下的 uri → 套用後的 generation_。分析程序重啟後 lspDiagsSent_ 是空的，
    // 重啟前送出過的診斷新程序不知道；涵蓋該次 didOpen 的那次成功編譯（lspGeneration_ >= 記下的值）
    // 之後，takeChangedDiagnostics() 強制回報一次目前的值（空的也回報）並移除。
    // 編譯丟例外或 didOpen 在快照之後才到，都不會誤報空。didClose 時移除。
    std::map<std::string, uint64_t> pendingOpenDiagnostics_;
    uint64_t lspGeneration_ = 0; // lspDiags_ 換新時的快照 generation（indexMutex_ 保護）

    // include 轉換偵測的基準（docs/log/2026-10-18.md §4）：樹的根（getFullPath 正規化）→ includer →
    // {include 檔名份數（names），U：讀不到的指令數}，另有 macro 述語的 R（有效巨集使用份數）與 K（未知巨集名）。
    // 只有 recompile() 讀寫，而 recompile() 只在
    // analyzer_main 的單一編譯執行緒上呼叫（測試也是單執行緒），所以不加鎖。
    struct IncluderCounts {
        std::map<std::string, int> names; // include 指令的檔名份數（不是 macro 述語的 R）
        int unreadable = 0;               // U
        // macro 述語（docs/log/2026-10-20.md 第 3 節）：
        std::map<std::string, int> macros; // R：有效頂層巨集使用，名稱（含反引號）→ 份數，不含 `undef
        std::set<std::string> unknownMacros; // K：UnknownDirective 的名稱集合，只存名稱不存筆數
    };
    std::map<std::string, std::map<std::string, IncluderCounts>> includeBaselines_;
    // UnknownDirective 八格計數（順序同 Analyzer.cpp 的 UnknownCell）。寫入只在 recompile()（單一編譯執行緒），
    // 讀取口 unknownDirectiveCellsLine() 是 public，所以不加鎖的前提靠呼叫端遵守（見該函式宣告的註解）。
    // 與 includeBaselines_ 不同：後者是 private、只在 recompile() 內讀寫。
    std::array<size_t, 8> unknownCellCounts_{};
};

} // namespace darkfield
