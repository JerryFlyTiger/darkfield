#include "lsp/DocumentStore.h"

namespace darkfield {

void DocumentStore::open(std::string uri, std::string text, int64_t version) {
    documents_.insert_or_assign(std::move(uri), Document{std::move(text), version});
}

DocumentStore::ChangeResult DocumentStore::change(std::string_view uri, int64_t version,
                                                  std::span<const DocumentChange> changes) {
    auto it = documents_.find(uri);
    if (it == documents_.end())
        return ChangeResult::UnknownDocument;

    // 在副本上套用，全部成功才換上去（全有或全無）。
    std::string text = it->second.text;
    for (const DocumentChange& change : changes) {
        if (!change.range) {
            text = change.text;
            continue;
        }
        size_t begin = utf16PositionToOffset(text, change.range->start);
        size_t end = utf16PositionToOffset(text, change.range->end);
        if (begin > end)
            return ChangeResult::InvalidRange;
        text.replace(begin, end - begin, change.text);
    }
    it->second.text = std::move(text);
    it->second.version = version;
    return ChangeResult::Applied;
}

bool DocumentStore::close(std::string_view uri) {
    auto it = documents_.find(uri);
    if (it == documents_.end())
        return false;
    documents_.erase(it);
    return true;
}

const Document* DocumentStore::find(std::string_view uri) const {
    auto it = documents_.find(uri);
    return it == documents_.end() ? nullptr : &it->second;
}

std::vector<std::string> DocumentStore::uris() const {
    std::vector<std::string> out;
    out.reserve(documents_.size());
    for (const auto& [uri, doc] : documents_)
        out.push_back(uri);
    return out;
}

} // namespace darkfield
