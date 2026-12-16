// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/runtime/dbus_policy.h"
#include "linglong/utils/error/error.h"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <sys/types.h>

namespace linglong::runtime {

enum class DBusBus {
    Session,
    System,
};

[[nodiscard]] std::filesystem::path dbusProxySocketPath(const std::filesystem::path &runtimeDir,
                                                        std::string_view containerID,
                                                        DBusBus bus) noexcept;

struct DBusProxyStartOptions
{
    DBusBus bus;
    ResolvedDBusBusPolicy policy;
    std::string containerID;
    std::filesystem::path runtimeDir;
    std::string busAddress;
};

class DBusProxy
{
public:
    static utils::error::Result<std::unique_ptr<DBusProxy>>
    start(const DBusProxyStartOptions &options) noexcept;

    static std::vector<std::string> buildArgs(const ResolvedDBusBusPolicy &policy,
                                              std::string_view busAddress,
                                              std::string_view socketPath,
                                              int readyFd);

    DBusProxy(const DBusProxy &) = delete;
    DBusProxy &operator=(const DBusProxy &) = delete;
    DBusProxy(DBusProxy &&) = delete;
    DBusProxy &operator=(DBusProxy &&) = delete;
    ~DBusProxy();

    [[nodiscard]] const std::filesystem::path &socketPath() const noexcept { return socketPath_; }

    [[nodiscard]] const std::filesystem::path &logPath() const noexcept { return logPath_; }

private:
    DBusProxy(pid_t pid,
              int controlFd,
              std::filesystem::path socketPath,
              std::filesystem::path logPath,
              std::filesystem::path workingDir);
    void stop() noexcept;

    pid_t pid_{ -1 };
    int controlFd_{ -1 };
    std::filesystem::path socketPath_;
    std::filesystem::path logPath_;
    std::filesystem::path workingDir_;
};

} // namespace linglong::runtime
