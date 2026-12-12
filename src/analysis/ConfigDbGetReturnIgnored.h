#pragma once

#include <span>
#include <vector>

#include "Diagnostic.h"
#include "model/ConfigDbAccess.h"

namespace darkfield {

/// CFGDB-003 —— `uvm_config_db#(T)::get(...)` 的回傳值被丟棄（Warning）。
///
/// `get()` 回傳 bit：沒設定到值時回 0，`value` 引數維持原樣不變
/// （uvm_config_db.svh:121-144）。`void'(get(...))` 或裸呼叫 `get(...);` 把這個
/// 回傳值丟掉，等於放棄「有沒有設定成功」的唯一訊號——沒設定會被當成 0/null，
/// 錯誤點離現場很遠。見 docs/log/2026-09-20.md「## 規格」§S3。
///
/// 只報使用者來源、且不是強迫特化裡看到的呼叫（那一行永遠不會執行，理由與
/// CFGDB-001 對 get 整筆略過相同，決策 24）。`set()` 回傳 void，
/// `ReturnValueUse::NotApplicable` 永遠不報。
std::vector<Diagnostic> checkConfigDbGetReturnIgnored(std::span<const ConfigDbAccess> accesses);

} // namespace darkfield
