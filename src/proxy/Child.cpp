#include "proxy/Child.h"

#include <cerrno>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace darkfield {

namespace {

int decodeStatus(int status) {
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return -1;
}

void closeFd(int& fd) {
    if (fd >= 0)
        ::close(fd);
    fd = -1;
}

/// pipe() 加上 FD_CLOEXEC：代理之後啟動的其他子程序不得繼承這些 fd，
/// 否則子程序死掉時另一端讀不到 EOF。
bool makePipe(int fds[2]) {
    if (::pipe(fds) != 0)
        return false;
    for (int i = 0; i < 2; ++i)
        ::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    return true;
}

} // namespace

ChildProcess::ChildProcess(pid_t pid, int stdinFd, int stdoutFd)
    : pid_(pid), stdin_(stdinFd), stdout_(stdoutFd) {}

ChildProcess::SpawnResult ChildProcess::spawn(const std::vector<std::string>& argv) {
    if (argv.empty())
        return {nullptr, "沒有指定要執行的程式"};

    int in[2];
    int out[2];
    if (!makePipe(in))
        return {nullptr, std::string("pipe 失敗：") + std::strerror(errno)};
    if (!makePipe(out)) {
        int e = errno;
        ::close(in[0]);
        ::close(in[1]);
        return {nullptr, std::string("pipe 失敗：") + std::strerror(e)};
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    // 子程序端：pipe 接到 0、1。dup2 出來的 fd 不帶 CLOEXEC，其餘的 pipe 端 exec 時自動關掉。
    posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);

    // 代理忽略 SIGPIPE（main.cpp），忽略的訊號會被 exec 繼承。子程序要恢復預設。
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);

    std::vector<char*> cargv;
    for (const std::string& a : argv)
        cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    pid_t pid = 0;
    int rc = posix_spawnp(&pid, cargv[0], &actions, &attr, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    ::close(in[0]);
    ::close(out[1]);
    if (rc != 0) {
        ::close(in[1]);
        ::close(out[0]);
        return {nullptr, "無法啟動 " + argv[0] + "：" + std::strerror(rc)};
    }
    return {std::unique_ptr<ChildProcess>(new ChildProcess(pid, in[1], out[0])), {}};
}

ChildProcess::~ChildProcess() {
    closeFd(stdin_);
    closeFd(stdout_);
    if (!tryWait()) {
        kill(SIGKILL);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
    }
}

void ChildProcess::closeStdin() {
    closeFd(stdin_);
}

void ChildProcess::closeStdout() {
    closeFd(stdout_);
}

std::optional<int> ChildProcess::tryWait() {
    if (exitStatus_)
        return exitStatus_;
    int status = 0;
    pid_t r = ::waitpid(pid_, &status, WNOHANG);
    if (r == pid_)
        exitStatus_ = decodeStatus(status);
    return exitStatus_;
}

std::optional<int> ChildProcess::waitFor(std::chrono::milliseconds timeout) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (auto s = tryWait())
            return s;
        if (std::chrono::steady_clock::now() >= deadline)
            return std::nullopt;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void ChildProcess::kill(int signal) {
    if (!exitStatus_)
        ::kill(pid_, signal);
}

} // namespace darkfield
