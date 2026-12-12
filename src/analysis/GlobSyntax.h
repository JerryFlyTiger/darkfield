#pragma once

#include <string>
#include <string_view>

namespace darkfield {

/// 這個字元在 UVM 的 set 端會造成「比對到多個東西」的效果嗎？
///
/// `uvm_re_deglobbed`（`uvm_regex.cc`）的 switch 只轉換三個 glob metachar：
/// `*` 與 `+` 展開成 `.*` / `.+`（`:142-143`）、`?` 展開成 `.`（`:169`）。
///
/// 但**它的 `default` 分支是原樣複製**（`:174-176`），而成品最後送進
/// `regcomp(..., REG_EXTENDED)`（`:290`）—— 所以沒被轉義的 ERE metachar 仍然
/// 有效。`|`（alternation）因此也納入：`"a|b"` 在 set 端真的會比對到兩者。
///
/// 刻意**不納入**的：
///
/// - `.`、`[`、`]`、`(`、`)` —— 被轉義成字面字元（`:154-158` 的 case 標籤與
///   `:164` 的 escape），從來不是 metachar。而 `"vif.clk"`、`"cfg[0]"` 是真實
///   會出現的名字，報它們就是誤報。
/// - `^`、`$` —— **它們在這裡是功能上的 no-op**。deglob 只在開頭沒有 `^` 時補一個
///   （`:125-132`）、結尾沒有 `$` 時補一個（`:184-191`），所以顯式寫與不寫編譯
///   出來的 pattern 完全相同，不會多比對到任何東西。
/// - `{`、`}` —— ERE 的區間量詞，會通過 `default` 分支，但寫的人極罕見，
///   而大括號在 SV 程式碼裡另有含意（concatenation、array literal），
///   誤報成本高於漏報。
/// - `\` —— 同樣通過 `default` 分支，在 ERE 底下是轉義字元（glibc 還有 `\w`
///   之類的擴充）。排除的理由不是它沒作用，而是**要在 SV 原始碼裡寫出單一個
///   反斜線得打 `"\\"`**，不會是「以為有萬用字元效果」的人寫得出來的東西。
///
/// 這條界線是**取捨**，不是 UVM 語意的完整轉述。放寬它屬於「擴大涵蓋範圍」的
/// 產品決定，要連同誤報率一起評估。
inline bool containsGlobMetachar(std::string_view text) {
    return text.find_first_of("*+?|") != std::string_view::npos;
}

/// 頭尾都是 `/` 時 UVM 視為「已經是 regex」，剝掉斜線後直接送進 regex 引擎
/// （`uvm_regex.cc:94-95`；bracket char 的定義在 `:38`）。
///
/// 長度必須 >= 2：單獨一個 `"/"` 會先被 `:85` 的空字串分支接走，不算 regex。
inline bool isRegexBracketed(std::string_view text) {
    return text.size() >= 2 && text.front() == '/' && text.back() == '/';
}

/// 這個字串放在 **set 端的 inst_name** 會被當成 pattern 比對嗎？
///
/// 兩條檢查問的都是同一件事的反面：使用者寫了一個在別處會是 pattern 的字串，
/// 但在這個位置它只是字面字元。
inline bool looksLikePattern(std::string_view text) {
    return containsGlobMetachar(text) || isRegexBracketed(text);
}

/// 訊息裡要指名是哪一個寫法造成的。「含有萬用字元」這種說法使用者沒辦法直接
/// 對應回自己寫的哪個字元。
inline std::string describePatternSyntax(std::string_view text) {
    if (isRegexBracketed(text))
        return "the /.../ regex form";

    auto pos = text.find_first_of("*+?|");
    if (pos == std::string_view::npos)
        return "a wildcard"; // 呼叫端已先問過 looksLikePattern，正常到不了這裡
    // `|` 不是萬用字元而是 alternation，講錯會讓使用者對不上自己寫的東西。
    if (text[pos] == '|')
        return "regex alternation '|'";
    return std::string("wildcard '") + text[pos] + "'";
}

} // namespace darkfield
