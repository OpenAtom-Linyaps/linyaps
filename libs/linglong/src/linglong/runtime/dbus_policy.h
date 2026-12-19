// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/ApplicationConfigurationPermissions.hpp"
#include "linglong/api/types/v1/DBusProxyConfig.hpp"
#include "linglong/api/types/v1/RuntimeConfigure.hpp"
#include "linglong/utils/error/error.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace linglong::runtime {

struct ResolvedDBusBusPolicy
{
    bool enabled{ false };
    bool strict{ false };
    bool filter{ true };
    bool verbose{ false };
    std::string address;
    std::vector<std::string> see;
    std::vector<std::string> talk;
    std::vector<std::string> own;
    std::vector<std::string> call;
    std::vector<std::string> broadcast;
    std::vector<std::string> extraArgs;
};

struct ResolvedDBusPolicy
{
    ResolvedDBusBusPolicy session;
    ResolvedDBusBusPolicy system;

    [[nodiscard]] bool hasSessionGrants() const noexcept;
    [[nodiscard]] bool hasSystemGrants() const noexcept;
};

struct DBusPolicyBusOverrides
{
    std::optional<bool> verbose;
    std::vector<std::string> see;
    std::vector<std::string> talk;
    std::vector<std::string> own;
    std::vector<std::string> call;
    std::vector<std::string> broadcast;
    std::vector<std::string> denySee;
    std::vector<std::string> denyTalk;
    std::vector<std::string> denyOwn;
    std::vector<std::string> denyCall;
    std::vector<std::string> denyBroadcast;
};

struct DBusPolicyOverrides
{
    std::optional<bool> sessionEnabled;
    std::optional<bool> systemEnabled;
    DBusPolicyBusOverrides session;
    DBusPolicyBusOverrides system;
};

utils::error::Result<ResolvedDBusPolicy> resolveDBusPolicy(
  std::string_view targetId,
  const std::optional<api::types::v1::ApplicationDBusPermissions> &appPermissions,
  const std::vector<api::types::v1::ApplicationDBusPermissions> &extensionPermissions,
  const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
  const DBusPolicyOverrides &cliOverrides);

utils::error::Result<void> validateApplicationDBusPermissions(
  const std::optional<api::types::v1::ApplicationDBusPermissions> &permissions);

[[nodiscard]] bool
hasAnyDBusPermission(const std::optional<api::types::v1::ApplicationDBusPermissions> &permissions);

void mergeDBusPermissions(api::types::v1::ApplicationDBusPermissions &dst,
                          const api::types::v1::ApplicationDBusPermissions &src);

std::optional<api::types::v1::ApplicationDBusPermissions> computeAddedDBusPermissions(
  const std::optional<api::types::v1::ApplicationDBusPermissions> &oldPermissions,
  const std::optional<api::types::v1::ApplicationDBusPermissions> &newPermissions);

api::types::v1::DBusProxyConfig toDBusProxyConfig(const ResolvedDBusPolicy &policy);

} // namespace linglong::runtime
