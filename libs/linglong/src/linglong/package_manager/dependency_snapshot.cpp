// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "dependency_snapshot.h"

#include "linglong/extension/extension.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/log/log.h"

namespace linglong::service {

DependencySnapshot::DependencySnapshot(const repo::LayerView &layers)
{
    for (const auto &item : layers) {
        if (!repo::isAvailable(item) || !repo::isPrimaryModule(repo::moduleName(item))) {
            continue;
        }
        const auto &info = item.info;
        // Keep query order and invalid candidates for the repository's resolution rules.
        versions[info.id].push_back(&item);

        auto ref = package::Reference::fromPackageInfo(info);
        if (!ref) {
            LogW("invalid installed reference: {}", ref.error());
            continue;
        }
        auto [it, added] = primary.emplace(*ref, &info);
        if (!added && repo::moduleName(item) == "binary") {
            it->second = &info;
        }
    }
}

std::optional<package::Reference>
DependencySnapshot::resolve(const package::FuzzyReference &requirement) const
{
    const auto it = versions.find(requirement.id);
    if (it == versions.end()) {
        return std::nullopt;
    }
    auto ref =
      repo::resolveLocalFromLayers(it->second, requirement, repo::LocalResolvePolicy::Requirement);
    if (!ref) {
        LogW("failed to resolve dependency {}: {}", requirement.toString(), ref.error());
        return std::nullopt;
    }
    return std::move(*ref);
}

void DependencySnapshot::collectApp(const PackageInfo &app,
                                    const package::Architecture &arch,
                                    DependencySet &dependencies) const
{
    for (const auto *requirement : { &app.base, app.runtime ? &*app.runtime : nullptr }) {
        if (!requirement || requirement->empty()) {
            continue;
        }
        auto fuzzy = package::FuzzyReference::parse(*requirement);
        if (!fuzzy) {
            LogW("{}", fuzzy.error());
            continue;
        }
        auto ref = resolve(fuzzy->withFallbackArch(arch));
        if (!ref || !dependencies.insert(*ref).second) {
            continue;
        }
        auto owner = primary.find(*ref);
        if (owner != primary.end()) {
            collectExtensions(*owner->second, ref->arch, dependencies);
        }
    }
    collectExtensions(app, arch, dependencies);
}

void DependencySnapshot::collectExtensions(const PackageInfo &info,
                                           const package::Architecture &arch,
                                           DependencySet &dependencies) const
{
    if (!info.extensions) {
        return;
    }
    for (const auto &extension : *info.extensions) {
        auto name = extension.name;
        auto ext = extension::ExtensionFactory::makeExtension(name);
        if (!ext->shouldEnable(name)) {
            continue;
        }
        std::optional<std::string> version;
        if (!extension.version.empty()) {
            version = extension.version;
        }
        auto fuzzy = package::FuzzyReference::create(extension.channel, name, version, arch);
        if (!fuzzy) {
            LogW("{}", fuzzy.error());
            continue;
        }
        if (auto ref = resolve(*fuzzy)) {
            dependencies.insert(*ref);
        }
    }
}

DependencySnapshot::DependencySet
DependencySnapshot::collectDependencies(const DependencySet &candidates) const
{
    DependencySet dependencies;
    for (const auto &[ref, info] : primary) {
        if (info->kind == "app") {
            collectApp(*info, ref.arch, dependencies);
        }
    }

    // collectApp already included extensions of owners still in use. A base or runtime
    // that just lost its last user must not keep its own extensions alive.
    for (const auto &[ref, info] : primary) {
        if (info->kind != "base" && info->kind != "runtime") {
            continue;
        }
        if (!candidates.count(ref) && !dependencies.count(ref)) {
            collectExtensions(*info, ref.arch, dependencies);
        }
    }
    return dependencies;
}

DependencySnapshot::DependencySet DependencySnapshot::dependenciesOf(const repo::LayerView &layers)
{
    return DependencySnapshot(layers).collectDependencies({});
}

DependencySnapshot::DependencySet DependencySnapshot::dependenciesOf(
  const repo::LayerView &layers, const std::unordered_map<package::Reference, std::size_t> &apps)
{
    const DependencySnapshot snapshot(layers);
    DependencySet dependencies;
    for (const auto &[ref, index] : apps) {
        snapshot.collectApp(layers.at(index).info, ref.arch, dependencies);
    }
    return dependencies;
}

DependencySnapshot::DependencySet DependencySnapshot::unusedDependencies(
  const repo::LayerView &layers, const DependencySet &candidates)
{
    const DependencySnapshot snapshot(layers);
    const auto needed = snapshot.collectDependencies(candidates);

    DependencySet unused;
    for (const auto &ref : candidates) {
        const auto current = snapshot.primary.find(ref);
        if (current == snapshot.primary.end() || needed.count(ref)) {
            continue;
        }
        const auto &kind = current->second->kind;
        if (kind == "base" || kind == "runtime" || kind == "extension") {
            unused.insert(ref);
        }
    }
    return unused;
}

} // namespace linglong::service
