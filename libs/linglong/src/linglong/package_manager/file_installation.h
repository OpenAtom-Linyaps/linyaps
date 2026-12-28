// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package_manager/action.h"
#include "linglong/utils/unique_fd.h"

namespace linglong::service {

// A local package supplies one or more modules of a single reference.
class FileInstallationAction : public Action
{
public:
    utils::error::Result<void> prepare() final;
    utils::error::Result<void> doAction(PackageTask &task) final;

protected:
    FileInstallationAction(int fd,
                           std::string format,
                           PackageManager &pm,
                           repo::OSTreeRepo &repo,
                           api::types::v1::CommonOptions options);

    utils::error::Result<void>
    prepareInstall(PackageTask &task, const std::vector<api::types::v1::PackageInfoV2> &modules);
    utils::error::Result<void> installDependencies(PackageTask &task);
    utils::error::Result<void>
    importAndPublish(PackageTask &task, const std::vector<repo::OSTreeRepo::LayerImport> &sources);
    utils::error::Result<void> postInstall(PackageTask &task);

    std::vector<RefToInstall> dependencies;

private:
    virtual utils::error::Result<void> installFile(PackageTask &task,
                                                   const std::filesystem::path &path) = 0;

    utils::fd::UniqueFd fd;
    std::string format;
    std::optional<package::Reference> targetRef;
    std::vector<std::string> targetModules;
    bool isApp{ false };
};

} // namespace linglong::service
