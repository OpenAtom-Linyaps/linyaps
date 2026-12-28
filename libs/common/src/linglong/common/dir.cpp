// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dir.h"

#include "configure.h"
#include "linglong/common/xdg.h"

#include <unistd.h>

namespace linglong::common::dir {

std::filesystem::path getUserContainerInfoDir() noexcept
{
    return std::filesystem::path{ containerInfoRootPath } / std::to_string(::getuid());
}

std::filesystem::path getRuntimeDir() noexcept
{
    return xdg::getXDGRuntimeDir() / "linglong";
}

std::filesystem::path getAppRuntimeDir(const std::string &appId) noexcept
{
    return getRuntimeDir() / "apps" / appId;
}

std::filesystem::path getBundleDir(std::string_view containerId) noexcept
{
    return getRuntimeDir() / containerId;
}

std::filesystem::path getContainerCacheDir(const std::string &commit,
                                           const std::string &containerId) noexcept
{
    return std::filesystem::path{ LINGLONG_ROOT } / "cache" / commit / containerId;
}

std::filesystem::path getStagingDir() noexcept
{
    return std::filesystem::path{ LINGLONG_ROOT } / "staging";
}

std::filesystem::path getUserCacheDir() noexcept
{
    auto cacheDir = xdg::getXDGCacheHomeDir();
    // If neither XDG_CACHE_HOME nor HOME is set, use LINGLONG_ROOT/cache as fallback,
    // normally it's can only be written by the package manager
    if (cacheDir.empty()) {
        return std::filesystem::path{ LINGLONG_ROOT } / "cache";
    }

    return cacheDir / "linglong";
}

std::filesystem::path getUserRuntimeConfigDir() noexcept
{
    auto configDir = xdg::getXDGConfigHomeDir();
    // If neither XDG_CONFIG_HOME nor HOME is set, return empty path
    if (configDir.empty()) {
        return {};
    }

    return configDir / "linglong";
}

std::filesystem::path getSystemRuntimeConfigDir() noexcept
{
    return LINGLONG_SYSCONFDIR;
}

} // namespace linglong::common::dir
