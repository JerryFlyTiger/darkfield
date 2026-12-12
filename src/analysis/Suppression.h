#pragma once

#include <string>
#include <vector>

#include "Diagnostic.h"
#include "slang/text/SourceManager.h"

namespace darkfield {

/// 抑制設定：來自 `.darkfield.json` 的 `disabledChecks` 或 MCP 輸入同名欄位
/// （設計稿 09 §3.2）。
struct SuppressionConfig {
    /// 要整批壓掉的診斷碼，例如 `{"CFGDB-005"}`。比對不分大小寫。
    std::vector<std::string> disabledCodes;
};

/// 套用兩種抑制出口（設計稿 09 §3），順序不變：
///
/// (a) `code` 落在 `config.disabledCodes` 裡的（大小寫不分）；
/// (b) 診斷錨點（`Diagnostic::location`）所在那一行、或緊接的上一行
///     （上一行必須是整行註解：除空白外只有那個註解）含
///     `darkfield: ignore` 指示，且指示涵蓋該診斷碼的。
///
/// `darkfield: ignore` 這幾個字只認小寫；後面接的診斷碼比對不分大小寫；
/// 沒有列出任何碼視為該行全部診斷碼都涵蓋。
///
/// 刻意不分辨指示是否真的寫在註解裡（字串字面值裡寫這串字也會生效）——
/// 省掉在這一層重新 lex 原始碼的成本，見設計稿 09 §3.1、§6 決定 69。
std::vector<Diagnostic> applySuppressions(std::vector<Diagnostic> diags,
                                          const slang::SourceManager& sm,
                                          const SuppressionConfig& config);

} // namespace darkfield
