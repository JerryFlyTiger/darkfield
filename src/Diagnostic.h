#pragma once

#include <string>
#include <vector>

#include "slang/text/SourceLocation.h"

namespace darkfield {

enum class Severity { Info, Warning, Error };

/// 診斷的「相關位置」：指向支撐這條診斷的另一處原始碼。
struct RelatedLocation {
    slang::SourceLocation location;
    std::string message;
};

/// Darkfield 自己的診斷。刻意不直接用 slang::Diagnostic —— 我們的診斷碼
/// 與嚴重度是自有體系，之後要同時輸出到 LSP 與 MCP 兩個出口。
struct Diagnostic {
    std::string code;    ///< 例如 "CFGDB-001"
    Severity severity = Severity::Error;
    std::string message;
    slang::SourceLocation location;
    /// 相關位置。目前只有 CFGDB-001 填（指向訊息裡「is only set as」列出的 set 呼叫）；
    /// 其他檢查不填。出口（LSP）轉成 relatedInformation。
    std::vector<RelatedLocation> related;
};

} // namespace darkfield
