#include "analysis/ConfigDbGetScopeWildcard.h"

#include <string>

#include "analysis/GlobSyntax.h"

namespace darkfield {

std::vector<Diagnostic> checkConfigDbGetScopeWildcard(std::span<const ConfigDbAccess> accesses) {
    std::vector<Diagnostic> diagnostics;

    for (const ConfigDbAccess& access : accesses) {
        // set 端寫 pattern 是合法的 —— 萬用字元是單向的，那一側才是 pattern 側。
        if (access.op != ConfigDbOp::Get)
            continue;
        if (!access.instName)
            continue;
        if (access.origin != SourceOrigin::User)
            continue;
        if (!looksLikePattern(*access.instName))
            continue;

        Diagnostic diag;
        diag.code = "CFGDB-005";
        diag.severity = Severity::Warning;
        diag.location = access.location;
        diag.message = "uvm_config_db get() inst_name \"" + *access.instName + "\" contains " +
                       describePatternSyntax(*access.instName) +
                       ", but only the set() side is matched as a pattern; on the get side it is "
                       "a literal string";
        diagnostics.push_back(std::move(diag));
    }

    return diagnostics;
}

} // namespace darkfield
