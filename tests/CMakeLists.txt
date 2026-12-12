# Catch2 以 submodule 提供（third_party/catch2，釘 v3.14.0 —— 與 slang 內部
# 使用的版本一致）。刻意不用 FetchContent 從 GitHub 抓：專案其餘第三方依賴
# 都是 submodule，混用兩種機制沒有理由，而且 FetchContent 會讓離線環境的
# configure 直接失敗。
add_subdirectory(${CMAKE_SOURCE_DIR}/third_party/catch2
                 ${CMAKE_BINARY_DIR}/third_party/catch2)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/third_party/catch2/extras)

set(darkfield_tests_sources
  BadNodeRecallTests.cpp
  ConfigDbTypeMismatchTests.cpp
  RealUvmTests.cpp
  ModuleScopeCollectionTests.cpp
  ParameterizedClassCollectionTests.cpp
  ConfigDbWildcardTests.cpp
  ConfigDbGetReturnIgnoredTests.cpp
  McpTests.cpp
  McpExecutableTests.cpp
  TypeNamePrintingTests.cpp
  ConfigDbKeyIndexTests.cpp
  CompletionSiteTests.cpp
  ConfigDbCompletionTests.cpp
  CheckRegistryTests.cpp
  AnalyzerTests.cpp
  SuppressionTests.cpp
  DiagnosticDedupTests.cpp
  LspDiagnosticsTests.cpp
)

add_executable(darkfield_tests ${darkfield_tests_sources})
target_link_libraries(darkfield_tests PRIVATE darkfield Catch2::Catch2WithMain)
target_include_directories(darkfield_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# 整合測試要在執行期讀真實 UVM 的原始碼。
target_compile_definitions(darkfield_tests PRIVATE
  DARKFIELD_UVM_SRC_DIR="${CMAKE_SOURCE_DIR}/third_party/uvm/src"
  DARKFIELD_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
  DARKFIELD_MCP_PATH="$<TARGET_FILE:darkfield-mcp>"
  DARKFIELD_ANALYZER_PATH="$<TARGET_FILE:darkfield-analyzer>")
add_dependencies(darkfield_tests darkfield-mcp darkfield-analyzer)

include(Catch)
# 每條測試的上限。McpExecutableTests 會起 darkfield-mcp 子程序，它若卡住，
# 沒有這個上限 ctest 就會一直等下去。目前最慢的一條約 4 秒（2026-09-23，-j8）。
catch_discover_tests(darkfield_tests PROPERTIES TIMEOUT 120)

# LSP 代理轉送層的單元測試（設計稿 05 §5）。刻意另開一個執行檔，只連結 darkfield_proxy：
# darkfield_tests 連結了 slang，放在那裡就驗不出「轉送層不依賴 slang」（05 §3.1）。
add_executable(darkfield_proxy_tests
  FramingTests.cpp
  Utf16Tests.cpp
  DocumentStoreTests.cpp
  RouterTests.cpp
  DocumentMessagesTests.cpp
  ProxyIntegrationTests.cpp
)
target_link_libraries(darkfield_proxy_tests PRIVATE darkfield_proxy Catch2::Catch2WithMain)

# 假的 slang-server（設計稿 05 §5 整合測試）：照腳本回應，同樣不連結 slang。
add_executable(fake_slang fake/fake_slang.cpp)
target_link_libraries(fake_slang PRIVATE darkfield_proxy)
target_compile_definitions(darkfield_proxy_tests PRIVATE
  DARKFIELD_LSP_PATH="$<TARGET_FILE:darkfield-lsp>"
  FAKE_SLANG_PATH="$<TARGET_FILE:fake_slang>"
  DARKFIELD_ANALYZER_PATH="$<TARGET_FILE:darkfield-analyzer>"
  DARKFIELD_UVM_SRC_DIR="${CMAKE_SOURCE_DIR}/third_party/uvm/src")
# 只依賴 darkfield-analyzer 這個執行檔（P5 整合測試要起它），不連結它：測試執行檔仍然不連結 slang。
add_dependencies(darkfield_proxy_tests darkfield-lsp fake_slang darkfield-analyzer)
target_include_directories(darkfield_proxy_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
catch_discover_tests(darkfield_proxy_tests PROPERTIES TIMEOUT 120)
