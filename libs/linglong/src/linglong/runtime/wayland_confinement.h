// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/runtime/confinement.h"
#include "linglong/runtime/wayland_resource.h"
#include "linglong/utils/error/error.h"

#include <filesystem>
#include <string_view>

namespace linglong::runtime {

class WaylandConfinement final : public Confinement
{
public:
    ~WaylandConfinement() override;
    WaylandConfinement(const WaylandConfinement &) = delete;
    WaylandConfinement &operator=(const WaylandConfinement &) = delete;
    WaylandConfinement(WaylandConfinement &&other) = delete;
    WaylandConfinement &operator=(WaylandConfinement &&other) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return "wayland"; }

    [[nodiscard]] const SandboxEdits &edits() const noexcept override { return this->content; }

    static utils::error::Result<std::unique_ptr<Confinement>>
    create(const SandboxView &sandbox, const WaylandEndpointConfig &endpointConfig) noexcept;

private:
    WaylandConfinement(SandboxEdits content,
                       int listenFd,
                       int closeFd,
                       std::filesystem::path socketPath);

    SandboxEdits content;
    std::filesystem::path socketPath;
    int listenFd{ -1 };
    int closeFd{ -1 };
};

} // namespace linglong::runtime
