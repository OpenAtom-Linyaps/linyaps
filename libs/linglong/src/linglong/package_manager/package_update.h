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
           repo::OSTreeRepo &repo);

    virtual ~PackageUpdateAction() = default;

    virtual utils::error::Result<void> prepare() override;
    virtual utils::error::Result<void> doAction(PackageTask &task) override;

protected:
    virtual utils::error::Result<void> update(PackageTask &task);
    virtual utils::error::Result<void> postUpdate(Task &task);

private:
    using RefsToInstall = std::vector<RefToInstall>;

    PackageUpdateAction(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
                        bool depsOnly,
                        bool noAutoPrune,
                        PackageManager &pm,
                        repo::OSTreeRepo &repo);

    utils::error::Result<void> updateApp(Task &task,
                                         const api::types::v1::PackageInfoV2 &app,
                                         bool depsOnly);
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
    bool noAutoPrune;

    bool prepared = false;
    std::vector<api::types::v1::PackageInfoV2> appsToUpgrade;
    uint64_t taskTotalSize;
    uint64_t taskNeededSize;
    uint64_t taskFetchedSize;
    bool repositoryChanged = false;
};

} // namespace linglong::service
