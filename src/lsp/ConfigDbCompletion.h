#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "lsp/CompletionSite.h"
#include "model/ConfigDbKeyIndex.h"

namespace darkfield {

struct CompletionCandidate {
    std::string label;  ///< 要插入的文字：field 名稱（不含引號）或型別名稱
    std::string detail; ///< 例："set as my_cfg — env.sv:42（另有 2 處）"
    bool typeMatches = false;
    SourceOrigin origin = SourceOrigin::User;
    size_t occurrences = 1;
};

/// site + index → 排序好的候選清單（設計稿 §3.3）。
///
/// - 對向規則：正在寫 get → 候選來自 set；寫 set → 來自 get；op 未知 → 兩邊都列。
/// - 過濾：FieldName 的 label 以 site.typedPrefix 開頭（大小寫敏感）。
///   TypeArgument 的 label 通常是完整的 resolvedTypeName（可能帶 package 前綴，
///   如 "pkg::my_cfg"），但 typedPrefix 已含限定路徑、而 resolvedTypeName 是
///   裸名（直接引用 class）時，label 會補回 typedPrefix 的限定路徑部分
///   （修復輪 3 H1，見 ConfigDbCompletion.cpp 的 typeArgumentLabel，四條規則）。
/// - 去重：FieldName 用 (fieldName, resolvedTypeName)，TypeArgument 用最終 label
///   （不是 resolvedTypeName——裸名 entry 與 typedef entry 補回限定路徑後可能
///   算出同一個 label，插入文字相同即視為同一候選，修復輪 4 K1）。
/// - 計數（occurrences）：以 (realPath, offset, op, typeName, fieldName, instName) 去重，
///   鍵仿照收集層 AccessKey：BufferID 換成真實路徑，Type* 換成 typeName（toString），
///   所以比 AccessKey 略粗（同群組內 Type* 不同但 typeName 相同的兩筆也併）；origin 與兩個特化
///   旗標不進鍵。巨集多次呼叫共用位置，靠 fieldName／instName 分開。
/// - 排序：typeMatches ↓ → origin == User 優先 → occurrences ↓ → label 字典序。
/// - site.kind == None 時回傳空。
std::vector<CompletionCandidate> completeConfigDb(const CompletionSite& site,
                                                  const ConfigDbKeyIndex& index);

} // namespace darkfield
