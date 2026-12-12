#include "lsp/ConfigDbCompletion.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace darkfield {

namespace {

using CallKey = std::tuple<std::string, size_t, ConfigDbOp, std::string, std::string,
                           std::optional<std::string>>;

// 一組去重後的候選（設計稿 §3.3）。resolvedTypeNameForSort 只有 FieldName
// 用得到——去重鍵是 (fieldName, resolvedTypeName)，同一 label（fieldName）可能
// 出現多個 group，排序鍵的最後一段要能分辨它們；TypeArgument 的去重鍵是最終
// label（見 completeTypeArgument、修復輪 4 K1），label 本身就唯一決定
// group，這個欄位留空也不影響排序。
struct Group {
    std::string label;
    std::string resolvedTypeNameForSort;
    bool typeMatches = false;
    bool hasUser = false;
    size_t occurrences = 0;
    // 已計數的呼叫 (realPath, offset, op, typeName, fieldName, instName)：仿照收集層
    // AccessKey，BufferID 換成真實路徑加 offset，Type* 換成 typeName（toString），所以
    // 比 AccessKey 略粗：Type* 不同但 typeName 相同的兩筆也併（model/TypeNames.h 記了
    // 不同特化的 T 印成同一字串）。origin 與兩個特化旗標不進鍵。巨集多次呼叫共用位置，
    // 靠 fieldName／instName 分開。索引本身不去重，去重只在這裡（計數用）。
    std::set<CallKey> seenCalls;
    std::set<ConfigDbOp> ops;
    const ConfigDbKeyEntry* representative = nullptr;
};

CallKey callKey(const ConfigDbKeyEntry& entry) {
    return CallKey{entry.realPath, entry.offset,    entry.op,
                   entry.typeName, entry.fieldName, entry.instName};
}

bool matchesOppositeOp(const std::optional<ConfigDbOp>& siteOp, ConfigDbOp entryOp) {
    // 對向規則（§2）：op 已知時只取另一邊；op 未知（nullopt）時兩邊都取。
    if (!siteOp)
        return true;
    return entryOp != *siteOp;
}

bool startsWithPrefix(std::string_view label, std::string_view prefix) {
    if (prefix.size() > label.size())
        return false;
    return label.compare(0, prefix.size(), prefix) == 0;
}

// resolvedTypeName／typedPrefix 最後一個 "::" 之後的那一段（rfind：多層限定路徑
// 如 "a::b::my_cfg" 打 "my_c" 也要命中，用 find 只會切到 "b::my_cfg"）。
std::string_view tailAfterLastColon(std::string_view s) {
    size_t pos = s.rfind("::");
    return pos == std::string_view::npos ? s : s.substr(pos + 2);
}

// prefix 最後一個 "::" 之前（含 "::"）的部分，即使用者已經打出的限定路徑。
std::string_view qualifiedPrefix(std::string_view prefix) {
    size_t pos = prefix.rfind("::");
    return pos == std::string_view::npos ? std::string_view() : prefix.substr(0, pos + 2);
}

// TypeArgument 過濾與 label 決定（修復輪 2 G1、修復輪 3 H1）。
// entry.resolvedTypeName 經 slang TypePrinter 印出：直接引用 class 是裸名
// （third_party/slang TypePrinter.cpp:374-380 的 ClassType 只印 name，見
// McpTests.cpp 佐證），只有 typedef 才帶 lexical path（"pkg::my_cfg"）。
// 四條規則，依序判定：
//   1. label 整串以 prefix 開頭 → 命中，label = resolvedTypeName。
//   2. prefix 不含 "::"（使用者還沒打限定路徑）→ label 最後一段以 prefix
//      開頭 → 命中，label = resolvedTypeName（打 "my_c" 找到 "pkg::my_cfg"）。
//   3. prefix 含 "::"、resolvedTypeName 是裸名（直接引用 class，故意不含
//      "::"）→ resolvedTypeName 以 prefix 最後一段開頭 → 命中，
//      label = qualifiedPrefix(prefix) + resolvedTypeName——把使用者已打的
//      限定路徑補回候選文字，因為取代範圍含那段限定路徑，丟掉它會讓插入後
//      的程式碼在沒有 import 該 package 時編不過（例如
//      `uvm_config_db#(pkg::my_c` 補成 `uvm_config_db#(my_cfg` 就是錯的）。
//   4. 其餘（兩邊都有 "::" 但整串不符，或 prefix 含 "::" 而 resolvedTypeName
//      也含 "::" 但不是同一路徑）→ 不命中。
std::optional<std::string> typeArgumentLabel(const std::string& resolvedTypeName,
                                             const std::string& prefix) {
    if (startsWithPrefix(resolvedTypeName, prefix))
        return resolvedTypeName;

    bool prefixQualified = prefix.find("::") != std::string::npos;
    if (!prefixQualified) {
        if (startsWithPrefix(tailAfterLastColon(resolvedTypeName), prefix))
            return resolvedTypeName;
        return std::nullopt;
    }

    bool typeQualified = resolvedTypeName.find("::") != std::string::npos;
    if (!typeQualified && startsWithPrefix(resolvedTypeName, tailAfterLastColon(prefix)))
        return std::string(qualifiedPrefix(prefix)) + resolvedTypeName;

    return std::nullopt;
}

bool typeMatchesEntry(const std::string& typeArgumentText, const ConfigDbKeyEntry& entry) {
    return typeArgumentText == entry.resolvedTypeName || typeArgumentText == entry.typeName;
}

// User 優先於 Library；同為 User（或同為 Library）時取 (file, line) 較小者。
// 這是 detail 要顯示的「代表位置」。
bool isBetterRepresentative(const ConfigDbKeyEntry& candidate, const ConfigDbKeyEntry& current) {
    bool candidateUser = candidate.origin == SourceOrigin::User;
    bool currentUser = current.origin == SourceOrigin::User;
    if (candidateUser != currentUser)
        return candidateUser;
    if (candidate.file != current.file)
        return candidate.file < current.file;
    return candidate.line < current.line;
}

std::string basename(const std::string& file) {
    return std::filesystem::path(file).filename().string();
}

std::string opWord(const std::set<ConfigDbOp>& ops) {
    bool hasSet = ops.count(ConfigDbOp::Set) > 0;
    bool hasGet = ops.count(ConfigDbOp::Get) > 0;
    if (hasSet && hasGet)
        return "set/get";
    return hasSet ? "set" : "get";
}

std::string buildDetail(const Group& group) {
    std::string detail = opWord(group.ops);
    detail += " ";
    detail += group.representative->resolvedTypeName;
    detail += " — ";
    detail += basename(group.representative->file);
    detail += ":";
    detail += std::to_string(group.representative->line);
    if (group.occurrences > 1) {
        detail += "（另有 ";
        detail += std::to_string(group.occurrences - 1);
        detail += " 處）";
    }
    if (!group.hasUser)
        detail += " (UVM library)";
    return detail;
}

CompletionCandidate toCandidate(const Group& group) {
    CompletionCandidate candidate;
    candidate.label = group.label;
    candidate.detail = buildDetail(group);
    candidate.typeMatches = group.typeMatches;
    candidate.origin = group.hasUser ? SourceOrigin::User : SourceOrigin::Library;
    candidate.occurrences = group.occurrences;
    return candidate;
}

// 排序（§3.3）：typeMatches ↓ → origin==User 優先 → occurrences ↓ → label 字典序
// → resolvedTypeName 字典序打破平手（只有 FieldName 用得到，TypeArgument 的
// label 天生唯一，不會走到這一段）。
bool groupLess(const Group& a, const Group& b) {
    if (a.typeMatches != b.typeMatches)
        return a.typeMatches;
    if (a.hasUser != b.hasUser)
        return a.hasUser;
    if (a.occurrences != b.occurrences)
        return a.occurrences > b.occurrences;
    if (a.label != b.label)
        return a.label < b.label;
    return a.resolvedTypeNameForSort < b.resolvedTypeNameForSort;
}

std::vector<CompletionCandidate> groupsToSortedCandidates(std::vector<Group> groups) {
    std::stable_sort(groups.begin(), groups.end(), groupLess);

    std::vector<CompletionCandidate> result;
    result.reserve(groups.size());
    for (const auto& group : groups)
        result.push_back(toCandidate(group));
    return result;
}

std::vector<CompletionCandidate> completeFieldName(const CompletionSite& site,
                                                    const ConfigDbKeyIndex& index) {
    // 去重鍵：(fieldName, resolvedTypeName)。
    std::map<std::pair<std::string, std::string>, Group> groups;

    for (const auto& entry : index.entries) {
        if (!matchesOppositeOp(site.op, entry.op))
            continue;
        if (!startsWithPrefix(entry.fieldName, site.typedPrefix))
            continue;

        auto key = std::make_pair(entry.fieldName, entry.resolvedTypeName);
        Group& group = groups[key];
        group.label = entry.fieldName;
        group.resolvedTypeNameForSort = entry.resolvedTypeName;
        if (group.seenCalls.insert(callKey(entry)).second)
            group.occurrences++;
        group.ops.insert(entry.op);
        if (entry.origin == SourceOrigin::User)
            group.hasUser = true;
        if (typeMatchesEntry(site.typeArgumentText, entry))
            group.typeMatches = true;
        if (!group.representative || isBetterRepresentative(entry, *group.representative))
            group.representative = &entry;
    }

    std::vector<Group> flat;
    flat.reserve(groups.size());
    for (auto& [key, group] : groups)
        flat.push_back(std::move(group));
    return groupsToSortedCandidates(std::move(flat));
}

std::vector<CompletionCandidate> completeTypeArgument(const CompletionSite& site,
                                                       const ConfigDbKeyIndex& index) {
    // 去重鍵：最終 label（不是 resolvedTypeName）。規則 3（typeArgumentLabel）
    // 會把使用者已打的限定路徑補回候選文字，裸名 entry 與 typedef entry 的
    // resolvedTypeName 不同，但同一個 prefix 下可能算出同一個 label——插入
    // 文字相同就是同一個候選，用 resolvedTypeName 當鍵會讓它們沒被合併
    // （修復輪 4 K1）。fromDefaultParameters 的 entry 不進來（§2.2）：那個
    // 型別是湊出來的，不該被建議成型別引數。typeResolved 為 false 的 entry 也不進來：
    // 型別引數被 error 參數污染（`wrap#(<error>)`、`wrap#(p::base::T)`），
    // fromDefaultParameters 為 false 也可能發生，所以要另外看。FieldName 不受影響。
    std::map<std::string, Group> groups;

    for (const auto& entry : index.entries) {
        if (!matchesOppositeOp(site.op, entry.op))
            continue;
        if (entry.fromDefaultParameters)
            continue;
        if (!entry.typeResolved)
            continue;
        auto label = typeArgumentLabel(entry.resolvedTypeName, site.typedPrefix);
        if (!label)
            continue;

        Group& group = groups[*label];
        group.label = *label;
        if (group.seenCalls.insert(callKey(entry)).second)
            group.occurrences++;
        group.ops.insert(entry.op);
        if (entry.origin == SourceOrigin::User)
            group.hasUser = true;
        // typeMatches 對 TypeArgument 一律 false（§3.3）——不設定，保持預設值。
        if (!group.representative || isBetterRepresentative(entry, *group.representative))
            group.representative = &entry;
    }

    std::vector<Group> flat;
    flat.reserve(groups.size());
    for (auto& [key, group] : groups)
        flat.push_back(std::move(group));
    return groupsToSortedCandidates(std::move(flat));
}

} // namespace

std::vector<CompletionCandidate> completeConfigDb(const CompletionSite& site,
                                                  const ConfigDbKeyIndex& index) {
    switch (site.kind) {
        case CompletionSiteKind::FieldName:
            return completeFieldName(site, index);
        case CompletionSiteKind::TypeArgument:
            return completeTypeArgument(site, index);
        case CompletionSiteKind::None:
        default:
            return {};
    }
}

} // namespace darkfield
