#include "model/ConfigDbKeyIndex.h"

#include "analysis/GlobSyntax.h"
#include "model/FileNames.h"
#include "model/TypeNames.h"
#include "slang/ast/types/Type.h"
#include "slang/text/SourceManager.h"

namespace darkfield {

ConfigDbKeyIndex buildConfigDbKeyIndex(const std::vector<ConfigDbAccess>& accesses,
                                       const slang::SourceManager& sourceManager) {
    ConfigDbKeyIndex index;

    for (const auto& access : accesses) {
        // §2.2：fieldName == nullopt 不進 index —— 沒有字串可補。
        if (!access.fieldName)
            continue;

        // §2.2：fieldName 是 pattern 不進 index —— 那不是鍵名。
        // UVM 對 field_name 做的是精確比對，不做 pattern 比對；這裡借用
        // `looksLikePattern`（本來是給 inst_name 用的）只是拿它當「看起來不像
        // 鍵名」的啟發式，不是宣稱 field_name 真的支援 glob（設計稿 §2.2）。
        if (looksLikePattern(*access.fieldName))
            continue;

        ConfigDbKeyEntry entry;
        entry.op = access.op;
        entry.fieldName = *access.fieldName;
        entry.typeName = access.valueType->toString();
        entry.resolvedTypeName = resolvedTypeName(access.valueType);
        entry.file = resolveAbsoluteFileName(sourceManager.getFileName(access.location));
        entry.line = sourceManager.getLineNumber(access.location);
        // 呼叫點拿不到 buffer 時，getFullPath 回空路徑，offset 視 location 而定（預設建構為 0，
        // NoLocation 不是 0），和 MCP 同樣取法；
        // 其他鍵欄位也相同時會併成一處。沒有驗證是否可達。
        entry.realPath = sourceManager.getFullPath(access.location.buffer()).string();
        entry.offset = access.location.offset();
        entry.instName = access.instName;
        entry.origin = access.origin;
        entry.fromForcedSpecialization = access.fromForcedSpecialization;
        entry.fromDefaultParameters = access.fromDefaultParameters;
        // valueType 由收集層（tryCollect）保證非 null；本迴圈前面已對它解參考（toString）。
        entry.typeResolved = !isUnresolvedType(access.valueType);

        index.entries.push_back(std::move(entry));
    }

    return index;
}

} // namespace darkfield
