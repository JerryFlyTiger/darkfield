#pragma once

#include <span>
#include <string_view>
#include <vector>

#include "Diagnostic.h"
#include "model/ConfigDbAccess.h"

namespace darkfield {

/// 一條檢查的登記項：診斷碼 + 函式指標。
///
/// `run` 用普通函式指標而不是 `std::function` —— 所有既有檢查都是自由函式，
/// 沒有任何一條需要捕捉狀態（見 checkConfigDbTypeMismatch 等簽名），用函式指標
/// 就夠，不必為了型別抹除多付 std::function 的間接成本。
///
/// `code` 目前只是登記表裡的標籤，沒有生產路徑讀它：出口輸出的診斷碼來自
/// 各檢查自己填的 `Diagnostic::code`，不是這裡。兩處是各自寫死的字面值，
/// 它和函式實際輸出是否一致**沒有測試守**——把這裡改成錯的 code，只有
/// CheckRegistryTests 的字面值比對會紅，McpTests 的出口測試照樣綠
/// （2026-09-23 mutation 實測）。日後若拿它做 per-check 開關，要先補這條防線。
struct CheckEntry {
    std::string_view code;
    std::vector<Diagnostic> (*run)(std::span<const ConfigDbAccess>);
};

/// 依登記順序串接檢查輸出的登記表。
///
/// 這是設計稿 06 §3 第 1 點：`renderAnalyze()`（src/mcp/Tools.cpp）原本寫死呼叫
/// 001 → 004 → 005，日後接 LSP 出口時兩邊會各自維護一份清單、靜默分岔。
/// 現在兩個出口（MCP 的 mcp/main.cpp、LSP 的 lsp/Analyzer.cpp）各建一份
/// CheckRegistry，都呼叫 registerFreeChecks。
class CheckRegistry {
public:
    void add(CheckEntry entry) { checks_.push_back(entry); }

    std::span<const CheckEntry> entries() const { return checks_; }

    /// 依登記順序跑過每一條檢查，把輸出串接起來。不重排 —— 每條檢查各自的
    /// 輸出已經是決定性的，串起來就跟著決定性；不依位置重排，客戶端要排序
    /// 自己排（沿用 renderAnalyze 原本的規則）。
    std::vector<Diagnostic> runAll(std::span<const ConfigDbAccess> accesses) const {
        std::vector<Diagnostic> diagnostics;
        for (const auto& entry : checks_) {
            for (auto& diag : entry.run(accesses))
                diagnostics.push_back(std::move(diag));
        }
        return diagnostics;
    }

private:
    std::vector<CheckEntry> checks_;
};

/// 登記出貨的所有檢查（CFGDB-001、004、005）。
///
/// CFGDB-003（get 回傳值被丟棄）刻意不掛進這份出貨清單，理由見決策 34：
/// 語料實測（OpenTitan）使用者程式碼裡只命中 1 筆，而且是誤報；`void'()`
/// 在 LRM 與 slang 眼裡本來就是「我知道我在丟棄」的抑制語法，拿它當缺陷
/// 指標方向是反的。`returnValueUse` 仍照常序列化進 MCP 的
/// `darkfield.config_db_map`（見 src/mcp/Tools.cpp 的 renderConfigDbMap）——
/// 那是給 agent 的事實陳述，不是指控，不受這個判斷影響。**不要在這裡重新接上
/// checkConfigDbGetReturnIgnored**，那不是漏接，是刻意的決定。
void registerFreeChecks(CheckRegistry& registry);

} // namespace darkfield
