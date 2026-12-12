#pragma once

#include <string_view>

#include <nlohmann/json.hpp>

#include "lsp/DocumentStore.h"

// 把 LSP 的 textDocument/didOpen、didChange、didClose 參數套用到 DocumentStore
// （LSP 3.17 "Text Document Synchronization"）。轉送程序的 Router 與分析程序的 Analyzer 共用，
// 兩邊對同一則訊息的解讀才會一致（設計稿 05 §3.1：兩個程序各持有一份 DocumentStore）。
// 不連結 slang。

namespace darkfield {

enum class DocumentNotification { DidOpen, DidChange, DidClose };

/// 套用一則文件通知的 params。回傳 store 的內容是否變了。
///
/// - 形狀不對（缺 uri、text 不是字串、range 不完整、contentChanges 不是陣列）：不套用、回 false，
///   不丟例外。didChange 的某一筆壞了就整批不收：套一半的內容比舊內容更糟。
/// - `textDocument.version` 沒有或不是整數時當 0（LSP 規定必填，但不因此丟掉整則通知）。
/// - didOpen 一律回 true（重複 open 也是整份覆寫）。didChange 對沒開啟的文件、反向 range 回 false。
bool applyDocumentNotification(DocumentStore& store, DocumentNotification kind,
                               const nlohmann::ordered_json& params);

} // namespace darkfield
