#include "analysis/ConfigDbGetReturnIgnored.h"

namespace darkfield {

std::vector<Diagnostic> checkConfigDbGetReturnIgnored(std::span<const ConfigDbAccess> accesses) {
    std::vector<Diagnostic> diagnostics;

    for (const ConfigDbAccess& access : accesses) {
        if (access.op != ConfigDbOp::Get)
            continue;
        if (access.origin != SourceOrigin::User)
            continue;
        if (access.returnValueUse != ReturnValueUse::Discarded)
            continue;
        // forced 特化裡的呼叫可能一行永遠不會執行（沒有人具現過那個 class）——
        // 與 CFGDB-001 對 get 整筆略過同一個理由（決策 24）。不像 004/005，
        // 這條檢查不靠字串折疊擋住它，必須自己判斷。
        if (access.fromForcedSpecialization)
            continue;

        Diagnostic diag;
        diag.code = "CFGDB-003";
        diag.severity = Severity::Warning;
        diag.location = access.location;
        diag.message = "uvm_config_db#(T)::get() return value is discarded: when nothing was "
                       "set, get() returns 0 and the value argument is left unchanged, so "
                       "discarding the return value throws away the only signal for whether the "
                       "lookup succeeded; the value is later used as 0/null and the resulting "
                       "error surfaces far from this call site";
        diagnostics.push_back(std::move(diag));
    }

    return diagnostics;
}

} // namespace darkfield
