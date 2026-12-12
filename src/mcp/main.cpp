// darkfield-mcp —— 薄 main。所有邏輯在 mcp::McpServer（Protocol.h），這裡只做
// stdio 讀寫（見 docs/design/03-mcp-server.md §2：協定層要能在不起子進程的情況
// 下測試，讀寫留在這裡）。
//
// stdout 只准輸出合法 MCP 訊息，一行一則、不含裸換行。所有 log 走 stderr。
// stdin 讀到 EOF 就結束進程（唯一可攜的優雅關閉訊號）。

#include <exception>
#include <iostream>
#include <string>

#include "analysis/CheckRegistry.h"
#include "mcp/Protocol.h"

int main() {
    darkfield::CheckRegistry registry;
    darkfield::registerFreeChecks(registry);
    darkfield::mcp::McpServer server(std::move(registry));

    std::string line;
    while (std::getline(std::cin, line)) {
        // McpServer::handleLine 已經包了兩層 catch（見 Protocol.h 的文件），
        // 但這裡仍留一道最外層防線：畢竟這是常駐進程，單一訊息絕不能讓整個
        // 進程死掉。log 走 stderr，不動 stdout（§2 的硬性要求）。
        //
        // ⚠ 這道防線萬一真的被觸發，光寫 stderr 不夠 —— 客戶端會永遠等不到
        // 那個請求的回應（隊列裡永遠少一則）。所以除了記錄，也要往 stdout 吐
        // 一則合法的 JSON-RPC error（id 用 null，因為到這一步不確定原始請求
        // 的 id 是什麼），讓客戶端至少知道這個請求失敗了，而不是無聲卡住。
        try {
            auto response = server.handleLine(line);
            if (response) {
                std::cout << *response << "\n";
                std::cout.flush();
            }
        }
        catch (const std::exception& e) {
            std::cerr << "darkfield-mcp: unexpected exception while handling a message: "
                      << e.what() << "\n";
            std::cout << darkfield::mcp::McpServer::makeInternalErrorLine(e.what()) << "\n";
            std::cout.flush();
        }
        catch (...) {
            std::cerr << "darkfield-mcp: unexpected unknown exception while handling a message\n";
            std::cout << darkfield::mcp::McpServer::makeInternalErrorLine("unknown exception")
                      << "\n";
            std::cout.flush();
        }
    }

    return 0;
}
