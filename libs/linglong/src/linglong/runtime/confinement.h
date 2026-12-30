// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/oci-cfg-generators/container_cfg_builder.h"

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace linglong::runtime {

struct SandboxView
{
    std::string appId;
    std::string containerId;
    std::filesystem::path bundleDir;
    std::filesystem::path hostRuntimeDir;
    std::filesystem::path containerRuntimeDir;
};

struct SandboxEdits
{
    std::set<generator::DirectBinding> suppressDirectBindings;
    std::vector<ocppi::runtime::config::types::Mount> mounts;
    std::map<std::string, std::string> environment;
    std::set<std::string> environmentRemove;
    std::map<generator::ANNOTATION, std::string> annotations;
};

class Confinement
{
public:
    virtual ~Confinement() = default;
    Confinement(const Confinement &) = delete;
    Confinement &operator=(const Confinement &) = delete;
    Confinement(Confinement &&) = delete;
    Confinement &operator=(Confinement &&) = delete;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    [[nodiscard]] virtual const SandboxEdits &edits() const noexcept = 0;

protected:
    Confinement() = default;
};

namespace detail {

void applyEdits(generator::ContainerCfgBuilder &builder, const SandboxEdits &edits) noexcept;

} // namespace detail

} // namespace linglong::runtime
