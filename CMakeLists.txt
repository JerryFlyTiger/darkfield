# slang（e8734864ae 起）要求 3.28，低於它的 CMake 在 add_subdirectory 時就會失敗。
cmake_minimum_required(VERSION 3.28)
project(Darkfield VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# slang 只當函式庫用（見 CLAUDE.md：不重寫、不 fork slang）。
# 刻意關掉它的 tests/tools/install，我們只要 slang::slang。
set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_INSTALL OFF CACHE BOOL "" FORCE)
# mimalloc（slang 透過 FetchContent 帶進來）在 Debug 預設是 MI_DEBUG=INTERNAL（等級 2）。3.5.1 的
# 等級 2 內部斷言會在程式結束時誤觸：Catch2 的 LeakDetector 解構子在 mimalloc 收掉 thread heap
# 之後才配置記憶體，`mi_assert_internal(theap==NULL)`（init.c:326）失敗，測試執行檔每次結束都 abort。
# 降到等級 1：只關掉 mi_assert_internal（mimalloc include/mimalloc/internal.h 的 MI_DEBUG>1 分支）。
# 保留記憶體填毒（src/free.c、src/alloc.c 的 MI_DEBUG>0），以及等級 1 連帶開啟的 MI_PADDING
# （types.h），double-free 與越界寫入由 free 時的 padding 檢查抓（src/free.c 的 mi_check_padding_on_free）。
# MI_STAT=2 與 MI_GUARDED=1 也跟著 MI_DEBUG>0 開著，升級前的 Debug（等級 2）本來就是如此。
# 不用 MI_NO_DEBUG：它等於 Release 的等級 0，會連這些檢查一起關掉。
# 只在 Debug 設成等級 1。其他建置類型明確寫回 DEFAULT（交給 mimalloc 自己決定，Release 是等級 0）：
# 快取會保留，同一個目錄從 Debug 改成 Release 時，不寫回的話 ON 會殘留下來。
# 兩個分支都 FORCE，所以命令列的 -DMI_DEBUG=... 在任何建置類型都會被蓋掉；要別的等級就改這裡。
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(MI_DEBUG "ON" CACHE STRING "" FORCE)
else()
  set(MI_DEBUG "DEFAULT" CACHE STRING "" FORCE)
endif()
add_subdirectory(third_party/slang)

# nlohmann/json：header-only，供 MCP server 解析 JSON-RPC 請求
# （slang 只有 JSON writer，見 docs/design/03-mcp-server.md §6）。
# 比照 slang 的做法明確關掉它自己的 tests/install。
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/json)

add_subdirectory(src)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

# 轉送層不得連結 slang（設計稿 05 §1、§3.1）。放在整份 configure 的最後：
# 在任何 target_link_libraries 之後才檢查，之後才加的連結也擋得住。
# 遞迴展開 LINK_LIBRARIES 與 INTERFACE_LINK_LIBRARIES，傳遞依賴也算。
function(_darkfield_collect_links target out_var)
  set(seen "${${out_var}}")
  if(TARGET ${target})
    get_target_property(aliased ${target} ALIASED_TARGET)
    if(aliased)
      set(target ${aliased})
    endif()
  endif()
  if(target IN_LIST seen)
    return()
  endif()
  list(APPEND seen ${target})
  if(TARGET ${target})
    get_target_property(links ${target} LINK_LIBRARIES)
    get_target_property(ilinks ${target} INTERFACE_LINK_LIBRARIES)
    foreach(lib IN LISTS links ilinks)
      if(NOT lib OR lib MATCHES "-NOTFOUND$")
        continue()
      endif()
      if(lib MATCHES "\\$<")
        # 產生器運算式（$<LINK_ONLY:x>、$<$<CONFIG:Debug>:x> 之類，可任意巢狀）：
        # 不解析結構，抽出所有像 target 名稱的片段逐一展開。CONFIG、Debug 這類
        # 條件片段不是 target，只會被記進清單，不會命中 slang 的比對。
        string(REGEX MATCHALL "[A-Za-z0-9_.+-]+(::[A-Za-z0-9_.+-]+)*" parts "${lib}")
        foreach(part IN LISTS parts)
          _darkfield_collect_links(${part} seen)
        endforeach()
      else()
        _darkfield_collect_links(${lib} seen)
      endif()
    endforeach()
  endif()
  set(${out_var} "${seen}" PARENT_SCOPE)
endfunction()

function(darkfield_assert_no_slang)
  foreach(target IN LISTS ARGN)
    set(all "")
    _darkfield_collect_links(${target} all)
    foreach(lib IN LISTS all)
      # slang 的 target 是 slang_slang，別名 slang::slang（third_party/slang/source/CMakeLists.txt）。
      # 錨定前綴，不用裸子字串：名稱碰巧含 slang 的無關函式庫（例如 GNU S-Lang）不誤擋。
      # 代價：slang 上游若改名，這條會漏；升級 slang 時要重跑 mutation C1–C5。
      if(lib MATCHES "^slang(::|_)")
        message(FATAL_ERROR
          "${target} 不得連結 slang，展開後的連結清單卻有 ${lib}（設計稿 05 §3.1）")
      endif()
    endforeach()
  endforeach()
endfunction()

set(_darkfield_no_slang_targets darkfield_proxy darkfield-lsp)
if(TARGET darkfield_proxy_tests)
  list(APPEND _darkfield_no_slang_targets darkfield_proxy_tests fake_slang)
endif()
darkfield_assert_no_slang(${_darkfield_no_slang_targets})
