// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/resource.h"

#include "linglong/runtime/run_context.h"
#include "linglong/runtime/wayland_resource.h"
#include "linglong/utils/log/log.h"

#include <fmt/format.h>
#include <fmt/ranges.h>

namespace linglong::runtime {

utils::error::Result<void> ResourceRegistry::add(ResourceDescriptor descriptor) noexcept
{
    LINGLONG_TRACE("register resource");

    if (descriptor.name.empty()) {
        return LINGLONG_ERR("resource name is empty");
    }
    if (descriptor.create == nullptr) {
        return LINGLONG_ERR(fmt::format("resource '{}' has no factory", descriptor.name));
    }

    auto name = std::string{ descriptor.name };
    auto [it, inserted] = this->factories.emplace(std::move(name), descriptor.create);
    if (!inserted) {
        return LINGLONG_ERR(fmt::format("resource '{}' is already registered", descriptor.name));
    }
    return LINGLONG_OK;
}

utils::error::Result<std::unique_ptr<SandboxResource>>
ResourceRegistry::resolve(std::string_view name, const RunContext &context) const noexcept
{
    LINGLONG_TRACE("resolve resource");

    auto it = this->factories.find(std::string{ name });
    if (it != this->factories.end()) {
        return it->second(context);
    }

    auto available = this->names();
    return LINGLONG_ERR(fmt::format("unknown sandbox resource '{}'; available resources: [{}]",
                                    name,
                                    fmt::join(available, ", ")));
}

std::vector<std::string> ResourceRegistry::names() const
{
    auto result = std::vector<std::string>{};
    result.reserve(this->factories.size());
    for (const auto &[name, factory] : this->factories) {
        (void)factory;
        result.emplace_back(name);
    }
    return result;
}

ResourceRegistry makeDefaultResourceRegistry() noexcept
{
    ResourceRegistry registry;

#ifdef WAYLAND_SEC_CTX_SUPPORT
    auto registered = registry.add(waylandResourceDescriptor());
    if (!registered) {
        LogE("failed to register the default Wayland resource: {}", registered.error());
    }
#endif

    return registry;
}

} // namespace linglong::runtime
