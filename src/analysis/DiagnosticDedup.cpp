#include "analysis/DiagnosticDedup.h"

#include <set>
#include <string>
#include <tuple>
#include <utility>

namespace darkfield {

std::vector<Diagnostic> dedupeDiagnostics(std::vector<Diagnostic> diags,
                                          const slang::SourceManager& sm) {
    using Key = std::tuple<std::string, size_t, std::string, std::string>;
    std::set<Key> seen;
    std::vector<Diagnostic> out;
    out.reserve(diags.size());
    for (auto& d : diags) {
        const slang::SourceLocation loc = d.location;
        // isFileLoc 為假的有：巨集展開位置、NoLocation（它的 BufferID 非 0，valid() 為真）、
        // 預設建構的位置（BufferID 0）。三者 getFullPath 都是空字串，不擋就會依 offset 誤併。
        if (!sm.isFileLoc(loc)) {
            out.push_back(std::move(d));
            continue;
        }
        std::string path = sm.getFullPath(loc.buffer()).string();
        if (seen.emplace(std::move(path), loc.offset(), d.code, d.message).second)
            out.push_back(std::move(d));
    }
    return out;
}

} // namespace darkfield
