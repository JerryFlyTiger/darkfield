#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lsp/Utf16.h"

// 已開啟文件的目前內容，套用 didOpen / didChange / didClose（LSP 3.17
// "textDocument/didChange"：contentChanges 依序套用，每一筆以前一筆套用後的內容為準；
// 沒有 range 的一筆是整份取代）。設計稿 05 §3.1、§3.3、§4.1。
//
// 純資料結構，不碰 JSON 與 I/O：協定訊息轉成下面的 struct 是呼叫端的事（P2 起）。
// 轉送程序與分析程序各持有一份實例（§3.1）。

namespace darkfield {

struct Utf16Range {
    Utf16Position start;
    Utf16Position end;
};

/// `TextDocumentContentChangeEvent`。range 為空表示整份取代。
/// 已棄用的 `rangeLength` 不收：spec 說以 range 為準。
struct DocumentChange {
    std::optional<Utf16Range> range;
    std::string text;
};

struct Document {
    std::string text;
    int64_t version = 0;
};

class DocumentStore {
public:
    /// 已開啟的 uri 再 open 一次：整份覆寫（spec 不允許重複 open，但不值得為此拒收）。
    void open(std::string uri, std::string text, int64_t version);

    enum class ChangeResult {
        Applied,
        /// uri 沒有開啟。內容不變。
        UnknownDocument,
        /// 某筆 range 的 start 換算成 byte offset 後在 end 之後。
        /// 整批都不套用，內容與 version 不變。
        InvalidRange,
    };

    /// 依序套用整批 changes，全部成功才生效（全有或全無）。
    /// range 超出文件範圍時照 Utf16.h 的規則夾到行尾或文件結尾，不算錯誤。
    ChangeResult change(std::string_view uri, int64_t version, std::span<const DocumentChange> changes);

    /// 回傳是否真的關掉了一份開啟中的文件。
    bool close(std::string_view uri);

    /// 沒開啟時回 nullptr。指標在下一次修改 store 之前有效。
    const Document* find(std::string_view uri) const;

    /// 所有開啟中的 uri，依字典序（§4.1 重送 didOpen 時順序固定，測試才寫得出來）。
    std::vector<std::string> uris() const;

    size_t size() const { return documents_.size(); }

private:
    std::map<std::string, Document, std::less<>> documents_;
};

} // namespace darkfield
