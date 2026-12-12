#include "model/TypeNames.h"

#include "slang/ast/Scope.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"

using namespace slang::ast;

namespace darkfield {

namespace {

/// 這個型別是不是某個型別參數的別名（`agent_c#(cfg_x)` 裡的 `T`）。
///
/// 機制：TypeParameterSymbol 的建構子替每個型別參數 emplace 一個 TypeAliasType、
/// 把 targetType 連過去、並用**同一個 name**
/// （third_party/slang/source/ast/symbols/ParameterSymbols.cpp:214-218）。參數本身
/// 是 scope 的成員，別名不是（只 setParent），所以在 parent scope 查這個名字拿到
/// 的是參數，再用 getTypeAlias() 確認它指回這個別名。
///
/// ⚠ `getTypeAlias() == type` 那一關**沒有任何測試守得住**（2026-09-12 實測：
/// 拿掉它，115 條全綠）。推理上它可能根本不可達 —— Scope::find 只查直接成員
/// （Scope.cpp:546-558，不回傳 imported symbol），同一個 scope 內名稱唯一，
/// 所以查到的若是 TypeParameter，它的 alias 就是這個 type。**但這是推論，
/// 不是量測結果**，本專案踩過四次「推理說有防線、實測沒有」。保留它是廉價的
/// 守衛，不是防線。
///
/// 真正守住「一般 typedef 不被誤認」的是前一關（kind != TypeParameter）：
/// 一般 typedef 的名字查到的是 TypeAliasType 本身。回歸測試見
/// TypeNamePrintingTests.cpp 的兩條「不會被誤認成型別參數」。
///
/// 換判準**把防線的位置移了**，這一點值得記著：第一版走 genericParameters 時，
/// 拿掉身分比對會讓迴圈退化成「回傳清單裡第一個 TypeParameter」，於是
/// `nested_t` 被解成外層的 `T` —— 那時身分比對**是**防線（有測試守得住）。
/// 現在同一個輸入在 kind 那一關就被擋掉，身分比對變成走不到的第二道。
/// 兩件事都是實測結果，不是同一條防線被弄丟。
///
/// 順序不能倒過來：先 `.as<TypeParameterSymbol>()` 再檢查 kind，對一個實際是
/// TypeAlias 的符號做轉型，在 Debug 建置會直接斷言失敗。
///
/// ⚠ Scope::find 會 ensureElaborated()，**這是副作用**。在收集階段走訪過的
/// body 早就具現完畢，但遞迴解鏈式參數時，中間層那個 scope（外層 class 的
/// 特化 body）可能從未被走訪。副作用的量測見 RealUvmTests.cpp 的
/// 「分析階段（含訊息組裝）不得新增任何編譯錯誤」。
///
/// **刻意不看 genericParameters。** 第一版用它（走訪特化的參數列表），涵蓋不到
/// 兩種真實存在的形狀，兩種都由 2026-09-12 第一輪冷讀指出、實測確認：
///   - module / interface 的 `parameter type`：owner 是 InstanceBodySymbol，
///     那上面根本沒有 genericParameters 這個概念。
///   - class body 裡的 `localparam type`：ClassSymbols.cpp:1096 只在
///     `!param.isLocalParam()` 時才把參數 push 進 genericParameters。
/// 兩種形狀的 TypeParameterSymbol 都照樣 addMember 進 scope，所以名字查找都認得。
const TypeParameterSymbol* asTypeParameterAlias(const Type* type) {
    if (!type || type->kind != SymbolKind::TypeAlias)
        return nullptr;
    const Scope* parent = type->getParentScope();
    if (!parent)
        return nullptr;
    // 型別參數與它的別名**同名**（同一個建構子、同一個 name 字串），所以直接
    // 在 parent scope 裡查這個名字就找得到參數本身。
    const Symbol* found = parent->find(type->name);
    if (!found || found->kind != SymbolKind::TypeParameter)
        return nullptr;
    if (&found->as<TypeParameterSymbol>().getTypeAlias() != type)
        return nullptr;
    return &found->as<TypeParameterSymbol>();
}

} // namespace

/// 這個型別其實是「不知道」嗎？
///
/// 兩種主要來源，都出現在 2026-09-10 對 OpenTitan 語料的量測裡：
///
/// - 型別本身解析失敗（`isError()`）。
/// - 類別特化的參數沒解出來，例如 `push_pull_agent_cfg#(<unset>,<unset>)`
///   —— `<unset>` 是 ConstantValue 對「沒有值」的印法
///   （third_party/slang/source/numeric/ConstantValue.cpp:30）。
///
/// 2026-12-09 起另外往 canonical 不是 class 的型別內走：queue／動態／關聯／
/// unpacked array 的元素型別（關聯陣列另查 index 型別）、virtual interface 的
/// 參數（值參數沒有值、型別參數未解析）、unpacked struct／union 的每個成員型別。
/// struct／union 要自己遞迴：base 的 T 無預設值時，`typedef struct { wrap#(T) x; } s_t`
/// 並沒有被 slang 塌成 ErrorType，只看 isError() 會把它判成已解析。
///
/// 兩者都代表**我們不知道 T 是什麼**，比照 fieldName 折不出常數時的處理：
/// 不知道就不下判斷，而不是拿去跟具體型別比對。拿去比的話，它與任何具體型別
/// 都不相等，於是每一筆都變成「衝突」。
///
/// **型別參數要遞迴進去看。** 第一版只檢查一層、對型別參數只問 `isError()`，
/// 並註明「更深層的未解析參數，其外層通常也會連帶解析失敗」——**那個「通常」
/// 是錯的**，由冷讀指出、實測重現：`outer#(inner#(<unset>))` 的外層自己解析得
/// 好好的（它的型別參數就是 `inner#(<unset>)` 這個型別，不是 ErrorType），
/// 於是整個外層被誤判成「已解析」，照樣拿去比對而誤報。
///
/// `isError()` 這一條在 **depth == 0** 無法從收集器抵達，但**維持它的機制在
/// 2026-09-12 換過一次**，這裡要講清楚，否則會有人照舊註解推論而拿掉守衛：
///
/// - 2026-09-11 的理由是「呼叫本身的 T 解析不出來時整個運算式是 bad node，
///   `VisitFlags::AllGood` 直接跳過」。
/// - 那個理由**現在不成立**：收集器改成下潛 bad 節點（`VisitFlags::Bad` +
///   InvalidStatement / InvalidExpression 的 handler，見 ConfigDbCollector.cpp），
///   這類呼叫會一路走到收集階段。現在擋住它們的是 **tryCollect 裡明寫的
///   `valueType->isError()` 守衛**，那道守衛有自己的測試
///   （BadNodeRecallTests.cpp 的「強迫特化的 body 裡，T 就是那個 error 參數的
///   呼叫不得被收進來」），拿掉它會紅。
///
/// **depth >= 1 在 2026-11-17 有測試了**：遞迴之後同一行也會被巢狀型別參數
/// 呼叫到。「巢狀型別參數直接綁到 ErrorType」的情境是型別引數指到沒送進編譯的
/// package（`cfgc#(missing_pkg::t)`），測試「引數指到沒送進編譯的 package：
/// cfgc#(missing_pkg::t) 的 get 配 cfgc#(int) 的 set」守著：刪掉這一行
/// 會有測試變紅（log 2026-11-17 第 6.2 節 M-D2；完整 ctest 的結果見
/// log 2026-12-07 2.5 的 X1）。depth == 0 沒有測試守得到，已由
/// log 2026-12-07 2.9 Mu5 實測（只讓 depth > 0 生效，全綠）。
bool isUnresolvedType(const Type* type, int depth) {
    // 特化互相引用時的保險絲：允許 depth 0..8（九層巢狀），第十層直接視為
    // 未解析。保守方向是刻意的 —— 判成「不知道」只會少報，判成「已解析」會誤報。
    // 每一層遞迴都耗一格 depth：class 的型別參數、陣列維度（元素與 index）、
    // virtual interface 的參數、struct／union 的成員都各算一層，所以實際可容納
    // 的巢狀比「九層特化」更淺。
    // ⚠ 這條保險絲沒有任何測試打得到（要九層以上的巢狀）。
    constexpr int MaxDepth = 8;
    if (depth > MaxDepth)
        return true;
    if (!type)
        return true;
    if (type->isError())
        return true;

    const Type& canonical = type->getCanonicalType();
    // canonical 不是 class 的型別也要往內走（backlog「任何遞迴深度遇到 canonical
    // 不是 class 的型別……」，已修）：
    // - queue／動態／關聯／unpacked 陣列：遞迴元素型別（關聯陣列另查 index 型別）。
    // - virtual interface：遞迴進 interface 的參數，值參數沒有值或型別參數未解析
    //   都算未解析。
    // packed 型別不處理：packed struct／union 的成員若是 error 型別，slang 在建構
    // 時就把整個型別塌成 ErrorType（third_party/slang/source/ast/types/AllTypes.cpp
    // :885 `issuedError |= type.isError()`、:929-930 `return comp.getErrorType()`，
    // packed union 對應 :1056 與 :1113-1114），上面的 isError() 已經擋掉；packed 元素本來就是
    // 整數型別，不帶型別參數。
    switch (canonical.kind) {
        case SymbolKind::QueueType:
            return isUnresolvedType(&canonical.as<QueueType>().elementType, depth + 1);
        case SymbolKind::DynamicArrayType:
            return isUnresolvedType(&canonical.as<DynamicArrayType>().elementType, depth + 1);
        case SymbolKind::FixedSizeUnpackedArrayType:
            return isUnresolvedType(&canonical.as<FixedSizeUnpackedArrayType>().elementType,
                                    depth + 1);
        case SymbolKind::AssociativeArrayType: {
            const auto& aa = canonical.as<AssociativeArrayType>();
            return isUnresolvedType(&aa.elementType, depth + 1) ||
                   (aa.indexType && isUnresolvedType(aa.indexType, depth + 1));
        }
        case SymbolKind::UnpackedStructType: {
            for (const FieldSymbol* f : canonical.as<UnpackedStructType>().fields)
                if (f && isUnresolvedType(&f->getType(), depth + 1))
                    return true;
            return false;
        }
        case SymbolKind::UnpackedUnionType: {
            for (const FieldSymbol* f : canonical.as<UnpackedUnionType>().fields)
                if (f && isUnresolvedType(&f->getType(), depth + 1))
                    return true;
            return false;
        }
        case SymbolKind::VirtualInterfaceType: {
            for (const ParameterSymbolBase* base :
                 canonical.as<VirtualInterfaceType>().iface.body.getParameters()) {
                if (!base)
                    continue;
                const Symbol& param = base->symbol;
                if (param.kind == SymbolKind::Parameter) {
                    if (param.as<ParameterSymbol>().getValue().bad())
                        return true;
                }
                else if (param.kind == SymbolKind::TypeParameter) {
                    if (isUnresolvedType(&param.as<TypeParameterSymbol>().targetType.getType(),
                                         depth + 1))
                        return true;
                }
            }
            return false;
        }
        default:
            break;
    }
    if (canonical.kind != SymbolKind::ClassType)
        return false;

    for (const Symbol* param : canonical.as<ClassType>().genericParameters) {
        if (!param)
            continue;
        if (param->kind == SymbolKind::Parameter) {
            if (param->as<ParameterSymbol>().getValue().bad())
                return true;
        }
        else if (param->kind == SymbolKind::TypeParameter) {
            if (isUnresolvedType(&param->as<TypeParameterSymbol>().targetType.getType(),
                                 depth + 1))
                return true;
        }
    }
    return false;
}

std::string resolvedTypeName(const Type* type) {
    if (!type)
        return std::string("<unknown>");

    // 允許解 0..8 層。超過就退回印別名本身。合法的 SV 裡特化是逐層實際化的，
    // 這條上限與 isUnresolvedType 的那條一樣沒有測試打得到（見
    // 本檔的 isUnresolvedType）。
    constexpr int MaxResolve = 8;
    const Type* resolved = type;
    for (int depth = 0; depth <= MaxResolve; ++depth) {
        const TypeParameterSymbol* param = asTypeParameterAlias(resolved);
        if (!param)
            return std::string(resolved->toString());
        const Type& target = param->targetType.getType();
        // 解不出東西就停在這一層：印 `T` 仍然比印 `<error>` 有用。
        //
        // ⚠ 這一關同樣**沒有測試守得住**（2026-09-12 實測：改成永不早退，
        // 115 條全綠）。推理上不可達，而且第二輪冷讀把依據追到了原始碼：
        // Type::resolveCanonical()（types/Type.cpp:1333-1338）就是沿著
        // targetType 一路走到不是別名為止，而型別參數的別名與參數本身
        // setLink 到同一個已解析結果（symbols/ParameterSymbols.cpp:217）——
        // 也就是說這個迴圈逐層算出的 target，正好是最外層 type 做
        // getCanonicalType() 時會走過的**同一條鏈**上的節點。兩個呼叫端都保證
        // 最外層 isError() 為假，鏈上任何一層自然也為假：
        //   - 分析層（ConfigDbTypeMismatch.cpp）先用 isUnresolvedType（本檔）過濾；
        //   - MCP 出口（Tools.cpp 的 renderConfigDbMap）不過濾，靠的是收集層
        //     ConfigDbCollector.cpp 的 `valueType->isError()` 守衛 —— 而
        //     Type::isError() 本身就是看 getCanonicalType()（slang Type.h:243），
        //     整條別名鏈都在它的判斷範圍內。
        //
        // isUnresolvedType 多擋、而 MCP 路徑**會**送進來的，是帶未解析參數的型別
        // （canonical 為 ClassType 這一類有 2026-09-15 的探針；元素／成員／vif 參數
        // 帶未解析 class 的容器、struct、virtual interface 是讀碼推論，沒有 MCP
        // 路徑的測試）。下面的探針以 ClassType 為例。2026-09-15 探針實測，從未具現的
        // `nest_c#(type T)` 裡 `typedef wrapper#(T) w_t;`：`#(w_t)` 與直接寫
        // `#(wrapper#(T))` 兩筆都收得進來（帶 forced），resolvedTypeName 都印
        // `nest_c::w_t`。w_t 是 TypeAlias，**進得了**這個迴圈；讓它停下來的
        // 是 asTypeParameterAlias 的同名比對（parent scope 裡找到的是 typedef
        // 自己，不是 TypeParameter），不是這裡的 isError()。
        // 這類型別 MCP 的 resolvedTypeName 照原樣輸出，但 typeResolved 會標出
        // 未解析（決策 83）。
        //
        // **仍然是推論，不是量測**：它依賴 asTypeParameterAlias 每一層都取到
        // 對的參數。保留為廉價守衛。
        if (target.isError())
            return std::string(resolved->toString());
        resolved = &target;
    }
    return std::string(type->toString());
}

} // namespace darkfield
