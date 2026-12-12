#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "mcp/Tools.h"

namespace darkfield::mcp {

/// MCP 協定層：一行 JSON 進、一行 JSON 出的純函式邊界。
///
/// 刻意不碰 stdin/stdout —— 那留在薄薄的 main 裡（見
/// docs/design/03-mcp-server.md §2）。這裡的介面因此不需要起子進程或真實客戶端
/// 就能測。
///
/// 協定版本固定為 `2025-11-25`（legacy，`initialize` 握手）。理由與複驗方式見
/// §1。
class McpServer {
public:
    /// 預設建構子：轉交給 ToolExecutor 的預設建構子（只登記 registerFreeChecks）。
    McpServer() = default;

    /// 注入呼叫端組好的 registry（mcp/main.cpp 與測試使用），轉交給
    /// ToolExecutor 的注入建構子。
    explicit McpServer(CheckRegistry registry) : executor_(std::move(registry)) {}

    /// 處理一行輸入（不含結尾換行）。
    ///
    /// 回傳值即為要寫出的那一行（同樣不含結尾換行，呼叫端負責加）。
    /// `std::nullopt` 代表這則訊息是 JSON-RPC notification（無 `id`），
    /// 依規範不應有回應。
    ///
    /// 回傳的字串保證是合法、單行 JSON —— 不含裸換行（見 §2 的 stdout 硬性
    /// 要求）；訊息內容裡的換行由 JSON 字串跳脫處理。
    ///
    /// 已知的畸形輸入型別（`params` 不是物件、某個該是字串的欄位其實是數字等，
    /// 修復輪 2026-09 #1：這曾經是三條可重現的崩潰路徑）都被當成畸形請求處理，
    /// 回一個合法的 JSON-RPC error，不會讓型別轉換例外往外傳。內部另外包了一層
    /// `catch (const std::exception&)` + `catch (...)` 當最後防線，涵蓋任何遺漏
    /// 或日後新增的例外路徑（例如 slang 升級引入的新例外）。
    ///
    /// ⚠ 老實說：這層最後防線本身**沒有 mutation 測試守著**——要驗證它，得先在
    /// 正常路徑上人工製造一個原本不會發生的例外注入點，那種測試驗的是測試自己
    /// 埋的樁，不是真實行為。已知的畸形輸入型別（上面那些）都是繞過它、直接被
    /// 正常邏輯處理掉的，不會走到這層。
    std::optional<std::string> handleLine(std::string_view line);

    /// 建構一則合法的 JSON-RPC internal error 回應（`id` 固定為 `null`）。
    ///
    /// 供 main 的最外層防線使用：萬一真的有例外從 `handleLine` 本身逃逸出去
    /// （理論上不該發生，見上面的雙層 catch），也不能讓客戶端永遠等不到那個
    /// 訊息的回應、或只在 stderr 留下記錄卻讓請求本身被靜默吞掉。
    static std::string makeInternalErrorLine(std::string_view message);

private:
    /// §4 暖快取的持有者，貫穿整個常駐進程的生命週期 ——
    /// 一個 McpServer 對應一個 ToolExecutor。
    ToolExecutor executor_;
};

} // namespace darkfield::mcp
