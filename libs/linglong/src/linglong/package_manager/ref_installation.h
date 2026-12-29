// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package/fuzzy_reference.h"
#include "linglong/package_manager/action.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/repo/remote_packages.h"

#include <algorithm>
#include <set>

namespace linglong::service {

class Task;

class RefInstallationAction : public Action
{
public:
    static std::shared_ptr<RefInstallationAction>
    create(package::FuzzyReference fuzzyRef,
           std::vector<std::string> modules,
           PackageManager &pm,
           repo::OSTreeRepo &repo,
           api::types::v1::CommonOptions options,
           std::optional<std::string> repoAlias,
           std::vector<std::string> optionalModules = {});

    static void checkModules(const std::vector<std::string> &modules,
                             bool &hasBinary,
                             bool &extraModule);
    static bool extraModuleOnly(const std::vector<std::string> &modules);

    virtual ~RefInstallationAction() = default;

    utils::error::Result<void> prepare() override { return LINGLONG_OK; }

    utils::error::Result<void> doAction(PackageTask &task) override;

private:
    struct InstallPlan
    {
        package::Reference targetRef;
        bool isApp;
        bool replacesApp{ false };
        // Target module names before the plan is completed.
        std::vector<std::string> modules;
        std::set<std::string> installedModules;
        bool modulesAvailableLocally{ true };
        std::vector<RefToInstall> refs;

        // Download work is known after completeInstallPlan() has resolved the sources.
        bool needsDownload() const noexcept
        {
            return std::any_of(refs.begin(), refs.end(), [](const auto &group) {
                return group.needsDownload();
            });
        }
    };

    utils::error::Result<InstallPlan> preInstall(Task &task);
    utils::error::Result<void> install(Task &task, const InstallPlan &plan);
    utils::error::Result<void> postInstall(Task &task, const InstallPlan &plan);

    utils::error::Result<InstallPlan> createInstallPlan(package::Reference targetRef, bool isApp);
    utils::error::Result<InstallPlan>
    completeInstallPlan(InstallPlan plan, const std::optional<repo::RemotePackages> &candidates);

    RefInstallationAction(package::FuzzyReference fuzzyRef,
                          std::vector<std::string> modules,
                          std::vector<std::string> optionalModules,
                          PackageManager &pm,
                          repo::OSTreeRepo &repo,
                          api::types::v1::CommonOptions options,
                          std::optional<std::string> repoAlias);

    package::FuzzyReference fuzzyRef;
    // Modules that must be available in the selected remote group.
    const std::vector<std::string> modules;
    // Modules installed when available, otherwise ignored.
    const std::vector<std::string> optionalModules;
    const bool installingExtraModulesOnly = extraModuleOnly(modules);

    std::optional<std::string> repoAlias;
    PackageTask *mainTask;
    uint64_t taskTotalSize;
    uint64_t taskNeededSize;
    uint64_t taskFetchedSize;
};

} // namespace linglong::service
