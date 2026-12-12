#include "lsp/DocumentMessages.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace darkfield {

namespace {

using json = nlohmann::ordered_json;

std::optional<std::string> stringField(const json& j, const char* key) {
    if (!j.is_object())
        return std::nullopt;
    auto it = j.find(key);
    if (it == j.end() || !it->is_string())
        return std::nullopt;
    return it->get<std::string>();
}

/// LSP 的 uinteger（規格上限 2^31 - 1，這裡寬鬆地收到 uint32 的範圍）。解析來的 JSON 非負數是
/// unsigned，程式裡建的 JSON 是 signed，兩種都收；負數與超出 uint32 的不收。
std::optional<uint32_t> uintegerOf(const json& j) {
    if (j.is_number_unsigned()) {
        uint64_t v = j.get<uint64_t>();
        return v <= UINT32_MAX ? std::optional<uint32_t>(uint32_t(v)) : std::nullopt;
    }
    if (j.is_number_integer()) {
        int64_t v = j.get<int64_t>();
        return v >= 0 && v <= int64_t(UINT32_MAX) ? std::optional<uint32_t>(uint32_t(v)) : std::nullopt;
    }
    return std::nullopt;
}

std::optional<Utf16Position> positionOf(const json& j) {
    if (!j.is_object())
        return std::nullopt;
    auto line = j.find("line");
    auto character = j.find("character");
    if (line == j.end() || character == j.end())
        return std::nullopt;
    auto l = uintegerOf(*line);
    auto c = uintegerOf(*character);
    if (!l || !c)
        return std::nullopt;
    return Utf16Position{*l, *c};
}

/// 只查一次：先 value() 判斷再 operator[] 取值的話，鍵不存在時 operator[] 會插入 null，
/// get 就丟例外（P4 第一輪冷讀 #1）。
int64_t versionOf(const json& doc) {
    if (!doc.is_object())
        return 0;
    auto it = doc.find("version");
    return it != doc.end() && it->is_number_integer() ? it->get<int64_t>() : 0;
}

const json& member(const json& j, const char* key) {
    static const json null;
    if (!j.is_object())
        return null;
    auto it = j.find(key);
    return it == j.end() ? null : *it;
}

} // namespace

bool applyDocumentNotification(DocumentStore& store, DocumentNotification kind,
                               const json& params) {
    const json& doc = member(params, "textDocument");
    auto uri = stringField(doc, "uri");
    if (!uri)
        return false;

    switch (kind) {
    case DocumentNotification::DidOpen: {
        auto text = stringField(doc, "text");
        if (!text)
            return false;
        store.open(*uri, *text, versionOf(doc));
        return true;
    }
    case DocumentNotification::DidChange: {
        const json& changes = member(params, "contentChanges");
        if (!changes.is_array())
            return false;
        std::vector<DocumentChange> parsed;
        for (const json& c : changes) {
            auto text = stringField(c, "text");
            if (!text)
                return false;
            DocumentChange change;
            change.text = *text;
            if (c.contains("range")) {
                const json& r = c["range"];
                auto start = positionOf(member(r, "start"));
                auto end = positionOf(member(r, "end"));
                if (!start || !end)
                    return false;
                change.range = Utf16Range{*start, *end};
            }
            parsed.push_back(std::move(change));
        }
        return store.change(*uri, versionOf(doc), parsed) == DocumentStore::ChangeResult::Applied;
    }
    case DocumentNotification::DidClose:
        return store.close(*uri);
    }
    return false;
}

} // namespace darkfield
