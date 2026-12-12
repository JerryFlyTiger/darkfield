#pragma once

#include <span>
#include <vector>

#include "Diagnostic.h"
#include "model/ConfigDbAccess.h"

namespace darkfield {

/// CFGDB-005 —— `get()` 端的 `inst_name` 內含萬用字元或 `/regex/`（Warning）。
///
/// 萬用字元在 UVM 是**單向**的：`uvm_is_match(expr, str)` 的第一參數才是 pattern
/// （`uvm_globals.svh:341-343`），而 `uvm_resource_pool.svh:599` 傳的是
/// `uvm_is_match(rsrcs, scope)` —— `rsrcs` 是 **set 時存下來的 scope**，`scope`
/// 是 **get 端算出的查詢字串**。
///
/// 因此 get 端 `inst_name` 裡的 `*` 沒有任何萬用字元效果，它就是一個字面星號；
/// `/regex/` 的斜線也不會被剝掉。見 docs/design/01-config-db-check.md §1.3。
///
/// **set 端不檢查** —— 那一側寫 pattern 是合法且最常見的用法
/// （`uvm_config_db#(virtual my_if)::set(null, "*", "vif", intf)`）。
/// 只報使用者來源的呼叫。
///
/// Tier A：只看 inst_name 的字面內容，不需要 hierarchy，也不判斷這個 pattern
/// 實際比不比得到東西（那是 Tier B 的 CFGDB-006）。
std::vector<Diagnostic> checkConfigDbGetScopeWildcard(std::span<const ConfigDbAccess> accesses);

} // namespace darkfield
