#include "analysis/ConfigDbTypeMismatch.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "model/TypeNames.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"

using namespace slang::ast;

namespace darkfield {

namespace {

/// 型別的**身分**鍵：指標。
///
/// 絕對不要改用名稱當身分 —— slang 的 TypePrinter 對 ClassType 只印 type.name，
/// 不加 package 前綴（third_party/slang/source/ast/types/TypePrinter.cpp:374-380，
/// 與 struct/enum 的 handler 會 printScope 不同）。因此 pkg_a::widget 與
/// pkg_b::widget 的 toString() 都是 "widget"，用名稱當鍵會把兩個真實不同的型別
/// 靜默塌縮成一個，直接造成 CFGDB-001 假陰性。
struct TypeByPointer {
    bool operator()(const Type* a, const Type* b) const { return a < b; }
};

/// 型別清單的上限。超過就截斷並說明還有幾個。
///
/// 換印法之前這個上限不存在也沒事：同一行的十個特化印出同一個字串，去重之後
/// 只剩一個。換之後它們是十個不同的名稱 —— 2026-09-11 的 OpenTitan 語料量測
/// 裡，dv_base_agent.sv:55 一行就有十個特化。
constexpr size_t MaxTypesInMessage = 5;

/// CFGDB-001 的 related 筆數上限。超過就截斷（排序後的前 N 筆），不加額外說明。
constexpr size_t MaxRelatedLocations = 10;

/// 把已排序、已去重的名稱接成訊息裡的清單。
std::string joinTypeNames(const std::vector<std::string>& names) {
    std::string result;
    const size_t shown = std::min(names.size(), MaxTypesInMessage);
    for (size_t i = 0; i < shown; ++i) {
        if (!result.empty())
            result += ", ";
        result += names[i];
    }
    if (names.size() > shown)
        result += " and " + std::to_string(names.size() - shown) + " more";
    return result;
}

/// 輸出順序用的排序鍵。**只影響列舉順序，不參與身分判定。**
///
/// 不能用指標位址排序：那會讓同一份程式碼兩次分析給出不同順序的診斷，
/// 對 LSP 是實質問題。改用（型別名稱, 宣告位置）—— 名稱相同的不同型別
/// 由宣告位置區分，兩者都與記憶體位址無關，故跨執行穩定。
struct TypeDisplayOrder {
    bool operator()(const Type* a, const Type* b) const {
        if (a == b)
            return false;
        if (!a)
            return true;
        if (!b)
            return false;
        // 用**顯示**名稱而不是 toString()：截斷要截掉的是清單尾巴，排序鍵
        // 與顯示名稱不一致的話，被截掉的就不是使用者看到的最後幾個。
        const std::string an = resolvedTypeName(a);
        const std::string bn = resolvedTypeName(b);
        if (an != bn)
            return an < bn;
        // ⚠ **以下這段經實測不可觀測**（2026-09-12，冷讀設計、主對話跑）：把它
        // 整段改成 `return false;`，113 條測試全綠。理由是名稱相同的項目在
        // set/get 兩側都會被名稱去重折成同一個字串，誰排前面不影響訊息文字。
        // 保留它是因為去重與排序是兩件事，哪天去重的位置或鍵變了，這條就是
        // 「跨執行穩定」唯一的退路 —— 但**不能宣稱它現在是一條防線**。
        //
        // 另有一個獨立的限制：同一個泛型 class 的同一個型別參數，在它的每個
        // 特化裡產生的 TypeAliasType 共用 paramDecls 的位置
        // （symbols/ParameterBuilder.cpp:165 用 decl.location 建構
        // TypeParameterSymbol），所以那些別名的 location 也全部相同，這條退路
        // 對它們本來就分不開。
        const slang::SourceLocation al = a->location;
        const slang::SourceLocation bl = b->location;
        if (al.buffer() != bl.buffer())
            return al.buffer().getId() < bl.buffer().getId();
        return al.offset() < bl.offset();
    }
};

/// 一個 (field, type) 底下所有呼叫的彙整。
///
/// `user` 只記「第一筆使用者來源的呼叫」，不記第一筆。
///
/// 先前用單一代表同時決定錨點與來源判定，若同一個 (field, type) 同時有函式庫與
/// 使用者的呼叫，而代表恰好被函式庫那筆佔走（順序由走訪與編譯單元加入順序決定，
/// 使用者無法控制），就會把一個使用者其實能定位的衝突整個壓下。
///
/// 沒有使用者來源時就是 null，此時整組衝突不報 —— 不需要保留函式庫那筆當
/// fallback，因為診斷永遠不會錨在函式庫程式碼上。
///
/// `users` 記**全部**使用者來源的呼叫（2026-11-05，決策 70）。get 側的錨點用它：
/// 每個 get 是獨立的失敗點，各自在執行時拿不到值。只報 `user` 那一筆，錨點就由
/// 呼叫收集順序（設定檔 files 陣列順序，無設定檔時是路徑排序）決定，落敗檔案的編輯器
/// 看不到診斷，而且勝出錨點上的 `darkfield: ignore` 會連帶壓掉別檔的真錯誤。
/// set 側的錨點仍用 `user`（退而錨在 set 側時只有一筆）。
struct TypeReps {
    const ConfigDbAccess* user = nullptr;
    std::vector<const ConfigDbAccess*> users;
    /// 非使用者來源（函式庫）的呼叫。**只供 related 使用**：不影響 `user`、`users`、
    /// `hasUser()`，get 側與錨點判定都不看它。
    std::vector<const ConfigDbAccess*> libraries;

    void add(const ConfigDbAccess& access) {
        if (access.origin != SourceOrigin::User) {
            libraries.push_back(&access);
            return;
        }
        if (!user)
            user = &access;
        users.push_back(&access);
    }

    /// 這個型別在這個 field 上有沒有任何使用者程式碼的呼叫。
    bool hasUser() const { return user != nullptr; }
};

/// 選一個使用者能據以採取行動的錨點。
///
/// UVM 本體自己就有真實的 config_db 呼叫（例如 uvm_root.svh:1143 以字面字串
/// "default_sequence" 呼叫 set），這些會與使用者的 get 湊成型別衝突。把診斷掛在
/// UVM 的原始碼上，使用者無從修起，等於雜訊。
///
/// 規則：優先錨在讀取端（靜默失敗是在 get 顯現的）；讀取端若沒有任何使用者來源
/// 的呼叫就退而錨在寫入端；兩端都沒有使用者來源則完全不報。
///
/// 這個函式只決定「退而錨在 set 側」與「兩端都沒有」這兩種情形，一律回一筆。
/// 讀取端有使用者來源時，呼叫端改為對 `TypeReps::users` 的每個不同位置各報一筆
/// （決策 70），不經過這裡的 get 分支；get 分支保留作為單一錨點的定義。
const ConfigDbAccess* pickUserAnchor(const TypeReps& getReps, const TypeReps& setReps) {
    if (getReps.user)
        return getReps.user;
    if (setReps.user)
        return setReps.user;
    return nullptr;
}

/// 兩個 class 型別是否算「同一個 class 身分」：同一個 generic class 的特化，
/// 或（都不是特化時）同一個 class 定義本身。
///
/// 只有一邊是特化、另一邊不是時視為不同身分——泛型與非泛型是兩個不同的
/// class 定義，不會湊巧撞成同一個。
bool sameClassIdentity(const Type& a, const Type& b) {
    const ClassType& ca = a.getCanonicalType().as<ClassType>();
    const ClassType& cb = b.getCanonicalType().as<ClassType>();
    if (ca.genericClass || cb.genericClass)
        return ca.genericClass != nullptr && ca.genericClass == cb.genericClass;
    return &ca == &cb;
}

/// `base` 是不是 `derived` 沿 `getBaseClass()` 往上走、（遞移）能走到的身分。
/// 每一層都套用 `sameClassIdentity`，所以中途經過的泛型特化一樣算數。
bool isTransitiveBaseOf(const Type& derived, const Type& base) {
    const Type* cur = &derived;
    while (cur && cur->isClass()) {
        if (sameClassIdentity(*cur, base))
            return true;
        cur = cur->getCanonicalType().as<ClassType>().getBaseClass();
    }
    return false;
}

/// 兩個 class 型別是否「同族」：同一個 generic class 的不同特化，或其中一個
/// 是另一個的（遞移）子類別。兩個方向都要試——`isTransitiveBaseOf(a, b)` 只
/// 找得到「b 是 a 的祖先」，反過來也要看。
bool classesAreKin(const Type& a, const Type& b) {
    return sameClassIdentity(a, b) || isTransitiveBaseOf(a, b) || isTransitiveBaseOf(b, a);
}

/// 兩個 virtual interface 型別是否指向同一個 interface **定義**——比對定義符號，
/// 不比參數，所以 `virtual my_if#(8)` 與 `virtual my_if#(16)` 算同族。
bool virtualInterfacesAreKin(const Type& a, const Type& b) {
    const auto& va = a.getCanonicalType().as<VirtualInterfaceType>();
    const auto& vb = b.getCanonicalType().as<VirtualInterfaceType>();
    return &va.iface.getDefinition() == &vb.iface.getDefinition();
}

/// CFGDB-001 判準收窄（設計稿 09 §2.1）：`s`（set 的型別）與 `g`（get 的型別）
/// 是否「可能指同一個東西」，值得拿去比對、報出來給使用者看。
///
/// | S、G 的種類 | kin 成立條件 |
/// |---|---|
/// | 兩個都是 virtual interface | 指向同一個 interface 定義 |
/// | 兩個都是 class | 同一個 generic class 或有（遞移）繼承關係 |
/// | 一個 class、一個 virtual interface | 不成立 |
/// | 其餘（整數、字串、struct……，或一邊具名一邊不是） | 成立（維持現行行為） |
///
/// 兩個引數對稱，呼叫順序不影響結果。
bool kin(const Type& s, const Type& g) {
    const bool sVif = s.isVirtualInterface();
    const bool gVif = g.isVirtualInterface();
    const bool sClass = s.isClass();
    const bool gClass = g.isClass();
    if (sVif && gVif)
        return virtualInterfacesAreKin(s, g);
    if (sClass && gClass)
        return classesAreKin(s, g);
    if ((sClass && gVif) || (sVif && gClass))
        return false;
    return true;
}

/// 同一個錨點位置底下，所有「找不到相符 set」的 get 型別。
///
/// 存在的理由：同一行原始碼在多個參數特化下會各產生一個事實，但診斷是給人看的，
/// 同一行報十次沒有任何資訊量。合併在呈現層做，收集層的去重不動 ——
/// 見 checkConfigDbTypeMismatch 裡的使用點。
struct Pending {
    std::vector<const Type*> getTypes;
    /// 合併進來的 get 之中，有沒有任何一筆寫在使用者程式碼裡。
    /// 用「有沒有任何一筆」而不是「是不是全部」：只要有一筆使用者能看到的
    /// 呼叫，這條診斷對他就是可行動的，不該加上「在函式庫裡」的免責註記。
    bool someGetInUserCode = false;
    /// 合併進來的每個 get，各自的 kinSets 聯集——訊息裡「is only set as」只列
    /// 這裡面的型別（設計稿 09 §2.2 第 4 點），不同族的 set 不列。用指標當鍵
    /// 是身分判定，理由同 TypeByPointer。
    std::set<const Type*, TypeByPointer> kinSetTypes;
    /// 聯集裡有沒有任何一筆來自使用者程式碼。
    bool someSetInUserCode = false;
};

/// SourceLocation 沒有 operator<，自己給一個穩定的順序（只用來當 map 的鍵，
/// 不決定輸出順序 —— 輸出順序見 locationOrder）。
struct LocationOrder {
    bool operator()(slang::SourceLocation a, slang::SourceLocation b) const {
        if (a.buffer() != b.buffer())
            return a.buffer().getId() < b.buffer().getId();
        return a.offset() < b.offset();
    }
};

} // namespace

std::vector<Diagnostic> checkConfigDbTypeMismatch(std::span<const ConfigDbAccess> accesses) {
    using TypeMap = std::map<const Type*, TypeReps, TypeByPointer>;
    std::map<std::string, TypeMap> setsByField;
    std::map<std::string, TypeMap> getsByField;
    /// 寫在「我們強迫產生的特化」裡的 set —— 那個參數化 class 在這次 compilation
    /// 內沒有任何人具現過（ConfigDbAccess::fromForcedSpecialization）。
    /// **只能解釋，不能指控**：見下方兩處使用點。
    std::map<std::string, TypeMap> forcedSetsByField;
    /// get 型別 → 它出現的所有位置（**所有 origin**，不像 TypeReps 只記使用者來源）。
    /// 兄弟認領用（決策 78）：認領者不限來源，所以不能從 TypeReps 取位置。
    using LocationSet = std::set<slang::SourceLocation, LocationOrder>;
    std::map<std::string, std::map<const Type*, LocationSet, TypeByPointer>> getLocationsByField;

    for (const ConfigDbAccess& access : accesses) {
        // fieldName 未知（無法常數折疊）就整筆略過：不知道鍵就不能下判斷。
        if (!access.fieldName || !access.valueType)
            continue;
        // 型別未知也一樣略過，理由見 isUnresolvedType。
        if (isUnresolvedType(access.valueType))
            continue;

        // 2026-09-11 之前這裡還有一段 fromDefaultSpecialization 的特判，以及
        // 一個 fieldsWithUncertainSet 集合，用來處理「T 是 slang 用參數預設值
        // 湊出來的、不可信」。那整套已經刪掉：收集器改叫
        // getInvalidSpecialization()，湊不出 T 的呼叫在收集階段就整筆消失，
        // 留下來的 T 全部是原始碼寫死的具體型別（理由與實測見
        // ConfigDbCollector.cpp 的收斂迴圈）。
        //
        // 取而代之的是一個**只關於「這一行會不會執行」**的不對稱處理。
        // fromForcedSpecialization 代表這個呼叫寫在一個從未被具現的參數化
        // class 裡：型別可信，但執行期不會發生。於是
        //
        // - **set**：進 forcedSetsByField，而不是 setsByField。它可以讓一個
        //   型別相符的 get 不被報（解釋），但不會讓一個原本「這個 field 根本
        //   沒有 set」的 field 變成「有 set 但型別不符」（指控）。後者正是
        //   2026-09-11 冷讀提出、實測確認的真誤報：一個從未被具現的工具類別
        //   對 "cfg" 做 set，會讓一個**完全無關**的真實 get 被報出來，而 "cfg"
        //   是 UVM 通用慣例，這個碰撞在真實程式碼裡必然發生。決策 24 把
        //   CFGDB-001 改成以 get 為中心，正是為了這件事。
        //   回歸測試：「從未被具現的 class 裡的 set，不得讓無關的真實 get 誤報」。
        //
        // - **get**：整筆略過。沒有人具現那個 class ⇒ 這一行執行期不會發生
        //   ⇒ 把診斷掛在它上面，使用者看到的是一條指著死程式碼的錯誤。
        //   回歸測試：「預設特化來的 get 不產生 CFGDB-001，即使沒有任何相符的
        //   set」（ConfigDbTypeMismatchTests.cpp）。
        //
        // 兩邊合起來就是「死程式碼既不指控、也不被指控，但可以作證」。方向上
        // 是拿召回率換精準度，與決策 24 一致：漏掉的是「某個從未被具現的
        // class 裡的型別不一致」，那種漏報無害 —— 真的有人去具現它的那一天，
        // 特化就是真的，診斷自然會出現。
        if (access.fromForcedSpecialization && access.op == ConfigDbOp::Get)
            continue;

        TypeMap& types =
            (access.op == ConfigDbOp::Get)
                ? getsByField[*access.fieldName]
                : (access.fromForcedSpecialization ? forcedSetsByField[*access.fieldName]
                                                   : setsByField[*access.fieldName]);
        types[access.valueType].add(access);
        if (access.op == ConfigDbOp::Get)
            getLocationsByField[*access.fieldName][access.valueType].insert(access.location);
    }

    std::vector<Diagnostic> diagnostics;

    // 走 get 端而不是走 set 端：靜默失敗是在 get 顯現的，而「有 set 沒人讀」是
    // CFGDB-002 的範圍，不是這條檢查的事。
    for (const auto& [field, getTypeMap] : getsByField) {
        auto setIt = setsByField.find(field);
        if (setIt == setsByField.end())
            continue; // 完全沒有 set —— 同樣是 CFGDB-002 的範圍
        const TypeMap& setReps = setIt->second;

        // 同一個錨點位置底下待合併的診斷。**每個 field 各自一份**，跨 field
        // 不合併：訊息裡有 field 名稱，兩個不同 field 湊在同一行也是兩件事。
        std::map<slang::SourceLocation, Pending, LocationOrder> pendingByLocation;
        /// 輸出順序用：位置第一次出現時記下。外層照已排序的 getTypes 走，同一個
        /// getType 的多個錨點照位置（LocationOrder）排序，所以跨執行穩定。
        /// 不直接走 map：那會讓不同 getType 的位置混在一起，只照 (buffer id, offset)。
        std::vector<slang::SourceLocation> locationOrder;

        // 身分用指標判定，但列舉順序必須跨執行穩定，故排序後再走。
        std::vector<const Type*> setTypes;
        std::vector<const Type*> getTypes;
        for (const auto& entry : setReps)
            setTypes.push_back(entry.first);
        for (const auto& entry : getTypeMap)
            getTypes.push_back(entry.first);
        std::sort(setTypes.begin(), setTypes.end(), TypeDisplayOrder{});
        std::sort(getTypes.begin(), getTypes.end(), TypeDisplayOrder{});

        for (const Type* getType : getTypes) {
            // 這裡用的是**單向**推論，方向要講清楚（第一版的註解把它寫成雙向，
            // 由冷讀指出）：
            //
            //   成立：沒有型別相符的 set ⇒ 這個 get 必然拿不到值。
            //   **不成立**：有型別相符的 set ⇒ get 會成功。
            //
            // 因為 uvm_resource_pool.svh:598-599 的過濾條件是 **type 且 scope**
            // 都要符合，不是只看 type。那筆型別相符的 set 若 scope 與這個 get
            // 完全不相交，get 一樣拿不到值。
            //
            // 我們只用成立的那個方向，所以**不會誤報**；代價是**漏報**：某個
            // scope 把 "cfg" 打錯型別、而另一個毫不相干的 agent 正好用那個型別
            // set 過同名 field，這條就啞了。對 "cfg" 這種通用 field name，
            // 漏報範圍不小 —— 這是拿召回率換精準度的自覺取捨，要解開需要
            // scope 分析（Tier B）。
            //
            // 2026-09-10 對 OpenTitan 語料量測：舊的「兩兩相乘」規則誤報 11/11，
            // 成因是 "cfg" 被多個 agent 各自使用、靠 scope 區分。11 → 3。
            // 那次量測**只驗證了精準度上升，沒有也無法驗證召回率的代價**
            // （語料裡沒有已知真陽性當 ground truth）。
            // 詳見 docs/log/2026-09-10-corpus.md。
            //
            // 2026-09-28 加上 kin(S, G) 判準（設計稿 09 §2.1、§2.2）：先把同
            // field 的 set 篩成 kinSets，kinSets 為空視同「沒有 set」，跳過
            // ——這就是 CFGDB-001 只在同族型別之間指控的地方。
            std::vector<const Type*> kinSetTypes;
            for (const Type* setType : setTypes) {
                if (kin(*setType, *getType))
                    kinSetTypes.push_back(setType);
            }
            if (kinSetTypes.empty())
                continue; // 不同族的 set 視同沒有 set

            bool hasMatchingSet = false;
            for (const Type* setType : kinSetTypes) {
                if (setType->isMatching(*getType)) {
                    hasMatchingSet = true;
                    break;
                }
            }
            // 強迫特化來的 set 在這裡**也算數**：它不能讓一個 field 從「沒有
            // set」變成「有 set」（那是上面 setsByField.find 那一關擋的），但
            // 既然原始碼裡確實寫著一個型別相符的 set，就不該斷言「沒有相符的
            // set」。只解釋、不指控，這裡就是「解釋」那一半。同樣先套 kin：
            // 不同族的強迫特化 set 一樣不該被拿來解釋一個同族判準下的指控。
            if (auto forcedIt = forcedSetsByField.find(field);
                !hasMatchingSet && forcedIt != forcedSetsByField.end()) {
                for (const auto& [forcedType, unused] : forcedIt->second) {
                    if (kin(*forcedType, *getType) && forcedType->isMatching(*getType)) {
                        hasMatchingSet = true;
                        break;
                    }
                }
            }
            if (hasMatchingSet)
                continue;

            // 兄弟認領（決策 78，設計稿 09 §2.4）。
            //
            // 規則：和 `getType` 在**同一個位置**（ConfigDbAccess::location，已解
            // 巨集）的其他非 forced get 型別 G' 是它的兄弟。kinSetTypes 裡和某個
            // 兄弟 isMatching 的 set，被兄弟認領，不拿來指控 `getType`。扣掉之後
            // 為空就不報（視同這個特化沒有 set，屬 CFGDB-002 的範圍；CFGDB-002 尚未實作，
            // 見 docs/design/01-config-db-check.md §5 第 4 點，
            // 被壓掉的 get 目前沒有任何檢查接手）；還有剩的照報，
            // 下面的錨點挑選、訊息清單、「全部在函式庫」判定都只看剩下的。
            //
            // 為什麼：語料 push_pull_agent.sv:27，泛型 agent 的一行 get 在四個
            // 特化下各是一個型別，各 agent 在自己的 scope set 自己那個特化，但
            // 沒有實例樹時，把 `(32,33)` 的 get 拿去對質別人的 `(32,32)` set 是誤報
            // （log 2026-11-25 第 1 節）。
            //
            // 認領者不限來源（user 或 library）。forced get 在上面收集時就已略過，
            // 不會成為兄弟。forced set（forcedSetsByField）不參與認領，只做上面的
            // 「解釋」。
            //
            // 已知代價（決策 78 (2)）：巨集本體裡的 get 被兩處以不同 T 展開時，兩處
            // 解回同一個位置，會互當兄弟，放掉其中一種 T 的錯誤。要分辨得在收集層
            // 記「位置是否來自巨集本體」，沒做，見 backlog「CFGDB-001 兄弟認領把巨集
            // 本體的兩處展開當成兄弟」。
            //
            // **逐位置認領，不是以 get 型別為單位。** 同一個型別 G 可以出現在多個
            // 位置：L1 是有兄弟特化的泛型 agent 那一行，L2 是另一個非泛型 class 的
            // 一行 get，型別同為 G、沒有兄弟。若以 G 為單位，只要 L1 有兄弟，被認領
            // 的 set 就從整個 kinSetTypes 拿掉，L2 的真錯誤跟著被壓掉。所以認領只
            // 看「這個錨點位置上」的兄弟（unclaimedAt）。
            auto unclaimedAt = [&](const LocationSet& locs) {
                std::vector<const Type*> result = kinSetTypes;
                auto locIt = getLocationsByField.find(field);
                if (locIt == getLocationsByField.end())
                    return result;
                std::vector<const Type*> siblings;
                for (const auto& [otherType, otherLocs] : locIt->second) {
                    if (otherType == getType)
                        continue;
                    for (const slang::SourceLocation& loc : locs) {
                        if (otherLocs.count(loc)) {
                            siblings.push_back(otherType);
                            break;
                        }
                    }
                }
                if (siblings.empty())
                    return result;
                std::erase_if(result, [&](const Type* setType) {
                    for (const Type* sibling : siblings) {
                        if (setType->isMatching(*sibling))
                            return true;
                    }
                    return false;
                });
                return result;
            };

            // 錨點的 set 側代表：優先取有使用者來源的那一筆，只在 unclaimed 裡挑
            // ——不相干型別的使用者來源不該影響「這條診斷算不算函式庫」的判定。
            auto pickSetAnchorRep = [&](const std::vector<const Type*>& unclaimed) {
                for (const Type* setType : unclaimed) {
                    if (setReps.at(setType).hasUser())
                        return &setReps.at(setType);
                }
                return &setReps.at(unclaimed.front());
            };

            const TypeReps& getRep = getTypeMap.at(getType);

            // 錨點位置：有使用者 get 時，每個使用者 get 各一個（決策 70）；否則退而
            // 錨在 set 側，照舊一個。
            //
            // 不對位置去重。同一個 getType 底下可以有多筆同位置的 access：收集層的
            // 去重鍵（ConfigDbCollector.cpp 的 AccessKey）還含 op、field、instName，
            // 這裡分組不看 instName。例如同一個 get 巨集用兩次、inst 引數不同，
            // 位置都是巨集定義處。這時同一位置會進迴圈多次，由下面的
            // `pending.getTypes.empty()` 擋住重複的 locationOrder，訊息再依名稱去重，
            // 結果仍是一筆。測試：`同一位置、同一 get 型別有多筆使用者 get（巨集 inst
            // 引數不同）時只報一筆`。2026-11-05 曾有一個位置去重的 set，mutation 成
            // `if (true)` 全綠（log 2026-11-05 M2），已刪。
            //
            // 每個錨點各自帶一份 unclaimed（兄弟認領，逐位置）。
            std::vector<const ConfigDbAccess*> anchors;
            std::vector<std::vector<const Type*>> anchorUnclaimed;
            if (getRep.hasUser()) {
                anchors = getRep.users;
                // 收集順序現在由收集器排成固定（平手形狀除外，見 ConfigDbCollector.cpp 的
                // sortSpecializationsStably）；這裡仍依位置排序，是為了不依賴它。
                std::sort(anchors.begin(), anchors.end(),
                          [](const ConfigDbAccess* a, const ConfigDbAccess* b) {
                              return LocationOrder{}(a->location, b->location);
                          });
                for (const ConfigDbAccess* anchor : anchors)
                    anchorUnclaimed.push_back(unclaimedAt(LocationSet{anchor->location}));
            } else {
                // 只能錨在 set 側：和使用者 get 的錨點一樣逐位置認領（同 S9）。G 的
                // 每個位置各自算 unclaimed，任何一個位置的 unclaimed 非空就報；
                // 訊息與錨點挑選用的是各位置 unclaimed 的聯集（保持 kinSetTypes 順序）。
                // 若取 G 所有位置的聯集當兄弟來源，某個位置的兄弟會把 set 認領光，
                // 連帶壓掉 G 另一個沒有兄弟的位置的真錯誤。
                // G 沒有任何位置記錄時，unclaimedAt 的空集合回傳整個 kinSetTypes。
                std::vector<const Type*> unclaimed;
                const LocationSet* myLocs = nullptr;
                if (auto locIt = getLocationsByField.find(field); locIt != getLocationsByField.end()) {
                    if (auto myIt = locIt->second.find(getType); myIt != locIt->second.end())
                        myLocs = &myIt->second;
                }
                if (myLocs == nullptr || myLocs->empty()) {
                    unclaimed = unclaimedAt(LocationSet{});
                } else {
                    std::set<const Type*> unclaimedUnion;
                    for (const slang::SourceLocation& loc : *myLocs) {
                        for (const Type* t : unclaimedAt(LocationSet{loc}))
                            unclaimedUnion.insert(t);
                    }
                    for (const Type* t : kinSetTypes) {
                        if (unclaimedUnion.count(t))
                            unclaimed.push_back(t);
                    }
                }
                if (unclaimed.empty())
                    continue;
                if (const ConfigDbAccess* anchor = pickUserAnchor(getRep, *pickSetAnchorRep(unclaimed))) {
                    anchors.push_back(anchor);
                    anchorUnclaimed.push_back(std::move(unclaimed));
                }
            }
            if (anchors.empty())
                continue; // 兩端都沒有使用者來源，不是使用者能處理的問題

            // **不在這裡產生診斷，先累積到錨點位置底下。** 同一行原始碼在多個
            // 特化下會走到這裡多次（`uvm_config_db#(CFG_T)::get` 寫在參數化
            // class 裡，每個特化的 CFG_T 都是不同型別），每次都是一個技術上
            // 不同的事實 —— 但使用者看到的是同一行出現 N 次。2026-09-11 的
            // OpenTitan 語料量測：dv_base_agent.sv:55 一行就 10 條。
            //
            // 合併只做在**呈現層**。收集層的去重鍵含 T 是刻意的
            // （ConfigDbCollector.cpp 的 AccessKey），動它會直接弄壞 CFGDB-001
            // 的型別比對：不同 T 就是不同的比對前提，塌掉之後只剩其中一個。
            for (std::size_t i = 0; i < anchors.size(); ++i) {
                const ConfigDbAccess* anchor = anchors[i];
                const std::vector<const Type*>& unclaimed = anchorUnclaimed[i];
                if (unclaimed.empty())
                    continue; // 這個位置的 set 全被兄弟認領，視同沒有 set
                Pending& pending = pendingByLocation[anchor->location];
                if (pending.getTypes.empty())
                    locationOrder.push_back(anchor->location);
                pending.getTypes.push_back(getType);
                if (getRep.hasUser())
                    pending.someGetInUserCode = true;
                // 這個 get 的 kinSets 併入這個位置的聯集——訊息只列同族型別
                // （設計稿 09 §2.2 第 4 點）。不同的 get 合併到同一個位置時，
                // 各自的 kinSets 可能不同，所以聯集要逐一累加，不能只取其中一個。
                for (const Type* setType : unclaimed) {
                    pending.kinSetTypes.insert(setType);
                    if (setReps.at(setType).hasUser())
                        pending.someSetInUserCode = true;
                }
            }
        }

        if (locationOrder.empty())
            continue;

        for (slang::SourceLocation location : locationOrder) {
            const Pending& pending = pendingByLocation.at(location);

            // set 清單也去重：兩個不同的型別可以印出同一個名稱（ClassType 不印
            // package 前綴，見 TypeByPointer），而訊息裡同一個名字出現兩次沒有
            // 任何資訊量。與 get 側同理，只是那裡的成因是型別參數。這裡只列
            // 這個位置底下的 kinSets 聯集，不是整個 field 的全部 set。
            std::vector<const Type*> pendingSetTypes(pending.kinSetTypes.begin(),
                                                       pending.kinSetTypes.end());
            std::sort(pendingSetTypes.begin(), pendingSetTypes.end(), TypeDisplayOrder{});
            std::vector<std::string> setNames;
            {
                std::set<std::string> seen;
                for (const Type* setType : pendingSetTypes) {
                    std::string name = resolvedTypeName(setType);
                    if (seen.insert(name).second)
                        setNames.push_back(std::move(name));
                }
            }
            const std::string setTypeList = joinTypeNames(setNames);

            // **依顯示名稱去重。** 同一行的多個特化常常印出**完全相同**的字串：
            // slang 的 TypePrinter 對型別參數印的是別名本身（`X::CFG_T`）而不是
            // 它被指定成什麼，所以 10 個不同的 ClassType 可以都印成
            // `dv_base_agent_pkg::dv_base_agent::CFG_T`。不去重的話訊息會變成
            // 同一個名字重複十次，比沒合併還糟。
            //
            // 用名稱去重**只影響訊息文字**，不影響上面的比對 —— 比對用的是型別
            // 指標（TypeByPointer 的註解說明了為什麼不能用名稱當身分）。
            std::vector<std::string> getNames;
            std::set<std::string> seenNames;
            for (const Type* getType : pending.getTypes) {
                std::string name = resolvedTypeName(getType);
                if (!seenNames.insert(name).second)
                    continue;
                getNames.push_back(std::move(name));
            }
            const std::string getTypeList = joinTypeNames(getNames);

            // related：指向訊息「is only set as」列出的 set 呼叫。
            // 來源只能是這個位置 Pending 的 kinSetTypes 聯集（累積迴圈裡的 unclaimed），
            // 也就是 diagnostic 已經據以判定的證據。不同族的 set（決策 67）、被兄弟認領的
            // set（決策 78）、forced 的 set（決策 24；在 forcedSetsByField，不在 setReps）
            // 都不在其中。related 只能是既有判定的證據，不新增指控。
            struct RelatedGroup {
                std::vector<const Type*> types;
                bool library = false;
            };
            std::map<slang::SourceLocation, RelatedGroup, LocationOrder> relatedGroups;
            for (const Type* setType : pending.kinSetTypes) {
                const TypeReps& reps = setReps.at(setType);
                for (const ConfigDbAccess* a : reps.users) {
                    relatedGroups[a->location].types.push_back(setType);
                }
                for (const ConfigDbAccess* a : reps.libraries) {
                    RelatedGroup& g = relatedGroups[a->location];
                    g.types.push_back(setType);
                    g.library = true;
                }
            }
            // 使用者來源在前、函式庫在後；同類之內依 (buffer id, offset)，不用指標值。
            std::vector<RelatedLocation> userRelated;
            std::vector<RelatedLocation> libraryRelated;
            for (auto& [loc, group] : relatedGroups) {
                if (loc == location)
                    continue; // 不指向診斷自己：錨在 set 側時，或巨集以形式參數把同一本體展開成 set 與 get 時
                std::sort(group.types.begin(), group.types.end(), TypeDisplayOrder{});
                std::vector<std::string> names;
                std::set<std::string> seenRelated;
                for (const Type* t : group.types) {
                    std::string name = resolvedTypeName(t);
                    if (seenRelated.insert(name).second)
                        names.push_back(std::move(name));
                }
                RelatedLocation r;
                r.location = loc;
                r.message = "set as " + joinTypeNames(names);
                if (group.library) {
                    r.message += " (library code)";
                    libraryRelated.push_back(std::move(r));
                } else {
                    userRelated.push_back(std::move(r));
                }
            }

            Diagnostic diag;
            for (auto* list : {&userRelated, &libraryRelated})
                for (RelatedLocation& r : *list)
                    if (diag.related.size() < MaxRelatedLocations)
                        diag.related.push_back(std::move(r));
            diag.code = "CFGDB-001";
            diag.severity = Severity::Error;
            diag.location = location;
            diag.message = "uvm_config_db field \"" + field + "\" is get as " + getTypeList +
                           " but is only set as " + setTypeList;
            // pending.someSetInUserCode 是這個位置底下 kinSets 聯集的「有沒有
            // 任何一筆來自使用者程式碼」，為假等於「列出的 set 沒有任何一筆來自
            // 使用者程式碼」。措辭要講清楚是**全部**，不然清單有多個型別時會被
            // 讀成只有其中一個在函式庫裡。
            if (!pending.someSetInUserCode)
                diag.message += " (all of these sets are in library code)";
            if (!pending.someGetInUserCode)
                diag.message += " (the get is in library code)";

            diagnostics.push_back(std::move(diag));
        }
    }

    return diagnostics;
}

} // namespace darkfield
