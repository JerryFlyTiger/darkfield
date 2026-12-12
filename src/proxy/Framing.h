#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// LSP base protocol 的 header framing（LSP 3.17 "Base Protocol"：header part 與 content part
// 以 "\r\n\r\n" 分隔，header 每欄 "name: value\r\n"，Content-Length 必填）。
// 設計稿 05 §3.1、§5。轉送程序與分析程序共用（§3.2），不連結 slang。
//
// 純函式與純狀態機，不碰 I/O：呼叫端把讀到的位元組 feed 進來，再逐則取出。

namespace darkfield {

/// 把一則 JSON 內容包成一個 frame：`Content-Length: N\r\n\r\n` + body。
/// 只寫 Content-Length（Content-Type 是選填，預設值就是 LSP 要的）。
std::string encodeFrame(std::string_view body);

/// 逐步解碼 LSP frame。位元組可以任意切段 feed 進來（切在 header 中間也可以）。
///
/// 錯誤是終態：串流一旦不同步就無法再找回邊界，之後每次 next() 都回同一個錯誤。
/// 要怎麼收場由呼叫端決定（P3）。
class FrameDecoder {
public:
    /// header 找不到結尾（"\r\n\r\n"）時，累積超過這個長度就判錯誤，
    /// 避免垃圾輸入讓緩衝區無限長大。
    static constexpr size_t kDefaultMaxHeaderBytes = 8 * 1024;
    /// Content-Length 的上限，避免畸形的超大值讓呼叫端配置巨量記憶體。
    static constexpr size_t kDefaultMaxBodyBytes = 64 * 1024 * 1024;

    FrameDecoder() = default;
    FrameDecoder(size_t maxHeaderBytes, size_t maxBodyBytes);

    void feed(std::string_view bytes);

    enum class Status {
        /// 取出了一則完整訊息，`body`、`raw` 有效。
        Message,
        /// 目前緩衝區不足一則訊息，要再 feed。
        NeedMore,
        /// 串流格式錯誤，`error` 有說明。終態。
        Error,
    };

    struct Result {
        Status status = Status::NeedMore;
        /// content part，不含 header。
        std::string body;
        /// 整個 frame 的原始位元組（header + body），供「原樣轉送」用（§5 整合測試第 1 條）。
        std::string raw;
        std::string error;
    };

    /// 取出下一則。緩衝區有多則時要重複呼叫直到 NeedMore。
    Result next();

    /// 緩衝區裡還沒被取走的位元組數（測試與診斷用）。
    size_t buffered() const { return buffer_.size() - consumed_; }

private:
    size_t maxHeaderBytes_ = kDefaultMaxHeaderBytes;
    size_t maxBodyBytes_ = kDefaultMaxBodyBytes;
    std::string buffer_;
    size_t consumed_ = 0;
    std::string error_;
};

} // namespace darkfield
