// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/runtime/confinement.h"
#include "linglong/utils/error/error.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace linglong::runtime {

class RunContext;

class SandboxResource
{
public:
    virtual ~SandboxResource() = default;
    SandboxResource(const SandboxResource &) = delete;
    SandboxResource &operator=(const SandboxResource &) = delete;
    SandboxResource(SandboxResource &&) = delete;
    SandboxResource &operator=(SandboxResource &&) = delete;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;

    [[nodiscard]] virtual utils::error::Result<std::unique_ptr<Confinement>>
    confine(const SandboxView &sandbox) noexcept = 0;

protected:
    SandboxResource() = default;
};

using ResourceFactory =
  utils::error::Result<std::unique_ptr<SandboxResource>> (*)(const RunContext &);

struct ResourceDescriptor
{
    std::string_view name;
    ResourceFactory create{ nullptr };
};

class ResourceRegistry
{
public:
    utils::error::Result<void> add(ResourceDescriptor descriptor) noexcept;

    [[nodiscard]] utils::error::Result<std::unique_ptr<SandboxResource>>
    resolve(std::string_view name, const RunContext &context) const noexcept;

    [[nodiscard]] std::vector<std::string> names() const;

private:
    std::map<std::string, ResourceFactory> factories;
};

[[nodiscard]] ResourceRegistry makeDefaultResourceRegistry() noexcept;

} // namespace linglong::runtime
