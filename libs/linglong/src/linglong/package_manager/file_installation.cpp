// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "file_installation.h"

#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_task.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/log/log.h"

#include <algorithm>

#include <fcntl.h>

namespace linglong::service {

FileInstallationAction::FileInstallationAction(int source,
                                               std::string format,
                                               PackageManager &pm,
                                               repo::OSTreeRepo &repo,
                                               api::types::v1::CommonOptions options)
    : Action(pm, repo, options)
    , fd(::fcntl(source, F_DUPFD_CLOEXEC, 0))
    , format(std::move(format))
{
}

utils::error::Result<void> FileInstallationAction::prepare()
{
    LINGLONG_TRACE("prepare file installation");
    if (!fd) {
        return LINGLONG_ERR("failed to duplicate package file descriptor");
    }
    setTaskName("installing " + format);
    return LINGLONG_OK;
}

utils::error::Result<void> FileInstallationAction::doAction(PackageTask &task)
{
    LINGLONG_TRACE("install " + format);
    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }
    task.updateState(api::types::v1::State::Processing, "preparing " + format);
    auto cleanup = utils::finally::finally([this] {
        auto ret = pm.cleanStaging();
        if (!ret) {
            LogW("failed to clean staging directory: {}", ret.error());
        }
    });
    auto staged = pm.copyToStaging(fd.get());
    fd.reset();
    if (!staged) {
        return LINGLONG_ERR(staged);
    }
    auto hooks = pm.executeInstallHooks(*staged);
    if (!hooks) {
        return LINGLONG_ERR(hooks);
    }

    task.updateState(api::types::v1::State::Processing, getTaskName());
    task.updateProgress(5);
    auto installed = installFile(task, *staged);
    if (!installed) {
        return installed;
    }
    return postInstall(task);
}

utils::error::Result<void> FileInstallationAction::prepareInstall(
  PackageTask &task, const std::vector<api::types::v1::PackageInfoV2> &layers)
{
    LINGLONG_TRACE("prepare local package installation policy");

    if (layers.empty()) {
        return LINGLONG_ERR("no modules in package");
    }
    auto ref = package::Reference::fromPackageInfo(layers.front());
    if (!ref) {
        return LINGLONG_ERR(ref);
    }

    if (ref->arch != package::Architecture::currentCPUArchitecture()) {
        return LINGLONG_ERR(format + " arch: " + ref->arch.toString()
                            + " not match host architecture");
    }

    targetRef = std::move(*ref);
    targetModules.clear();
    for (const auto &layer : layers) {
        targetModules.push_back(layer.packageInfoV2Module);
    }
    dependencies.clear();
    isApp = layers.front().kind == "app";

    auto main = std::find_if(layers.begin(), layers.end(), [](const auto &layer) {
        return repo::isPrimaryModule(layer.packageInfoV2Module);
    });
    const bool extraModulesOnly = main == layers.end();
    auto primary =
      extraModulesOnly ? repo.checkExtraModuleInstall(*targetRef) : repo.getLayerItem(*targetRef);
    bool overwrite = false;
    if (!extraModulesOnly) {
        if (primary && repo::isAvailable(*primary)) {
            if (!options.force) {
                return LINGLONG_ERR("package already installed; use --force to overwrite",
                                    utils::error::ErrorCode::AppInstallAlreadyInstalled);
            }
            overwrite = true;
        }
    } else {
        if (!primary) {
            return LINGLONG_ERR(primary);
        }

        for (const auto &layer : layers) {
            if (layer.kind != primary->info.kind) {
                return LINGLONG_ERR(fmt::format("module {} has kind {}, but the installed "
                                                "main module has kind {}",
                                                layer.packageInfoV2Module,
                                                layer.kind,
                                                primary->info.kind));
            }
        }
    }

    if (isApp) {
        auto current = pm.findCurrentAppRef(targetRef->id, targetRef->arch.toString());
        if (!current) {
            return LINGLONG_ERR(current);
        }

        auto policy = extraModulesOnly ? checkAppExtraModuleInstallPolicy(*targetRef, *current)
                                       : checkAppInstallPolicy(task, *targetRef, *current, true);
        if (!policy) {
            return LINGLONG_ERR(policy);
        }
    }

    if (extraModulesOnly) {
        for (const auto &layer : layers) {
            const auto &module = layer.packageInfoV2Module;
            auto existing = repo.getLayerItem(*targetRef, module);
            if (existing && repo::isAvailable(*existing)
                && existing->info.packageInfoV2Module == module) {
                if (!options.force) {
                    return LINGLONG_ERR(
                      fmt::format("module {} already installed; use --force to overwrite", module),
                      utils::error::ErrorCode::AppInstallModuleAlreadyExists);
                }
                overwrite = true;
                break;
            }
        }
    }

    if (overwrite) {
        auto confirmed = confirmInstallChange(task,
                                              api::types::v1::InteractionMessageType::Overwrite,
                                              *targetRef,
                                              *targetRef);
        if (!confirmed) {
            return LINGLONG_ERR(confirmed);
        }
    }

    if (isApp) {
        // Extra modules use the dependencies of the installed primary.
        const auto &info = extraModulesOnly ? primary->info : *main;
        auto gathered = gatherAppDependencies(dependencies, info, targetRef->arch);
        if (!gathered) {
            return LINGLONG_ERR(gathered);
        }
    }

    task.updateProgress(10);
    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> FileInstallationAction::installDependencies(PackageTask &task)
{
    LINGLONG_TRACE("install package dependencies");
    task.updateProgress(15);
    for (const auto &group : dependencies) {
        if (task.isTaskDone()) {
            return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
        }
        auto installed = pm.installRef(task, group.ref, group.modules, group.sources());
        if (!installed) {
            return LINGLONG_ERR(installed);
        }
        runPostInstallHooks(group.ref, group.modules);
    }
    task.updateProgress(25);
    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> FileInstallationAction::importAndPublish(
  PackageTask &task, const std::vector<repo::OSTreeRepo::LayerImport> &sources)
{
    LINGLONG_TRACE("import and publish local package");
    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }

    repo::LayerView view;
    auto imported = pm.importLayers(*targetRef, sources, &view);
    if (!imported) {
        return LINGLONG_ERR(imported);
    }
    task.updateProgress(80);
    if (task.isTaskDone()) {
        return LINGLONG_ERR("task was cancelled", utils::error::ErrorCode::Canceled);
    }
    auto published = pm.publishRef(*targetRef, view);
    if (!published) {
        return LINGLONG_ERR(published);
    }
    runPostInstallHooks(*targetRef, targetModules);
    return LINGLONG_OK;
}

utils::error::Result<void> FileInstallationAction::postInstall(PackageTask &task)
{
    LINGLONG_TRACE("finish local package installation");

    const auto &newRef = *targetRef;

    if (isApp) {
        auto cleaned = pm.cleanupOtherAppVersions(newRef);
        if (!cleaned) {
            LogW("failed to find old versions of {}: {}", newRef.toString(), cleaned.error());
        }

        if (cleaned && *cleaned) {
            auto pruneRet = options.noAutoPrune.value_or(false) ? repo.prune() : pm.pruneUnused();
            if (!pruneRet) {
                LogE("failed to prune after installing {}: {}",
                     newRef.toString(),
                     pruneRet.error());
            }
        }
    }

    task.updateState(linglong::api::types::v1::State::Succeed,
                     "install " + format + " successfully");

    return LINGLONG_OK;
}

} // namespace linglong::service
