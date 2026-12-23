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
#include "linglong/runtime/dbus_policy.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

namespace linglong::service {

namespace {

bool containsRef(const PackageUpdateAction::RefsToInstall &refs,
                 const package::Reference &ref) noexcept
{
    return std::any_of(refs.begin(), refs.end(), [&ref](const auto &item) {
        return item.first.reference == ref;
    });
}

} // namespace

std::shared_ptr<PackageUpdateAction>
PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package> toUpgrade,
                            bool depsOnly,
                            bool noAutoPrune,
                            PackageManager &pm,
                            repo::OSTreeRepo &repo)
{
    auto p = new PackageUpdateAction(std::move(toUpgrade), depsOnly, noAutoPrune, pm, repo);
    return std::shared_ptr<PackageUpdateAction>(p);
}

PackageUpdateAction::PackageUpdateAction(
  std::vector<api::types::v1::PackageManager1Package> toUpgrade,
  bool depsOnly,
  bool noAutoPrune,
  PackageManager &pm,
  repo::OSTreeRepo &repo)
    : Action(pm, repo, api::types::v1::CommonOptions{})
    , toUpgrade(std::move(toUpgrade))
    , depsOnly(depsOnly)
    , noAutoPrune(noAutoPrune)
    , taskTotalSize(0)
    , taskNeededSize(0)
    , taskFetchedSize(0)
{
}

utils::error::Result<void> PackageUpdateAction::prepare()
{
    LINGLONG_TRACE("package update prepare");

    if (prepared) {
        return LINGLONG_OK;
    }

    // check if the app is already installed
    auto apps = repo.listLocalApps();
    if (!apps) {
        return LINGLONG_ERR(apps.error());
    }

    if (!toUpgrade.empty()) {
        for (const auto &ref : toUpgrade) {
            auto it = std::find_if(apps->begin(), apps->end(), [&ref](const auto &app) {
                return app.id == ref.id && app.channel == ref.channel;
            });
            if (it != apps->end()) {
                appsToUpgrade.emplace_back(*it);
            }
        }
    } else {
        appsToUpgrade = std::move(apps).value();
    }

    if (appsToUpgrade.empty()) {
        return LINGLONG_ERR("No apps to upgrade", utils::error::ErrorCode::AppUpgradeLocalNotFound);
    }

    prepared = true;
    setTaskName(fmt::format("update apps"));
    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("package update action");

    task.updateState(linglong::api::types::v1::State::Processing, "Updating applications");

    if (!prepared) {
        return LINGLONG_ERR("action not prepared");
    }

    auto res = update(task);
    if (!res) {
        return LINGLONG_ERR(res.error());
    }

    auto postUpdateRet = postUpdate(task);
    if (!postUpdateRet) {
        return LINGLONG_ERR(postUpdateRet.error());
    }

    task.updateState(linglong::api::types::v1::State::Succeed, "Update applications success");

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::update(PackageTask &task)
{
    LINGLONG_TRACE("package update");

    DataMonitor monitor(5, 1, [this, &task](DataMonitor &m) {
        task.updateStateMessage(
          fmt::format("{} {:>9}", getTaskMessage(), fmt::format("[{}]", m.getHumanSpeed())));
    });

    const auto dataConnection =
      QObject::connect(&task,
                       &service::PackageTask::DataArrived,
                       [this, &task, &monitor](uint arrived) {
                           monitor.dataArrived(arrived);
                           monitor.start();
                           monitor.pause(false);

                           if (taskTotalSize > 0 && taskNeededSize > 0) {
                               taskFetchedSize += arrived;
                               task.updateProgress(taskFetchedSize * 100.0 / taskNeededSize);
                           }
                       });

    auto disconnectData = utils::finally::finally([dataConnection] {
        QObject::disconnect(dataConnection);
    });

    bool allFailed = true;
    std::optional<std::string> lastError;
    for (const auto &app : appsToUpgrade) {
        if (task.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled");
        }

        auto res = updateApp(task, app, depsOnly);
        if (!res) {
            LogW("failed to update app {}: {}", app.id, res.error());
            lastError = res.error().message();
            task.sendMessage(
              fmt::format("failed to update app {}: {}", app.id, res.error().message()));
            continue;
        }
        monitor.pause(true);
        allFailed = false;
    }

    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled");
    }

    if (allFailed) {
        if (lastError && !lastError->empty()) {
            return LINGLONG_ERR("all apps failed to upgrade: " + *lastError,
                                utils::error::ErrorCode::AppUpgradeFailed);
        }
        return LINGLONG_ERR("all apps failed to upgrade",
                            utils::error::ErrorCode::AppUpgradeFailed);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::postUpdate([[maybe_unused]] Task &task)
{
    LINGLONG_TRACE("package update postUpdate");

    if (repositoryChanged) {
        auto pruneRet = noAutoPrune ? repo.prune() : pm.pruneUnused();
        if (!pruneRet) {
            LogE("failed to prune after update: {}", pruneRet.error());
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::updateApp(PackageTask &task,
                                                          const api::types::v1::PackageInfoV2 &app,
                                                          bool depsOnly)
{
    LINGLONG_TRACE(fmt::format("update app: {} depsOnly: {}", app.id, depsOnly));

    // reset task status
    taskTotalSize = 0;
    taskNeededSize = 0;
    taskFetchedSize = 0;

    const auto message = fmt::format("Checking for updates {}", app.id);
    setTaskMessage(message);
    task.resetProgress(message);

    auto localRef = package::Reference::fromPackageInfo(app);
    if (!localRef) {
        return LINGLONG_ERR(localRef);
    }

    RefsToInstall refsToInstall;

    if (!depsOnly) {
        auto fuzzyRef =
          package::FuzzyReference::create(app.channel, app.id, std::nullopt, std::nullopt);
        if (!fuzzyRef) {
            return LINGLONG_ERR(fuzzyRef);
        }

        std::optional<package::Reference> local{ *localRef };
        auto res = gatherRefsToUpdate(refsToInstall, *fuzzyRef, local);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    std::optional<api::types::v1::PackageInfoV2> newAppInfo;
    if (!refsToInstall.empty()) {
        auto info = refsToInstall.front().second.front().second.getPackageInfo();
        if (!info) {
            return LINGLONG_ERR(info);
        }
        newAppInfo = std::move(info).value();
    }

    auto res = gatherAppDepsToUpgrade(refsToInstall, newAppInfo ? newAppInfo.value() : app);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    std::optional<api::types::v1::ApplicationDBusPermissions> addedPermissions;
    for (const auto &[refRepo, refModules] : refsToInstall) {
        if (refModules.empty()) {
            continue;
        }

        std::optional<package::Reference> installedRef;
        for (const auto &[module, meta] : refModules) {
            auto moduleInfo = meta.getPackageInfo();
            if (!moduleInfo) {
                return LINGLONG_ERR(moduleInfo);
            }

            std::optional<api::types::v1::ApplicationDBusPermissions> newPermissions;
            if (moduleInfo->permissions && moduleInfo->permissions->dbus) {
                newPermissions = moduleInfo->permissions->dbus;
            }
            auto validation = runtime::validateApplicationDBusPermissions(newPermissions);
            if (!validation) {
                return LINGLONG_ERR(validation);
            }
            if ((moduleInfo->kind != "app" && moduleInfo->kind != "extension")
                || !runtime::hasAnyDBusPermission(newPermissions)) {
                continue;
            }

            if (!installedRef) {
                if (refRepo.reference.id == localRef->id
                    && refRepo.reference.channel == localRef->channel) {
                    installedRef = *localRef;
                } else {
                    auto fuzzy = package::FuzzyReference::create(refRepo.reference.channel,
                                                                 refRepo.reference.id,
                                                                 std::nullopt,
                                                                 std::nullopt);
                    if (!fuzzy) {
                        return LINGLONG_ERR(fuzzy);
                    }
                    auto local = repo.clearReferenceLocal(*fuzzy, true);
                    if (local) {
                        installedRef = *local;
                    }
                }
            }

            std::optional<api::types::v1::ApplicationDBusPermissions> oldPermissions;
            if (installedRef) {
                auto oldItem = repo.getLayerItem(*installedRef, module);
                if (oldItem && oldItem->info.permissions && oldItem->info.permissions->dbus) {
                    oldPermissions = oldItem->info.permissions->dbus;
                }
            }

            auto added = runtime::computeAddedDBusPermissions(oldPermissions, newPermissions);
            if (added) {
                if (!addedPermissions) {
                    addedPermissions = api::types::v1::ApplicationDBusPermissions{};
                }
                runtime::mergeDBusPermissions(*addedPermissions, *added);
            }
        }
    }

    if (addedPermissions && runtime::hasAnyDBusPermission(addedPermissions)
        && !options.skipInteraction) {
        auto remoteRef = package::Reference::fromPackageInfo(newAppInfo ? *newAppInfo : app);
        if (!remoteRef) {
            return LINGLONG_ERR(remoteRef);
        }
        auto additionalMessage = api::types::v1::PackageManager1RequestInteractionAdditionalMessage{
            .localRef = localRef->toString(),
            .permissions =
              api::types::v1::ApplicationPermissionsRequest{
                .appID = remoteRef->id,
                .dbus = std::move(addedPermissions),
              },
            .remoteRef = remoteRef->toString(),
        };
        if (!task.requestInteraction(api::types::v1::InteractionMessageType::Install,
                                     additionalMessage)) {
            LogI("user rejected D-Bus permissions for {}", remoteRef->toString());
            task.Cancel();
            return LINGLONG_ERR("action canceled");
        }
    }

    for (const auto &[refRepo, modules] : refsToInstall) {
        for (const auto &[module, meta] : modules) {
            auto stat = repo.getRefStatistics(meta);
            if (!stat) {
                LogW("failed to get stat {}", stat.error());
                continue;
            }

            taskTotalSize += stat->archived;
            taskNeededSize += stat->needed_archived;
        }
    }

    LogD("update total size {}, need download size {}", taskTotalSize, taskNeededSize);

    utils::Transaction transaction;
    if (newAppInfo) {
        // uninstall target ref if failed
        transaction.addRollBack([this, &ref = refsToInstall.front().first.reference]() noexcept {
            auto res = pm.tryUninstallRef(ref);
            if (!res) {
                LogW("failed to roll back updated {}: {}", ref.toString(), res.error());
            }
        });
    }
    for (const auto &[refRepo, modules] : refsToInstall) {
        for (const auto &[module, meta] : modules) {
            const auto message =
              fmt::format("Updating {}/{}", refRepo.reference.toString(), module);
            setTaskMessage(message);
            task.updateStateMessage(message);
            auto res = pm.installRefModule(task, refRepo, module);
            if (!res) {
                return LINGLONG_ERR(res);
            }
            repositoryChanged = true;
        }
    }

    if (!refsToInstall.empty()) {
        auto merged = repo.mergeModules();
        if (!merged) {
            LogE("failed to merge modules: {}", merged.error());
        }

        if (!depsOnly && newAppInfo) {
            auto res = postUpdateApp(task, *localRef, refsToInstall.front().first);
            if (!res) {
                return LINGLONG_ERR(res);
            }
        }

        for (const auto &item : refsToInstall) {
            const auto &refRepo = item.first;
            auto hooks = pm.executePostInstallHooks(refRepo.reference);
            if (!hooks) {
                LogW("failed to execute post-install hooks for {}: {}",
                     refRepo.reference.toString(),
                     hooks.error());
            }
        }
    }

    transaction.commit();

    return LINGLONG_OK;
}

utils::error::Result<void>
PackageUpdateAction::postUpdateApp([[maybe_unused]] Task &task,
                                   const package::Reference &localRef,
                                   const package::ReferenceWithRepo &remoteRef)
{
    LINGLONG_TRACE("post update app");

    auto res = pm.switchAppVersion(localRef, remoteRef.reference, true);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return LINGLONG_OK;
}

utils::error::Result<void>
PackageUpdateAction::gatherRefsToUpdate(RefsToInstall &refsToInstall,
                                        const package::FuzzyReference &fuzzyRef,
                                        std::optional<package::Reference> &local,
                                        bool installIfMissing)
{
    LINGLONG_TRACE("gather refs to update");

    LogD("needToUpgrade {}", fuzzyRef.toString());

    auto res = pm.needToUpgrade(fuzzyRef, local, installIfMissing);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (res->has_value()) {
        const auto &[remoteRef, modules] = res->value();
        if (containsRef(refsToInstall, remoteRef.reference)) {
            return LINGLONG_OK;
        }

        std::vector<std::pair<std::string, repo::RefMetaData>> modulePairs;
        // fetch package info only once for the same ref
        bool fetchPackageInfo = true;
        for (const auto &module : modules) {
            auto meta = repo.fetchRefMetaData(remoteRef, module, fetchPackageInfo);
            if (!meta) {
                return LINGLONG_ERR(meta);
            }
            modulePairs.emplace_back(module, std::move(meta).value());
            fetchPackageInfo = false;
        }
        refsToInstall.emplace_back(remoteRef, std::move(modulePairs));
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherExtensionsToUpdate(
  RefsToInstall &refsToInstall, const api::types::v1::PackageInfoV2 &info)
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
        auto res = gatherDepsToUpdate(refsToInstall,
                                      fmt::format("{}/{}", name, extension.version),
                                      info.channel,
                                      true);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherDepsToUpdate(RefsToInstall &refsToInstall,
                                                                   const std::string &refStr,
                                                                   const std::string &channel,
                                                                   bool isExtension)
{
    LINGLONG_TRACE("gather to upgrade info from deps");

    auto fuzzyRef = package::FuzzyReference::parse(refStr);
    if (!fuzzyRef) {
        return LINGLONG_ERR(fuzzyRef);
    }

    if (!channel.empty() && !fuzzyRef->channel) {
        fuzzyRef->channel = channel;
    }

    std::optional<package::Reference> local;
    RefsToInstall tmp;
    auto res = gatherRefsToUpdate(tmp, *fuzzyRef, local, !isExtension);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (!isExtension) {
        api::types::v1::PackageInfoV2 info;
        if (!tmp.empty()) {
            auto res = tmp.front().second.front().second.getPackageInfo();
            if (!res) {
                return LINGLONG_ERR(res);
            }
            info = std::move(res).value();
        } else {
            if (local) {
                auto layer = repo.getLayerItem(*local);
                if (!layer) {
                    return LINGLONG_ERR(layer);
                }

                info = layer->info;
            }
        }

        auto res = gatherExtensionsToUpdate(tmp, info);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    for (auto &item : tmp) {
        if (!containsRef(refsToInstall, item.first.reference)) {
            refsToInstall.emplace_back(std::move(item));
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<void> PackageUpdateAction::gatherAppDepsToUpgrade(
  RefsToInstall &refsToInstall, const api::types::v1::PackageInfoV2 &info)
{
    LINGLONG_TRACE("gather app deps to upgrade info");

    auto res = gatherDepsToUpdate(refsToInstall, info.base, info.channel);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    if (info.runtime) {
        res = gatherDepsToUpdate(refsToInstall, *info.runtime, info.channel);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    res = gatherExtensionsToUpdate(refsToInstall, info);
    if (!res) {
        return LINGLONG_ERR(res);
    }

    return LINGLONG_OK;
}

} // namespace linglong::service
