// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/UabLayer.hpp"
#include "linglong/package/uab_file.h"
#include "linglong/package_manager/file_installation.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"

#include <optional>
#include <vector>

namespace linglong::service {

class UabInstallationAction : public FileInstallationAction
{
public:
    static std::shared_ptr<UabInstallationAction> create(int uabFD,
                                                         PackageManager &pm,
                                                         repo::OSTreeRepo &repo,
                                                         api::types::v1::CommonOptions options);

    static utils::error::Result<void>
    checkDistributionModeUABLayers(const std::vector<linglong::api::types::v1::UabLayer> &layers);

private:
    friend class UabInstallationTest;

    UabInstallationAction(int uabFD,
                          PackageManager &pm,
                          repo::OSTreeRepo &repo,
                          api::types::v1::CommonOptions options);

    utils::error::Result<void> installDistributionModeUAB(PackageTask &task,
                                                          TaskContainer &progress);
    utils::error::Result<void> installFile(PackageTask &task,
                                           const std::filesystem::path &path) override;
    utils::error::Result<void> loadUABFile(const std::filesystem::path &path);

    std::vector<api::types::v1::UabLayer> uabLayers;
    std::unique_ptr<package::UABFile> uabFile;
    std::filesystem::path uabMountPoint;
};

} // namespace linglong::service
