#pragma once

#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "analysis/CheckRegistry.h"

namespace darkfield::mcp {

/// 兩支 tool 共用的輸入參數（見 docs/design/03-mcp-server.md §3.3）。
struct ToolInput {
    std::vector<std::string> files;
    std::vector<std::string> includeDirs;
    std::vector<std::string> defines;
    std::vector<std::string> libraryFiles;
    /// 要壓掉的診斷碼（設計稿 09 §3.2）。目前只有 `darkfield.analyze` 會用到，
    /// `darkfield.config_db_map` 忽略這個欄位——它輸出的是模型本身，不是診斷。
    std::vector<std::string> disabledChecks;
};

/// 解析 `tools/call` 的 `arguments` 欄位。
///
/// 失敗（不符 inputSchema）回傳錯誤訊息字串 —— 呼叫端要把它變成 protocol error，
/// 不是 tool execution error（見 §5：參數不符 schema 屬前者）。
std::variant<ToolInput, std::string> parseToolInput(const nlohmann::json& arguments);

/// 一支 tool 呼叫的結果。
///
/// `isError` 分辨的是 §5 定義的 tool execution error（檔案不存在、讀取失敗等，
/// agent 可自我修正的問題）—— **不是** protocol error，那類錯誤在 dispatch 層
/// 就已經處理掉，不會走到這裡。
///
/// - `isError == false` 時，`content` 是工具的結構化輸出本體
///   （`darkfield.analyze` 的 `{diagnostics, compileErrors}`、
///   `darkfield.config_db_map` 的 `{accesses}`）。
/// - `isError == true` 時，`content` 是 `{"message": "..."}`，說明失敗原因。
struct ToolResult {
    bool isError = false;
    nlohmann::json content;
};

/// 兩支 tool 的執行器，同時是規格 §4 暖快取的持有者。
///
/// **有狀態**：保留最近一次編譯的 `CompiledUnit`（Compilation + SourceManager
/// 綁在一起，見 §4 的生命週期硬約束）。以輸入參數的正規化形式為鍵，命中就重用
/// 同一份 Compilation，不重編（§4：「v1 只需保留最近一次」）。
///
/// ⚠ 已知限制（§9 未決 2 的傾向：v1 先不做，正確優先，量到痛再加）：
/// **不偵測檔案 mtime**。若檔案在兩次呼叫之間被改動、但 `ToolInput` 完全相同
/// （相同的 files/includeDirs/defines/libraryFiles），第二次呼叫會命中快取、
/// 拿到**舊內容**編譯出的結果，不會注意到磁碟上的檔案已經變了。
///
/// 每個 McpServer 進程持有一個 ToolExecutor 實例，貫穿整個常駐生命週期。
class ToolExecutor {
public:
    /// 預設建構子：只登記 `registerFreeChecks`。
    ToolExecutor();

    /// 注入已組好的 registry（測試可注入自訂檢查）。呼叫端
    /// （目前是 mcp/main.cpp）負責呼叫 registerFreeChecks。
    explicit ToolExecutor(CheckRegistry registry);

    ~ToolExecutor();
    ToolExecutor(const ToolExecutor&) = delete;
    ToolExecutor& operator=(const ToolExecutor&) = delete;

    /// `darkfield.analyze`：編譯後回傳 CFGDB-001 診斷與 slang 自己的編譯錯誤。
    ///
    /// 依 §4 的硬約束，編譯（Compilation/SourceManager）與渲染成 JSON 綁在同一次
    /// 呼叫裡完成，兩者共享的生命週期不會外洩 —— 即使命中快取，渲染依然在
    /// 快取住的 Compilation/SourceManager 存活期間完成。
    ToolResult runAnalyze(const ToolInput& input);

    /// `darkfield.config_db_map`：回傳所有 uvm_config_db#(T)::set/get 呼叫的鍵值表。
    ToolResult runConfigDbMap(const ToolInput& input);

    /// pImpl 的實作型別，只在 Tools.cpp 內定義。宣告成 public 只是為了讓
    /// Tools.cpp 裡與快取相關的自由函式能操作它 —— 它仍然是不透明型別
    /// （incomplete type），外部看不到任何欄位，不會洩漏實作細節。
    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace darkfield::mcp
