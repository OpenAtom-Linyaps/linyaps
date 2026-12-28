// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "ref_installation.h"

#include "linglong/package_manager/data_monitor.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace linglong::service {

std::shared_ptr<RefInstallationAction>
RefInstallationAction::create(package::FuzzyReference fuzzyRef,
                              std::vector<std::string> modules,
                              PackageManager &pm,
                              repo::OSTreeRepo &repo,
                              api::types::v1::CommonOptions opts,
                              std::optional<std::string> repoAlias,
                              std::vector<std::string> optionalModules)
{
    auto p = new RefInstallationAction(fuzzyRef,
                                       std::move(modules),
                                       std::move(optionalModules),
                                       pm,
                                       repo,
                                       std::move(opts),
                                       std::move(repoAlias));
    return std::shared_ptr<RefInstallationAction>(p);
}

void RefInstallationAction::checkModules(const std::vector<std::string> &modules,
                                         bool &hasBinary,
                                         bool &extraModule)
{
    for (const auto &module : modules) {
        if (module == "binary" || module == "runtime") {
            hasBinary = true;
        } else {
            extraModule = true;
        }
    }
}

bool RefInstallationAction::extraModuleOnly(const std::vector<std::string> &modules)
{
    bool hasBinary = false;
    bool extraModule = false;
    checkModules(modules, hasBinary, extraModule);

    return extraModule && !hasBinary;
}

RefInstallationAction::RefInstallationAction(package::FuzzyReference fuzzyRef,
                                             std::vector<std::string> modules,
                                             std::vector<std::string> optionalModules,
                                             PackageManager &pm,
                                             repo::OSTreeRepo &repo,
                                             api::types::v1::CommonOptions opts,
                                             std::optional<std::string> repoAlias)
    : Action(pm, repo, opts)
    , fuzzyRef(std::move(fuzzyRef))
    , modules(std::move(modules))
    , optionalModules(std::move(optionalModules))
    , repoAlias(std::move(repoAlias))
    , taskTotalSize(0)
    , taskNeededSize(0)
    , taskFetchedSize(0)
{
    setTaskName(fmt::format("Install {}", repo::describeRequirement(this->fuzzyRef)));
}

utils::error::Result<void> RefInstallationAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("ref installation do action");

    mainTask = &task;

    DataMonitor monitor(5, 1, [this, &task](DataMonitor &m) {
        task.updateStateMessage(
          fmt::format("{} {:>9}", getTaskMessage(), fmt::format("[{}]", m.getHumanSpeed())));
    });

    const auto dataConnection =
      QObject::connect(mainTask,
                       &service::PackageTask::DataArrived,
                       [this, &monitor](uint arrived) {
                           monitor.dataArrived(arrived);
                           monitor.start();

                           taskFetchedSize += arrived;
                           if (taskTotalSize > 0 && taskNeededSize > 0) {
                               mainTask->updateProgress(taskFetchedSize * 100.0 / taskNeededSize);
                           }
                       });

    auto disconnectData = utils::finally::finally([dataConnection] {
        QObject::disconnect(dataConnection);
    });

    auto plan = preInstall(task);
    if (!plan) {
        return LINGLONG_ERR(plan);
    }

    auto res = install(task, *plan);
    if (!res) {
        return res;
    }

    return postInstall(task, *plan);
}

utils::error::Result<RefInstallationAction::InstallPlan>
RefInstallationAction::preInstall(Task &task)
{
    LINGLONG_TRACE("ref installation preInstall");

    task.updateState(linglong::api::types::v1::State::Processing,
                     fmt::format("Installing {} - Preparing...", fuzzyRef.id));

    if (modules.empty()) {
        return LINGLONG_ERR("no modules requested");
    }

    std::optional<api::types::v1::Repo> usedRepo;
    if (repoAlias) {
        auto selected = repo.getRepoByAlias(*repoAlias);
        if (!selected) {
            return LINGLONG_ERR(selected);
        }
        usedRepo = std::move(*selected);
    }

    auto targetRef = repo.resolveLocal(fuzzyRef, repo::LocalResolvePolicy::Requirement);
    std::optional<repo::RemotePackages> candidates;
    bool isApp = false;
    if (installingExtraModulesOnly) {
        if (!targetRef) {
            return LINGLONG_ERR("no matched Ready main module found",
                                utils::error::ErrorCode::AppInstallModuleRequireAppFirst);
        }
        auto primary = repo.checkExtraModuleInstall(*targetRef);
        if (!primary) {
            return LINGLONG_ERR(primary);
        }
        isApp = primary->info.kind == "app";
    } else if (targetRef && targetRef->version.toString() == fuzzyRef.version) {
        auto primary = repo.getLayerItem(*targetRef);
        if (!primary) {
            return LINGLONG_ERR(primary);
        }
        isApp = primary->info.kind == "app";
    } else {
        auto remote = repo.matchRemoteByPriority(fuzzyRef, usedRepo);
        if (!remote) {
            return LINGLONG_ERR(remote);
        }
        candidates = std::move(*remote);
        auto target = candidates->getLatestPackage();
        if (!target) {
            return LINGLONG_ERR("package not found: " + target.error().message(),
                                utils::error::ErrorCode::AppInstallNotFoundFromRemote);
        }
        const auto &info = target->second.get();
        targetRef = package::Reference::fromPackageInfo(info);
        if (!targetRef) {
            return LINGLONG_ERR(targetRef);
        }
        isApp = info.kind == "app";
    }

    auto plan = createInstallPlan(std::move(*targetRef), isApp);
    if (!plan) {
        return LINGLONG_ERR(plan);
    }
    if (!plan->modulesAvailableLocally && !candidates) {
        auto remote = repo.matchRemoteReferenceByPriority(plan->targetRef, usedRepo);
        if (!remote) {
            return LINGLONG_ERR(remote);
        }
        candidates = std::move(*remote);
    }
    return completeInstallPlan(std::move(*plan), candidates);
}

utils::error::Result<RefInstallationAction::InstallPlan>
RefInstallationAction::createInstallPlan(package::Reference targetRef, bool isApp)
{
    LINGLONG_TRACE("create installation plan");

    InstallPlan plan{
        .targetRef = std::move(targetRef),
        .isApp = isApp,
    };

    std::optional<package::Reference> defaultRef;
    if (plan.isApp) {
        auto selected = pm.findCurrentAppRef(plan.targetRef.id, plan.targetRef.arch.toString());
        if (!selected) {
            return LINGLONG_ERR(selected);
        }
        defaultRef = std::move(*selected);

        auto policy = installingExtraModulesOnly
          ? checkAppExtraModuleInstallPolicy(plan.targetRef, defaultRef)
          : checkAppInstallPolicy(*mainTask, plan.targetRef, defaultRef);
        if (!policy) {
            return LINGLONG_ERR(policy);
        }
    }

    auto requestedModules = modules;
    for (const auto &module : optionalModules) {
        if (std::find(requestedModules.begin(), requestedModules.end(), module)
            == requestedModules.end()) {
            requestedModules.push_back(module);
        }
    }
    // A version or channel switch still has to replace the current app if the target is Ready.
    repo::LayerView installed;
    if (defaultRef && *defaultRef != plan.targetRef) {
        for (const auto &item : repo.getDefaultView(*defaultRef)) {
            const auto &module = item.info.packageInfoV2Module;
            if (std::find(requestedModules.begin(), requestedModules.end(), module)
                == requestedModules.end()) {
                requestedModules.push_back(module);
            }
        }
    } else {
        installed = repo.getDefaultView(plan.targetRef);
    }

    for (const auto &module : requestedModules) {
        auto local = repo.getLayerItem(plan.targetRef, module);
        plan.modulesAvailableLocally = plan.modulesAvailableLocally && local.has_value();
        const auto &selected = local ? local->info.packageInfoV2Module : module;
        if (local && std::any_of(installed.begin(), installed.end(), [&](const auto &item) {
                return item.commit == local->commit;
            })) {
            plan.installedModules.insert(selected);
        }
        if (std::find(plan.modules.begin(), plan.modules.end(), selected) == plan.modules.end()) {
            plan.modules.push_back(selected);
        }
    }

    return plan;
}

utils::error::Result<RefInstallationAction::InstallPlan> RefInstallationAction::completeInstallPlan(
  InstallPlan plan, const std::optional<repo::RemotePackages> &candidates)
{
    LINGLONG_TRACE("complete installation plan");

    repo::ModuleSources sources;
    auto selected = plan.modules;
    if (!plan.modulesAvailableLocally && candidates) {
        auto selectedModules =
          pm.selectInstallModules(plan.targetRef, plan.modules, *candidates, modules);
        if (!selectedModules) {
            return LINGLONG_ERR(selectedModules);
        }
        selected = std::move(*selectedModules);

        // Dropping unavailable inherited modules can leave a wholly local request.
        sources = candidates->getReferenceSources(plan.targetRef, selected);
    }

    // Only modules retained after remote selection can require installation.
    if (std::all_of(selected.begin(), selected.end(), [&](const auto &module) {
            return plan.installedModules.count(module) != 0;
        })) {
        return LINGLONG_ERR("requested modules already installed",
                            installingExtraModulesOnly
                              ? utils::error::ErrorCode::AppInstallModuleAlreadyExists
                              : utils::error::ErrorCode::AppInstallAlreadyInstalled);
    }

    auto target = gatherRefToInstall(plan.targetRef, selected, sources, plan.isApp);
    if (!target) {
        return LINGLONG_ERR(target);
    }

    if (plan.isApp && target->needsInstall()) {
        auto info = getInstallPackageInfo(*target);
        if (!info) {
            return LINGLONG_ERR(info);
        }

        auto res = gatherAppDependencies(plan.refs, *info, target->ref.arch);
        if (!res) {
            return LINGLONG_ERR(res);
        }
    }

    // Prepare dependencies before the target, including targets with only local work.
    plan.refs.push_back(std::move(*target));
    plan.modules.clear();
    plan.installedModules.clear();
    return plan;
}

utils::error::Result<void> RefInstallationAction::install(Task &task, const InstallPlan &plan)
{
    LINGLONG_TRACE("execute installation plan");

    if (plan.needsDownload()) {
        for (const auto &group : plan.refs) {
            for (const auto &item : group.modulesToDownload) {
                auto stat = repo.getRefStatistics(item.meta);
                if (!stat) {
                    LogW("failed to get stat {}", stat.error());
                    continue;
                }

                taskTotalSize += stat->archived;
                taskNeededSize += stat->needed_archived;
            }
        }
    }

    LogD("install total size {}, need download size {}", taskTotalSize, taskNeededSize);

    for (const auto &group : plan.refs) {
        const auto message = fmt::format("Installing {}", group.ref.toString());
        setTaskMessage(message);
        task.updateStateMessage(message);

        auto installed = pm.installRef(task, group.ref, group.modules, group.sources());
        if (!installed) {
            return LINGLONG_ERR(installed);
        }

        runPostInstallHooks(group.ref, group.modules);
    }

    return LINGLONG_OK;
}

utils::error::Result<void> RefInstallationAction::postInstall(Task &task, const InstallPlan &plan)
{
    LINGLONG_TRACE("ref installation postInstall");

    if (plan.isApp) {
        auto cleaned = pm.cleanupOtherAppVersions(plan.targetRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}",
                 plan.targetRef.toString(),
                 cleaned.error());
        }

        if (cleaned && *cleaned) {
            auto pruneRet =
              options.noAutoPrune.value_or(false) ? this->repo.prune() : pm.pruneUnused();
            if (!pruneRet) {
                LogE("failed to prune after installing {}: {}",
                     plan.targetRef.toString(),
                     pruneRet.error());
            }
        }
    }

    task.updateState(linglong::api::types::v1::State::Succeed,
                     fmt::format("Install {} success", plan.targetRef.toString()));

    return LINGLONG_OK;
}

} // namespace linglong::service
