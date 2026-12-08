// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "package_update.h"

#include "linglong/api/types/v1/CommonOptions.hpp"
#include "linglong/extension/extension.h"
#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/log/log.h"

#include <fmt/ranges.h>

#include <unordered_set>

namespace linglong::service {

std::shared_ptr<PackageUpdateAction>
PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
                            bool depsOnly,
                            bool noAutoPrune,
                            PackageManager &pm,
                            repo::OSTreeRepo &repo,
                            bool downloadOnly)
{
    auto p =
      new PackageUpdateAction(std::move(toUpgrade), depsOnly, noAutoPrune, pm, repo, downloadOnly);
    return std::shared_ptr<PackageUpdateAction>(p);
}

PackageUpdateAction::PackageUpdateAction(
  std::vector<api::types::v1::PackageManager1Package> toUpgrade,
  bool depsOnly,
  bool noAutoPrune,
  PackageManager &pm,
  repo::OSTreeRepo &repo,
  bool downloadOnly)
    : Action(pm, repo, api::types::v1::CommonOptions{ .noAutoPrune = noAutoPrune })
    , toUpgrade(std::move(toUpgrade))
    , depsOnly(depsOnly)
    , downloadOnly(downloadOnly)
{
}

utils::error::Result<void> PackageUpdateAction::prepare()
{
    LINGLONG_TRACE("package update prepare");

    setTaskName(fmt::format("update apps"));
    return LINGLONG_OK;
}

utils::error::Result<std::vector<api::types::v1::PackageInfoV2>> PackageUpdateAction::selectApps()
{
    LINGLONG_TRACE("select applications to upgrade");

    std::vector<api::types::v1::PackageInfoV2> appsToUpgrade;
    if (toUpgrade.empty()) {
        auto apps = repo.listLocalApps();
        if (!apps) {
            return LINGLONG_ERR(apps);
        }
        appsToUpgrade = std::move(*apps);
    } else {
        std::unordered_set<package::Reference> seen;
        for (const auto &request : toUpgrade) {
            // Recheck the current app at execution time. A queued request may be stale.
            auto current = pm.findCurrentAppRef(request.id, request.arch);
            if (!current) {
                return LINGLONG_ERR(current);
            }
            if (!*current) {
                return LINGLONG_ERR("application is not installed: " + request.id,
                                    utils::error::ErrorCode::AppUpgradeLocalNotFound);
            }

            const auto &ref = **current;
            if ((request.channel && *request.channel != ref.channel)
                || (request.version && *request.version != ref.version.toString())) {
                return LINGLONG_ERR(ref.toString(),
                                    utils::error::ErrorCode::AppUpgradeTargetMismatch);
            }
            if (!seen.insert(ref).second) {
                continue;
            }

            auto view = repo.getDefaultView(ref);
            if (view.empty()) {
                return LINGLONG_ERR("missing application main module: " + ref.toString(),
                                    utils::error::ErrorCode::AppUpgradeLocalNotFound);
            }
            appsToUpgrade.push_back(std::move(view.front().info));
        }
    }

    if (appsToUpgrade.empty()) {
        return LINGLONG_ERR("No apps to upgrade", utils::error::ErrorCode::AppUpgradeLocalNotFound);
    }

    return appsToUpgrade;
}

utils::error::Result<void> PackageUpdateAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("package update action");

    task.updateState(api::types::v1::State::Processing,
                     downloadOnly ? "Preparing downloads" : "Updating applications");

    auto selected = selectApps();
    if (!selected) {
        return LINGLONG_ERR(selected);
    }

    auto result = update(task, *selected);
    if (!result) {
        return LINGLONG_ERR(result);
    }

    std::string partialFailure;
    if (!result->failedApps.empty()) {
        partialFailure = fmt::format("{} ({}/{}): {}",
                                     downloadOnly ? "Failed to prepare update downloads"
                                                  : "Failed to update applications",
                                     result->failedApps.size(),
                                     selected->size(),
                                     fmt::join(result->failedApps, ", "));
    }

    if (downloadOnly) {
        pm.enqueueDownloadJob(task,
                              std::move(result->requests),
                              depsOnly ? "Downloading application dependency updates"
                                       : "Downloading application updates",
                              std::move(partialFailure));
        return LINGLONG_OK;
    }

    auto postUpdateRet = postUpdate(task);
    if (!postUpdateRet) {
        return LINGLONG_ERR(postUpdateRet.error());
    }

    if (!partialFailure.empty()) {
        return LINGLONG_ERR(partialFailure, utils::error::ErrorCode::AppUpgradePartialFailed);
    }

    task.updateProgress(100);
    task.updateStateMessage("Update applications success");

    return LINGLONG_OK;
}

utils::error::Result<PackageUpdateAction::UpdateResult> PackageUpdateAction::update(
  PackageTask &task, const std::vector<api::types::v1::PackageInfoV2> &apps)
{
    LINGLONG_TRACE("package update");

    UpdateResult result;
    for (const auto &app : apps) {
        if (task.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
        }

        auto res = updateApp(task, app);
        if (!res) {
            const auto message = fmt::format("failed to {} {}: {}",
                                             downloadOnly ? "prepare update for" : "update app",
                                             app.id,
                                             res.error().message());
            LogW("{}", message);
            task.sendMessage(message);
            result.failedApps.push_back(app.id);
            continue;
        }

        // The download session deduplicates the complete batch across applications.
        for (auto &request : *res) {
            result.requests.push_back(std::move(request));
        }
    }

    if (result.failedApps.size() == apps.size()) {
        return LINGLONG_ERR(downloadOnly ? "all apps failed to prepare"
                                         : "all apps failed to upgrade",
                            utils::error::ErrorCode::AppUpgradeFailed);
    }

    return result;
}

utils::error::Result<void> PackageUpdateAction::postUpdate([[maybe_unused]] Task &task)
{
    LINGLONG_TRACE("package update postUpdate");

    if (repositoryChanged) {
        pruneUnusedDependencies();
    }

    return LINGLONG_OK;
}

utils::error::Result<std::vector<DownloadQueue::Request>>
PackageUpdateAction::updateApp(PackageTask &task, const api::types::v1::PackageInfoV2 &app)
{
    LINGLONG_TRACE(fmt::format("update app: {} depsOnly: {}", app.id, depsOnly));

    const auto message = fmt::format("Checking for updates {}", app.id);
    setTaskMessage(message);
    task.resetProgress(message);

    auto localRef = package::Reference::fromPackageInfo(app);
    if (!localRef) {
        return LINGLONG_ERR(localRef);
    }

    std::optional<RefToInstall> appToInstall;
    if (!depsOnly) {
        auto fuzzyRef =
          package::FuzzyReference::create(app.channel, app.id, std::nullopt, localRef->arch);
        if (!fuzzyRef) {
            return LINGLONG_ERR(fuzzyRef);
        }

        std::optional<package::Reference> local{ *localRef };
        auto res = gatherRefToUpdate(*fuzzyRef, local);
        if (!res) {
            return LINGLONG_ERR(res);
        }
        appToInstall = std::move(*res);
    }

    std::optional<api::types::v1::PackageInfoV2> newAppInfo;
    if (appToInstall) {
        auto info = getInstallPackageInfo(*appToInstall);
        if (!info) {
            return LINGLONG_ERR(info);
        }
        newAppInfo = std::move(info).value();
    }

    RefsToInstall refsToInstall;
    auto res =
      gatherAppDepsToUpgrade(refsToInstall, newAppInfo ? newAppInfo.value() : app, localRef->arch);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    std::optional<package::Reference> targetRef;
    if (appToInstall) {
        targetRef = appToInstall->ref;
        refsToInstall.push_back(std::move(*appToInstall));
    }

    auto requests = downloadRequests(refsToInstall);
    if (!requests) {
        return LINGLONG_ERR(requests);
    }

    if (downloadOnly) {
        return std::move(*requests);
    }

    DataMonitor monitor(task, [this] {
        return getTaskMessage();
    });
    auto downloads = pm.createDownloadSession(task, std::move(*requests));

    if (!refsToInstall.empty()) {
        snapshotDependenciesOnce();
    }
    for (const auto &group : refsToInstall) {
        const auto message = fmt::format("Updating {}", group.ref.toString());
        setTaskMessage(message);
        task.updateStateMessage(message);

        auto installed = installGroup(task, group, downloads);
        if (!installed) {
            return LINGLONG_ERR(installed);
        }
        repositoryChanged = true;

        runPostInstallHooks(group.ref, group.modules);
    }

    monitor.stop();

    if (targetRef) {
        auto cleaned = pm.cleanupOtherAppVersions(*targetRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}", targetRef->toString(), cleaned.error());
        }
    }

    return std::vector<DownloadQueue::Request>{};
}

utils::error::Result<std::optional<Action::RefToInstall>>
PackageUpdateAction::gatherRefToUpdate(const package::FuzzyReference &fuzzyRef,
                                       std::optional<package::Reference> &local,
                                       bool installIfMissing)
{
    LINGLONG_TRACE("gather reference to update");

    auto res = pm.needToUpgrade(fuzzyRef, local, installIfMissing);
    if (!res) {
        return LINGLONG_ERR(res);
    }
    if (!res->has_value()) {
        return std::nullopt;
    }

    const auto &plan = res->value();
    auto group = gatherRefToInstall(plan.reference, plan.modules, plan.sources, true);
    if (!group) {
        return LINGLONG_ERR(group);
    }

    return std::optional<RefToInstall>{ std::move(*group) };
}

utils::error::Result<void>
PackageUpdateAction::gatherExtensionsToUpdate(RefsToInstall &refsToInstall,
                                              const api::types::v1::PackageInfoV2 &info,
                                              const package::Architecture &arch)
{
    LINGLONG_TRACE("gather extensions to upgrade info");

    if (!info.extensions) {
        return LINGLONG_OK;
    }

    for (const auto &extension : *info.extensions) {
        std::string name = extension.name;
        auto ext = extension::ExtensionFactory::makeExtension(name);
        if (!ext->shouldEnable(name)) {
            continue;
        }
        auto ref =
          package::FuzzyReference::create(extension.channel, name, extension.version, arch);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto res = gatherDepsToUpdate(refsToInstall, std::move(*ref), true);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherDepsToUpdate(RefsToInstall &refsToInstall,
                                                                   package::FuzzyReference fuzzyRef,
                                                                   bool isExtension)
{
    LINGLONG_TRACE("gather to upgrade info from deps");

    std::optional<package::Reference> local;
    auto toUpdate = gatherRefToUpdate(fuzzyRef, local, !isExtension);
    if (!toUpdate) {
        return LINGLONG_ERR(toUpdate);
    }

    api::types::v1::PackageInfoV2 info;
    package::Architecture dependencyArch;
    if (!isExtension) {
        if (toUpdate->has_value()) {
            auto parsed = getInstallPackageInfo(**toUpdate);
            if (!parsed) {
                return LINGLONG_ERR(parsed);
            }
            info = std::move(*parsed);
            dependencyArch = (*toUpdate)->ref.arch;
        } else if (local) {
            const auto view = repo.getDefaultView(*local);
            if (view.empty()) {
                return LINGLONG_ERR("no primary module in the default view: " + local->toString());
            }

            info = view.front().info;
            dependencyArch = local->arch;
        }
    }

    if (toUpdate->has_value()) {
        auto &group = **toUpdate;
        if (std::none_of(refsToInstall.begin(), refsToInstall.end(), [&](const auto &existing) {
                return existing.ref == group.ref;
            })) {
            refsToInstall.push_back(std::move(group));
        }
    }

    if (!isExtension && info.extensions) {
        return gatherExtensionsToUpdate(refsToInstall, info, dependencyArch);
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
PackageUpdateAction::gatherAppDepsToUpgrade(RefsToInstall &refsToInstall,
                                            const api::types::v1::PackageInfoV2 &info,
                                            const package::Architecture &arch)
{
    LINGLONG_TRACE("gather app deps to upgrade info");

    for (const auto *dependency : { &info.base, info.runtime ? &*info.runtime : nullptr }) {
        if (!dependency) {
            continue;
        }
        auto ref = package::FuzzyReference::parse(*dependency);
        if (!ref) {
            return LINGLONG_ERR(ref);
        }
        auto res = gatherDepsToUpdate(refsToInstall, ref->withFallbackArch(arch));
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }
    return gatherExtensionsToUpdate(refsToInstall, info, arch);
}

} // namespace linglong::service
