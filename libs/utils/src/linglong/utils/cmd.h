/*
 * SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/utils/error/error.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace linglong::utils {

// Executes a command from the standard system PATH
// blocking until the child process exits, and the stdout of the child process is returned
class Cmd
{
public:
    explicit Cmd(std::string command) noexcept;
    virtual ~Cmd();

    virtual bool exists() noexcept;
    virtual utils::error::Result<std::string>
    exec(const std::vector<std::string> &args = {}) noexcept;
    virtual Cmd &setEnv(const std::string &name, const std::string &value) noexcept;
    // If the child closes stdin early, exec() stops writing on EPIPE and still
    // collects output and checks the child's exit status.
    virtual Cmd &toStdin(std::string content) noexcept;
    // A positive timeout terminates the command's process group on expiration.
    // Nonpositive values disable the timeout (the default is zero).
    virtual Cmd &setTimeout(std::chrono::milliseconds timeout) noexcept;

private:
    std::filesystem::path getCommandPath();

    std::string m_command;
    std::map<std::string, std::string> m_envs;
    std::string m_stdinContent;
    std::chrono::milliseconds m_timeout{ 0 };
};

} // namespace linglong::utils
