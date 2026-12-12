// FrameDecoder / encodeFrame 單元測試（設計稿 05 §5：切在 header 中間、一次讀到多則、
// Content-Length 錯誤）。規則依 LSP 3.17 "Base Protocol"。

#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "proxy/Framing.h"

using namespace darkfield;
using Status = FrameDecoder::Status;

namespace {

/// 把 decoder 裡目前能取出的訊息全部取出，遇到 NeedMore 或 Error 就停。
std::vector<FrameDecoder::Result> drain(FrameDecoder& decoder) {
    std::vector<FrameDecoder::Result> out;
    while (true) {
        auto r = decoder.next();
        bool stop = r.status != Status::Message;
        out.push_back(std::move(r));
        if (stop)
            return out;
    }
}

FrameDecoder::Result decodeOne(std::string_view bytes) {
    FrameDecoder decoder;
    decoder.feed(bytes);
    return decoder.next();
}

} // namespace

TEST_CASE("Framing: encodeFrame 只寫 Content-Length", "[proxy][framing]") {
    CHECK(encodeFrame("{}") == "Content-Length: 2\r\n\r\n{}");
    CHECK(encodeFrame("") == "Content-Length: 0\r\n\r\n");
    // 以位元組計，不是字元數：「中」是 3 bytes。
    CHECK(encodeFrame("\"中\"") == "Content-Length: 5\r\n\r\n\"中\"");
}

TEST_CASE("Framing: 一次 feed 一則完整訊息", "[proxy][framing]") {
    std::string frame = encodeFrame(R"({"jsonrpc":"2.0"})");
    FrameDecoder decoder;
    decoder.feed(frame);
    auto r = decoder.next();
    REQUIRE(r.status == Status::Message);
    CHECK(r.body == R"({"jsonrpc":"2.0"})");
    CHECK(r.raw == frame);
    CHECK(decoder.buffered() == 0);
    CHECK(decoder.next().status == Status::NeedMore);
}

TEST_CASE("Framing: encode 再 decode 回到原內容", "[proxy][framing]") {
    for (std::string body : {std::string{}, std::string{"x"}, std::string{"中文 😀"},
                             std::string(100000, 'a')}) {
        auto r = decodeOne(encodeFrame(body));
        REQUIRE(r.status == Status::Message);
        CHECK(r.body == body);
    }
}

TEST_CASE("Framing: 每次只 feed 一個位元組，結果與整批相同", "[proxy][framing]") {
    std::string bytes = encodeFrame(R"({"a":1})") + encodeFrame(R"({"b":2})");
    FrameDecoder decoder;
    std::vector<std::string> bodies;
    for (char c : bytes) {
        decoder.feed(std::string_view(&c, 1));
        for (auto& r : drain(decoder)) {
            REQUIRE(r.status != Status::Error);
            if (r.status == Status::Message)
                bodies.push_back(r.body);
        }
    }
    CHECK(bodies == std::vector<std::string>{R"({"a":1})", R"({"b":2})"});
    CHECK(decoder.buffered() == 0);
}

TEST_CASE("Framing: 切在各個邊界", "[proxy][framing]") {
    std::string frame = encodeFrame(R"({"id":1})");
    // 每一個切點：header 中間、"\r\n\r\n" 中間、body 中間。
    for (size_t cut = 0; cut <= frame.size(); ++cut) {
        FrameDecoder decoder;
        decoder.feed(std::string_view(frame).substr(0, cut));
        auto first = decoder.next();
        if (cut < frame.size()) {
            CHECK(first.status == Status::NeedMore);
            CHECK(decoder.buffered() == cut);
            decoder.feed(std::string_view(frame).substr(cut));
            first = decoder.next();
        }
        REQUIRE(first.status == Status::Message);
        CHECK(first.body == R"({"id":1})");
        CHECK(first.raw == frame);
    }
}

TEST_CASE("Framing: 一次讀到多則，含半則", "[proxy][framing]") {
    std::string a = encodeFrame("[1]");
    std::string b = encodeFrame("[2]");
    std::string c = encodeFrame("[3]");
    FrameDecoder decoder;
    decoder.feed(a + b + c.substr(0, 5));
    auto rs = drain(decoder);
    REQUIRE(rs.size() == 3);
    CHECK(rs[0].body == "[1]");
    CHECK(rs[1].body == "[2]");
    CHECK(rs[2].status == Status::NeedMore);
    CHECK(decoder.buffered() == 5);
    decoder.feed(c.substr(5));
    auto r = decoder.next();
    REQUIRE(r.status == Status::Message);
    CHECK(r.body == "[3]");
}

TEST_CASE("Framing: body 裡的 header 字樣不被重新解讀", "[proxy][framing]") {
    std::string body = "Content-Length: 999\r\n\r\n";
    FrameDecoder decoder;
    decoder.feed(encodeFrame(body) + encodeFrame("{}"));
    auto rs = drain(decoder);
    REQUIRE(rs.size() == 3);
    CHECK(rs[0].body == body);
    CHECK(rs[1].body == "{}");
}

TEST_CASE("Framing: Content-Type 照收，raw 保留原樣", "[proxy][framing]") {
    std::string frame =
        "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\nContent-Length: 2\r\n\r\n{}";
    auto r = decodeOne(frame);
    REQUIRE(r.status == Status::Message);
    CHECK(r.body == "{}");
    CHECK(r.raw == frame);
}

TEST_CASE("Framing: header 名稱不分大小寫，值前後可有空白", "[proxy][framing]") {
    for (std::string header : {"content-length: 2", "CONTENT-LENGTH: 2", "Content-Length:2",
                               "Content-Length:   2  ", "Content-Length:\t2\t"}) {
        auto r = decodeOne(header + "\r\n\r\n{}");
        INFO(header);
        REQUIRE(r.status == Status::Message);
        CHECK(r.body == "{}");
    }
}

TEST_CASE("Framing: Content-Length 為 0", "[proxy][framing]") {
    FrameDecoder decoder;
    decoder.feed("Content-Length: 0\r\n\r\n" + encodeFrame("{}"));
    auto rs = drain(decoder);
    REQUIRE(rs.size() == 3);
    CHECK(rs[0].status == Status::Message);
    CHECK(rs[0].body.empty());
    CHECK(rs[1].body == "{}");
}

TEST_CASE("Framing: Content-Length 格式錯誤都是 Error", "[proxy][framing]") {
    for (std::string header :
         {"Content-Length: ", "Content-Length: abc", "Content-Length: 12abc", "Content-Length: -1",
          "Content-Length: +2", "Content-Length: 1 2", "Content-Length: 0x10",
          "Content-Length: 99999999999999999999999999"}) {
        INFO(header);
        auto r = decodeOne(header + "\r\n\r\n{}");
        CHECK(r.status == Status::Error);
        CHECK_FALSE(r.error.empty());
    }
}

TEST_CASE("Framing: 沒有 Content-Length 是 Error", "[proxy][framing]") {
    auto r = decodeOne("Content-Type: application/vscode-jsonrpc\r\n\r\n{}");
    CHECK(r.status == Status::Error);
    // 完全空的 header part 也一樣。
    CHECK(decodeOne("\r\n\r\n{}").status == Status::Error);
}

TEST_CASE("Framing: Content-Length 重複出現是 Error", "[proxy][framing]") {
    CHECK(decodeOne("Content-Length: 2\r\nContent-Length: 3\r\n\r\n{}").status == Status::Error);
    // 值相同也拒收：兩則 header 本來就不該同時出現，不猜哪一則是對的。
    CHECK(decodeOne("Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}").status == Status::Error);
}

TEST_CASE("Framing: header 行沒有冒號是 Error", "[proxy][framing]") {
    CHECK(decodeOne("Content-Length 2\r\n\r\n{}").status == Status::Error);
    CHECK(decodeOne("Content-Length: 2\r\ngarbage\r\n\r\n{}").status == Status::Error);
}

TEST_CASE("Framing: 行尾只有 \\n 的 header 不被接受", "[proxy][framing]") {
    // LSP 規定 "\r\n"。"Content-Length: 2\n\n{}" 裡沒有 "\r\n\r\n"，所以一直等不到 header 結尾；
    // 後面接一則正常 frame 時，那個 "\r\n\r\n" 之前的整段被當成一個 header，格式錯誤。
    FrameDecoder decoder;
    decoder.feed("Content-Length: 2\n\n{}");
    CHECK(decoder.next().status == Status::NeedMore);
    decoder.feed(encodeFrame("{}"));
    CHECK(decoder.next().status == Status::Error);
}

TEST_CASE("Framing: Content-Length 超過上限，不等 body 就是 Error", "[proxy][framing]") {
    FrameDecoder decoder(FrameDecoder::kDefaultMaxHeaderBytes, 10);
    decoder.feed("Content-Length: 11\r\n\r\n");
    CHECK(decoder.next().status == Status::Error);

    FrameDecoder ok(FrameDecoder::kDefaultMaxHeaderBytes, 10);
    ok.feed(encodeFrame("0123456789"));
    CHECK(ok.next().status == Status::Message);
}

TEST_CASE("Framing: 預設的 body 上限", "[proxy][framing]") {
    std::string over = std::to_string(FrameDecoder::kDefaultMaxBodyBytes + 1);
    CHECK(decodeOne("Content-Length: " + over + "\r\n\r\n").status == Status::Error);
    std::string at = std::to_string(FrameDecoder::kDefaultMaxBodyBytes);
    CHECK(decodeOne("Content-Length: " + at + "\r\n\r\n").status == Status::NeedMore);
}

TEST_CASE("Framing: header 一直沒結尾，超過上限就是 Error", "[proxy][framing]") {
    FrameDecoder decoder(16, FrameDecoder::kDefaultMaxBodyBytes);
    decoder.feed(std::string(16, 'x'));
    CHECK(decoder.next().status == Status::NeedMore);
    decoder.feed("x");
    CHECK(decoder.next().status == Status::Error);
}

TEST_CASE("Framing: header 剛好在上限內結尾不算錯", "[proxy][framing]") {
    std::string frame = encodeFrame("{}");
    size_t headerBytes = frame.size() - 2; // 含 "\r\n\r\n"
    FrameDecoder decoder(headerBytes, FrameDecoder::kDefaultMaxBodyBytes);
    decoder.feed(frame);
    CHECK(decoder.next().status == Status::Message);

    FrameDecoder tight(headerBytes - 1, FrameDecoder::kDefaultMaxBodyBytes);
    tight.feed(frame);
    CHECK(tight.next().status == Status::Error);
}

TEST_CASE("Framing: Error 是終態，之後的正常 frame 也不再取出", "[proxy][framing]") {
    FrameDecoder decoder;
    decoder.feed("Content-Length: abc\r\n\r\n");
    auto first = decoder.next();
    REQUIRE(first.status == Status::Error);
    decoder.feed(encodeFrame("{}"));
    auto second = decoder.next();
    CHECK(second.status == Status::Error);
    CHECK(second.error == first.error);
}

TEST_CASE("Framing: Error 之前的訊息照常取出", "[proxy][framing]") {
    FrameDecoder decoder;
    decoder.feed(encodeFrame("[1]") + "Content-Length: abc\r\n\r\n");
    auto rs = drain(decoder);
    REQUIRE(rs.size() == 2);
    CHECK(rs[0].body == "[1]");
    CHECK(rs[1].status == Status::Error);
}
