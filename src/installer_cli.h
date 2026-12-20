// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "json.h"
#include <sys/types.h>
#include <functional>
#include <string>
#include <vector>

class InstallerCli {
public:
    using EventCb = std::function<void(const Json &)>;
    using LogCb = std::function<void(const std::string &)>;
    using FinishedCb = std::function<void(int code, bool cancelled)>;

    static std::string binaryPath();
    static bool isRoot();
    static bool sudoAvailable();

    void setCallbacks(EventCb onEvent, LogCb onLog, FinishedCb onFinished);

    bool runJson(const std::vector<std::string> &args, Json *out,
                 std::string *error, int timeoutMs = 180000);

    void startInstall(const std::vector<std::string> &args);
    void cancelInstall();
    bool installRunning() const;
    void poll();

private:
    static std::vector<std::string> elevated(const std::vector<std::string> &args);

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
};
