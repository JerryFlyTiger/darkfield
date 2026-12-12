# darkfield_proxy —— LSP 代理的轉送層（設計稿 05 §3.1）：framing、UTF-16 換算、文件內容。
# **不得連結 slang**：轉送程序不連結 slang，「分析程序死掉、slang 功能不受影響」才成立（05 §1）。
# 只依賴 nlohmann_json。頂層 CMakeLists.txt 最後的 darkfield_assert_no_slang 在 configure
# 結束前檢查展開後的連結清單；tests/ 的 darkfield_proxy_tests 只連結本 target，
# 任何 slang 標頭都會讓它編不過。
add_library(darkfield_proxy STATIC
  proxy/Framing.cpp
  proxy/Router.cpp
  proxy/Child.cpp
  lsp/Utf16.cpp
  lsp/DocumentStore.cpp
  lsp/DocumentMessages.cpp
)
target_include_directories(darkfield_proxy PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(darkfield_proxy PUBLIC nlohmann_json::nlohmann_json)

# darkfield-lsp —— LSP 代理的轉送程序（設計稿 05 §0、§3.1）。只連結 darkfield_proxy：
# 它連到 slang 就是建置錯誤，頂層 CMakeLists.txt 最後的 darkfield_assert_no_slang 守住。
add_executable(darkfield-lsp proxy/main.cpp)
target_link_libraries(darkfield-lsp PRIVATE darkfield_proxy)

add_library(darkfield
  model/ConfigDbCollector.cpp
  model/TypeNames.cpp
  model/ConfigDbKeyIndex.cpp
  lsp/CompletionSite.cpp
  lsp/ConfigDbCompletion.cpp
  lsp/Analyzer.cpp
  lsp/LspDiagnostics.cpp
  analysis/ConfigDbTypeMismatch.cpp
  analysis/ConfigDbFieldWildcard.cpp
  analysis/ConfigDbGetScopeWildcard.cpp
  analysis/ConfigDbGetReturnIgnored.cpp
  analysis/CheckRegistry.cpp
  analysis/Suppression.cpp
  analysis/DiagnosticDedup.cpp
  mcp/Tools.cpp
  mcp/Protocol.cpp
)
target_include_directories(darkfield PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# darkfield_proxy：Analyzer 用它的 Utf16、DocumentStore、Framing（設計稿 05 §3.1）。
# 方向只能是 darkfield → darkfield_proxy，反過來就違反「轉送層不得連結 slang」。
# Threads：Analyzer 用 std::mutex（P4 第一輪冷讀 #4：pthread 沒併進 libc 的平台要明確連結）。
find_package(Threads REQUIRED)
target_link_libraries(darkfield PUBLIC slang::slang nlohmann_json::nlohmann_json darkfield_proxy
                      Threads::Threads)

# darkfield-mcp —— MCP server 的執行檔。薄 main，邏輯在 darkfield 函式庫裡
# （見 mcp/main.cpp、docs/design/03-mcp-server.md）。
add_executable(darkfield-mcp mcp/main.cpp)
target_link_libraries(darkfield-mcp PRIVATE darkfield)

# darkfield-analyzer —— LSP 代理的分析程序（設計稿 05 §0、§3.2）。連結 slang。
add_executable(darkfield-analyzer lsp/analyzer_main.cpp)
target_link_libraries(darkfield-analyzer PRIVATE darkfield)
