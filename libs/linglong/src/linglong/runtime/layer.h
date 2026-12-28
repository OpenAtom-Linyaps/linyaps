// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/ExtensionDefine.hpp"
#include "linglong/package/reference.h"
#include "linglong/repo/repo_cache.h"
#include "linglong/utils/error/error.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace linglong::repo {
class OSTreeRepo;
}

namespace linglong::runtime {

struct LayerExtensionInfo
{
    api::types::v1::ExtensionDefine extensionInfo;
    std::string forRef;
};

class ResolvedLayer
{
public:
    ResolvedLayer(const ResolvedLayer &) = delete;
    ResolvedLayer &operator=(const ResolvedLayer &) = delete;
    ResolvedLayer(ResolvedLayer &&) = default;
    ResolvedLayer &operator=(ResolvedLayer &&) = default;

    static utils::error::Result<ResolvedLayer>
    create(package::Reference ref,
           const repo::OSTreeRepo &repository,
           const std::optional<std::vector<std::string>> &includeModules = std::nullopt,
           const std::optional<std::vector<std::string>> &excludeModules = std::nullopt);

    static utils::error::Result<ResolvedLayer>
    fromView(package::Reference ref,
             const repo::OSTreeRepo &repository,
             repo::LayerView view,
             const std::optional<std::vector<std::string>> &includeModules = std::nullopt,
             const std::optional<std::vector<std::string>> &excludeModules = std::nullopt);

    static utils::error::Result<ResolvedLayer>
    restore(package::Reference ref,
            const repo::OSTreeRepo &repository,
            const std::map<std::string, std::string> &modules);

    const package::Reference &getReference() const noexcept { return reference; }

    const repo::LayerItem &getPrimaryItem() const noexcept { return primaryItem; }

    const std::vector<std::filesystem::path> &getFilesDirs() const noexcept { return filesDirs; }

    const std::map<std::string, std::string> &getModules() const noexcept { return modules; }

    void setExtensionInfo(LayerExtensionInfo info) { extensionOf = std::move(info); }

    const std::optional<LayerExtensionInfo> &getExtensionInfo() const noexcept
    {
        return extensionOf;
    }

private:
    ResolvedLayer(package::Reference ref,
                  repo::LayerItem primary,
                  std::map<std::string, std::string> selectedModules,
                  std::vector<std::filesystem::path> directories);

    package::Reference reference;
    repo::LayerItem primaryItem;
    std::map<std::string, std::string> modules;
    std::vector<std::filesystem::path> filesDirs;
    std::optional<LayerExtensionInfo> extensionOf;
};

} // namespace linglong::runtime
