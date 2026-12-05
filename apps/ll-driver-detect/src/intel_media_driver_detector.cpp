// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "intel_media_driver_detector.h"

#include "linglong/utils/error/error.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <filesystem>

namespace linglong::driver::detect {

IntelMediaDriverDetector::IntelMediaDriverDetector(
  std::vector<std::filesystem::path> intelGpuModulePaths, std::string cliCommand)
    : RepoDriverDetector(std::move(cliCommand), "Intel media")
    , intelGpuModulePaths_(std::move(intelGpuModulePaths))
{
}

utils::error::Result<GraphicsDriverInfo> IntelMediaDriverDetector::detect()
{
    LINGLONG_TRACE("Intel media driver detection started");

    // Without an Intel GPU there is no reason to talk to the repository at all, so
    // bail out before running any ll-cli command.
    if (!isIntelGpuPresent()) {
        return LINGLONG_ERR("No Intel GPU found on the host");
    }

    return detectPackage(getDriverIdentify());
}

bool IntelMediaDriverDetector::isIntelGpuPresent() const
{
    // The i915 and xe kernel modules both expose an Intel GPU to userspace; the
    // presence of either module directory is what we treat as "Intel GPU present".
    return std::any_of(intelGpuModulePaths_.begin(),
                       intelGpuModulePaths_.end(),
                       [](const std::filesystem::path &modulePath) {
                           return std::filesystem::exists(modulePath);
                       });
}

} // namespace linglong::driver::detect
