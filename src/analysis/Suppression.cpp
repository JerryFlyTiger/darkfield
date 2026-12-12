#include "analysis/Suppression.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <regex>

namespace darkfield {

namespace {

std::string toLower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

/// 把整份原始碼文字切成一行一份（以 `\n` 分行，去掉行尾可能殘留的 `\r`）。
/// 索引是 0-based；`slang::SourceManager::getLineNumber` 是 1-based，呼叫端要自己減一。
std::vector<std::string_view> splitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            size_t len = i - start;
            if (len > 0 && text[start + len - 1] == '\r')
                --len;
            lines.push_back(text.substr(start, len));
            start = i + 1;
        }
    }
    return lines;
}

/// 一行文字去掉頭尾空白後，是否「整行只有一個註解」：`// ...` 一路到行尾，
/// 或 `/* ... */` 從行首涵蓋到行尾、且中間不夾雜其他內容（也就是這個區塊註解
/// 唯一的收尾 `*/` 剛好落在行尾，不是提早收尾後面還跟著別的東西）。
bool isWholeLineComment(std::string_view line) {
    size_t first = line.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return false;
    size_t last = line.find_last_not_of(" \t");
    std::string_view trimmed = line.substr(first, last - first + 1);

    if (trimmed.size() >= 2 && trimmed[0] == '/' && trimmed[1] == '/')
        return true;
    if (trimmed.size() >= 4 && trimmed[0] == '/' && trimmed[1] == '*') {
        size_t closePos = trimmed.find("*/");
        if (closePos != std::string_view::npos && closePos == trimmed.size() - 2)
            return true;
    }
    return false;
}

/// 對單行文字找 `darkfield: ignore` 指示。找不到回 `std::nullopt`；
/// 找到回它後面列出的診斷碼（已轉小寫）—— 空向量代表「沒有列碼，涵蓋全部」。
std::optional<std::vector<std::string>> parseIgnoreDirective(std::string_view line) {
    static const std::regex directiveRe(R"(darkfield:\s*ignore\b([^\r\n]*))");
    std::string text(line);
    std::smatch match;
    if (!std::regex_search(text, match, directiveRe))
        return std::nullopt;

    std::string rest = match[1].str();
    // 若指示寫在區塊註解裡（`/* darkfield: ignore */`），group(1) 會把收尾的
    // `*/` 也一併吃進來，切出來會多一個假碼 "*/"。這裡把行尾（去掉空白後）
    // 的 `*/` 收尾符號拿掉，不當成碼的一部分。
    static const std::regex trailingCloseRe(R"(\s*\*/\s*$)");
    rest = std::regex_replace(rest, trailingCloseRe, "");
    static const std::regex splitRe(R"([\s,]+)");
    std::vector<std::string> codes;
    std::sregex_token_iterator it(rest.begin(), rest.end(), splitRe, -1);
    std::sregex_token_iterator end;
    for (; it != end; ++it) {
        std::string token = *it;
        if (!token.empty())
            codes.push_back(toLower(token));
    }
    return codes;
}

/// 指示是否涵蓋 `code`：沒有列碼代表涵蓋全部；否則要不分大小寫命中其中一個。
bool directiveCovers(const std::vector<std::string>& codes, const std::string& lowerCode) {
    if (codes.empty())
        return true;
    return std::find(codes.begin(), codes.end(), lowerCode) != codes.end();
}

/// 診斷是否被它錨點那一行、或整行註解的上一行的 `darkfield: ignore` 指示涵蓋。
bool suppressedByComment(const Diagnostic& diag, const slang::SourceManager& sm) {
    if (!diag.location.valid())
        return false;

    // 診斷位置可能還停在 macro expansion buffer 裡（同 Tools.cpp:188-192 的
    // 先例），這裡先解開，確保後面的 buffer()／offset() 指的是實際檔案。
    slang::SourceLocation loc = sm.getFullyOriginalLoc(diag.location);
    if (!loc.valid())
        return false;

    std::string_view fullText = sm.getSourceText(loc.buffer());
    if (fullText.empty())
        return false;

    std::vector<std::string_view> lines = splitLines(fullText);
    // 刻意不用 sm.getLineNumber()：它會套用 `line 指令做邏輯行號重映射，
    // 但 getSourceText() 回傳的是不看 `line 指令的物理文字、splitLines 也是
    // 依物理順序切行，兩者必須用同一套座標系統，否則行號對不上物理行陣列。
    // 直接數 offset 之前有幾個換行，得到的是與 fullText／lines 一致的物理行號。
    size_t offset = std::min(loc.offset(), fullText.size());
    size_t lineIndex = static_cast<size_t>(std::count(fullText.begin(), fullText.begin() + offset, '\n'));
    if (lineIndex >= lines.size())
        return false;
    std::string lowerCode = toLower(diag.code);

    if (auto codes = parseIgnoreDirective(lines[lineIndex]); codes && directiveCovers(*codes, lowerCode))
        return true;

    if (lineIndex > 0 && isWholeLineComment(lines[lineIndex - 1])) {
        if (auto codes = parseIgnoreDirective(lines[lineIndex - 1]);
            codes && directiveCovers(*codes, lowerCode))
            return true;
    }

    return false;
}

bool disabledByConfig(const Diagnostic& diag, const SuppressionConfig& config) {
    std::string lowerCode = toLower(diag.code);
    for (const auto& disabled : config.disabledCodes) {
        if (toLower(disabled) == lowerCode)
            return true;
    }
    return false;
}

} // namespace

std::vector<Diagnostic> applySuppressions(std::vector<Diagnostic> diags,
                                          const slang::SourceManager& sm,
                                          const SuppressionConfig& config) {
    std::vector<Diagnostic> result;
    result.reserve(diags.size());
    for (auto& diag : diags) {
        if (disabledByConfig(diag, config))
            continue;
        if (suppressedByComment(diag, sm))
            continue;
        result.push_back(std::move(diag));
    }
    return result;
}

} // namespace darkfield
