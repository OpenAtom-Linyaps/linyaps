// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/wayland_resource.h"

#include "linglong/runtime/run_context.h"

#ifdef WAYLAND_SEC_CTX_SUPPORT
#  include "linglong/runtime/wayland_confinement.h"
#endif

#include "linglong/common/xdg.h"

#include <cstdlib>
#include <utility>

namespace linglong::runtime {

namespace {

class WaylandResource final : public SandboxResource
{
public:
    explicit WaylandResource(WaylandEndpointConfig config) noexcept
        : endpointConfig(std::move(config))
    {
    }

    [[nodiscard]] std::string_view name() const noexcept override { return "wayland"; }

    [[nodiscard]] utils::error::Result<std::unique_ptr<Confinement>>
    confine(const SandboxView &sandbox) noexcept override;

private:
    WaylandEndpointConfig endpointConfig;
};

utils::error::Result<std::unique_ptr<SandboxResource>>
createWaylandResource(const RunContext &context) noexcept
{
    return std::make_unique<WaylandResource>(context.getWaylandEndpointConfig());
}

utils::error::Result<std::unique_ptr<Confinement>>
WaylandResource::confine(const SandboxView &sandbox) noexcept
{
    LINGLONG_TRACE("confine wayland display");

#ifdef WAYLAND_SEC_CTX_SUPPORT
    return WaylandConfinement::create(sandbox, this->endpointConfig);
#else
    return LINGLONG_ERR("wayland security context support is not available");
#endif
}

} // namespace

ResourceDescriptor waylandResourceDescriptor() noexcept
{
    return ResourceDescriptor{
        .name = "wayland",
        .create = &createWaylandResource,
    };
}

WaylandEndpointConfig resolveWaylandEndpointConfig() noexcept
{
    const auto *display = ::getenv("WAYLAND_DISPLAY");
    const bool fromEnvironment = display != nullptr && display[0] != '\0';

    auto socket = std::filesystem::path{};
    if (!fromEnvironment) {
        socket = common::xdg::getXDGRuntimeDir() / "wayland-0";
    } else if (display[0] == '/') {
        socket = display;
    } else {
        socket = common::xdg::getXDGRuntimeDir() / display;
    }

    return WaylandEndpointConfig{
        .hostSocket = std::move(socket),
        .fromEnvironment = fromEnvironment,
    };
}

} // namespace linglong::runtime
