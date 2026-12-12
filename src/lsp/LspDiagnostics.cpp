#include "lsp/LspDiagnostics.h"

#include <algorithm>

#include "model/FileNames.h"
#include "slang/text/SourceManager.h"

namespace darkfield {

namespace {

int severityToLsp(Severity severity) {
    switch (severity) {
        case Severity::Error:
            return 1;
        case Severity::Warning:
            return 2;
        case Severity::Info:
            return 3;
    }
    return 1;
}

bool isIdentifierChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '$';
}

/// start 是 offset 換算的位置；end 是同一行往後吃完識別字字元的位置
/// （設計稿 08 §2.2）。識別字字元不含換行，所以不必額外判斷「同一行」。
LspRange rangeFor(std::string_view text, size_t offset) {
    LspRange range;
    range.start = offsetToUtf16Position(text, offset);
    size_t end = offset;
    while (end < text.size() && isIdentifierChar(text[end]))
        ++end;
    range.end = offsetToUtf16Position(text, end);
    return range;
}

} // namespace

std::optional<std::string> pathToUri(const std::filesystem::path& path) {
    const std::string& native = path.native();
    if (native.empty() || native.front() != '/')
        return std::nullopt;
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string uri = "file://";
    for (unsigned char c : native) {
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                          c == '~' || c == '/';
        if (unreserved) {
            uri += char(c);
        } else {
            uri += '%';
            uri += kHex[c >> 4];
            uri += kHex[c & 0xF];
        }
    }
    return uri;
}

LspDiagnosticsByUri snapshotLspDiagnostics(std::span<const Diagnostic> diags,
                                           const slang::SourceManager& sm,
                                           const std::map<std::string, std::string>& uriByPath) {
    LspDiagnosticsByUri result;
    for (const Diagnostic& diag : diags) {
        if (!diag.location.valid())
            continue;

        auto buffer = diag.location.buffer();
        std::string key = weaklyCanonicalAbsolute(sm.getFullPath(buffer));
        auto uriIt = uriByPath.find(key);
        if (uriIt == uriByPath.end())
            continue; // 不是開啟中的文件（include 進來的檔案、.darkfield.json 裡的檔案）

        LspDiagnostic lspDiag;
        lspDiag.code = diag.code;
        lspDiag.severity = severityToLsp(diag.severity);
        lspDiag.message = diag.message;
        lspDiag.range = rangeFor(sm.getSourceText(buffer), diag.location.offset());
        for (const RelatedLocation& rel : diag.related) {
            if (!rel.location.valid())
                continue;
            auto relBuffer = rel.location.buffer();
            std::filesystem::path relPath =
                weaklyCanonicalAbsolute(sm.getFullPath(relBuffer));
            std::string relUri;
            if (auto it = uriByPath.find(relPath.string()); it != uriByPath.end()) {
                relUri = it->second;
            } else if (auto converted = pathToUri(relPath)) {
                relUri = std::move(*converted);
            } else {
                continue; // 轉不出 URI：只丟這一筆 related，診斷保留
            }
            LspRelated lspRel;
            lspRel.uri = std::move(relUri);
            lspRel.range = rangeFor(sm.getSourceText(relBuffer), rel.location.offset());
            lspRel.message = rel.message;
            // 同一檔案有多個 BufferID（include 又當根檔案）時同一處會出現兩次。
            if (std::find_if(lspDiag.related.begin(), lspDiag.related.end(),
                             [&](const LspRelated& r) {
                                 return r.uri == lspRel.uri && r.range == lspRel.range;
                             }) == lspDiag.related.end())
                lspDiag.related.push_back(std::move(lspRel));
        }
        result[uriIt->second].push_back(std::move(lspDiag));
    }
    return result;
}

nlohmann::json toLspJson(const LspDiagnostic& diagnostic) {
    nlohmann::json j{
        {"range",
         {{"start",
           {{"line", diagnostic.range.start.line}, {"character", diagnostic.range.start.character}}},
          {"end",
           {{"line", diagnostic.range.end.line}, {"character", diagnostic.range.end.character}}}}},
        {"severity", diagnostic.severity},
        {"code", diagnostic.code},
        {"source", "darkfield"},
        {"message", diagnostic.message},
    };
    if (!diagnostic.related.empty()) {
        nlohmann::json related = nlohmann::json::array();
        for (const LspRelated& rel : diagnostic.related) {
            related.push_back(nlohmann::json{
                {"location",
                 {{"uri", rel.uri},
                  {"range",
                   {{"start",
                     {{"line", rel.range.start.line}, {"character", rel.range.start.character}}},
                    {"end",
                     {{"line", rel.range.end.line}, {"character", rel.range.end.character}}}}}}},
                {"message", rel.message},
            });
        }
        j["relatedInformation"] = std::move(related);
    }
    return j;
}

} // namespace darkfield
