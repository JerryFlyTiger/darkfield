#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lsp/DocumentStore.h"

// LSP 代理的路由表與 pending 請求表（設計稿 05 §2、§2.1、§2.2）。
//
// **純狀態機**：輸入一則訊息（或一個計時到期、分析程序死掉的事件），輸出「要送去哪」
// 的動作清單。不碰 I/O、不讀時鐘、不管子程序，這些是事件迴圈（P3）的事。
// 只依賴 nlohmann_json，不連結 slang（§3.1）。
//
// slang 重啟（§4.1，決策 49，P5b）：slangDown() 讓等 slang 的請求回 RequestFailed；
// slangRestarted() 開始重送序列，slang 回 initialize 之前 client 送給 slang 的一律排隊；
// slangGaveUp() 之後請求當場回錯誤。什麼時候死、什麼時候重啟、放棄與否由事件迴圈決定。

namespace darkfield {

/// 收到的一則訊息。`raw` 是整個 frame 的原始位元組（FrameDecoder::Result::raw），
/// 原樣轉送時就送它，連 header 都不動（§5 整合測試第 1 條）。
struct RouterMessage {
    std::string body;
    std::string raw;
};

enum class RouterPeer { Client, Slang, Analyzer };

struct RouterAction {
    enum class Kind {
        /// 把 `frame`（已含 header 的完整 frame）送給 `to`。
        Send,
        /// 事件迴圈在 `delay` 之後呼叫 `Router::deadlineExpired(token)`。
        StartDeadline,
    };

    Kind kind = Kind::Send;
    RouterPeer to = RouterPeer::Client;
    std::string frame;
    uint64_t token = 0;
    std::chrono::milliseconds delay{0};
};

class Router {
public:
    struct Options {
        /// 等分析程序回 df/complete 的期限（§2.1）。**沒有量測依據**，P6 要量。
        std::chrono::milliseconds completionDeadline{150};
    };

    Router() = default;
    explicit Router(Options options) : options_(options) {}

    std::vector<RouterAction> fromClient(const RouterMessage& message);
    std::vector<RouterAction> fromSlang(const RouterMessage& message);
    std::vector<RouterAction> fromAnalyzer(const RouterMessage& message);

    /// StartDeadline 的 token 到期。已經收尾的 token 到期時什麼都不做。
    std::vector<RouterAction> deadlineExpired(uint64_t token);

    /// 分析程序死了或還沒起來：等它的補全一律當 notMine，之後不再送它任何東西，
    /// 直到 analyzerUp()。（設計稿 08 D8：暫時性死掉，診斷狀態不動）
    std::vector<RouterAction> analyzerDown();
    void analyzerUp() { analyzerAvailable_ = true; }

    /// 分析程序放棄，5 次內不再重啟（事件迴圈決定何時呼叫）。設計稿 08 D7：
    /// 對每個 dfDiagnostics 非空的 uri 做一次 D4（清掉、有 slangParams 就原樣重送），
    /// 之後把 diagByUri_ 全部清掉。
    std::vector<RouterAction> analyzerGaveUp();

    /// 分析程序（重新）起來了：標成可用，並產生要送給它的重建序列——
    /// df/initialize（client 已經 initialize 過才有）、每份已開啟文件的 df/didOpen（目前內容）。
    /// §4「重啟後重送所有已開啟文件的全文」。
    std::vector<RouterAction> analyzerRestarted();

    /// client 已開啟的文件與目前內容（didOpen／didChange／didClose 照 LSP 套用）。
    /// 分析程序重啟時重送；§4.1 slang 重啟（P5b）也用它。
    const DocumentStore& documents() const { return documents_; }
    bool analyzerAvailable() const { return analyzerAvailable_; }

    /// client 的 initialize 參數（JSON 文字），§4.1 重啟 slang 時重送。
    /// `positionEncodings` 是全為字串的陣列、且含非 utf-16 時，存的是限制過的內容；
    /// 其他情況存未改寫的參數（`params.dump()` 重新序列化，內容等價、位元組不一定同，決策 75）。
    const std::optional<std::string>& initializeParams() const { return initializeParams_; }
    /// 最後一次 `workspace/executeCommand` 的 `slang.setBuildFile` 或 `slang.setTopLevel` 參數
    /// （JSON 文字，整個 params）。兩者都會換掉 slang 的整個 driver，最後一次生效。
    const std::optional<std::string>& lastDriverCommandParams() const { return lastDriverCommand_; }

    // ---- slang 重啟（§4.1） ----

    /// slang 死了該不該重啟：client 的 initialize 已成功回應，而且還沒送 shutdown／exit。
    /// initialize 之前就死（包括一啟動就崩潰）時不重啟，代理照舊跟著結束。
    bool slangRestartable() const { return clientInitialized_ && !shutdownRequested_ && !exitRequested_; }
    /// client 送過 `shutdown` 請求／`exit` 通知。slang 不在時，代理靠它們決定何時結束、exit status。
    bool shutdownRequested() const { return shutdownRequested_; }
    bool exitRequested() const { return exitRequested_; }
    /// slang 死了：等它回應的請求回 RequestFailed（補全照 §2.1 收尾），重送序列與佇列作廢。
    /// 之後到 slangRestarted() 回應之前，client 送給 slang 的排隊。
    std::vector<RouterAction> slangDown();
    /// 新的 slang 起來了：回傳送給它的 initialize（存下的 client 參數，即 initializeParams()；有改寫時是限制過 `positionEncodings` 的版本，決策 75）。它回應之後
    /// （fromSlang）才送 initialized、每份文件的 didOpen、最後一次 driver 指令，接著是佇列。
    std::vector<RouterAction> slangRestarted();
    /// 不再重啟：之後的請求當場回 RequestFailed（shutdown 回 null），通知丟掉。
    void slangGaveUp();
    /// slang 可以直接收 client 的訊息（沒死、不在重送途中）。
    bool slangReady() const { return slangReady_; }

    /// 還在等 slang 回應的 client 請求數（測試與診斷用）。
    size_t pendingOnSlang() const { return pendingOnSlang_.size(); }
    /// 還沒收尾的補全請求數（測試與診斷用）。
    size_t pendingCompletions() const { return completions_.size(); }

private:
    enum class AnalyzerKind { NotMine, Replace, Merge };

    /// 設計稿 08 §4.1：每個 uri 記兩邊最後一組診斷。
    struct DiagState {
        std::optional<nlohmann::ordered_json> slangParams;   // slang 最後一則 publishDiagnostics 的 params（原樣）
        std::optional<nlohmann::ordered_json> dfDiagnostics; // Darkfield 最後一則的 diagnostics 陣列
    };

    struct PendingCompletion {
        std::string clientId; // JSON 文字（id 可能是數字或字串）
        bool slangDone = false;
        std::string slangRaw;
        std::string slangBody;
        bool analyzerDone = false;
        AnalyzerKind analyzerKind = AnalyzerKind::NotMine;
        std::string analyzerItems; // JSON 陣列文字
        bool analyzerIncomplete = false; // df/complete 回應帶 incomplete：分析程序還沒 recompile 完
        std::optional<int64_t> analyzerRequestId;
        uint64_t deadlineToken = 0;
        bool answered = false;
    };

    std::vector<RouterAction> finishIfReady(const std::string& clientId);
    RouterAction dfInitialize(const std::string& paramsJson);
    RouterAction dfInitialize(const nlohmann::ordered_json& params);
    void markAnalyzerDone(PendingCompletion& pending, AnalyzerKind kind, std::string items,
                          bool incomplete = false);
    /// 給 slang 的 frame：準備好就送，重啟途中排隊，放棄後丟掉。
    void toSlang(std::vector<RouterAction>& out, std::string frame);
    /// 這則 client 通知的效果會由下一次重送的 didOpen 快照帶到 slang，不必排隊。
    bool coveredBySnapshot(const std::string& method) const;
    std::vector<RouterAction> fromSlangRequest(const nlohmann::ordered_json& j, const RouterMessage& message);
    /// 分析程序送來的通知（設計稿 08 §4.2 D3/D4/D5/D9）。
    std::vector<RouterAction> fromAnalyzerNotification(const nlohmann::ordered_json& j);
    /// 以 diagByUri_[uri] 目前的狀態組出合併後的 publishDiagnostics 通知（含 method/jsonrpc）。
    nlohmann::ordered_json mergeDiagnosticsMessage(const std::string& uri) const;
    /// D4／D7 共用：有 slangParams 就原樣重送那一則，沒有就送空診斷。
    RouterAction resendSlangOrEmpty(const DiagState& state, const std::string& uri) const;

    Options options_;
    bool analyzerAvailable_ = true;
    int64_t nextAnalyzerId_ = 1;
    uint64_t nextDeadlineToken_ = 1;

    std::optional<std::string> initializeRequestId_;
    std::optional<std::string> initializeParams_;
    DocumentStore documents_;
    std::optional<std::string> lastDriverCommand_;
    /// uri → client didOpen 給的 languageId（重送 didOpen 要帶；DocumentStore 不存它）。
    std::map<std::string, std::string> languageIds_;

    bool clientInitialized_ = false;
    bool shutdownRequested_ = false;
    bool exitRequested_ = false;
    bool slangReady_ = true;
    bool slangGaveUp_ = false;
    uint64_t restartCount_ = 0;
    /// 這一輪重送的 initialize 的 id（JSON 文字）。它的回應到了才送 resendAfterInit_ 與佇列。
    std::optional<std::string> restartInitId_;
    /// 重送的 driver 指令的 id（JSON 文字）：回應不轉給 client。
    std::set<std::string> restartCommandIds_;
    /// 「開始重送那一刻」的 initialized、didOpen、driver 指令（已編成 frame）。
    std::vector<std::string> resendAfterInit_;
    /// slang 沒準備好時 client 送給它的 frame，依到達順序。
    std::vector<std::string> slangQueue_;
    /// 已轉給 client 的動態註冊 id（§4.1：重啟後 slang 會再註冊一次）。
    std::set<std::string> registrations_;

    /// 轉給 slang、slang 還沒回的 client 請求 id（JSON 文字）。§2.2 的 cancel 靠它決定轉不轉。
    /// multiset：client 違規重用 id 時，同一個 id 在 slang 那邊可能同時有兩個請求。
    std::multiset<std::string> pendingOnSlang_;
    /// 以 client 請求 id（JSON 文字）為鍵。
    std::map<std::string, PendingCompletion> completions_;
    /// 送給分析程序的 df/complete id → client 請求 id。
    std::map<int64_t, std::string> analyzerRequests_;
    /// deadline token → client 請求 id。
    std::map<uint64_t, std::string> deadlines_;

    /// 設計稿 08 §4.1：uri → 兩邊最後一組診斷。
    std::map<std::string, DiagState> diagByUri_;
};

} // namespace darkfield
