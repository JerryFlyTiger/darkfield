#pragma once

// 帶 `▮` 游標記號的測試文字的共用輔助（CompletionSiteTests.cpp、
// ConfigDbCompletionTests.cpp 都要用，見 docs/design/04-config-db-completion.md §6 S3）。

#include <string>
#include <string_view>

namespace darkfield::test {

inline constexpr std::string_view CursorMarker = "\xE2\x96\xAE"; // ▮，UTF-8 3 bytes

struct MarkedCursor {
    std::string text;
    size_t offset;
};

/// 拿掉文字裡的 `▮`，回傳剩下的文字與它原本所在的 byte offset。
/// 找不到記號時 offset 設成 text.size()（配合「找不到記號 = 游標在檔尾」的測法）。
inline MarkedCursor splitCursor(std::string_view marked) {
    size_t pos = marked.find(CursorMarker);
    if (pos == std::string_view::npos)
        return MarkedCursor{std::string(marked), marked.size()};

    std::string text;
    text.reserve(marked.size());
    text.append(marked.substr(0, pos));
    text.append(marked.substr(pos + CursorMarker.size()));
    return MarkedCursor{std::move(text), pos};
}

} // namespace darkfield::test
