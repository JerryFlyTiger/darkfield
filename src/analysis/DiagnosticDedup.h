#pragma once

#include <vector>

#include "Diagnostic.h"
#include "slang/text/SourceManager.h"

namespace darkfield {

/// 對「同路徑、同 offset、同碼、同訊息」的診斷去重，保留第一筆，其餘順序不變（決策 71）。
///
/// 為什麼需要：同一個檔案被別的檔案 include、同時又是根檔案時，slang 有兩個 BufferID，
/// 共用同一份 FileData（同路徑、同文字，見 slang SourceManager::openCached）。收集會從兩個
/// BufferID 各看到同一個呼叫，於是在同一行報兩筆完全相同的診斷。
///
/// 鍵用路徑而不用 BufferID：兩個 BufferID 正是問題本身。LSP 出口的 snapshotLspDiagnostics
/// 以 weaklyCanonicalAbsolute(getFullPath(location.buffer())) 對應 URI（src/lsp/LspDiagnostics.cpp）。
/// 這裡少了 weaklyCanonicalAbsolute：openCached 本身以 weakly_canonical 路徑當快取鍵，
/// 命中時兩個 BufferID 共用同一份 FileData，getFullPath 是同一個字串，不必再正規化。
/// 「同範圍」以 offset 表示：LSP 的範圍由 offset 與同一份文字算出，兩者等價。
///
/// 不是檔案位置的診斷（巨集展開位置、NoLocation、預設建構的位置）原樣保留、不參與去重：
/// 它們的 getFullPath 都是空字串，巨集 buffer 的 offset 又從 0 起算，放進鍵會把不相干的診斷併掉。
/// 目前收集層以 getFullyOriginalLoc 定錨，實際不會產生巨集位置，這道守衛是防未來。
///
/// 副作用（不限於 include 又當根檔案的形狀）：任何來源產生的「同路徑、同 offset、同碼、同訊息」
/// 都會合併。例如參數化 class 同一行在多個特化下，若產生多筆訊息不含型別的 CFGDB-004／005，
/// 也會併成一筆（讀碼推論，log 2026-11-05 第 9 節）。2026-11-17 在 registry 層量到
/// 「產生」那一半：同一行兩筆 CFGDB-005（log 2026-11-17 第 2.3 節）。兩筆的訊息、offset
/// 是否相同、CFGDB-004、以及出口是否真的併成一筆，都沒量。
/// 巨集多次展開造成的同一個 compileErrors 項目也會合併：getFullyOriginalLoc 把每次展開都解回
/// 同一個檔案字元，可能是巨集定義處，也可能是被展開多次的巨集引數（決策 72）。
/// 消失的是「發生幾次」。語料實測被併掉的 26 筆，輸出都與留下的那筆逐字相同。
/// 使用者看到的是同一行、同一句話，合併是預期行為。
///
/// 範圍限制：`defines` 傳入的巨集不在檔案裡。每棵語法樹的每個 define 各有一個 buffer，
/// getFullPath 是各自的 `<unnamed_bufferN>`，所以跨根檔案不會合併，即使輸出的 file 都顯示
/// `<api>`（那是 line directive 設的名稱，不是鍵用的路徑。log 2026-11-06 第 4 節實測）。
/// 修改前就是這樣，不是這裡造成的。
std::vector<Diagnostic> dedupeDiagnostics(std::vector<Diagnostic> diags,
                                          const slang::SourceManager& sm);

} // namespace darkfield
