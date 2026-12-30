// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/runtime/resource.h"

#include <filesystem>

namespace linglong::runtime {

struct WaylandEndpointConfig
{
    std::filesystem::path hostSocket;
    bool fromEnvironment{ false };
};

[[nodiscard]] ResourceDescriptor waylandResourceDescriptor() noexcept;

[[nodiscard]] WaylandEndpointConfig resolveWaylandEndpointConfig() noexcept;

} // namespace linglong::runtime
