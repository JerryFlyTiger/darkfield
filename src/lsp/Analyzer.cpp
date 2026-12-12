#include "lsp/Analyzer.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "slang/ast/Compilation.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/diagnostics/PreprocessorDiags.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceLocation.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

#include "analysis/CheckRegistry.h"
#include "analysis/DiagnosticDedup.h"
#include "analysis/Suppression.h"
#include "lsp/CompletionSite.h"
#include "lsp/DocumentMessages.h"
#include "lsp/ConfigDbCompletion.h"
#include "lsp/LspDiagnostics.h"
#include "lsp/Utf16.h"
#include "model/ConfigDbCollector.h"
#include "model/FileNames.h"

namespace darkfield {

namespace {

using json = nlohmann::ordered_json;

int hexValue(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/// assignText 的名稱用這個形式。slang 把 assignText 給的名稱記成該 buffer 的 fullPath，
/// 所以 getFullPath(buffer) 對得回 openFiles 的鍵。
/// §3.3 的同檔補回 2026-11-18 起比的是 index 的 realPath（getFullPath）。
/// index 的 file 欄位（resolveAbsoluteFileName 的形式，model/FileNames.h）跟著 `line 走，
/// 不再拿來和這個名稱比對。
/// 先 weakly_canonical：slang 的 cacheBuffer 用 fs::proximate 算檔名，會解開 symlink
/// （third_party/slang/source/text/SourceManager.cpp:700）。這裡不解開的話，
/// 路徑經過 symlink 時（macOS 的 /var → /private/var）兩邊永遠對不上。
std::string normalName(const std::filesystem::path& path) {
    return weaklyCanonicalAbsolute(path);
}

json response(const json& id, json result) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json notMine() {
    return json{{"kind", "notMine"}, {"items", json::array()}};
}

std::optional<Utf16Position> positionOf(const json& j) {
    if (!j.is_object())
        return std::nullopt;
    auto line = j.find("line");
    auto character = j.find("character");
    if (line == j.end() || character == j.end() || !line->is_number_unsigned() ||
        !character->is_number_unsigned())
        return std::nullopt;
    return Utf16Position{line->get<uint32_t>(), character->get<uint32_t>()};
}

json positionJson(Utf16Position p) {
    return json{{"line", p.line}, {"character", p.character}};
}

std::optional<std::string> stringField(const json& j, const char* key) {
    if (!j.is_object())
        return std::nullopt;
    auto it = j.find(key);
    if (it == j.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

// 方案 c 的白名單（docs/log/2026-10-15.md）：這類 error 不會把後面的 token 吞掉，
// 這一輪算出的 entries 與診斷就是看得到的內容的真實結果，不必補回也不必凍結。
// 每加一碼，都要有「它不吞 token」的實測測試，格式比照測試
// 「Analyzer: 白名單前提——CouldNotOpenIncludeFile 不吞 token，拿掉那行 include 的 token 序列完全相同」
// （tests/AnalyzerTests.cpp）。沒有實測的碼不准加。
// UnknownDirective 不進這個只看碼的函式，收窄後才放行（docs/log/2026-10-20.md 第 3 節「最終規格」）：
// 對應的 MacroUsageSyntax 沒吃引數，或 `(`、`)` 與巨集名同 buffer 且不是展開位置，才算不吞 token。
// 白名單同時決定基準（include 的 couldNotOpen 份數、macro 述語的 R 有效使用份數與 K 未知巨集名）能不能更新：
// 樹裡有白名單外 error，三者的收集都不完整。
// 依據：測試「slang 行為紀錄——UnknownDirective 在巨集本體或 include 檔結尾時，會吞掉使用處後面的 (…)」
// 與「探針——吃了引數的未知巨集…」。找不到對應的 MacroUsageSyntax 算吞噬型。
// 已知缺口：`timescale／`undef 運算元前的未知巨集走樹找不到，走 broken，方向安全。
bool isNonSwallowingError(slang::DiagCode code) {
    return code == slang::diag::CouldNotOpenIncludeFile;
}

// UnknownDirective 分格（docs/log/2026-10-20.md 第 3 節實作順序第 2 步、docs/log/2026-10-23.md 接手點 2b）。
// 格依序、互斥；白名單與計數共用這一個分類。放行 = PassNoArgs、PassSameBuffer，其餘都是吞噬型。
// NotFound 不在 classifyUnknownMacro 裡判（查不到 MacroUsageSyntax 才會發生，由查表的地方決定）。
enum class UnknownCell : size_t {
    NotFound,        // 找不到對應的 MacroUsageSyntax
    Blocked,         // 不是展開位置，( 或 ) 不同 buffer：正確擋下
    CrossBuffer,     // 展開位置，( 不同 buffer
    Indistinguishable, // 展開位置，( 同 buffer、) 不同 buffer
    Body,            // 展開位置，( 與 ) 同 buffer，!isMacroArgLoc
    Arg,             // 展開位置，( 與 ) 同 buffer，isMacroArgLoc
    PassNoArgs,      // 沒吃引數：放行
    PassSameBuffer,  // 不是展開位置，( 與 ) 同 buffer：放行
    Count
};

bool unknownCellPasses(UnknownCell cell) {
    return cell == UnknownCell::PassNoArgs || cell == UnknownCell::PassSameBuffer;
}

UnknownCell classifyUnknownMacro(const slang::syntax::MacroUsageSyntax& mu, const slang::SourceManager& sm) {
    if (mu.args == nullptr)
        return UnknownCell::PassNoArgs;
    auto buf = mu.directive.location().buffer();
    bool openSame = mu.args->openParen.location().buffer() == buf;
    bool closeSame = mu.args->closeParen.location().buffer() == buf;
    if (!sm.isMacroLoc(mu.directive.location()))
        return openSame && closeSame ? UnknownCell::PassSameBuffer : UnknownCell::Blocked;
    if (!openSame)
        return UnknownCell::CrossBuffer;
    if (!closeSame)
        return UnknownCell::Indistinguishable;
    return sm.isMacroArgLoc(mu.directive.location()) ? UnknownCell::Arg : UnknownCell::Body;
}

// 走一棵樹，收每個 MacroUsage 的 directive 位置 → 格。SkippedTokens 要對每個 token 下探
// （docs/log/2026-10-20.md 第 3 節），EndOfFile 的 trivia 也會走到。
// 走不到的：TriviaKind::SkippedSyntax（現行 slang 沒有建立點），以及指令節點內部的 token
// （例如 `timescale 的運算元）。這兩類的 UnknownDirective 查不到 → 算吞噬型，方向安全；升級 slang 時要重查。
struct MacroUsageCollector : slang::syntax::SyntaxVisitor<MacroUsageCollector> {
    const slang::SourceManager* sm = nullptr;
    std::map<slang::SourceLocation, UnknownCell> cells;
    void visitToken(slang::parsing::Token token) {
        for (const slang::parsing::Trivia& t : token.trivia()) {
            if (t.kind == slang::parsing::TriviaKind::SkippedTokens) {
                for (slang::parsing::Token skipped : t.getSkippedTokens())
                    visitToken(skipped);
                continue;
            }
            if (t.kind != slang::parsing::TriviaKind::Directive)
                continue;
            auto* node = t.syntax();
            if (node->kind != slang::syntax::SyntaxKind::MacroUsage)
                continue;
            auto& mu = node->as<slang::syntax::MacroUsageSyntax>();
            cells[mu.directive.location()] = classifyUnknownMacro(mu, *sm);
        }
    }
};

} // namespace

std::optional<std::filesystem::path> uriToPath(std::string_view uri) {
    constexpr std::string_view kScheme = "file://";
    if (!uri.starts_with(kScheme))
        return std::nullopt;
    std::string_view rest = uri.substr(kScheme.size());
    // RFC 8089 §2：authority 為空或 localhost 都是本機檔案。host 不分大小寫（RFC 3986 §3.2.2）。
    constexpr std::string_view kLocalhost = "localhost";
    if (rest.size() > kLocalhost.size() && rest[kLocalhost.size()] == '/' &&
        std::equal(kLocalhost.begin(), kLocalhost.end(), rest.begin(), [](char a, char b) {
            return a == (b >= 'A' && b <= 'Z' ? char(b - 'A' + 'a') : b);
        }))
        rest.remove_prefix(kLocalhost.size());
    if (!rest.starts_with('/'))
        return std::nullopt; // file://host/... 不是本機檔案
    std::string decoded;
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] != '%') {
            decoded += rest[i];
            continue;
        }
        if (i + 2 >= rest.size())
            return std::nullopt;
        int hi = hexValue(rest[i + 1]);
        int lo = hexValue(rest[i + 2]);
        if (hi < 0 || lo < 0)
            return std::nullopt;
        decoded += char(hi * 16 + lo);
        i += 2;
    }
    return std::filesystem::path(decoded);
}

std::variant<std::nullopt_t, CompileInput, std::string> readProjectConfig(
    const std::filesystem::path& root) {
    std::filesystem::path path = root / ".darkfield.json";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
        return std::nullopt;

    std::ifstream in(path, std::ios::binary);
    if (!in)
        return "讀不到 " + path.string();
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object())
        return path.string() + " 不是合法的 JSON 物件";

    CompileInput input;
    auto strings = [&](const char* key, std::vector<std::string>& out) -> std::optional<std::string> {
        auto it = j.find(key);
        if (it == j.end())
            return std::nullopt;
        if (!it->is_array())
            return std::string(key) + " 必須是字串陣列";
        for (const json& v : *it) {
            if (!v.is_string())
                return std::string(key) + " 必須是字串陣列";
            out.push_back(v.get<std::string>());
        }
        return std::nullopt;
    };
    auto paths = [&](const char* key,
                     std::vector<std::filesystem::path>& out) -> std::optional<std::string> {
        std::vector<std::string> raw;
        if (auto error = strings(key, raw))
            return error;
        for (const std::string& p : raw) {
            std::filesystem::path fp(p);
            out.push_back(fp.is_absolute() ? fp : root / fp);
        }
        return std::nullopt;
    };
    if (auto e = paths("files", input.files))
        return *e;
    if (auto e = paths("libraryFiles", input.libraryFiles))
        return *e;
    if (auto e = paths("includeDirs", input.includeDirs))
        return *e;
    if (auto e = strings("defines", input.defines))
        return *e;
    // disabledChecks 型別不對時忽略這個欄位，不回錯——與其他欄位不同：
    // 設計稿 09 §3.2 只要求「本里程碑解析並保存」，不值得為了一個抑制設定
    // 讓整份 .darkfield.json 判成格式錯誤、連 files/includeDirs 都不能用。
    if (auto it = j.find("disabledChecks"); it != j.end() && it->is_array()) {
        bool allStrings = std::all_of(it->begin(), it->end(),
                                       [](const json& v) { return v.is_string(); });
        if (allStrings) {
            for (const json& v : *it)
                input.disabledChecks.push_back(v.get<std::string>());
        }
    }
    return input;
}

std::vector<std::string> Analyzer::handle(std::string_view body) {
    std::vector<std::string> out;
    json msg = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (msg.is_discarded() || !msg.is_object())
        return out;
    auto methodIt = msg.find("method");
    if (methodIt == msg.end() || !methodIt->is_string())
        return out; // 回應或怪東西：分析程序不發請求，忽略
    std::string method = methodIt->get<std::string>();
    auto idIt = msg.find("id");
    bool isRequest = idIt != msg.end() && (idIt->is_number() || idIt->is_string());
    json id = isRequest ? *idIt : json();
    json params = msg.value("params", json());

    try {
        if (method == "df/complete") {
            if (isRequest)
                out.push_back(handleComplete(id.dump(), params.dump()));
            return out;
        }

        if (method == "df/initialize") {
            std::optional<std::filesystem::path> root;
            if (auto uri = stringField(params, "rootUri"))
                root = uriToPath(*uri);
            if (!root && params.is_object() && params.contains("workspaceFolders") &&
                params["workspaceFolders"].is_array() && !params["workspaceFolders"].empty()) {
                if (auto uri = stringField(params["workspaceFolders"][0], "uri"))
                    root = uriToPath(*uri);
            }
            if (!root) {
                if (auto p = stringField(params, "rootPath"))
                    root = std::filesystem::path(*p);
            }
            {
                std::lock_guard lock(docsMutex_);
                root_ = root;
                config_.reset();
                configError_.clear();
                if (root) {
                    auto config = readProjectConfig(*root);
                    if (auto* input = std::get_if<CompileInput>(&config))
                        config_ = *input;
                    else if (auto* error = std::get_if<std::string>(&config))
                        configError_ = *error;
                }
                ++generation_;
            }
            if (isRequest)
                out.push_back(response(id, json::object()).dump());
            return out;
        }

        // 文件通知：解讀與轉送程序的 Router 共用（DocumentMessages.h）。
        std::optional<DocumentNotification> kind;
        if (method == "df/didOpen")
            kind = DocumentNotification::DidOpen;
        else if (method == "df/didChange")
            kind = DocumentNotification::DidChange;
        else if (method == "df/didClose")
            kind = DocumentNotification::DidClose;
        if (kind) {
            std::lock_guard lock(docsMutex_);
            const bool applied = applyDocumentNotification(documents_, *kind, params);
            if (applied)
                ++generation_;
            if (*kind == DocumentNotification::DidOpen && applied) {
                // 分析程序重啟後 lspDiagsSent_ 是空的：重啟前送出過的診斷，新程序不知道，
                // 第一次編譯若算出空清單，會被當成「和上次送的一樣」而不推，代理端（Router D4）
                // 就清不掉 client 上的舊診斷。記下 uri 與套用後的 generation_，
                // takeChangedDiagnostics() 等到涵蓋它的那次成功編譯之後才強制回報。
                json textDocument = params.is_object() ? params.value("textDocument", json()) : json();
                if (auto uri = stringField(textDocument, "uri")) {
                    std::lock_guard indexLock(indexMutex_);
                    pendingOpenDiagnostics_[*uri] = generation_;
                }
            }
            if (*kind == DocumentNotification::DidClose) {
                // §2.4：didClose 時把該 URI 從 lspDiags_、lspDiagsSent_ 兩個 map 拿掉，
                // 並排進「要推一次空清單」的集合——不等下一次 recompile()，讓分析程序
                // 單獨測得到（代理端的 Router 也會清，見設計稿 08 §4.2 D6）。
                json textDocument = params.is_object() ? params.value("textDocument", json()) : json();
                if (auto uri = stringField(textDocument, "uri")) {
                    std::lock_guard indexLock(indexMutex_);
                    lspDiags_.erase(*uri);
                    lspDiagsSent_.erase(*uri);
                    pendingEmptyDiagnostics_.insert(*uri);
                    pendingOpenDiagnostics_.erase(*uri);
                }
            }
            return out;
        }

        if (isRequest) {
            out.push_back(json{{"jsonrpc", "2.0"},
                               {"id", id},
                               {"error", {{"code", -32601}, {"message", "method not found: " + method}}}}
                              .dump());
        }
    }
    catch (const std::exception& e) {
        // §4：分析程序丟例外 → 該請求回 notMine，程序繼續。
        out.clear();
        if (isRequest)
            out.push_back(response(id, notMine()).dump());
    }
    return out;
}

std::string Analyzer::handleComplete(const std::string& idJson, const std::string& paramsJson) {
    json id = json::parse(idJson);
    json params = json::parse(paramsJson);
    auto uri = stringField(params, "uri");
    auto position = positionOf(params.is_object() ? params.value("position", json()) : json());
    if (!uri || !position)
        return response(id, notMine()).dump();

    std::string text;
    {
        std::lock_guard lock(docsMutex_);
        const Document* doc = documents_.find(*uri);
        if (!doc)
            return response(id, notMine()).dump();
        text = doc->text;
    }

    size_t offset = utf16PositionToOffset(text, *position);
    CompletionSite site = classifyCompletionSite(text, offset);
    if (site.kind == CompletionSiteKind::None)
        return response(id, notMine()).dump();

    std::vector<CompletionCandidate> candidates;
    bool incomplete = false;
    {
        std::lock_guard lock(indexMutex_);
        candidates = completeConfigDb(site, index_);
        incomplete = !firstCompileDone_;
    }

    json range{{"start", positionJson(offsetToUtf16Position(text, site.replaceBegin))},
               {"end", positionJson(offsetToUtf16Position(text, site.replaceEnd))}};
    bool field = site.kind == CompletionSiteKind::FieldName;
    json items = json::array();
    for (size_t i = 0; i < candidates.size(); ++i) {
        const CompletionCandidate& c = candidates[i];
        char sortText[24];
        std::snprintf(sortText, sizeof(sortText), "%06zu", i);
        // 欄位帶齊：merge 時代理保留 slang 的 CompletionList，它的 itemDefaults 會套到
        // 沒帶這些欄位的 item 上（backlog「LSP 語意補全」開工前提 8）。
        items.push_back(json{{"label", c.label},
                             {"kind", field ? 12 : 7}, // CompletionItemKind.Value / Class
                             {"detail", c.detail},
                             {"sortText", sortText},
                             {"filterText", c.label},
                             {"insertTextFormat", 1}, // PlainText
                             {"insertTextMode", 1},   // asIs
                             {"commitCharacters", json::array()},
                             // RTLume 用 data.darkfield 分辨補全項目的來源；值必須是 boolean true。
                             {"data", {{"darkfield", true}}},
                             {"textEdit", {{"range", range}, {"newText", c.label}}}});
    }
    if (field && incomplete && items.empty())
        // VS Code（completionModel.ts:105）判斷 provider 是否 incomplete 的條件是
        // items.length > 0 && items[0].container.incomplete：空清單帶 isIncomplete 會被忽略，
        // 打字不會重問（P6 e2e）。field 位置空窗期間用一個佔位項目頂著，讓 isIncomplete 生效；
        // 選到它時文字原樣不動：範圍是字串開頭到游標，newText 是那一段（typedPrefix）。
        // 範圍不能用 replaceEnd（字串結尾）：游標在字串中間時會刪掉游標右邊的字（P6 第二輪冷讀 #1）。
        // merge 位置有 slang 自己的候選頂著，不需要佔位。
        items.push_back(json{{"label", "Darkfield：索引建立中…"},
                             {"kind", 1}, // Text
                             {"detail", "第一次分析完成後會自動補上"},
                             {"sortText", "000000"},
                             {"filterText", site.typedPrefix},
                             {"insertTextFormat", 1},
                             {"insertTextMode", 1},
                             {"commitCharacters", json::array()},
                             {"data", {{"darkfield", true}}}, // 來源標記，同上
                             {"textEdit",
                              {{"range",
                                {{"start", range["start"]},
                                 {"end", positionJson(offsetToUtf16Position(text, offset))}}},
                               {"newText", site.typedPrefix}}}});
    json result{{"kind", field ? "replace" : "merge"}, {"items", items}};
    if (incomplete)
        // 第一次 recompile() 還沒完成過：index_ 是空的，跟「真的沒有鍵」分不出來，
        // 讓代理帶 isIncomplete 給編輯器，之後打字才會再問一次（P6 e2e）。
        result["incomplete"] = true;
    return response(id, result).dump();
}

bool Analyzer::dirty() const {
    std::lock_guard lock(docsMutex_);
    return generation_ != compiledGeneration_;
}

uint64_t Analyzer::changeCount() const {
    std::lock_guard lock(docsMutex_);
    return generation_;
}

std::optional<std::string> Analyzer::unknownDirectiveCellsLine() const {
    size_t total = 0;
    for (size_t n : unknownCellCounts_)
        total += n;
    if (total == 0)
        return std::nullopt;
    // 格式逐字固定，給 2c 的語料腳本抓（docs/log/2026-10-30.md 接手點）；順序同 UnknownCell。
    static constexpr const char* kNames[] = {"找不到",   "正確擋下", "跨buffer展開", "無法分辨",
                                             "本體類",   "引數類",   "放行沒吃引數", "放行同buffer"};
    // 成員陣列、enum、名稱表三處各寫一次，數量必須一致。
    static_assert(std::tuple_size_v<decltype(unknownCellCounts_)> == static_cast<size_t>(UnknownCell::Count));
    static_assert(std::size(kNames) == static_cast<size_t>(UnknownCell::Count));
    static_assert(static_cast<size_t>(UnknownCell::Count) == 8);
    std::string line = "UnknownDirective 分格：";
    for (size_t i = 0; i < unknownCellCounts_.size(); ++i) {
        if (i > 0)
            line += ' ';
        line += std::string(kNames[i]) + "=" + std::to_string(unknownCellCounts_[i]);
    }
    return line;
}

std::optional<std::string> Analyzer::emptyIndexHint() const {
    bool hasConfig;
    {
        std::lock_guard lock(docsMutex_);
        hasConfig = config_.has_value();
    }
    std::lock_guard lock(indexMutex_);
    if (!hasConfig || !index_.entries.empty())
        return std::nullopt;
    return "一筆 config_db 鍵都沒有：.darkfield.json 模式不會自動加 uvm-core，確認它已列在 "
           "libraryFiles 與 includeDirs";
}

std::string Analyzer::configError() const {
    std::lock_guard lock(docsMutex_);
    return configError_;
}

ConfigDbKeyIndex Analyzer::indexSnapshot() const {
    std::lock_guard lock(indexMutex_);
    return index_;
}

void Analyzer::recompile() {
    // 第一次 recompile() 一旦「結束」就解除 incomplete／佔位項目，不論成功或丟例外
    // （analyzer_main.cpp 的編譯執行緒 catch 住只 log，不會再重試出一個乾淨的第一次）。
    // 用 RAII 讓例外路徑也走得到，寫入仍在 indexMutex_ 保護下。
    struct FirstCompileDoneGuard {
        Analyzer& self;
        ~FirstCompileDoneGuard() {
            std::lock_guard lock(self.indexMutex_);
            self.firstCompileDone_ = true;
        }
    } markFirstCompileDone{*this};

    unknownCellCounts_.fill(0); // 每次 recompile 歸零（2b 分格計數）

    // 1. 在鎖內拍快照，編譯時不持有鎖（handle 可以同時處理補全）。
    std::map<std::string, std::string> openFiles;      // normalName → 文字
    std::map<std::string, std::string> uriByPath;      // normalName → 原始 uri（LSP 診斷用，設計稿 08 §2.2）
    std::optional<CompileInput> config;
    uint64_t generation;
    {
        std::lock_guard lock(docsMutex_);
        for (const std::string& uri : documents_.uris()) {
            if (auto path = uriToPath(uri)) {
                std::string name = normalName(*path);
                openFiles[name] = documents_.find(uri)->text;
                uriByPath[name] = uri;
            }
        }
        config = config_;
        generation = generation_;
    }

    if (options_.beforeCompile)
        options_.beforeCompile();

    // 2. 編譯。
    slang::SourceManager sourceManager;
    slang::SourceLibrary library{"library", 0};
    slang::parsing::PreprocessorOptions ppOptions;
    if (config) {
        for (const auto& dir : config->includeDirs)
            ppOptions.additionalIncludePaths.push_back(dir);
        ppOptions.predefines = config->defines;
    }
    else if (options_.uvmSourceDir) {
        ppOptions.additionalIncludePaths.push_back(*options_.uvmSourceDir);
    }
    slang::Bag bag;
    bag.set(ppOptions);
    slang::ast::Compilation compilation(bag);
    std::vector<std::shared_ptr<slang::syntax::SyntaxTree>> trees;

    // 以 BufferID 快取：同一輪編譯內同一緩衝區的路徑不變，macro 述語的 R、K 與 include 都會反覆查。
    // 生命週期就是這一輪編譯（區域變數）。
    std::unordered_map<uint32_t, std::string> fullPathCache;
    auto normalFullPath = [&](slang::BufferID id) {
        auto [it, inserted] = fullPathCache.try_emplace(id.getId());
        if (inserted) {
            std::string path = sourceManager.getFullPath(id).string();
            it->second = path.empty() ? path : resolveAbsoluteFileName(path);
        }
        return it->second;
    };
    // 與 trees 一一對應：這棵樹的根檔案。用 getFullPath，不用 getFileName：根檔案第一行就是 `line 時
    // getFileName(buffer, 0) 回的是 `line 給的名字，對不上 openFiles 與 uriByPath 的鍵。
    std::vector<std::string> treeFiles;
    std::vector<std::string> treeRootKeys; // 與 trees 一一對應：include 基準的鍵（getFullPath，不受 `line 影響）
    auto addBuffer = [&](slang::SourceBuffer buffer) {
        auto tree = slang::syntax::SyntaxTree::fromBuffer(buffer, sourceManager, bag);
        compilation.addSyntaxTree(tree);
        trees.push_back(tree);
        treeFiles.push_back(normalFullPath(buffer.id));
        treeRootKeys.push_back(normalFullPath(buffer.id));
    };
    struct Root {
        std::filesystem::path path;
        std::string name; // normalName(path)
        const slang::SourceLibrary* lib;
    };
    std::vector<Root> roots;
    auto addRoot = [&](const std::filesystem::path& path, const slang::SourceLibrary* lib) {
        roots.push_back({path, normalName(path), lib});
    };
    if (config) {
        for (const auto& f : config->files)
            addRoot(f, nullptr);
        for (const auto& f : config->libraryFiles)
            addRoot(f, &library);
    }
    else {
        // uvmSourceDir 底下的開啟檔案一律不當根檔案（docs/design/05-lsp-proxy.md；
        // backlog「開著 uvmSourceDir 底下的檔案時編兩份」，2026-10-06 include-open-files 第二輪冷讀 #5；
        // 涵蓋冷讀第一輪 F3 的 uvm_pkg.sv）。它們若被 uvm_pkg.sv include，下面的預先 assign
        // 讓 include 拿到編輯器裡的文字，來源是函式庫；沒被 include 到的不會被編進去（已接受的取捨）。
        // 前綴比對以路徑分量進行，/x/uvm 不會誤判 /x/uvm2/...。
        std::filesystem::path uvmDir;
        if (options_.uvmSourceDir)
            uvmDir = normalName(*options_.uvmSourceDir);
        auto underUvmDir = [&](const std::string& name) {
            if (uvmDir.empty())
                return false;
            auto rel = std::filesystem::path(name).lexically_relative(uvmDir);
            return !rel.empty() && *rel.begin() != "..";
        };
        for (const auto& [name, text] : openFiles)
            if (!underUvmDir(name))
                roots.push_back({name, name, nullptr});
        if (options_.uvmSourceDir)
            addRoot(*options_.uvmSourceDir / "uvm_pkg.sv", &library);
    }

    // 所有開啟的檔案在 parse 任何根檔案之前先 assign：
    // - 只被 include 的開啟檔案，include 時命中快取，拿到編輯器裡的文字。
    // - slang 的 assignBuffer 不准同一路徑 assign 兩次（SourceManager.cpp:436-445）。
    //   先 assign 就不會有「已被前面的根檔案 include 讀進快取，才輪到它 assign」而丟例外。
    // 鍵是 normalName，與 openCached 查快取用的 weakly_canonical 路徑相同，include 才命中。
    // library 給它第一次當根檔案時的那個（files 先於 libraryFiles）。只被 include 時用不到這份 buffer：
    // openCached 命中快取時另建一筆 buffer，library 跟 includer。
    std::map<std::string, slang::SourceBuffer> openBuffers; // 還沒當過根檔案的
    for (const auto& [name, text] : openFiles) {
        auto root = std::find_if(roots.begin(), roots.end(),
                                 [&](const Root& r) { return r.name == name; });
        const slang::SourceLibrary* lib = root != roots.end() ? root->lib : nullptr;
        openBuffers.emplace(name, sourceManager.assignText(name, text, {}, lib));
    }

    for (const Root& root : roots) {
        // 開啟的根檔案第一次直接用預先 assign 的 buffer，不經 readSource：
        // normalName 在 weakly_canonical 出錯時退回原路徑，openCached 同樣情況回 error，根檔案會消失。
        if (auto open = openBuffers.find(root.name); open != openBuffers.end()) {
            addBuffer(open->second);
            openBuffers.erase(open);
            continue;
        }
        // 同一個開啟檔案第二次當根檔案（同時列在 files 與 libraryFiles）也走這裡，命中快取，
        // 與沒開啟時一樣各讀一次。
        if (auto buffer = sourceManager.readSource(root.path, root.lib))
            addBuffer(*buffer); // 讀不到的檔案略過：補全只能盡量給
    }

    auto accesses = collectConfigDbAccesses(compilation);
    ConfigDbKeyIndex fresh = buildConfigDbKeyIndex(accesses, sourceManager);

    // §2.1：跑登記表裡的檢查，換成 LSP 診斷。
    CheckRegistry registry;
    registerFreeChecks(registry);
    std::vector<Diagnostic> checkDiagnostics = registry.runAll(accesses);
    // 抑制機制（設計稿 09 §3.2、08 §7）：`.darkfield.json` 的 disabledChecks，沒有設定檔時為空。
    SuppressionConfig suppressionConfig{
        /*disabledCodes=*/config ? config->disabledChecks : std::vector<std::string>{}};
    checkDiagnostics = applySuppressions(std::move(checkDiagnostics), sourceManager, suppressionConfig);
    // 決策 71：include 又當根檔案時兩個 BufferID 看到同一個呼叫，出口去重（ignore 已先套用）。
    checkDiagnostics = dedupeDiagnostics(std::move(checkDiagnostics), sourceManager);
    LspDiagnosticsByUri freshLsp = snapshotLspDiagnostics(checkDiagnostics, sourceManager, uriByPath);

    // 有語法錯誤的已開啟文件（打到一半），方案 c（docs/log/2026-10-15.md）。一個集合 broken，
    // 同時用於 §3.3 entries 補回與 §2.3 診斷凍結。規則：
    // 一棵樹裡只要有任何一筆 error（isError 且位置有效）不在白名單（isNonSwallowingError，
    // UnknownDirective 另看收窄規則：沒吃引數或括號同 buffer 且非展開位置才放行，找不到算吞噬型），
    // 而且樹裡有開啟的檔案（根檔案或任何一層 include），就把根檔案和樹裡所有開啟的檔案放進 broken，
    // 不看錯誤落在哪。理由：
    // - 錯誤不一定落在開啟的檔案：未結尾的巨集引數會把 includer 其餘部分吞成引數，錯誤只落在
    //   includer 的檔尾，開啟的 include 檔自己沒有錯誤，它被吞掉的 entries 卻補不回來
    //   （第三輪冷讀 #1、第六輪 #1）。
    // - 錯誤在 include 進來的檔案時，被吞掉的是外層檔案的 entries（P4 第一輪冷讀 #2a）。
    // - 根檔案沒開啟也要算：只開啟被 include 的檔案、它打到一半時，吞掉的是 includer 的 entries
    //   （include-open-files 冷讀第一輪 F1）。
    // - 不用「錯誤落在哪、沿 include 鏈往上」推哪些檔案被吞：條件編譯堆疊整個預處理器共用，
    //   略過會跨 include 邊界，`W(1 的錯誤也可能只落在 includer（F1、F2 實測，見 docs/log/2026-10-14.md）。
    //   未知的錯誤一律保守。
    // 樹裡的 error 全在白名單內（例如磁碟上 include 不存在的檔案），或沒有 error：這棵樹不補回也不凍結。
    // 例外：include 轉換中（草案一，docs/log/2026-10-18.md §4）——某個 includer 的某個檔名份數比基準
    // 少，而且同一個 includer 讀不到的指令數比基準多（`include "inc.svh" 打到一半變 "inc.sv"，
    // inc.svh 的 set 暫時消失）。這種樹照吞 token 錯誤處理（補回、凍結）。基準只在樹沒有白名單外
    // error、也不在轉換中的那一輪整份取代；轉換中但樹裡沒有開啟的檔案也照常取代（F5）。
    // 草案二加第二個述語（macro 述語，docs/log/2026-10-20.md 第 3 節）：某個 includer 的某個有效巨集
    // 使用份數比基準少，而且同一個 includer 出現基準沒有的未知巨集名稱（`uvm_info 打成 `uvm_inf）。
    // 兩個述語各自判，任一成立就算轉換中。
    // 樹裡沒有開啟的檔案，就是磁碟上的檔案壞了，不補。
    // 取捨：同一棵樹裡其他沒在打字的開啟檔案也會進 broken（entries 補回，真的刪掉的 set 仍被補回，
    // 診斷也凍結），見設計稿 08 §2.3 與 backlog。
    auto openFilesInTree = [&](size_t t) {
        std::vector<std::string> result;
        if (openFiles.count(treeFiles[t]))
            result.push_back(treeFiles[t]);
        for (const slang::parsing::IncludeMetadata& inc : trees[t]->getIncludeDirectives()) {
            if (!inc.buffer.id)
                continue;
            std::string name = normalFullPath(inc.buffer.id); // 同 treeFiles：不跟著 `line 走
            if (openFiles.count(name))
                result.push_back(std::move(name));
        }
        return result;
    };
    std::set<std::string> broken;
    std::map<std::string, std::map<std::string, IncluderCounts>> newBaselines;
    for (size_t t = 0; t < trees.size(); ++t) {
        bool hasSwallowingError = false;
        std::vector<const slang::Diagnostic*> couldNotOpen;
        // 只在樹裡真的有 UnknownDirective 時才走樹，第一次用到才建。
        std::optional<MacroUsageCollector> usages;
        // UnknownDirective 不 break：這棵樹的每一筆都要記格（2b 分格計數，docs/log/2026-10-23.md 接手點）。
        // 只有其他白名單外 error 才 break；那種樹的 UnknownDirective 不計入。
        bool otherError = false;
        bool blockedUnknown = false;
        // K 的原料：每一筆 UnknownDirective 的（位置，名稱）。只有這棵樹沒有吞噬型 error 時才用。
        std::vector<std::pair<slang::SourceLocation, std::string>> unknownNames;
        std::array<size_t, static_cast<size_t>(UnknownCell::Count)> treeCells{};
        for (const slang::Diagnostic& diag : trees[t]->diagnostics()) {
            if (diag.isError() && diag.location.valid() && diag.code == slang::diag::UnknownDirective) {
                if (!usages) {
                    usages.emplace();
                    usages->sm = &sourceManager;
                    trees[t]->root().visit(*usages);
                }
                auto found = usages->cells.find(diag.location);
                UnknownCell cell = found == usages->cells.end() ? UnknownCell::NotFound : found->second;
                ++treeCells[static_cast<size_t>(cell)];
                if (!unknownCellPasses(cell))
                    blockedUnknown = true; // 含找不到：算吞噬型
                // 名稱取 diag.args[0]（slang 報這筆用的是 directive.valueText()，含反引號，
                // Preprocessor_macros.cpp:374），與 R 的名稱同格式。
                if (!diag.args.empty())
                    if (const auto* name = std::get_if<std::string>(&diag.args[0]))
                        unknownNames.emplace_back(diag.location, *name);
                continue;
            }
            if (diag.isError() && diag.location.valid() && !isNonSwallowingError(diag.code)) {
                otherError = true;
                break;
            }
            if (diag.code == slang::diag::CouldNotOpenIncludeFile)
                couldNotOpen.push_back(&diag);
        }
        if (!otherError)
            for (size_t i = 0; i < treeCells.size(); ++i)
                unknownCellCounts_[i] += treeCells[i];
        hasSwallowingError = otherError || blockedUnknown;

        // 白名單外 error：couldNotOpen、R（有效巨集使用份數）、K（未知巨集名）的收集都不完整，
        // 不算 current、不判轉換，保留舊基準、走 broken 流程。
        // 樹裡沒有開啟的檔案就什麼都不做（current 不完整，基準不更新）。
        if (hasSwallowingError) {
            if (auto old = includeBaselines_.find(treeRootKeys[t]); old != includeBaselines_.end())
                newBaselines[treeRootKeys[t]] = old->second;
            std::vector<std::string> open = openFilesInTree(t);
            if (open.empty())
                continue;
            broken.insert(treeFiles[t]);
            broken.insert(open.begin(), open.end());
            continue;
        }

        // 這一輪每個 includer 的 include 檔名份數與 U。讀不讀得到看「有沒有一筆 CouldNotOpen 的位置等於這條指令的
        // 檔名 token」，不看 inc.buffer.id（#pragma once 的重複 include 也是無效 buffer）。
        // includer 的鍵：include、R、K 三者共用（macro 述語把三者按同一個 includer 對齊）。
        auto includerKey = [&](slang::SourceLocation loc) {
            return normalFullPath(sourceManager.getFullyOriginalLoc(loc).buffer());
        };
        std::map<std::string, IncluderCounts> current;
        // R：解析成功的頂層巨集使用（排除 `undef），名稱含反引號。
        for (const slang::parsing::MacroRefMetadata& ref : trees[t]->getMacroRefs()) {
            if (ref.syntax->kind != slang::syntax::SyntaxKind::MacroUsage)
                continue;
            const auto& mu = ref.syntax->as<slang::syntax::MacroUsageSyntax>();
            ++current[includerKey(mu.directive.location())].macros[std::string(mu.directive.valueText())];
        }
        for (const auto& [loc, name] : unknownNames)
            current[includerKey(loc)].unknownMacros.insert(name);
        for (const slang::parsing::IncludeMetadata& inc : trees[t]->getIncludeDirectives()) {
            auto& counts = current[includerKey(inc.syntax->directive.location())];
            ++counts.names[std::string(inc.path)];
            auto fileNameLoc = inc.syntax->fileName.location();
            if (std::any_of(couldNotOpen.begin(), couldNotOpen.end(),
                            [&](const slang::Diagnostic* d) { return d->location == fileNameLoc; }))
                ++counts.unreadable;
        }

        bool transitioning = false;
        auto base = includeBaselines_.find(treeRootKeys[t]);
        if (base != includeBaselines_.end()) {
            for (const auto& [includer, now] : current) {
                auto prev = base->second.find(includer);
                if (prev == base->second.end())
                    continue;
                // macro 述語：基準裡某個有效巨集名稱的份數比這一輪多，而且這一輪出現基準沒有的未知名稱。
                // 與 include 述語各自判（不看 unreadable），docs/log/2026-10-20.md 第 3 節「最終規格」。
                bool rDropped = false;
                for (const auto& [name, count] : prev->second.macros) {
                    auto it = now.macros.find(name);
                    if ((it == now.macros.end() ? 0 : it->second) < count) {
                        rDropped = true;
                        break;
                    }
                }
                if (rDropped)
                    for (const std::string& name : now.unknownMacros)
                        if (!prev->second.unknownMacros.count(name)) {
                            transitioning = true;
                            break;
                        }
                if (transitioning)
                    break;
                if (now.unreadable <= prev->second.unreadable)
                    continue;
                for (const auto& [name, count] : prev->second.names) {
                    auto it = now.names.find(name);
                    if ((it == now.names.end() ? 0 : it->second) < count) {
                        transitioning = true;
                        break;
                    }
                }
                if (transitioning)
                    break;
            }
        }

        // 轉換中但樹裡沒有開啟的檔案：沒有東西要凍結或補回，照常以 current 更新基準
        // （否則之後開啟該樹，第一輪會拿過期的基準判成轉換）。
        std::vector<std::string> open;
        if (transitioning) {
            open = openFilesInTree(t);
            if (open.empty())
                transitioning = false;
        }
        if (!transitioning) {
            newBaselines[treeRootKeys[t]] = std::move(current);
            continue;
        }
        // 轉換中：保留舊基準（這一輪沒出現的根不進 newBaselines，整份刪掉）。
        newBaselines[treeRootKeys[t]] = base->second;
        broken.insert(treeFiles[t]);
        broken.insert(open.begin(), open.end());
    }
    includeBaselines_ = std::move(newBaselines);

    // 3. §3.3 同檔補回：打到一半的文件，上一份 index 裡有、這一份沒有的 entries 補回來。
    //    以 (op, fieldName, resolvedTypeName) 的**份數**比對：同一次編輯可能新增一筆、
    //    又吞掉一筆（P4 第一輪冷讀 #2b）；同一個鍵 set 兩次、只吞掉一次時要補回那一次
    //    （第二輪 #1）。語法正確的文件不補：沒有就是真的刪了。
    //    代價：文件有語法錯誤期間，真的刪掉的 entry 也會留著，直到語法修好；補回的 entry
    //    的行號是編輯前的，補全 detail 顯示的行號可能過期（第二輪 #4）。同一個鍵有多筆時，
    //    只比份數、不比身分：依舊 index 的順序把前幾筆當成「還在」，補回的不一定是真正被吞掉
    //    的那一筆（第三輪 #1）。份數正確，只有 detail 的代表位置可能指錯；都是暫時的。
    //    broken 也可能是沒開啟的根檔案（它 include 的檔案有開啟的時），同樣只補它自己的 entries；
    //    同一棵樹裡開啟的 include 檔案都會進 broken（第六輪冷讀 #1）；沒開啟的 include 檔案不進，
    //    它們被吞掉的 entries 補不回來（讀碼結論）。
    {
        std::lock_guard lock(indexMutex_);
        auto key = [](const ConfigDbKeyEntry& e) {
            return std::make_tuple(e.op, e.fieldName, e.resolvedTypeName);
        };
        // 比 realPath（getFullPath），不比 file：file 是顯示用，跟著 `line 走，對不上 broken 裡的真實路徑。
        for (const std::string& file : broken) {
            std::map<std::tuple<ConfigDbOp, std::string, std::string>, int> present;
            for (const ConfigDbKeyEntry& e : fresh.entries)
                if (e.realPath == file)
                    ++present[key(e)];
            for (const ConfigDbKeyEntry& e : index_.entries) {
                if (e.realPath != file)
                    continue;
                if (int& n = present[key(e)]; n > 0)
                    --n; // 這一份在新的 index 裡還在
                else
                    fresh.entries.push_back(e);
            }
        }
        index_ = std::move(fresh);

        // §2.3：broken 的文件沿用上一輪算出的 Darkfield 診斷，不換成這一輪的——
        // parser 把打到一半的 get( 吞成怪東西，這一輪的檢查結果不可信。第一次就壞、
        // 沒有上一輪的文件，就是空的（erase 掉這一輪算出來的，不補上舊值）。
        for (const std::string& file : broken) {
            auto uriIt = uriByPath.find(file);
            if (uriIt == uriByPath.end())
                continue;
            const std::string& uri = uriIt->second;
            auto prevIt = lspDiags_.find(uri);
            freshLsp.erase(uri);
            if (prevIt != lspDiags_.end())
                freshLsp[uri] = prevIt->second;
        }
        lspDiags_ = std::move(freshLsp);
        lspGeneration_ = generation; // 這份 lspDiags_ 涵蓋到的文件版本（快照時讀的 generation_）
        // firstCompileDone_ 由函式開頭的 FirstCompileDoneGuard 在結束時設定（含例外路徑）。
    }
    {
        std::lock_guard lock(docsMutex_);
        compiledGeneration_ = generation;
    }
}

std::vector<std::pair<std::string, std::vector<LspDiagnostic>>> Analyzer::takeChangedDiagnostics() {
    std::lock_guard lock(indexMutex_);

    // 稀疏 map（沒有診斷的 uri 不出現），空向量代表清空。
    auto valueOf = [](const LspDiagnosticsByUri& m, const std::string& uri) -> std::vector<LspDiagnostic> {
        auto it = m.find(uri);
        return it == m.end() ? std::vector<LspDiagnostic>{} : it->second;
    };

    std::set<std::string> uris;
    for (const auto& [uri, _] : lspDiags_)
        uris.insert(uri);
    for (const auto& [uri, _] : lspDiagsSent_)
        uris.insert(uri);
    for (const std::string& uri : pendingEmptyDiagnostics_)
        uris.insert(uri);
    // didOpen 排入的：只有涵蓋該次 didOpen 的成功編譯之後才強制回報，否則留著等下一次。
    std::set<std::string> openDue;
    for (const auto& [uri, gen] : pendingOpenDiagnostics_)
        if (lspGeneration_ >= gen) {
            openDue.insert(uri);
            uris.insert(uri);
        }

    std::vector<std::pair<std::string, std::vector<LspDiagnostic>>> changed;
    for (const std::string& uri : uris) {
        std::vector<LspDiagnostic> current = valueOf(lspDiags_, uri);
        bool forcedEmpty = pendingEmptyDiagnostics_.count(uri) > 0 || openDue.count(uri) > 0;
        if (!forcedEmpty && current == valueOf(lspDiagsSent_, uri))
            continue;
        changed.emplace_back(uri, current);
    }

    for (const auto& [uri, diags] : changed) {
        if (diags.empty())
            lspDiagsSent_.erase(uri);
        else
            lspDiagsSent_[uri] = diags;
    }
    pendingEmptyDiagnostics_.clear();
    for (const std::string& uri : openDue)
        pendingOpenDiagnostics_.erase(uri);

    return changed;
}

} // namespace darkfield
