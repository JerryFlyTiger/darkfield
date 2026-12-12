#pragma once

#include <string>

namespace slang::ast {
class Type;
}

namespace darkfield {

/// 訊息裡要印的型別名稱。**只影響訊息文字，不參與身分判定**（身分見
/// ConfigDbTypeMismatch.cpp 的 TypeByPointer）。
///
/// 型別參數的別名要解成它實際被指定成什麼：slang 的 TypePrinter 對
/// TypeAliasType 印的是別名自己的 scope + name，所以十個不同特化的 T 會印出
/// **完全相同**的 `p::agent_c::T`，使用者看不出那是哪一個 cfg class。
///
/// 解出來的東西印 targetType，**不是 getCanonicalType()**（2026-09-12 探針，
/// 六組形狀實測）：
///   - canonical 對 `typedef enum {RED,GREEN} color_e` 印
///     `enum{RED=32'sd0,GREEN=32'sd1}p::color_e`；
///   - canonical 對 class 會丟掉 package 前綴（`p::alias_cfg_t` → `real_cfg`），
///     而使用者在特化那一行寫的正是 `alias_cfg_t`。
/// 兩者都是退步，回歸守衛見 TypeNamePrintingTests.cpp 的對照組。
///
/// 鏈式（外層參數傳給內層參數）要遞迴：內層的 targetType 本身又是一個型別
/// 參數別名。保險絲比照 isUnresolvedType（見下方，實作在 TypeNames.cpp）——
/// 解不開就退回印別名本身，那是現況，不會比現在更糟。
std::string resolvedTypeName(const slang::ast::Type* type);

/// 這個型別其實是「不知道」嗎？（型別本身解析失敗、或型別參數遞迴下去有未解析的
/// 部分。）詳細理由與量測見 TypeNames.cpp 的實作註解。
/// 遞迴範圍：class 的型別參數、queue／動態／關聯／unpacked array 的元素（關聯陣列
/// 另含 index）、virtual interface 的參數、unpacked struct／union 的成員。
/// packed 型別不處理（slang 對有錯誤成員的 packed 型別已塌成 ErrorType）。
/// 其餘 canonical 型別回 false（nullptr、isError、depth > MaxDepth 先回 true）。
///
/// 三個消費端：CFGDB-001（分析層，ConfigDbTypeMismatch.cpp）、補全的型別引數
/// （經 ConfigDbKeyEntry::typeResolved，ConfigDbKeyIndex.cpp）與 MCP config_db_map
/// 的 typeResolved（mcp/Tools.cpp renderConfigDbMap）。nullptr 視為未解析。
/// `depth` 是遞迴深度，呼叫端不必給。
bool isUnresolvedType(const slang::ast::Type* type, int depth = 0);

} // namespace darkfield
