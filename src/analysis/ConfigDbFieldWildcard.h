#pragma once

#include <span>
#include <vector>

#include "Diagnostic.h"
#include "model/ConfigDbAccess.h"

namespace darkfield {

/// CFGDB-004 —— `field_name` 內含萬用字元（Warning）。
///
/// `field_name` 是 `rtab` 的 hash key（`uvm_resource_pool.svh:592`），**只有精確
/// 相等**。名字看起來會做 regex 的 `lookup_regex_names` 實作上只是
/// `lookup_name(..., rpterr=0)`（`:847-851`），真正對 name 做 regex 的
/// `lookup_regex` 從未被 config_db 呼叫。
///
/// 這條檢查特別有價值，因為 **UVM 自己的文件註解說反了**：
/// `uvm_config_db.svh:96-97` 宣稱 `inst_name` 與 `field_name` 都可以是 glob 或
/// regex。照文件寫的人不會得到任何錯誤訊息，只是永遠拿不到值。
/// 見 docs/design/01-config-db-check.md §1.4。
///
/// set 端與 get 端都檢查 —— field_name 在哪一端都不是 pattern。
/// 只報使用者來源的呼叫（函式庫內部的呼叫使用者無從修起）。
///
/// Tier A：完全不碰 scope，沒有 top-level module 時照常運作。
std::vector<Diagnostic> checkConfigDbFieldWildcard(std::span<const ConfigDbAccess> accesses);

} // namespace darkfield
