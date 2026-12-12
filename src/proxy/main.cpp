// darkfield-lsp —— LSP 代理的轉送程序（設計稿 05 §0、§3.1）。不連結 slang。
//
//   darkfield-lsp [--slang-server PATH] [-- 給 slang-server 的參數...]
//
// PATH 沒給就在 PATH 裡找 `slang-server`（決策 52）。
//
//   darkfield-lsp [--slang-server PATH] [--analyzer PATH | --no-analyzer] [--uvm-src DIR]
//                 [--analyzer-backoff-ms N] [--slang-backoff-ms N] [-- 給 slang-server 的參數...]
//
// 分析程序（P5）：啟動時起 darkfield-analyzer（--uvm-src 原樣轉給它）。它死掉不影響轉送：
// 補全退回 slang 的結果，代理以退避時間重啟它，重啟後重送 df/initialize 與已開啟的文件；
// 3 分鐘內死 5 次就不再重啟（§4）。起不來（找不到執行檔）也當成死掉，照同一套規則。
//
// 事件迴圈：一條 poll 迴圈，四個 fd（client 的 stdin/stdout、slang 的 stdin/stdout）全部
// 非阻塞，每個寫出方向各有一個緩衝。不能用阻塞寫：大訊息時代理卡在寫給 slang，slang 同時
// 卡在寫給代理，雙方互等。
//
// 已知限制（P3 冷讀，2026-09-26）：
// - 兩個緩衝沒有上限，也沒有回壓：一方一直送、另一方不讀時會一直長。
// - O_NONBLOCK 設在 fd 0、1 的 open file description 上。編輯器用 pipe 啟動時沒有影響；
//   在互動式終端機上直接執行時，會連同外層 shell 的終端機一起變成非阻塞，結束後不會還原。
//   手動實驗請把 stdin/stdout 接到 pipe 或檔案。
//
// slang 死掉（§4.1，決策 49，P5b）：client 的 initialize 成功之後、shutdown／exit 之前死掉，
// 代理自己重啟它（退避與上限同分析程序），重送 initialize、已開啟的文件、最後一次 driver 指令，
// 等它的請求回 RequestFailed。3 分鐘內死 5 次就不再重啟，用 window/showMessage 告訴使用者，
// 代理繼續活著（補全只剩 Darkfield 的結果，其他請求回錯誤）：代理若跟著結束，reticle 會無上限地
// 重生整組。已知限制：上限計數在記憶體裡，代理自己死掉就歸零（使用者 2026-09-27 核可接受）。
//
// 結束：
// - slang 結束（stdout 讀到 EOF）且不重啟（initialize 之前、shutdown／exit 之後、client 已離開）：
//   把已收到的轉完，代理以 slang 的 exit status 結束。
// - slang 不在（等重啟或已放棄）時 client 送 exit 或關掉 stdin：代理自己結束
//   （exit 之前有 shutdown 就是 0，否則 1，LSP 3.17 `exit`）。
// - client 的 stdin 讀到 EOF：把給 slang 的緩衝送完、關掉 slang 的 stdin，等它結束
//   （上限 kSlangExitGrace，逾時 SIGKILL）。
// - 任一方送來格式錯誤的 frame：串流已不同步，無法恢復（Framing.h），結束。

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "proxy/Child.h"
#include "proxy/Framing.h"
#include "proxy/Router.h"

#include <nlohmann/json.hpp>

using namespace darkfield;
using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kSlangExitGrace = std::chrono::milliseconds(3000);
/// fatal 收尾時，每個方向送完緩衝的期限。
constexpr auto kFlushGrace = std::chrono::milliseconds(1000);
constexpr size_t kReadChunk = 64 * 1024;

void setNonBlocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0)
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void log(const std::string& message) {
    std::cerr << "darkfield-lsp: " << message << std::endl;
}

enum class IoResult { Ok, Eof, Error };

/// 讀到的位元組 append 到 out。非阻塞 fd 沒資料時回 Ok、不加東西。
IoResult readSome(int fd, std::string& out) {
    char buf[kReadChunk];
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, size_t(n));
            return IoResult::Ok;
        }
        if (n == 0)
            return IoResult::Eof;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return IoResult::Ok;
        return IoResult::Error;
    }
}

/// 盡量把 pending 寫出去，寫掉的部分從前面移除。
IoResult writeSome(int fd, std::string& pending) {
    while (!pending.empty()) {
        ssize_t n = ::write(fd, pending.data(), pending.size());
        if (n > 0) {
            pending.erase(0, size_t(n));
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return IoResult::Ok;
        return IoResult::Error;
    }
    return IoResult::Ok;
}

struct Options {
    std::string slangServer = "slang-server";
    std::vector<std::string> slangArgs;
    /// 空字串：用預設（與 darkfield-lsp 同目錄的 darkfield-analyzer，沒有就找 PATH）。
    std::string analyzer;
    bool noAnalyzer = false;
    std::optional<std::string> uvmSrc;
    /// 分析程序重啟的退避基準：第 n 次死掉後等 base × 2^(n-1)，最多 16 × base。
    /// 預設 1 秒（1、2、4、8、16 秒）。測試用這個旗標縮短。
    std::chrono::milliseconds analyzerBackoff{1000};
    /// slang-server 重啟的退避基準，規則同上（§4.1「上限與分析程序相同」）。
    std::chrono::milliseconds slangBackoff{1000};
};

bool parseArgs(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--slang-server") {
            if (i + 1 >= argc) {
                log("--slang-server 後面要接路徑");
                return false;
            }
            options.slangServer = argv[++i];
        }
        else if (arg == "--analyzer" || arg == "--uvm-src" || arg == "--analyzer-backoff-ms" ||
                 arg == "--slang-backoff-ms") {
            if (i + 1 >= argc) {
                log(arg + " 後面要接值");
                return false;
            }
            std::string value = argv[++i];
            if (arg == "--analyzer")
                options.analyzer = value;
            else if (arg == "--uvm-src")
                options.uvmSrc = value;
            else {
                char* end = nullptr;
                long ms = std::strtol(value.c_str(), &end, 10);
                if (!end || *end != '\0' || ms < 0) {
                    log(arg + " 要接非負整數");
                    return false;
                }
                (arg == "--slang-backoff-ms" ? options.slangBackoff : options.analyzerBackoff) =
                    std::chrono::milliseconds(ms);
            }
        }
        else if (arg == "--no-analyzer") {
            options.noAnalyzer = true;
        }
        else if (arg == "--") {
            for (++i; i < argc; ++i)
                options.slangArgs.push_back(argv[i]);
        }
        else {
            log("不認得的參數：" + arg);
            return false;
        }
    }
    return true;
}

/// 自己的執行檔路徑（realpath 成功時已解開 symlink 與 ..；失敗時回未解開的原字串），
/// 找不到回空字串。
/// - Linux：readlink("/proc/self/exe")，核心給的就是解開 symlink 的實體路徑。
/// - macOS：沒有 /proc，用 _NSGetExecutablePath，再 realpath 解開 symlink 與 ..
///   （_NSGetExecutablePath 回的是啟動時的路徑，可能是 symlink 或含 ..）。
/// - 都失敗才退回 argv0（含 '/' 時；裸名稱無從得知實際位置），同樣先 realpath，失敗用原字串。
/// 要 realpath 的原因：同目錄的 darkfield-analyzer 必須是「實體檔」所在目錄，
/// 取 symlink 所在目錄會找不到；裸名稱從 PATH 啟動時 argv0 也沒有目錄。
std::string selfExecutablePath(const char* argv0) {
    std::string self;
#ifdef __APPLE__
    {
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size); // buffer 不夠時回 -1 並填入需要的大小
        std::vector<char> buf(size > 0 ? size : 4096);
        uint32_t cap = uint32_t(buf.size());
        if (_NSGetExecutablePath(buf.data(), &cap) == 0)
            self = buf.data();
    }
#else
    {
        char buf[4096];
        ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0)
            self.assign(buf, size_t(n));
    }
#endif
    if (self.empty() && argv0 && std::strchr(argv0, '/'))
        self = argv0;
    if (!self.empty()) {
        char resolved[PATH_MAX];
        if (::realpath(self.c_str(), resolved))
            self = resolved;
    }
    return self;
}

/// 分析程序的 argv。沒指定路徑時，先找與 darkfield-lsp 同目錄的 darkfield-analyzer
/// （安裝時放在一起），沒有就交給 PATH。「自己在哪」見 selfExecutablePath。
std::vector<std::string> analyzerArgv(const Options& options, const char* argv0) {
    std::string path = options.analyzer;
    if (path.empty()) {
        std::string self = selfExecutablePath(argv0);
        path = "darkfield-analyzer";
        if (!self.empty()) {
            std::string sibling = self.substr(0, self.rfind('/') + 1) + "darkfield-analyzer";
            if (::access(sibling.c_str(), X_OK) == 0)
                path = sibling;
        }
    }
    std::vector<std::string> argv{path};
    if (options.uvmSrc) {
        argv.push_back("--uvm-src");
        argv.push_back(*options.uvmSrc);
    }
    return argv;
}

class Proxy {
public:
    Proxy(std::unique_ptr<ChildProcess> slang, std::vector<std::string> slangArgv,
          std::chrono::milliseconds slangBackoff, std::optional<std::vector<std::string>> analyzerArgv,
          std::chrono::milliseconds analyzerBackoff)
        : slang_(std::move(slang)), slangArgv_(std::move(slangArgv)), slangBackoff_(slangBackoff),
          analyzerArgv_(std::move(analyzerArgv)), analyzerBackoff_(analyzerBackoff) {
        router_.analyzerDown(); // 分析程序起來才 analyzerRestarted
        setNonBlocking(STDIN_FILENO);
        setNonBlocking(STDOUT_FILENO);
        setNonBlocking(slang_->stdinFd());
        setNonBlocking(slang_->stdoutFd());
        if (analyzerArgv_)
            startAnalyzer();
    }

    int run() {
        while (true) {
            if (auto code = finished())
                return *code;
            if (!pollOnce())
                return fail("poll 失敗：" + std::string(std::strerror(errno)));
            fireDeadlines();
            reapDying();
            if (analyzerRestartAt_ && Clock::now() >= *analyzerRestartAt_)
                startAnalyzer();
            if (slangRestartAt_ && (!router_.slangRestartable() || clientEof_))
                slangRestartAt_.reset(); // 等重啟期間 client 送了 shutdown／exit，或已離開（P5b 冷讀 #2）
            if (slangRestartAt_ && Clock::now() >= *slangRestartAt_)
                startSlang();
        }
    }

private:
    /// 迴圈該結束時回傳 exit status。
    std::optional<int> finished() {
        if (fatal_) {
            // 串流不同步：先把錯誤之前已收到的訊息送完（限時），再關掉 slang 的 stdin 讓它
            // 自己結束，逾時就殺掉。代理以 1 結束。不送完的話，和錯誤 frame 同批到達的合法
            // 訊息會直接消失（P3 冷讀 #1）。
            //
            // 兩個方向各自有獨立的期限：共用一個時，卡住的一方會把期限吃光，另一方一個位元組都
            // 送不出去（P3 第二輪冷讀 #1）。先送 client：那是使用者看得到的一方。
            //
            // 只保證訊息離開代理。送給 slang 的請求，它的回應不會回到 client：代理接著就結束，
            // 不再讀 slang 的輸出。最壞情況要等 2 × kFlushGrace + 2 × kSlangExitGrace。
            if (!clientOutClosed_)
                flushBlocking(STDOUT_FILENO, toClient_, Clock::now() + kFlushGrace);
            if (!slang_)
                return 1;
            if (slang_->stdinFd() >= 0)
                flushBlocking(slang_->stdinFd(), toSlang_, Clock::now() + kFlushGrace);
            slang_->closeStdin();
            if (!slang_->waitFor(kSlangExitGrace)) {
                slang_->kill(SIGKILL);
                slang_->waitFor(kSlangExitGrace);
            }
            return 1;
        }
        if (!slang_) {
            // slang 不在（等重啟或已放棄）：client 送了 exit 或離開了，代理自己結束。
            if (!router_.exitRequested() && !clientEof_)
                return std::nullopt;
            if (!clientOutClosed_)
                flushBlocking(STDOUT_FILENO, toClient_, Clock::now() + kFlushGrace);
            return router_.shutdownRequested() ? 0 : 1;
        }
        if (slangEof_ && toClient_.empty()) {
            // slang 自己結束了（或關掉了 stdout）：等它真的結束，沿用它的 exit status。
            auto status = slang_->waitFor(kSlangExitGrace);
            if (!status) {
                slang_->kill(SIGKILL);
                status = slang_->waitFor(kSlangExitGrace);
            }
            if (!clientEof_)
                log("slang-server 結束了（exit status " + std::to_string(status.value_or(-1)) +
                    "），代理跟著結束");
            return status.value_or(1);
        }
        if (clientEof_ && toSlang_.empty() && slang_->stdinFd() >= 0) {
            slang_->closeStdin();
            clientEofAt_ = Clock::now();
        }
        if (clientEof_ && slang_->stdinFd() < 0 && Clock::now() - clientEofAt_ > kSlangExitGrace) {
            log("client 已離開，slang-server 逾時沒結束，送 SIGKILL");
            slang_->kill(SIGKILL);
            return slang_->waitFor(kSlangExitGrace).value_or(1);
        }
        return std::nullopt;
    }

    /// 在期限內把 pending 寫完（fd 是非阻塞的，用 poll 等可寫）。寫不完或出錯就放棄。
    static void flushBlocking(int fd, std::string& pending, Clock::time_point deadline) {
        while (!pending.empty()) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (ms.count() <= 0)
                return;
            pollfd p{fd, POLLOUT, 0};
            if (::poll(&p, 1, int(ms.count())) < 0 && errno != EINTR)
                return;
            if (writeSome(fd, pending) == IoResult::Error)
                return;
        }
    }

    bool pollOnce() {
        std::vector<pollfd> fds;
        auto add = [&](int fd, short events) -> int {
            if (fd < 0 || events == 0)
                return -1;
            fds.push_back(pollfd{fd, events, 0});
            return int(fds.size()) - 1;
        };
        int iClientIn = clientEof_ ? -1 : add(STDIN_FILENO, POLLIN);
        int iClientOut = toClient_.empty() || clientOutClosed_ ? -1 : add(STDOUT_FILENO, POLLOUT);
        int iSlangIn = !slang_ || toSlang_.empty() ? -1 : add(slang_->stdinFd(), POLLOUT);
        int iSlangOut = !slang_ || slangEof_ ? -1 : add(slang_->stdoutFd(), POLLIN);
        int iAnalyzerOut = analyzer_ ? add(analyzer_->stdoutFd(), POLLIN) : -1;
        int iAnalyzerIn = analyzer_ && !toAnalyzer_.empty() ? add(analyzer_->stdinFd(), POLLOUT) : -1;

        int timeout = -1;
        auto wakeAt = [&](Clock::time_point at) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(at - Clock::now());
            int t = int(std::max<int64_t>(0, ms.count()));
            timeout = timeout < 0 ? t : std::min(timeout, t);
        };
        if (!deadlines_.empty())
            wakeAt(deadlines_.begin()->first);
        if (analyzerRestartAt_)
            wakeAt(*analyzerRestartAt_);
        if (slangRestartAt_)
            wakeAt(*slangRestartAt_);
        if (!dying_.empty())
            wakeAt(Clock::now() + std::chrono::milliseconds(50)); // 定期回收，不留殭屍
        if (clientEof_ && slang_ && slang_->stdinFd() < 0)
            timeout = timeout < 0 ? 50 : std::min(timeout, 50); // 等 slang 結束時定期檢查逾時

        int rc = ::poll(fds.data(), nfds_t(fds.size()), timeout);
        if (rc < 0)
            return errno == EINTR;

        auto ready = [&](int i) { return i >= 0 && fds[i].revents != 0; };

        if (ready(iClientIn))
            readFrom(STDIN_FILENO, clientDecoder_, true);
        if (ready(iSlangOut))
            readFrom(slang_->stdoutFd(), slangDecoder_, false);
        if (slangEof_ && slangShouldRestart())
            slangDied("stdout 關閉");
        if (ready(iClientOut) && writeSome(STDOUT_FILENO, toClient_) == IoResult::Error) {
            // client 那一端關了：之後給 client 的都丟掉，當作 client 離開。
            clientOutClosed_ = true;
            toClient_.clear();
            clientEof_ = true;
        }
        if (slang_ && ready(iSlangIn) && writeSome(slang_->stdinFd(), toSlang_) == IoResult::Error) {
            // slang 關了 stdin（多半是它結束了）：之後從 stdout 讀到 EOF 就會收尾。
            toSlang_.clear();
        }
        if (ready(iAnalyzerOut))
            readFromAnalyzer();
        if (analyzer_ && ready(iAnalyzerIn) &&
            writeSome(analyzer_->stdinFd(), toAnalyzer_) == IoResult::Error)
            analyzerDied("寫不進 stdin");
        return true;
    }

    // ---- 分析程序（設計稿 05 §4）：死掉不影響轉送，補全退回 slang，退避重啟 ----

    static constexpr auto kDeathWindow = std::chrono::minutes(3);
    static constexpr size_t kMaxDeaths = 5;

    void startAnalyzer() {
        analyzerRestartAt_.reset();
        auto spawned = ChildProcess::spawn(*analyzerArgv_);
        if (!spawned.child) {
            analyzerDied(spawned.error);
            return;
        }
        analyzer_ = std::move(spawned.child);
        setNonBlocking(analyzer_->stdinFd());
        setNonBlocking(analyzer_->stdoutFd());
        analyzerDecoder_ = FrameDecoder();
        toAnalyzer_.clear();
        apply(router_.analyzerRestarted()); // df/initialize（若 client 已 initialize）與已開啟的文件
    }

    // ---- slang-server（設計稿 05 §4.1，決策 49）：代理自己重啟，重送 client 給過的狀態 ----

    /// slang 的 stdout 關了之後該不該重啟。格式錯誤（fatal_）照舊結束：串流已不同步，
    /// 這個 slang 送的東西不可信。client 已離開時也不重啟，否則收尾時關掉 slang 的 stdin
    /// 會變成無限重啟。
    bool slangShouldRestart() const { return !fatal_ && !clientEof_ && router_.slangRestartable(); }

    void startSlang() {
        slangRestartAt_.reset();
        auto spawned = ChildProcess::spawn(slangArgv_);
        if (!spawned.child) {
            slangDied(spawned.error);
            return;
        }
        slang_ = std::move(spawned.child);
        setNonBlocking(slang_->stdinFd());
        setNonBlocking(slang_->stdoutFd());
        log("slang-server 重新啟動了");
        apply(router_.slangRestarted()); // initialize；它回應之後 Router 送其餘的重送序列
    }

    /// 收掉 slang，等它的請求回錯誤，排定重啟（或放棄）。
    void slangDied(const std::string& why) {
        std::string status;
        if (slang_) {
            if (auto code = slang_->tryWait())
                status = "，exit status " + std::to_string(*code);
            slang_->kill(SIGKILL);
            dying_.push_back(std::move(slang_));
        }
        toSlang_.clear();
        slangDecoder_ = FrameDecoder();
        slangEof_ = false;
        apply(router_.slangDown());

        auto now = Clock::now();
        slangDeaths_.push_back(now);
        while (!slangDeaths_.empty() && now - slangDeaths_.front() > kDeathWindow)
            slangDeaths_.pop_front();
        log("slang-server 結束了（" + why + status + "）");
        if (slangDeaths_.size() >= kMaxDeaths) {
            // §4.1：失去的是 slang 的全部功能，用 showMessage 讓使用者看得到。
            router_.slangGaveUp();
            nlohmann::ordered_json note{
                {"jsonrpc", "2.0"},
                {"method", "window/showMessage"},
                {"params",
                 {{"type", 1},
                  {"message", "slang-server 在 3 分鐘內結束了 5 次，Darkfield 不再重啟它。"
                              "請重新啟動語言伺服器；在那之前只剩 Darkfield 自己的補全。"}}}};
            if (!clientOutClosed_)
                toClient_ += encodeFrame(note.dump());
            log("slang-server 3 分鐘內結束了 5 次，不再重啟");
            return;
        }
        auto delay = slangBackoff_ * (1 << std::min<size_t>(slangDeaths_.size() - 1, 4));
        slangRestartAt_ = now + delay;
    }

    /// 回收已送 SIGKILL 的舊子程序（分析程序與 slang），不阻塞。代理結束時剩下的由
    /// ChildProcess 的解構子收。
    void reapDying() {
        std::erase_if(dying_, [](const std::unique_ptr<ChildProcess>& c) {
            return c->tryWait().has_value();
        });
    }

    void readFromAnalyzer() {
        std::string bytes;
        IoResult r = readSome(analyzer_->stdoutFd(), bytes);
        if (!bytes.empty()) {
            analyzerDecoder_.feed(bytes);
            while (true) {
                FrameDecoder::Result frame = analyzerDecoder_.next();
                if (frame.status == FrameDecoder::Status::NeedMore)
                    break;
                if (frame.status == FrameDecoder::Status::Error) {
                    analyzerDied("送來格式錯誤的訊息：" + frame.error);
                    return;
                }
                apply(router_.fromAnalyzer(RouterMessage{std::move(frame.body), std::move(frame.raw)}));
                if (!analyzer_)
                    return;
            }
        }
        if (r == IoResult::Eof)
            analyzerDied("stdout 關閉");
        else if (r == IoResult::Error)
            analyzerDied(std::string("讀 stdout 失敗：") + std::strerror(errno));
    }

    /// 收掉分析程序，等它的補全一律當 notMine，排定重啟（或放棄）。
    void analyzerDied(const std::string& why) {
        std::string status;
        if (analyzer_) {
            // 不在這裡等它結束：事件迴圈不能阻塞（檔頭）。已經結束的話順手取 exit status，
            // 沒結束的送 SIGKILL 後交給 reapDying() 在之後的迴圈回收（P5 冷讀 #1）。
            if (auto code = analyzer_->tryWait())
                status = "，exit status " + std::to_string(*code);
            analyzer_->kill(SIGKILL);
            dying_.push_back(std::move(analyzer_));
        }
        toAnalyzer_.clear();
        apply(router_.analyzerDown());

        auto now = Clock::now();
        analyzerDeaths_.push_back(now);
        while (!analyzerDeaths_.empty() && now - analyzerDeaths_.front() > kDeathWindow)
            analyzerDeaths_.pop_front();
        log("darkfield-analyzer 結束了（" + why + status + "）");
        if (analyzerDeaths_.size() >= kMaxDeaths) {
            // §4：3 分鐘內死 5 次就不再重啟。用 window/logMessage 記一行，不跳對話框。
            analyzerRestartAt_.reset();
            nlohmann::ordered_json note{
                {"jsonrpc", "2.0"},
                {"method", "window/logMessage"},
                {"params",
                 {{"type", 2},
                  {"message", "darkfield-analyzer 在 3 分鐘內結束了 5 次，這個 session 不再重啟它；"
                              "補全只用 slang-server 的結果。"}}}};
            if (!clientOutClosed_)
                toClient_ += encodeFrame(note.dump());
            log("3 分鐘內結束了 5 次，不再重啟");
            // 設計稿 08 D7：放棄時清掉分析程序那一半診斷並重送（合併或原樣重送 slang 那一則）。
            apply(router_.analyzerGaveUp());
            return;
        }
        auto delay = analyzerBackoff_ * (1 << std::min<size_t>(analyzerDeaths_.size() - 1, 4));
        analyzerRestartAt_ = now + delay;
    }

    void readFrom(int fd, FrameDecoder& decoder, bool fromClient) {
        std::string bytes;
        IoResult r = readSome(fd, bytes);
        bool malformed = false;
        if (!bytes.empty()) {
            decoder.feed(bytes);
            while (true) {
                FrameDecoder::Result frame = decoder.next();
                if (frame.status == FrameDecoder::Status::NeedMore)
                    break;
                if (frame.status == FrameDecoder::Status::Error) {
                    log(std::string(fromClient ? "client" : "slang-server") + " 送來格式錯誤的訊息：" +
                        frame.error);
                    fatal_ = true;
                    malformed = true;
                    break;
                }
                RouterMessage message{std::move(frame.body), std::move(frame.raw)};
                apply(fromClient ? router_.fromClient(message) : router_.fromSlang(message));
            }
        }
        // 只標這一側：另一側是否結束，由它自己的讀取決定（fatal_ 在 finished() 另外處理）。
        if (r != IoResult::Ok || malformed) {
            if (fromClient) {
                clientEof_ = true;
            }
            else {
                slangEof_ = true;
            }
        }
    }

    void apply(const std::vector<RouterAction>& actions) {
        for (const RouterAction& action : actions) {
            if (action.kind == RouterAction::Kind::StartDeadline) {
                deadlines_.emplace(Clock::now() + action.delay, action.token);
                continue;
            }
            switch (action.to) {
            case RouterPeer::Client:
                if (!clientOutClosed_)
                    toClient_ += action.frame;
                break;
            case RouterPeer::Slang:
                if (slang_ && slang_->stdinFd() >= 0)
                    toSlang_ += action.frame;
                break;
            case RouterPeer::Analyzer:
                if (analyzer_)
                    toAnalyzer_ += action.frame; // 不在時 Router 本來就不會送
            }
        }
    }

    void fireDeadlines() {
        auto now = Clock::now();
        while (!deadlines_.empty() && deadlines_.begin()->first <= now) {
            uint64_t token = deadlines_.begin()->second;
            deadlines_.erase(deadlines_.begin());
            apply(router_.deadlineExpired(token));
        }
    }

    int fail(const std::string& message) {
        log(message);
        return 1;
    }

    std::unique_ptr<ChildProcess> slang_; // null：死了、等重啟或已放棄
    std::vector<std::string> slangArgv_;
    std::chrono::milliseconds slangBackoff_;
    std::deque<Clock::time_point> slangDeaths_;
    std::optional<Clock::time_point> slangRestartAt_;
    std::optional<std::vector<std::string>> analyzerArgv_; // nullopt：--no-analyzer
    std::chrono::milliseconds analyzerBackoff_;
    std::unique_ptr<ChildProcess> analyzer_;
    std::vector<std::unique_ptr<ChildProcess>> dying_;
    FrameDecoder analyzerDecoder_;
    std::string toAnalyzer_;
    std::deque<Clock::time_point> analyzerDeaths_;
    std::optional<Clock::time_point> analyzerRestartAt_;
    Router router_;
    FrameDecoder clientDecoder_;
    FrameDecoder slangDecoder_;
    std::string toClient_;
    std::string toSlang_;
    std::multimap<Clock::time_point, uint64_t> deadlines_;
    bool clientEof_ = false;
    bool clientOutClosed_ = false;
    bool slangEof_ = false;
    bool fatal_ = false;
    Clock::time_point clientEofAt_;
};

} // namespace

int main(int argc, char** argv) {
    // 寫到已關閉的 pipe 時回 EPIPE，不要讓訊號殺掉代理（§1：代理不該死）。
    std::signal(SIGPIPE, SIG_IGN);

    Options options;
    if (!parseArgs(argc, argv, options))
        return 2;

    std::vector<std::string> slangArgv{options.slangServer};
    slangArgv.insert(slangArgv.end(), options.slangArgs.begin(), options.slangArgs.end());
    auto spawned = ChildProcess::spawn(slangArgv);
    if (!spawned.child) {
        log(spawned.error);
        return 2;
    }
    std::optional<std::vector<std::string>> analyzer;
    if (!options.noAnalyzer)
        analyzer = analyzerArgv(options, argv[0]);
    Proxy proxy(std::move(spawned.child), slangArgv, options.slangBackoff, std::move(analyzer),
                options.analyzerBackoff);
    return proxy.run();
}
