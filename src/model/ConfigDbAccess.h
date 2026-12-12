#pragma once

#include <optional>
#include <string>
#include <vector>

#include "slang/text/SourceLocation.h"

namespace slang::ast {
class Type;
}

namespace darkfield {

enum class ConfigDbOp { Set, Get };

/// 這次呼叫的回傳值在呼叫端的語句裡是怎麼被對待的（CFGDB-003）。
///
/// 四態，不是三態：`Unknown` 原本要同時表達「不適用」與「不知道」兩件事，而
/// `set` 回傳 void，「回傳值有沒有被丟掉」對它根本沒有意義——與 fieldName 上
/// 「nullopt 代表不知道，不是空字串」（見下方欄位）同一個規矩，這裡也把兩者
/// 分開。
enum class ReturnValueUse {
    Used,          ///< 回傳值有被使用（if 條件、賦值右邊、當引數……）
    Discarded,     ///< 呼叫直接當 statement，回傳值丟掉（含 void'(...) 與裸呼叫）
    NotApplicable, ///< 這個呼叫的回傳型別是 void —— 所有 set 呼叫都是這一類
    /// 拿不到 statement 上下文（`statement.syntax == nullptr`）。
    ///
    /// **唯一已知且實測可達的成因是呼叫端的運算式綁定失敗**：`ExpressionStatement`
    /// 的 `fromSyntax` 在 `expr.bad()` 時 `badStmt` 把自己包進 InvalidStatement
    /// （MiscStatements.cpp:100-102），syntax 掛在外層，內層真 ExpressionStatement
    /// 的 syntax 維持 null（決策 35）。引數個數錯誤是已實測的例子，但**不只這一種**
    /// —— 任何綁定失敗（引數型別不合等）都走同一條路，所以 slang 側配的診斷
    /// 不一定是 TooFewArguments／TooManyArguments。共通點是 slang 自己已經報過
    /// 一次，CFGDB-003 在這種呼叫上沉默不是損失。
    ///
    /// 理論上「環境拿不到 syntax」也會落進這裡，但**找不到重現案例**：修法前
    /// 整個 Unknown 分支是死碼（2026-09-20 mutation 實測，拿掉它 0 條變紅）。
    Unknown,
};

/// 這次呼叫寫在使用者的程式碼裡，還是在函式庫（UVM 本體）裡。
///
/// 必須區分，因為 UVM 自己就有真實的 config_db 呼叫，其中至少一處的
/// field_name 還是字面字串（uvm_root.svh:1143 的 "default_sequence"）。
/// 不區分的話，函式庫內部的 set 會與使用者的 get 湊成「衝突」，產生
/// 使用者無從修起的診斷。
enum class SourceOrigin { User, Library };

/// 一次 uvm_config_db#(T)::set 或 ::get 呼叫。
///
/// 鍵的三個維度見 docs/design/01-config-db-check.md §1.1：
///   field_name  —— 精確字串比對（uvm_resource_pool.svh:592）
///   type        —— 物件參考相等（uvm_resource_pool.svh:598）
///   scope       —— pattern 比對，需要 hierarchy，屬 Tier B
struct ConfigDbAccess {
    ConfigDbOp op = ConfigDbOp::Set;

    /// uvm_config_db#(T) 的 T。收集器只回傳能解析出 T 的呼叫，故永不為 null。
    ///
    /// ⚠ 生命週期綁在產生它的 slang::ast::Compilation 上。Compilation 銷毀後
    /// 這個指標即懸空，ConfigDbAccess 不得比 Compilation 活得久。
    const slang::ast::Type* valueType = nullptr;

    /// field_name 引數常數折疊後的值；無法折疊時為 nullopt。
    /// nullopt 代表「不知道」，不是空字串 —— 見 §4.1，兩者必須可區分。
    /// forced 特化（fromForcedSpecialization）中，引數引用了泛型 class 特化
    /// 底下的任何 symbol（參數、localparam、方法）時也是 nullopt：那個字串是
    /// 參數預設值湊出來的，不是使用者寫死的常數（決策 31）。
    std::optional<std::string> fieldName;

    /// inst_name 引數常數折疊後的值；無法折疊時為 nullopt。
    /// 空字串在 UVM 有特殊語意（退化成 cntxt.get_full_name()，見 §1.2）。
    /// forced 特化中引用泛型 class 特化底下的 symbol 時也是 nullopt，理由同
    /// fieldName（決策 31）。
    std::optional<std::string> instName;

    /// 已解 macro 展開的位置（SourceManager::getFullyOriginalLoc，見 §4.2）。
    slang::SourceLocation location;

    /// 依 slang 的 SourceLibrary 判定（SourceManager::getLibraryFor）。
    /// 呼叫端沒有把任何來源指派給 library 時，全部視為 User。
    SourceOrigin origin = SourceOrigin::User;

    /// 這筆呼叫是在**我們強迫產生的特化**裡看到的，或是在
    /// **`uninstantiatedSpecMap` 裡走訪到的漏掉特化**裡看到的：
    ///
    /// - 前者：那個參數化 class 在這次 compilation 內沒有任何人具現過，body
    ///   因此根本不會被綁定，是收集器主動叫 getInvalidSpecialization() 才看得見
    ///   （見 ConfigDbCollector.cpp 的收斂迴圈）。
    /// - 後者（2026-09-17 里程碑三新增，D1）：這個特化**是**真的被具現過（可能
    ///   是我們自己強迫另一個 generic class 時、其 body 裡順帶具現出來的，也
    ///   可能是使用者原始碼裡真的寫死的型別），只是它發生在一個已經是
    ///   uninstantiated 的 scope 裡（Scope::isUninstantiated() 沿 parent scope
    ///   chain 往上走，third_party/slang/source/ast/Scope.cpp:150-174），slang
    ///   因此把它導進 `uninstantiatedSpecMap` 而不是 `specMap`——它不會被
    ///   `specializations()` 走訪到，執行期也不會發生，理由與前者相同，所以
    ///   一併標記為 forced。
    ///
    /// **T 的最外層是可信的**（包在別的特化裡的型別引數不在此列，見本段
    /// 後面 2026-11-17 的量測）—— 但**維持這件事的機制在 2026-09-12 換過一次**，
    /// 舊理由已經不成立，這裡要講清楚，否則會有人照舊敘述推論而拿掉守衛：
    ///
    /// - 舊理由（2026-09-11）：invalid 特化的參數全是 error type / bad value
    ///   （symbols/ParameterBuilder.cpp:217-219 的 `tt.setType(comp.getErrorType())`），
    ///   依賴類別參數的 T 會讓整個
    ///   method body 綁定失敗而被 `VisitFlags::AllGood` 跳過，一筆都收不到。
    /// - **那條路現在走得通**：收集器改成下潛 bad 節點（`VisitFlags::Bad` +
    ///   InvalidStatement / InvalidExpression 的 handler），這類呼叫會一路走到
    ///   tryCollect。擋住它們的是那裡明寫的 `valueType->isError()` 守衛，
    ///   回歸測試見 BadNodeRecallTests.cpp 的「強迫特化的 body 裡，T 就是那個
    ///   error 參數的呼叫不得被收進來」。
    ///
    /// ⚠ **這是實測結論，不是定理，而且只涵蓋函式庫來源（走 invalid 特化）
    /// 的情境。** 量過的形狀有兩種，全部是 0 筆：`uvm_config_db#(T)`、
    /// `uvm_config_db#(bit[WIDTH-1:0])`（2026-09-11）。
    ///
    /// 第三種原本量的是鏈式的 `inner_c#(int)` 寫在死掉的 `outer_c` 裡
    /// （2026-09-12）——那時使用者來源也還在走 invalid 特化，T 因此也是 error
    /// type，也是 0 筆。決策 27 之後使用者來源改走 getDefaultSpecialization()，
    /// T 不再是 error type，這個例子已經不成立：2026-09-17 里程碑三（走訪
    /// `uninstantiatedSpecMap`）之後，這個鏈式形狀收到的是特化裡真正寫死的
    /// 型別，不是 0 筆，也不是湊出來的（見
    /// ParameterizedClassCollectionTests.cpp 的「鏈式死掉的參數化 class：走訪
    /// uninstantiatedSpecMap 後，內層的真實型別收得到」）。
    ///
    /// 把被污染的參數包進更外層特化的形狀（`uvm_config_db#(wrapper#(T))`）
    /// **2026-11-17 量過，會收進來**。複合型別的最外層不 `isError()`，
    /// ConfigDbCollector.cpp 的守衛只看最外層。量到三條來路（log 2026-11-17
    /// 第 2、3 節，測試帶 `[wrap_error]`），旗標寫成 (forced, default)：
    ///
    /// - 直寫 `uvm_config_db#(wrapper#(T))`，使用者來源的 class 沒人特化、
    ///   型別參數沒有預設值：1 筆 `wrapper#(<error>)`，(1,0)。量到沒有這一筆
    ///   的對照：有真實特化、只在未實例化的泛型 class 裡被特化（只量了 base
    ///   宣告在前的順序）、型別參數有預設值（只量了單一型別參數）。函式庫來源沒有量。
    /// - `mid #(type T) extends base#(wrapper#(T))`、`base` 寫
    ///   `uvm_config_db#(T)`、`mid` 只在未實例化的泛型 class 裡被特化：
    ///   多 1 筆 `wrapper#(<error>)`，(1,1)。
    /// - 真實呼叫的型別引數指到沒送進編譯的 package：(0,0)。這一條不需要
    ///   強迫特化。語料（OpenTitan `fca045d`，只送 `hw/` 的 dv 檔）量到 4 筆
    ///   (0,0)：3 筆 set、1 筆 get。範圍縮到 `hw/dv/sv` 時，同一筆 get 的
    ///   旗標是 (1,1)。forced 涵蓋強迫特化與 `uninstantiatedSpecMap` 走訪，
    ///   那一筆走了哪一條沒有量。
    ///
    /// 這些列刻意留在模型裡，守衛沒有改成遞迴：改了會把第三種的真實呼叫
    /// 整筆丟出 `config_db_map`（log 2026-11-17 第 4 節）。
    ///
    /// 對診斷量到的結果：
    ///
    /// - CFGDB-001：量過的組合都沒有因此多報。第三種的 get 靠
    ///   TypeNames.cpp 的 isUnresolvedType 遞迴進 genericParameters
    ///   接住，沒有 001（測試「引數指到沒送進編譯的 package：
    ///   cfgc#(missing_pkg::t) 的 get 配 cfgc#(int) 的 set」）。未解析的 set
    ///   同樣被略過，不指控也不解釋；同 field 另有已解析的 set 與 get 時會不會
    ///   因此多報，沒有量。
    /// - 被污染的 forced set 不會把真實 get 的 001 解釋掉。這一項不只靠
    ///   isUnresolvedType：它先被 isUnresolvedType 略過，就算沒被略過，型別
    ///   也不 isMatching。兩道互為冗餘，單獨停用遞迴看不出差別。
    /// - CFGDB-004、005 不看型別，原本的條件不變（使用者來源、field／inst
    ///   折得出常數而且像 pattern；005 只看 get）。
    ///
    /// 不可信的是**這一行會不會執行**：沒有人具現過那個 class，它在執行期不會
    /// 發生。CFGDB-001 因此對它做不對稱處理（見 ConfigDbTypeMismatch.cpp）：
    /// 這樣的 set 可以拿來**解釋**一個 get 為什麼沒問題，但不能拿來**指控**；
    /// 這樣的 get 整筆略過，否則診斷會指著一行永遠不會執行的程式碼。
    bool fromForcedSpecialization = false;

    /// 這筆呼叫來自**用參數預設值湊出來的特化**（決策 27 的使用者來源路徑：
    /// specMap 空 + 來源不是 SourceLibrary ⇒ getDefaultSpecialization()）。
    ///
    /// 與 fromForcedSpecialization 的分工 —— 兩者不是同一件事：
    ///
    /// - `fromForcedSpecialization`：**這一行可能不執行。** 對 invalid 特化與
    ///   預設特化兩條路都是 true。
    /// - `fromDefaultParameters`：**T 有可能是我們湊出來的。** 只在走了預設
    ///   特化時為 true。走 invalid 特化時參數全是 error type
    ///   （ParameterBuilder.cpp:217-219），依賴參數的 T 一律被
    ///   ConfigDbCollector.cpp 的 `valueType->isError()` 守衛擋在模型外。
    ///   例外是 T 被包在別的特化裡（`uvm_config_db#(wrapper#(T))`）：守衛
    ///   只看最外層，直寫形狀那一筆會以 `wrapper#(<error>)` 收進來，這個旗標
    ///   是 false（2026-11-17 量到，見上面 fromForcedSpecialization 的說明；
    ///   extends 形狀那一筆的旗標是 true，來自 `uninstantiatedSpecMap` 走訪，
    ///   上面「只在走了預設特化時為 true」對它不精確，docs/backlog.md 已記）。所以
    ///   false 不保證型別引數沒有被污染。
    ///
    /// ⚠ **這是以特化為單位的粗判，不是逐筆精確判斷。** 同一個預設特化裡，
    /// `uvm_config_db#(具體 typedef)` 的 T 明明是使用者寫死的，旗標一樣為 true。
    /// 放棄逐筆的理由是**值參數**：`bit[WIDTH-1:0]` 在 WIDTH 取預設值 8 之後
    /// 就是 `bit[7:0]`，型別本身不留任何來源痕跡，與原始碼直接寫 `bit[7:0]`
    /// 無法區分。型別參數可以靠 TypeAliasType 的 parent scope 追溯，值參數不行
    /// —— 精確判準只對半邊成立，那不是精確而是不一致。
    /// 回歸測試見 ParameterizedClassCollectionTests.cpp 的
    /// 「只有值參數的參數化 class：預設特化會把 WIDTH 湊成 8，必須標記」。
    ///
    /// **兩個消費端**：MCP 出口 `darkfield.config_db_map` 把它原樣序列化成
    /// 同名欄位（src/mcp/Tools.cpp，決策 30），讓 agent 分辨「T 是湊出來的」；
    /// TypeArgument 補全經 ConfigDbKeyIndex.cpp 抄進 entry，由 ConfigDbCompletion.cpp
    /// 的 completeTypeArgument 跳過（FieldName 照收）。`src/analysis/` 不讀它。決策 29（訊息不列舉湊出來的型別）**不是靠它
    /// 達成的** —— 強迫特化的 set 進 `forcedSetsByField`，而訊息的型別列舉只取自
    /// `setsByField`，兩者本來就不相通（ConfigDbTypeMismatch.cpp）。
    ///
    /// 守著它的：收集層三條（ParameterizedClassCollectionTests.cpp）、MCP 出口的
    /// `[type-fields]` 測試（McpTests.cpp），以及補全那一側：ConfigDbCompletionTests.cpp
    /// 的「fromDefaultParameters 不進 TypeArgument，旗標 false 的對照組要進」與
    /// 「fromDefaultParameters 進 FieldName」，ConfigDbKeyIndexTests.cpp 的
    /// 「fromForcedSpecialization 與 fromDefaultParameters 旗標原樣抄進 entry」。
    bool fromDefaultParameters = false;

    /// 這次呼叫的回傳值在呼叫端語句裡是怎麼被對待的（CFGDB-003）。
    /// 判準見 ConfigDbCollector.cpp 的 CollectorVisitor::handle(const
    /// ExpressionStatement&)。預設 Used 是刻意的：拿不到 statement 上下文時
    /// （syntax 是 null）才會被覆寫成 Unknown，見 tryCollect。
    ReturnValueUse returnValueUse = ReturnValueUse::Used;
};

} // namespace darkfield
