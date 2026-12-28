/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "remote_packages.h"

#include <algorithm>

namespace linglong::repo {

RemotePackages &RemotePackages::addPackages(Repo repo, std::vector<PackageInfoV2> packages)
{
    repoPackages.emplace_back(std::make_pair(std::move(repo), std::move(packages)));
    return *this;
}

const utils::error::Result<PackageWithRepo> RemotePackages::getLatestPackage() const
{
    LINGLONG_TRACE("get latest package");

    if (empty()) {
        return LINGLONG_ERR("packages is empty");
    }

    auto compare = [](const auto &a, const auto &b) -> bool {
        auto versionA = package::Version::parse(a.version);
        auto versionB = package::Version::parse(b.version);

        if (!versionB) {
            return false;
        } else if (!versionA) {
            return true;
        }

        return *versionA < *versionB;
    };

    std::optional<PackageWithRepo> latest;
    for (const auto &[repository, packages] : repoPackages) {
        for (const auto &package : packages) {
            const auto &module = package.packageInfoV2Module;
            if (module != "binary" && module != "runtime") {
                continue;
            }

            bool preferBinary = false;
            if (latest) {
                const auto &previous = latest->second.get();
                preferBinary = module == "binary" && previous.packageInfoV2Module == "runtime"
                  && package.id == previous.id && package.channel == previous.channel
                  && package.version == previous.version && package.arch == previous.arch;
            }
            if (!latest || compare(latest->second.get(), package) || preferBinary) {
                latest = std::make_pair(std::cref(repository), std::cref(package));
            }
        }
    }

    if (!latest) {
        return LINGLONG_ERR("no primary module found");
    }
    return *latest;
}

std::vector<std::string> RemotePackages::getReferenceModules(const package::Reference &ref) const
{
    std::vector<std::string> modules;
    for (const auto &packages : repoPackages) {
        for (const auto &package : packages.second) {
            if (package.id == ref.id && package.channel == ref.channel
                && package.version == ref.version.toString() && !package.arch.empty()
                && package.arch.front() == ref.arch.toString()) {
                if (std::find(modules.begin(), modules.end(), package.packageInfoV2Module)
                    == modules.end()) {
                    modules.emplace_back(package.packageInfoV2Module);
                }
            }
        }
    }
    return modules;
}

std::optional<Repo> RemotePackages::getReferenceRepo(const package::Reference &ref,
                                                     const std::string &module) const
{
    // Repository order is stable within the selected priority group. Resolve each module
    // independently, without letting a different version or module supply its source.
    for (const auto &[repository, packages] : repoPackages) {
        for (const auto &package : packages) {
            if (package.id == ref.id && package.channel == ref.channel
                && package.version == ref.version.toString() && !package.arch.empty()
                && package.arch.front() == ref.arch.toString()
                && package.packageInfoV2Module == module) {
                return repository;
            }
        }
    }
    return std::nullopt;
}

ModuleSources RemotePackages::getReferenceSources(const package::Reference &ref,
                                                  const std::vector<std::string> &modules) const
{
    ModuleSources sources;
    for (const auto &module : modules) {
        auto source = getReferenceRepo(ref, module);
        if (source) {
            sources.emplace(module, std::move(*source));
        }
    }
    return sources;
}

} // namespace linglong::repo
