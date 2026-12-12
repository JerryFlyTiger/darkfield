#pragma once

#include <span>
#include <vector>

#include "Diagnostic.h"
#include "model/ConfigDbAccess.h"

namespace darkfield {

/// CFGDB-001 —— set 與 get 的型別不匹配。
///
/// 同一個 field_name 被以型別 T1 set、以 T2 get 且 T1 != T2 時，UVM runtime
/// 會靜默失敗（uvm_resource_pool.svh:596-600 直接濾掉，get() 只回 0，
/// 沒有任何診斷訊息）。這是本工具價值最高的檢查。
///
/// 只使用 field_name 與 type 兩個維度，完全不碰 scope，因此屬 Tier A：
/// 沒有 top-level module 時照常運作。見 docs/design/01-config-db-check.md §3.2。
std::vector<Diagnostic> checkConfigDbTypeMismatch(std::span<const ConfigDbAccess> accesses);

} // namespace darkfield
