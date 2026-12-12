# config_db fixtures

最小可重現的 SV/UVM 案例。**這些是餵真實 UVM 的 fixture**（需要 `third_party/uvm/src`
同時作為 `libraryFiles` 與 `includeDirs`），與 `tests/TestHelpers.h` 的簡化樁不同。

## `module_scope_tb.sv` / `package_scope_tb.sv` —— module scope 收集缺口的對照組

兩檔含**完全相同**的型別不匹配：`uvm_config_int::set`（實際型別
`uvm_bitstream_t`）搭配 `uvm_config_db#(int)::get`。唯一差別是程式碼放在哪裡。

| 檔案 | class 與呼叫的位置 | 使用者來源呼叫 | 診斷 |
|---|---|---|---|
| `package_scope_tb.sv` | package 內 | 2 筆 | **CFGDB-001 正確報出** |
| `module_scope_tb.sv` | module 內（class + `initial`） | **0 筆** | 0 |

`ConfigDbCollector` 只走 compilation unit 與 `getPackages()`（`ConfigDbCollector.cpp`），
**收不到 module 內的 config_db 呼叫**。這是 M1 就存在的缺口，2026-09-09 由 MCP
出口的端到端實測抓到——45 個單元測試、五輪冷讀、28 條 mutation 都沒碰到它，
因為那些驗的是「我們對 config_db 形狀的理解」，缺口卻在**走訪範圍**。

嚴重性不低：真實 testbench 最常見的 config_db 用法，正是頂層 module 的 `initial`
塊裡傳 virtual interface（`uvm_config_db#(virtual my_if)::set(null, "*", "vif", intf)`）。

**補這個缺口時，`module_scope_tb.sv` 應該從「0 筆」變成「2 筆 + CFGDB-001」，
而 `package_scope_tb.sv` 必須維持不變**——後者是防止修法把既有行為改壞的對照組。

### 手動重現

```sh
UVM=$PWD/third_party/uvm/src
printf '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"darkfield.config_db_map","arguments":{"files":["tests/fixtures/config_db/module_scope_tb.sv"],"libraryFiles":["'$UVM'/uvm_pkg.sv"],"includeDirs":["'$UVM'"]}}}\n' \
  | ./build/src/darkfield-mcp
```

詳見 `docs/log/2026-09-09.md`。
