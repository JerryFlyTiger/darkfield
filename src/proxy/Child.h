#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <sys/types.h>

// 子程序：啟動、stdin/stdout pipe、死亡偵測（設計稿 05 §3.1）。只做 POSIX（§5 最後一點）。
// 重啟與退避是 P5／P5b 的事，這裡只提供單次的生命週期。
//
// stderr 不接管：子程序直接寫到代理自己的 stderr（slang 的 log 照樣看得到）。

namespace darkfield {

class ChildProcess {
public:
    struct SpawnResult {
        std::unique_ptr<ChildProcess> child;
        /// child 為空時的原因。
        std::string error;
    };

    /// argv[0] 不含 `/` 時照 PATH 找（posix_spawnp）。環境變數沿用目前程序的。
    static SpawnResult spawn(const std::vector<std::string>& argv);

    /// 還沒結束的話送 SIGKILL 並回收，不留殭屍或孤兒。
    ~ChildProcess();

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    pid_t pid() const { return pid_; }
    /// 寫進子程序 stdin 的一端。關掉之後是 -1。
    int stdinFd() const { return stdin_; }
    /// 讀子程序 stdout 的一端。關掉之後是 -1。
    int stdoutFd() const { return stdout_; }

    void closeStdin();
    void closeStdout();

    /// 不阻塞地檢查是否已結束。已結束時回傳 exit status：正常結束是 exit code，
    /// 被訊號殺掉是 128 + 訊號編號（shell 的慣例）。
    std::optional<int> tryWait();

    /// 最多等 `timeout`，結束了就回傳 exit status（規則同 tryWait）。
    std::optional<int> waitFor(std::chrono::milliseconds timeout);

    void kill(int signal);

private:
    ChildProcess(pid_t pid, int stdinFd, int stdoutFd);

    pid_t pid_;
    int stdin_;
    int stdout_;
    std::optional<int> exitStatus_;
};

} // namespace darkfield
