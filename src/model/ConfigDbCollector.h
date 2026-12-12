#pragma once

#include <vector>

#include "model/ConfigDbAccess.h"

namespace slang::ast {
class Compilation;
}

namespace darkfield {

/// 收集 compilation 內所有 uvm_config_db#(T)::set / ::get 呼叫。
///
/// **不需要 top-level module。** package 與 compilation unit 的 scope 各走一圈，
/// 沒有任何 module 時照樣收得到（理由與實證見
/// docs/design/01-config-db-check.md §3.1）。
///
/// **但也走 getRoot().topInstances**，否則 module / interface / program 內的呼叫
/// 一筆都收不到 —— 那些 body 要等實例化才具現出來。兩件事不衝突：前者是「沒有
/// top 時不能瞎掉」，後者是「有 top 時不能漏掉」。
///
/// 兩個後果，呼叫端必須知道：
///
/// 1. **本函式會 finalize compilation**（`getRoot()`，Compilation.h:345-349）。
///    之後再呼叫 `addSyntaxTree` 會丟例外（Compilation.cpp:166-173 丟
///    std::logic_error）。所有 syntax tree 必須先加完。
/// 2. **首次呼叫會付出一次全設計 elaboration 的成本。** 之後（同一個
///    Compilation）因 `finalized` 快速返回（Compilation.cpp:286-288），不重複付費。
///
///    對 darkfield.analyze 而言**總成本不變**：`renderAnalyze` 後面那圈
///    `getAllDiagnostics()` 反正會強制 elaborate 一次，只是改由本函式先付
///    —— 注意呼叫順序是 collect 在前（Tools.cpp:158）、getAllDiagnostics 在後
///    （:175），不是「早已付過」。
///
///    真正**新增**成本的只有 darkfield.config_db_map（renderConfigDbMap）：
///    它在此之前完全不觸發 elaboration。
///
/// 兩個**收不到**的殘留死角，都是 slang 的 top-level 偵測規則造成的，且**靜默**
/// 失敗（不會有 compileError）：
///
/// - 有必要參數（無預設值）又沒被任何地方實例化的 module / program，不會被選為
///   auto-top（Compilation.cpp:319-331 的 isValidTop：所有參數都要有預設值，
///   非型別參數則可由 CLI override 補足）。
/// - interface 永遠不會單獨成為 top（Compilation.cpp:360-361 只挑 Module /
///   Program，與 LRM 一致）。只有 bare interface、沒有任何 module 包住它的專案
///   會收到 0 筆。
///
/// 呼叫端**不得**開啟 CompilationFlags::LintMode —— 那會讓所有 generic
/// 特化被導進私有的 uninstantiatedSpecMap，靜默切斷取 T 的路徑。同上 §3.1。
std::vector<ConfigDbAccess> collectConfigDbAccesses(slang::ast::Compilation& compilation);

} // namespace darkfield
