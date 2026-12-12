// Router 單元測試（設計稿 05 §5：§2 每一列一條，加上 §2.1 合併、§2.2 cancel 的各種時序）。

#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "lsp/DocumentMessages.h"
#include "proxy/Framing.h"
#include "proxy/Router.h"

// const json 上取欄位不用 ["key"]：規則見 tests/McpTests.cpp「config_db_map 的 returnValueUse 欄位」那段註解。

using namespace darkfield;
using json = nlohmann::ordered_json;
using Kind = RouterAction::Kind;

namespace {

/// 帶 Content-Type 的 frame：原樣轉送時 header 也要一模一樣，用它來分辨
/// 「轉送了 raw」與「解碼後重新包裝」。
std::string rawFrame(const std::string& body) {
    return "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body;
}

RouterMessage msg(const json& j) {
    std::string body = j.dump();
    return RouterMessage{body, rawFrame(body)};
}

RouterMessage msgText(const std::string& body) {
    return RouterMessage{body, rawFrame(body)};
}

json request(const json& id, const std::string& method, const json& params = json::object()) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
}

json notification(const std::string& method, const json& params = json::object()) {
    return json{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
}

json response(const json& id, const json& result) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

json errorResponse(const json& id, int code) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", "x"}}}};
}

json bodyOf(const RouterAction& action) {
    FrameDecoder decoder;
    decoder.feed(action.frame);
    auto r = decoder.next();
    REQUIRE(r.status == FrameDecoder::Status::Message);
    return json::parse(r.body);
}

std::vector<RouterAction> sendsTo(const std::vector<RouterAction>& actions, RouterPeer peer) {
    std::vector<RouterAction> out;
    for (const auto& a : actions)
        if (a.kind == Kind::Send && a.to == peer)
            out.push_back(a);
    return out;
}

std::vector<RouterAction> deadlines(const std::vector<RouterAction>& actions) {
    std::vector<RouterAction> out;
    for (const auto& a : actions)
        if (a.kind == Kind::StartDeadline)
            out.push_back(a);
    return out;
}

json completionParams() {
    return json{{"textDocument", {{"uri", "file:///a.sv"}}},
                {"position", {{"line", 3}, {"character", 7}}}};
}

json item(const std::string& label) {
    return json{{"label", label}};
}

/// slangNotReadyCompletion 的佔位項目（Router.cpp）。`start`/`end` 是 `{"line":..,"character":..}`。
json notReadyPlaceholder(const json& start, const json& end, const std::string& prefix) {
    return json{{"label", "slang-server 重新啟動中…"},
               {"kind", 1}, // Text
               {"detail", "slang-server 重啟完成後會恢復正常補全"},
               {"filterText", prefix},
               {"insertTextFormat", 1}, // PlainText
               {"insertTextMode", 1},   // asIs
               {"commitCharacters", json::array()},
               {"data", {{"darkfield", true}}},
               {"textEdit", {{"range", {{"start", start}, {"end", end}}}, {"newText", prefix}}}};
}

/// 空範圍版本：文件沒開過、或游標前不是識別字時，範圍收斂在同一個 position。
json notReadyPlaceholder(const json& position) {
    return notReadyPlaceholder(position, position, "");
}

/// 送出補全請求，回傳分析程序那則 df/complete 的 id 與 deadline token。
struct CompletionStart {
    json analyzerId;
    uint64_t token = 0;
};

CompletionStart startCompletion(Router& router, const json& id) {
    auto actions = router.fromClient(msg(request(id, "textDocument/completion", completionParams())));
    auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 1);
    auto timers = deadlines(actions);
    REQUIRE(timers.size() == 1);
    return {bodyOf(toAnalyzer[0])["id"], timers[0].token};
}

RouterMessage analyzerAnswer(const json& analyzerId, const std::string& kind, const json& items) {
    return msg(response(analyzerId, {{"kind", kind}, {"items", items}}));
}

/// df/complete 回應帶 incomplete：分析程序第一次 recompile() 還沒完成過。
RouterMessage analyzerAnswerIncomplete(const json& analyzerId, const std::string& kind, const json& items) {
    return msg(response(analyzerId, {{"kind", kind}, {"items", items}, {"incomplete", true}}));
}

} // namespace

// ---- client → 代理 ----

TEST_CASE("Router: initialize 轉給 slang，並送分析程序 df/initialize", "[proxy][router]") {
    Router router;
    json params{{"processId", 1}, {"rootUri", "file:///ws"}, {"capabilities", json::object()},
                {"workspaceFolders", json::array({{{"uri", "file:///ws"}, {"name", "ws"}}})}};
    auto in = msg(request(1, "initialize", params));
    auto actions = router.fromClient(in);

    auto toSlang = sendsTo(actions, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(toSlang[0].frame == in.raw);

    auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 1);
    json df = bodyOf(toAnalyzer[0]);
    CHECK(df["method"] == "df/initialize");
    CHECK(df["params"]["rootUri"] == "file:///ws");
    CHECK(df["params"]["workspaceFolders"] == params["workspaceFolders"]);
    CHECK(sendsTo(actions, RouterPeer::Client).empty());

    REQUIRE(router.initializeParams());
    CHECK(json::parse(*router.initializeParams()) == params);
}

namespace {

json encodingParams(const json& encodings) {
    return json{{"processId", 1},
                {"rootUri", "file:///ws"},
                {"capabilities",
                 {{"textDocument", {{"hover", json::object()}}},
                  {"general", {{"positionEncodings", encodings}, {"markdown", {{"parser", "marked"}}}}},
                  {"workspace", json::object()}}}};
}

} // namespace

TEST_CASE("Router: initialize 的 positionEncodings 含 utf-8 時，轉給 slang 的限成 utf-16", "[proxy][router][encoding]") {
    Router router;
    json params = encodingParams(json::array({"utf-8", "utf-16"}));
    auto actions = router.fromClient(msg(request(1, "initialize", params)));
    auto toSlang = sendsTo(actions, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    json forwarded = bodyOf(toSlang[0]);
    CHECK(forwarded["params"]["capabilities"]["general"]["positionEncodings"] == json::array({"utf-16"}));
    CHECK(forwarded["params"]["rootUri"] == "file:///ws");
    // 其他欄位與鍵順序不變：把 positionEncodings 換回去之後與原 params 逐位元組相同
    json restored = forwarded;
    restored["params"]["capabilities"]["general"]["positionEncodings"] = json::array({"utf-8", "utf-16"});
    CHECK(restored.dump() == request(1, "initialize", params).dump());
    // 代理存的是改寫後的 params
    REQUIRE(router.initializeParams());
    CHECK(json::parse(*router.initializeParams())["capabilities"]["general"]["positionEncodings"] ==
          json::array({"utf-16"}));
}

TEST_CASE("Router: positionEncodings 只有 utf-8 也限成 utf-16", "[proxy][router][encoding]") {
    Router router;
    auto actions = router.fromClient(msg(request(1, "initialize", encodingParams(json::array({"utf-8"})))));
    auto toSlang = sendsTo(actions, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(bodyOf(toSlang[0])["params"]["capabilities"]["general"]["positionEncodings"] == json::array({"utf-16"}));
}

TEST_CASE("Router: positionEncodings 不需要或無法改寫時，initialize 原樣轉給 slang", "[proxy][router][encoding]") {
    auto bodies = std::vector<json>{
        request(1, "initialize", {{"capabilities", json::object()}}),                           // 沒有 general
        request(1, "initialize", {{"capabilities", {{"general", json::object()}}}}),            // 沒有 positionEncodings
        request(1, "initialize", encodingParams(json::array({"utf-16"}))),                      // 已經是 utf-16
        request(1, "initialize", encodingParams(json::array())),                                // 空陣列
        request(1, "initialize", {{"capabilities", {{"general", "x"}}}}),                       // general 不是物件
        request(1, "initialize", encodingParams("utf-8")),                                      // 不是陣列
        request(1, "initialize", encodingParams(json::array({"utf-8", 7}))),                    // 含非字串
        request(1, "initialize", {{"capabilities", "x"}}),                                      // capabilities 不是物件
        request(1, "initialize", "x"),                                                          // params 不是物件
    };
    for (const json& body : bodies) {
        INFO(body.dump());
        Router router;
        auto in = msg(body);
        auto toSlang = sendsTo(router.fromClient(in), RouterPeer::Slang);
        REQUIRE(toSlang.size() == 1);
        CHECK(toSlang[0].frame == in.raw);
    }
}

TEST_CASE("Router: positionEncodings 的 utf-8 不在第一位、或有 utf-32，也限成 utf-16", "[proxy][router][encoding]") {
    for (json encodings : {json::array({"utf-16", "utf-8"}), json::array({"utf-32", "utf-16"}), json::array({"utf-32"})}) {
        INFO(encodings.dump());
        Router router;
        auto actions = router.fromClient(msg(request(1, "initialize", encodingParams(encodings))));
        auto toSlang = sendsTo(actions, RouterPeer::Slang);
        REQUIRE(toSlang.size() == 1);
        CHECK(bodyOf(toSlang[0])["params"]["capabilities"]["general"]["positionEncodings"] == json::array({"utf-16"}));
    }
}

TEST_CASE("Router: initialize 沒有 params 或 params 為 null 時，原樣轉給 slang", "[proxy][router][encoding]") {
    for (std::string body : {R"({"jsonrpc":"2.0","id":1,"method":"initialize"})",
                             R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":null})"}) {
        INFO(body);
        Router router;
        auto in = msgText(body);
        auto toSlang = sendsTo(router.fromClient(in), RouterPeer::Slang);
        REQUIRE(toSlang.size() == 1);
        CHECK(toSlang[0].frame == in.raw);
    }
}

TEST_CASE("Router: 非 initialize 的方法不改寫 positionEncodings", "[proxy][router][encoding]") {
    Router router;
    auto in = msg(notification("workspace/didChangeConfiguration",
                               {{"capabilities", {{"general", {{"positionEncodings", json::array({"utf-8"})}}}}}}));
    auto toSlang = sendsTo(router.fromClient(in), RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(toSlang[0].frame == in.raw);
}

TEST_CASE("Router: 改寫過的 initialize，slang 重啟時重送的也是 utf-16", "[proxy][router][encoding][restart]") {
    Router router;
    router.fromClient(msg(request(1, "initialize", encodingParams(json::array({"utf-8", "utf-16"})))));
    router.fromSlang(msg(response(1, {{"capabilities", json::object()}})));
    router.fromClient(msg(notification("initialized")));
    router.slangDown();
    auto start = router.slangRestarted();
    auto toSlang = sendsTo(start, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    json resent = bodyOf(toSlang[0]);
    CHECK(resent["method"] == "initialize");
    CHECK(resent["params"]["capabilities"]["general"]["positionEncodings"] == json::array({"utf-16"}));
}

TEST_CASE("Router: 改寫 positionEncodings 不影響 df/initialize", "[proxy][router][encoding]") {
    Router router;
    json params = encodingParams(json::array({"utf-8", "utf-16"}));
    params["workspaceFolders"] = json::array({{{"uri", "file:///ws"}, {"name", "ws"}}});
    params["rootPath"] = "/ws";
    auto actions = router.fromClient(msg(request(1, "initialize", params)));
    auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 1);
    json df = bodyOf(toAnalyzer[0]);
    CHECK(df["method"] == "df/initialize");
    CHECK(df["params"]["rootUri"] == "file:///ws");
    CHECK(df["params"]["rootPath"] == "/ws");
    CHECK(df["params"]["workspaceFolders"] == params["workspaceFolders"]);
    CHECK_FALSE(df["params"].contains("capabilities"));
}

TEST_CASE("Router: 文件通知轉給 slang，同時複製給分析程序", "[proxy][router]") {
    for (std::string suffix : {"didOpen", "didChange", "didClose", "didSave"}) {
        INFO(suffix);
        Router router;
        json params{{"textDocument", {{"uri", "file:///a.sv"}, {"version", 2}}},
                    {"contentChanges", json::array({{{"text", "x"}}})}};
        auto in = msg(notification("textDocument/" + suffix, params));
        auto actions = router.fromClient(in);

        auto toSlang = sendsTo(actions, RouterPeer::Slang);
        REQUIRE(toSlang.size() == 1);
        CHECK(toSlang[0].frame == in.raw);

        auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
        REQUIRE(toAnalyzer.size() == 1);
        json df = bodyOf(toAnalyzer[0]);
        CHECK(df["method"] == "df/" + suffix);
        CHECK(df["params"] == params); // 參數原樣照抄（§3.2）
        CHECK_FALSE(df.contains("id"));
    }
}

TEST_CASE("Router: 補全請求同時送 slang 與分析程序，並啟動期限", "[proxy][router]") {
    Router router(Router::Options{std::chrono::milliseconds(150)});
    auto in = msg(request(7, "textDocument/completion", completionParams()));
    auto actions = router.fromClient(in);

    auto toSlang = sendsTo(actions, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(toSlang[0].frame == in.raw);

    auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 1);
    json df = bodyOf(toAnalyzer[0]);
    CHECK(df["method"] == "df/complete");
    CHECK(df.contains("id"));
    CHECK(df["params"]["uri"] == "file:///a.sv");
    CHECK(df["params"]["position"] == completionParams()["position"]);
    CHECK(df["params"]["requestId"] == 7);

    auto timers = deadlines(actions);
    REQUIRE(timers.size() == 1);
    CHECK(timers[0].delay == std::chrono::milliseconds(150));
    CHECK(sendsTo(actions, RouterPeer::Client).empty());
    CHECK(router.pendingCompletions() == 1);
}

TEST_CASE("Router: notMine——回 slang 的結果，一個位元組都不改", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    CHECK(router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array())).empty());

    auto slang = msg(response(7, json::array({item("foo")})));
    auto actions = router.fromSlang(slang);
    auto toClient = sendsTo(actions, RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
    CHECK(router.pendingCompletions() == 0);
}

TEST_CASE("Router: notMine——slang 先回、分析程序後回，結果相同", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    auto slang = msg(response(7, json::array({item("foo")})));
    CHECK(sendsTo(router.fromSlang(slang), RouterPeer::Client).empty()); // 還在等分析程序
    auto toClient =
        sendsTo(router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array())),
                RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

TEST_CASE("Router: notMine——slang 回錯誤也原樣轉出", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array()));
    auto slang = msg(errorResponse(7, -32800));
    auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

TEST_CASE("Router: replace——分析程序先回就立刻回 client，丟掉 slang 之後的結果", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    auto actions =
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("vif")})));
    auto toClient = sendsTo(actions, RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json out = bodyOf(toClient[0]);
    CHECK(out["id"] == 7);
    CHECK(out["result"] == json::array({item("vif")}));

    // slang 之後才回：不再送 client
    CHECK(router.fromSlang(msg(response(7, json::array({item("foo")})))).empty());
    CHECK(router.pendingCompletions() == 0);
    CHECK(router.pendingOnSlang() == 0);
}

TEST_CASE("Router: replace——slang 先回，仍只給 Darkfield 的候選", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, "abc");
    CHECK(router.fromSlang(msg(response("abc", json::array({item("foo")})))).empty());
    auto toClient = sendsTo(
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("vif")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json out = bodyOf(toClient[0]);
    CHECK(out["id"] == "abc"); // 字串 id 照樣對得上
    CHECK(out["result"] == json::array({item("vif")}));
    CHECK(router.pendingCompletions() == 0);
}

TEST_CASE("Router: merge——Darkfield 的候選排在前面，slang 的陣列形狀保留", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "merge", json::array({item("my_cfg")})));
    auto toClient = sendsTo(router.fromSlang(msg(response(7, json::array({item("foo"), item("bar")})))),
                            RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json out = bodyOf(toClient[0]);
    CHECK(out["id"] == 7);
    CHECK(out["result"] == json::array({item("my_cfg"), item("foo"), item("bar")}));
}

TEST_CASE("Router: merge——slang 回 CompletionList 時保留其他欄位", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    json slangList{{"isIncomplete", true},
                   {"itemDefaults", {{"commitCharacters", json::array({"."})}}},
                   {"items", json::array({item("foo")})}};
    CHECK(router.fromSlang(msg(response(7, slangList))).empty());
    auto toClient = sendsTo(
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "merge", json::array({item("my_cfg")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json result = bodyOf(toClient[0])["result"];
    CHECK(result["isIncomplete"] == true);
    CHECK(result["itemDefaults"] == slangList["itemDefaults"]);
    CHECK(result["items"] == json::array({item("my_cfg"), item("foo")}));
}

TEST_CASE("Router: 分析程序項目帶的 data 經 replace 與 merge 原樣保留", "[proxy][router]") {
    json tagged = item("vif");
    tagged["data"] = {{"darkfield", true}};
    {
        Router router;
        auto start = startCompletion(router, 7);
        auto toClient = sendsTo(
            router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({tagged}))),
            RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        json out = bodyOf(toClient[0]);
        CHECK(out["result"][0].value("data", json()) == json{{"darkfield", true}});
    }
    {
        Router router;
        auto start = startCompletion(router, 7);
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "merge", json::array({tagged})));
        auto toClient = sendsTo(router.fromSlang(msg(response(7, json::array({item("foo")})))),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        json out = bodyOf(toClient[0]);
        CHECK(out["result"][0].value("data", json()) == json{{"darkfield", true}});
        CHECK(!out["result"].at(1).contains("data"));
    }
}

TEST_CASE("Router: merge——slang 回 null 或錯誤時只給 Darkfield 的候選", "[proxy][router]") {
    for (json slangAnswer : {response(7, nullptr), errorResponse(7, -32603)}) {
        INFO(slangAnswer.dump());
        Router router;
        auto start = startCompletion(router, 7);
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "merge", json::array({item("my_cfg")})));
        auto toClient = sendsTo(router.fromSlang(msg(slangAnswer)), RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        json out = bodyOf(toClient[0]);
        CHECK(out["result"] == json::array({item("my_cfg")}));
        CHECK_FALSE(out.contains("error"));
    }
}

TEST_CASE("Router: replace——分析程序帶 incomplete，回 CompletionList 而不是純陣列", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    auto toClient = sendsTo(
        router.fromAnalyzer(analyzerAnswerIncomplete(start.analyzerId, "replace", json::array({item("vif")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json out = bodyOf(toClient[0]);
    CHECK(out["id"] == 7);
    CHECK(out["result"] == json{{"isIncomplete", true}, {"items", json::array({item("vif")})}});
}

TEST_CASE("Router: merge——分析程序帶 incomplete，slang 回陣列時包成 isIncomplete 的 CompletionList",
          "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(
        analyzerAnswerIncomplete(start.analyzerId, "merge", json::array({item("my_cfg")})));
    auto toClient = sendsTo(router.fromSlang(msg(response(7, json::array({item("foo")})))),
                            RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json result = bodyOf(toClient[0])["result"];
    CHECK(result["isIncomplete"] == true);
    CHECK(result["items"] == json::array({item("my_cfg"), item("foo")}));
}

TEST_CASE("Router: merge——分析程序帶 incomplete，slang 回 CompletionList 時把它的 isIncomplete 設成 true",
          "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    json slangList{{"isIncomplete", false},
                   {"itemDefaults", {{"commitCharacters", json::array({"."})}}},
                   {"items", json::array({item("foo")})}};
    CHECK(router.fromSlang(msg(response(7, slangList))).empty());
    auto toClient = sendsTo(
        router.fromAnalyzer(
            analyzerAnswerIncomplete(start.analyzerId, "merge", json::array({item("my_cfg")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    json result = bodyOf(toClient[0])["result"];
    CHECK(result["isIncomplete"] == true);
    CHECK(result["itemDefaults"] == slangList["itemDefaults"]);
    CHECK(result["items"] == json::array({item("my_cfg"), item("foo")}));
}

namespace {
// 抓 std::cerr 的輸出；解構時還原 rdbuf。
struct CerrCapture {
    std::ostringstream buf;
    std::streambuf* old;
    CerrCapture() : old(std::cerr.rdbuf(buf.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(old); }
    std::string str() const { return buf.str(); }
};
} // namespace

TEST_CASE("Router: 期限到了分析程序還沒回，stderr 印一行逾期（e2e 判準靠這行）", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromSlang(msg(response(7, json::array({item("foo")}))));
    CerrCapture cap;
    router.deadlineExpired(start.token);
    CHECK(cap.str().find("darkfield-lsp: 補全等分析程序逾期") != std::string::npos);
}

TEST_CASE("Router: 期限到了但什麼都不做的路徑不印逾期行", "[proxy][router]") {
    {
        Router router;
        CerrCapture cap;
        router.deadlineExpired(987654); // token 找不到
        CHECK(cap.str().empty());
    }
    {
        Router router;
        auto start = startCompletion(router, 7);
        router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array()));
        CerrCapture cap;
        // 分析程序已回：markAnalyzerDone 會清掉 deadline，所以這裡走的是和上面同一條「token 找不到」。
        // Router.cpp deadlineExpired 的 `analyzerDone` 分支從公開 API 走不到（2026-09-29 第三輪冷讀），
        // 這個區塊守的是「分析程序已回之後到期不印」這個行為，不是那個分支。
        router.deadlineExpired(start.token);
        CHECK(cap.str().empty());
    }
}

TEST_CASE("Router: 期限到了分析程序還沒回，當 notMine", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    auto slang = msg(response(7, json::array({item("foo")})));
    CHECK(router.fromSlang(slang).empty());

    auto toClient = sendsTo(router.deadlineExpired(start.token), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);

    // 分析程序遲到的答案：丟掉
    CHECK(router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("x")})))
              .empty());
    CHECK(router.pendingCompletions() == 0);
}

TEST_CASE("Router: 期限到了 slang 也還沒回，繼續等 slang", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    {
        // slang 還沒回時逾期也要印：這次補全一樣不帶 isIncomplete。
        CerrCapture cap;
        CHECK(router.deadlineExpired(start.token).empty());
        CHECK(cap.str().find("darkfield-lsp: 補全等分析程序逾期") != std::string::npos);
    }
    auto slang = msg(response(7, json::array({item("foo")})));
    auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

TEST_CASE("Router: 已收尾的 deadline 到期什麼都不做", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array()));
    router.fromSlang(msg(response(7, json::array())));
    CHECK(router.deadlineExpired(start.token).empty());
    CHECK(router.deadlineExpired(987654).empty()); // 不存在的 token
}

TEST_CASE("Router: 分析程序回錯誤或格式不對，當 notMine", "[proxy][router]") {
    std::vector<json> bad = {
        errorResponse(nullptr, -32603), // id 之後填
        json{{"jsonrpc", "2.0"}, {"result", {{"kind", "whatever"}, {"items", json::array()}}}},
        json{{"jsonrpc", "2.0"}, {"result", {{"kind", "replace"}}}},           // 沒有 items
        json{{"jsonrpc", "2.0"}, {"result", {{"kind", "replace"}, {"items", 3}}}}, // items 不是陣列
        json{{"jsonrpc", "2.0"}, {"result", "notMine"}},
    };
    for (json answer : bad) {
        Router router;
        auto start = startCompletion(router, 7);
        answer["id"] = start.analyzerId;
        INFO(answer.dump());
        CHECK(router.fromAnalyzer(msg(answer)).empty());
        auto slang = msg(response(7, json::array({item("foo")})));
        auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(toClient[0].frame == slang.raw);
    }
}

TEST_CASE("Router: 分析程序回的不是合法 JSON，不崩潰、不影響補全", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    CHECK(router.fromAnalyzer(msgText("{not json")).empty());
    auto toClient = sendsTo(router.deadlineExpired(start.token), RouterPeer::Client);
    CHECK(toClient.empty());
    auto slang = msg(response(7, json::array()));
    toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

TEST_CASE("Router: 分析程序死掉，等待中的補全當 notMine", "[proxy][router]") {
    Router router;
    startCompletion(router, 7);
    auto slang = msg(response(7, json::array({item("foo")})));
    CHECK(router.fromSlang(slang).empty());
    auto toClient = sendsTo(router.analyzerDown(), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
    CHECK_FALSE(router.analyzerAvailable());
}

TEST_CASE("Router: 分析程序不在時，補全只送 slang，slang 回了就轉出", "[proxy][router]") {
    Router router;
    router.analyzerDown();
    auto actions = router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    CHECK(sendsTo(actions, RouterPeer::Analyzer).empty());
    CHECK(deadlines(actions).empty());
    auto slang = msg(response(7, json::array({item("foo")})));
    auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);

    // 文件通知也不送分析程序
    auto doc = router.fromClient(msg(notification("textDocument/didOpen", completionParams())));
    CHECK(sendsTo(doc, RouterPeer::Analyzer).empty());
    CHECK(sendsTo(doc, RouterPeer::Slang).size() == 1);

    // 回來之後恢復
    router.analyzerUp();
    auto again = router.fromClient(msg(request(8, "textDocument/completion", completionParams())));
    CHECK(sendsTo(again, RouterPeer::Analyzer).size() == 1);
}

TEST_CASE("Router: 同時有兩個補全請求，各自對得上", "[proxy][router]") {
    Router router;
    auto a = startCompletion(router, 1);
    auto b = startCompletion(router, 2);
    CHECK(a.analyzerId != b.analyzerId);
    CHECK(a.token != b.token);

    // 反序回答
    auto toClient = sendsTo(
        router.fromAnalyzer(analyzerAnswer(b.analyzerId, "replace", json::array({item("b")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0])["id"] == 2);
    CHECK(bodyOf(toClient[0])["result"] == json::array({item("b")}));

    router.fromAnalyzer(analyzerAnswer(a.analyzerId, "merge", json::array({item("a")})));
    toClient = sendsTo(router.fromSlang(msg(response(1, json::array({item("s")})))), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0])["id"] == 1);
    CHECK(bodyOf(toClient[0])["result"] == json::array({item("a"), item("s")}));
}

TEST_CASE("Router: 數字 id 1 與字串 id \"1\" 是不同的請求", "[proxy][router]") {
    Router router;
    auto num = startCompletion(router, 1);
    auto str = startCompletion(router, "1");
    router.fromAnalyzer(analyzerAnswer(num.analyzerId, "notMine", json::array()));
    router.fromAnalyzer(analyzerAnswer(str.analyzerId, "notMine", json::array()));
    auto slangNum = msg(response(1, json::array({item("num")})));
    auto toClient = sendsTo(router.fromSlang(slangNum), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slangNum.raw);
    CHECK(router.pendingCompletions() == 1);
}

// ---- $/cancelRequest（§2.2）----

TEST_CASE("Router: cancel——請求還在等 slang，轉給 slang", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(5, "textDocument/hover", completionParams())));
    auto cancel = msg(notification("$/cancelRequest", {{"id", 5}}));
    auto toSlang = sendsTo(router.fromClient(cancel), RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(toSlang[0].frame == cancel.raw);
}

TEST_CASE("Router: cancel——slang 已經回過了，丟掉", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(5, "textDocument/hover", completionParams())));
    router.fromSlang(msg(response(5, nullptr)));
    CHECK(router.pendingOnSlang() == 0);
    CHECK(router.fromClient(msg(notification("$/cancelRequest", {{"id", 5}}))).empty());
}

TEST_CASE("Router: cancel——代理自己答完的補全，丟掉", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "notMine", json::array()));
    router.fromSlang(msg(response(7, json::array())));
    CHECK(router.fromClient(msg(notification("$/cancelRequest", {{"id", 7}}))).empty());
}

TEST_CASE("Router: cancel——replace 已回 client 但 slang 還沒回，照樣轉給 slang", "[proxy][router]") {
    // slang 還在處理這個 id，cancel 能讓它少做事；它之後回的結果（多半是錯誤）會被丟掉。
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("vif")})));
    auto toSlang = sendsTo(router.fromClient(msg(notification("$/cancelRequest", {{"id", 7}}))),
                           RouterPeer::Slang);
    CHECK(toSlang.size() == 1);
    CHECK(router.fromSlang(msg(errorResponse(7, -32800))).empty());
}

TEST_CASE("Router: cancel——沒見過的 id，丟掉", "[proxy][router]") {
    Router router;
    CHECK(router.fromClient(msg(notification("$/cancelRequest", {{"id", 99}}))).empty());
    CHECK(router.fromClient(msg(notification("$/cancelRequest", json::object()))).empty());
}

// ---- workspace/executeCommand ----

TEST_CASE("Router: executeCommand 原樣轉給 slang，記住最後一次 setBuildFile 或 setTopLevel",
          "[proxy][router]") {
    Router router;
    CHECK_FALSE(router.lastDriverCommandParams());

    json first{{"command", "slang.setBuildFile"}, {"arguments", json::array({"a.f"})}};
    json second{{"command", "slang.setBuildFile"}, {"arguments", json::array({"b.f"})}};
    json top{{"command", "slang.setTopLevel"}, {"arguments", json::array({"top.sv"})}};
    json other{{"command", "slang.somethingElse"}, {"arguments", json::array({"c"})}};
    auto run = [&](const json& params) {
        auto in = msg(request(params.at("arguments")[0], "workspace/executeCommand", params));
        auto actions = router.fromClient(in);
        REQUIRE(actions.size() == 1);
        CHECK(actions[0].to == RouterPeer::Slang);
        CHECK(actions[0].frame == in.raw);
    };
    for (const json& params : {first, second, other})
        run(params);
    REQUIRE(router.lastDriverCommandParams());
    CHECK(json::parse(*router.lastDriverCommandParams()) == second);

    // slang-server 的兩個指令都會換掉整個 driver，最後一次生效（SlangServer.cpp:346、380）。
    run(top);
    CHECK(json::parse(*router.lastDriverCommandParams()) == top);
    run(first);
    CHECK(json::parse(*router.lastDriverCommandParams()) == first);
}

// ---- 其他：原樣轉送 ----

TEST_CASE("Router: 其他 client 訊息原樣轉給 slang", "[proxy][router]") {
    std::vector<RouterMessage> inputs = {
        msg(request(3, "textDocument/hover", completionParams())),
        msg(notification("initialized")),
        msg(notification("slang/customThing", {{"x", 1}})),
        msgText("{not json at all"),
        msgText(R"([{"jsonrpc":"2.0","method":"a"}])"), // batch：LSP 不用，照轉
        msgText(R"({"jsonrpc":"2.0","id":1,"method":5})"), // method 不是字串
    };
    for (const auto& in : inputs) {
        INFO(in.body);
        Router router;
        auto actions = router.fromClient(in);
        REQUIRE(actions.size() == 1);
        CHECK(actions[0].kind == Kind::Send);
        CHECK(actions[0].to == RouterPeer::Slang);
        CHECK(actions[0].frame == in.raw);
    }
}

TEST_CASE("Router: slang 的 server→client 請求與通知原樣轉給 client，client 的回應轉回 slang",
          "[proxy][router]") {
    Router router;
    std::vector<RouterMessage> fromSlang = {
        msg(request(100, "workspace/configuration", {{"items", json::array()}})),
        msg(notification("textDocument/publishDiagnostics", {{"uri", "file:///a.sv"}})),
        msg(notification("window/logMessage", {{"type", 3}, {"message", "hi"}})),
        msgText("garbage from slang"),
    };
    for (const auto& in : fromSlang) {
        INFO(in.body);
        auto actions = router.fromSlang(in);
        REQUIRE(actions.size() == 1);
        CHECK(actions[0].to == RouterPeer::Client);
        CHECK(actions[0].frame == in.raw);
    }

    auto reply = msg(response(100, json::array()));
    auto actions = router.fromClient(reply);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].to == RouterPeer::Slang);
    CHECK(actions[0].frame == reply.raw);
    CHECK(router.pendingOnSlang() == 0); // client 的回應不是 client 的請求
}

TEST_CASE("Router: slang 回沒見過的 id，原樣轉給 client", "[proxy][router]") {
    Router router;
    auto in = msg(response(42, nullptr));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].to == RouterPeer::Client);
    CHECK(actions[0].frame == in.raw);
}

TEST_CASE("Router: 一般請求的回應原樣轉出，並從等待表移除", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(3, "textDocument/hover", completionParams())));
    CHECK(router.pendingOnSlang() == 1);
    auto in = msg(response(3, {{"contents", "doc"}}));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].frame == in.raw);
    CHECK(router.pendingOnSlang() == 0);
}

// ---- slang 的 initialize 回應 ----

namespace {

json initializeResponse(Router& router, const json& result) {
    router.fromClient(msg(request(1, "initialize", {{"rootUri", "file:///ws"}})));
    auto actions = router.fromSlang(msg(response(1, result)));
    REQUIRE(actions.size() == 1);
    REQUIRE(actions[0].to == RouterPeer::Client);
    return bodyOf(actions[0]);
}

} // namespace

TEST_CASE("Router: initialize 回應的 triggerCharacters 加上雙引號", "[proxy][router]") {
    Router router;
    json result{{"capabilities",
                 {{"completionProvider", {{"triggerCharacters", json::array({".", ":"})},
                                          {"resolveProvider", false}}},
                  {"executeCommandProvider", {{"commands", json::array({"slang.setBuildFile"})}}},
                  {"hoverProvider", true}}},
                {"serverInfo", {{"name", "slang-server"}}}};
    json out = initializeResponse(router, result);
    CHECK(out["id"] == 1);
    const json& caps = out["result"]["capabilities"];
    CHECK(caps.at("completionProvider").value("triggerCharacters", json()) == json::array({".", ":", "\""}));
    CHECK(caps.at("completionProvider").value("resolveProvider", json()) == false);
    // executeCommandProvider 必須原樣轉出（reticle 靠它決定要不要送 setBuildFile）
    CHECK(caps.at("executeCommandProvider") == result["capabilities"]["executeCommandProvider"]);
    CHECK(caps.value("hoverProvider", json()) == true);
    CHECK(out["result"]["serverInfo"] == result["serverInfo"]);
    // 欄位順序保留：只改 triggerCharacters，其他照原樣
    json expected = result;
    expected["capabilities"]["completionProvider"]["triggerCharacters"].push_back("\"");
    CHECK(out["result"].dump() == expected.dump());
}

TEST_CASE("Router: initialize 回應已經有雙引號就不重複加", "[proxy][router]") {
    Router router;
    json result{{"capabilities", {{"completionProvider", {{"triggerCharacters", json::array({"\""})}}}}}};
    json out = initializeResponse(router, result);
    CHECK(out["result"]["capabilities"]["completionProvider"]["triggerCharacters"] ==
          json::array({"\""}));
}

TEST_CASE("Router: initialize 回應沒有 triggerCharacters 或 completionProvider 時補上", "[proxy][router]") {
    {
        Router router;
        json out = initializeResponse(
            router, {{"capabilities", {{"completionProvider", {{"resolveProvider", true}}}}}});
        const json& cp = out["result"]["capabilities"]["completionProvider"];
        CHECK(cp.value("triggerCharacters", json()) == json::array({"\""}));
        CHECK(cp.value("resolveProvider", json()) == true);
    }
    {
        Router router;
        json out = initializeResponse(router, {{"capabilities", {{"hoverProvider", true}}}});
        CHECK(out["result"]["capabilities"]["completionProvider"]["triggerCharacters"] ==
              json::array({"\""}));
    }
}

TEST_CASE("Router: initialize 錯誤回應或形狀不對時原樣轉出", "[proxy][router]") {
    std::vector<json> answers = {
        errorResponse(1, -32603),
        response(1, nullptr),
        response(1, {{"capabilities", 5}}),
        response(1, {{"capabilities", {{"completionProvider", {{"triggerCharacters", "x"}}}}}}),
    };
    for (const json& answer : answers) {
        INFO(answer.dump());
        Router router;
        router.fromClient(msg(request(1, "initialize", json::object())));
        auto in = msg(answer);
        auto actions = router.fromSlang(in);
        REQUIRE(actions.size() == 1);
        CHECK(actions[0].frame == in.raw);
    }
}

TEST_CASE("Router: 只改 initialize 那個 id 的回應", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(1, "initialize", json::object())));
    router.fromClient(msg(request(2, "textDocument/hover", json::object())));
    auto other = msg(response(2, {{"capabilities", json::object()}}));
    auto actions = router.fromSlang(other);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].frame == other.raw);
}

// ---- 分析程序的其他訊息 ----

TEST_CASE("Router: 分析程序的其他訊息不轉出", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(1, "initialize", json::object())));
    std::vector<RouterMessage> inputs = {
        msg(response(999, nullptr)),                    // 沒見過的 id（例如 df/initialize 的回應）
        msg(notification("window/logMessage", {{"message", "x"}})),
        msg(request(5, "workspace/configuration", json::object())),
        msgText("junk"),
    };
    for (const auto& in : inputs) {
        INFO(in.body);
        CHECK(router.fromAnalyzer(in).empty());
    }
}

TEST_CASE("Router: 補全請求的參數形狀不對也不崩潰", "[proxy][router]") {
    for (json params : {json(nullptr), json("x"), json{{"textDocument", "x"}, {"position", 3}},
                        json::object()}) {
        INFO(params.dump());
        Router router;
        auto actions = router.fromClient(msg(request(7, "textDocument/completion", params)));
        CHECK(sendsTo(actions, RouterPeer::Slang).size() == 1);
        auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
        REQUIRE(toAnalyzer.size() == 1);
        json df = bodyOf(toAnalyzer[0])["params"];
        CHECK(df["requestId"] == 7);
        // §3.2 的形狀永遠齊全：取不到的欄位是 null，不是缺鍵
        CHECK(df.contains("uri"));
        CHECK(df.contains("position"));
    }
}

TEST_CASE("Router: 期限過後、slang 回之前，分析程序遲到的答案也丟掉", "[proxy][router]") {
    Router router;
    auto start = startCompletion(router, 7);
    CHECK(router.deadlineExpired(start.token).empty());
    CHECK(router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("x")})))
              .empty());
    auto slang = msg(response(7, json::array({item("foo")})));
    auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

// ---- 同一個 id 在前一個請求還沒收尾時被重用（2026-09-26 P2 冷讀 #1、第三輪冷讀 #1–#4）----
// LSP 不允許，但發生時要「和直連一樣」（§2.1）：新請求不問分析程序，slang 的回應全部原樣轉出，
// 不得把舊請求的答案、期限或 slang 結果套到新請求上，表格也不得殘留。

TEST_CASE("Router: 重用 id——新請求不送分析程序", "[proxy][router]") {
    Router router;
    startCompletion(router, 7);
    auto actions = router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    CHECK(sendsTo(actions, RouterPeer::Slang).size() == 1);
    CHECK(sendsTo(actions, RouterPeer::Analyzer).empty());
    CHECK(deadlines(actions).empty());
    CHECK(router.pendingCompletions() == 1);
}

TEST_CASE("Router: 重用 id——兩筆 slang 回應都原樣轉出，不被合併污染", "[proxy][router]") {
    Router router;
    auto first = startCompletion(router, 7);
    router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    // 舊請求的分析程序答案：丟掉
    CHECK(router.fromAnalyzer(analyzerAnswer(first.analyzerId, "merge", json::array({item("stale")})))
              .empty());
    auto slangA = msg(response(7, json::array({item("a")})));
    auto slangB = msg(response(7, json::array({item("b")})));
    auto toClient = sendsTo(router.fromSlang(slangA), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slangA.raw);
    toClient = sendsTo(router.fromSlang(slangB), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slangB.raw);
    CHECK(router.pendingCompletions() == 0);
    CHECK(router.pendingOnSlang() == 0);
}

TEST_CASE("Router: 重用 id——舊請求的期限不影響之後的回應", "[proxy][router]") {
    Router router;
    auto first = startCompletion(router, 7);
    router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    CHECK(router.deadlineExpired(first.token).empty());
    auto slang = msg(response(7, json::array({item("s")})));
    auto toClient = sendsTo(router.fromSlang(slang), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slang.raw);
}

TEST_CASE("Router: 重用 id——replace 已答的舊請求被取代，slang 的兩筆都原樣轉出（已知多一筆）",
          "[proxy][router]") {
    // 已知限制（backlog「LSP 語意補全」開工前提 9）：直連時 client 收到兩筆，這裡是 Darkfield 的
    // 一筆加 slang 的兩筆。刻意不吞：吞錯會讓某個請求永遠沒有回應。這條測試固定現況。
    Router router;
    auto first = startCompletion(router, 7);
    auto answered = sendsTo(
        router.fromAnalyzer(analyzerAnswer(first.analyzerId, "replace", json::array({item("vif")}))),
        RouterPeer::Client);
    REQUIRE(answered.size() == 1);
    CHECK(sendsTo(router.fromClient(msg(request(7, "textDocument/completion", completionParams()))),
                  RouterPeer::Client)
              .empty());
    auto slangA = msg(response(7, json::array({item("a")})));
    auto slangB = msg(response(7, json::array({item("b")})));
    auto afterA = sendsTo(router.fromSlang(slangA), RouterPeer::Client);
    REQUIRE(afterA.size() == 1);
    CHECK(afterA[0].frame == slangA.raw);
    auto afterB = sendsTo(router.fromSlang(slangB), RouterPeer::Client);
    REQUIRE(afterB.size() == 1);
    CHECK(afterB[0].frame == slangB.raw);
    CHECK(router.pendingCompletions() == 0);
    CHECK(router.pendingOnSlang() == 0);
}

TEST_CASE("Router: 重用 id 之後同一個 id 又拿去發 hover，每一筆 slang 回應都原樣轉出", "[proxy][router]") {
    // 第五輪冷讀 #1：只看 id 的「吞一筆」機制曾讓 hover 永遠沒有回應。
    Router router;
    auto first = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(first.analyzerId, "replace", json::array({item("vif")})));
    router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    router.fromClient(msg(request(7, "textDocument/hover", completionParams())));
    std::vector<RouterMessage> slang = {msg(response(7, {{"contents", "hover"}})),
                                        msg(response(7, json::array({item("b")}))),
                                        msg(response(7, json::array({item("a")})))};
    for (const auto& in : slang) {
        INFO(in.body);
        auto toClient = sendsTo(router.fromSlang(in), RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(toClient[0].frame == in.raw);
    }
    CHECK(router.pendingOnSlang() == 0);
    CHECK(router.pendingCompletions() == 0);
}

TEST_CASE("Router: 重用 id——slang 已回、分析程序還沒回時被取代，舊的 slang 回應當場轉出",
          "[proxy][router]") {
    Router router;
    auto first = startCompletion(router, 7);
    auto slangA = msg(response(7, json::array({item("a")})));
    CHECK(router.fromSlang(slangA).empty()); // 還在等分析程序
    auto atReuse = sendsTo(
        router.fromClient(msg(request(7, "textDocument/completion", completionParams()))),
        RouterPeer::Client);
    REQUIRE(atReuse.size() == 1);
    CHECK(atReuse[0].frame == slangA.raw);
    // 舊請求的分析程序遲到：丟掉
    CHECK(router.fromAnalyzer(analyzerAnswer(first.analyzerId, "merge", json::array({item("m")})))
              .empty());
    auto slangB = msg(response(7, json::array({item("b")})));
    auto toClient = sendsTo(router.fromSlang(slangB), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(toClient[0].frame == slangB.raw);
    CHECK(router.pendingCompletions() == 0);
}

TEST_CASE("Router: 重用 id——slang 還有一份沒回時，cancel 照樣轉", "[proxy][router]") {
    Router router;
    startCompletion(router, 7);
    router.fromClient(msg(request(7, "textDocument/completion", completionParams())));
    router.fromSlang(msg(response(7, json::array())));
    CHECK(router.pendingOnSlang() == 1);
    CHECK(sendsTo(router.fromClient(msg(notification("$/cancelRequest", {{"id", 7}}))),
                  RouterPeer::Slang)
              .size() == 1);
}

TEST_CASE("Router: 收尾之後再用同一個 id 是正常的新請求，舊的分析程序 id 不再認得", "[proxy][router]") {
    Router router;
    auto first = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(first.analyzerId, "notMine", json::array()));
    router.fromSlang(msg(response(7, json::array())));
    CHECK(router.pendingCompletions() == 0);
    auto again = startCompletion(router, 7); // 不是重用：前一個已收尾，照常問分析程序
    CHECK(router.fromAnalyzer(analyzerAnswer(first.analyzerId, "replace", json::array({item("stale")})))
              .empty());
    auto toClient = sendsTo(
        router.fromAnalyzer(analyzerAnswer(again.analyzerId, "replace", json::array({item("ok")}))),
        RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0])["result"] == json::array({item("ok")}));
}

TEST_CASE("Router: 浮點數 id 也照樣追蹤", "[proxy][router]") {
    // LSP 規定 integer | string，JSON-RPC 2.0 允許任何 number。照樣追蹤，cancel 才轉得對。
    Router router;
    router.fromClient(msg(request(1.5, "textDocument/hover", completionParams())));
    CHECK(router.pendingOnSlang() == 1);
    CHECK(sendsTo(router.fromClient(msg(notification("$/cancelRequest", {{"id", 1.5}}))),
                  RouterPeer::Slang)
              .size() == 1);
    auto start = startCompletion(router, 2.5);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "replace", json::array({item("x")})));
    CHECK(router.pendingCompletions() == 1); // 還在等 slang 回來才收尾
}

TEST_CASE("Router: 分析程序已回答後期限才到，不改寫它的答案", "[proxy][router]") {
    // 事件迴圈的計時可能晚送：merge 已經收到，期限不得把它蓋成 notMine。
    Router router;
    auto start = startCompletion(router, 7);
    router.fromAnalyzer(analyzerAnswer(start.analyzerId, "merge", json::array({item("m")})));
    CHECK(router.deadlineExpired(start.token).empty());
    auto toClient =
        sendsTo(router.fromSlang(msg(response(7, json::array({item("s")})))), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0])["result"] == json::array({item("m"), item("s")}));
}

// ---- P5：Router 自己的文件內容與分析程序重建序列 ----

TEST_CASE("Router: 分析程序不在時，文件內容照樣記下", "[proxy][router]") {
    Router router;
    router.analyzerDown();
    router.fromClient(msg(notification("textDocument/didOpen",
                                       {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 1}, {"text", "abc"}}}})));
    router.fromClient(msg(notification(
        "textDocument/didChange",
        {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 2}}},
         {"contentChanges", json::array({{{"text", "abcd"}}})}})));
    REQUIRE(router.documents().find("file:///a.sv"));
    CHECK(router.documents().find("file:///a.sv")->text == "abcd");
    CHECK(router.documents().find("file:///a.sv")->version == 2);
    router.fromClient(msg(notification("textDocument/didClose", {{"textDocument", {{"uri", "file:///a.sv"}}}})));
    CHECK_FALSE(router.documents().find("file:///a.sv"));
}

TEST_CASE("Router: analyzerRestarted 送 df/initialize 與每份文件的目前內容", "[proxy][router]") {
    Router router;
    router.fromClient(msg(request(1, "initialize", {{"rootUri", "file:///ws"}, {"capabilities", json::object()}})));
    router.fromClient(msg(notification("textDocument/didOpen",
                                       {{"textDocument", {{"uri", "file:///b.sv"}, {"version", 1}, {"text", "B"}}}})));
    router.fromClient(msg(notification("textDocument/didOpen",
                                       {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 5}, {"text", "A"}}}})));
    router.fromClient(msg(notification("textDocument/didChange",
                                       {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 6}}},
                                        {"contentChanges", json::array({{{"text", "A2"}}})}})));
    router.analyzerDown();
    CHECK_FALSE(router.analyzerAvailable());

    auto actions = router.analyzerRestarted();
    CHECK(router.analyzerAvailable());
    auto toAnalyzer = sendsTo(actions, RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 3);
    json init = bodyOf(toAnalyzer[0]);
    CHECK(init["method"] == "df/initialize");
    CHECK(init["params"]["rootUri"] == "file:///ws");
    CHECK(init.contains("id"));
    json a = bodyOf(toAnalyzer[1]); // 依 uri 字典序
    CHECK(a["method"] == "df/didOpen");
    CHECK(a["params"]["textDocument"] == json{{"uri", "file:///a.sv"}, {"version", 6}, {"text", "A2"}});
    json b = bodyOf(toAnalyzer[2]);
    CHECK(b["params"]["textDocument"]["uri"] == "file:///b.sv");
    CHECK(sendsTo(actions, RouterPeer::Client).empty());
    CHECK(sendsTo(actions, RouterPeer::Slang).empty());
}

TEST_CASE("Router: client 還沒 initialize 時，analyzerRestarted 只送文件", "[proxy][router]") {
    Router router;
    router.fromClient(msg(notification("textDocument/didOpen",
                                       {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 1}, {"text", "A"}}}})));
    auto toAnalyzer = sendsTo(router.analyzerRestarted(), RouterPeer::Analyzer);
    REQUIRE(toAnalyzer.size() == 1);
    CHECK(bodyOf(toAnalyzer[0])["method"] == "df/didOpen");
}

// ---- slang 重啟（設計稿 05 §4.1，決策 49，P5b） ----

namespace {

/// client 已 initialize、slang 已回應、client 已送 initialized，並開了一份文件。
Router initializedRouter() {
    Router router;
    router.fromClient(msg(request(1, "initialize", {{"rootUri", "file:///ws"}, {"capabilities", json::object()}})));
    router.fromSlang(msg(response(1, {{"capabilities", json::object()}})));
    router.fromClient(msg(notification("initialized")));
    router.fromClient(msg(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///a.sv"}, {"languageId", "systemverilog"}, {"version", 3}, {"text", "A"}}}})));
    return router;
}

/// 同 initializedRouter()，但可指定 file:///a.sv 的內容，用於佔位項目範圍測試。
Router routerWithDoc(const std::string& text) {
    Router router;
    router.fromClient(msg(request(1, "initialize", {{"rootUri", "file:///ws"}, {"capabilities", json::object()}})));
    router.fromSlang(msg(response(1, {{"capabilities", json::object()}})));
    router.fromClient(msg(notification("initialized")));
    router.fromClient(msg(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///a.sv"}, {"languageId", "systemverilog"}, {"version", 3}, {"text", text}}}})));
    return router;
}

/// 分析程序與 slang 都不在，補全當場回答（走「分析程序也不在」那條路徑），回傳 items 陣列。
json placeholderItems(Router& router, const json& position, const std::string& uri = "file:///a.sv") {
    json params{{"textDocument", {{"uri", uri}}}, {"position", position}};
    auto toClient = sendsTo(router.fromClient(msg(request(1, "textDocument/completion", params))), RouterPeer::Client);
    if (toClient.empty())
        return json::array();
    return bodyOf(toClient[0])["result"]["items"];
}

/// 重送序列：slangRestarted() 的 initialize，slang 回應後送出的其餘部分。
struct Resend {
    json initialize;
    std::vector<json> afterInit;
    std::vector<RouterAction> afterInitActions;
};

Resend restart(Router& router, const json& initResult = json{{"capabilities", json::object()}}) {
    Resend r;
    auto start = router.slangRestarted();
    auto toSlang = sendsTo(start, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(sendsTo(start, RouterPeer::Client).empty());
    r.initialize = bodyOf(toSlang[0]);
    r.afterInitActions = router.fromSlang(msg(response(r.initialize["id"], initResult)));
    for (const auto& a : sendsTo(r.afterInitActions, RouterPeer::Slang))
        r.afterInit.push_back(bodyOf(a));
    return r;
}

json errorCodeOf(const RouterAction& action) {
    json j = bodyOf(action);
    return j.contains("error") ? j["error"]["code"] : json();
}

} // namespace

TEST_CASE("Router: client 還沒拿到 initialize 回應、或已送 shutdown，slang 死了不重啟", "[proxy][router][restart]") {
    Router fresh;
    CHECK_FALSE(fresh.slangRestartable());

    Router waiting;
    waiting.fromClient(msg(request(1, "initialize", {{"capabilities", json::object()}})));
    CHECK_FALSE(waiting.slangRestartable());
    waiting.fromSlang(msg(errorResponse(1, -32603)));
    CHECK_FALSE(waiting.slangRestartable()); // initialize 失敗：client 的交握沒成功

    Router ok = initializedRouter();
    CHECK(ok.slangRestartable());
    ok.fromClient(msg(request(9, "shutdown")));
    CHECK_FALSE(ok.slangRestartable());

    Router exited = initializedRouter();
    exited.fromClient(msg(notification("exit")));
    CHECK_FALSE(exited.slangRestartable());
}

TEST_CASE("Router: slang 死了，等它回應的請求回 RequestFailed", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.fromClient(msg(request(10, "textDocument/hover", completionParams())));
    router.fromClient(msg(request("s", "textDocument/definition", completionParams())));
    router.fromClient(msg(request(11, "textDocument/hover", completionParams())));
    router.fromSlang(msg(response(11, nullptr))); // 已回的不再回
    REQUIRE(router.pendingOnSlang() == 2);

    auto actions = router.slangDown();
    auto toClient = sendsTo(actions, RouterPeer::Client);
    REQUIRE(toClient.size() == 2);
    std::multiset<std::string> ids;
    for (const auto& a : toClient) {
        CHECK(errorCodeOf(a) == -32803);
        ids.insert(bodyOf(a)["id"].dump());
    }
    CHECK(ids == std::multiset<std::string>{"10", "\"s\""});
    CHECK(router.pendingOnSlang() == 0);
    CHECK(sendsTo(actions, RouterPeer::Slang).empty());
}

TEST_CASE("Router: slang 死了，等它的補全照 §2.1 收尾", "[proxy][router][restart]") {
    SECTION("notMine：回 slang 的錯誤") {
        Router router = initializedRouter();
        auto c = startCompletion(router, 20);
        router.fromAnalyzer(analyzerAnswer(c.analyzerId, "notMine", json::array()));
        auto toClient = sendsTo(router.slangDown(), RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0])["id"] == 20);
        CHECK(errorCodeOf(toClient[0]) == -32803);
        CHECK(router.pendingCompletions() == 0);
    }
    SECTION("merge：只給 Darkfield 的候選") {
        Router router = initializedRouter();
        auto c = startCompletion(router, 21);
        router.fromAnalyzer(analyzerAnswer(c.analyzerId, "merge", json::array({item("m")})));
        auto toClient = sendsTo(router.slangDown(), RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0])["result"] == json::array({item("m")}));
    }
    SECTION("分析程序還沒回：等分析程序，不先回") {
        Router router = initializedRouter();
        auto c = startCompletion(router, 22);
        CHECK(sendsTo(router.slangDown(), RouterPeer::Client).empty());
        auto toClient = sendsTo(router.fromAnalyzer(analyzerAnswer(c.analyzerId, "notMine", json::array())),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(errorCodeOf(toClient[0]) == -32803);
    }
    SECTION("replace 已回：不再多回") {
        Router router = initializedRouter();
        auto c = startCompletion(router, 23);
        router.fromAnalyzer(analyzerAnswer(c.analyzerId, "replace", json::array({item("r")})));
        CHECK(sendsTo(router.slangDown(), RouterPeer::Client).empty());
        CHECK(router.pendingCompletions() == 0);
    }
}

TEST_CASE("Router: 重送序列——initialize、丟掉回應、initialized、每份文件、最後一次 driver 指令",
          "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.fromClient(msg(notification(
        "textDocument/didOpen",
        {{"textDocument", {{"uri", "file:///b.sv"}, {"languageId", "verilog"}, {"version", 1}, {"text", "B"}}}})));
    json top{{"command", "slang.setTopLevel"}, {"arguments", json::array({"top.sv"})}};
    router.fromClient(msg(request(5, "workspace/executeCommand", top)));
    router.fromSlang(msg(response(5, nullptr)));
    router.slangDown();

    Resend r = restart(router);
    CHECK(r.initialize["method"] == "initialize");
    CHECK(r.initialize["params"]["rootUri"] == "file:///ws");
    CHECK(sendsTo(r.afterInitActions, RouterPeer::Client).empty()); // 回應丟掉，client 已經有一份

    REQUIRE(r.afterInit.size() == 4);
    CHECK(r.afterInit[0]["method"] == "initialized");
    CHECK_FALSE(r.afterInit[0].contains("id"));
    CHECK(r.afterInit[1]["method"] == "textDocument/didOpen");
    CHECK(r.afterInit[1]["params"]["textDocument"] ==
          json{{"uri", "file:///a.sv"}, {"languageId", "systemverilog"}, {"version", 3}, {"text", "A"}});
    // languageId 用 client 原本給的（slang-server 的 TextDocumentItem 要求這個欄位）
    CHECK(r.afterInit[2]["params"]["textDocument"] ==
          json{{"uri", "file:///b.sv"}, {"languageId", "verilog"}, {"version", 1}, {"text", "B"}});
    CHECK(r.afterInit[3]["method"] == "workspace/executeCommand");
    CHECK(r.afterInit[3]["params"] == top);
    REQUIRE(r.afterInit[3].contains("id"));

    // 重送的指令，slang 的回應不轉給 client。
    CHECK(router.fromSlang(msg(response(r.afterInit[3]["id"], nullptr))).empty());
    CHECK(router.slangReady());
}

TEST_CASE("Router: 沒有 driver 指令時重送序列不帶 executeCommand", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    Resend r = restart(router);
    REQUIRE(r.afterInit.size() == 2);
    CHECK(r.afterInit[0]["method"] == "initialized");
    CHECK(r.afterInit[1]["method"] == "textDocument/didOpen");
}

TEST_CASE("Router: 重送完成前 client 送的訊息排隊，接在重送序列後面送出", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    // slang 死掉到重新起來之間（退避期間）送的
    auto change = msg(notification("textDocument/didChange",
                                   {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 4}}},
                                    {"contentChanges", json::array({{{"text", "A4"}}})}}));
    CHECK(sendsTo(router.fromClient(change), RouterPeer::Slang).empty());

    auto start = router.slangRestarted();
    json init = bodyOf(sendsTo(start, RouterPeer::Slang).at(0));
    // 重送開始後、slang 回 initialize 之前送的
    auto hover = msg(request(30, "textDocument/hover", completionParams()));
    CHECK(sendsTo(router.fromClient(hover), RouterPeer::Slang).empty());
    auto cancel = msg(notification("$/cancelRequest", {{"id", 30}}));
    CHECK(sendsTo(router.fromClient(cancel), RouterPeer::Slang).empty());
    auto change2 = msg(notification("textDocument/didChange",
                                    {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 5}}},
                                     {"contentChanges", json::array({{{"text", "A5"}}})}}));
    router.fromClient(change2);
    CHECK_FALSE(router.slangReady());

    auto after = sendsTo(router.fromSlang(msg(response(init["id"], json::object()))), RouterPeer::Slang);
    REQUIRE(after.size() == 5);
    CHECK(bodyOf(after[0])["method"] == "initialized");
    // 重送用「開始重送那一刻」的內容（A4），排隊的 didChange（A5）接在後面，內容一致。
    // 退避期間的 didChange（A4）已含在快照裡，不再重放（P5b 冷讀 #1）。
    CHECK(bodyOf(after[1])["params"]["textDocument"]["text"] == "A4");
    CHECK(after[2].frame == hover.raw);
    CHECK(after[3].frame == cancel.raw);
    CHECK(after[4].frame == change2.raw);
    CHECK(router.slangReady());
    CHECK(router.pendingOnSlang() == 1); // hover 還在等 slang

    // 之後照常直接轉
    auto later = msg(request(31, "textDocument/hover", completionParams()));
    auto direct = router.fromClient(later);
    REQUIRE(sendsTo(direct, RouterPeer::Slang).size() == 1);
    CHECK(sendsTo(direct, RouterPeer::Slang)[0].frame == later.raw);
}

TEST_CASE("Router: 重送途中 slang 又死了，排隊的請求回 RequestFailed、佇列清空", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    router.slangRestarted();
    router.fromClient(msg(request(40, "textDocument/hover", completionParams())));
    auto toClient = sendsTo(router.slangDown(), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0])["id"] == 40);
    CHECK(errorCodeOf(toClient[0]) == -32803);

    // 再起來時不會送出上一輪排隊的東西，也不會把上一輪的 initialize 回應當成這一輪的
    auto start = router.slangRestarted();
    json init = bodyOf(sendsTo(start, RouterPeer::Slang).at(0));
    auto after = sendsTo(router.fromSlang(msg(response(init["id"], json::object()))), RouterPeer::Slang);
    REQUIRE(after.size() == 2); // initialized、a.sv
    for (const auto& a : after)
        CHECK(bodyOf(a)["method"] != "textDocument/hover");
}

TEST_CASE("Router: 上一輪的 initialize 回應遲到，不當成這一輪的", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    json first = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
    router.slangDown();
    json second = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
    CHECK(first["id"] != second["id"]);
    router.fromSlang(msg(response(first["id"], json::object())));
    CHECK_FALSE(router.slangReady());
}

TEST_CASE("Router: slang 沒準備好時的補全，不問 slang，先回 Darkfield 的結果", "[proxy][router][restart]") {
    // initializedRouter() 開了 file:///a.sv，內容是單一字元 "A"。completionParams() 給的
    // position（3, 7）超出文件範圍，換算 offset 時夾到文件結尾（Utf16.h 的規則），
    // 遇到的一路都是識別字元 "A"，所以佔位項目的範圍是 (0,0)–(0,1)，prefix 是 "A"。
    SECTION("notMine：佔位項目加 isIncomplete") {
        Router router = initializedRouter();
        router.slangDown();
        auto actions = router.fromClient(msg(request(50, "textDocument/completion", completionParams())));
        CHECK(sendsTo(actions, RouterPeer::Slang).empty());
        auto analyzer = sendsTo(actions, RouterPeer::Analyzer);
        REQUIRE(analyzer.size() == 1);
        CHECK(router.pendingOnSlang() == 0);
        auto toClient = sendsTo(router.fromAnalyzer(analyzerAnswer(bodyOf(analyzer[0])["id"], "notMine",
                                                                    json::array())),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0]) ==
              response(50, {{"isIncomplete", true},
                           {"items", json::array({notReadyPlaceholder({{"line", 0}, {"character", 0}},
                                                                      {{"line", 0}, {"character", 1}}, "A")})}}));
    }
    SECTION("merge：Darkfield 的候選 + 佔位項目，isIncomplete") {
        Router router = initializedRouter();
        router.slangDown();
        router.slangRestarted(); // 重送途中也一樣
        auto c = startCompletion(router, 51);
        auto toClient = sendsTo(router.fromAnalyzer(analyzerAnswer(c.analyzerId, "merge", json::array({item("m")}))),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0])["result"] ==
              json{{"isIncomplete", true},
                   {"items", json::array({item("m"), notReadyPlaceholder({{"line", 0}, {"character", 0}},
                                                                         {{"line", 0}, {"character", 1}}, "A")})}});
    }
    SECTION("分析程序也不在：當場回佔位項目") {
        Router router = initializedRouter();
        router.analyzerDown();
        router.slangDown();
        auto toClient = sendsTo(router.fromClient(msg(request(52, "textDocument/completion", completionParams()))),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0])["result"]["items"] ==
              json::array({notReadyPlaceholder({{"line", 0}, {"character", 0}}, {{"line", 0}, {"character", 1}},
                                               "A")}));
    }
    SECTION("它的 cancel 不轉給 slang") {
        Router router = initializedRouter();
        router.slangDown();
        startCompletion(router, 53);
        json initReq = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
        router.fromClient(msg(notification("$/cancelRequest", {{"id", 53}})));
        auto init = router.fromSlang(msg(response(initReq["id"], json::object())));
        for (const auto& a : sendsTo(init, RouterPeer::Slang))
            CHECK(bodyOf(a)["method"] != "$/cancelRequest");
    }
}

TEST_CASE("Router: 佔位項目的範圍跟著游標前的識別字", "[proxy][router][restart]") {
    SECTION("游標在識別字中間") {
        Router router = routerWithDoc("abc_1$de");
        router.analyzerDown();
        router.slangDown();
        json items = placeholderItems(router, {{"line", 0}, {"character", 5}});
        REQUIRE(items.size() == 1);
        CHECK(items[0] == notReadyPlaceholder({{"line", 0}, {"character", 0}}, {{"line", 0}, {"character", 5}},
                                              "abc_1"));
    }
    SECTION("游標在識別字結尾") {
        Router router = routerWithDoc("foo bar");
        router.analyzerDown();
        router.slangDown();
        json items = placeholderItems(router, {{"line", 0}, {"character", 7}});
        REQUIRE(items.size() == 1);
        CHECK(items[0] == notReadyPlaceholder({{"line", 0}, {"character", 4}}, {{"line", 0}, {"character", 7}},
                                              "bar"));
    }
    SECTION("游標前有多位元組字元，範圍起點的 character 是 UTF-16 單位不是位元組") {
        // "變" 是 BMP 字元：UTF-8 3 位元組、UTF-16 1 個 code unit，且不是識別字元。
        // 游標在 "abc" 之後：character 4（"變" 佔 1 + "abc" 佔 3）。
        Router router = routerWithDoc("變abc");
        router.analyzerDown();
        router.slangDown();
        json items = placeholderItems(router, {{"line", 0}, {"character", 4}});
        REQUIRE(items.size() == 1);
        CHECK(items[0] == notReadyPlaceholder({{"line", 0}, {"character", 1}}, {{"line", 0}, {"character", 4}},
                                              "abc"));
    }
    SECTION("游標前是 . 或空白：空範圍，newText 是空字串") {
        Router router = routerWithDoc("foo. bar");
        router.analyzerDown();
        router.slangDown();
        json afterDot = placeholderItems(router, {{"line", 0}, {"character", 4}});
        REQUIRE(afterDot.size() == 1);
        CHECK(afterDot[0] == notReadyPlaceholder({{"line", 0}, {"character", 4}}));

        json afterSpace = placeholderItems(router, {{"line", 0}, {"character", 5}});
        REQUIRE(afterSpace.size() == 1);
        CHECK(afterSpace[0] == notReadyPlaceholder({{"line", 0}, {"character", 5}}));
    }
    SECTION("游標超過行尾：範圍終點夾回該行行尾，不跨行") {
        Router router = routerWithDoc("ab\ncd");
        router.analyzerDown();
        router.slangDown();
        json items = placeholderItems(router, {{"line", 0}, {"character", 9}});
        REQUIRE(items.size() == 1);
        CHECK(items[0] == notReadyPlaceholder({{"line", 0}, {"character", 0}}, {{"line", 0}, {"character", 2}},
                                              "ab"));
    }
    SECTION("文件沒開過：空範圍落在請求給的 position，不拿別份文件") {
        Router router = routerWithDoc("abc"); // 開著別份文件，確認不會拿它來算
        router.analyzerDown();
        router.slangDown();
        json items = placeholderItems(router, {{"line", 2}, {"character", 9}}, "file:///missing.sv");
        REQUIRE(items.size() == 1);
        CHECK(items[0] == notReadyPlaceholder({{"line", 2}, {"character", 9}}));
    }
    SECTION("position 形狀不對：維持空清單，不丟例外") {
        Router router = routerWithDoc("abc");
        router.analyzerDown();
        router.slangDown();
        json params{{"textDocument", {{"uri", "file:///a.sv"}}}, {"position", {{"line", "x"}, {"character", 1}}}};
        auto toClient = sendsTo(router.fromClient(msg(request(1, "textDocument/completion", params))),
                                RouterPeer::Client);
        REQUIRE(toClient.size() == 1);
        CHECK(bodyOf(toClient[0])["result"] == json{{"isIncomplete", true}, {"items", json::array()}});
    }
}

TEST_CASE("Router: 放棄重啟後，請求當場回 RequestFailed，shutdown 回 null，通知丟掉", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.fromClient(msg(request(60, "textDocument/hover", completionParams())));
    router.slangDown();
    router.slangRestarted();
    router.fromClient(msg(request(61, "textDocument/hover", completionParams())));
    auto gaveUp = sendsTo(router.slangDown(), RouterPeer::Client);
    REQUIRE(gaveUp.size() == 1); // 61；60 在第一次 slangDown 就回過了
    router.slangGaveUp();

    auto hover = router.fromClient(msg(request(62, "textDocument/hover", completionParams())));
    CHECK(sendsTo(hover, RouterPeer::Slang).empty());
    auto toClient = sendsTo(hover, RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(errorCodeOf(toClient[0]) == -32803);

    auto change = router.fromClient(msg(notification("textDocument/didChange",
                                                     {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 9}}},
                                                      {"contentChanges", json::array({{{"text", "A9"}}})}})));
    CHECK(sendsTo(change, RouterPeer::Slang).empty());
    CHECK(sendsTo(change, RouterPeer::Client).empty());
    CHECK(router.documents().find("file:///a.sv")->text == "A9"); // 分析程序那一路照常

    auto shutdown = sendsTo(router.fromClient(msg(request(63, "shutdown"))), RouterPeer::Client);
    REQUIRE(shutdown.size() == 1);
    CHECK(bodyOf(shutdown[0]) == response(63, nullptr));
    CHECK(router.pendingOnSlang() == 0);
}

TEST_CASE("Router: slang 重複註冊同一個 id，代理自己回 slang，不轉給 client", "[proxy][router][restart]") {
    Router router = initializedRouter();
    json reg{{"registrations",
              json::array({{{"id", "slang-server-file-watcher"}, {"method", "workspace/didChangeWatchedFiles"}}})}};
    auto first = router.fromSlang(msg(request(0, "client/registerCapability", reg)));
    REQUIRE(sendsTo(first, RouterPeer::Client).size() == 1);
    CHECK(sendsTo(first, RouterPeer::Slang).empty());

    auto again = router.fromSlang(msg(request(0, "client/registerCapability", reg)));
    CHECK(sendsTo(again, RouterPeer::Client).empty());
    auto toSlang = sendsTo(again, RouterPeer::Slang);
    REQUIRE(toSlang.size() == 1);
    CHECK(bodyOf(toSlang[0]) == response(0, nullptr));

    // 其中有一個新的 id：整則轉給 client
    json mixed{{"registrations", json::array({reg["registrations"][0],
                                              {{"id", "other"}, {"method", "workspace/didChangeWatchedFiles"}}})}};
    CHECK(sendsTo(router.fromSlang(msg(request(0, "client/registerCapability", mixed))), RouterPeer::Client).size() == 1);

    // 取消註冊之後再註冊，要再轉
    json unreg{{"unregisterations", json::array({{{"id", "slang-server-file-watcher"},
                                                   {"method", "workspace/didChangeWatchedFiles"}}})}};
    CHECK(sendsTo(router.fromSlang(msg(request(0, "client/unregisterCapability", unreg))), RouterPeer::Client).size() == 1);
    CHECK(sendsTo(router.fromSlang(msg(request(0, "client/registerCapability", reg))), RouterPeer::Client).size() == 1);
}

TEST_CASE("Router: 重送期間 slang 的 showMessage 改成 logMessage，重送完成後照常", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    json init = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
    json params{{"type", 2}, {"message", "client version unknown"}};
    auto during = sendsTo(router.fromSlang(msg(notification("window/showMessage", params))), RouterPeer::Client);
    REQUIRE(during.size() == 1);
    CHECK(bodyOf(during[0]) == notification("window/logMessage", params));

    router.fromSlang(msg(response(init["id"], json::object())));
    auto show = msg(notification("window/showMessage", params));
    auto after = sendsTo(router.fromSlang(show), RouterPeer::Client);
    REQUIRE(after.size() == 1);
    CHECK(after[0].frame == show.raw);
}

TEST_CASE("Router: 退避期間送來的請求排隊，slangRestarted 不丟掉它們", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    auto hover = msg(request(70, "textDocument/hover", completionParams()));
    CHECK(router.fromClient(hover).empty());
    auto start = router.slangRestarted();
    CHECK(sendsTo(start, RouterPeer::Client).empty()); // 不回錯誤
    json init = bodyOf(sendsTo(start, RouterPeer::Slang).at(0));
    auto after = sendsTo(router.fromSlang(msg(response(init["id"], json::object()))), RouterPeer::Slang);
    REQUIRE_FALSE(after.empty());
    CHECK(after.back().frame == hover.raw);
    CHECK(router.pendingOnSlang() == 1);
}

TEST_CASE("Router: slang 沒準備好時的 shutdown 由代理回 null，之後不再重啟", "[proxy][router][restart]") {
    Router router = initializedRouter();
    router.slangDown();
    auto toClient = sendsTo(router.fromClient(msg(request(80, "shutdown"))), RouterPeer::Client);
    REQUIRE(toClient.size() == 1);
    CHECK(bodyOf(toClient[0]) == response(80, nullptr));
    CHECK_FALSE(router.slangRestartable());
    CHECK(router.pendingOnSlang() == 0);
}

TEST_CASE("Router: 退避期間的增量 didChange 不重放：重送的 didOpen 已經含有它（冷讀 P5b #1）",
          "[proxy][router][restart]") {
    Router router = initializedRouter(); // a.sv 內容 "A"
    router.slangDown();
    // 帶 range 的增量編輯，重放兩次不冪等："A" → "AB" → "ABB"
    auto insert = [](int version) {
        return msg(notification("textDocument/didChange",
                                {{"textDocument", {{"uri", "file:///a.sv"}, {"version", version}}},
                                 {"contentChanges", json::array({{{"range", {{"start", {{"line", 0}, {"character", 1}}},
                                                                             {"end", {{"line", 0}, {"character", 1}}}}},
                                                                  {"text", "B"}}})}}));
    };
    // 存檔帶全文（slang-server 宣告 save.includeText，SlangServer.cpp:242）
    auto save = [](const std::string& text) {
        return msg(notification("textDocument/didSave", {{"textDocument", {{"uri", "file:///a.sv"}}}, {"text", text}}));
    };
    router.fromClient(insert(4));  // "AB"
    router.fromClient(save("AB"));
    router.fromClient(insert(5));  // "ABB"
    router.fromClient(msg(notification("textDocument/didOpen",
                                       {{"textDocument", {{"uri", "file:///c.sv"}, {"languageId", "systemverilog"},
                                                          {"version", 1}, {"text", "C"}}}})));
    router.fromClient(msg(notification("textDocument/didClose", {{"textDocument", {{"uri", "file:///c.sv"}}}})));

    json init = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
    router.fromClient(insert(6));  // 重送開始之後的："ABBB"，要接在後面送（它之後不能再有存檔，否則全文會蓋掉損壞）
    auto after = sendsTo(router.fromSlang(msg(response(init["id"], json::object()))), RouterPeer::Slang);

    // 照 slang-server 的語意依序套用新 slang 收到的文件訊息：didSave 的全文與手上的內容不同時，
    // 用存檔全文覆寫（SlangServer.cpp:916-924，冷讀 P5b 第二輪 #1）。結果必須等於 client 的內容。
    DocumentStore replay;
    int saves = 0;
    for (const auto& a : after) {
        json j = bodyOf(a);
        std::string m = j.value("method", "");
        if (m == "textDocument/didOpen") {
            applyDocumentNotification(replay, DocumentNotification::DidOpen, j["params"]);
        }
        else if (m == "textDocument/didChange") {
            applyDocumentNotification(replay, DocumentNotification::DidChange, j["params"]);
        }
        else if (m == "textDocument/didClose") {
            CHECK(applyDocumentNotification(replay, DocumentNotification::DidClose, j["params"]));
        }
        else if (m == "textDocument/didSave") {
            ++saves;
            std::string uri = j["params"]["textDocument"]["uri"];
            const Document* doc = replay.find(uri);
            REQUIRE(doc);
            std::string saved = j["params"]["text"];
            if (doc->text != saved)
                replay.open(uri, saved, doc->version);
        }
    }
    REQUIRE(replay.find("file:///a.sv"));
    CHECK(replay.find("file:///a.sv")->text == "ABBB");
    CHECK(router.documents().find("file:///a.sv")->text == "ABBB");
    CHECK_FALSE(replay.find("file:///c.sv"));
    // 退避期間的存檔由快照帶過（新 slang 啟動時整個重新分析），不重放
    CHECK(saves == 0);
}

TEST_CASE("Router: 重送開始之後的 didChange 與 didSave 照順序送出，全文與新 slang 的內容一致（冷讀 P5b 第三輪 #1）",
          "[proxy][router][restart]") {
    Router router = initializedRouter(); // a.sv 內容 "A"
    router.slangDown();
    json init = bodyOf(sendsTo(router.slangRestarted(), RouterPeer::Slang).at(0));
    router.fromClient(msg(notification(
        "textDocument/didChange",
        {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 4}}},
         {"contentChanges", json::array({{{"range", {{"start", {{"line", 0}, {"character", 1}}},
                                                     {"end", {{"line", 0}, {"character", 1}}}}},
                                          {"text", "B"}}})}})));
    auto save = msg(notification("textDocument/didSave", {{"textDocument", {{"uri", "file:///a.sv"}}}, {"text", "AB"}}));
    router.fromClient(save);
    auto after = sendsTo(router.fromSlang(msg(response(init["id"], json::object()))), RouterPeer::Slang);

    // 照 slang-server 的語意重播：存檔全文與手上的內容不同就覆寫（SlangServer.cpp:916-924）。
    DocumentStore replay;
    int saves = 0;
    bool overwritten = false;
    for (const auto& a : after) {
        json j = bodyOf(a);
        std::string m = j.value("method", "");
        if (m == "textDocument/didOpen") {
            applyDocumentNotification(replay, DocumentNotification::DidOpen, j["params"]);
        }
        else if (m == "textDocument/didChange") {
            applyDocumentNotification(replay, DocumentNotification::DidChange, j["params"]);
        }
        else if (m == "textDocument/didSave") {
            ++saves;
            CHECK(a.frame == save.raw);
            const Document* doc = replay.find("file:///a.sv");
            REQUIRE(doc);
            overwritten = doc->text != j["params"]["text"].get<std::string>();
        }
    }
    CHECK(saves == 1);       // 重送開始之後的存檔不被快照吞掉
    CHECK_FALSE(overwritten); // 送到時新 slang 的內容已經是 "AB"，不觸發覆寫
    REQUIRE(replay.find("file:///a.sv"));
    CHECK(replay.find("file:///a.sv")->text == "AB");
}

// ---- §4 診斷合併（設計稿 08 §4.2，D1–D9）----

namespace {

json diagItem(const std::string& code, int severity = 1) {
    return json{{"code", code},
               {"severity", severity},
               {"message", code},
               {"range", {{"start", {{"line", 0}, {"character", 0}}}, {"end", {{"line", 0}, {"character", 1}}}}}};
}

json slangPublish(const std::string& uri, const json& diagnostics, std::optional<int> version = std::nullopt) {
    json params{{"uri", uri}, {"diagnostics", diagnostics}};
    if (version)
        params["version"] = *version;
    return notification("textDocument/publishDiagnostics", params);
}

json dfPublish(const std::string& uri, const json& diagnostics) {
    return notification("df/publishDiagnostics", {{"uri", uri}, {"diagnostics", diagnostics}});
}

} // namespace

TEST_CASE("Router D1: slang 送診斷，Darkfield 沒有——原樣轉送", "[proxy][router][diag]") {
    Router router;
    auto in = msg(slangPublish("file:///a.sv", json::array({diagItem("X")}), 3));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].to == RouterPeer::Client);
    CHECK(actions[0].frame == in.raw); // raw 一個位元組都不改
}

TEST_CASE("Router D1: Darkfield 曾經有過但已清空——slang 的通知仍原樣轉送", "[proxy][router][diag]") {
    Router router;
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")}))));
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array())));
    auto in = msg(slangPublish("file:///a.sv", json::array({diagItem("X")})));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].frame == in.raw);
}

TEST_CASE("Router D2: slang 送診斷，Darkfield 非空——送合併，拿掉 version", "[proxy][router][diag]") {
    Router router;
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")}))));
    auto in = msg(slangPublish("file:///a.sv", json::array({diagItem("SYNTAX")}), 3));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].to == RouterPeer::Client);
    CHECK(actions[0].frame != in.raw);
    json out = bodyOf(actions[0]);
    CHECK(out["method"] == "textDocument/publishDiagnostics");
    CHECK(out["params"]["uri"] == "file:///a.sv");
    CHECK_FALSE(out["params"].contains("version"));
    REQUIRE(out["params"]["diagnostics"].size() == 2);
    CHECK(out["params"]["diagnostics"][0]["code"] == "SYNTAX");    // slang 在前
    CHECK(out["params"]["diagnostics"][1]["code"] == "CFGDB-001"); // Darkfield 在後
}

TEST_CASE("Router D3: 分析程序送非空診斷——記下並送合併（沒有 slangParams 時底是 {uri}）",
          "[proxy][router][diag]") {
    Router router;
    auto actions = router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")}))));
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].to == RouterPeer::Client);
    json out = bodyOf(actions[0]);
    CHECK(out["params"]["uri"] == "file:///a.sv");
    REQUIRE(out["params"]["diagnostics"].size() == 1);
    CHECK(out["params"]["diagnostics"][0]["code"] == "CFGDB-001");
}

TEST_CASE("Router D4: 分析程序清空、之前非空——有 slangParams 就原樣重送 slang 那一則",
          "[proxy][router][diag]") {
    Router router;
    auto slangIn = msg(slangPublish("file:///a.sv", json::array({diagItem("SYNTAX")}), 5));
    router.fromSlang(slangIn); // D1：Darkfield 還沒有
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")})))); // D3
    auto actions = router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array())));         // D4
    REQUIRE(actions.size() == 1);
    json out = bodyOf(actions[0]);
    CHECK(out["method"] == "textDocument/publishDiagnostics");
    CHECK(out["params"]["uri"] == "file:///a.sv");
    REQUIRE(out["params"]["diagnostics"].size() == 1);
    CHECK(out["params"]["diagnostics"][0]["code"] == "SYNTAX");
    CHECK(out["params"].contains("version")); // 重送 slang 原本那一則，version 還在（沒有拿掉）
}

TEST_CASE("Router D4: 分析程序清空、之前非空，沒有 slangParams——送空診斷", "[proxy][router][diag]") {
    Router router;
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")})))); // D3
    auto actions = router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array())));         // D4
    REQUIRE(actions.size() == 1);
    json out = bodyOf(actions[0]);
    CHECK(out["params"]["uri"] == "file:///a.sv");
    CHECK(out["params"].at("diagnostics").empty());
}

TEST_CASE("Router D5: 分析程序送空、之前就沒有——不送任何東西", "[proxy][router][diag]") {
    Router router;
    auto actions = router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array())));
    CHECK(actions.empty());
}

TEST_CASE("Router D6: client didClose 之後，slang 的通知走 D1 原樣轉送", "[proxy][router][diag]") {
    Router router;
    router.fromClient(msg(notification(
        "textDocument/didOpen",
        {{"textDocument",
          {{"uri", "file:///a.sv"}, {"languageId", "systemverilog"}, {"version", 1}, {"text", "x"}}}})));
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")})))); // D3：非空
    router.fromClient(
        msg(notification("textDocument/didClose", {{"textDocument", {{"uri", "file:///a.sv"}}}})));
    auto in = msg(slangPublish("file:///a.sv", json::array()));
    auto actions = router.fromSlang(in);
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].frame == in.raw); // D6 刪掉狀態之後，D1 原樣轉送
}

TEST_CASE("Router D7: 分析程序放棄——只清掉非空的 uri，狀態全部清空", "[proxy][router][diag]") {
    Router router;
    auto slangIn = msg(slangPublish("file:///a.sv", json::array({diagItem("SYNTAX")}), 9));
    router.fromSlang(slangIn);
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")}))));
    router.fromAnalyzer(msg(dfPublish("file:///b.sv", json::array()))); // 一直是空的（D5）

    auto actions = router.analyzerGaveUp();
    REQUIRE(actions.size() == 1); // 只有 a.sv 有非空 dfDiagnostics，走一次 D4
    json out = bodyOf(actions[0]);
    CHECK(out["params"]["uri"] == "file:///a.sv");
    REQUIRE(out["params"]["diagnostics"].size() == 1);
    CHECK(out["params"]["diagnostics"][0]["code"] == "SYNTAX");

    // 狀態已全部清掉：之後 slang 送同一個 uri 的通知走 D1 原樣轉送。
    auto in2 = msg(slangPublish("file:///a.sv", json::array()));
    auto after = router.fromSlang(in2);
    REQUIRE(after.size() == 1);
    CHECK(after[0].frame == in2.raw);
}

TEST_CASE("Router D8: 分析程序暫時性死掉不動診斷狀態", "[proxy][router][diag]") {
    Router router;
    router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array({diagItem("CFGDB-001")}))));
    router.analyzerDown(); // 暫時性死掉：不該清掉 diagByUri_
    // 沒有直接的 getter，用行為佐證：再送一次空診斷走 D4（代表「之前非空」的狀態還在），
    // 若 analyzerDown 誤清掉了狀態，這裡會變成 D5（不送任何東西）。
    auto actions = router.fromAnalyzer(msg(dfPublish("file:///a.sv", json::array())));
    REQUIRE(actions.size() == 1);
    json out = bodyOf(actions[0]);
    CHECK(out["params"].at("diagnostics").empty());
}

TEST_CASE("Router D9: 分析程序送形狀不對或不認得的通知——丟掉，不崩潰", "[proxy][router][diag]") {
    Router router;
    std::vector<RouterMessage> inputs = {
        msg(notification("df/somethingElse", {{"uri", "file:///a.sv"}, {"diagnostics", json::array()}})),
        msg(notification("df/publishDiagnostics", {{"diagnostics", json::array()}})),        // 沒有 uri
        msg(notification("df/publishDiagnostics", {{"uri", "file:///a.sv"}})),                // 沒有 diagnostics
        msg(notification("df/publishDiagnostics", {{"uri", 3}, {"diagnostics", json::array()}})), // uri 不是字串
        msg(notification("df/publishDiagnostics", {{"uri", "file:///a.sv"}, {"diagnostics", "x"}})), // 不是陣列
    };
    for (const auto& in : inputs) {
        INFO(in.body);
        CHECK(router.fromAnalyzer(in).empty());
    }
}
