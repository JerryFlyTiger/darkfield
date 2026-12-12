#include "proxy/Framing.h"

#include <charconv>
#include <cstdint>
#include <optional>

namespace darkfield {

namespace {

constexpr std::string_view kHeaderEnd = "\r\n\r\n";
constexpr std::string_view kLineEnd = "\r\n";

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
        if (lower(a[i]) != lower(b[i]))
            return false;
    }
    return true;
}

std::string_view trimWhitespace(std::string_view s) {
    // HTTP 的 OWS 只有空白與 tab（RFC 9110 §5.6.3）。
    auto isOws = [](char c) { return c == ' ' || c == '\t'; };
    while (!s.empty() && isOws(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && isOws(s.back()))
        s.remove_suffix(1);
    return s;
}

/// 十進位非負整數，整段都要是數字。空字串、正負號、溢位都回 nullopt。
std::optional<uint64_t> parseLength(std::string_view s) {
    if (s.empty())
        return std::nullopt;
    uint64_t value = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || end != s.data() + s.size())
        return std::nullopt;
    return value;
}

} // namespace

std::string encodeFrame(std::string_view body) {
    std::string out = "Content-Length: " + std::to_string(body.size());
    out += kHeaderEnd;
    out += body;
    return out;
}

FrameDecoder::FrameDecoder(size_t maxHeaderBytes, size_t maxBodyBytes)
    : maxHeaderBytes_(maxHeaderBytes), maxBodyBytes_(maxBodyBytes) {}

void FrameDecoder::feed(std::string_view bytes) {
    if (!error_.empty())
        return;
    // 已取走的前綴累積多了才搬移，避免每則訊息都整段複製。
    if (consumed_ > 0 && consumed_ * 2 >= buffer_.size()) {
        buffer_.erase(0, consumed_);
        consumed_ = 0;
    }
    buffer_.append(bytes);
}

FrameDecoder::Result FrameDecoder::next() {
    auto fail = [this](std::string message) {
        error_ = std::move(message);
        return Result{Status::Error, {}, {}, error_};
    };
    if (!error_.empty())
        return Result{Status::Error, {}, {}, error_};

    std::string_view pending = std::string_view(buffer_).substr(consumed_);
    size_t headerEnd = pending.find(kHeaderEnd);
    if (headerEnd == std::string_view::npos) {
        if (pending.size() > maxHeaderBytes_)
            return fail("header 超過 " + std::to_string(maxHeaderBytes_) + " bytes 仍沒有結尾");
        return Result{};
    }
    size_t headerBytes = headerEnd + kHeaderEnd.size();
    if (headerBytes > maxHeaderBytes_)
        return fail("header 超過 " + std::to_string(maxHeaderBytes_) + " bytes");

    std::optional<uint64_t> contentLength;
    std::string_view headers = pending.substr(0, headerEnd);
    while (!headers.empty()) {
        size_t lineEnd = headers.find(kLineEnd);
        std::string_view line = headers.substr(0, lineEnd);
        headers = lineEnd == std::string_view::npos ? std::string_view{}
                                                    : headers.substr(lineEnd + kLineEnd.size());
        size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            return fail("header 行沒有冒號");
        if (!equalsIgnoreCase(line.substr(0, colon), "Content-Length"))
            continue; // 其他 header（Content-Type）照收不管
        if (contentLength)
            return fail("Content-Length 重複出現");
        contentLength = parseLength(trimWhitespace(line.substr(colon + 1)));
        if (!contentLength)
            return fail("Content-Length 不是十進位非負整數");
    }
    if (!contentLength)
        return fail("缺少 Content-Length");
    if (*contentLength > maxBodyBytes_)
        return fail("Content-Length 超過上限 " + std::to_string(maxBodyBytes_));

    size_t bodyBytes = size_t(*contentLength);
    if (pending.size() - headerBytes < bodyBytes)
        return Result{};

    Result result;
    result.status = Status::Message;
    result.raw = std::string(pending.substr(0, headerBytes + bodyBytes));
    result.body = result.raw.substr(headerBytes);
    consumed_ += headerBytes + bodyBytes;
    if (consumed_ == buffer_.size()) {
        buffer_.clear();
        consumed_ = 0;
    }
    return result;
}

} // namespace darkfield
