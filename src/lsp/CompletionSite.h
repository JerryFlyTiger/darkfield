#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "model/ConfigDbAccess.h"

// src/lsp/ 在本里程碑不得 include 任何 LSP 協定型別或 JSON
// （docs/design/04-config-db-completion.md §3）。

namespace darkfield {

enum class CompletionSiteKind { None, TypeArgument, FieldName };

/// 游標在哪一種可以補 config_db 鍵的位置（設計稿 §2、§3.2）。
///
/// 只用 lexer 判定，不用 preprocessor 或 parser：打到一半的文件也判得出來。
struct CompletionSite {
    CompletionSiteKind kind = CompletionSiteKind::None;

    /// `::set` / `::get`。還沒打出來（TypeArgument 位置一定如此）時為 nullopt。
    std::optional<ConfigDbOp> op;

    /// FieldName：`#(` 與配對 `)` 之間的原始文字，去頭尾空白。TypeArgument：空。
    std::string typeArgumentText;

    /// 游標左邊、屬於被取代範圍的文字（FieldName 時不含開頭的 `"`）。
    /// TypeArgument：限定路徑各 token 的文字串接，不含其間的空白與註解
    /// （`pkg :: my_c` → `pkg::my_c`，`pkg /* c */ :: my_c` → `pkg::my_c`），
    /// replaceBegin/replaceEnd 仍是原文（含空白與註解）的範圍。
    std::string typedPrefix;

    /// 被取代範圍，buffer 的 byte offset，[replaceBegin, replaceEnd)。
    /// FieldName：字串內容（不含引號）；未結尾字串只到游標為止。
    size_t replaceBegin = 0;
    size_t replaceEnd = 0;
};

/// `cursorOffset` 是 byte offset。超過 `text.size()` 時回傳 None，不得崩潰。
CompletionSite classifyCompletionSite(std::string_view text, size_t cursorOffset);

} // namespace darkfield
