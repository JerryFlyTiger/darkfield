#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "Diagnostic.h"
#include "lsp/Utf16.h"

namespace slang {
class SourceManager;
}

// Darkfield 診斷 → LSP `Diagnostic` 快照（設計稿 08 §2）。
//
// 「快照」跟 ConfigDbKeyIndex 同一條紀律：`Diagnostic::location` 是
// `slang::SourceLocation`，活不過 `Compilation`；這裡在 Compilation 還活著時
// 把它換算成不含指標的 UTF-16 range，之後就不再碰 SourceManager。

namespace darkfield {

struct LspRange {
    Utf16Position start;
    Utf16Position end;

    friend bool operator==(const LspRange&, const LspRange&) = default;
};

/// LSP `DiagnosticRelatedInformation`：`{location: {uri, range}, message}`。
struct LspRelated {
    std::string uri;
    LspRange range;
    std::string message;

    friend bool operator==(const LspRelated&, const LspRelated&) = default;
};

struct LspDiagnostic {
    std::string code;    ///< 例如 "CFGDB-001"
    int severity = 1;    ///< LSP DiagnosticSeverity：Error=1, Warning=2, Info=3
    std::string message;
    LspRange range;
    std::vector<LspRelated> related; ///< 空的就不送 `relatedInformation`

    friend bool operator==(const LspDiagnostic&, const LspDiagnostic&) = default;
};

/// 鍵是 client 給的原始 uri（不是路徑）。
using LspDiagnosticsByUri = std::map<std::string, std::vector<LspDiagnostic>>;

/// 絕對 POSIX 路徑 → `file://` URI。RFC 3986 unreserved 與 `/` 原樣，其餘位元組編成大寫 `%XX`。
/// 不是絕對路徑（含空字串）回 nullopt。`uriToPath`（Analyzer.h）能還原本函式的輸出（反方向不保證：`file://localhost/`、小寫 hex 等）。
std::optional<std::string> pathToUri(const std::filesystem::path& path);

/// 在 Compilation 還活著時呼叫。
///
/// 檔案對應：`sm.getFullPath(location.buffer())` 正規化之後查 `uriByPath`
/// （鍵的正規化方式與 `uriByPath` 的鍵一致，見 model/FileNames.h 的
/// `weaklyCanonicalAbsolute`）；查不到（不是開啟中的文件）就丟掉這筆
/// （設計稿 08 §2.2）。
///
/// `Diagnostic::related` 逐筆換成 `LspRelated`：檔案在 `uriByPath`（開啟中）就用 client 的原始
/// uri，否則用 `pathToUri`；轉不出 URI 只丟該筆 related，診斷本身保留。依 (uri, range)
/// 去重（同一檔案有多個 BufferID 時），保留第一次出現的順序。
LspDiagnosticsByUri snapshotLspDiagnostics(std::span<const Diagnostic> diags,
                                           const slang::SourceManager& sm,
                                           const std::map<std::string, std::string>& uriByPath);

/// `{range, severity, code, source: "darkfield", message[, relatedInformation]}`（設計稿 08 §2.2）。
/// `relatedInformation` 只在 related 非空時輸出。
nlohmann::json toLspJson(const LspDiagnostic& diagnostic);

} // namespace darkfield
