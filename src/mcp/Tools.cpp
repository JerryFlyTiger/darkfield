#include "mcp/Tools.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include "analysis/CheckRegistry.h"
#include "analysis/DiagnosticDedup.h"
#include "analysis/Suppression.h"
#include "model/ConfigDbCollector.h"
#include "model/FileNames.h"
#include "model/TypeNames.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

namespace darkfield::mcp {

namespace {

/// Compilation 與其 SourceManager 的生命週期綁在一起（規格 §4 的硬約束：
/// ConfigDbAccess::valueType 是裸指標、SourceLocation 要靠對應的 SourceManager
/// 才能轉成 file/line/column）。兩支 tool 都必須在這個結構存活期間完成渲染。
struct CompiledUnit {
    /// 指派給 `libraryFiles` 的所有檔案共用同一個 SourceLibrary —— origin 判定
    /// 只在乎「是不是函式庫」，不需要區分多個具名函式庫。
    slang::SourceLibrary library{"mcp-library", 0};
    slang::SourceManager sourceManager;
    std::unique_ptr<slang::ast::Compilation> compilation;
};

std::string severityToString(darkfield::Severity severity) {
    switch (severity) {
        case darkfield::Severity::Error:
            return "error";
        case darkfield::Severity::Warning:
            return "warning";
        case darkfield::Severity::Info:
            return "info";
    }
    return "error";
}

std::string opToString(darkfield::ConfigDbOp op) {
    return op == darkfield::ConfigDbOp::Set ? "set" : "get";
}

std::string originToString(darkfield::SourceOrigin origin) {
    return origin == darkfield::SourceOrigin::Library ? "library" : "user";
}

std::string returnValueUseToString(darkfield::ReturnValueUse use) {
    switch (use) {
        case darkfield::ReturnValueUse::Used:
            return "used";
        case darkfield::ReturnValueUse::Discarded:
            return "discarded";
        case darkfield::ReturnValueUse::NotApplicable:
            return "not-applicable";
        case darkfield::ReturnValueUse::Unknown:
            return "unknown";
    }
    return "unknown";
}

/// 把位置渲染成 file/line/column 三個欄位，直接合併進傳入的 json 物件。
///
/// 檔名解析（`resolveAbsoluteFileName`）搬到 `model/FileNames.h`
/// 供 `model/ConfigDbKeyIndex.cpp` 共用，說明見該檔。
void mergeLocation(nlohmann::json& j, const slang::SourceManager& sourceManager,
                   slang::SourceLocation location) {
    j["file"] = resolveAbsoluteFileName(sourceManager.getFileName(location));
    j["line"] = sourceManager.getLineNumber(location);
    j["column"] = sourceManager.getColumnNumber(location);
}

/// `ToolInput` 的正規化形式，當暖快取的鍵。
///
/// 用 JSON 序列化四個欄位（維持呼叫端給定的順序）。相同輸入兩次呼叫會得到逐字
/// 相同的字串，因此可以直接比較字串相等；不做排序等進一步正規化 —— 順序不同
/// 的相同集合會被視為不同鍵，v1 不需要更聰明的正規化（§4：「只需保留最近一次」，
/// 沒有要求跨排列命中）。
std::string normalizeCacheKey(const ToolInput& input) {
    nlohmann::json j;
    j["files"] = input.files;
    j["includeDirs"] = input.includeDirs;
    j["defines"] = input.defines;
    j["libraryFiles"] = input.libraryFiles;
    return j.dump();
}

/// 編譯 `input` 描述的所有檔案。失敗（讀取錯誤：不存在、是目錄等）回傳錯誤訊息。
///
/// 這是 tool execution error（§5）：agent 看得懂也改得動，不是 protocol error。
std::variant<std::unique_ptr<CompiledUnit>, std::string> compile(const ToolInput& input) {
    auto unit = std::make_unique<CompiledUnit>();

    slang::parsing::PreprocessorOptions ppOptions;
    for (const auto& dir : input.includeDirs)
        ppOptions.additionalIncludePaths.push_back(dir);
    ppOptions.predefines = input.defines;

    slang::Bag options;
    options.set(ppOptions);

    unit->compilation = std::make_unique<slang::ast::Compilation>(options);

    auto addFile = [&](const std::string& path,
                       const slang::SourceLibrary* fileLibrary) -> std::optional<std::string> {
        auto bufferOrError = unit->sourceManager.readSource(path, fileLibrary);
        if (!bufferOrError) {
            return "failed to read file \"" + path + "\": " + bufferOrError.error().message();
        }
        auto tree =
            slang::syntax::SyntaxTree::fromBuffer(*bufferOrError, unit->sourceManager, options);
        unit->compilation->addSyntaxTree(tree);
        return std::nullopt;
    };

    for (const auto& file : input.files) {
        if (auto error = addFile(file, nullptr))
            return *error;
    }
    for (const auto& file : input.libraryFiles) {
        if (auto error = addFile(file, &unit->library))
            return *error;
    }

    return unit;
}

ToolResult failure(std::string message) {
    ToolResult result;
    result.isError = true;
    result.content = {{"message", std::move(message)}};
    return result;
}

/// 把 diagnostics[] 與 compileErrors[] 從一個已編譯好的 CompiledUnit 渲染成
/// ToolResult。runAnalyze 命中快取或現編都走這裡，確保兩條路徑輸出一致。
///
/// `registry` 由呼叫端（ToolExecutor::Impl）組好傳入：
/// 預設建構子只裝 registerFreeChecks，注入建構子（mcp/main.cpp 與測試）傳入呼叫端組好的 registry。
/// 這裡不再自己建一份，否則注入的檢查永遠跑不到。
///
/// `disabledChecks` 是設計稿 09 §3.2 的抑制出口之一，在 `registry.runAll` 之後、
/// 序列化成 JSON 之前套用（applySuppressions）。
ToolResult renderAnalyze(CompiledUnit& unit, const CheckRegistry& registry,
                         const std::vector<std::string>& disabledChecks) {
    auto accesses = collectConfigDbAccesses(*unit.compilation);
    auto diagnostics = registry.runAll(accesses);
    diagnostics = applySuppressions(std::move(diagnostics), unit.sourceManager,
                                    SuppressionConfig{disabledChecks});
    // 決策 71：include 又當根檔案時兩個 BufferID 看到同一個呼叫，出口去重。
    diagnostics = dedupeDiagnostics(std::move(diagnostics), unit.sourceManager);

    nlohmann::json diagnosticsJson = nlohmann::json::array();
    for (const auto& diag : diagnostics) {
        nlohmann::json j;
        j["code"] = diag.code;
        j["severity"] = severityToString(diag.severity);
        j["message"] = diag.message;
        mergeLocation(j, unit.sourceManager, diag.location);
        diagnosticsJson.push_back(std::move(j));
    }

    // slang 自己的 error 級診斷。必須回，否則「檔案根本沒編起來」與「編起來但
    // 沒有 UVM 問題」在客戶端看來都是空的診斷清單（§3.1）。
    slang::DiagnosticEngine engine(unit.sourceManager);
    std::vector<Diagnostic> compileErrors;
    for (const auto& diag : unit.compilation->getAllDiagnostics()) {
        // ⚠ diag.isError() 問的是 slang 對這個 DiagCode 的**預設**嚴重度
        // （見 third_party/slang/include/slang/diagnostics/Diagnostics.h），
        // 不是這次編譯實際生效的嚴重度。目前 compile() 只塞 PreprocessorOptions，
        // 從不覆寫任何診斷的嚴重度，所以兩者現在恆等，這裡暫時安全。
        // **日後若加入嚴重度覆寫（例如 --Werror 或 per-check 開關，見 §9 未決
        // 3），這裡必須改成看 DiagnosticEngine 實際判定後的嚴重度，否則
        // compileErrors[] 會漏報（使用者用 --Werror 升級的警告不會出現）或
        // 誤報（使用者刻意降級的錯誤仍被當成 error 回報）。**
        if (!diag.isError())
            continue;
        Diagnostic error;
        error.code = std::string(slang::toString(diag.code));
        error.severity = Severity::Error;
        error.message = engine.formatMessage(diag);
        // slang 自己的診斷位置可能還停在 macro expansion buffer 裡 ——
        // getLineNumber/getFileName 會自動解開，但 getColumnNumber **不會**
        // （slang 原始碼明文如此），若不先解開就會拿到 column == 0。
        // 既有已審過的 ConfigDbCollector.cpp:107 就是這樣做的，這裡照做。
        error.location = unit.sourceManager.getFullyOriginalLoc(diag.location);
        compileErrors.push_back(std::move(error));
    }
    // 決策 72：include 又當根檔案時 slang 從兩個 BufferID 各報一次同一個錯誤，
    // 不跨 BufferID 去重。必須在解開巨集位置之後才去重，鍵才是檔案位置。
    compileErrors = dedupeDiagnostics(std::move(compileErrors), unit.sourceManager);

    nlohmann::json compileErrorsJson = nlohmann::json::array();
    for (const auto& error : compileErrors) {
        nlohmann::json j;
        j["code"] = error.code;
        j["message"] = error.message;
        mergeLocation(j, unit.sourceManager, error.location);
        compileErrorsJson.push_back(std::move(j));
    }

    ToolResult result;
    result.isError = false;
    result.content = {{"diagnostics", std::move(diagnosticsJson)},
                      {"compileErrors", std::move(compileErrorsJson)}};
    return result;
}

/// 把 accesses[] 從一個已編譯好的 CompiledUnit 渲染成 ToolResult。
ToolResult renderConfigDbMap(CompiledUnit& unit) {
    auto accesses = collectConfigDbAccesses(*unit.compilation);

    // 同一個檔案有兩個以上 BufferID 時，同一個呼叫收集層各記一筆。常見的是 include 又當
    // 根檔案，被 include 兩次也一樣。去重放在出口，理由同決策 71：analyze 吃同一份
    // accesses，分析與比對不動（決策 73）。
    //
    // 鍵是「真實路徑 + offset + 去掉兩個旗標的整列輸出」：
    // - 路徑與 offset 分開「看起來一樣、實際是兩個呼叫」。輸出的 file、line 跟著 `line 走。
    // - 去掉旗標的整列輸出分開同一行的不同特化，除了兩個旗標以外有任何欄位不同都不併。
    //   typeResolved 在鍵裡，只差這欄的兩列不併。
    // - 只有 fromForcedSpecialization、fromDefaultParameters 不同的列併成一列，兩個旗標各取
    //   AND（決策 74）：
    //   - fromForcedSpecialization 是「這行可能不執行」。只要有一個特化確定會執行，這行就會執行。
    //   - fromDefaultParameters 是「T 可能是湊出來的」。只要有一列的型別不是湊的，這個
    //     逐字相同的型別就可信。
    //   列的順序維持第一次出現的順序。
    // - 用 json 本身比較，不用 dump()：裸 dump() 遇到非 UTF-8 字串會丟例外（見 Protocol.cpp）。
    // - 不需要 dedupeDiagnostics 的 isFileLoc 守衛：access.location 已解開巨集，而且鍵含旗標以外的
    //   整列，要併就得除了兩個旗標都逐字相同，不會把不相干的列併掉。
    using RowKey = std::tuple<std::string, size_t, nlohmann::json>;
    std::map<RowKey, size_t> seen; // 值是該列在 accessesJson 的索引

    nlohmann::json accessesJson = nlohmann::json::array();
    for (const auto& access : accesses) {
        nlohmann::json j;
        j["op"] = opToString(access.op);
        // §3.2：無法常數折疊時輸出 JSON null，不得輸出空字串 —— 空字串在 UVM
        // 有真實語意（退化成 cntxt.get_full_name()），兩者混同會讓 agent 讀到
        // 假資訊。
        j["fieldName"] = access.fieldName ? nlohmann::json(*access.fieldName) : nlohmann::json();
        j["instName"] = access.instName ? nlohmann::json(*access.instName) : nlohmann::json();
        j["typeName"] = access.valueType ? std::string(access.valueType->toString())
                                        : std::string("<unknown>");
        // §3.2：解出型別參數實際被指定的型別，與診斷訊息那一側
        // （ConfigDbTypeMismatch.cpp）用同一套邏輯，見 model/TypeNames.h。
        j["resolvedTypeName"] = resolvedTypeName(access.valueType);
        // 判準與分析層共用 isUnresolvedType（決策 25／81／82）。false 時 typeName 與
        // resolvedTypeName 的字串不可信。valueType 為 nullptr 視為未解析。放在鍵算完之前：
        // 只差這欄的兩列不併（見上方去重註解）。
        j["typeResolved"] = !isUnresolvedType(access.valueType);
        j["origin"] = originToString(access.origin);
        j["returnValueUse"] = returnValueUseToString(access.returnValueUse);
        mergeLocation(j, unit.sourceManager, access.location);
        std::string path = unit.sourceManager.getFullPath(access.location.buffer()).string();
        // 鍵用「還沒放進兩個旗標」的 j；旗標在鍵算完之後才加（決策 74）。
        auto [it, inserted] = seen.emplace(RowKey{std::move(path), access.location.offset(), j},
                                           accessesJson.size());
        if (inserted) {
            j["fromForcedSpecialization"] = access.fromForcedSpecialization;
            j["fromDefaultParameters"] = access.fromDefaultParameters;
            accessesJson.push_back(std::move(j));
        } else {
            auto& row = accessesJson[it->second];
            row["fromForcedSpecialization"] =
                row["fromForcedSpecialization"].get<bool>() && access.fromForcedSpecialization;
            row["fromDefaultParameters"] =
                row["fromDefaultParameters"].get<bool>() && access.fromDefaultParameters;
        }
    }

    ToolResult result;
    result.isError = false;
    result.content = {{"accesses", std::move(accessesJson)}};
    return result;
}

} // namespace

/// 暖快取本體：只保留最近一次的 (key, CompiledUnit)（§4：v1 只需保留最近一次）。
struct ToolExecutor::Impl {
    struct CacheEntry {
        std::string key;
        std::unique_ptr<CompiledUnit> unit;
    };
    std::optional<CacheEntry> cache;
    CheckRegistry registry;
};

ToolExecutor::ToolExecutor() : impl_(std::make_unique<Impl>()) {
    registerFreeChecks(impl_->registry);
}

ToolExecutor::ToolExecutor(CheckRegistry registry) : impl_(std::make_unique<Impl>()) {
    impl_->registry = std::move(registry);
}

ToolExecutor::~ToolExecutor() = default;

namespace {

/// 命中快取就回傳快取住的 CompiledUnit；否則現編一份，成功的話取代快取內容
/// （單筆快取，新的取代舊的）。失敗回傳錯誤訊息，快取維持不變。
std::variant<CompiledUnit*, std::string> getOrCompile(ToolExecutor::Impl& impl,
                                                       const ToolInput& input) {
    std::string key = normalizeCacheKey(input);
    if (impl.cache && impl.cache->key == key)
        return impl.cache->unit.get();

    auto compiled = compile(input);
    if (auto* error = std::get_if<std::string>(&compiled))
        return *error;

    impl.cache = ToolExecutor::Impl::CacheEntry{std::move(key),
                                                std::move(std::get<std::unique_ptr<CompiledUnit>>(compiled))};
    return impl.cache->unit.get();
}

} // namespace

std::variant<ToolInput, std::string> parseToolInput(const nlohmann::json& arguments) {
    if (!arguments.is_object())
        return std::string("arguments must be a JSON object");

    if (!arguments.contains("files") || !arguments["files"].is_array())
        return std::string("\"files\" is required and must be an array of strings");

    ToolInput input;
    for (const auto& file : arguments["files"]) {
        if (!file.is_string())
            return std::string("\"files\" must contain only strings");
        input.files.push_back(file.get<std::string>());
    }

    auto collectOptionalStrings =
        [&](const char* key, std::vector<std::string>& out) -> std::optional<std::string> {
        if (!arguments.contains(key))
            return std::nullopt;
        if (!arguments[key].is_array())
            return std::string("\"") + key + "\" must be an array of strings";
        for (const auto& value : arguments[key]) {
            if (!value.is_string())
                return std::string("\"") + key + "\" must contain only strings";
            out.push_back(value.get<std::string>());
        }
        return std::nullopt;
    };

    if (auto error = collectOptionalStrings("includeDirs", input.includeDirs))
        return *error;
    if (auto error = collectOptionalStrings("defines", input.defines))
        return *error;
    if (auto error = collectOptionalStrings("libraryFiles", input.libraryFiles))
        return *error;
    if (auto error = collectOptionalStrings("disabledChecks", input.disabledChecks))
        return *error;

    return input;
}

ToolResult ToolExecutor::runAnalyze(const ToolInput& input) {
    auto compiledOrError = getOrCompile(*impl_, input);
    if (auto* error = std::get_if<std::string>(&compiledOrError))
        return failure(*error);

    return renderAnalyze(*std::get<CompiledUnit*>(compiledOrError), impl_->registry,
                        input.disabledChecks);
}

ToolResult ToolExecutor::runConfigDbMap(const ToolInput& input) {
    auto compiledOrError = getOrCompile(*impl_, input);
    if (auto* error = std::get_if<std::string>(&compiledOrError))
        return failure(*error);

    return renderConfigDbMap(*std::get<CompiledUnit*>(compiledOrError));
}

} // namespace darkfield::mcp
