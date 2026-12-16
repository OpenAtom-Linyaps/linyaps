// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/runtime/dbus_policy.h"

#include <string>
#include <vector>

using namespace linglong::api::types::v1;
using namespace linglong::runtime;

namespace {

ApplicationDBusPermissions makeAppPermissions()
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->talk = std::vector<std::string>{ "org.example.Talk" };
    permissions.session->own = std::vector<std::string>{ "org.example.Own" };
    permissions.system = ApplicationDBusPolicy{};
    permissions.system->talk = std::vector<std::string>{ "org.example.SysTalk" };
    return permissions;
}

RuntimeConfigure makeProxyRuntimeConfig(bool sessionEnabled, bool systemEnabled)
{
    RuntimeConfigure config;
    config.dbus = DBusProxyConfig{};
    if (sessionEnabled) {
        config.dbus->session = DBusProxyPolicy{};
        config.dbus->session->enabled = true;
    }
    if (systemEnabled) {
        config.dbus->system = DBusProxyPolicy{};
        config.dbus->system->enabled = true;
    }
    return config;
}

} // namespace

TEST(DBusPolicyTest, DefaultPolicyDisablesProxyAndSkipsMerge)
{
    auto resolvedResult = resolveDBusPolicy("org.example.App", std::nullopt, {}, std::nullopt, {});
    ASSERT_TRUE(resolvedResult) << resolvedResult.error().message();
    const auto &resolved = *resolvedResult;

    EXPECT_FALSE(resolved.session.enabled);
    EXPECT_FALSE(resolved.session.strict);
    EXPECT_TRUE(resolved.session.filter);
    EXPECT_FALSE(resolved.session.verbose);
    EXPECT_TRUE(resolved.session.address.empty());
    EXPECT_TRUE(resolved.session.own.empty());
    EXPECT_TRUE(resolved.session.talk.empty());
    EXPECT_TRUE(resolved.session.see.empty());
    EXPECT_TRUE(resolved.session.call.empty());
    EXPECT_TRUE(resolved.session.broadcast.empty());
    EXPECT_FALSE(resolved.hasSessionGrants());

    EXPECT_FALSE(resolved.system.enabled);
    EXPECT_TRUE(resolved.system.see.empty());
    EXPECT_TRUE(resolved.system.talk.empty());
    EXPECT_TRUE(resolved.system.own.empty());
    EXPECT_TRUE(resolved.system.call.empty());
    EXPECT_TRUE(resolved.system.broadcast.empty());
    EXPECT_FALSE(resolved.hasSystemGrants());
}

TEST(DBusPolicyTest, MergesAppExtensionRuntimeAndCliInOrder)
{
    auto appPermissions = makeAppPermissions();

    std::vector<ApplicationDBusPermissions> extensionPermissions;
    ApplicationDBusPermissions extension;
    extension.session = ApplicationDBusPolicy{};
    extension.session->talk = std::vector<std::string>{ "org.example.Talk", "org.example.Ext" };
    extension.session->see = std::vector<std::string>{ "org.example.Seen" };
    extension.system = ApplicationDBusPolicy{};
    extension.system->call = std::vector<std::string>{ "org.example.SysCall=*" };
    extensionPermissions.push_back(extension);

    RuntimeConfigure runtimeConfig;
    runtimeConfig.dbus = DBusProxyConfig{};
    runtimeConfig.dbus->session = DBusProxyPolicy{};
    runtimeConfig.dbus->session->enabled = true;
    runtimeConfig.dbus->session->filter = false;
    runtimeConfig.dbus->session->verbose = true;
    runtimeConfig.dbus->session->address = "unix:path=/runtime/bus";
    runtimeConfig.dbus->session->own =
      std::vector<std::string>{ "org.example.Own", "org.example.RuntimeOwn" };
    runtimeConfig.dbus->session->call = std::vector<std::string>{ "org.example.Call=*" };
    runtimeConfig.dbus->session->extraArgs = std::vector<std::string>{ "--sloppy-names" };
    runtimeConfig.dbus->session->deny = DBusProxyDenyPolicy{};
    runtimeConfig.dbus->session->deny->see = std::vector<std::string>{ "org.example.Seen" };
    runtimeConfig.dbus->system = DBusProxyPolicy{};
    runtimeConfig.dbus->system->enabled = true;
    runtimeConfig.dbus->system->strict = true;
    runtimeConfig.dbus->system->extraArgs = std::vector<std::string>{ "--system-extra" };

    DBusPolicyOverrides overrides;
    overrides.session.see = std::vector<std::string>{ "org.example.CliSee" };
    overrides.session.call = std::vector<std::string>{ "org.example.Call=*" };
    overrides.system.talk = std::vector<std::string>{ "org.example.CliSysTalk" };
    overrides.system.denyTalk = std::vector<std::string>{ "org.example.SysTalk" };

    auto resolvedResult =
      resolveDBusPolicy("", appPermissions, extensionPermissions, runtimeConfig, overrides);
    ASSERT_TRUE(resolvedResult) << resolvedResult.error().message();
    const auto &resolved = *resolvedResult;

    EXPECT_TRUE(resolved.session.enabled);
    EXPECT_FALSE(resolved.session.strict);
    EXPECT_FALSE(resolved.session.filter);
    EXPECT_TRUE(resolved.session.verbose);
    EXPECT_EQ(resolved.session.address, "unix:path=/runtime/bus");
    EXPECT_EQ(resolved.session.see, (std::vector<std::string>{ "org.example.CliSee" }));
    EXPECT_EQ(resolved.session.talk,
              (std::vector<std::string>{ "org.example.Talk", "org.example.Ext" }));
    EXPECT_EQ(resolved.session.own,
              (std::vector<std::string>{ "org.example.Own", "org.example.RuntimeOwn" }));
    EXPECT_EQ(resolved.session.call, (std::vector<std::string>{ "org.example.Call=*" }));
    EXPECT_EQ(resolved.session.extraArgs, (std::vector<std::string>{ "--sloppy-names" }));

    EXPECT_TRUE(resolved.system.enabled);
    EXPECT_TRUE(resolved.system.strict);
    EXPECT_TRUE(resolved.system.filter);
    EXPECT_FALSE(resolved.system.verbose);
    EXPECT_EQ(resolved.system.talk, (std::vector<std::string>{ "org.example.CliSysTalk" }));
    EXPECT_EQ(resolved.system.call, (std::vector<std::string>{ "org.example.SysCall=*" }));
    EXPECT_EQ(resolved.system.extraArgs, (std::vector<std::string>{ "--system-extra" }));
}

TEST(DBusPolicyTest, DenyRemovesExactEntriesAndKeepsWildcardGrants)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->talk = std::vector<std::string>{ "org.example.Exact", "org.example.*" };

    DBusPolicyOverrides overrides;
    overrides.session.denyTalk = std::vector<std::string>{ "org.example.Exact", "org.example.Sub" };

    auto resolvedResult =
      resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    ASSERT_TRUE(resolvedResult) << resolvedResult.error().message();
    const auto &resolved = *resolvedResult;

    EXPECT_EQ(resolved.session.talk, (std::vector<std::string>{ "org.example.*" }));
    EXPECT_TRUE(resolved.system.talk.empty());
}

TEST(DBusPolicyTest, DisabledBusesSkipPolicyMerge)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->talk = std::vector<std::string>{ "org.example.Talk" };
    permissions.system = ApplicationDBusPolicy{};
    permissions.system->talk = std::vector<std::string>{ "org.example.SysTalk" };

    auto runtimeConfig = makeProxyRuntimeConfig(true, true);
    runtimeConfig.dbus->session->address = "unix:path=/disabled-session";
    runtimeConfig.dbus->system->address = "unix:path=/disabled-system";

    DBusPolicyOverrides overrides;
    overrides.sessionEnabled = false;
    overrides.systemEnabled = false;
    overrides.session.see = std::vector<std::string>{ "org.example.CliSee" };

    auto resolvedResult = resolveDBusPolicy("org.example.App",
                                            permissions,
                                            {},
                                            runtimeConfig,
                                            overrides);
    ASSERT_TRUE(resolvedResult) << resolvedResult.error().message();
    const auto &resolved = *resolvedResult;

    EXPECT_FALSE(resolved.session.enabled);
    EXPECT_FALSE(resolved.system.enabled);
    EXPECT_TRUE(resolved.session.talk.empty());
    EXPECT_TRUE(resolved.session.see.empty());
    EXPECT_TRUE(resolved.session.address.empty());
    EXPECT_TRUE(resolved.system.talk.empty());
    EXPECT_TRUE(resolved.system.address.empty());
}

TEST(DBusPolicyTest, ValidatesApplicationPermissions)
{
    EXPECT_TRUE(validateApplicationDBusPermissions(std::nullopt));
    EXPECT_TRUE(validateApplicationDBusPermissions(ApplicationDBusPermissions{}));

    ApplicationDBusPermissions valid;
    valid.session = ApplicationDBusPolicy{};
    valid.session->see = std::vector<std::string>{ "org.example.*", "org.freedesktop.portal.*" };
    valid.session->talk = std::vector<std::string>{ "*" };
    valid.session->own = std::vector<std::string>{ "org.example.App" };
    valid.session->call = std::vector<std::string>{ "org.example.App=*" };
    valid.session->broadcast =
      std::vector<std::string>{ "org.example.App=org.example.Signal@/org/example" };
    EXPECT_TRUE(validateApplicationDBusPermissions(valid));

    auto invalidWith = [](std::optional<ApplicationDBusPolicy> policy) {
        ApplicationDBusPermissions permissions;
        permissions.session = std::move(policy);
        return validateApplicationDBusPermissions(permissions);
    };

    auto invalidWithField = [&invalidWith](auto setField) {
        ApplicationDBusPolicy policy;
        setField(policy);
        return invalidWith(std::move(policy));
    };

    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.see = std::vector<std::string>{ "" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.talk = std::vector<std::string>{ "bad name" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.own = std::vector<std::string>{ "bad\tname" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.talk = std::vector<std::string>{ "bad\x1fname" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.call = std::vector<std::string>{ "noequal" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.call = std::vector<std::string>{ "=rule" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.call = std::vector<std::string>{ "name=" };
    }));
    EXPECT_FALSE(invalidWithField([](ApplicationDBusPolicy &policy) {
        policy.broadcast = std::vector<std::string>{ "name=rule with space" };
    }));

    ApplicationDBusPermissions invalidSystem;
    invalidSystem.system = ApplicationDBusPolicy{};
    invalidSystem.system->see = std::vector<std::string>{ "bad\nname" };
    EXPECT_FALSE(validateApplicationDBusPermissions(invalidSystem));
}

TEST(DBusPolicyTest, HasAnyAndMergePermissions)
{
    EXPECT_FALSE(hasAnyDBusPermission(std::nullopt));
    EXPECT_FALSE(hasAnyDBusPermission(ApplicationDBusPermissions{}));

    ApplicationDBusPermissions emptyPolicy;
    emptyPolicy.session = ApplicationDBusPolicy{};
    emptyPolicy.session->talk = std::vector<std::string>{};
    EXPECT_FALSE(hasAnyDBusPermission(emptyPolicy));

    ApplicationDBusPermissions dst;
    dst.session = ApplicationDBusPolicy{};
    dst.session->talk = std::vector<std::string>{ "org.example.A" };

    ApplicationDBusPermissions src;
    src.session = ApplicationDBusPolicy{};
    src.session->talk = std::vector<std::string>{ "org.example.A", "org.example.B" };
    src.system = ApplicationDBusPolicy{};
    src.system->see = std::vector<std::string>{ "org.example.Seen" };

    mergeDBusPermissions(dst, src);

    ASSERT_TRUE(dst.session);
    EXPECT_EQ(dst.session->talk, (std::vector<std::string>{ "org.example.A", "org.example.B" }));
    ASSERT_TRUE(dst.system);
    EXPECT_EQ(dst.system->see, (std::vector<std::string>{ "org.example.Seen" }));
    EXPECT_TRUE(hasAnyDBusPermission(dst));
}

TEST(DBusPolicyTest, ComputesAddedPermissions)
{
    EXPECT_FALSE(computeAddedDBusPermissions(std::nullopt, std::nullopt));

    ApplicationDBusPermissions emptyNew;
    emptyNew.session = ApplicationDBusPolicy{};
    EXPECT_FALSE(computeAddedDBusPermissions(std::nullopt, emptyNew));

    ApplicationDBusPermissions firstInstall;
    firstInstall.session = ApplicationDBusPolicy{};
    firstInstall.session->talk = std::vector<std::string>{ "org.example.A", "org.example.A" };
    auto added = computeAddedDBusPermissions(std::nullopt, firstInstall);
    ASSERT_TRUE(added);
    ASSERT_TRUE(added->session);
    EXPECT_EQ(added->session->talk, (std::vector<std::string>{ "org.example.A" }));
    EXPECT_FALSE(added->system);

    ApplicationDBusPermissions oldPermissions;
    oldPermissions.session = ApplicationDBusPolicy{};
    oldPermissions.session->talk = std::vector<std::string>{ "org.example.A", "org.example.B" };

    ApplicationDBusPermissions upgraded;
    upgraded.session = ApplicationDBusPolicy{};
    upgraded.session->talk = std::vector<std::string>{ "org.example.B", "org.example.C" };
    upgraded.system = ApplicationDBusPolicy{};
    upgraded.system->own = std::vector<std::string>{ "org.example.Own" };

    added = computeAddedDBusPermissions(oldPermissions, upgraded);
    ASSERT_TRUE(added);
    ASSERT_TRUE(added->session);
    EXPECT_EQ(added->session->talk, (std::vector<std::string>{ "org.example.C" }));
    ASSERT_TRUE(added->system);
    EXPECT_EQ(added->system->own, (std::vector<std::string>{ "org.example.Own" }));

    ApplicationDBusPermissions reduced;
    reduced.session = ApplicationDBusPolicy{};
    reduced.session->talk = std::vector<std::string>{ "org.example.B" };
    EXPECT_FALSE(computeAddedDBusPermissions(oldPermissions, reduced));
}

TEST(DBusPolicyTest, ResolveRejectsInvalidRuntimeConfig)
{
    RuntimeConfigure runtimeConfig;
    runtimeConfig.dbus = DBusProxyConfig{};
    runtimeConfig.dbus->session = DBusProxyPolicy{};
    runtimeConfig.dbus->session->enabled = true;
    runtimeConfig.dbus->session->call = std::vector<std::string>{ "noequal" };

    auto resolved = resolveDBusPolicy("org.example.App", std::nullopt, {}, runtimeConfig, {});
    EXPECT_FALSE(resolved);
}

TEST(DBusPolicyTest, CliVerboseOverridesRuntimeConfig)
{
    RuntimeConfigure runtimeConfig;
    runtimeConfig.dbus = DBusProxyConfig{};
    runtimeConfig.dbus->session = DBusProxyPolicy{};
    runtimeConfig.dbus->session->enabled = true;
    runtimeConfig.dbus->session->verbose = false;
    runtimeConfig.dbus->system = DBusProxyPolicy{};
    runtimeConfig.dbus->system->enabled = true;
    runtimeConfig.dbus->system->verbose = false;

    DBusPolicyOverrides overrides;
    overrides.session.verbose = true;
    overrides.system.verbose = true;

    auto result =
      resolveDBusPolicy("org.example.App", std::nullopt, {}, runtimeConfig, overrides);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE((*result).session.verbose);
    EXPECT_TRUE((*result).system.verbose);

    runtimeConfig.dbus->session->verbose = true;
    runtimeConfig.dbus->system->verbose = true;
    overrides.session.verbose = false;
    overrides.system.verbose = false;

    auto disabled =
      resolveDBusPolicy("org.example.App", std::nullopt, {}, runtimeConfig, overrides);
    ASSERT_TRUE(disabled) << disabled.error().message();
    EXPECT_FALSE((*disabled).session.verbose);
    EXPECT_FALSE((*disabled).system.verbose);
}

TEST(DBusPolicyTest, ResolveRejectsInvalidCliOverrides)
{
    auto runtimeConfig = makeProxyRuntimeConfig(true, true);

    DBusPolicyOverrides overrides;
    overrides.session.talk = std::vector<std::string>{ "bad name" };

    auto resolved =
      resolveDBusPolicy("org.example.App", std::nullopt, {}, runtimeConfig, overrides);
    EXPECT_FALSE(resolved);

    DBusPolicyOverrides invalidDeny;
    invalidDeny.system.denyCall = std::vector<std::string>{ "noequal" };
    auto rejected =
      resolveDBusPolicy("org.example.App", std::nullopt, {}, runtimeConfig, invalidDeny);
    EXPECT_FALSE(rejected);
}

TEST(DBusPolicyTest, ResolveRejectsInvalidApplicationPermissions)
{
    ApplicationDBusPermissions invalidApp;
    invalidApp.session = ApplicationDBusPolicy{};
    invalidApp.session->talk = std::vector<std::string>{ "bad name" };

    auto resolved = resolveDBusPolicy("org.example.App",
                                      invalidApp,
                                      {},
                                      makeProxyRuntimeConfig(true, false),
                                      {});
    ASSERT_FALSE(resolved);
    EXPECT_THAT(resolved.error().message(), ::testing::HasSubstr("D-Bus permissions"));

    ApplicationDBusPermissions invalidExtension;
    invalidExtension.system = ApplicationDBusPolicy{};
    invalidExtension.system->call = std::vector<std::string>{ "noequal" };

    std::vector<ApplicationDBusPermissions> extensions{ invalidExtension };
    auto resolvedExtension = resolveDBusPolicy("org.example.App",
                                              std::nullopt,
                                              extensions,
                                              makeProxyRuntimeConfig(false, true),
                                              {});
    ASSERT_FALSE(resolvedExtension);
    EXPECT_THAT(resolvedExtension.error().message(), ::testing::HasSubstr("D-Bus permissions"));
}

TEST(DBusPolicyTest, DenyBaseNameRemovesWildcardNamespaceGrant)
{
    DBusPolicyOverrides overrides;
    overrides.session.denyTalk = std::vector<std::string>{ "org.example.App" };

    auto result = resolveDBusPolicy("org.example.App",
                                    std::nullopt,
                                    {},
                                    makeProxyRuntimeConfig(true, false),
                                    overrides);
    ASSERT_TRUE(result) << result.error().message();
    const auto &resolved = *result;

    EXPECT_THAT(resolved.session.talk, ::testing::Not(::testing::Contains("org.example.App")));
    EXPECT_THAT(resolved.session.talk, ::testing::Not(::testing::Contains("org.example.App.*")));
    EXPECT_EQ(resolved.session.talk, (std::vector<std::string>{ "org.freedesktop.portal.*" }));

    EXPECT_THAT(resolved.session.own, ::testing::Contains("org.example.App"));
    EXPECT_THAT(resolved.session.own, ::testing::Contains("org.example.App.*"));
}

TEST(DBusPolicyTest, WildcardDenyBaseNameRemovesExactGrant)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->talk = std::vector<std::string>{ "org.example.App" };

    DBusPolicyOverrides overrides;
    overrides.session.denyTalk = std::vector<std::string>{ "org.example.App.*" };

    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    ASSERT_TRUE(result) << result.error().message();
    const auto &resolved = *result;

    EXPECT_TRUE(resolved.session.talk.empty());
}

TEST(DBusPolicyTest, DenyCallRemovesOnlyExactRuleMatches)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->call = std::vector<std::string>{
        "org.example.*=*",
        "org.example.App=org.example.Interface.Method@/org/example",
        "org.example.App=org.example.Interface.Other@/org/example",
    };

    DBusPolicyOverrides overrides;
    overrides.session.denyCall = std::vector<std::string>{
        "org.example=org.example.Interface.Method@/org/example",
        "org.example.App=org.example.Interface.Method@/org/example",
    };

    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.call,
              (std::vector<std::string>{
                "org.example.*=*",
                "org.example.App=org.example.Interface.Other@/org/example",
              }));
}

TEST(DBusPolicyTest, DenyCallDoesNotRemoveBaseRuleGrant)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->call = std::vector<std::string>{ "org.example=*" };

    DBusPolicyOverrides overrides;
    overrides.session.denyCall = std::vector<std::string>{ "org.example.*=*" };

    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.call, (std::vector<std::string>{ "org.example=*" }));
}

TEST(DBusPolicyTest, DenyBroadcastRemovesOnlyExactRuleMatches)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->broadcast = std::vector<std::string>{
        "org.example.*=*",
        "org.example.App=org.example.Interface.Signal@/org/example",
        "org.example.App=org.example.Interface.Other@/org/example",
    };

    DBusPolicyOverrides overrides;
    overrides.session.denyBroadcast = std::vector<std::string>{
        "org.example=org.example.Interface.Signal@/org/example",
        "org.example.App=org.example.Interface.Signal@/org/example",
    };

    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.broadcast,
              (std::vector<std::string>{
                "org.example.*=*",
                "org.example.App=org.example.Interface.Other@/org/example",
              }));
}

TEST(DBusPolicyTest, DenyCallRemovesExactRuleAndWarnsAboutRemainingWildcardGrant)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->call = std::vector<std::string>{
        "org.example.*=*",
        "org.example.App=org.example.Interface.Method@/org/example",
    };

    DBusPolicyOverrides overrides;
    overrides.session.denyCall = std::vector<std::string>{
        "org.example.App=org.example.Interface.Method@/org/example",
    };

    testing::internal::CaptureStderr();
    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    const auto diagnostics = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.call, (std::vector<std::string>{ "org.example.*=*" }));
    EXPECT_THAT(diagnostics,
                ::testing::HasSubstr("rule deny "
                                     "'org.example.App=org.example.Interface.Method@/org/example' "
                                     "only removes exact NAME=RULE matches; keeping overlapping "
                                     "grant 'org.example.*=*'"));
}

TEST(DBusPolicyTest, DenyBroadcastRemovesExactRuleAndWarnsAboutRemainingWildcardGrant)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->broadcast = std::vector<std::string>{
        "org.example.*=*",
        "org.example.App=org.example.Interface.Signal@/org/example",
    };

    DBusPolicyOverrides overrides;
    overrides.session.denyBroadcast = std::vector<std::string>{
        "org.example.App=org.example.Interface.Signal@/org/example",
    };

    testing::internal::CaptureStderr();
    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    const auto diagnostics = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.broadcast, (std::vector<std::string>{ "org.example.*=*" }));
    EXPECT_THAT(diagnostics,
                ::testing::HasSubstr("rule deny "
                                     "'org.example.App=org.example.Interface.Signal@/org/example'"
                                     " only removes exact NAME=RULE matches; keeping overlapping "
                                     "grant 'org.example.*=*'"));
}

TEST(DBusPolicyTest, DenyCallKeepsSameNameDifferentRuleGrantAndWarns)
{
    ApplicationDBusPermissions permissions;
    permissions.session = ApplicationDBusPolicy{};
    permissions.session->call = std::vector<std::string>{
        "org.example.App=org.example.Interface.MethodA@/org/example",
    };

    DBusPolicyOverrides overrides;
    overrides.session.denyCall = std::vector<std::string>{
        "org.example.App=org.example.Interface.MethodB@/org/example",
    };

    testing::internal::CaptureStderr();
    auto result = resolveDBusPolicy("", permissions, {}, makeProxyRuntimeConfig(true, false), overrides);
    const auto diagnostics = testing::internal::GetCapturedStderr();
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ((*result).session.call,
              (std::vector<std::string>{
                "org.example.App=org.example.Interface.MethodA@/org/example",
              }));
    EXPECT_THAT(
      diagnostics,
      ::testing::HasSubstr(
        "rule deny 'org.example.App=org.example.Interface.MethodB@/org/example' only removes "
        "exact NAME=RULE matches; keeping overlapping grant "
        "'org.example.App=org.example.Interface.MethodA@/org/example'"));
}
