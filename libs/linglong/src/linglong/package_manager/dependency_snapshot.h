// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package/reference.h"
#include "linglong/repo/repo_cache.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace linglong::service {

// Resolve dependencies against one newest-first layer query. Only references escape the query.
class DependencySnapshot
{
public:
    using DependencySet = std::unordered_set<package::Reference>;

    // Automatic cleanup starts with all dependencies in use, including extensions
    // selected by independently installed bases and runtimes.
    [[nodiscard]] static DependencySet dependenciesOf(const repo::LayerView &layers);

    // Explicit prune retains the applications selected by repo::selectDefaultApps.
    [[nodiscard]] static DependencySet
    dependenciesOf(const repo::LayerView &layers,
                   const std::unordered_map<package::Reference, std::size_t> &apps);

    // Automatic cleanup retains every available application and only considers candidates.
    [[nodiscard]] static DependencySet unusedDependencies(const repo::LayerView &layers,
                                                          const DependencySet &candidates);

private:
    using PackageInfo = api::types::v1::PackageInfoV2;

    explicit DependencySnapshot(const repo::LayerView &layers);
    DependencySet collectDependencies(const DependencySet &candidates) const;
    std::optional<package::Reference> resolve(const package::FuzzyReference &requirement) const;
    void collectApp(const PackageInfo &app,
                    const package::Architecture &arch,
                    DependencySet &dependencies) const;
    void collectExtensions(const PackageInfo &info,
                           const package::Architecture &arch,
                           DependencySet &dependencies) const;

    std::unordered_map<std::string, std::vector<const repo::LayerItem *>> versions;
    std::unordered_map<package::Reference, const PackageInfo *> primary;
};

} // namespace linglong::service
