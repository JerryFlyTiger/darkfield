// applyDocumentNotification 單元測試（LSP 3.17 "Text Document Synchronization"）。
// Router 與 Analyzer 共用它，所以兩邊對畸形輸入的反應也在這裡固定下來。

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "lsp/DocumentMessages.h"

using namespace darkfield;
using json = nlohmann::ordered_json;
using K = DocumentNotification;

TEST_CASE("DocumentMessages: didOpen、didChange、didClose", "[proxy][documents]") {
    DocumentStore store;
    CHECK(applyDocumentNotification(
        store, K::DidOpen, {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 3}, {"text", "abc"}}}}));
    REQUIRE(store.find("file:///a.sv"));
    CHECK(store.find("file:///a.sv")->version == 3);

    CHECK(applyDocumentNotification(
        store, K::DidChange,
        {{"textDocument", {{"uri", "file:///a.sv"}, {"version", 4}}},
         {"contentChanges", json::array({{{"range", {{"start", {{"line", 0}, {"character", 1}}},
                                                     {"end", {{"line", 0}, {"character", 2}}}}},
                                          {"text", "X"}},
                                         {{"text", "whole"}}})}}));
    CHECK(store.find("file:///a.sv")->text == "whole");
    CHECK(store.find("file:///a.sv")->version == 4);

    CHECK(applyDocumentNotification(store, K::DidClose, {{"textDocument", {{"uri", "file:///a.sv"}}}}));
    CHECK_FALSE(store.find("file:///a.sv"));
    CHECK_FALSE(applyDocumentNotification(store, K::DidClose, {{"textDocument", {{"uri", "file:///a.sv"}}}}));
}

TEST_CASE("DocumentMessages: 沒有 version 當 0，不丟掉通知", "[proxy][documents]") {
    DocumentStore store;
    CHECK(applyDocumentNotification(store, K::DidOpen,
                                    {{"textDocument", {{"uri", "file:///a.sv"}, {"text", "abc"}}}}));
    CHECK(store.find("file:///a.sv")->version == 0);
    CHECK(applyDocumentNotification(store, K::DidChange,
                                    {{"textDocument", {{"uri", "file:///a.sv"}}},
                                     {"contentChanges", json::array({{{"text", "new"}}})}}));
    CHECK(store.find("file:///a.sv")->text == "new");
}

TEST_CASE("DocumentMessages: 形狀不對不套用、不丟例外", "[proxy][documents]") {
    DocumentStore store;
    store.open("file:///a.sv", "abc", 1);
    std::vector<std::pair<K, json>> bad = {
        {K::DidOpen, json(nullptr)},
        {K::DidOpen, {{"textDocument", "x"}}},
        {K::DidOpen, {{"textDocument", {{"uri", "file:///b.sv"}, {"text", 5}}}}},
        {K::DidChange, {{"textDocument", {{"uri", "file:///a.sv"}}}, {"contentChanges", 5}}},
        {K::DidChange, {{"textDocument", {{"uri", "file:///a.sv"}}}, {"contentChanges", json::array({5})}}},
        {K::DidChange, {{"textDocument", {{"uri", "file:///a.sv"}}},
                        {"contentChanges", json::array({{{"text", "ok"}}, {{"range", "x"}, {"text", "bad"}}})}}},
        {K::DidChange, {{"textDocument", {{"uri", "file:///a.sv"}}},
                        {"contentChanges", json::array({{{"range", {{"start", {{"line", -1}, {"character", 0}}},
                                                                    {"end", {{"line", 0}, {"character", 0}}}}},
                                                         {"text", "x"}}})}}},
        {K::DidChange, {{"textDocument", {{"uri", "file:///nope.sv"}}},
                        {"contentChanges", json::array({{{"text", "x"}}})}}},
        {K::DidClose, {{"textDocument", {{"uri", 3}}}}},
    };
    for (const auto& [kind, params] : bad) {
        INFO(params.dump());
        CHECK_FALSE(applyDocumentNotification(store, kind, params));
    }
    CHECK(store.find("file:///a.sv")->text == "abc"); // 壞掉的那批一筆都沒套
    CHECK(store.size() == 1);
}
