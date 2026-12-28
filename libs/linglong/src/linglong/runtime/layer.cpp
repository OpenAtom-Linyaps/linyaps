// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/layer.h"

#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"

#include <algorithm>

namespace linglong::runtime {
ResolvedLayer::ResolvedLayer(package::Reference ref,
                             repo::LayerItem primary,
                             std::map<std::string, std::string> selectedModules,
                             std::vector<std::filesystem::path> directories)
    : reference(std::move(ref))
    , primaryItem(std::move(primary))
    , modules(std::move(selectedModules))
    , filesDirs(std::move(directories))
{
}

utils::error::Result<ResolvedLayer>
ResolvedLayer::create(package::Reference ref,
                      const repo::OSTreeRepo &repository,
                      const std::optional<std::vector<std::string>> &includeModules,
                      const std::optional<std::vector<std::string>> &excludeModules)
{
    auto view = repository.getDefaultView(ref);
    return fromView(std::move(ref), repository, std::move(view), includeModules, excludeModules);
}

utils::error::Result<ResolvedLayer>
ResolvedLayer::restore(package::Reference ref,
                       const repo::OSTreeRepo &repository,
                       const std::map<std::string, std::string> &modules)
{
    LINGLONG_TRACE("restore recorded module deployments");
    // One snapshot per reference. A running container may still use retired Ready layers.
    auto layers =
      repository.queryLayers(repo::LayerQuery::all().state(repo::LayerState::Ready).reference(ref));
    repo::LayerView view;
    for (const auto &[module, commit] : modules) {
        auto item = std::find_if(layers.begin(), layers.end(), [&](const auto &layer) {
            return layer.commit == commit && repo::moduleName(layer) == module;
        });
        if (item == layers.end()) {
            return LINGLONG_ERR("recorded module is missing or not Ready: " + ref.toString() + "/"
                                + module);
        }
        view.push_back(std::move(*item));
    }
    return fromView(std::move(ref), repository, std::move(view));
}

utils::error::Result<ResolvedLayer>
ResolvedLayer::fromView(package::Reference ref,
                        const repo::OSTreeRepo &repository,
                        repo::LayerView selected,
                        const std::optional<std::vector<std::string>> &includeModules,
                        const std::optional<std::vector<std::string>> &excludeModules)
{
    LINGLONG_TRACE("resolve module directories for " + ref.toString());
    const auto primary = repo::findPrimaryModule(selected.begin(), selected.end());
    if (primary == selected.end()) {
        return LINGLONG_ERR("no primary module in view: " + ref.toString());
    }
    auto contains = [](const auto &modules, const auto &name) {
        return std::find(modules.begin(), modules.end(), name) != modules.end();
    };
    auto excluded = [&](const auto &name) {
        return excludeModules && contains(*excludeModules, name);
    };
    auto skip = [&](const auto &item) {
        const auto &name = item.info.packageInfoV2Module;
        return (includeModules && !contains(*includeModules, name)) || excluded(name);
    };
    if (skip(*primary)) {
        return LINGLONG_ERR("selected modules must include the main module");
    }
    if (includeModules) {
        for (const auto &name : *includeModules) {
            if (!excluded(name)
                && std::none_of(selected.begin(), selected.end(), [&](const auto &item) {
                       return item.info.packageInfoV2Module == name;
                   })) {
                return LINGLONG_ERR("requested module is not installed: " + name);
            }
        }
    }

    selected.erase(std::remove_if(selected.begin(), selected.end(), skip), selected.end());
    repo::orderModules(selected);
    std::map<std::string, std::string> modules;
    std::vector<std::filesystem::path> paths;
    for (const auto &layer : selected) {
        const auto &name = layer.info.packageInfoV2Module;
        auto directory = repository.getLayerDir(layer);
        if (!directory) {
            return LINGLONG_ERR(directory);
        }
        modules.emplace(name, layer.commit);
        paths.push_back(directory->filesDirPath());
    }
    return ResolvedLayer(std::move(ref),
                         std::move(selected.front()),
                         std::move(modules),
                         std::move(paths));
}

} // namespace linglong::runtime
