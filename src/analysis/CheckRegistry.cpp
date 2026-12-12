#include "analysis/CheckRegistry.h"

#include "analysis/ConfigDbFieldWildcard.h"
#include "analysis/ConfigDbGetScopeWildcard.h"
#include "analysis/ConfigDbTypeMismatch.h"

namespace darkfield {

void registerFreeChecks(CheckRegistry& registry) {
    // 順序固定（001 → 004 → 005）：見標頭註解的順序規則。
    registry.add({"CFGDB-001", checkConfigDbTypeMismatch});
    registry.add({"CFGDB-004", checkConfigDbFieldWildcard});
    registry.add({"CFGDB-005", checkConfigDbGetScopeWildcard});
}

} // namespace darkfield
