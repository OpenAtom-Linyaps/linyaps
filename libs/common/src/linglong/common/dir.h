// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <filesystem>

namespace linglong::common::dir {

// linglong Runtime directory is $XDG_RUNTIME_DIR/linglong, for example:
// /run/user/$UID/linglong
// /tmp/linglong-runtime-$UID/linglong
constexpr auto containerLockPath = "/run/linglong/.lock";

constexpr auto repoLockPath = "/run/linglong/lock";

constexpr auto cdiDriverRuntimeDir = "/run/linglong-cdi-drv";
constexpr auto containerInfoRootPath = "/run/linglong";

// Directory for the current user's container usage records and CLI locks.
std::filesystem::path getUserContainerInfoDir() noexcept;

std::filesystem::path getRuntimeDir() noexcept;

std::filesystem::path getAppRuntimeDir(const std::string &appId) noexcept;

std::filesystem::path getBundleDir(std::string_view containerId) noexcept;

// container cache directory used by both CLI and PM
std::filesystem::path getContainerCacheDir(const std::string &commit,
                                           const std::string &containerId) noexcept;

std::filesystem::path getStagingDir() noexcept;

// user cache directory for linglong in the following order:
// 1. $XDG_CACHE_HOME/linglong
// 2. $HOME/.cache/linglong, if $XDG_CACHE_HOME is either not set or empty
// 3. LINGLONG_ROOT/cache, if $HOME is either not set or empty
std::filesystem::path getUserCacheDir() noexcept;

std::filesystem::path getUserRuntimeConfigDir() noexcept;

std::filesystem::path getSystemRuntimeConfigDir() noexcept;

} // namespace linglong::common::dir
