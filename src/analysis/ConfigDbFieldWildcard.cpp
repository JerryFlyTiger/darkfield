#include "analysis/ConfigDbFieldWildcard.h"

#include <string>

#include "analysis/GlobSyntax.h"

namespace darkfield {

std::vector<Diagnostic> checkConfigDbFieldWildcard(std::span<const ConfigDbAccess> accesses) {
    std::vector<Diagnostic> diagnostics;

    for (const ConfigDbAccess& access : accesses) {
        // 折不出常數就是「不知道」，不是空字串（§4.1）。不知道就不下判斷。
        if (!access.fieldName)
            continue;
        // UVM 內部的呼叫使用者無從修起。與 CFGDB-001 同一個原則。
        if (access.origin != SourceOrigin::User)
            continue;
        if (!looksLikePattern(*access.fieldName))
            continue;

        Diagnostic diag;
        diag.code = "CFGDB-004";
        diag.severity = Severity::Warning;
        diag.location = access.location;
        diag.message = "uvm_config_db field name \"" + *access.fieldName + "\" contains " +
                       describePatternSyntax(*access.fieldName) +
                       ", but field_name is always matched exactly, so it will never match";
        diagnostics.push_back(std::move(diag));
    }

    return diagnostics;
}

} // namespace darkfield
