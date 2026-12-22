// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "json.h"
#include <sys/types.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class InstallerCli {
public:
    using EventCb = std::function<void(const Json &)>;
    using LogCb = std::function<void(const std::string &)>;
    using FinishedCb = std::function<void(int code, bool cancelled, uint64_t generation)>;

    InstallerCli() = default;
    ~InstallerCli();
    InstallerCli(const InstallerCli &) = delete;
    InstallerCli &operator=(const InstallerCli &) = delete;

    static std::string binaryPath();
    static bool isRoot();
    static bool sudoAvailable();

    /* Set from the GUI signal handler so a blocking runJson() can stop its
     * child promptly instead of waiting for its timeout. */
    static void requestShutdown();
    static bool shutdownRequested();

    void setCallbacks(EventCb onEvent, LogCb onLog, FinishedCb onFinished);

    bool runJson(const std::vector<std::string> &args, Json *out,
                 std::string *error, int timeoutMs = 180000);

    bool startInstall(const std::vector<std::string> &args);
    void cancelInstall();
    bool stopAndWait(int graceMs = 1500);
    bool installRunning() const;
    uint64_t generation() const { return generation_; }
    void poll();

private:
    static std::vector<std::string> elevated(const std::vector<std::string> &args);
    void closePipeFds();
    void resetRunState();

    EventCb on_event_;
    LogCb on_log_;
    FinishedCb on_finished_;

    pid_t pid_ = -1;
    int out_fd_ = -1;
    int err_fd_ = -1;
    std::string out_buf_;
    std::string err_buf_;
    std::string pending_line_;
    bool cancelled_ = false;
    bool finished_ = false;
    uint64_t generation_ = 0;
    long long cancel_escalate_ms_ = 0;
    long long cancel_kill_resend_ms_ = 0;
    bool cancel_killed_ = false;
    std::vector<pid_t> cancel_pids_;
};
