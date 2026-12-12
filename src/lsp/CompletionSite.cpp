#include "lsp/CompletionSite.h"

#include <limits>
#include <optional>
#include <vector>

#include "slang/diagnostics/Diagnostics.h"
#include "slang/diagnostics/LexerDiags.h"
#include "slang/parsing/Lexer.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Token.h"
#include "slang/text/SourceManager.h"
#include "slang/util/BumpAllocator.h"

using slang::BumpAllocator;
using slang::Diagnostics;
using slang::SourceManager;
using slang::parsing::Lexer;
using slang::parsing::LexerFacts;
using slang::parsing::LexerOptions;
using slang::parsing::Token;
using slang::parsing::TokenKind;

namespace darkfield {

namespace {

// 一個還沒關閉的括號所開啟的「情境」（設計稿 §3.2）。
enum class FrameKind { Generic, TypeArgs, CallArgs };

struct Frame {
    FrameKind kind = FrameKind::Generic;
    std::optional<ConfigDbOp> op;   // 只有 CallArgs 用得到
    int commaCount = 0;             // 這個 frame 自己深度 0 的逗號數
    size_t contentBegin = 0;        // TypeArgs：'(' 後一個字元的 offset
    std::string typeArgumentText;   // CallArgs：對應的 #( ) 內文字，已去頭尾空白
};

std::string_view trim(std::string_view s) {
    size_t begin = 0;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' ||
                                 s[begin] == '\n'))
        begin++;
    size_t end = s.size();
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' ||
                            s[end - 1] == '\n'))
        end--;
    return s.substr(begin, end - begin);
}

bool isTextOf(const Token& tok, std::string_view expected) {
    return tok.kind == TokenKind::Identifier && tok.rawText() == expected;
}

// TypeArgument 的 typedPrefix 來源：識別字或關鍵字（使用者可能正在打 `int`、
// `string` 這類保留字當型別名稱，此時 lexer 吐出的是關鍵字 token 不是
// Identifier）。
bool isTypeArgToken(const Token& tok) {
    return tok.kind == TokenKind::Identifier || LexerFacts::isKeyword(tok.kind);
}

// 這個 StringLiteral token 是否已經有結尾引號（§3.2 取代範圍規則）。
// 用 lexer 實際發出的 ExpectedClosingQuote 診斷判斷，不用猜字串內容
// （轉義的結尾引號 `\"` 會讓「rawText 是否以 `"` 結尾」這種字面判斷不可靠）。
bool isStringTerminated(const Token& tok, const Diagnostics& diags) {
    size_t begin = tok.range().start().offset();
    size_t end = tok.range().end().offset();
    for (const auto& diag : diags) {
        if (diag.code == slang::diag::ExpectedClosingQuote) {
            size_t offset = diag.location.offset();
            if (offset >= begin && offset <= end)
                return false;
        }
    }
    return true;
}

} // namespace

CompletionSite classifyCompletionSite(std::string_view text, size_t cursorOffset) {
    if (text.empty() || cursorOffset > text.size())
        return CompletionSite{};

    SourceManager sourceManager;
    BumpAllocator alloc;
    Diagnostics diagnostics;

    LexerOptions options;
    // 派工規格：預設 16 條錯誤後 lexer 會假裝到檔尾（third_party/slang
    // source/parsing/Lexer.cpp:248-255）。補全要在寫壞的原始碼上照樣判斷位置，
    // 所以不設上限。
    options.maxErrors = std::numeric_limits<uint32_t>::max();

    auto buffer = sourceManager.assignText(text);
    Lexer lexer(buffer, alloc, diagnostics, sourceManager, options);

    std::vector<Frame> stack;
    std::vector<Token> processed;      // 完整落在游標之前（或剛好結束在游標）的 token
    // processedClosedTypeArgs[i]：processed[i] 是不是一個「剛好關閉了 TypeArgs frame」
    // 的 CloseParenthesis。只有*緊接在*這種 ) 後面的 ::set(/::get( 才算 CallArgs——
    // 不能用一個會一直黏著的旗標，否則 `typedef uvm_config_db#(int) cfg_int_t;
    // cfg_int_t::get(...)` 這種中間隔了其他 token 的情況會被誤判（見已知缺口測試）。
    std::vector<bool> processedClosedTypeArgs;
    std::vector<std::string> processedTypeArgsContent; // 對應上面那個，內容已去頭尾空白
    std::optional<Token> partial; // 游標落在其內部的那個 token（若有）

    while (true) {
        Token tok = lexer.lex();

        if (tok.kind == TokenKind::EndOfFile) {
            if (tok.location().offset() <= cursorOffset)
                partial = tok;
            break;
        }

        size_t end = tok.range().end().offset();

        // 未結尾的字串常常因為撞到 buffer 結尾（而不是撞到真正的結尾引號）才
        // 停止，這種情況下 end 可能剛好等於 cursorOffset —— 那不代表這個字串
        // 已經「打完在游標之前」，游標其實還在字串裡面，只是字串後面沒東西了。
        bool endsAtCursorButStillOpen = end == cursorOffset && tok.kind == TokenKind::StringLiteral &&
                                        !isStringTerminated(tok, diagnostics);

        // 識別字／關鍵字沒有結尾定界符：游標緊貼在它尾端時，使用者可能還在打，
        // 不能當成「已經打完、游標在後面」（F1，設計稿 §3.2 對稱於字串路徑）。
        bool identifierEndsAtCursor = end == cursorOffset && isTypeArgToken(tok);

        if (end > cursorOffset || endsAtCursorButStillOpen || identifierEndsAtCursor) {
            // 這個 token 還沒打完（游標在裡面）或整個在游標之後。
            size_t start = tok.range().start().offset();
            if (start <= cursorOffset)
                partial = tok;
            break;
        }

        // 完整處理這個 token 對括號堆疊的影響，再繼續往後掃。
        if (tok.kind == TokenKind::OpenParenthesis) {
            Frame frame;

            // uvm_config_db#( （`uvm_pkg::` 前綴不影響這個判斷，往回看兩個 token 就夠）
            bool isTypeArgs = processed.size() >= 2 &&
                              processed[processed.size() - 1].kind == TokenKind::Hash &&
                              isTextOf(processed[processed.size() - 2], "uvm_config_db");

            // )::set( 或 )::get(，且*緊接在*前面的那個 ) 剛好關閉一個 TypeArgs frame
            // （processed[size-3] 是那個 )，見上面 processedClosedTypeArgs 的註解）。
            std::optional<ConfigDbOp> op;
            bool closeIsTypeArgs = false;
            std::string typeArgsContent;
            if (!isTypeArgs && processed.size() >= 3) {
                const Token& maybeIdent = processed[processed.size() - 1];
                const Token& maybeColon = processed[processed.size() - 2];
                const Token& maybeClose = processed[processed.size() - 3];
                if (maybeColon.kind == TokenKind::DoubleColon &&
                    maybeClose.kind == TokenKind::CloseParenthesis) {
                    if (isTextOf(maybeIdent, "set"))
                        op = ConfigDbOp::Set;
                    else if (isTextOf(maybeIdent, "get"))
                        op = ConfigDbOp::Get;
                    if (op) {
                        closeIsTypeArgs = processedClosedTypeArgs[processed.size() - 3];
                        typeArgsContent = processedTypeArgsContent[processed.size() - 3];
                    }
                }
            }
            bool isCallArgs = op.has_value() && closeIsTypeArgs;

            if (isTypeArgs) {
                frame.kind = FrameKind::TypeArgs;
                frame.contentBegin = tok.range().end().offset();
            }
            else if (isCallArgs) {
                frame.kind = FrameKind::CallArgs;
                frame.op = op;
                frame.typeArgumentText = std::string(trim(typeArgsContent));
            }
            else {
                frame.kind = FrameKind::Generic;
            }

            stack.push_back(std::move(frame));
            processedClosedTypeArgs.push_back(false);
            processedTypeArgsContent.emplace_back();
        }
        else if (tok.kind == TokenKind::OpenBrace || tok.kind == TokenKind::ApostropheOpenBrace ||
                 tok.kind == TokenKind::OpenBracket) {
            // `{`／`'{`／`[`：推一個不參與判定的 frame（F2，設計稿 §3.2）。逗號在
            // 這裡面（例如 `{"a", "b"}` 串接、陣列索引運算式）不該算進外層 `()`
            // 的引數逗號計數，這個 frame 天然把它們隔開，不需要另外處理。
            stack.push_back(Frame{});
            processedClosedTypeArgs.push_back(false);
            processedTypeArgsContent.emplace_back();
        }
        else if (tok.kind == TokenKind::CloseBrace || tok.kind == TokenKind::CloseBracket) {
            if (!stack.empty())
                stack.pop_back();
            processedClosedTypeArgs.push_back(false);
            processedTypeArgsContent.emplace_back();
        }
        else if (tok.kind == TokenKind::CloseParenthesis) {
            bool closedTypeArgs = false;
            std::string content;
            if (!stack.empty()) {
                Frame popped = std::move(stack.back());
                stack.pop_back();
                closedTypeArgs = (popped.kind == FrameKind::TypeArgs);
                if (closedTypeArgs) {
                    content = std::string(
                        trim(text.substr(popped.contentBegin,
                                         tok.range().start().offset() - popped.contentBegin)));
                }
            }
            processedClosedTypeArgs.push_back(closedTypeArgs);
            processedTypeArgsContent.push_back(std::move(content));
        }
        else if (tok.kind == TokenKind::Comma) {
            if (!stack.empty())
                stack.back().commaCount++;
            processedClosedTypeArgs.push_back(false);
            processedTypeArgsContent.emplace_back();
        }
        else {
            processedClosedTypeArgs.push_back(false);
            processedTypeArgsContent.emplace_back();
        }

        processed.push_back(tok);
    }

    // ---- 判定（設計稿 §3.2 步驟 3）----
    if (!stack.empty() && stack.back().kind == FrameKind::TypeArgs) {
        CompletionSite site;
        site.kind = CompletionSiteKind::TypeArgument;
        site.op = std::nullopt;
        site.typeArgumentText.clear();

        size_t begin = (partial && isTypeArgToken(*partial)) ? partial->range().start().offset()
                                                              : cursorOffset;

        // 往回吃限定路徑 `pkg::`／`a::b::`（修復輪 2 G1，修復輪 3 H2 放寬空白）：
        // resolvedTypeName 經 TypePrinter 印出時，ClassType 只印裸名，只有
        // typedef（TypeAliasType）才帶完整 lexical path（如 "pkg::my_cfg"，
        // third_party/slang source/ast/types/TypePrinter.cpp:374-380、
        // :413-436）。typedPrefix 若只取游標所在那一段識別字，過濾時會被整串
        // 比對的 resolvedTypeName 濾光。只往回吃「Identifier DoubleColon」這種
        // 鏈——不核對兩者間是否相鄰（允許 `pkg :: my_c`、`pkg ::`、`pkg:: `
        // 這類中間帶空白的寫法），也不核對是否越過目前 TypeArgs frame 的內容起點：
        // 鏈往回走到 frame 開頭時，下一個 token 文法上必然是 `(`，kind 不是
        // Identifier 自然停下，邊界檢查是多餘的（對修復輪 2 的程式碼跑過
        // mutation，拿掉它沒有任何測試變紅）。
        size_t idx = processed.size();
        while (idx >= 2) {
            const Token& maybeColon = processed[idx - 1];
            const Token& maybeIdent = processed[idx - 2];
            if (maybeColon.kind == TokenKind::DoubleColon && maybeIdent.kind == TokenKind::Identifier) {
                begin = maybeIdent.range().start().offset();
                idx -= 2;
            }
            else {
                break;
            }
        }

        site.replaceBegin = begin;
        site.replaceEnd = cursorOffset;
        // typedPrefix 由鏈上各 token（Identifier／DoubleColon）的 rawText 拼出
        // （不是取代範圍原文去空白）：逐字元去掉 " \t\r\n" 這幾個字元會漏掉
        // 註解、以及 slang lexer 視為空白但不在這個集合裡的字元（如 \v、\f，
        // 修復輪 4 K2）。partial 是正在打的識別字時（未結尾、鏈拿不到）再把它
        // 打到游標為止的那段接上去；partial 不是識別字（例如游標剛好停在
        // "::" 之後，下一個 token 已經是別的東西）時不附加任何文字。
        std::string prefix;
        for (size_t i = idx; i < processed.size(); ++i)
            prefix.append(processed[i].rawText());
        if (partial && isTypeArgToken(*partial)) {
            size_t partialStart = partial->range().start().offset();
            prefix.append(text.substr(partialStart, cursorOffset - partialStart));
        }
        site.typedPrefix = std::move(prefix);
        return site;
    }

    if (!stack.empty() && stack.back().kind == FrameKind::CallArgs &&
        stack.back().commaCount == 2 && partial && partial->kind == TokenKind::StringLiteral) {
        size_t strStart = partial->range().start().offset();
        if (cursorOffset > strStart) {
            CompletionSite site;
            site.kind = CompletionSiteKind::FieldName;
            site.op = stack.back().op;
            site.typeArgumentText = stack.back().typeArgumentText;

            size_t contentBegin = strStart + 1;
            size_t contentEnd = isStringTerminated(*partial, diagnostics)
                                    ? partial->range().end().offset() - 1
                                    : partial->range().end().offset();

            site.replaceBegin = contentBegin;
            site.replaceEnd = contentEnd;
            size_t prefixEnd = cursorOffset < contentBegin ? contentBegin : cursorOffset;
            site.typedPrefix = std::string(text.substr(contentBegin, prefixEnd - contentBegin));
            return site;
        }
    }

    return CompletionSite{};
}

} // namespace darkfield
