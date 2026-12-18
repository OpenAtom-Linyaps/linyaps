// SPDX-FileCopyrightText: 2025 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/utils/error/error.h"

#include <string>
#include <string_view>
#include <utility>

namespace linglong::driver::detect {

struct GraphicsDriverInfo
{
    std::string identify;
    std::string packageName;
    std::string packageVersion;
    std::string repoName{ "stable" };
};

class DriverDetector
{
public:
    virtual ~DriverDetector() = default;

    // Main detection method - returns driver info if detected
    virtual utils::error::Result<GraphicsDriverInfo> detect() = 0;

    // Check if the driver package is installed
    virtual utils::error::Result<bool> checkPackageInstalled(const std::string &packageName) = 0;

    // Check if the driver package can upgraded
    virtual utils::error::Result<bool> checkPackageUpgradable(const std::string &packageName) = 0;

    // Get the Identify of driver this detector handles
    virtual std::string getDriverIdentify() const = 0;
};

class RepoDriverDetector : public DriverDetector
{
public:
    utils::error::Result<bool> checkPackageInstalled(const std::string &packageName) override;
    utils::error::Result<bool> checkPackageUpgradable(const std::string &packageName) override;
    virtual utils::error::Result<std::pair<bool, GraphicsDriverInfo>>
    getPackageInfoFromRemoteRepo(const std::string &packageName);

protected:
    RepoDriverDetector(std::string cliCommand, std::string_view driverName)
        : cliCommand_(std::move(cliCommand))
        , driverName_(driverName)
    {
    }

    utils::error::Result<GraphicsDriverInfo> detectPackage(const std::string &packageName);
    bool compareVersions(std::string_view candidate, std::string_view installed) const noexcept;

private:
    utils::error::Result<std::pair<bool, GraphicsDriverInfo>>
    getInstalledGraphicsDriverInfo(const std::string &packageName) const;

    std::string cliCommand_;
    std::string driverName_;
};

} // namespace linglong::driver::detect
