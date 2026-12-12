#include "proxy/Router.h"

#include <iostream>

#include <nlohmann/json.hpp>

#include "lsp/DocumentMessages.h"
#include "proxy/Framing.h"

namespace darkfield {

namespace {

// ordered_json：改寫 initialize 回應時保留 slang 原本的欄位順序。
using json = nlohmann::ordered_json;

/// 解析失敗回 discarded 值（不丟例外）。
json parse(const std::string& body) {
    return json::parse(body, nullptr, /*allow_exceptions=*/false);
}

bool isObject(const json& j) {
    return !j.is_discarded() && j.is_object();
}

/// JSON-RPC 2.0 的 id 是數字或字串（LSP 3.17 收窄成 integer | string，浮點數照樣收）。
/// 其他型別（含 null）當作沒有 id。以 dump() 當鍵：數字 1 與字串 "1" 不會撞在一起。
std::optional<std::string> idKey(const json& message) {
    auto it = message.find("id");
    if (it == message.end() || !(it->is_number() || it->is_string()))
        return std::nullopt;
    return it->dump();
}

std::optional<std::string> methodOf(const json& message) {
    auto it = message.find("method");
    if (it == message.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

bool isResponse(const json& message) {
    return !message.contains("method") && (message.contains("result") || message.contains("error"));
}

RouterAction send(RouterPeer to, std::string frame) {
    RouterAction action;
    action.kind = RouterAction::Kind::Send;
    action.to = to;
    action.frame = std::move(frame);
    return action;
}

RouterAction sendJson(RouterPeer to, const json& message) {
    return send(to, encodeFrame(message.dump()));
}

json makeResponse(const std::string& idText, json result) {
    return json{{"jsonrpc", "2.0"}, {"id", json::parse(idText)}, {"result", std::move(result)}};
}

/// LSP 3.17 `ErrorCodes.RequestFailed`：請求語法正確，但 server 做不到。
constexpr int kRequestFailed = -32803;

json slangFailed(const std::string& idText) {
    return json{{"jsonrpc", "2.0"},
                {"id", json::parse(idText)},
                {"error", {{"code", kRequestFailed}, {"message", "slang-server 結束了，這個請求沒有答案"}}}};
}

json positionJson(Utf16Position p) {
    return json{{"line", p.line}, {"character", p.character}};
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

bool isIdentifierChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '$';
}

/// slang 沒準備好時補全用的「slang 結果」：一個佔位項目，isIncomplete 讓編輯器稍後再問
/// （§4.1，使用者 2026-09-27 核可：重送期間先回 Darkfield 的結果，不等 slang）。
///
/// VS Code（completionModel.ts:105）判斷 provider 是否 incomplete 的條件是
/// items.length > 0 && items[0].container.incomplete：空清單帶 isIncomplete 會被忽略，
/// 打字不會重問。用一個佔位項目頂著，讓 isIncomplete 生效；選到它時文字原樣不動：
/// 範圍是游標前那段識別字的開頭到游標，newText 是那一段。
///
/// params 形狀不對（沒有 position、position 不是 {line, character} 整數）：不給佔位項目，
/// 回退成空清單（維持舊行為，不讓呼叫端丟例外）。
json slangNotReadyCompletion(const std::string& idText, const json& params,
                             const DocumentStore& documents) {
    std::optional<Utf16Position> position;
    if (params.is_object()) {
        auto posIt = params.find("position");
        if (posIt != params.end())
            position = positionOf(*posIt);
    }
    if (!position)
        return makeResponse(idText, json{{"isIncomplete", true}, {"items", json::array()}});

    json posJson = positionJson(*position);
    std::string uri;
    if (auto docIt = params.find("textDocument"); docIt != params.end() && docIt->is_object()) {
        if (auto uriIt = docIt->find("uri"); uriIt != docIt->end() && uriIt->is_string())
            uri = uriIt->get<std::string>();
    }
    const Document* doc = uri.empty() ? nullptr : documents.find(uri);

    json range;
    std::string prefix;
    if (doc) {
        size_t offset = utf16PositionToOffset(doc->text, *position);
        size_t begin = offset;
        while (begin > 0 && isIdentifierChar(doc->text[begin - 1]))
            --begin;
        prefix = doc->text.substr(begin, offset - begin);
        // 兩端都從文件內容換算（同 Analyzer.cpp 的佔位項目）：position 超出文件時終點夾回
        // 文件內，範圍不會跨到不存在的行。
        range = json{{"start", positionJson(offsetToUtf16Position(doc->text, begin))},
                     {"end", positionJson(offsetToUtf16Position(doc->text, offset))}};
    }
    else {
        // 文件沒開過：範圍是空的，落在請求給的 position。
        range = json{{"start", posJson}, {"end", posJson}};
    }

    json placeholder{{"label", "slang-server 重新啟動中…"},
                     {"kind", 1}, // Text
                     {"detail", "slang-server 重啟完成後會恢復正常補全"},
                     {"filterText", prefix},
                     {"insertTextFormat", 1}, // PlainText
                     {"insertTextMode", 1},   // asIs
                     {"commitCharacters", json::array()},
                     // RTLume 用 data.darkfield 分辨補全項目的來源；值必須是 boolean true。
                     {"data", {{"darkfield", true}}},
                     {"textEdit", {{"range", range}, {"newText", prefix}}}};
    return makeResponse(idText, json{{"isIncomplete", true}, {"items", json::array({placeholder})}});
}

/// registerCapability 的 `registrations`、unregisterCapability 的 `unregisterations`
/// （LSP 規格的拼字）裡每一個 id。形狀不對回空。
std::vector<std::string> registrationIds(const json& params, const char* key) {
    std::vector<std::string> ids;
    if (!params.is_object())
        return ids;
    auto list = params.find(key);
    if (list == params.end() || !list->is_array())
        return ids;
    for (const json& r : *list) {
        if (!r.is_object() || !r.contains("id") || !r["id"].is_string())
            return {};
        ids.push_back(r["id"].get<std::string>());
    }
    return ids;
}

/// `completionProvider.triggerCharacters` 加上 `"`（backlog「LSP 語意補全」開工前提 5）。
/// 形狀不對（capabilities 不是物件、triggerCharacters 不是陣列）時回 false，呼叫端原樣轉送。
bool addQuoteTrigger(json& result) {
    if (!result.is_object())
        return false;
    auto caps = result.find("capabilities");
    if (caps == result.end() || !caps->is_object())
        return false;
    json& provider = (*caps)["completionProvider"];
    if (provider.is_null())
        provider = json::object();
    if (!provider.is_object())
        return false;
    json& triggers = provider["triggerCharacters"];
    if (triggers.is_null())
        triggers = json::array();
    if (!triggers.is_array())
        return false;
    for (const json& t : triggers)
        if (t == "\"")
            return true;
    triggers.push_back("\"");
    return true;
}

/// 決策 75：slang-server v0.3.1 的 `general.positionEncodings` 有 utf-8 就協商成 utf-8，
/// 而 Darkfield 的位置全都假設 UTF-16，所以轉給 slang 的清單限成 `["utf-16"]`。
/// 形狀不對、或清單本來就只有 utf-16（含空陣列）時回 false，呼叫端原樣轉送。
bool restrictPositionEncodings(json& params) {
    if (!params.is_object())
        return false;
    auto caps = params.find("capabilities");
    if (caps == params.end() || !caps->is_object())
        return false;
    auto general = caps->find("general");
    if (general == caps->end() || !general->is_object())
        return false;
    auto encodings = general->find("positionEncodings");
    if (encodings == general->end() || !encodings->is_array())
        return false;
    bool needsRewrite = false;
    for (const json& e : *encodings) {
        if (!e.is_string())
            return false;
        if (e != "utf-16")
            needsRewrite = true;
    }
    if (!needsRewrite)
        return false;
    *encodings = json::array({"utf-16"});
    return true;
}

} // namespace

std::vector<RouterAction> Router::fromClient(const RouterMessage& message) {
    std::vector<RouterAction> out;
    json j = parse(message.body);
    if (!isObject(j)) {
        out.push_back(send(RouterPeer::Slang, message.raw));
        return out;
    }
    std::optional<std::string> method = methodOf(j);
    std::optional<std::string> id = idKey(j);

    if (!method) {
        // client 對 slang 的 server→client 請求的回應（分析程序不發請求給 client）。
        // 重啟前那個 slang 發的請求，回應會送到新的 slang：無害，slang-server 讀到回應一律丟掉
        // （JsonRpc.h readJson，92e0e11），所以不必分辨是哪一個 slang 發的。
        toSlang(out, message.raw);
        return out;
    }

    if (*method == "$/cancelRequest") {
        // §2.2：slang 還沒回的才轉，其他（代理自己答完的、沒見過的）丟掉。
        auto params = j.find("params");
        if (params != j.end() && params->is_object()) {
            if (auto target = idKey(*params); target && pendingOnSlang_.count(*target))
                toSlang(out, message.raw);
        }
        return out;
    }

    if (*method == "shutdown")
        shutdownRequested_ = true;
    if (*method == "exit")
        exitRequested_ = true;

    // 決策 75：initialize 的 params 可能被改寫；之後的 params、initializeParams_（重啟重放）都用改寫後的。
    bool initializeRewritten = false;
    if (*method == "initialize") {
        auto it = j.find("params");
        initializeRewritten = it != j.end() && restrictPositionEncodings(*it);
    }

    // slang 沒準備好時的補全不問 slang（§4.1），下面的補全分支拿「空清單」當 slang 的結果。
    bool completionWithoutSlang = !slangReady_ && id && *method == "textDocument/completion";
    bool answerHere = slangGaveUp_ || (!slangReady_ && *method == "shutdown");
    if (answerHere && id && !completionWithoutSlang) {
        // 放棄重啟之後：請求當場回錯誤，不讓 client 永遠等。shutdown 照規格回 null，
        // client 才能正常收尾。slang 正在重啟時的 shutdown 也由代理回：之後不再重啟
        // （slangRestartable），排隊等一個不會起來的 slang 就永遠沒有答案。
        out.push_back(sendJson(RouterPeer::Client,
                               *method == "shutdown" ? makeResponse(*id, nullptr) : slangFailed(*id)));
    }
    else if (!completionWithoutSlang && !coveredBySnapshot(*method)) {
        if (initializeRewritten)
            toSlang(out, encodeFrame(j.dump()));
        else
            toSlang(out, message.raw);
        if (id && !slangGaveUp_)
            pendingOnSlang_.insert(*id);
    }

    json params = j.value("params", json());

    if (*method == "initialize") {
        if (id)
            initializeRequestId_ = *id;
        initializeParams_ = params.dump();
        if (analyzerAvailable_)
            out.push_back(dfInitialize(params));
        return out;
    }

    if (*method == "workspace/executeCommand") {
        // 原樣轉給 slang，不攔截（§2）。只記住換 driver 的指令供 §4.1 重送：
        // setBuildFile 與 setTopLevel 互斥、最後一次生效（slang-server SlangServer.cpp:346、380）。
        if (params.is_object()) {
            json command = params.value("command", json());
            if (command == "slang.setBuildFile" || command == "slang.setTopLevel")
                lastDriverCommand_ = params.dump();
        }
        return out;
    }

    static constexpr std::string_view kDocPrefix = "textDocument/";
    if (method->starts_with(kDocPrefix)) {
        std::string suffix = method->substr(kDocPrefix.size());
        if (suffix == "didOpen" || suffix == "didChange" || suffix == "didClose" ||
            suffix == "didSave") {
            // 自己那份文件內容照樣更新，不論分析程序在不在：重啟時要重送（§4）。
            if (suffix == "didOpen") {
                if (applyDocumentNotification(documents_, DocumentNotification::DidOpen, params)) {
                    const json& doc = params["textDocument"];
                    auto lang = doc.find("languageId");
                    languageIds_[doc["uri"].get<std::string>()] =
                        lang != doc.end() && lang->is_string() ? lang->get<std::string>() : "systemverilog";
                }
            }
            else if (suffix == "didChange") {
                applyDocumentNotification(documents_, DocumentNotification::DidChange, params);
            }
            else if (suffix == "didClose") {
                if (applyDocumentNotification(documents_, DocumentNotification::DidClose, params)) {
                    std::string uri = params["textDocument"]["uri"].get<std::string>();
                    languageIds_.erase(uri);
                    diagByUri_.erase(uri); // D6：之後 slang 的清空通知走 D1 原樣轉送
                }
            }
            if (analyzerAvailable_)
                out.push_back(sendJson(RouterPeer::Analyzer,
                                       json{{"jsonrpc", "2.0"},
                                            {"method", "df/" + suffix},
                                            {"params", params}}));
            return out;
        }
        if (suffix == "completion" && id) {
            // 同一個 id 的前一個請求還沒收尾（LSP 不允許，但不能信任 client）：先把它的
            // 分析程序 id 與期限清掉，否則舊的答案或期限會套到新請求上，映射也會殘留。
            // 新請求不問分析程序、當 notMine：兩個同 id 的請求都已轉給 slang，分不出 slang
            // 的哪一筆回應屬於哪一個，合併就可能拼接兩個請求的結果。當 notMine 時兩筆都原樣
            // 轉出，和直連 slang 一樣（§2.1「最壞情況和直連一樣」）。
            //
            // 舊請求 slang 已回、還沒轉出（在等分析程序）：當場原樣轉出，否則它就遺失了。
            // 已知限制：舊請求已由 replace 答過時，slang 之後回的兩筆都原樣轉出，client 比直連
            // 多收一筆。不去猜要吞哪一筆：同 id 的回應分不出屬於誰，吞錯會讓某個請求永遠沒有
            // 回應（例如同 id 的 hover），比多一筆更糟（backlog「LSP 語意補全」開工前提 9）。
            bool reused = false;
            if (auto old = completions_.find(*id); old != completions_.end()) {
                PendingCompletion& prev = old->second;
                if (prev.analyzerRequestId)
                    analyzerRequests_.erase(*prev.analyzerRequestId);
                deadlines_.erase(prev.deadlineToken);
                if (prev.slangDone && !prev.answered)
                    out.push_back(send(RouterPeer::Client, prev.slangRaw));
                completions_.erase(old);
                reused = true;
            }
            PendingCompletion pending;
            pending.clientId = *id;
            if (completionWithoutSlang) {
                pending.slangDone = true;
                pending.slangBody = slangNotReadyCompletion(*id, params, documents_).dump();
                pending.slangRaw = encodeFrame(pending.slangBody);
            }
            if (analyzerAvailable_ && !reused) {
                int64_t analyzerId = nextAnalyzerId_++;
                // §3.2 的形狀永遠齊全：取不到的欄位給 null，不省略。
                json dfParams = json::object();
                json doc = params.is_object() ? params.value("textDocument", json()) : json();
                dfParams["uri"] = doc.is_object() ? doc.value("uri", json()) : json();
                dfParams["position"] = params.is_object() ? params.value("position", json()) : json();
                dfParams["requestId"] = json::parse(*id);
                out.push_back(sendJson(RouterPeer::Analyzer,
                                       json{{"jsonrpc", "2.0"},
                                            {"id", analyzerId},
                                            {"method", "df/complete"},
                                            {"params", dfParams}}));
                pending.analyzerRequestId = analyzerId;
                analyzerRequests_[analyzerId] = *id;

                RouterAction timer;
                timer.kind = RouterAction::Kind::StartDeadline;
                timer.token = nextDeadlineToken_++;
                timer.delay = options_.completionDeadline;
                pending.deadlineToken = timer.token;
                deadlines_[timer.token] = *id;
                out.push_back(timer);
            }
            else {
                pending.analyzerDone = true; // 分析程序不在，或 id 重用：當 notMine
            }
            completions_[*id] = std::move(pending);
            if (completionWithoutSlang) {
                auto done = finishIfReady(*id); // 分析程序不在時當場回
                out.insert(out.end(), done.begin(), done.end());
            }
        }
    }
    return out;
}

std::vector<RouterAction> Router::fromSlang(const RouterMessage& message) {
    std::vector<RouterAction> out;
    json j = parse(message.body);
    std::optional<std::string> id = isObject(j) && isResponse(j) ? idKey(j) : std::nullopt;
    if (!id) {
        if (isObject(j) && methodOf(j))
            return fromSlangRequest(j, message);
        // 解析不了的東西：原樣轉給 client。
        out.push_back(send(RouterPeer::Client, message.raw));
        return out;
    }

    // 代理自己在重送序列裡發的請求：回應不給 client（client 早就有自己的那一份）。
    if (restartInitId_ && *restartInitId_ == *id) {
        restartInitId_.reset();
        slangReady_ = true;
        for (std::string& frame : resendAfterInit_)
            out.push_back(send(RouterPeer::Slang, std::move(frame)));
        for (std::string& frame : slangQueue_)
            out.push_back(send(RouterPeer::Slang, std::move(frame)));
        resendAfterInit_.clear();
        slangQueue_.clear();
        return out;
    }
    if (restartCommandIds_.erase(*id))
        return out;
    // 只拿掉一份：id 重用時同一個 id 在 slang 那邊可能有兩個請求。
    if (auto p = pendingOnSlang_.find(*id); p != pendingOnSlang_.end())
        pendingOnSlang_.erase(p);

    if (auto it = completions_.find(*id); it != completions_.end()) {
        PendingCompletion& pending = it->second;
        pending.slangDone = true;
        pending.slangRaw = message.raw;
        pending.slangBody = message.body;
        return finishIfReady(*id);
    }

    if (initializeRequestId_ && *initializeRequestId_ == *id) {
        initializeRequestId_.reset();
        if (j.contains("result"))
            clientInitialized_ = true;
        if (j.contains("result") && addQuoteTrigger(j["result"])) {
            out.push_back(sendJson(RouterPeer::Client, j));
            return out;
        }
    }
    out.push_back(send(RouterPeer::Client, message.raw));
    return out;
}

std::vector<RouterAction> Router::fromSlangRequest(const json& j, const RouterMessage& message) {
    std::vector<RouterAction> out;
    std::string method = *methodOf(j);
    json params = j.value("params", json());

    if (method == "client/registerCapability") {
        // §4.1：slang-server 在 initialized 時註冊檔案監看（id 固定，SlangServer.cpp:323），
        // 重啟後會再註冊一次。client 那邊的註冊還在（死的是 slang 不是代理），全部 id 都已
        // 註冊過的就由代理自己回 slang，不讓 client 看到重複的 id。
        std::vector<std::string> ids = registrationIds(params, "registrations");
        bool allKnown = !ids.empty() && j.contains("id");
        for (const std::string& rid : ids)
            allKnown = allKnown && registrations_.count(rid);
        if (allKnown) {
            out.push_back(sendJson(RouterPeer::Slang,
                                   json{{"jsonrpc", "2.0"}, {"id", j["id"]}, {"result", nullptr}}));
            return out;
        }
        registrations_.insert(ids.begin(), ids.end());
    }
    else if (method == "client/unregisterCapability") {
        for (const std::string& rid : registrationIds(params, "unregisterations"))
            registrations_.erase(rid);
    }
    else if (method == "window/showMessage" && restartInitId_) {
        // 重送的 initialize 期間 slang 跳的訊息（例如 client 版本警告，SlangServer.cpp:222），
        // 使用者第一次啟動時已經看過，改記在 log 裡。
        out.push_back(sendJson(RouterPeer::Client,
                               json{{"jsonrpc", "2.0"}, {"method", "window/logMessage"}, {"params", params}}));
        return out;
    }
    else if (method == "textDocument/publishDiagnostics") {
        // 設計稿 08 §4.2 D1／D2：uri 取不到就沒有狀態可記，直接原樣轉送（等同 D1）。
        std::string uri;
        if (params.is_object() && params.value("uri", json()).is_string())
            uri = params["uri"].get<std::string>();
        if (!uri.empty()) {
            DiagState& state = diagByUri_[uri];
            state.slangParams = params;
            bool dfNonEmpty = state.dfDiagnostics && !state.dfDiagnostics->empty();
            if (dfNonEmpty) {
                out.push_back(sendJson(RouterPeer::Client, mergeDiagnosticsMessage(uri)));
                return out;
            }
        }
        // D1：raw 一個位元組都不改。
        out.push_back(send(RouterPeer::Client, message.raw));
        return out;
    }
    out.push_back(send(RouterPeer::Client, message.raw));
    return out;
}

std::vector<RouterAction> Router::slangDown() {
    slangReady_ = false;
    restartInitId_.reset();
    restartCommandIds_.clear();
    resendAfterInit_.clear();
    slangQueue_.clear(); // 裡面的請求都在 pendingOnSlang_，下面回錯誤；通知的效果已在 documents_
    auto waiting = std::move(pendingOnSlang_); // auto：型別跟著宣告走，dev/mutate-proxy.py 的 R31 只需改 Router.h
    pendingOnSlang_.clear();

    std::vector<RouterAction> out;
    for (const std::string& id : waiting) {
        auto it = completions_.find(id);
        if (it != completions_.end() && !it->second.slangDone) {
            // 補全拿錯誤當 slang 的結果，照 §2.1 收尾：notMine 轉錯誤、merge 只給 Darkfield 的。
            it->second.slangDone = true;
            it->second.slangBody = slangFailed(id).dump();
            it->second.slangRaw = encodeFrame(it->second.slangBody);
            auto done = finishIfReady(id);
            out.insert(out.end(), done.begin(), done.end());
        }
        else if (it == completions_.end()) {
            out.push_back(sendJson(RouterPeer::Client, slangFailed(id)));
        }
    }
    return out;
}

std::vector<RouterAction> Router::slangRestarted() {
    // 佇列與 pendingOnSlang_ 保留：退避期間 client 送的要接在重送序列後面。
    // 上一輪沒收完的重送序列（事件迴圈應該已呼叫過 slangDown）作廢。
    restartCommandIds_.clear();
    resendAfterInit_.clear();
    slangReady_ = false;
    ++restartCount_;
    std::string prefix = "darkfield-restart-" + std::to_string(restartCount_);
    restartInitId_ = json(prefix).dump();

    json initParams = initializeParams_ ? json::parse(*initializeParams_, nullptr, false) : json::object();
    std::vector<RouterAction> out;
    out.push_back(sendJson(RouterPeer::Slang, json{{"jsonrpc", "2.0"},
                                                   {"id", prefix},
                                                   {"method", "initialize"},
                                                   {"params", std::move(initParams)}}));

    // 「開始重送那一刻」的內容；之後的 didChange 進佇列，接在後面送，內容一致（§4.1）。
    // version 照 DocumentStore 記的：slang-server 不看 version（SlangServer.cpp:895）。
    resendAfterInit_.push_back(encodeFrame(
        json{{"jsonrpc", "2.0"}, {"method", "initialized"}, {"params", json::object()}}.dump()));
    for (const std::string& uri : documents_.uris()) {
        const Document* doc = documents_.find(uri);
        auto lang = languageIds_.find(uri);
        json item{{"uri", uri},
                  {"languageId", lang != languageIds_.end() ? lang->second : "systemverilog"},
                  {"version", doc->version},
                  {"text", doc->text}};
        resendAfterInit_.push_back(encodeFrame(
            json{{"jsonrpc", "2.0"}, {"method", "textDocument/didOpen"}, {"params", {{"textDocument", item}}}}
                .dump()));
    }
    if (lastDriverCommand_) {
        std::string commandId = prefix + "-command";
        restartCommandIds_.insert(json(commandId).dump());
        resendAfterInit_.push_back(encodeFrame(json{{"jsonrpc", "2.0"},
                                                    {"id", commandId},
                                                    {"method", "workspace/executeCommand"},
                                                    {"params", json::parse(*lastDriverCommand_)}}
                                                   .dump()));
    }
    return out;
}

void Router::slangGaveUp() {
    slangGaveUp_ = true;
    slangReady_ = false;
    restartInitId_.reset();
    restartCommandIds_.clear();
    resendAfterInit_.clear();
    slangQueue_.clear();
}

bool Router::coveredBySnapshot(const std::string& method) const {
    // slang 死了、新的還沒開始重送（退避期間）：文件的開、改、關、存只要更新 documents_ 就好，
    // slangRestarted() 的 didOpen 快照會含有它們的效果。
    // - 開、改、關排進佇列的話，重送時同一個編輯會套用兩次，帶 range 的增量編輯就把新 slang
    //   的內容弄壞（P5b 冷讀 #1）。
    // - 存檔帶全文（slang-server 宣告 save.includeText），slang 發現與手上的內容不同就用它覆寫
    //   （SlangServer.cpp:916-924）。退避期間的存檔全文比快照舊，重放會把內容打回舊版，之後的
    //   增量編輯就套在錯的基底上（P5b 第二輪冷讀 #1）。存檔觸發的重新分析不必補：新 slang
    //   啟動時本來就整個分析一次。
    // 開始重送之後（restartInitId_ 有值）的照常排隊：快照是在那一刻取的，順序與內容都接得上。
    if (slangReady_ || slangGaveUp_ || restartInitId_)
        return false;
    return method == "textDocument/didOpen" || method == "textDocument/didChange" ||
           method == "textDocument/didClose" || method == "textDocument/didSave";
}

void Router::toSlang(std::vector<RouterAction>& out, std::string frame) {
    if (slangReady_)
        out.push_back(send(RouterPeer::Slang, std::move(frame)));
    else if (!slangGaveUp_)
        slangQueue_.push_back(std::move(frame));
}

std::vector<RouterAction> Router::fromAnalyzer(const RouterMessage& message) {
    json j = parse(message.body);
    if (!isObject(j))
        return {};
    if (!isResponse(j))
        return fromAnalyzerNotification(j);
    auto idIt = j.find("id");
    if (idIt == j.end() || !idIt->is_number_integer())
        return {};
    auto req = analyzerRequests_.find(idIt->get<int64_t>());
    if (req == analyzerRequests_.end())
        return {}; // df/initialize 的回應、期限過後才到的答案
    std::string clientId = req->second;
    auto it = completions_.find(clientId);
    if (it == completions_.end())
        return {};

    AnalyzerKind kind = AnalyzerKind::NotMine;
    std::string items = "[]";
    bool incomplete = false;
    auto result = j.find("result");
    if (result != j.end() && result->is_object()) {
        auto k = result->find("kind");
        auto its = result->find("items");
        if (k != result->end() && its != result->end() && its->is_array()) {
            if (*k == "replace")
                kind = AnalyzerKind::Replace;
            else if (*k == "merge")
                kind = AnalyzerKind::Merge;
            if (kind != AnalyzerKind::NotMine) {
                items = its->dump();
                incomplete = result->value("incomplete", false);
            }
        }
    }
    markAnalyzerDone(it->second, kind, std::move(items), incomplete);
    return finishIfReady(clientId);
}

nlohmann::ordered_json Router::mergeDiagnosticsMessage(const std::string& uri) const {
    // 設計稿 08 §4.2：以 slangParams 為底（沒有就 {uri}），diagnostics 換成
    // slang 的陣列 + Darkfield 的陣列（slang 在前），拿掉 version。
    const DiagState& state = diagByUri_.at(uri);
    json base = state.slangParams ? *state.slangParams : json{{"uri", uri}};
    base.erase("version");
    json diags = json::array();
    if (state.slangParams) {
        auto it = state.slangParams->find("diagnostics");
        if (it != state.slangParams->end() && it->is_array())
            for (const auto& d : *it)
                diags.push_back(d);
    }
    if (state.dfDiagnostics)
        for (const auto& d : *state.dfDiagnostics)
            diags.push_back(d);
    base["diagnostics"] = std::move(diags);
    return json{{"jsonrpc", "2.0"}, {"method", "textDocument/publishDiagnostics"}, {"params", std::move(base)}};
}

RouterAction Router::resendSlangOrEmpty(const DiagState& state, const std::string& uri) const {
    // D4／D7 共用：有 slangParams 就原樣重送那一則（只剩 slang 的診斷，因為 dfDiagnostics
    // 已經清空），沒有就送 {uri, diagnostics: []}。
    if (state.slangParams) {
        return sendJson(RouterPeer::Client,
                        json{{"jsonrpc", "2.0"},
                             {"method", "textDocument/publishDiagnostics"},
                             {"params", *state.slangParams}});
    }
    return sendJson(RouterPeer::Client,
                    json{{"jsonrpc", "2.0"},
                         {"method", "textDocument/publishDiagnostics"},
                         {"params", {{"uri", uri}, {"diagnostics", json::array()}}}});
}

std::vector<RouterAction> Router::fromAnalyzerNotification(const json& j) {
    std::vector<RouterAction> out;
    auto method = methodOf(j);
    json params = j.value("params", json());
    bool shapeOk = method && *method == "df/publishDiagnostics" && params.is_object() &&
                   params.value("uri", json()).is_string() && params.value("diagnostics", json()).is_array();
    if (!shapeOk) {
        // D9：形狀不對或不是我們認得的通知，丟掉並記一筆。
        std::cerr << "darkfield-lsp: fromAnalyzer 丟棄形狀不對的通知（method="
                  << (method ? *method : "(無)") << "）" << std::endl;
        return out;
    }
    std::string uri = params["uri"].get<std::string>();
    json diags = params["diagnostics"];
    DiagState& state = diagByUri_[uri];
    bool wasNonEmpty = state.dfDiagnostics && !state.dfDiagnostics->empty();
    if (!diags.empty()) {
        // D3：非空，記下並送合併。
        state.dfDiagnostics = std::move(diags);
        out.push_back(sendJson(RouterPeer::Client, mergeDiagnosticsMessage(uri)));
        return out;
    }
    // diags 為空。
    if (!wasNonEmpty) {
        state.dfDiagnostics = std::move(diags); // D5：之前就沒有，不送任何東西。
        return out;
    }
    // D4：之前非空、這輪清空——清掉並原樣重送 slang 那一則（或沒有 slangParams 時送空診斷）。
    out.push_back(resendSlangOrEmpty(state, uri));
    state.dfDiagnostics.reset();
    return out;
}

std::vector<RouterAction> Router::deadlineExpired(uint64_t token) {
    auto d = deadlines_.find(token);
    if (d == deadlines_.end())
        return {};
    std::string clientId = d->second;
    auto it = completions_.find(clientId);
    if (it == completions_.end() || it->second.analyzerDone) {
        deadlines_.erase(d);
        return {};
    }
    // e2e 判準靠這行（dev/e2e-vscode）：分析程序逾期的那次補全不帶 isIncomplete，啟動空窗的修法沒效果。
    std::cerr << "darkfield-lsp: 補全等分析程序逾期（id=" << clientId << "）" << std::endl;
    markAnalyzerDone(it->second, AnalyzerKind::NotMine, "[]");
    return finishIfReady(clientId);
}

RouterAction Router::dfInitialize(const std::string& paramsJson) {
    return dfInitialize(json::parse(paramsJson, nullptr, false));
}

RouterAction Router::dfInitialize(const nlohmann::ordered_json& params) {
    json dfParams = json::object();
    if (params.is_object()) {
        for (const char* key : {"rootUri", "rootPath", "workspaceFolders"})
            if (params.contains(key))
                dfParams[key] = params[key];
    }
    return sendJson(RouterPeer::Analyzer, json{{"jsonrpc", "2.0"},
                                               {"id", nextAnalyzerId_++},
                                               {"method", "df/initialize"},
                                               {"params", dfParams}});
}

std::vector<RouterAction> Router::analyzerRestarted() {
    analyzerAvailable_ = true;
    std::vector<RouterAction> out;
    if (initializeParams_)
        out.push_back(dfInitialize(*initializeParams_));
    for (const std::string& uri : documents_.uris()) {
        const Document* doc = documents_.find(uri);
        out.push_back(sendJson(RouterPeer::Analyzer,
                               json{{"jsonrpc", "2.0"},
                                    {"method", "df/didOpen"},
                                    {"params", {{"textDocument",
                                                 {{"uri", uri}, {"version", doc->version}, {"text", doc->text}}}}}}));
    }
    return out;
}

std::vector<RouterAction> Router::analyzerDown() {
    analyzerAvailable_ = false;
    std::vector<std::string> waiting;
    for (auto& [clientId, pending] : completions_)
        if (!pending.analyzerDone)
            waiting.push_back(clientId);
    std::vector<RouterAction> out;
    for (const std::string& clientId : waiting) {
        markAnalyzerDone(completions_.at(clientId), AnalyzerKind::NotMine, "[]");
        auto actions = finishIfReady(clientId);
        out.insert(out.end(), actions.begin(), actions.end());
    }
    return out;
}

std::vector<RouterAction> Router::analyzerGaveUp() {
    // 設計稿 08 D7：對每個 dfDiagnostics 非空的 uri 做一次 D4，再把狀態全部清掉。
    std::vector<RouterAction> out;
    for (auto& [uri, state] : diagByUri_) {
        if (state.dfDiagnostics && !state.dfDiagnostics->empty())
            out.push_back(resendSlangOrEmpty(state, uri));
    }
    diagByUri_.clear();
    return out;
}

void Router::markAnalyzerDone(PendingCompletion& pending, AnalyzerKind kind, std::string items,
                              bool incomplete) {
    pending.analyzerDone = true;
    pending.analyzerKind = kind;
    pending.analyzerItems = std::move(items);
    pending.analyzerIncomplete = incomplete;
    if (pending.analyzerRequestId) {
        analyzerRequests_.erase(*pending.analyzerRequestId);
        pending.analyzerRequestId.reset();
    }
    deadlines_.erase(pending.deadlineToken);
}

std::vector<RouterAction> Router::finishIfReady(const std::string& clientId) {
    std::vector<RouterAction> out;
    auto it = completions_.find(clientId);
    if (it == completions_.end())
        return out;
    PendingCompletion& pending = it->second;
    if (!pending.analyzerDone)
        return out;

    // §2.1 replace：用不到 slang 的結果，不必等它。slang 之後回的會在這裡被丟掉。
    if (pending.analyzerKind == AnalyzerKind::Replace) {
        if (!pending.answered) {
            json items = json::parse(pending.analyzerItems);
            // incomplete：分析程序第一次 recompile() 還沒完成，空清單跟「真的沒有鍵」分不出來，
            // 帶 isIncomplete 讓編輯器之後打字再問一次，而不是永遠不再問。
            json replaceResult = pending.analyzerIncomplete
                                      ? json{{"isIncomplete", true}, {"items", std::move(items)}}
                                      : std::move(items);
            out.push_back(sendJson(RouterPeer::Client, makeResponse(clientId, std::move(replaceResult))));
            pending.answered = true;
        }
        if (pending.slangDone)
            completions_.erase(it);
        return out;
    }

    if (!pending.slangDone)
        return out;

    if (pending.analyzerKind == AnalyzerKind::NotMine) {
        out.push_back(send(RouterPeer::Client, pending.slangRaw)); // 一個位元組都不改
    }
    else {
        // merge：Darkfield 的候選在前。保留 slang 結果的形狀（陣列或 CompletionList）。
        json merged = json::parse(pending.analyzerItems);
        json slang = parse(pending.slangBody);
        json slangResult = isObject(slang) ? slang.value("result", json()) : json();
        json result;
        if (slangResult.is_array()) {
            for (const json& item : slangResult)
                merged.push_back(item);
            result = std::move(merged);
        }
        else if (slangResult.is_object() && slangResult.contains("items") &&
                 slangResult["items"].is_array()) {
            for (const json& item : slangResult["items"])
                merged.push_back(item);
            slangResult["items"] = std::move(merged);
            result = std::move(slangResult);
        }
        else {
            result = std::move(merged); // null、錯誤、形狀不對：只給 Darkfield 的
        }
        if (pending.analyzerIncomplete) {
            // incomplete：分析程序還沒 recompile 完，最終結果要讓編輯器知道之後可能還有更多候選。
            if (result.is_object())
                result["isIncomplete"] = true;
            else
                result = json{{"isIncomplete", true}, {"items", std::move(result)}};
        }
        out.push_back(sendJson(RouterPeer::Client, makeResponse(clientId, std::move(result))));
    }
    completions_.erase(it);
    return out;
}

} // namespace darkfield
