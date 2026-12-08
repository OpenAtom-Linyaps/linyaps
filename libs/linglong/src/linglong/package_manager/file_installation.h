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
    TaskContainer beginUnpack(PackageTask &task) const;
    utils::error::Result<void>
    installLayers(PackageTask &task,
                  TaskContainer &stages,
                  const std::vector<repo::OSTreeRepo::LayerImport> &sources);
    utils::error::Result<void> postInstall(PackageTask &task);

    std::vector<RefToInstall> dependencies;
    std::optional<package::Reference> targetRef;
    std::vector<std::string> targetModules;
    bool isApp{ false };

private:
    virtual utils::error::Result<void> installFile(PackageTask &task,
                                                   const std::filesystem::path &path) = 0;

    utils::error::Result<void> installDependencies(PackageTask &task, Task &progress);

    utils::fd::UniqueFd fd;
    std::string format;
};

} // namespace linglong::service
