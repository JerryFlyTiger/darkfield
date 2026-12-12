#include "model/ConfigDbCollector.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/TypeNames.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Scope.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/text/SourceManager.h"

using namespace slang::ast;

namespace darkfield {

namespace {

/// 一次呼叫的識別鍵，用來把「同一處原始碼被走訪多次」收斂成一筆。
/// 各欄位的取捨見 tryCollect 尾端的註解。
using AccessKey = std::tuple<slang::SourceLocation, ConfigDbOp, const slang::ast::Type*,
                             std::optional<std::string>, std::optional<std::string>>;

/// D4（2026-09-17 接手規格，使用者核可）：取用 `GenericClassDefSymbol::uninstantiatedSpecMap`。
///
/// 這個成員是 private 且沒有 accessor
/// （third_party/slang/include/slang/ast/symbols/ClassSymbols.h:304）。這裡用
/// 「對私有成員取位址、當模板參數傳給一個 friend 函式」這個 C++ 語言角落技巧繞過
/// 存取控制 —— 不 fork slang、不改 submodule（third_party/ 唯讀）。
///
/// ⚠ **這是繞道，不是正式介面。** slang 若改了這個成員的名字或型別，`&GenericClassDefSymbol::
/// uninstantiatedSpecMap` 那一行會直接編譯失敗 —— 是編譯錯誤，不會靜默失效。
/// 上游若哪天替這個 map 加了公開的查詢介面，這整段要換成呼叫那個介面。
/// 寫法沿用 2026-09-17 開工前量測用的探針（未進過 commit，日誌
/// docs/log/2026-09-17.md「探針怎麼寫」一節記錄了原始寫法）。
const auto& uninstantiatedSpecializations(const GenericClassDefSymbol& generic);

template<auto Member>
struct UninstantiatedSpecMapAccessor {
    friend const auto& uninstantiatedSpecializations(const GenericClassDefSymbol& generic) {
        return generic.*Member;
    }
};

template struct UninstantiatedSpecMapAccessor<&GenericClassDefSymbol::uninstantiatedSpecMap>;

/// 常數折疊一個字串引數。快路徑：StringLiteral 直接取值。
/// 慢路徑：eval()。折疊失敗回傳 nullopt，絕不猜測。
std::optional<std::string> foldStringArg(const Expression& expr, const Symbol& contextSymbol) {
    if (expr.kind == ExpressionKind::StringLiteral) {
        return std::string(expr.as<StringLiteral>().getValue());
    }

    EvalContext evalCtx(contextSymbol);
    slang::ConstantValue value = expr.eval(evalCtx);
    if (value.bad() || !value.isString())
        return std::nullopt;
    return value.str();
}

/// 從一個 scope 開始，沿 parent scope chain 往上走，途中只要碰到一個
/// `genericClass != nullptr` 的 ClassType 就回傳 true。
///
/// 為什麼要走整條鏈而不是只看直接 parent（2026-09-17 缺口 A 的修法）：
/// function body 內宣告的 localparam，其直接 parent 是 function/block 的
/// scope，不是 ClassType —— 只看直接 parent 會放行
/// `class dead_lp #(int ID); function void f(); localparam string NAME =
/// $sformatf("agent_%0d_*", ID); ...` 這種形狀，NAME 被當成一般常數折疊。
/// 沿鏈往上走才能穿過 function/block 這一層，找到外層的 ClassType。
///
/// 終止條件：`Scope::asSymbol()`（Symbol.h，每個 Scope 必然掛在某個 Symbol
/// 底下）的 `getParentScope()` 往上走終會回到 nullptr。鏈的終點是
/// `RootSymbol`，不是 compilation unit —— compilation unit 本身有 parent
/// scope（Compilation.cpp:201、:1487 的 `root->addMember(*unit)`）。parent
/// 關係不可能成環：`Scope::insertMember`（Scope.cpp:606）斷言被插入的成員
/// 還沒有 parent scope，所以 parent 關係圖是森林。鏈長度有限，while 迴圈
/// 天然終止，不需要額外的輪數上限。
///
/// 已知粗糙處（決策 31）：巢狀在泛型 class 裡的**非泛型** class，其成員也會
/// 走到外層特化而回傳 true —— 即使那個成員是與類別參數無關的字面字串（G6）。
/// 範圍比下面兩條已知粗糙處更寬。不改成「碰到第一個 ClassType 就停」，
/// 因為 SV 的巢狀 class 看得到外層參數，那會讓 R7 的誤報回來。
bool scopeChainHasGenericClassSpecialization(const Scope* scope) {
    while (scope) {
        const Symbol& owner = scope->asSymbol();
        if (owner.kind == SymbolKind::ClassType && owner.as<ClassType>().genericClass != nullptr)
            return true;
        scope = owner.getParentScope();
    }
    return false;
}

/// 這個 symbol 是不是「泛型 class 特化的參數」（含 localparam）——判準是決策 25、27
/// 訂下的：`kind == SymbolKind::Parameter`（涵蓋 ParameterSymbols.h:47 的
/// ParameterSymbol，localparam 與一般 parameter 共用同一個 SymbolKind），且沿
/// parent scope chain 往上走，途中有一層是 ClassType 並且 `genericClass != nullptr`
/// （ClassSymbols.h 的 ClassType::genericClass，只有從 GenericClassDefSymbol
/// 具現出來的特化才會設）。
bool isGenericClassSpecializationParameter(const Symbol& symbol) {
    if (symbol.kind != SymbolKind::Parameter)
        return false;

    return scopeChainHasGenericClassSpecialization(symbol.getParentScope());
}

/// 走一棵運算式樹，找「有沒有引用到泛型 class 特化的參數」。
///
/// 只需要處理 NamedValueExpression 與 HierarchicalValueExpression 兩種
/// ExpressionKind：兩者是同一個共同基底 ValueExpressionBase 的僅有兩個子類
/// （third_party/slang/include/slang/ast/expressions/MiscExpressions.h:21-85），
/// 都帶一個 `symbol` 欄位可以直接問。
///
/// **已查證 scoped 引用（`other_c#(5)::X`）不會產生第三種 kind**：名稱解析在
/// 綁定期就完成，`fromSymbol`（MiscExpressions.h:34-36）是 `Class::X` 與裸寫
/// `X` 共用的建構入口，兩者都綁成 NamedValueExpression，差別只在 symbol
/// 指到哪個定義；hierarchical 引用（物件成員存取 `obj.field`、或跨 module
/// 的階層路徑）才會走 HierarchicalValueExpression，兩種都在這裡涵蓋了。
///
/// 已知粗糙處（規格已記，這裡重申）：forced class 內若引用**另一個真實特化**
/// 的參數（例如 `other_c#(5)::X`，other_c 確實被具現過），symbol 一樣落在
/// 某個 `genericClass != nullptr` 的 ClassType 底下，一樣會被當成「不知道」
/// 而不折疊 —— 即使那個具體值其實是可信的。方向是漏報，不是誤報，可接受
/// （里程碑規格「已知粗糙處」一節）。
struct GenericClassParamFinder :
    public ASTVisitor<GenericClassParamFinder, VisitFlags::AllGood> {
    bool found = false;

    void handle(const NamedValueExpression& expr) {
        if (isGenericClassSpecializationParameter(expr.symbol))
            found = true;
        visitDefault(expr);
    }

    void handle(const HierarchicalValueExpression& expr) {
        if (isGenericClassSpecializationParameter(expr.symbol))
            found = true;
        visitDefault(expr);
    }

    /// 缺口 B（2026-09-17 主對話實測）：`args[2]` 若是 `build_name()` 這種
    /// `CallExpression`，它的子節點是**引數列**，不含被呼叫函式的 body ——
    /// 零引數呼叫因此走訪不到函式內部引用的類別參數，即使 slang 的 eval()
    /// 確實會對使用者自訂函式求值、真的折出字串。
    ///
    /// 修法：不下潛函式 body（那需要另一套走訪機制，成本高很多），改成粗判
    /// 被呼叫的 subroutine symbol 本身是否「掛在」某個泛型 class 特化底下
    /// （沿它的 parent scope chain 往上走，與上面兩個 handler 同一個判準）。
    /// `CallExpression::subroutine` 是
    /// `std::variant<const SubroutineSymbol*, SystemCallInfo>`
    /// （third_party/slang/include/slang/ast/expressions/CallExpression.h:55）——
    /// 系統呼叫（`$sformatf` 等）沒有 SubroutineSymbol、也沒有 parent scope
    /// 概念，不做 chain walk；它的引數本來就由 visitDefault 正常走訪到（R4 已覆蓋）。
    /// `isSystemCall()` 那道判斷只是為了可讀性：系統呼叫的 variant 取不出
    /// SubroutineSymbol*，後面的 null 檢查本來就會擋下（實測拿掉它全綠）。
    ///
    /// 已知粗糙處（與 isGenericClassSpecializationParameter 註解同方向）：
    /// forced class 內呼叫「同一個泛型 class 的任何方法」都會被當成不知道，
    /// 即使那個方法其實沒有引用到任何類別參數。方向是漏報，不是誤報，可接受。
    void handle(const CallExpression& call) {
        if (!call.isSystemCall()) {
            auto* subroutine = std::get_if<const SubroutineSymbol*>(&call.subroutine);
            if (subroutine && *subroutine &&
                scopeChainHasGenericClassSpecialization((*subroutine)->getParentScope())) {
                found = true;
            }
        }
        visitDefault(call);
    }
};

bool referencesGenericClassSpecializationParameter(const Expression& expr) {
    GenericClassParamFinder finder;
    expr.visit(finder);
    return finder.found;
}

/// 這個 generic class 是不是 slang 內建 `std` package 的成員。
///
/// 為什麼要特判見收斂迴圈裡的註解：std::weak_reference#(T) 的 specialize
/// callback 在語言版本低於 1800-2023 時必報 WrongLanguageVersion
/// （StdPackage.cpp:155），而那條診斷的位置是 SourceLocation::NoLocation ——
/// 使用者會看到一條沒有檔名、沒有行號的錯誤。
///
/// 用「parent scope 是名為 std 的 package」判定而不是比對 symbol 位址：
/// Compilation 沒有公開「內建 std package」的取得介面，而使用者自己寫一個
/// 叫 std 的 package 是 LRM 保留字範圍內的事（1800-2023 §26.1），實務上
/// 不會發生；就算發生，後果也只是那個 package 裡的 generic class 收不到，
/// 方向是漏報。
///
/// ⚠ **只看直接的 parent scope，不往上走。** 這對「今天的 slang」是夠的 ——
/// std 裡只有兩個 generic class（mailbox 與 weak_reference），兩個都直接掛在
/// package 底下（StdPackage.cpp 的 createMailbox / createWeakReference）。
/// 上游若哪天把 generic class 藏進 std 裡的另一層 scope，這裡就漏得掉，
/// 那條 WrongLanguageVersion 會再回來。已查證，非推論。
bool isBuiltinStdPackageMember(const GenericClassDefSymbol& generic) {
    const Scope* scope = generic.getParentScope();
    if (!scope)
        return false;
    const Symbol& owner = scope->asSymbol();
    return owner.kind == SymbolKind::Package && owner.name == "std";
}

/// 這個 generic class 的宣告是不是使用者來源（決策 27）。
///
/// 機制與呼叫點那一側（tryCollect 裡的 access.origin）刻意相同：先過
/// `getFullyOriginalLoc` 解掉巨集展開，再用 `SourceManager::getLibraryFor`
/// 問「這段文字是誰寫的」。`getLibraryFor(...) == nullptr` 視為使用者來源。
///
/// **但 fallback 方向刻意相反，不要讀成「完全對稱」**：呼叫點拿不到 buffer 時
/// 預設是 User（不收就是整筆消失，代價太大），這裡拿不到時預設是 Library
/// —— 走預設特化是相對危險的一步（會真的綁定 body），拿不到來源資訊時不冒
/// 這個險。
///
/// ⚠ **那個 fallback 目前不可達，沒有任何測試打得到它**（2026-09-13 第一輪
/// 冷讀查證）：slang 主線上 location 無效的 generic class 只有 std 的
/// `mailbox` 與 `weak_reference`，而它們在呼叫這裡之前就被
/// isBuiltinStdPackageMember 短路擋掉了；其餘建構點的 location 一律來自
/// 真實語法。刪掉那個 early-return，ctest 會全綠。留著是因為方向正確，
/// 但**不要把它當成有防線的東西**。
bool isUserSourceGenericClass(const GenericClassDefSymbol& generic,
                              slang::ast::Compilation& compilation) {
    auto* sourceManager = compilation.getSourceManager();
    if (!sourceManager)
        return false;

    slang::SourceLocation loc = sourceManager->getFullyOriginalLoc(generic.location);
    if (!loc.buffer().valid())
        return false;

    return sourceManager->getLibraryFor(loc.buffer()) == nullptr;
}

/// D3（2026-09-17 接手規格）：辨識 uninstantiatedSpecMap 裡「我們自己造的那個」，
/// 不靠本次呼叫的記憶（`forcedSpecs` 是呼叫端局部狀態，MCP 重用 CompiledUnit
/// 連續呼叫兩次時第二次的 forcedSpecs 是空的），改成重新問 slang。
///
/// 只對使用者來源的 generic class 有意義——函式庫來源永遠強迫走
/// `getInvalidSpecialization()`（`forceInvalidParams = true`），而
/// `third_party/slang/source/ast/symbols/ClassSymbols.cpp:1112` 的
/// `if (!forceInvalidParams)` 把整段 map 插入邏輯（含 uninstantiatedSpecMap）都
/// 跳過了——已查證，非推論。函式庫來源的 uninstantiatedSpecMap 條目因此**全部**
/// 不是我們造的，呼叫端不必問這個函式，直接把 ownPtr 當 nullptr 處理即可。
///
/// 做法沿用決策 27a 的路徑：拿 `getInvalidSpecialization()` 當 scope 傳給
/// `getDefaultSpecialization()`。key（由型別參數的 canonical type 與值參數的
/// ConstantValue 決定，不含 scope 本身）相同時 slang 回傳既有的那一個
/// （ClassSymbols.cpp:1118-1120），所以兩次呼叫（甚至跨越不同次收集）拿到同一個
/// 指標，冪等因此成立。
///
/// 型別參數沒有預設值時（見「型別參數沒有預設值時，退回 invalid 特化」測試那個
/// 分支），`getDefaultSpecialization()` 回傳 nullptr——這裡原樣回傳 nullptr，
/// 與「這個 generic class 被強迫時也是退回 invalid、從不進 uninstantiatedSpecMap」
/// 一致，呼叫端不需要另外特判。
///
/// ⚠ **副作用**：key 不存在時，`getDefaultSpecialization()` 會**新建**一個條目
/// 插進 uninstantiatedSpecMap（與我們自己在階段 2 強迫時效果相同，就是同一條
/// 路徑）。呼叫端因此必須：
///   1. 只在真的需要辨識時才呼叫——使用者來源，且 uninstantiatedSpecMap 非空
///     （見 snapshotUninstantiatedLeaks，那裡先檢查 `empty()` 才呼叫這裡）。
///   2. 在快照 uninstantiatedSpecMap（走訪它、或只是為了小照它現有內容）**之前**
///     呼叫——map 是 open addressing，插入會讓既有 iterator 失效，理由與既有
///     `specMap` 那段快照的理由相同。
const Type* identifyOwnUninstantiatedSpec(const GenericClassDefSymbol& generic) {
    const Type& invalid = generic.getInvalidSpecialization();
    if (!invalid.isClass())
        return nullptr;
    return generic.getDefaultSpecialization(invalid.as<slang::ast::ClassType>());
}

/// 把型別參數所指型別的宣告位置（buffer id、offset）接到 key 後面，遞迴進巢狀
/// 特化的型別參數（深度上限 4）。排序用，見 sortSpecializationsStably。
void appendLocationKey(const Type* type, std::vector<uint64_t>& key, int depth) {
    if (!type || depth > 4)
        return;
    const Type& canon = type->getCanonicalType();
    key.push_back(canon.location.buffer().getId());
    key.push_back(canon.location.offset());
    if (!canon.isClass())
        return;
    for (const Symbol* param : canon.as<ClassType>().genericParameters) {
        if (param && param->kind == SymbolKind::TypeParameter)
            appendLocationKey(&param->as<TypeParameterSymbol>().targetType.getType(), key,
                              depth + 1);
    }
}

/// 型別的結構名稱：帶 genericParameters 的 class 展開成 `名稱#(參數,…)`，
/// 型別參數遞迴到它所指的型別，值參數印常數值；其餘印 canonical 的 toString()。
/// 深度超過 8 就退回 toString()。
std::string structuralName(const Type* type, int depth) {
    if (!type)
        return {};
    const Type& canon = type->getCanonicalType();
    if (depth > 8 || !canon.isClass())
        return canon.toString();
    const auto& cls = canon.as<ClassType>();
    if (cls.genericParameters.empty())
        return canon.toString();
    std::string out(cls.name);
    out += "#(";
    bool first = true;
    for (const Symbol* param : cls.genericParameters) {
        if (!param)
            continue;
        if (!first)
            out += ",";
        first = false;
        if (param->kind == SymbolKind::TypeParameter)
            out += structuralName(&param->as<TypeParameterSymbol>().targetType.getType(),
                                  depth + 1);
        else if (param->kind == SymbolKind::Parameter)
            out += param->as<ParameterSymbol>().getValue().toString();
    }
    out += ")";
    return out;
}

/// 把一串特化排成與記憶體位址無關的固定順序。
///
/// 為什麼需要：slang 的 specMap／uninstantiatedSpecMap 是 flat_hash_map，鍵的雜湊
/// 對 class 型別參數用的是**指標位址**（third_party/slang/source/ast/types/
/// Type.cpp:1080-1083、:1101-1102），所以走訪順序隨記憶體配置改變。
///
/// 主鍵：resolvedTypeName。次鍵：結構名稱（structuralName）。末鍵：型別參數所指
/// 型別的宣告位置（buffer id、offset，遞迴進巢狀特化）。
///
/// 為什麼主鍵會平手：特化的引數若是中間一層泛型 class 的型別參數別名（例如
/// `mid #(type T) extends base#(T)`），TypePrinter 印的是別名的名字
/// （`base#(p::mid::T)`），不印它解出來的型別，所以 `mid#(cfg#(1))` 與
/// `mid#(cfg#(2))` 底下的 `base` 特化名稱完全相同。結構名稱補的就是這一段：
/// 取型別的 canonical，帶 genericParameters 的 class 展開成 `名稱#(參數,…)`，
/// 型別參數遞迴、值參數印常數值，所以 `cfg#(1)` 與 `cfg#(2)` 分得開。
/// 測試：「特化引數經中間 class 轉傳（別名）：同一行的 access 順序依結構名稱排序」、
/// 「特化引數經中間 class 轉傳（別名）：同一份原始碼編譯兩次，序列相同」、
/// 「uninstantiatedSpecMap 走訪：特化引數經中間 class 轉傳（別名）時順序固定」。
/// 遞迴進巢狀特化的那一段另有兩條：
/// 「結構名稱遞迴進 wrapper 內的別名：同一行的 access 順序依結構名稱排序」、
/// 「uninstantiatedSpecMap 走訪：結構名稱遞迴進 wrapper 內的別名時順序固定」。
///
/// 宣告位置留作末鍵：TypePrinter 對 ClassType 不印 package 前綴，
/// `Box#(pkg_a::widget)` 與 `Box#(pkg_b::widget)` 名稱與結構名稱都相同，
/// 要靠宣告位置分開。
/// 測試：「不同 package 的同名 class：同一行的 access 順序依宣告位置排序」、
/// 「uninstantiatedSpecMap 走訪：不同 package 的同名 class 順序依宣告位置」。
///
/// 三層仍會平手的形狀（平手時 stable_sort 保留的「輸入順序」本身就是 hash
/// 走訪順序，所以 stable_sort 不是防線，順序退回 hash 順序、不保證固定）。
/// 除了最後一條直接出自程式，其餘都是讀碼推論，沒有測試也沒有實測：
///   - 型別參數是陣列／queue／關聯陣列／unpacked struct，元素又是經別名轉傳的
///     特化（例 `mid #(type T) extends base#(T[$])`）。structuralName 對非 class
///     直接 toString()，appendLocationKey 也不遞迴進元素型別。
///   - 值參數的有效位元超過 128 而且只差低位：SVInt 的 toString() 會縮寫，
///     砍掉低位的十進位數字。
///   - 不同 library 的同名 interface（virtual interface 參數）。未驗證：
///     VirtualInterfaceType 的 location 是寫出 interface 名稱的那個 token，
///     要同一個 token 在不同特化下解析到不同 library 才會平手。
///   - 巢狀在泛型 class 裡的型別當引數（例 `Box#(mid#(1)::inner)` 對
///     `Box#(mid#(2)::inner)`）。推測，未實測：inner 沒有 genericParameters，
///     結構名稱與宣告位置都相同。
///   - 巢狀深度超過上限：structuralName 是 8，appendLocationKey 是 4，兩者不一致。
/// **絕對不用指標值當任何一層的鍵。**
void sortSpecializationsStably(std::vector<const Type*>& specs) {
    struct Item {
        std::string name;
        std::string structural;
        std::vector<uint64_t> loc;
        const Type* type;
    };
    std::vector<Item> items;
    items.reserve(specs.size());
    for (const Type* t : specs) {
        Item it{resolvedTypeName(t), structuralName(t, 0), {}, t};
        if (t && t->isClass()) {
            for (const Symbol* param : t->as<ClassType>().genericParameters) {
                if (param && param->kind == SymbolKind::TypeParameter)
                    appendLocationKey(&param->as<TypeParameterSymbol>().targetType.getType(),
                                      it.loc, 0);
            }
        }
        items.push_back(std::move(it));
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.name != b.name)
            return a.name < b.name;
        if (a.structural != b.structural)
            return a.structural < b.structural;
        return a.loc < b.loc;
    });
    for (size_t i = 0; i < items.size(); ++i)
        specs[i] = items[i].type;
}

/// 一個 generic class 目前在 uninstantiatedSpecMap 裡的快照：我們自己造的那個
/// （使用者來源才可能非 null，見 identifyOwnUninstantiatedSpec），以及所有
/// 「不是我們造的」條目——這些就是真正漏掉的特化。
struct UninstantiatedLeaks {
    const Type* ownPtr = nullptr;
    std::vector<const Type*> notOwn;
};

/// 呼叫 identifyOwnUninstantiatedSpec 的唯一入口：先問 uninstantiatedSpecMap
/// 是不是空的，空的話直接跳過（沒有東西可辨識，也不必冒那個副作用的險）。
/// 呼叫端必須在這個函式回傳之後才走訪／快照 map 的內容——本函式本身若呼叫了
/// identifyOwnUninstantiatedSpec，那個副作用已經在回傳前發生。
UninstantiatedLeaks snapshotUninstantiatedLeaks(const GenericClassDefSymbol& generic,
                                                slang::ast::Compilation& compilation) {
    UninstantiatedLeaks result;

    const auto& uninstMap = uninstantiatedSpecializations(generic);
    if (uninstMap.empty())
        return result;

    if (isUserSourceGenericClass(generic, compilation))
        result.ownPtr = identifyOwnUninstantiatedSpec(generic);

    for (auto& entry : uninstMap) {
        if (entry.second != result.ownPtr)
            result.notOwn.push_back(entry.second);
    }
    // uninstantiatedSpecMap 的走訪順序隨指標位址改變（理由見
    // sortSpecializationsStably），排成固定順序。回歸測試：
    // 「uninstantiatedSpecMap 走訪：特化多於八個時，順序與位址無關」。
    sortSpecializationsStably(result.notOwn);
    return result;
}

/// 檢查一個 CallExpression 是否為 uvm_config_db#(T)::set/get，若是則收集之。
/// enclosingSymbol 是**呼叫端**所在的 symbol —— EvalContext 會用它的 parent scope
/// 當求值環境（third_party/slang/include/slang/ast/EvalContext.h:57），用被呼叫端
/// 會把求值環境設成 uvm_config_db 內部，與運算式實際所在的 scope 無關。
///
/// 可為 null：走訪路徑上不一定有可用的呼叫端 symbol。**null 時退回用被呼叫端當
/// 求值環境，而不是丟棄這筆呼叫** —— 丟棄會讓整筆呼叫從分析中消失，嚴重得多。
///
/// ⚠ 誠實註記（2026-09-08 實測）：把 evalScope 改成永遠用 `sub`，現有測試**無一
/// 失敗**。原因是 Expression::eval() 作用在已綁定的運算式上，名稱解析在綁定期就
/// 完成，求值環境用不到。因此「傳正確的呼叫端 symbol」目前**沒有可觀測效果**，
/// 也沒有任何測試守著它 —— 保留它是因為傳被呼叫端在語意上就是錯的 API 用法，
/// 但要知道：刪掉它不會有任何測試告警。

void tryCollect(const CallExpression& call, const Symbol* enclosingSymbol,
                slang::ast::Compilation& compilation, std::set<AccessKey>& seen,
                std::vector<ConfigDbAccess>& results, bool fromForcedSpecialization,
                bool fromDefaultParameters, bool isDiscardedDirectChild,
                bool discardStatementSyntaxAvailable) {
    if (call.isSystemCall())
        return;

    auto* subroutine = std::get_if<const SubroutineSymbol*>(&call.subroutine);
    if (!subroutine || !*subroutine)
        return;

    const SubroutineSymbol& sub = **subroutine;

    std::string_view name = sub.name;
    ConfigDbOp op;
    if (name == "set")
        op = ConfigDbOp::Set;
    else if (name == "get")
        op = ConfigDbOp::Get;
    else
        return;

    const Scope* parentScope = sub.getParentScope();
    if (!parentScope)
        return;

    const Symbol& parentSym = parentScope->asSymbol();
    if (parentSym.kind != SymbolKind::ClassType)
        return;

    const ClassType& classType = parentSym.as<ClassType>();
    if (!classType.genericClass || classType.genericClass->name != "uvm_config_db")
        return;

    const Type* valueType = nullptr;
    for (const Symbol* param : classType.genericParameters) {
        if (param && param->kind == SymbolKind::TypeParameter) {
            valueType = &param->as<TypeParameterSymbol>().targetType.getType();
            break;
        }
    }
    if (!valueType)
        return;

    // T 解析不出來就整筆不收。
    //
    // 2026-09-12 之前這道守衛不需要存在：T 解析不出來時整個呼叫運算式是 bad
    // node，`VisitFlags::AllGood` 在走訪階段就跳過了。收集器改成下潛 bad 節點
    // 之後（見 CollectorVisitor 的 InvalidStatement / InvalidExpression handler）
    // 那個前提沒了，這些呼叫會一路走到這裡。
    //
    // 為什麼擋在收集層而不是讓 isUnresolvedType（TypeNames.cpp）去擋（它本來就會擋）：
    //
    // 1. **ConfigDbAccess::valueType 的可信度是寫進註解的不變量**，MCP 出口
    //    （darkfield.config_db_map）沒有 CFGDB-001 那道分析層守衛，收進來就會
    //    直接吐給 agent 一個 `<error>` 型別。
    // 2. **強迫特化會讓同一行被收兩次**：實測一個有真實特化 `inner_c#(int)` 的
    //    fixture，收到兩筆同位置的 access —— 一筆來自真實特化（T 是 int），
    //    一筆來自我們強迫的 invalid 特化（T 是 error）。擋掉 error 那筆，
    //    重複就消失了。
    //
    // 擋的只有**最外層** isError()。巢狀的未解析參數（`outer#(inner#(<unset>))`
    // 那種，最外層自己解析得好好的）會收進模型，`config_db_map` 也會印出來。
    // isUnresolvedType（TypeNames.cpp）會遞迴接住，但只有 CFGDB-001、補全的型別引數、
    // MCP `config_db_map` 的 typeResolved（只標記，不過濾列；決策 83）用它；004、005 不看型別。守衛刻意不改成遞迴，量測與理由見 ConfigDbAccess.h 的
    // fromForcedSpecialization 與 log 2026-11-17 第 4 節。
    if (valueType->isError())
        return;

    ConfigDbAccess access;
    access.op = op;
    access.valueType = valueType;
    access.fromForcedSpecialization = fromForcedSpecialization;
    access.fromDefaultParameters = fromDefaultParameters;

    // CFGDB-003 的標記（規格 S2）：set 回傳 void，「有沒有被丟棄」對它沒有意義。
    // 拿不到 statement 上下文（syntax 是 null）時標成 Unknown，不是 Discarded ——
    // 兩者混同會讓一條「不知道」的呼叫被當成「確定丟棄」報出去。
    if (sub.getReturnType().isVoid())
        access.returnValueUse = ReturnValueUse::NotApplicable;
    else if (isDiscardedDirectChild)
        access.returnValueUse = discardStatementSyntaxAvailable ? ReturnValueUse::Discarded
                                                                 : ReturnValueUse::Unknown;
    else
        access.returnValueUse = ReturnValueUse::Used;

    const Symbol& evalScope = enclosingSymbol ? *enclosingSymbol : sub;

    // forced 特化裡，inst/field 引數若引用了「泛型 class 特化的參數」就不折疊，
    // 維持 nullopt（決策 25 的方向：不知道就不判斷）。理由見
    // docs/log/2026-09-15.md「里程碑二」：forced 路徑下這類引用折出來的是
    // 我們（或使用者宣告的預設值）湊出來的字串，不是使用者真的寫在原始碼裡
    // 的常數，拿去跟 wildcard 比對會誤報。非 forced 的 access 不受影響——
    // 字面字串與 package 層常數不滿足 isGenericClassSpecializationParameter，
    // 照常折疊（G1–G4 的護欄）。
    auto args = call.arguments();
    if (args.size() > 1 && args[1] &&
        !(fromForcedSpecialization && referencesGenericClassSpecializationParameter(*args[1])))
        access.instName = foldStringArg(*args[1], evalScope);
    if (args.size() > 2 && args[2] &&
        !(fromForcedSpecialization && referencesGenericClassSpecializationParameter(*args[2])))
        access.fieldName = foldStringArg(*args[2], evalScope);

    slang::SourceLocation loc = call.sourceRange.start();
    if (auto* sourceManager = compilation.getSourceManager()) {
        loc = sourceManager->getFullyOriginalLoc(loc);
        // 用解完 macro 的位置去判定歸屬：我們要問的是「這段文字是誰寫的」。
        if (loc.buffer().valid() && sourceManager->getLibraryFor(loc.buffer()) != nullptr)
            access.origin = SourceOrigin::Library;
    }
    access.location = loc;

    // 同一處原始碼只收一筆。同一個 module 實例化 N 次時，走訪會抵達 N 份
    // body，同一行呼叫因此被看到 N 次 —— 但那是**同一個事實**，重複收會讓
    // CFGDB-001 把同一行拿去跟自己比，並在報告裡重複列出同一個位置。
    //
    // 鍵刻意包含 T 與兩個折疊後的字串引數，而**不是只用位置**：參數特化不同時
    // （module sub #(parameter type T)）同一行的 T 就不同，那是兩個不同的事實，
    // 合併會漏報型別不匹配。origin 由 location 決定，不必入鍵。
    if (!seen.insert(AccessKey{access.location, access.op, access.valueType, access.fieldName,
                               access.instName})
             .second)
        return;

    results.push_back(std::move(access));
}

struct CollectorVisitor : public ASTVisitor<CollectorVisitor,
                                            VisitFlags::AllGood | VisitFlags::Bad> {
    slang::ast::Compilation& compilation;
    std::vector<ConfigDbAccess>& results;

    CollectorVisitor(slang::ast::Compilation& compilation_, std::vector<ConfigDbAccess>& results_) :
        compilation(compilation_), results(results_) {}

    /// 目前正在走訪哪個 subroutine —— 呼叫點的求值環境要用它，不是被呼叫端。
    const Symbol* enclosingSymbol = nullptr;

    void handle(const SubroutineSymbol& subroutine) {
        const Symbol* previous = enclosingSymbol;
        enclosingSymbol = &subroutine;
        visitDefault(subroutine);
        enclosingSymbol = previous;
    }

    /// 變數（含 class property、package 層級變數）的**初始化運算式**是被
    /// ASTVisitor 直接走訪的，不經過 SubroutineSymbol
    /// （third_party/slang/include/slang/ast/ASTVisitor.h:122-134）。
    ///
    /// ⚠ 與上面同一個誠實註記：單獨移除這個 handler，現有測試無一失敗
    /// （退回機制會接住，且求值環境本來就不影響已綁定運算式的折疊結果）。
    /// 保留是為語意正確，但沒有測試守著。
    void handle(const VariableSymbol& variable) {
        const Symbol* previous = enclosingSymbol;
        enclosingSymbol = &variable;
        visitDefault(variable);
        enclosingSymbol = previous;
    }

    /// 已收過的呼叫。走訪會多次抵達同一處原始碼（同一 module 的多個實例），
    /// 由這個集合收斂。
    std::set<AccessKey> seen;

    /// 目前是否正走在「我們強迫產生的 invalid 特化」的 body 裡。
    /// 用旗標而非另開一個 visitor，是因為 tryCollect 需要在同一套 enclosingSymbol /
    /// seen 追蹤機制下運作，另開 visitor 會把兩套去重集合、兩份 enclosingSymbol
    /// 堆疊拆開，反而製造出「同一呼叫在兩邊各收一次」的新問題。
    bool inForcedSpecialization = false;

    /// 目前是否正走在**預設特化**（決策 27 的使用者來源路徑）的 body 裡。
    /// 一定與 inForcedSpecialization 同時為 true（決策 28：預設特化是強迫特化
    /// 的一個子集），但語意不同，見 ConfigDbAccess.h 的 fromDefaultParameters。
    bool inDefaultSpecialization = false;

    /// 壞掉的節點：下潛到它包住的那個真實節點。
    ///
    /// slang 的 BlockStatement::fromSyntax 有 `anyBad |= stmt.bad()`
    /// （third_party/slang/source/ast/Statement.cpp:732-754），一個 begin...end
    /// 裡只要有**一條** statement 壞掉，整塊就變成 bad，而 ASTVisitor 的
    /// `if (t.bad()) return;`（ASTVisitor.h:109-111）會把整塊連同裡面所有**好的**
    /// 呼叫一起丟掉。對比 Statement.cpp:360-383 的 bindItems（function body 最外
    /// 層那一圈）—— 它不傳播 badness，所以同樣一條壞 statement 放在頂層就沒事。
    ///
    /// 這在真實程式碼裡是系統性的 recall 缺口：依賴不完整時（LSP 單檔場景必然
    /// 如此），一個 unknown interface 就吃掉整個 if/foreach 區塊。
    ///
    /// 資訊其實沒有丟 —— InvalidStatement 與 InvalidExpression 都保留了 child
    /// （Statement.h、Expression.h 的 `const Statement*/Expression* child`），
    /// 只是 ASTVisitor 走不進去：這兩個類別都沒有 visitStmts / visitExprs，
    /// visitDefault 對它們是 no-op。所以**光加 VisitFlags::Bad 不夠**，還要這兩個
    /// handler 明確往下走。
    ///
    /// 安全性：這裡只改**走訪**，不改 elaboration，一個 slang 診斷都不會多。
    /// 收進來的呼叫若引數折疊不出來，fieldName / instName 會是 nullopt，
    /// checkConfigDbTypeMismatch 入口本來就整筆略過（`!access.fieldName` 那一關）。
    void handle(const InvalidStatement& statement) {
        if (statement.child)
            statement.child->visit(*this);
    }

    void handle(const InvalidExpression& expression) {
        if (expression.child)
            expression.child->visit(*this);
    }

    /// CFGDB-003（規格 S2）：目前是否走在某個 ExpressionStatement 的直接子運算式
    /// 位置上，以及那個 statement 拿不拿得到 syntax。
    ///
    /// **只認直接子運算式，不認後代。** `void'(f(g()))` 裡的 `g()` 回傳值是被 `f`
    /// 用掉的，不算丟棄——這個指標只在 handle(ExpressionStatement&) 剛進入時設定
    /// 一次，之後 visitDefault 往下走訪到的任何後代運算式的位址都不會等於它。
    const Expression* discardCandidateExpr = nullptr;
    bool discardStatementSyntaxAvailable = false;

    void handle(const ExpressionStatement& statement) {
        const Expression* previousExpr = discardCandidateExpr;
        bool previousSyntaxAvailable = discardStatementSyntaxAvailable;
        // 先解開 InvalidExpression wrapper 再記位址（決策 35）：slang 的
        // `CallExpression::fromArgs` 在引數綁定失敗時（例如引數個數錯誤）用
        // `badExpr` 把整個 CallExpression 包進新配置的 InvalidExpression
        // （third_party/slang/source/ast/expressions/CallExpression.cpp:318-319，
        //   `fromArgs` 自 :306 起；slang pin e8734864ae），
        // 而 handle(const CallExpression&) 比對的是內層真正的 CallExpression
        // 位址，不解開的話兩者永遠對不上，`isDiscardedDirectChild` 會誤判成
        // false，導致該筆呼叫被標成 Used（漏報）。
        //
        // ⚠ 誠實註記（2026-09-20 mutation 實測）：這個 while 寫成遞迴解多層，
        // 但**沒有任何測試觀察得到多層巢狀** —— 改成 if（只解一層）跑完整
        // 閘門 0 條變紅。冷讀也在 CallExpression.cpp 的 21 個 badExpr 呼叫點
        // 裡找不到會產生兩層 wrapper 且落在 ExpressionStatement.expr 直接
        // 位置的 SV 輸入。保留 while 是便宜的保險，但要知道：改壞它不會有
        // 測試告警。
        //
        // `discardStatementSyntaxAvailable` 的判斷保留不動：它問的是「外層
        // ExpressionStatement 拿不拿得到 syntax」，這件事與 wrapper 無關。
        // 引數個數錯誤時 `.syntax` 仍是 null（見下方 InvalidStatement 註記），
        // 所以這種呼叫最終標成 Unknown，不是 Discarded——我們知道它是某種
        // discard 語法的直接子運算式，但不知道原始碼具體長什麼樣子。
        const Expression* candidate = &statement.expr;
        while (candidate->kind == ExpressionKind::Invalid) {
            auto* invalid = &candidate->as<InvalidExpression>();
            if (!invalid->child)
                break;
            candidate = invalid->child;
        }
        discardCandidateExpr = candidate;
        // `void'(...)` 與裸呼叫都會走到這裡（P1 已實測二者的 AST 形狀相同），
        // syntax->kind 是哪一種不影響標記結果，只影響訊息措辭（見 S3）。
        discardStatementSyntaxAvailable = statement.syntax != nullptr;
        visitDefault(statement);
        discardCandidateExpr = previousExpr;
        discardStatementSyntaxAvailable = previousSyntaxAvailable;
    }

    void handle(const CallExpression& call) {
        bool isDiscardedDirectChild = discardCandidateExpr == &call;
        tryCollect(call, enclosingSymbol, compilation, seen, results, inForcedSpecialization,
                   inDefaultSpecialization, isDiscardedDirectChild,
                   discardStatementSyntaxAvailable);
        visitDefault(call);
    }

    /// GenericClassDefSymbol 不是 Scope（ClassSymbols.h:236），body 只存在於
    /// 各個特化裡；slang 的 visitDefault 對它是走 specializations()
    /// （ASTVisitor.h:140-143）。真實程式碼裡只要有人具體用到這個參數化 class
    /// （顯式 #()、繼承、或任何觸發名稱查找的地方），specMap 就非空，這時沿用
    /// slang 既有機制即可，不必也不該再多湊一個預設特化去重複走一遍。
    ///
    /// specMap 空是「這個 generic class 存在，但沒有任何名稱查找碰過它」——
    /// 常見於基底類別本身未被任何具體 class 使用到的情況（2026-09-11 實測，見
    /// tests/ParameterizedClassCollectionTests.cpp 的「未被實例化」那條）。這種
    /// 情況下 body 永遠碰不到，唯一能看見裡面呼叫的辦法是主動要一個特化來看——
    /// 用的是 getInvalidSpecialization()，它的參數全是 error type / bad value，
    /// 於是「這個 T 是我們湊出來的」由型別系統自己表達，下游（CFGDB-001 的
    /// isUnresolvedType）直接認得。理由與量測見收斂迴圈裡的註解。
    /// 遇到的 generic class，**只記錄不處理**。順序見 collectConfigDbAccesses
    /// 末尾的收斂迴圈。
    std::vector<const GenericClassDefSymbol*> genericClasses;
    std::unordered_set<const GenericClassDefSymbol*> seenGenerics;

    void handle(const GenericClassDefSymbol& generic) {
        // **刻意不在這裡走訪。** 特化可能在主走訪的後段才被具現出來：
        // 走訪順序是 compilation unit → package → topInstances，而
        // `module tb; p_real#(cfg_x) v; initial v.f(); endmodule` 這種真實特化
        // 要走到第三圈綁定 statement 時才產生。若在第二圈遇到 p_real 就當場
        // 處理，那時 specMap 還是空的，我們會叫出預設特化、之後 numSpecializations()
        // 已經非 0，再也不會回頭 —— 收到的 T 是預設值而不是使用者真正用的型別。
        //
        // 2026-09-11 探針實測：那個情境下 numSpecializations() 最終是 2
        // （p_real#(int) 與 p_real#(cfg_x) 並存），但當場處理只收得到 int 那筆。
        //
        // 先記錄、主走訪結束後再統一處理，與 slang 自己的 DiagnosticVisitor
        // 同一個形狀（ElabVisitors.h:475-503 先收集 genericClasses，finalize()
        // 才反覆走訪到不動為止）。
        if (seenGenerics.insert(&generic).second)
            genericClasses.push_back(&generic);
    }
};

} // namespace

std::vector<ConfigDbAccess> collectConfigDbAccesses(slang::ast::Compilation& compilation) {
    std::vector<ConfigDbAccess> results;
    CollectorVisitor visitor(compilation, results);

    // **必須在任何走訪之前** finalize。eager 的特化具現（`extends p#(cfg_x)`）
    // 發生在 elaborate 期間，而走訪 GenericClassDefSymbol 時我們會對 specMap 空
    // 的情況主動叫預設特化 —— 兩者順序一顛倒，就會在真實特化還沒被具現出來時
    // 先把預設特化叫出來，之後 numSpecializations() 已經非 0，再也不會回頭。
    //
    // 2026-09-11 實測：`class derived extends p_real#(cfg_x);` 與 p_real 在同一個
    // package 裡，若不先 elaborate，收到的 get 其 T 是**預設值 int** 而不是
    // cfg_x（探針逐筆印出 `op=get T=int fromDefault=1` 確認）。結果因此取決於
    // package 內的宣告順序，那是不可接受的不穩定。
    //
    // getRoot() 自己有 finalized 快取（Compilation.cpp:286-288），下面第三圈
    // 再呼叫一次不重複付費。
    (void)compilation.getRoot();

    // package 宣告在檔案層級時是所屬 compilation unit 的成員，走訪 unit 時
    // 已經連帶走進去了。若這裡再走一次 getPackages()，同一個呼叫會被收兩次。
    std::unordered_set<const Scope*> visitedUnits;

    for (auto* unit : compilation.getCompilationUnits()) {
        if (!unit)
            continue;
        visitedUnits.insert(static_cast<const Scope*>(unit));
        unit->visit(visitor);
    }

    // 仍走一次 getPackages()，是為了涵蓋不隸屬於任何 compilation unit 的
    // package（例如 slang 內建的 std）。已被上面涵蓋的直接跳過。
    for (auto* pkg : compilation.getPackages()) {
        if (!pkg)
            continue;
        if (const Scope* parent = pkg->getParentScope();
            parent && visitedUnits.contains(parent))
            continue;
        pkg->visit(visitor);
    }

    // module / interface / program 的內容**不在** compilation unit 底下 ——
    // unit 裡放的是 DefinitionSymbol，body 要等實例化才具現出來。因此上面兩圈
    // 一筆都收不到 module 內的呼叫，而頂層 module 的 initial 塊裡傳 virtual
    // interface 正是最常見的 config_db 用法（2026-09-09 端到端實測抓到）。
    //
    // 只走 topInstances 而不是把 RootSymbol 當 scope 走：RootSymbol 的成員
    // 同時含 compilationUnits（CompilationUnitSymbols.h:99-100），整個走會與上面
    // 第一圈重複。所有實例都從某個 top 抵達得到，走 top 就夠。
    //
    // ⚠ 這是**效率**考量，不是正確性考量：實測把這裡改成
    // `compilation.getRoot().visit(visitor)`，55 條測試無一失敗 —— 重複的部分被
    // 存取層去重接住了。也就是說沒有任何測試守著這個選擇，改動它只會讓走訪做白工。
    //
    // ⚠ getRoot() 會 finalize 整個 compilation，之後 addSyntaxTree 會丟例外。
    // 呼叫端必須先加完所有 syntax tree 再呼叫本函式。
    //
    // 走訪不跳過重複的 instance body。原本試過用 InstanceSymbol::getCanonicalBody()
    // 去重（InstanceSymbols.h:120-124），**實測無效**：canonical 指標是
    // ElabVisitors.h:584 在 elaboration 期填的，而 getRoot() 之後它仍是 null，
    // 兩個相同的實例各有一份 body。去重因此改在存取層做（見 tryCollect 尾端），
    // 那也讓結果不隨「有沒有先呼叫過 getAllDiagnostics()」而變。
    for (auto* top : compilation.getRoot().topInstances) {
        if (!top)
            continue;
        top->visit(visitor);
    }

    // Generic class 收尾：主走訪全部結束後才做，理由見 handle(GenericClassDefSymbol)。
    //
    // **反覆到收斂**，因為走一個特化的 body 可能連鎖觸發別的特化（那個 body 裡
    // 又用了另一個參數化 class）。同樣的形狀見 slang 的 ElabVisitors.h:475-495。
    // 重複走到的呼叫由存取層去重吸收（見 tryCollect 尾端），所以每一輪重走全部
    // 是安全的，只是多做白工。
    //
    // 保險絲 8 輪：連鎖深度超過 8 層的參數化 class 在真實 UVM 程式碼裡不存在，
    // 而沒有上限的話，互相引用的特化可以無限產生新特化把這裡卡死。與
    // TypeNames.cpp 的 isUnresolvedType 用同一個常數與同一個理由。
    constexpr int MaxRounds = 8;
    size_t previousTotal = 0;
    /// 每個 generic class 的強迫特化（invalid 或 default）只造一次，理由見迴圈內。
    /// 第二個欄位記錄走的是不是預設特化那條路，供 fromDefaultParameters 使用。
    struct ForcedSpec {
        const Type* type = nullptr;
        bool isDefault = false;

        /// D2（接手規格）：這個 generic class **第一次**被強迫走訪時寫進
        /// `results` 的那些筆的鍵。只記第一次——同一個 forcedSpec 之後每輪都會
        /// 被重走（理由見下方迴圈內註解），但重走只會撞上 `seen`、不會再新增
        /// 任何一筆，所以「這次強迫走訪貢獻了什麼」在第一次那輪就已經定案。
        ///
        /// 收斂後若這個 generic class 發現了真實漏掉的特化（見迴圈之後的
        /// 「D2：收斂後獨立一步」），這些鍵連同對應的 results 項目會被丟棄，
        /// 讓路給真正的答案。
        std::vector<AccessKey> ownKeys;
    };
    std::unordered_map<const GenericClassDefSymbol*, ForcedSpec> forcedSpecs;
    for (int round = 0; round < MaxRounds; ++round) {
        size_t total = 0;

        // **階段 1：先走完所有 generic 既有的真實特化。**
        //
        // 一輪之內把「走訪既有特化」與「強迫零特化」分開，是為了讓**跨
        // generic class 的連鎖具現**在任何強迫決策之前先發生。合在一起做
        // 的話，判準 numSpecializations()==0 會取決於 generic class 在原始碼
        // 裡的宣告順序：`outer_env#(OT)` 的欄位 `inner_agent#(OT) a;` 是 lazy
        // 綁定的，輪到 inner_agent 時 outer_env 的 body 若還沒被走訪，真正的
        // inner_agent#(my_cfg) 就還不存在，inner_agent 於是被誤判為「沒有人
        // 用過」而被強迫特化。
        //
        // 2026-09-13 實測（探針逐筆印位址）：合在一起時 inner_agent 在整個
        // 收集過程中只有**一個**特化，而那就是我們湊出來的那個 —— outer_env
        // 的 body 具現 inner_agent#(OT) 時撞上同一個 ClassSpecializationKey
        // （ClassSymbols.cpp:1113-1125），拿回的是我們造的物件。於是一筆
        // **真實的** get 被標成 fromForcedSpecialization 而整筆略過，
        // 靜默漏報。回歸測試見 RealUvmTests.cpp 的防空洞守衛，與
        // ParameterizedClassCollectionTests.cpp「鏈式死掉的參數化 class：走訪
        // uninstantiatedSpecMap 後，內層的真實型別收得到」（R1）那條裡的
        // SECTION「對照組：outer 被真的具現，內層就收得到」。
        for (size_t i = 0; i < visitor.genericClasses.size(); ++i) {
            const GenericClassDefSymbol* generic = visitor.genericClasses[i];

            std::vector<const Type*> snapshot;

            // **先快照再走訪，不要就地迭代 specMap。**
            // specializations() 回傳的是對 specMap 的 lazy view，而 specMap 是
            // boost::unordered_flat_map（util/FlatMap.h:22，open addressing）——
            // 任何插入都可能使既有 iterator 失效，不像 std::unordered_map 有
            // 節點穩定性。
            //
            // 而 spec.visit() 正是 method body **第一次**被綁定的時刻
            // （SubroutineSymbol::getBody() 是 lazy 的），那也正是本功能存在的
            // 理由。若某個 body 裡參照了同一個 generic class 的另一組參數
            // （`class Node #(type T = int); function void f(); Node#(bit) n; ...`
            // ——自我參照的容器在驗證 IP 裡並不罕見），綁定它就會對我們正在
            // 迭代的同一個 specMap 做 emplace（ClassSymbols.cpp:1123）。
            //
            // slang 自己的 recursionDepth 守衛（ClassSymbols.cpp:1023-1026）只防
            // 無窮遞迴、不防單層自我參照，反過來說明上游本就支援這種寫法。
            // 快照成本是一個指標 vector，相對於走訪 body 可以忽略。
            for (const Type& spec : generic->specializations())
                snapshot.push_back(&spec);

            // specializations() 背後的 flat_hash_map 走訪順序隨指標位址改變
            // （Type.cpp:1080-1083、:1101-1102），先排成固定順序再走訪，
            // 輸出才可重現。回歸測試：「特化多於八個時，同一行的 access 順序
            // 依型別名稱排序」與「同一份原始碼編譯兩次，access 序列逐筆相同」。
            sortSpecializationsStably(snapshot);

            for (const Type* spec : snapshot)
                spec->visit(visitor);
        }

        // **階段 1 的延伸（D1/D4，接手規格 2026-09-17）：走訪 uninstantiatedSpecMap
        // 裡「不是我們造的」條目。**
        //
        // 上面那圈只走 specMap；`uninstantiatedSpecMap` 是另一個獨立的 map
        // （third_party/slang/include/slang/ast/symbols/ClassSymbols.h:303-304），
        // 裝的是「在某個已經是 uninstantiated 的 scope 裡產生的特化」
        // （Scope::isUninstantiated() 沿 parent scope chain 往上走，third_party/
        // slang/source/ast/Scope.cpp:150-174）。一個零特化 class 被我們自己強迫
        // 特化之後，它 body 裡再具現出的任何東西（不管是真的寫死的型別、還是
        // 又一層零特化被強迫）都會落進這裡，而不是 specMap——這正是「鏈式死掉的
        // 參數化 class」（tests/ParameterizedClassCollectionTests.cpp 的「鏈式死掉
        // 的參數化 class：走訪 uninstantiatedSpecMap 後，內層的真實型別收得到」
        // 那條，R1）漏掉真實型別的根因。`numSpecializations()` 只數 specMap
        // （ClassSymbols.h:263），所以這些條目對上面兩個階段完全不可見。
        //
        // 同一個條目不特別記錄「已經走過」再跳過——理由與上面 specMap 那圈
        // 相同：重走只會被 `seen`（tryCollect 尾端）擋下，不會產生新的結果，
        // 每輪重走全部是安全的，只是多做白工。
        for (size_t i = 0; i < visitor.genericClasses.size(); ++i) {
            const GenericClassDefSymbol* generic = visitor.genericClasses[i];

            // snapshotUninstantiatedLeaks 內部會在真的需要辨識「我們造的那個」
            // 時才問 slang（D3），而那一問本身可能有插入 map 的副作用——所以
            // 這裡先完整拿到 leaks.notOwn（已經是快照的 vector，不是 map 的
            // view），再開始走訪，不會有走訪期間再對同一個 map 迭代的風險。
            UninstantiatedLeaks leaks = snapshotUninstantiatedLeaks(*generic, compilation);

            for (const Type* spec : leaks.notOwn) {
                visitor.inForcedSpecialization = true;
                visitor.inDefaultSpecialization = true;
                spec->visit(visitor);
                visitor.inForcedSpecialization = false;
                visitor.inDefaultSpecialization = false;
            }
        }

        // **階段 2：到這一步仍然零特化的，才是真的沒有人用過。**
        for (size_t i = 0; i < visitor.genericClasses.size(); ++i) {
            const GenericClassDefSymbol* generic = visitor.genericClasses[i];

            // 到這一步還是空的，才是真的沒有任何人用過它 —— 主動要一個特化，
            // 否則 body 永遠碰不到。要哪一種特化取決於**這個 generic class
            // 是不是使用者來源**（決策 27）：
            //
            // - 使用者來源：getDefaultSpecialization()。T 是宣告時寫的預設值，
            //   是真實型別，body 真的會被綁定 —— foreach 這類需要具體型別才能
            //   建構出來的節點（buildLoopDims 遇到 bad arrayRef 直接放棄，
            //   LoopStatements.cpp:294-317）因此收得到。
            // - 函式庫來源（含 std package）：getInvalidSpecialization()，理由
            //   見下方「舊理由 vs 新現況」。
            //
            // 【舊理由（2026-09-11）已不成立，改寫於此】用
            // getInvalidSpecialization() 而不是 getDefaultSpecialization()：
            // 前者的特化 isUninstantiated = true（ClassSymbols.cpp:1066），
            // slang 因此抑制它 body 裡產生的診斷。差別是量測出來的（2026-09-11，
            // 真實 UVM、依賴完整）：**預設特化 138 個編譯錯誤，invalid 特化 0 個。**
            // 那 138 條是 `unknown interface` / `unknown class or package` 這類，
            // 來自「被強迫綁定、但依賴不在這次 compilation 裡」的 body。
            //
            // 【為什麼不再成立】那 138 條全部來自 UVM 內部的零特化 generic
            // class，限定「只有使用者來源才走預設特化」之後一條都沒回來
            // （2026-09-12 原型實測）。UVM 內部依賴完整、彼此都在同一次
            // compilation 裡，綁定不會冒出 unknown class/interface；會冒噪音的
            // 情境（依賴不完整的使用者 testbench）本來就不該被這道守衛保護到
            // ——它保護的是函式庫，不是使用者自己的程式碼。函式庫來源仍然走
            // invalid 特化，噪音因此仍然被擋住。
            //
            // 換過來之後，使用者來源這一側「T 可不可信」變成 fromDefaultParameters
            // 的粗判問題（決策 28，見 ConfigDbAccess.h）；函式庫來源那一側，
            // invalid 特化的參數全是 error type / bad value
            // （ParameterBuilder.cpp:217-219），依賴類別參數的 T 會讓整個
            // method body 綁定失敗、被 VisitFlags::AllGood 跳過，那些呼叫一筆
            // 都收不到，「T 是湊的」這件事在這條路上不可能發生。
            // （2026-11-17 補註：這句有兩處過時。擋住那些呼叫的現在是 tryCollect
            // 的 `valueType->isError()` 守衛，不是 AllGood。而且守衛只看最外層：
            // T 包在別的特化裡時，使用者來源的 invalid 特化量到會收進一筆
            // `wrapper#(<error>)`，見 ConfigDbAccess.h。函式庫來源沒有量。下一段
            // 「唯一不確定性……與型別無關」因此只對最外層的型別成立。）
            //
            // 剩下的唯一不確定性是**這一行會不會執行**（沒有人具現過這個
            // class），那與型別無關，由 fromForcedSpecialization 這個旗標表達，
            // 不對稱處理見 ConfigDbTypeMismatch.cpp。
            //
            // ⚠ **強迫的條件不再只看 specMap（D2，接手規格 2026-09-17）。**
            // `numSpecializations() == 0` 只代表 specMap 空，不代表沒有人用過這個
            // class——上面新增的「階段 1 的延伸」若已經在 uninstantiatedSpecMap
            // 裡找到「不是我們造的」條目，那就是真實的漏掉特化，不該再強迫一次
            // （否則鏈式測試會同時收到湊出來的與真的兩筆，錯的答案不會消失，見
            // 「型別參數依賴外層預設值的漏掉特化」那條，R4，以及「鏈式死掉的
            // 參數化 class：內外層宣告順序對調」那條，R3，驗的就是這個順序依賴：
            // inner_c 宣告在 outer_c 前面時，這一輪會先走到 inner_c，若這裡還是
            // 只看 specMap，會在 outer_c 造出真正的 inner_c#(bit) 之前就把 inner_c
            // 強迫掉）。
            //
            // ⚠ 兩個必要的配套，少任何一個都會回到有污染的狀態：
            //
            // 1. **跳過 slang 內建的 std package。** 那裡面的
            //    std::weak_reference#(T) 在 specialize callback 裡寫死了
            //    「語言版本低於 1800-2023 就報 WrongLanguageVersion」
            //    （StdPackage.cpp:155），而預設版本是 1800-2017 —— 強迫它特化
            //    必報一條無檔名、無行號（SourceLocation::NoLocation）的錯誤。
            //    預設特化路徑碰不到這條，是因為它的 T 沒有預設型別
            //    （StdPackage.cpp:174 傳 nullptr），getDefaultSpecialization()
            //    直接回 nullptr。std 裡不會有 uvm_config_db 呼叫，走它純屬白工。
            //    std 一律當函式庫來源處理（isBuiltinStdPackageMember 先擋），
            //    不必再問 isUserSourceGenericClass。
            //
            // 2. **每個 generic class 只叫一次。** forceInvalidParams 為真時
            //    結果**不進 specMap**（ClassSymbols.cpp:1112 的
            //    `if (!forceInvalidParams)`），所以 numSpecializations() 永遠是
            //    0，下一輪收斂迴圈會再造一個新的、callback 再跑一次、診斷再報
            //    一次。實測 5 輪就是 5 條重複的 WrongLanguageVersion。自己記住
            //    結果，順帶省掉整個 UVM 被重走 4 遍。
            //    預設特化那條路**也不進 specMap**：傳進去的 scope 是 invalid
            //    特化，它的 isUninstantiated 為真，Scope::isUninstantiated()
            //    （Scope.cpp:150-174）因此回真，造出來的特化落進
            //    uninstantiatedSpecMap（ClassSymbols.cpp:1112-1127）。
            //    numSpecializations() 一樣永遠是 0。
            //    ⚠ 這裡原本寫「會進 specMap，這個記憶 map 只是保險」，是錯的
            //    （2026-09-17 冷讀指出）。這個記憶 map 是防止每輪重新強迫的
            //    防線，不要當成冗餘拿掉。
            const Type* forcedSpec = nullptr;
            bool forcedSpecIsDefault = false;
            bool justInserted = false;
            if (generic->numSpecializations() == 0 && !isBuiltinStdPackageMember(*generic) &&
                snapshotUninstantiatedLeaks(*generic, compilation).notOwn.empty()) {
                auto [it, inserted] = forcedSpecs.try_emplace(generic, ForcedSpec{});
                if (inserted) {
                    if (isUserSourceGenericClass(*generic, compilation)) {
                        const Type& invalid = generic->getInvalidSpecialization();
                        const Type* defaultSpec = nullptr;
                        if (invalid.isClass())
                            defaultSpec = generic->getDefaultSpecialization(
                                invalid.as<slang::ast::ClassType>());
                        if (defaultSpec)
                            it->second = ForcedSpec{defaultSpec, /*isDefault=*/true};
                        else
                            it->second = ForcedSpec{&invalid, false};
                    }
                    else {
                        it->second = ForcedSpec{&generic->getInvalidSpecialization(), false};
                    }
                    justInserted = true;
                }
                forcedSpec = it->second.type;
                forcedSpecIsDefault = it->second.isDefault;
            }
            if (!forcedSpec)
                continue;

            // D2：只在**第一次**成功走訪這個 forcedSpec 的這一輪，記下它寫進
            // results 的範圍——之後每輪重走都會被 `seen` 擋下、不會再新增，
            // 詳見 ForcedSpec::ownKeys 的註解。
            size_t resultsBefore = results.size();
            visitor.inForcedSpecialization = true;
            visitor.inDefaultSpecialization = forcedSpecIsDefault;
            forcedSpec->visit(visitor);
            visitor.inForcedSpecialization = false;
            visitor.inDefaultSpecialization = false;
            if (justInserted) {
                auto& ownKeys = forcedSpecs.at(generic).ownKeys;
                for (size_t k = resultsBefore; k < results.size(); ++k) {
                    const ConfigDbAccess& a = results[k];
                    ownKeys.push_back(
                        AccessKey{a.location, a.op, a.valueType, a.fieldName, a.instName});
                }
            }
        }

        // 收斂量測：specMap 的特化總數，**加上**每個 generic 的
        // uninstantiatedSpecMap 大小（接手規格 2026-09-17）。
        //
        // ⚠ 2026-09-13 曾經拿掉一個類似的加項（`visitor.genericClasses.size()`），
        // mutation 實測證明那個加項當時沒有必要——但這裡加的是不同的東西，理由
        // 也不同，不能直接套用那次的結論：
        //
        // - 舊加項擋的是「這一輪只發現了新的 generic class」，而兩個階段都動態
        //   重讀 `genericClasses.size()`，新發現的 generic class 在**同一輪**就
        //   處理完了，所以那個情境從未真正發生。
        // - 這裡要擋的是「這一輪 uninstantiatedSpecMap 多了新條目，但 specMap
        //   完全沒變」——這是真的會發生的情境：R1（「鏈式死掉的參數化 class：
        //   走訪 uninstantiatedSpecMap 後，內層的真實型別收得到」那條）裡，
        //   round 0 的階段 2 先強迫 inner_c（specMap 仍是 0），outer_c 的強迫
        //   走訪才把真正的 inner_c#(bit) 造進 inner_c 的 uninstantiatedSpecMap；
        //   inner_c 的 specMap 從頭到尾都是 0，如果收斂量測只看 specMap，
        //   round 0 結束時 total 仍然是 0、跟 previousTotal 相等，迴圈會在
        //   round 1 該去走那個真正的 bit 特化之前就先跳出。
        //
        // 這條加項的必要性應該用 mutation 驗證（拿掉它、跑一次上述那條測試），
        // 不要只憑這裡的推理採信——方法論見 CLAUDE.md「推理不能取代量測」。
        for (size_t i = 0; i < visitor.genericClasses.size(); ++i) {
            const GenericClassDefSymbol* generic = visitor.genericClasses[i];
            total += generic->numSpecializations();
            total += uninstantiatedSpecializations(*generic).size();
        }

        if (total == previousTotal)
            break;
        previousTotal = total;
    }

    // **D2：收斂後獨立的一步。** 不跟階段 2 的強迫條件寫在一起——階段 2 的條件
    // 只能防止「以後」再錯誤強迫，防不了「之前」已經強迫、後來才發現其實有
    // 真實特化的那些 generic class（R1 的鏈式形狀正是這樣：inner_c 宣告在
    // outer_c 前面時，round 0 階段 2 會先強迫 inner_c，之後 outer_c 才造出真的
    // inner_c#(bit)）。
    //
    // 對每個曾經被我們強迫走訪過的 generic class，收斂後重新問一次「現在
    // 有沒有不是我們造的 uninstantiatedSpecMap 條目」；有的話，代表當初那次
    // 強迫是誤判，把它寫進 results 的那一段（ForcedSpec::ownKeys）連同 `seen`
    // 裡對應的鍵一起丟棄，再重新走一次那些真實的漏掉特化。
    //
    // **為什麼丟棄之後要重新走一次，而不是丟了就算**：`seen` 去重鍵含位置、
    // op、型別、field/inst 字串（AccessKey）。如果強迫走訪裡有一筆呼叫**不
    // 依賴**類別參數（例如 `uvm_config_db#(int)::set(...)`，型別是字面 int，
    // 跟 T 無關），這一筆在真實特化裡也會產生一筆一模一樣的鍵——真實那次走訪
    // 在收斂過程中比強迫的晚，於是被 `seen` 擋下、沒有新增任何東西。丟棄的
    // 只清掉了強迫那一筆的鍵，若不重新走一次，這一筆會整個消失（見
    // ParameterizedClassCollectionTests.cpp 的「G4」那條測試釘住的正是這個
    // 情境）。重新走一次之後：依賴類別參數而只有強迫走訪收得到的那些鍵
    // （已經被丟棄、且真實走訪本來就造不出來）不會再回來；不依賴類別參數、
    // 兩邊鍵相同的那些，會被真實那次走訪重新收進來，只是現在的旗標與型別
    // 都來自真的那次，而不是我們湊的那次。
    //
    // 依 visitor.genericClasses 的順序走，不直接迭代 forcedSpecs：後者以指標為鍵，
    // 迭代順序跨行程不固定，而重走的結果 append 在 results 尾端，MCP 會原樣輸出
    // 這個順序（src/mcp/Tools.cpp 的 renderConfigDbMap）。
    //
    // 用索引、每次重讀 size()，不用 range-for：下面的 visit 理論上可能發現新的 generic
    // class 而 push_back 進同一個 vector，range-for 快取的 iterator 會失效。收斂之後
    // 這裡重走的都是已走過的特化，目前推不出會發現新的 class，但與上面各階段寫法一致。
    for (size_t i = 0; i < visitor.genericClasses.size(); ++i) {
        const GenericClassDefSymbol* generic = visitor.genericClasses[i];
        auto forcedIt = forcedSpecs.find(generic);
        if (forcedIt == forcedSpecs.end())
            continue;
        ForcedSpec& forced = forcedIt->second;
        if (forced.ownKeys.empty())
            continue;

        UninstantiatedLeaks leaks = snapshotUninstantiatedLeaks(*generic, compilation);
        if (leaks.notOwn.empty())
            continue; // 沒有真實漏掉的特化，這次強迫走訪的結果原樣保留。

        std::set<AccessKey> toDrop(forced.ownKeys.begin(), forced.ownKeys.end());
        for (const AccessKey& key : forced.ownKeys)
            visitor.seen.erase(key);

        results.erase(std::remove_if(results.begin(), results.end(),
                                     [&](const ConfigDbAccess& a) {
                                         AccessKey key{a.location, a.op, a.valueType,
                                                      a.fieldName, a.instName};
                                         return toDrop.count(key) > 0;
                                     }),
                      results.end());

        for (const Type* spec : leaks.notOwn) {
            visitor.inForcedSpecialization = true;
            visitor.inDefaultSpecialization = true;
            spec->visit(visitor);
            visitor.inForcedSpecialization = false;
            visitor.inDefaultSpecialization = false;
        }
    }

    return results;
}

} // namespace darkfield
