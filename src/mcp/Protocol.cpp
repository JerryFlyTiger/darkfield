#include "mcp/Protocol.h"

#include <exception>

#include <nlohmann/json.hpp>

#include "mcp/Tools.h"

namespace darkfield::mcp {

namespace {

using nlohmann::json;

/// v1 只實作 legacy `initialize` 握手這一版（見 §1.2 的實測與決定）。
constexpr std::string_view kSupportedProtocolVersion = "2025-11-25";

/// 安全取出一個物件欄位的字串值。`obj` 不是物件、欄位不存在、或欄位不是字串，
/// 一律回傳 `fallback`，絕不丟例外。
///
/// 修復輪 2026-09 #1 的核心防線：nlohmann 的 `obj.value<std::string>(key, ...)`
/// 在欄位存在但型別不符時會丟 `type_error.302`；`obj.value(...)` 本身在 `obj`
/// 不是物件時會丟 `type_error.306`。畸形/惡意輸入的欄位型別完全不可信任 ——
/// 一則這樣的訊息就能讓整個常駐進程 `std::terminate`。這裡一律先檢查型別，
/// 不符合就退化成 fallback，不呼叫任何可能丟例外的轉換。
std::string getStringOr(const json& obj, const char* key, std::string fallback) {
    if (!obj.is_object())
        return fallback;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string())
        return fallback;
    return it->get<std::string>();
}

/// 安全取出一個物件欄位（原樣回傳，不做任何型別轉換，因此不會丟例外）。
/// `obj` 不是物件或欄位不存在則回傳 `fallback`。
json getObjectOr(const json& obj, const char* key, json fallback) {
    if (!obj.is_object())
        return fallback;
    auto it = obj.find(key);
    if (it == obj.end())
        return fallback;
    return *it;
}

json makeResult(const json& id, json result) {
    json response;
    response["jsonrpc"] = "2.0";
    response["id"] = id;
    response["result"] = std::move(result);
    return response;
}

json makeError(const json& id, int code, std::string message) {
    json response;
    response["jsonrpc"] = "2.0";
    response["id"] = id;
    response["error"] = {{"code", code}, {"message", std::move(message)}};
    return response;
}

/// 所有要輸出的那一行都要走這裡，不要裸呼叫 `.dump()`。
///
/// nlohmann 預設的 `error_handler_t::strict` 在字串含非法 UTF-8 時會丟
/// `type_error(316)`。這不是理論情境：`resolveAbsoluteFileName`（model/FileNames.h）
/// 處理的路徑來自檔案系統、不經過 JSON parser 驗證，而檔名沒有編碼保證；使用
/// 者輸入（`field_name` 等）也一樣不可信任。最致命的是**這條例外會打在防線
/// 本身**——catch 區塊裡或 `makeInternalErrorLine`（給 main 最後一道網用）裡
/// 若還用裸 `.dump()`，序列化失敗會直接逃出所有防禦、變成 `std::terminate`，
/// 正好是那些防線要擋住的事。改用 `error_handler_t::replace`：不合法的位元組
/// 換成 U+FFFD，寧可輸出裡有一個 replacement character，也不要讓序列化本身
/// 變成新的崩潰路徑。
///
/// 只換 error handler，其餘參數維持會產生單行輸出的預設值 ——
/// **不要加縮排參數**，那會產生裸換行（§2 的硬性要求）。
std::string dumpLine(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

/// §1.3：客戶端要求的版本若是我們支援的，回傳同一個版本；否則回傳我們支援的
/// 最新版本（也就是唯一一個）。伺服器 MUST 回自己支援的版本，不是回錯誤。
json handleInitialize(const json& params) {
    std::string requested = getStringOr(params, "protocolVersion", std::string());
    std::string negotiated =
        requested == kSupportedProtocolVersion ? requested : std::string(kSupportedProtocolVersion);

    json result;
    result["protocolVersion"] = negotiated;
    result["capabilities"] = {{"tools", json::object()}};
    result["serverInfo"] = {{"name", "darkfield-mcp"}, {"version", "0.1.0"}};
    return result;
}

/// 兩支工具共用的 inputSchema（§3.3：刻意共用，暖快取才能命中同一份
/// Compilation —— v1 的快取尚未實作，見 §9 未決 2，但輸入介面先照規格對齊）。
///
/// `disabledChecks`（設計稿 09 §3.2）目前只有 `darkfield.analyze` 真正使用；
/// `darkfield.config_db_map` 會接受、解析但忽略它——輸出的是模型本身，不是診斷，
/// 沒有可壓的東西。維持共用一份 schema，理由同上。
json sharedInputSchema() {
    json schema;
    schema["type"] = "object";
    schema["properties"] = {
        {"files", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"includeDirs", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"defines", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"libraryFiles", {{"type", "array"}, {"items", {{"type", "string"}}}}},
        {"disabledChecks", {{"type", "array"}, {"items", {{"type", "string"}}}}},
    };
    schema["required"] = json::array({"files"});
    return schema;
}

json handleToolsList() {
    json analyzeTool;
    analyzeTool["name"] = "darkfield.analyze";
    analyzeTool["description"] =
        "分析一組 SystemVerilog/UVM 檔案，回傳 Darkfield 的結構化診斷與 slang 自身的編譯錯誤。"
        "files 中的相對路徑相對於 server 進程的工作目錄。";
    analyzeTool["inputSchema"] = sharedInputSchema();

    json configDbMapTool;
    configDbMapTool["name"] = "darkfield.config_db_map";
    configDbMapTool["description"] =
        "回傳一組檔案裡所有 uvm_config_db#(T)::set/get 呼叫的鍵值表（模型本身，不是診斷）。"
        "files 中的相對路徑相對於 server 進程的工作目錄。";
    configDbMapTool["inputSchema"] = sharedInputSchema();

    json result;
    result["tools"] = json::array({analyzeTool, configDbMapTool});
    return result;
}

/// tools/call 的 result 物件（不是外層的 jsonrpc envelope）。
///
/// §5：tool execution error（檔案不存在等）用 `isError: true` 表達，仍是成功的
/// JSON-RPC result，不是 error —— agent 看得懂也改得動。
json renderToolResult(const ToolResult& toolResult) {
    json result;
    result["isError"] = toolResult.isError;
    if (toolResult.isError) {
        std::string message = toolResult.content.value("message", std::string("tool execution failed"));
        result["content"] = json::array({json{{"type", "text"}, {"text", message}}});
    }
    else {
        // content 帶純文字版本供不支援 structuredContent 的客戶端使用；
        // structuredContent 帶結構化本體給看得懂的客戶端。
        result["content"] = json::array({json{{"type", "text"}, {"text", dumpLine(toolResult.content)}}});
        result["structuredContent"] = toolResult.content;
    }
    return result;
}

/// 回傳完整的 jsonrpc envelope（結果或 protocol error 皆有可能）。
json handleToolsCall(ToolExecutor& executor, const json& id, const json& params) {
    // toolName/arguments 的型別完全不可信任 —— params.name 可能是數字、
    // params 本身可能不是物件。用安全取值函式，絕不因為型別不符而丟例外。
    std::string toolName = getStringOr(params, "name", std::string());
    json arguments = getObjectOr(params, "arguments", json::object());

    if (toolName != "darkfield.analyze" && toolName != "darkfield.config_db_map")
        return makeError(id, -32602, "unknown tool: " + toolName);

    auto parsed = parseToolInput(arguments);
    if (auto* error = std::get_if<std::string>(&parsed))
        return makeError(id, -32602, *error);

    const auto& input = std::get<ToolInput>(parsed);
    ToolResult toolResult =
        toolName == "darkfield.analyze" ? executor.runAnalyze(input) : executor.runConfigDbMap(input);

    return makeResult(id, renderToolResult(toolResult));
}

} // namespace

std::optional<std::string> McpServer::handleLine(std::string_view line) {
    json request;
    try {
        request = json::parse(line);
    }
    catch (const json::parse_error&) {
        // 沒有 id 可用 —— JSON-RPC 慣例是回 id: null。
        return dumpLine(makeError(nullptr, -32700, "parse error: invalid JSON"));
    }

    // 頂層必須是物件（JSON-RPC request/notification 的形狀）。`[1,2,3]`、裸字串、
    // 裸數字都是合法 JSON 但不是合法的 JSON-RPC 訊息 —— 不能直接落到下面的
    // contains("id") 判斷：那個判斷對非物件一律回 false，會讓這些畸形訊息被
    // 誤判成「沒有 id 的 notification」而靜默吞掉（沒有輸出、也沒有記錄）。
    if (!request.is_object())
        return dumpLine(makeError(nullptr, -32600, "invalid request: expected a JSON object"));

    // 沒有 "id" 的訊息是 JSON-RPC notification（例如 notifications/initialized），
    // 規範上永遠不該有回應，不論 method 認不認得。
    if (!request.contains("id"))
        return std::nullopt;
    json id = request["id"];

    if (!request.contains("method") || !request["method"].is_string())
        return dumpLine(makeError(id, -32600, "invalid request: missing \"method\""));
    std::string method = request["method"];

    // 最後一道防線：即使上面每個型別都已經檢查過，這裡仍包一層 —— 任何遺漏的
    // 型別不符情境（畢竟輸入完全不可信任）都只會走到這個 catch，回一個合法的
    // JSON-RPC error 並讓呼叫端（main 的讀取迴圈）繼續讀下一行，不會讓例外往外
    // 傳、把整個常駐進程拖死（修復輪 2026-09 #1）。
    //
    // ⚠ 誠實註記（修復輪 2026-09 第二輪）：catch 的範圍原本只有
    // `json::exception`，範圍太窄 —— `std::bad_alloc`、或日後 slang 升級新增的
    // 例外路徑會直接穿透這裡。已放寬到 `const std::exception&`，並加一個
    // `catch (...)` 兜底任何不繼承 `std::exception` 的拋出物。**但這條防線
    // 本身沒有、也無法用 mutation 驗證**：要驗證它，得先在正常路徑上人工製造一個
    // 原本不會發生的例外注入點，而那種測試驗的是測試自己埋的樁，不是真實行為
    // ——這是誠實記錄的已知限制，不是遺漏。
    try {
        if (method == "initialize")
            return dumpLine(
                makeResult(id, handleInitialize(getObjectOr(request, "params", json::object()))));
        if (method == "ping")
            // MCP 規格：接收方 MUST 回應 ping，回空 result 即可。
            return dumpLine(makeResult(id, json::object()));
        if (method == "tools/list")
            return dumpLine(makeResult(id, handleToolsList()));
        if (method == "tools/call")
            return dumpLine(
                handleToolsCall(executor_, id, getObjectOr(request, "params", json::object())));

        return dumpLine(makeError(id, -32601, "method not found: " + method));
    }
    catch (const std::exception& e) {
        return dumpLine(makeError(id, -32603, std::string("internal error: ") + e.what()));
    }
    catch (...) {
        return dumpLine(makeError(id, -32603, "internal error: unknown exception"));
    }
}

std::string McpServer::makeInternalErrorLine(std::string_view message) {
    // 供 main 的最外層防線使用：萬一真的有例外從 handleLine 本身逃逸出去
    // （理論上不該發生，見上面 handleLine 的雙層 catch），也不能讓客戶端永遠
    // 等不到那個訊息的回應 —— id 用 null，因為到這一步已經不知道原始請求的
    // id 是什麼（連解析請求本身都可能是例外發生的原因）。
    //
    // 用 dumpLine 而不是裸 .dump()：這是「最後一道網」，若序列化本身因為
    // message 含非法 UTF-8 而丟例外，就會直接逃出這道網、變成 std::terminate
    // ——正好是這個函式存在的目的要防的事（修復輪 2026-09 第四輪）。
    return dumpLine(makeError(nullptr, -32603, std::string(message)));
}

} // namespace darkfield::mcp
