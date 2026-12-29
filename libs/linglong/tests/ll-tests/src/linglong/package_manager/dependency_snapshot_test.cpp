// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "linglong/package_manager/dependency_snapshot.h"
#include "linglong/repo/ostree_repo.h"

namespace linglong::service {
namespace {

repo::LayerItem layer(const std::string &id,
                      const std::string &kind,
                      const std::string &version = "1.0.0")
{
    return { .info = { .arch = { "x86_64" },
                       .channel = "main",
                       .id = id,
                       .kind = kind,
                       .packageInfoV2Module = "binary",
                       .version = version },
             .state = repo::LayerState::Ready };
}

TEST(DependencySnapshotTest, ExtensionsFollowOwnersInsideAndOutsideTheCleanupScope)
{
    const auto extension = layer("org.example.extension", "extension");
    const auto extRef = package::Reference::fromPackageInfo(extension.info).value();
    for (const auto &kind : { "base", "runtime" }) {
        SCOPED_TRACE(kind);
        auto owner = layer("org.example.owner", kind);
        owner.info.extensions =
          std::vector<api::types::v1::ExtensionDefine>{ { .directory = "/opt/extension",
                                                          .name = extension.info.id } };
        const auto ownerRef = package::Reference::fromPackageInfo(owner.info).value();
        const DependencySnapshot::DependencySet candidates{ ownerRef, extRef };
        EXPECT_TRUE(
          DependencySnapshot::unusedDependencies({ owner, extension }, { extRef }).empty());
        EXPECT_THAT(DependencySnapshot::unusedDependencies({ owner, extension }, candidates),
                    testing::UnorderedElementsAre(ownerRef, extRef));

        auto app = layer("org.example.app", "app");
        if (owner.info.kind == "base") {
            app.info.base = owner.info.id;
        } else {
            app.info.runtime = owner.info.id;
        }
        EXPECT_TRUE(
          DependencySnapshot::unusedDependencies({ owner, extension, app }, candidates).empty());

        // The app selects the newer version, which does not declare the extension.
        auto newer = layer(owner.info.id, kind, "2.0.0");
        const repo::LayerView layers{ newer, owner, extension, app };
        EXPECT_THAT(DependencySnapshot::unusedDependencies(layers, candidates),
                    testing::UnorderedElementsAre(ownerRef, extRef));

        // Cleanup scope is per reference, even when both versions have the same ID.
        const auto newerRef = package::Reference::fromPackageInfo(newer.info).value();
        EXPECT_TRUE(DependencySnapshot::unusedDependencies(layers, { newerRef, extRef }).empty());
    }
}

TEST(DependencySnapshotTest, IncomingRuntimeOnlyDisplacesPreviouslySelectedVersionAndItsExtension)
{
    auto app = layer("org.example.app", "app");
    const auto oldest = layer("org.example.runtime", "runtime", "1.0.0");
    auto old = layer(oldest.info.id, "runtime", "2.0.0");
    const auto next = layer(old.info.id, "runtime", "3.0.0");
    const auto extension = layer("org.example.extension", "extension");
    old.info.extensions =
      std::vector<api::types::v1::ExtensionDefine>{ { .directory = "/opt/extension",
                                                      .name = extension.info.id } };
    app.info.runtime = old.info.id;
    const auto oldRef = package::Reference::fromPackageInfo(old.info).value();
    const auto extRef = package::Reference::fromPackageInfo(extension.info).value();
    const repo::LayerView before{ old, oldest, extension, app };
    const auto candidates = DependencySnapshot::dependenciesOf(before);
    ASSERT_THAT(candidates, testing::UnorderedElementsAre(oldRef, extRef));
    auto after = before;
    after.insert(after.begin(), next);
    EXPECT_THAT(DependencySnapshot::unusedDependencies(after, candidates),
                testing::UnorderedElementsAre(oldRef, extRef));

    auto pinned = layer("org.example.pinned", "app");
    pinned.info.runtime = oldRef.toString();
    after.push_back(pinned);
    EXPECT_TRUE(DependencySnapshot::unusedDependencies(after, candidates).empty());

    after = before;
    after.insert(after.begin(), next);
    after.front().info.channel = "beta";
    EXPECT_TRUE(DependencySnapshot::unusedDependencies(after, candidates).empty());
    after.front() = next;
    after.front().info.arch = { "arm64" };
    EXPECT_TRUE(DependencySnapshot::unusedDependencies(after, candidates).empty());

    const auto downgrade = DependencySnapshot::dependenciesOf({ old, extension, app });
    EXPECT_TRUE(DependencySnapshot::unusedDependencies(before, downgrade).empty());
}

TEST(DependencySnapshotTest, SameVersionOverwriteDropsOnlyTheRemovedExtension)
{
    auto runtime = layer("org.example.runtime", "runtime");
    const auto old = layer("org.example.old", "extension");
    const auto next = layer("org.example.next", "extension");
    const auto idle = layer("org.example.idle", "extension");
    runtime.info.extensions =
      std::vector<api::types::v1::ExtensionDefine>{ { .directory = "/opt/ext",
                                                      .name = old.info.id } };
    const auto before = DependencySnapshot::dependenciesOf({ runtime, old, idle });
    runtime.info.extensions->front().name = next.info.id;
    const repo::LayerView after{ runtime, old, next, idle };
    EXPECT_THAT(
      DependencySnapshot::unusedDependencies(after, before),
      testing::UnorderedElementsAre(package::Reference::fromPackageInfo(old.info).value()));
    EXPECT_TRUE(
      DependencySnapshot::unusedDependencies(after, DependencySnapshot::dependenciesOf(after))
        .empty());
}

TEST(DependencySnapshotTest, IncomingExtensionOnlyDisplacesSelectedExtensions)
{
    auto app = layer("org.example.app", "app");
    auto base = layer("org.example.base", "base");
    app.info.base = base.info.id;
    const auto old = layer("org.example.ext", "extension");
    const auto next = layer(old.info.id, "extension", "2.0.0");
    const auto unrelated = layer("org.example.other", "extension");
    const auto oldRef = package::Reference::fromPackageInfo(old.info).value();
    const auto baseRef = package::Reference::fromPackageInfo(base.info).value();
    const auto otherRef = package::Reference::fromPackageInfo(unrelated.info).value();
    for (auto *owner : { &app, &base }) {
        owner->info.extensions = std::vector<api::types::v1::ExtensionDefine>{
            { .directory = "/opt/extension", .name = old.info.id },
            { .directory = "/opt/other", .name = unrelated.info.id }
        };
        const auto candidates = DependencySnapshot::dependenciesOf({ app, base, old, unrelated });
        ASSERT_THAT(candidates, testing::UnorderedElementsAre(baseRef, oldRef, otherRef));
        EXPECT_THAT(
          DependencySnapshot::unusedDependencies({ next, app, base, old, unrelated }, candidates),
          testing::UnorderedElementsAre(oldRef));
        owner->info.extensions.reset();
    }
}

TEST(DependencySnapshotTest, IncomingExtensionTracksStandaloneBasesAndRuntimes)
{
    const auto old = layer("org.example.ext", "extension");
    const auto older = layer(old.info.id, "extension", "0.9.0");
    const auto next = layer(old.info.id, "extension", "2.0.0");
    const auto other = layer("org.example.other", "extension");
    const auto oldRef = package::Reference::fromPackageInfo(old.info).value();
    const auto otherRef = package::Reference::fromPackageInfo(other.info).value();
    for (const auto *kind : { "base", "runtime" }) {
        SCOPED_TRACE(kind);
        auto owner = layer("org.example.owner", kind);
        owner.info.extensions = std::vector<api::types::v1::ExtensionDefine>{
            { .directory = "/opt/ext", .name = old.info.id },
            { .directory = "/opt/other", .name = other.info.id }
        };
        const auto candidates = DependencySnapshot::dependenciesOf({ owner, old, older, other });
        EXPECT_THAT(candidates, testing::UnorderedElementsAre(oldRef, otherRef));

        repo::LayerView after{ next, owner, old, older, other };
        EXPECT_THAT(DependencySnapshot::unusedDependencies(after, candidates),
                    testing::UnorderedElementsAre(oldRef));

        // Another standalone owner still selects the old version.
        auto pinned = layer("org.example.pinned", kind);
        pinned.info.extensions = std::vector<api::types::v1::ExtensionDefine>{
            { .directory = "/opt/ext", .name = old.info.id, .version = old.info.version }
        };
        after.push_back(pinned);
        EXPECT_TRUE(DependencySnapshot::unusedDependencies(after, candidates).empty());
    }
}

TEST(DependencySnapshotTest, OnlyExplicitPruneExcludesNonDefaultApplications)
{
    const auto runtime = layer("org.example.runtime", "runtime");
    const auto ref = package::Reference::fromPackageInfo(runtime.info).value();
    auto old = layer("org.example.app", "app");
    old.info.runtime = runtime.info.id;
    const auto current = layer(old.info.id, "app", "2.0.0");
    const repo::LayerView layers{ current, old, runtime };
    const auto candidates = DependencySnapshot::dependenciesOf(layers);
    ASSERT_THAT(candidates, testing::UnorderedElementsAre(ref));
    EXPECT_TRUE(DependencySnapshot::unusedDependencies(layers, candidates).empty());
    EXPECT_TRUE(
      DependencySnapshot::dependenciesOf(layers, repo::selectDefaultApps(layers)).empty());
}

} // namespace
} // namespace linglong::service
