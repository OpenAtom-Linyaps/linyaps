// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/CommonOptions.hpp"
#include "linglong/api/types/v1/InteractionMessageType.hpp"
#include "linglong/package/reference.h"
#include "linglong/package_manager/download_queue.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/error/error.h"

#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace linglong::service {

class PackageManager;
class PackageTask;
class Task;

// Action is used to run some operations
// prepare and doAction may be run in different context
class Action
{
public:
    Action(PackageManager &pm, repo::OSTreeRepo &repo, api::types::v1::CommonOptions options)
        : pm(pm)
        , repo(repo)
        , options(options)
    {
    }

    virtual ~Action() = default;

    virtual utils::error::Result<void> prepare() = 0;
    virtual utils::error::Result<void> doAction(PackageTask &task) = 0;
    virtual std::string getTaskName() const;

protected:
    void setTaskName(std::string name);
    void setTaskMessage(std::string message);
    std::string getTaskMessage() const;

    struct ModuleToDownload
    {
        std::string module;
        repo::RefMetaData meta;
        api::types::v1::Repo repo;
    };

    struct RefToInstall
    {
        package::Reference ref;
        std::vector<std::string> modules;
        std::vector<ModuleToDownload> modulesToDownload;
        // Local content whose checkout or deployment is not complete yet.
        bool hasPendingModules{ false };

        bool needsDownload() const noexcept { return !modulesToDownload.empty(); }

        bool needsInstall() const noexcept { return hasPendingModules || needsDownload(); }
    };

    utils::error::Result<std::vector<DownloadQueue::Request>>
    downloadRequests(const std::vector<RefToInstall> &refs, bool statistics = true);
    utils::error::Result<void> installGroup(Task &task,
                                            const RefToInstall &group,
                                            DownloadQueue::Session &downloads);

    utils::error::Result<void>
    checkAppInstallPolicy(PackageTask &task,
                          const package::Reference &targetRef,
                          const std::optional<package::Reference> &defaultRef,
                          bool confirmDowngrade = false);

    utils::error::Result<void> confirmInstallChange(PackageTask &task,
                                                    api::types::v1::InteractionMessageType type,
                                                    const package::Reference &currentRef,
                                                    const package::Reference &targetRef);

    // Only the default App version may receive extra modules.
    static utils::error::Result<void> checkAppExtraModuleInstallPolicy(
      const package::Reference &targetRef, const std::optional<package::Reference> &defaultRef);

    utils::error::Result<RefToInstall> gatherRefToInstall(package::Reference ref,
                                                          const std::vector<std::string> &modules,
                                                          const repo::ModuleSources &sources,
                                                          bool fetchInfo = false);
    utils::error::Result<void> gatherModuleToInstall(RefToInstall &group,
                                                     std::string module,
                                                     std::optional<api::types::v1::Repo> remoteRepo,
                                                     bool fetchInfo = false);
    utils::error::Result<void> gatherAppDependencies(std::vector<RefToInstall> &refs,
                                                     const api::types::v1::PackageInfoV2 &info,
                                                     const package::Architecture &appArch);
    utils::error::Result<api::types::v1::PackageInfoV2>
    getInstallPackageInfo(const RefToInstall &group);
    void runPostInstallHooks(const package::Reference &ref,
                             const std::vector<std::string> &modules);
    static bool needsDependencyInstall(const std::vector<RefToInstall> &dependencies);
    void snapshotDependenciesOnce();
    void pruneUnusedDependencies();

    PackageManager &pm;
    repo::OSTreeRepo &repo;
    api::types::v1::CommonOptions options;

private:
    std::optional<std::unordered_set<package::Reference>> previousDependencies;
    mutable std::mutex taskTextMutex;
    std::string taskName;
    std::string taskMessage;
};

} // namespace linglong::service
