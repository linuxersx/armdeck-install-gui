// SPDX-License-Identifier: GPL-3.0-or-later
#include "installer_cli.h"
#include "json.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef ARMDECK_INSTALL_BIN
#define ARMDECK_INSTALL_BIN "/usr/local/bin/armdeck-install"
#endif

std::string InstallerCli::binaryPath()
{
    const char *env = getenv("ARMDECK_INSTALL_BIN");
    if (env && *env) return env;
    return ARMDECK_INSTALL_BIN;
}

bool InstallerCli::isRoot()
{
    return geteuid() == 0;
}

bool InstallerCli::sudoAvailable()
{
    if (isRoot()) return true;
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    std::string p(path);
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find(':', start);
        std::string dir = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            std::string exe = dir + "/sudo";
            if (access(exe.c_str(), X_OK) == 0) return true;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

std::vector<std::string> InstallerCli::elevated(const std::vector<std::string> &args)
{
    std::vector<std::string> cmd;
    if (isRoot() || getenv("ARMDECK_INSTALL_NO_SUDO")) {
        cmd.push_back(binaryPath());
    } else {
        cmd.push_back("sudo");
        cmd.push_back("-n");
        cmd.push_back(binaryPath());
    }
    cmd.insert(cmd.end(), args.begin(), args.end());
    return cmd;
}

void InstallerCli::setCallbacks(EventCb onEvent, LogCb onLog, FinishedCb onFinished)
{
    on_event_ = std::move(onEvent);
    on_log_ = std::move(onLog);
    on_finished_ = std::move(onFinished);
}

static void exec_argv(const std::vector<std::string> &cmd)
{
    std::vector<char *> argv;
    argv.reserve(cmd.size() + 1);
    for (const std::string &s : cmd)
        argv.push_back(const_cast<char *>(s.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    _exit(127);
}

bool InstallerCli::runJson(const std::vector<std::string> &args, Json *out,
                           std::string *error, int timeoutMs)
{
    if (error) error->clear();
    const std::vector<std::string> cmd = elevated(args);
    int outpipe[2], errpipe[2];
    if (pipe(outpipe) != 0) {
        if (error) *error = "无法创建管道";
        return false;
    }
    if (pipe(errpipe) != 0) {
        close(outpipe[0]); close(outpipe[1]);
        if (error) *error = "无法创建管道";
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
        if (error) *error = "无法启动安装器";
        return false;
    }
    if (pid == 0) {
        setsid();
        dup2(outpipe[1], STDOUT_FILENO);
        dup2(errpipe[1], STDERR_FILENO);
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); if (devnull > 2) close(devnull); }
        exec_argv(cmd);
    }
    close(outpipe[1]);
    close(errpipe[1]);
    int ofd = outpipe[0], efd = errpipe[0];
    fcntl(ofd, F_SETFL, fcntl(ofd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(efd, F_SETFL, fcntl(efd, F_GETFL, 0) | O_NONBLOCK);
    std::string outBytes, errBytes;
    long long deadline = 0;
    (void)deadline;
    int elapsed = 0;
    bool timed_out = false;
    while (ofd >= 0 || efd >= 0) {
        struct pollfd pfds[2];
        int n = 0;
        if (ofd >= 0) { pfds[n].fd = ofd; pfds[n].events = POLLIN | POLLHUP; pfds[n].revents = 0; n++; }
        if (efd >= 0) { pfds[n].fd = efd; pfds[n].events = POLLIN | POLLHUP; pfds[n].revents = 0; n++; }
        int slice = 100;
        if (timeoutMs > 0 && elapsed + slice > timeoutMs) slice = timeoutMs - elapsed;
        if (slice < 0) slice = 0;
        int rc = ::poll(pfds, (nfds_t)n, slice);
        if (rc < 0 && errno != EINTR) break;
        if (rc == 0) {
            elapsed += slice;
            if (timeoutMs > 0 && elapsed >= timeoutMs) {
                timed_out = true;
                kill(pid, SIGTERM);
                break;
            }
            continue;
        }
        elapsed += 0;
        for (int i = 0; i < n; i++) {
            int fd = pfds[i].fd;
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[4096];
            ssize_t r;
            while ((r = read(fd, buf, sizeof(buf))) > 0) {
                if (fd == ofd) outBytes.append(buf, (size_t)r);
                else errBytes.append(buf, (size_t)r);
            }
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                if (fd == ofd) { close(ofd); ofd = -1; }
                else { close(efd); efd = -1; }
            }
        }
    }
    if (ofd >= 0) close(ofd);
    if (efd >= 0) close(efd);
    int status = 0;
    if (timed_out) {
        kill(-pid, SIGTERM);
        waitpid(pid, &status, 0);
        if (error) *error = "安装器超时或没有响应";
        return false;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    if (code != 0) {
        std::string last;
        size_t pos = 0;
        while (pos <= errBytes.size()) {
            size_t nl = errBytes.find('\n', pos);
            std::string line = errBytes.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                line.pop_back();
            size_t b = line.find_first_not_of(" \t\r");
            if (b != std::string::npos && b > 0) line.erase(0, b);
            if (!line.empty()) last = line;
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (last.empty()) last = "安装器退出码 " + std::to_string(code);
        if (error) *error = last;
        return false;
    }
    Json parsed;
    if (!jsonParse(outBytes, parsed) || !parsed.isObject()) {
        if (error) *error = "安装器输出不是 JSON";
        return false;
    }
    if (out) *out = std::move(parsed);
    return true;
}

bool InstallerCli::installRunning() const
{
    return pid_ > 0 && !finished_;
}

void InstallerCli::startInstall(const std::vector<std::string> &args)
{
    if (installRunning()) return;
    cancelled_ = false;
    finished_ = false;
    pending_line_.clear();
    err_buf_.clear();
    const std::vector<std::string> cmd = elevated(args);
    int outpipe[2], errpipe[2];
    if (pipe(outpipe) != 0) return;
    if (pipe(errpipe) != 0) { close(outpipe[0]); close(outpipe[1]); return; }
    pid_t pid = fork();
    if (pid < 0) { close(outpipe[0]); close(outpipe[1]); close(errpipe[0]); close(errpipe[1]); return; }
    if (pid == 0) {
        setsid();
        dup2(outpipe[1], STDOUT_FILENO);
        dup2(errpipe[1], STDERR_FILENO);
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
        int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); if (devnull > 2) close(devnull); }
        exec_argv(cmd);
    }
    close(outpipe[1]);
    close(errpipe[1]);
    pid_ = pid;
    out_fd_ = outpipe[0];
    err_fd_ = errpipe[0];
    fcntl(out_fd_, F_SETFL, fcntl(out_fd_, F_GETFL, 0) | O_NONBLOCK);
    fcntl(err_fd_, F_SETFL, fcntl(err_fd_, F_GETFL, 0) | O_NONBLOCK);
}

static std::vector<long long> childPids(long long parent)
{
    std::vector<long long> out;
    FILE *f = popen("ls /proc", "r");
    if (f) {
        char buf[64];
        while (fscanf(f, "%63s", buf) == 1) {
            char *end = nullptr;
            long long pid = strtoll(buf, &end, 10);
            if (!end || *end || pid <= 0) continue;
            char path[64], statbuf[2048];
            snprintf(path, sizeof(path), "/proc/%lld/stat", pid);
            FILE *sf = fopen(path, "r");
            if (!sf) continue;
            size_t n = fread(statbuf, 1, sizeof(statbuf) - 1, sf);
            fclose(sf);
            statbuf[n] = '\0';
            char *rp = strrchr(statbuf, ')');
            if (!rp || rp[1] != ' ' || rp[2] == '\0') continue;
            char state = rp[2];
            long long ppid = 0;
            sscanf(rp + 4, "%lld", &ppid);
            (void)state;
            if (ppid == parent) out.push_back(pid);
        }
        pclose(f);
    }
    return out;
}

static void collectDescendants(long long pid, std::vector<long long> &out)
{
    for (long long c : childPids(pid)) {
        collectDescendants(c, out);
        out.push_back(c);
    }
}

void InstallerCli::cancelInstall()
{
    if (!installRunning()) return;
    cancelled_ = true;
    if (pid_ > 0) {
        std::vector<long long> pids;
        collectDescendants(pid_, pids);
        for (long long p : pids)
            kill((pid_t)p, SIGTERM);
        kill(-pid_, SIGTERM);
        kill(pid_, SIGTERM);
    }
}

void InstallerCli::poll()
{
    if (pid_ <= 0) return;
    char buf[4096];
    if (out_fd_ >= 0) {
        ssize_t r;
        while ((r = read(out_fd_, buf, sizeof(buf))) > 0) {
            out_buf_.append(buf, (size_t)r);
            size_t pos;
            while ((pos = out_buf_.find('\n')) != std::string::npos) {
                std::string line = out_buf_.substr(0, pos);
                out_buf_.erase(0, pos + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                    line.pop_back();
                if (line.empty()) continue;
                Json obj;
                if (jsonParse(line, obj) && obj.isObject() && on_event_)
                    on_event_(obj);
            }
        }
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            close(out_fd_);
            out_fd_ = -1;
        }
    }
    if (err_fd_ >= 0) {
        ssize_t r;
        while ((r = read(err_fd_, buf, sizeof(buf))) > 0) {
            err_buf_.append(buf, (size_t)r);
            size_t pos;
            while ((pos = err_buf_.find('\n')) != std::string::npos) {
                std::string line = err_buf_.substr(0, pos);
                err_buf_.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty() && on_log_) on_log_(line);
            }
        }
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            close(err_fd_);
            err_fd_ = -1;
        }
    }
    int status = 0;
    pid_t w = waitpid(pid_, &status, WNOHANG);
    if (w == pid_ || (w < 0 && errno == ECHILD)) {
        /* Drain what's left and parse any complete lines. */
        if (out_fd_ >= 0) {
            ssize_t r;
            while ((r = read(out_fd_, buf, sizeof(buf))) > 0)
                out_buf_.append(buf, (size_t)r);
            size_t pos;
            while ((pos = out_buf_.find('\n')) != std::string::npos) {
                std::string line = out_buf_.substr(0, pos);
                out_buf_.erase(0, pos + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                    line.pop_back();
                if (line.empty()) continue;
                Json obj;
                if (jsonParse(line, obj) && obj.isObject() && on_event_)
                    on_event_(obj);
            }
            if (!out_buf_.empty()) {
                Json obj;
                if (jsonParse(out_buf_, obj) && obj.isObject() && on_event_)
                    on_event_(obj);
                out_buf_.clear();
            }
            close(out_fd_);
            out_fd_ = -1;
        }
        if (err_fd_ >= 0) {
            ssize_t r;
            while ((r = read(err_fd_, buf, sizeof(buf))) > 0)
                err_buf_.append(buf, (size_t)r);
            size_t pos;
            while ((pos = err_buf_.find('\n')) != std::string::npos) {
                std::string line = err_buf_.substr(0, pos);
                err_buf_.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty() && on_log_) on_log_(line);
            }
            if (!err_buf_.empty() && on_log_) on_log_(err_buf_);
            err_buf_.clear();
            close(err_fd_);
            err_fd_ = -1;
        }
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        bool was_cancelled = cancelled_;
        pid_ = -1;
        finished_ = true;
        if (on_finished_) on_finished_(code, was_cancelled);
    }
}
