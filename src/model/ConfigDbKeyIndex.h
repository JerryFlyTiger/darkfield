#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "model/ConfigDbAccess.h"

namespace slang {
class SourceManager;
}

namespace darkfield {

/// 一筆 config_db 呼叫的**純字串快照**，給補全用
/// （docs/design/04-config-db-completion.md §3.1）。
///
/// 不含任何 slang 指標：ConfigDbAccess::valueType 綁在 Compilation 上，
/// 而補全請求發生在兩次編譯之間。快照之後，呼叫端可以留著「上一份好的 index」。
struct ConfigDbKeyEntry {
    ConfigDbOp op = ConfigDbOp::Set;
    std::string fieldName;
    std::string typeName;         ///< valueType->toString()
    std::string resolvedTypeName; ///< resolvedTypeName(valueType)，見 model/TypeNames.h
    std::string file;             ///< 絕對路徑，取法與 MCP 出口的位置序列化相同
    size_t line = 0;
    /// 補全計數（completeConfigDb）的去重鍵是 (realPath, offset, op, typeName, fieldName,
    /// instName)，仿照收集層 AccessKey：BufferID 換成真實路徑，Type* 換成 typeName，
    /// 所以比 AccessKey 略粗（同群組內 Type* 不同但 typeName 相同的兩筆也併）。origin 與兩個
    /// 特化旗標不進鍵。補全比 MCP 粗：MCP 的列鍵還含 origin、returnValueUse、resolvedTypeName、typeResolved、
    /// file／line／column，這些都不進 callKey。resolvedTypeName 在 FieldName 仍分開計（群組鍵
    /// 含它）；TypeArgument 以 label 分群組，不同 resolvedTypeName 可能同 label（裸名補回限定
    /// 路徑），label 相同就併。兩個旗標不進鍵才和決策 74 一致。
    /// files 與 libraryFiles 列同一檔時算一處，hasUser 取任一。
    /// 不能只用位置：巨集展開位置被解回巨集本體，同一個巨集的多次呼叫共用同一個
    /// (realPath, offset)，只靠 fieldName／instName 分開。
    /// `realPath`、`offset` 的取法與 MCP config_db_map 的去重鍵相同
    /// （mcp/Tools.cpp：`sourceManager.getFullPath(location.buffer()).string()`、
    /// `location.offset()`），不跟著 `` `line `` 走；file／line 是顯示用，會跟 `` `line ``。
    /// 同一檔案既被 include 又當根檔案時，兩份 buffer 的 BufferID 不同，這兩欄相同。
    /// `realPath` 另一個用途：Analyzer 的同檔補回（lsp/Analyzer.cpp）拿它和 broken 的檔名比對，
    /// 決定哪些 entries 屬於那個檔案（2026-11-18 起，原本比 `file`）。
    std::string realPath;
    size_t offset = 0;
    /// ConfigDbAccess::instName 的字串快照；nullopt 代表收集層沒折出來（不是空字串）。
    std::optional<std::string> instName;
    SourceOrigin origin = SourceOrigin::User;
    bool fromForcedSpecialization = false;
    bool fromDefaultParameters = false;
    /// !isUnresolvedType(valueType)（model/TypeNames.h）：型別本身、或型別引數遞迴下去
    /// 沒有解析失敗的部分。false 的例子：型別引數是 error 的 `wrap#(<error>)`，
    /// 或 base 沒有真實特化、T 是湊不出來的參數時的 `wrap#(T)`。同一個 label 字串
    /// 在 base 有真實特化時對應的型別是已解析的，所以判準看型別、不看 label 字串。**唯一的消費端是 TypeArgument 補全**
    /// （completeTypeArgument 跳過 false 的 entry）；FieldName 補全不看它，鍵名照常出現。
    /// 不進計數的去重鍵。遞迴範圍（容器元素、virtual interface 參數、unpacked
    /// struct／union 成員）見 isUnresolvedType（model/TypeNames.h）。
    bool typeResolved = true;
};

struct ConfigDbKeyIndex {
    /// 不去重：同一個鍵被 set 三次就是三筆，同一個呼叫被收兩次也是兩筆。
    /// 計數時以 (realPath, offset, op, typeName, fieldName, instName) 去重，見 completeConfigDb。
    std::vector<ConfigDbKeyEntry> entries;
};

/// 在 Compilation 還活著時呼叫。回傳值不含任何 slang 指標，可以活得比 Compilation 久。
///
/// 收哪些 access 見設計稿 §2.2：fieldName 為 nullopt 或是 pattern
/// （analysis/GlobSyntax.h 的 looksLikePattern）的不進。
ConfigDbKeyIndex buildConfigDbKeyIndex(const std::vector<ConfigDbAccess>& accesses,
                                       const slang::SourceManager& sourceManager);

} // namespace darkfield
