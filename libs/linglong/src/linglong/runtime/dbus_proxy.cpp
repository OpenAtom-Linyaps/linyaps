// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/dbus_proxy.h"

#include "linglong/common/error.h"
#include "linglong/utils/log/log.h"

#include <fmt/format.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace linglong::runtime {

namespace {

constexpr auto READY_TIMEOUT = std::chrono::milliseconds(5000);
constexpr auto TERMINATE_GRACE = std::chrono::milliseconds(500);
constexpr auto TERMINATE_POLL_INTERVAL = std::chrono::milliseconds(10);

std::string_view busName(DBusBus bus)
{
    return bus == DBusBus::Session ? "session" : "system";
}

bool waitForExit(pid_t pid, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        int status = 0;
        auto result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid || (result == -1 && errno != EINTR)) {
            return true;
        }
        std::this_thread::sleep_for(TERMINATE_POLL_INTERVAL);
    }
    return false;
}

void terminateProcess(pid_t pid) noexcept
{
    if (pid <= 0) {
        return;
    }

    ::kill(pid, SIGTERM);
    if (waitForExit(pid, TERMINATE_GRACE)) {
        return;
    }

    ::kill(pid, SIGKILL);
    int status = 0;
    while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) { }
}

void cleanupFailedStart(const std::filesystem::path &socketPath,
                        const std::filesystem::path &workingDir) noexcept
{
    std::error_code ec;
    std::filesystem::remove(socketPath, ec);
    std::filesystem::remove(workingDir, ec);
}

} // namespace

std::filesystem::path dbusProxySocketPath(const std::filesystem::path &runtimeDir,
                                          std::string_view containerID,
                                          DBusBus bus) noexcept
{
    const auto shortID = containerID.substr(0, std::min<std::size_t>(16, containerID.size()));
    return runtimeDir / "linglong" / "dbus" / std::string{ shortID } / std::string{ busName(bus) };
}

std::vector<std::string> DBusProxy::buildArgs(const ResolvedDBusBusPolicy &policy,
                                              std::string_view busAddress,
                                              std::string_view socketPath,
                                              int readyFd)
{
    std::vector<std::string> args;
    args.emplace_back(busAddress);
    args.emplace_back(socketPath);

    if (policy.filter) {
        args.emplace_back("--filter");
    }

    auto appendPolicy = [&args](std::string_view category,
                                const std::vector<std::string> &entries) {
        for (const auto &entry : entries) {
            args.push_back(fmt::format("--{}={}", category, entry));
        }
    };

    appendPolicy("see", policy.see);
    appendPolicy("talk", policy.talk);
    appendPolicy("own", policy.own);
    appendPolicy("call", policy.call);
    appendPolicy("broadcast", policy.broadcast);

    args.insert(args.end(), policy.extraArgs.begin(), policy.extraArgs.end());

    if (policy.verbose
        && std::find(policy.extraArgs.begin(), policy.extraArgs.end(), "--log")
          == policy.extraArgs.end()) {
        args.emplace_back("--log");
    }

    args.push_back(fmt::format("--fd={}", readyFd));
    return args;
}

DBusProxy::DBusProxy(pid_t pid,
                     int controlFd,
                     std::filesystem::path socketPath,
                     std::filesystem::path logPath,
                     std::filesystem::path workingDir)
    : pid_(pid)
    , controlFd_(controlFd)
    , socketPath_(std::move(socketPath))
    , logPath_(std::move(logPath))
    , workingDir_(std::move(workingDir))
{
}

DBusProxy::~DBusProxy()
{
    stop();
}

void DBusProxy::stop() noexcept
{
    if (controlFd_ >= 0) {
        ::close(controlFd_);
        controlFd_ = -1;
    }

    if (pid_ > 0) {
        terminateProcess(pid_);
        pid_ = -1;
    }

    std::error_code ec;
    std::filesystem::remove(socketPath_, ec);
    std::filesystem::remove(workingDir_, ec);
}

utils::error::Result<std::unique_ptr<DBusProxy>>
DBusProxy::start(const DBusProxyStartOptions &options) noexcept
{
    LINGLONG_TRACE(fmt::format("start D-Bus {} proxy", busName(options.bus)));

    if (options.runtimeDir.empty()) {
        return LINGLONG_ERR("XDG_RUNTIME_DIR is not set");
    }
    if (options.busAddress.empty()) {
        return LINGLONG_ERR("D-Bus upstream address is empty");
    }
    if (options.containerID.empty()) {
        return LINGLONG_ERR("container ID is empty");
    }

    const auto socketPath =
      dbusProxySocketPath(options.runtimeDir, options.containerID, options.bus);
    const auto proxyDir = socketPath.parent_path();
    const auto logPath = proxyDir / (std::string{ busName(options.bus) } + ".log");

    if (std::string(socketPath).size() >= sizeof(sockaddr_un::sun_path)) {
        return LINGLONG_ERR(fmt::format("D-Bus proxy socket path is too long ({} bytes): {}",
                                        std::string(socketPath).size(),
                                        socketPath.string()));
    }

    std::error_code ec;
    std::filesystem::create_directories(proxyDir, ec);
    if (ec) {
        return LINGLONG_ERR("failed to create D-Bus proxy directory " + proxyDir.string(), ec);
    }
    if (::chmod(proxyDir.c_str(), 0700) != 0) {
        return LINGLONG_ERR(fmt::format("failed to set D-Bus proxy directory permissions: {}",
                                        common::error::errorString(errno)));
    }

    std::filesystem::remove(socketPath, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return LINGLONG_ERR("failed to remove stale D-Bus proxy socket", ec);
    }
    ec.clear();

    int pipeFds[2] = { -1, -1 };
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
        return LINGLONG_ERR(fmt::format("failed to create D-Bus proxy readiness pipe: {}",
                                        common::error::errorString(errno)));
    }
    const int readFd = pipeFds[0];
    const int writeFd = pipeFds[1];
    const int childReadyFd = writeFd == 3 ? 4 : 3;

    posix_spawn_file_actions_t actions;
    int spawnRc = ::posix_spawn_file_actions_init(&actions);
    if (spawnRc != 0) {
        ::close(readFd);
        ::close(writeFd);
        cleanupFailedStart(socketPath, proxyDir);
        return LINGLONG_ERR(fmt::format("failed to initialize posix_spawn file actions: {}",
                                        common::error::errorString(spawnRc)));
    }

    const std::string outputPath = options.policy.verbose ? logPath.string() : "/dev/null";
    auto addOpen = [&actions](int fd, const char *path, int flags, mode_t mode) {
        return ::posix_spawn_file_actions_addopen(&actions, fd, path, flags, mode);
    };

    spawnRc = addOpen(STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (spawnRc == 0) {
        spawnRc = addOpen(STDOUT_FILENO, outputPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    }
    if (spawnRc == 0) {
        spawnRc = ::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    }
    if (spawnRc == 0) {
        spawnRc = ::posix_spawn_file_actions_adddup2(&actions, writeFd, childReadyFd);
    }
    if (spawnRc != 0) {
        ::posix_spawn_file_actions_destroy(&actions);
        ::close(readFd);
        ::close(writeFd);
        cleanupFailedStart(socketPath, proxyDir);
        return LINGLONG_ERR(fmt::format("failed to configure D-Bus proxy stdio: {}",
                                        common::error::errorString(spawnRc)));
    }

    auto proxyArgs =
      buildArgs(options.policy, options.busAddress, socketPath.string(), childReadyFd);
    std::vector<std::string> args;
    args.reserve(proxyArgs.size() + 1);
    args.emplace_back("xdg-dbus-proxy");
    args.insert(args.end(), proxyArgs.begin(), proxyArgs.end());

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (auto &arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    pid_t pid = -1;
    spawnRc = ::posix_spawnp(&pid, "xdg-dbus-proxy", &actions, nullptr, argv.data(), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(writeFd);

    if (spawnRc != 0) {
        ::close(readFd);
        cleanupFailedStart(socketPath, proxyDir);
        return LINGLONG_ERR(
          fmt::format("failed to spawn xdg-dbus-proxy: {}", common::error::errorString(spawnRc)));
    }

    bool ready = false;
    std::string failureReason;
    const auto deadline = std::chrono::steady_clock::now() + READY_TIMEOUT;
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            failureReason = "timed out waiting for xdg-dbus-proxy to become ready";
            break;
        }
        const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();

        pollfd pollFd{ .fd = readFd, .events = POLLIN, .revents = 0 };
        auto pollRc = ::poll(&pollFd, 1, static_cast<int>(remaining));
        if (pollRc < 0) {
            if (errno == EINTR) {
                continue;
            }
            failureReason = fmt::format("failed to wait for xdg-dbus-proxy: {}",
                                        common::error::errorString(errno));
            break;
        }
        if (pollRc == 0) {
            failureReason = "timed out waiting for xdg-dbus-proxy to become ready";
            break;
        }

        char byte = 0;
        auto readRc = ::read(readFd, &byte, 1);
        if (readRc == 1) {
            ready = true;
            break;
        }
        if (readRc == 0) {
            failureReason = "xdg-dbus-proxy exited before becoming ready";
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        failureReason = fmt::format("failed to read xdg-dbus-proxy readiness: {}",
                                    common::error::errorString(errno));
        break;
    }

    if (!ready) {
        terminateProcess(pid);
        ::close(readFd);
        cleanupFailedStart(socketPath, proxyDir);
        return LINGLONG_ERR(failureReason);
    }

    if (options.policy.verbose) {
        if (::chmod(logPath.c_str(), 0600) != 0) {
            LogW("failed to restrict permissions of D-Bus proxy log {}: {}",
                 logPath.string(),
                 common::error::errorString(errno));
        }
        LogI("D-Bus {} proxy log: {}", busName(options.bus), logPath.string());
    }

    LogD("started xdg-dbus-proxy for D-Bus {} bus at {}",
         busName(options.bus),
         socketPath.string());

    return std::unique_ptr<DBusProxy>(new DBusProxy(pid, readFd, socketPath, logPath, proxyDir));
}

} // namespace linglong::runtime
