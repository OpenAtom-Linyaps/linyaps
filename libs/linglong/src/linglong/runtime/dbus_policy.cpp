// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "linglong/runtime/dbus_policy.h"

#include "linglong/utils/log/log.h"
#include "linglong/utils/serialize/json.h"

#include <algorithm>

using linglong::api::types::v1::ApplicationDBusPermissions;
using linglong::api::types::v1::ApplicationDBusPolicy;
using linglong::api::types::v1::DBusProxyConfig;
using linglong::api::types::v1::DBusProxyDenyPolicy;
using linglong::api::types::v1::DBusProxyPolicy;

namespace linglong::runtime {

namespace {

struct PendingDenies
{
    std::vector<std::string> see;
    std::vector<std::string> talk;
    std::vector<std::string> own;
    std::vector<std::string> call;
    std::vector<std::string> broadcast;
};

void appendUnique(std::vector<std::string> &dst, const std::optional<std::vector<std::string>> &src)
{
    if (!src) {
        return;
    }
    for (const auto &item : *src) {
        if (std::find(dst.begin(), dst.end(), item) == dst.end()) {
            dst.push_back(item);
        }
    }
}

void appendUnique(std::vector<std::string> &dst, const std::vector<std::string> &src)
{
    for (const auto &item : src) {
        if (std::find(dst.begin(), dst.end(), item) == dst.end()) {
            dst.push_back(item);
        }
    }
}

void appendUnique(std::optional<std::vector<std::string>> &dst,
                  const std::optional<std::vector<std::string>> &src)
{
    if (!src) {
        return;
    }
    if (!dst) {
        dst = std::vector<std::string>{};
    }
    appendUnique(*dst, *src);
}

void appendUnique(ResolvedDBusBusPolicy &dst, const ApplicationDBusPolicy &src)
{
    appendUnique(dst.see, src.see);
    appendUnique(dst.talk, src.talk);
    appendUnique(dst.own, src.own);
    appendUnique(dst.call, src.call);
    appendUnique(dst.broadcast, src.broadcast);
}

void mergeDenies(PendingDenies &dst, const std::optional<DBusProxyDenyPolicy> &src)
{
    if (!src) {
        return;
    }
    appendUnique(dst.see, src->see);
    appendUnique(dst.talk, src->talk);
    appendUnique(dst.own, src->own);
    appendUnique(dst.call, src->call);
    appendUnique(dst.broadcast, src->broadcast);
}

void mergePolicy(ResolvedDBusBusPolicy &dst, const DBusProxyPolicy &src, PendingDenies &denies)
{
    if (src.enabled) {
        dst.enabled = *src.enabled;
    }
    if (src.strict) {
        dst.strict = *src.strict;
    }
    if (src.filter) {
        dst.filter = *src.filter;
    }
    if (src.verbose) {
        dst.verbose = *src.verbose;
    }
    if (src.address) {
        dst.address = *src.address;
    }

    appendUnique(dst.see, src.see);
    appendUnique(dst.talk, src.talk);
    appendUnique(dst.own, src.own);
    appendUnique(dst.call, src.call);
    appendUnique(dst.broadcast, src.broadcast);
    mergeDenies(denies, src.deny);

    if (src.extraArgs) {
        dst.extraArgs.insert(dst.extraArgs.end(), src.extraArgs->begin(), src.extraArgs->end());
    }
}

bool isWildcardName(std::string_view name)
{
    return name == "*" || (name.size() >= 2 && name.substr(name.size() - 2) == ".*");
}

std::string_view wildcardPrefix(std::string_view name)
{
    if (name == "*") {
        return {};
    }
    return name.substr(0, name.size() - 1);
}

std::string_view wildcardBase(std::string_view name)
{
    if (name.size() < 2 || name == "*") {
        return {};
    }
    return name.substr(0, name.size() - 2);
}

std::string_view namePart(std::string_view entry)
{
    auto pos = entry.find('=');
    if (pos == std::string_view::npos) {
        return entry;
    }
    return entry.substr(0, pos);
}

bool wildcardOverlaps(std::string_view grant, std::string_view deny)
{
    auto grantName = namePart(grant);
    auto denyName = namePart(deny);
    const bool grantWildcard = isWildcardName(grantName);
    const bool denyWildcard = isWildcardName(denyName);

    auto prefixMatch = [](std::string_view name, std::string_view prefix) {
        return name.size() >= prefix.size() && name.substr(0, prefix.size()) == prefix;
    };

    if (grantWildcard && !denyWildcard) {
        return wildcardBase(grantName) == denyName
          || prefixMatch(denyName, wildcardPrefix(grantName));
    }
    if (!grantWildcard && denyWildcard) {
        return wildcardBase(denyName) == grantName
          || prefixMatch(grantName, wildcardPrefix(denyName));
    }
    if (grantWildcard && denyWildcard) {
        auto grantPrefix = wildcardPrefix(grantName);
        auto denyPrefix = wildcardPrefix(denyName);
        return prefixMatch(grantPrefix, denyPrefix) || prefixMatch(denyPrefix, grantPrefix);
    }
    return false;
}

void applyDenies(std::vector<std::string> &grants,
                 const std::vector<std::string> &denies,
                 std::string_view busName,
                 std::string_view category,
                 bool isRuleList)
{
    for (const auto &deny : denies) {
        auto exact = std::find(grants.begin(), grants.end(), deny);
        if (exact != grants.end()) {
            grants.erase(std::remove(grants.begin(), grants.end(), deny), grants.end());
            // fall through so remaining overlapping grants are still checked
        }

        if (isRuleList) {
            auto overlap = std::find_if(grants.begin(), grants.end(), [&deny](const auto &grant) {
                return wildcardOverlaps(grant, deny) || namePart(grant) == namePart(deny);
            });
            if (overlap != grants.end()) {
                LogW("D-Bus {} {} rule deny '{}' only removes exact NAME=RULE matches; keeping "
                     "overlapping grant '{}'",
                     busName,
                     category,
                     deny,
                     *overlap);
            }
            continue;
        }

        const auto denyName = namePart(deny);
        if (denyName.empty()) {
            continue;
        }

        // In the default policy the application gets both its exact name and its wildcard
        // namespace (e.g. 'org.example.App' and 'org.example.App.*'). A deny naming the wildcard
        // base (e.g. --no-talk=org.example.App) must not silently leave the whole namespace
        // reachable: drop the wildcard grant so the deny is actually effective.
        auto baseGrant = std::find_if(grants.begin(), grants.end(), [&denyName](const auto &grant) {
            auto grantName = namePart(grant);
            return isWildcardName(grantName) && wildcardBase(grantName) == denyName;
        });
        if (baseGrant != grants.end()) {
            LogW("D-Bus {} {} deny '{}' targets the base name of wildcard grant '{}'; removing the "
                 "wildcard grant so the deny is effective",
                 busName,
                 category,
                 deny,
                 *baseGrant);
            grants.erase(baseGrant);
            continue;
        }

        if (isWildcardName(denyName)) {
            const auto denyBase = wildcardBase(denyName);
            auto baseExact = std::find(grants.begin(), grants.end(), std::string{ denyBase });
            if (baseExact != grants.end()) {
                LogW("D-Bus {} {} wildcard deny '{}' targets the base name of grant '{}'; removing "
                     "the exact base grant so the deny is effective",
                     busName,
                     category,
                     deny,
                     *baseExact);
                grants.erase(baseExact);
                continue;
            }
        }

        auto overlap = std::find_if(grants.begin(), grants.end(), [&deny](const auto &grant) {
            return wildcardOverlaps(grant, deny);
        });
        if (overlap != grants.end()) {
            LogW(
              "D-Bus {} {} deny '{}' overlaps wildcard grant '{}' and cannot be applied precisely; "
              "keeping wildcard grant",
              busName,
              category,
              deny,
              *overlap);
        }
    }
}

void applyBusDenies(ResolvedDBusBusPolicy &policy,
                    const PendingDenies &denies,
                    std::string_view busName)
{
    applyDenies(policy.see, denies.see, busName, "see", false);
    applyDenies(policy.talk, denies.talk, busName, "talk", false);
    applyDenies(policy.own, denies.own, busName, "own", false);
    applyDenies(policy.call, denies.call, busName, "call", true);
    applyDenies(policy.broadcast, denies.broadcast, busName, "broadcast", true);
}

bool hasBadChars(std::string_view value)
{
    for (unsigned char ch : value) {
        if (ch <= 0x20 || ch == 0x7F) {
            return true;
        }
    }
    return false;
}

utils::error::Result<void> validateNameEntry(std::string_view category, const std::string &entry)
{
    LINGLONG_TRACE("validate D-Bus name entry");
    if (entry.empty() || hasBadChars(entry)) {
        return LINGLONG_ERR("invalid D-Bus permission '" + std::string(category) + "': '" + entry
                            + "'");
    }
    return LINGLONG_OK;
}

utils::error::Result<void> validateRuleEntry(std::string_view category, const std::string &entry)
{
    LINGLONG_TRACE("validate D-Bus rule entry");
    auto pos = entry.find('=');
    if (pos == std::string::npos || pos == 0 || pos + 1 >= entry.size()) {
        return LINGLONG_ERR("invalid D-Bus permission '" + std::string(category) + "': '" + entry
                            + "' must be NAME=RULE");
    }
    auto name = entry.substr(0, pos);
    auto rule = entry.substr(pos + 1);
    if (hasBadChars(name) || hasBadChars(rule)) {
        return LINGLONG_ERR("invalid D-Bus permission '" + std::string(category) + "': '" + entry
                            + "'");
    }
    return LINGLONG_OK;
}

utils::error::Result<void> validatePolicy(const ApplicationDBusPolicy &policy,
                                          std::string_view busName)
{
    LINGLONG_TRACE("validate D-Bus application policy");
    auto validateList =
      [&](const auto &list, std::string_view category, bool isRule) -> utils::error::Result<void> {
        if (!list) {
            return LINGLONG_OK;
        }
        for (const auto &entry : *list) {
            auto result =
              isRule ? validateRuleEntry(category, entry) : validateNameEntry(category, entry);
            if (!result) {
                return LINGLONG_ERR("D-Bus " + std::string(busName) + " permission is invalid",
                                    result);
            }
        }
        return LINGLONG_OK;
    };

    auto result = validateList(policy.see, "see", false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateList(policy.talk, "talk", false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateList(policy.own, "own", false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateList(policy.call, "call", true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateList(policy.broadcast, "broadcast", true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    return LINGLONG_OK;
}

utils::error::Result<void> validateNameOrRuleList(std::string_view busName,
                                                  std::string_view category,
                                                  const std::vector<std::string> &entries,
                                                  bool isRule)
{
    LINGLONG_TRACE("validate D-Bus name or rule list");
    for (const auto &entry : entries) {
        auto result =
          isRule ? validateRuleEntry(category, entry) : validateNameEntry(category, entry);
        if (!result) {
            return LINGLONG_ERR("D-Bus " + std::string(busName) + " permission is invalid", result);
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<void>
validateNameOrRuleList(std::string_view busName,
                       std::string_view category,
                       const std::optional<std::vector<std::string>> &entries,
                       bool isRule)
{
    if (!entries) {
        return LINGLONG_OK;
    }
    return validateNameOrRuleList(busName, category, *entries, isRule);
}

utils::error::Result<void> validateProxyPolicy(const DBusProxyPolicy &policy,
                                               std::string_view busName)
{
    LINGLONG_TRACE("validate D-Bus proxy policy");
    auto result = validateNameOrRuleList(busName, "see", policy.see, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "talk", policy.talk, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "own", policy.own, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "call", policy.call, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "broadcast", policy.broadcast, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    if (policy.deny) {
        result = validateNameOrRuleList(busName, "deny.see", policy.deny->see, false);
        if (!result) {
            return LINGLONG_ERR(result);
        }
        result = validateNameOrRuleList(busName, "deny.talk", policy.deny->talk, false);
        if (!result) {
            return LINGLONG_ERR(result);
        }
        result = validateNameOrRuleList(busName, "deny.own", policy.deny->own, false);
        if (!result) {
            return LINGLONG_ERR(result);
        }
        result = validateNameOrRuleList(busName, "deny.call", policy.deny->call, true);
        if (!result) {
            return LINGLONG_ERR(result);
        }
        result = validateNameOrRuleList(busName, "deny.broadcast", policy.deny->broadcast, true);
        if (!result) {
            return LINGLONG_ERR(result);
        }
    }
    return LINGLONG_OK;
}

utils::error::Result<void> validateOverrides(const DBusPolicyBusOverrides &overrides,
                                             std::string_view busName)
{
    LINGLONG_TRACE("validate D-Bus policy overrides");
    auto result = validateNameOrRuleList(busName, "see", overrides.see, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "talk", overrides.talk, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "own", overrides.own, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "call", overrides.call, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "broadcast", overrides.broadcast, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "deny.see", overrides.denySee, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "deny.talk", overrides.denyTalk, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "deny.own", overrides.denyOwn, false);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "deny.call", overrides.denyCall, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    result = validateNameOrRuleList(busName, "deny.broadcast", overrides.denyBroadcast, true);
    if (!result) {
        return LINGLONG_ERR(result);
    }
    return LINGLONG_OK;
}

void applyCliGrants(ResolvedDBusBusPolicy &policy, const DBusPolicyBusOverrides &overrides)
{
    appendUnique(policy.see, overrides.see);
    appendUnique(policy.talk, overrides.talk);
    appendUnique(policy.own, overrides.own);
    appendUnique(policy.call, overrides.call);
    appendUnique(policy.broadcast, overrides.broadcast);
}

void collectCliDenies(PendingDenies &denies, const DBusPolicyBusOverrides &overrides)
{
    appendUnique(denies.see, overrides.denySee);
    appendUnique(denies.talk, overrides.denyTalk);
    appendUnique(denies.own, overrides.denyOwn);
    appendUnique(denies.call, overrides.denyCall);
    appendUnique(denies.broadcast, overrides.denyBroadcast);
}

std::vector<std::string> addedEntries(const std::optional<std::vector<std::string>> &oldEntries,
                                      const std::optional<std::vector<std::string>> &newEntries)
{
    std::vector<std::string> added;
    if (!newEntries) {
        return added;
    }
    for (const auto &entry : *newEntries) {
        if (oldEntries
            && std::find(oldEntries->begin(), oldEntries->end(), entry) != oldEntries->end()) {
            continue;
        }
        if (std::find(added.begin(), added.end(), entry) == added.end()) {
            added.push_back(entry);
        }
    }
    return added;
}

void appendIfNotEmpty(std::optional<std::vector<std::string>> &dst,
                      std::vector<std::string> &&entries)
{
    if (!entries.empty()) {
        dst = std::move(entries);
    }
}

std::optional<ApplicationDBusPolicy>
addedBusPolicy(const std::optional<ApplicationDBusPolicy> &oldPolicy,
               const std::optional<ApplicationDBusPolicy> &newPolicy)
{
    if (!newPolicy) {
        return std::nullopt;
    }

    ApplicationDBusPolicy added;
    appendIfNotEmpty(added.see,
                     addedEntries(oldPolicy ? oldPolicy->see : std::nullopt, newPolicy->see));
    appendIfNotEmpty(added.talk,
                     addedEntries(oldPolicy ? oldPolicy->talk : std::nullopt, newPolicy->talk));
    appendIfNotEmpty(added.own,
                     addedEntries(oldPolicy ? oldPolicy->own : std::nullopt, newPolicy->own));
    appendIfNotEmpty(added.call,
                     addedEntries(oldPolicy ? oldPolicy->call : std::nullopt, newPolicy->call));
    appendIfNotEmpty(
      added.broadcast,
      addedEntries(oldPolicy ? oldPolicy->broadcast : std::nullopt, newPolicy->broadcast));

    if (!added.see && !added.talk && !added.own && !added.call && !added.broadcast) {
        return std::nullopt;
    }
    return added;
}

} // namespace

bool ResolvedDBusPolicy::hasSessionGrants() const noexcept
{
    return !session.see.empty() || !session.talk.empty() || !session.own.empty()
      || !session.call.empty() || !session.broadcast.empty();
}

bool ResolvedDBusPolicy::hasSystemGrants() const noexcept
{
    return !system.see.empty() || !system.talk.empty() || !system.own.empty()
      || !system.call.empty() || !system.broadcast.empty();
}

api::types::v1::DBusProxyConfig toDBusProxyConfig(const ResolvedDBusPolicy &policy)
{
    auto toProxyPolicy = [](const ResolvedDBusBusPolicy &busPolicy) {
        DBusProxyPolicy result;
        result.enabled = busPolicy.enabled;
        result.strict = busPolicy.strict;
        result.filter = busPolicy.filter;
        result.verbose = busPolicy.verbose;
        result.address = busPolicy.address;
        result.see = busPolicy.see;
        result.talk = busPolicy.talk;
        result.own = busPolicy.own;
        result.call = busPolicy.call;
        result.broadcast = busPolicy.broadcast;
        result.extraArgs = busPolicy.extraArgs;
        return result;
    };

    DBusProxyConfig result;
    result.session = toProxyPolicy(policy.session);
    result.system = toProxyPolicy(policy.system);
    return result;
}

utils::error::Result<ResolvedDBusPolicy>
resolveDBusPolicy(std::string_view targetId,
                  const std::optional<ApplicationDBusPermissions> &appPermissions,
                  const std::vector<ApplicationDBusPermissions> &extensionPermissions,
                  const std::optional<api::types::v1::RuntimeConfigure> &runtimeConfig,
                  const DBusPolicyOverrides &cliOverrides)
{
    LINGLONG_TRACE("resolve D-Bus policy");

    bool sessionEnabled = false;
    bool systemEnabled = false;
    if (runtimeConfig && runtimeConfig->dbus) {
        if (runtimeConfig->dbus->session) {
            sessionEnabled = runtimeConfig->dbus->session->enabled.value_or(false);
        }
        if (runtimeConfig->dbus->system) {
            systemEnabled = runtimeConfig->dbus->system->enabled.value_or(false);
        }
    }
    if (cliOverrides.sessionEnabled) {
        sessionEnabled = *cliOverrides.sessionEnabled;
    }
    if (cliOverrides.systemEnabled) {
        systemEnabled = *cliOverrides.systemEnabled;
    }

    auto validateApplication = [&](const ApplicationDBusPermissions &permissions)
      -> utils::error::Result<void> {
        if (sessionEnabled && permissions.session) {
            auto result = validatePolicy(*permissions.session, "session");
            if (!result) {
                return LINGLONG_ERR(result);
            }
        }
        if (systemEnabled && permissions.system) {
            auto result = validatePolicy(*permissions.system, "system");
            if (!result) {
                return LINGLONG_ERR(result);
            }
        }
        return LINGLONG_OK;
    };

    if (appPermissions) {
        auto validation = validateApplication(*appPermissions);
        if (!validation) {
            return LINGLONG_ERR("invalid application D-Bus permissions", validation);
        }
    }
    for (const auto &extension : extensionPermissions) {
        auto validation = validateApplication(extension);
        if (!validation) {
            return LINGLONG_ERR("invalid extension D-Bus permissions", validation);
        }
    }

    if (runtimeConfig && runtimeConfig->dbus) {
        if (sessionEnabled && runtimeConfig->dbus->session) {
            auto validation = validateProxyPolicy(*runtimeConfig->dbus->session, "session");
            if (!validation) {
                return LINGLONG_ERR("invalid D-Bus runtime configuration", validation);
            }
        }
        if (systemEnabled && runtimeConfig->dbus->system) {
            auto validation = validateProxyPolicy(*runtimeConfig->dbus->system, "system");
            if (!validation) {
                return LINGLONG_ERR("invalid D-Bus runtime configuration", validation);
            }
        }
    }

    if (sessionEnabled) {
        auto validation = validateOverrides(cliOverrides.session, "session");
        if (!validation) {
            return LINGLONG_ERR(validation);
        }
    }
    if (systemEnabled) {
        auto validation = validateOverrides(cliOverrides.system, "system");
        if (!validation) {
            return LINGLONG_ERR(validation);
        }
    }

    ResolvedDBusPolicy resolved;
    resolved.session.enabled = sessionEnabled;
    resolved.system.enabled = systemEnabled;
    PendingDenies sessionDenies;
    PendingDenies systemDenies;

    if (sessionEnabled && !targetId.empty()) {
        auto appId = std::string(targetId);
        resolved.session.own.push_back(appId);
        resolved.session.own.push_back(appId + ".*");
        resolved.session.own.push_back("org.mpris.MediaPlayer2." + appId);
        resolved.session.talk.push_back(appId);
        resolved.session.talk.push_back(appId + ".*");
        resolved.session.talk.push_back("org.freedesktop.portal.*");
    }

    if (appPermissions) {
        if (sessionEnabled && appPermissions->session) {
            appendUnique(resolved.session, *appPermissions->session);
        }
        if (systemEnabled && appPermissions->system) {
            appendUnique(resolved.system, *appPermissions->system);
        }
    }

    for (const auto &extension : extensionPermissions) {
        if (sessionEnabled && extension.session) {
            appendUnique(resolved.session, *extension.session);
        }
        if (systemEnabled && extension.system) {
            appendUnique(resolved.system, *extension.system);
        }
    }

    if (runtimeConfig && runtimeConfig->dbus) {
        if (sessionEnabled && runtimeConfig->dbus->session) {
            mergePolicy(resolved.session, *runtimeConfig->dbus->session, sessionDenies);
        }
        if (systemEnabled && runtimeConfig->dbus->system) {
            mergePolicy(resolved.system, *runtimeConfig->dbus->system, systemDenies);
        }
    }

    if (sessionEnabled) {
        if (cliOverrides.session.verbose) {
            resolved.session.verbose = *cliOverrides.session.verbose;
        }
        applyCliGrants(resolved.session, cliOverrides.session);
        collectCliDenies(sessionDenies, cliOverrides.session);
        applyBusDenies(resolved.session, sessionDenies, "session");
    }
    if (systemEnabled) {
        if (cliOverrides.system.verbose) {
            resolved.system.verbose = *cliOverrides.system.verbose;
        }
        applyCliGrants(resolved.system, cliOverrides.system);
        collectCliDenies(systemDenies, cliOverrides.system);
        applyBusDenies(resolved.system, systemDenies, "system");
    }

    if (sessionEnabled && !resolved.session.filter) {
        LogW("D-Bus session proxy filtering is disabled; name filtering is not applied and "
             "verbose message logs are unavailable");
    }
    if (systemEnabled && !resolved.system.filter) {
        LogW("D-Bus system proxy filtering is disabled; name filtering is not applied and "
             "verbose message logs are unavailable");
    }

    return resolved;
}

utils::error::Result<void>
validateApplicationDBusPermissions(const std::optional<ApplicationDBusPermissions> &permissions)
{
    LINGLONG_TRACE("validate application D-Bus permissions");

    if (!permissions) {
        return LINGLONG_OK;
    }
    if (permissions->session) {
        auto result = validatePolicy(*permissions->session, "session");
        if (!result) {
            return LINGLONG_ERR(result);
        }
    }
    if (permissions->system) {
        auto result = validatePolicy(*permissions->system, "system");
        if (!result) {
            return LINGLONG_ERR(result);
        }
    }
    return LINGLONG_OK;
}

bool hasAnyDBusPermission(const std::optional<ApplicationDBusPermissions> &permissions)
{
    if (!permissions) {
        return false;
    }
    auto hasPolicy = [](const std::optional<ApplicationDBusPolicy> &policy) {
        if (!policy) {
            return false;
        }
        auto nonEmpty = [](const std::optional<std::vector<std::string>> &list) {
            return list && !list->empty();
        };
        return nonEmpty(policy->see) || nonEmpty(policy->talk) || nonEmpty(policy->own)
          || nonEmpty(policy->call) || nonEmpty(policy->broadcast);
    };
    return hasPolicy(permissions->session) || hasPolicy(permissions->system);
}

void mergeDBusPermissions(ApplicationDBusPermissions &dst, const ApplicationDBusPermissions &src)
{
    auto mergeBus = [](std::optional<ApplicationDBusPolicy> &dstPolicy,
                       const std::optional<ApplicationDBusPolicy> &srcPolicy) {
        if (!srcPolicy) {
            return;
        }
        if (!dstPolicy) {
            dstPolicy = ApplicationDBusPolicy{};
        }
        appendUnique(dstPolicy->see, srcPolicy->see);
        appendUnique(dstPolicy->talk, srcPolicy->talk);
        appendUnique(dstPolicy->own, srcPolicy->own);
        appendUnique(dstPolicy->call, srcPolicy->call);
        appendUnique(dstPolicy->broadcast, srcPolicy->broadcast);
    };

    mergeBus(dst.session, src.session);
    mergeBus(dst.system, src.system);
}

std::optional<ApplicationDBusPermissions>
computeAddedDBusPermissions(const std::optional<ApplicationDBusPermissions> &oldPermissions,
                            const std::optional<ApplicationDBusPermissions> &newPermissions)
{
    if (!newPermissions) {
        return std::nullopt;
    }

    ApplicationDBusPermissions added;
    added.session = addedBusPolicy(oldPermissions ? oldPermissions->session : std::nullopt,
                                   newPermissions->session);
    added.system = addedBusPolicy(oldPermissions ? oldPermissions->system : std::nullopt,
                                  newPermissions->system);

    if (!added.session && !added.system) {
        return std::nullopt;
    }
    return added;
}

} // namespace linglong::runtime
