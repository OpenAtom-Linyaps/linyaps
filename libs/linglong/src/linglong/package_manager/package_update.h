// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/PackageManager1Package.hpp"
#include "linglong/package/reference.h"
#include "linglong/package_manager/action.h"
#include "linglong/repo/ostree_repo.h"

namespace linglong::package {
class FuzzyReference;
}

namespace linglong::service {

class Task;

class PackageUpdateAction : public Action
{
public:
    static std::shared_ptr<PackageUpdateAction>
    create(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
           bool depsOnly,
           bool noAutoPrune,
           PackageManager &pm,
           repo::OSTreeRepo &repo,
           bool downloadOnly = false);

    virtual ~PackageUpdateAction() = default;

    virtual utils::error::Result<void> prepare() override;
    virtual utils::error::Result<void> doAction(PackageTask &task) override;

protected:
    struct UpdateResult
    {
        std::vector<DownloadQueue::Request> requests;
        std::vector<std::string> failedApps;
    };

    // Normal updates are applied immediately; download-only updates return requests to enqueue.
    virtual utils::error::Result<UpdateResult>
    update(PackageTask &task, const std::vector<api::types::v1::PackageInfoV2> &apps);
    virtual utils::error::Result<void> postUpdate(Task &task);

private:
    utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> selectApps();

    using RefsToInstall = std::vector<RefToInstall>;

    PackageUpdateAction(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
                        bool depsOnly,
                        bool noAutoPrune,
                        PackageManager &pm,
                        repo::OSTreeRepo &repo,
                        bool downloadOnly);

    utils::error::Result<std::vector<DownloadQueue::Request>>
    updateApp(PackageTask &task, const api::types::v1::PackageInfoV2 &app);
    utils::error::Result<std::optional<RefToInstall>>
    gatherRefToUpdate(const package::FuzzyReference &fuzzyRef,
                      std::optional<package::Reference> &local,
                      bool installIfMissing = false);
    utils::error::Result<void> gatherExtensionsToUpdate(RefsToInstall &refsToInstall,
                                                        const api::types::v1::PackageInfoV2 &info,
                                                        const package::Architecture &arch);
    utils::error::Result<void> gatherDepsToUpdate(RefsToInstall &refsToInstall,
                                                  package::FuzzyReference fuzzyRef,
                                                  bool isExtension = false);
    utils::error::Result<void> gatherAppDepsToUpgrade(RefsToInstall &refsToInstall,
                                                      const api::types::v1::PackageInfoV2 &info,
                                                      const package::Architecture &arch);

    std::vector<api::types::v1::PackageManager1Package> toUpgrade;
    bool depsOnly;
    const bool downloadOnly;

    bool repositoryChanged = false;
};

} // namespace linglong::service
