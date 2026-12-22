// SPDX-License-Identifier: GPL-3.0-or-later
#include "installer_cli.h"
#include "json.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef ARMDECK_INSTALL_BIN
#define ARMDECK_INSTALL_BIN "/usr/local/bin/armdeck-install"
#endif

static volatile sig_atomic_t g_cli_shutdown_requested = 0;

static long long monotonic_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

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

void InstallerCli::requestShutdown()
{
    g_cli_shutdown_requested = 1;
}

bool InstallerCli::shutdownRequested()
{
    return g_cli_shutdown_requested != 0;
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

static std::vector<long long> childPids(long long parent)
{
    std::vector<long long> out;
    DIR *d = opendir("/proc");
    if (!d) return out;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        char *end = nullptr;
        long long pid = strtoll(ent->d_name, &end, 10);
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
        long long ppid = 0;
        sscanf(rp + 4, "%lld", &ppid);
        if (ppid == parent) out.push_back(pid);
    }
    closedir(d);
    return out;
}

static void collectDescendants(long long pid, std::vector<long long> &out)
{
    for (long long c : childPids(pid)) {
        collectDescendants(c, out);
        out.push_back(c);
    }
}

/* Terminate the child, its process group and every descendant found in /proc.
 * Descendants accumulated in tracked survive parent-exit/reparenting. */
static void signal_process_tree(pid_t pid, int sig, std::vector<pid_t> *tracked)
{
    if (pid <= 0) return;
    std::vector<long long> descendants;
    collectDescendants(pid, descendants);
    if (tracked) {
        for (long long p : descendants)
            if (p > 1 && p != (long long)getpid())
                tracked->push_back((pid_t)p);
        for (pid_t p : *tracked)
            if (p > 1 && p != getpid())
                kill(p, sig);
    }
    for (long long p : descendants)
        if (p > 1 && p != (long long)getpid())
            kill((pid_t)p, sig);
    kill(-pid, sig);
    if (pid != getpid()) kill(pid, sig);
}

static bool reap_with_timeout(pid_t pid, int timeout_ms, int *status_out,
                              bool interruptible)
{
    long long deadline = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (status_out) *status_out = status;
            return true;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == ECHILD) {
                if (status_out) *status_out = 0;
                return true;
            }
            return false;
        }
        if (interruptible && InstallerCli::shutdownRequested()) return false;
        if (monotonic_ms() >= deadline) return false;
        struct timespec ts = {0, 20 * 1000 * 1000};
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
    }
}

static bool terminate_process_tree(pid_t pid, int grace_ms,
                                   std::vector<pid_t> *tracked, int *status_out)
{
    if (pid <= 0) return true;
    signal_process_tree(pid, SIGTERM, tracked);
    if (reap_with_timeout(pid, grace_ms, status_out, false)) return true;
    signal_process_tree(pid, SIGKILL, tracked);
    if (reap_with_timeout(pid, 2000, status_out, false)) return true;
    signal_process_tree(pid, SIGKILL, tracked);
    return reap_with_timeout(pid, 1000, status_out, false);
}

void InstallerCli::closePipeFds()
{
    if (out_fd_ >= 0) close(out_fd_);
    if (err_fd_ >= 0) close(err_fd_);
    out_fd_ = -1;
    err_fd_ = -1;
}

void InstallerCli::resetRunState()
{
    out_buf_.clear();
    err_buf_.clear();
    pending_line_.clear();
    cancelled_ = false;
    finished_ = false;
    cancel_escalate_ms_ = 0;
    cancel_kill_resend_ms_ = 0;
    cancel_killed_ = false;
    cancel_pids_.clear();
}

static void parse_event_line(const std::string &line,
                             std::function<void(const Json &)> *on_event)
{
    if (!on_event || !*on_event) return;
    Json obj;
    if (jsonParse(line, obj) && obj.isObject()) (*on_event)(obj);
}

static void log_line(const std::string &line,
                     std::function<void(const std::string &)> *on_log)
{
    if (!on_log || !*on_log || line.empty()) return;
    (*on_log)(line);
}

static bool run_json_command(const std::vector<std::string> &cmd, Json *out,
                             std::string *error, int timeoutMs, bool *timed_out)
{
    if (timed_out) *timed_out = false;
    if (error) error->clear();
    if (InstallerCli::shutdownRequested()) {
        if (error) *error = "已取消";
        return false;
    }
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
    fcntl(ofd, F_SETFD, FD_CLOEXEC);
    fcntl(efd, F_SETFD, FD_CLOEXEC);
    std::string outBytes, errBytes;
    long long deadline = timeoutMs > 0 ? monotonic_ms() + timeoutMs : 0;
    bool timed_out_local = false;
    while (ofd >= 0 || efd >= 0) {
        if (InstallerCli::shutdownRequested()) {
            timed_out_local = true;
            break;
        }
        struct pollfd pfds[2];
        int n = 0;
        if (ofd >= 0) { pfds[n].fd = ofd; pfds[n].events = POLLIN | POLLHUP; pfds[n].revents = 0; n++; }
        if (efd >= 0) { pfds[n].fd = efd; pfds[n].events = POLLIN | POLLHUP; pfds[n].revents = 0; n++; }
        int slice = 100;
        if (deadline > 0) {
            long long remain = deadline - monotonic_ms();
            if (remain <= 0) {
                timed_out_local = true;
                break;
            }
            if (remain < slice) slice = (int)remain;
        }
        int rc = ::poll(pfds, (nfds_t)n, slice);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        for (int i = 0; i < n; i++) {
            int fd = pfds[i].fd;
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[4096];
            ssize_t r;
            while ((r = read(fd, buf, sizeof(buf))) > 0) {
                if (fd == ofd) outBytes.append(buf, (size_t)r);
                else errBytes.append(buf, (size_t)r);
            }
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                if (fd == ofd) { close(ofd); ofd = -1; }
                else { close(efd); efd = -1; }
            }
        }
    }
    if (ofd >= 0) close(ofd);
    if (efd >= 0) close(efd);

    int status = 0;
    if (!timed_out_local) {
        if (deadline > 0) {
            long long remain = deadline - monotonic_ms();
            if (remain <= 0 || !reap_with_timeout(pid, (int)remain, &status, true))
                timed_out_local = true;
        } else {
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
    }
    if (timed_out_local) {
        terminate_process_tree(pid, 1000, nullptr, &status);
        if (timed_out) *timed_out = true;
        if (error) *error = InstallerCli::shutdownRequested()
                                ? "已取消" : "安装器超时或没有响应";
        return false;
    }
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

InstallerCli::~InstallerCli()
{
    on_event_ = nullptr;
    on_log_ = nullptr;
    on_finished_ = nullptr;
    if (pid_ > 0 && !finished_)
        stopAndWait(1500);
    else {
        closePipeFds();
        pid_ = -1;
    }
}

bool InstallerCli::runJson(const std::vector<std::string> &args, Json *out,
                           std::string *error, int timeoutMs)
{
    if (error) error->clear();
    const bool privileged = !(args.size() > 0 && args[0] == "disks");
    if (!privileged) {
        /* disks only reads metadata and is documented to run unprivileged;
         * fall back to the sudo path only if the direct run fails. */
        std::vector<std::string> direct;
        direct.push_back(binaryPath());
        direct.insert(direct.end(), args.begin(), args.end());
        bool timed_out = false;
        if (run_json_command(direct, out, error, timeoutMs, &timed_out))
            return true;
        if (timed_out || shutdownRequested()) return false;
        if (isRoot() || getenv("ARMDECK_INSTALL_NO_SUDO") || !sudoAvailable())
            return false;
        std::vector<std::string> cmd = elevated(args);
        return run_json_command(cmd, out, error, timeoutMs, &timed_out);
    }
    const std::vector<std::string> cmd = elevated(args);
    bool timed_out = false;
    return run_json_command(cmd, out, error, timeoutMs, &timed_out);
}

bool InstallerCli::installRunning() const
{
    return pid_ > 0 && !finished_;
}

bool InstallerCli::startInstall(const std::vector<std::string> &args)
{
    if (installRunning()) return false;
    if (pid_ > 0) {
        int st = 0;
        pid_t w = waitpid(pid_, &st, WNOHANG);
        if (w == 0) return false;
        pid_ = -1;
    }
    closePipeFds();
    resetRunState();
    const std::vector<std::string> cmd = elevated(args);
    int outpipe[2], errpipe[2];
    if (pipe(outpipe) != 0) return false;
    if (pipe(errpipe) != 0) { close(outpipe[0]); close(outpipe[1]); return false; }
    pid_t pid = fork();
    if (pid < 0) {
        close(outpipe[0]); close(outpipe[1]);
        close(errpipe[0]); close(errpipe[1]);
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
    pid_ = pid;
    generation_++;
    out_fd_ = outpipe[0];
    err_fd_ = errpipe[0];
    fcntl(out_fd_, F_SETFL, fcntl(out_fd_, F_GETFL, 0) | O_NONBLOCK);
    fcntl(err_fd_, F_SETFL, fcntl(err_fd_, F_GETFL, 0) | O_NONBLOCK);
    fcntl(out_fd_, F_SETFD, FD_CLOEXEC);
    fcntl(err_fd_, F_SETFD, FD_CLOEXEC);
    return true;
}

void InstallerCli::cancelInstall()
{
    if (pid_ <= 0 || finished_) return;
    bool already = cancelled_;
    cancelled_ = true;
    if (already) {
        /* A second cancel request forces immediate SIGKILL escalation. */
        signal_process_tree(pid_, SIGKILL, &cancel_pids_);
        cancel_killed_ = true;
        cancel_escalate_ms_ = 0;
        cancel_kill_resend_ms_ = monotonic_ms() + 500;
    } else {
        signal_process_tree(pid_, SIGTERM, &cancel_pids_);
        cancel_escalate_ms_ = monotonic_ms() + 1500;
        cancel_killed_ = false;
        cancel_kill_resend_ms_ = 0;
    }
}

bool InstallerCli::stopAndWait(int graceMs)
{
    closePipeFds();
    bool ok = true;
    if (pid_ > 0 && !finished_) {
        cancelled_ = true;
        int status = 0;
        int grace = graceMs > 0 ? graceMs : 1500;
        if (!terminate_process_tree(pid_, grace, &cancel_pids_, &status)) {
            fprintf(stderr,
                    "[armdeck-install-gui] installer pid %ld did not exit after SIGKILL\n",
                    (long)pid_);
            ok = false;
        }
    }
    pid_ = -1;
    resetRunState();
    finished_ = true;
    return ok;
}

void InstallerCli::poll()
{
    if (pid_ <= 0) return;
    if (!finished_ && cancelled_) {
        long long now = monotonic_ms();
        if (!cancel_killed_ && cancel_escalate_ms_ > 0 && now >= cancel_escalate_ms_) {
            signal_process_tree(pid_, SIGKILL, &cancel_pids_);
            cancel_killed_ = true;
            cancel_kill_resend_ms_ = now + 500;
        } else if (cancel_killed_ && cancel_kill_resend_ms_ > 0 &&
                   now >= cancel_kill_resend_ms_) {
            signal_process_tree(pid_, SIGKILL, &cancel_pids_);
            cancel_kill_resend_ms_ = now + 500;
        }
    }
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
                parse_event_line(line, &on_event_);
            }
        }
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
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
                log_line(line, &on_log_);
            }
        }
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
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
                parse_event_line(line, &on_event_);
            }
            if (!out_buf_.empty()) {
                parse_event_line(out_buf_, &on_event_);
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
                log_line(line, &on_log_);
            }
            if (!err_buf_.empty()) log_line(err_buf_, &on_log_);
            err_buf_.clear();
            close(err_fd_);
            err_fd_ = -1;
        }
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        bool was_cancelled = cancelled_;
        uint64_t gen = generation_;
        pid_ = -1;
        resetRunState();
        finished_ = true;
        if (on_finished_) on_finished_(code, was_cancelled, gen);
    }
}
