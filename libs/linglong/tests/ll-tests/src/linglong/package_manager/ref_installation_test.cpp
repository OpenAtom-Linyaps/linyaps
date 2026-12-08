/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/layer_query_matchers.h"
#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/ref_installation.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/repo/remote_packages.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <nlohmann/json.hpp>

#include <QCoreApplication>
#include <QMetaMethod>

#include <chrono>
#include <initializer_list>
#include <set>
#include <thread>

namespace {

using namespace linglong;
using repo::LocalResolvePolicy;
using ::testing::_;
using ::testing::AllOf;
using ::testing::Field;
using ::testing::Return;

const auto mainChannel = Field(&package::FuzzyReference::channel, std::string("main"));

class MockPackageManager : public service::PackageManager
{
public:
    MockPackageManager(std::unique_ptr<repo::OSTreeRepo> repo,
                       std::unique_ptr<runtime::ContainerBuilder> builder,
                       QObject *parent)
        : service::PackageManager(std::move(repo), std::move(builder), parent)
    {
    }

    MOCK_METHOD(utils::error::Result<void>,
                publishRef,
                (const package::Reference &ref, const repo::LayerView &view),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<bool>,
                uninstallRef,
                (const package::Reference &ref),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<bool>,
                cleanupOtherAppVersions,
                (const package::Reference &ref),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<std::optional<package::ReferenceWithRepo>>,
                needToInstall,
                (const std::string &refStr, const package::Architecture &),
                (override));

    MOCK_METHOD(utils::error::Result<void>,
                pruneUnusedDependencies,
                (const DependencySet &),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                executePostInstallHooks,
                (const package::Reference &ref, const std::string &module),
                (override, noexcept));
};

class MockRepo : public repo::OSTreeRepo
{
public:
    MOCK_METHOD(utils::error::Result<void>,
                prepareModules,
                (service::Task & task,
                 const package::Reference &ref,
                 const std::vector<std::string> &modules,
                 const repo::ModuleSources &,
                 repo::LayerView *,
                 repo::AppVersionPolicy),
                (override, noexcept));

    MOCK_METHOD(repo::LayerView,
                getDefaultView,
                (const package::Reference &ref),
                (override, const, noexcept));

    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<package::Reference>,
                resolveLocal,
                (const package::FuzzyReference &fuzzyRef, LocalResolvePolicy),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));

    MOCK_METHOD(std::vector<std::string>,
                getModuleList,
                (const package::Reference &ref),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RemotePackages>,
                matchRemoteByPriority,
                (const package::FuzzyReference &fuzzyRef,
                 const std::optional<api::types::v1::Repo> &repo),
                (override, const, noexcept));

    utils::error::Result<repo::RemotePackages> matchRemoteReferenceByPriority(
      const package::Reference &ref,
      const std::optional<api::types::v1::Repo> &remote) const noexcept override
    {
        LINGLONG_TRACE("match an exact test reference");
        auto fuzzy = package::FuzzyReference::parse(ref.toString());
        if (!fuzzy) {
            return LINGLONG_ERR(fuzzy);
        }
        return matchRemoteByPriority(*fuzzy, remote);
    }

    MOCK_METHOD(std::vector<repo::LayerItem>,
                queryLayers,
                (const repo::LayerQuery &query),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefMetaData>,
                fetchRefMetaData,
                (const package::ReferenceWithRepo &ref, const std::string &module, bool fetchInfo),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefStatistics>,
                getRefStatistics,
                (const repo::RefMetaData &meta),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<void>, prune, (), (override));
};

class RefInstallationTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        auto repoOwner = std::make_unique<MockRepo>(tempDir->path());
        repo = repoOwner.get();
        cli = ocppi::cli::crun::Crun::New(tempDir->path()).value();
        auto containerBuilderOwner = std::make_unique<runtime::ContainerBuilder>(*cli);
        containerBuilder = containerBuilderOwner.get();
        pm = std::make_unique<MockPackageManager>(std::move(repoOwner),
                                                  std::move(containerBuilderOwner),
                                                  nullptr);
        ON_CALL(*pm, uninstallRef(_)).WillByDefault([](const auto &) {
            return utils::error::Result<bool>{ true };
        });
        ON_CALL(*repo, getLayerItem(_, _))
          .WillByDefault([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("query uninstalled test layer");
              return LINGLONG_ERR("not installed");
          });
        EXPECT_CALL(*pm, executePostInstallHooks(_, _))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &, const auto &) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &) {
              return utils::error::Result<bool>{ false };
          });
    }

    void TearDown() override
    {
        pm.reset();
        cli.reset();
        tempDir.reset();
    }

    static repo::LayerView readyView(const package::Reference &ref,
                                     std::initializer_list<std::string> modules)
    {
        repo::LayerView view;
        for (const auto &module : modules) {
            api::types::v1::PackageInfoV2 info{
                .arch = { ref.arch.toString() },
                .channel = ref.channel,
                .id = ref.id,
                .kind = "app",
                .packageInfoV2Module = module,
                .version = ref.version.toString(),
            };
            view.push_back({ .commit = ref.toString() + "/" + module,
                             .info = std::move(info),
                             .state = repo::LayerState::Ready });
        }
        return view;
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<MockPackageManager> pm;
};

class DownloadTrackingTask : public service::PackageTask
{
public:
    DownloadTrackingTask()
        : PackageTask()
    {
    }

    bool monitorsDownloads() const
    {
        return isSignalConnected(
          QMetaMethod::fromSignal(&service::PackageTask::DataProgressChanged));
    }
};

TEST_F(RefInstallationTest, DoesNotAttachDownloadMonitorWhenPreparationFails)
{
    LINGLONG_TRACE("release download monitor on preparation failure");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    DownloadTrackingTask task;
    EXPECT_FALSE(task.monitorsDownloads());
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &, LocalResolvePolicy) -> utils::error::Result<package::Reference> {
          LINGLONG_TRACE("check monitor during preparation");
          EXPECT_FALSE(task.monitorsDownloads());
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(LINGLONG_ERR("remote unavailable")));

    EXPECT_FALSE(action->doAction(task));
    EXPECT_FALSE(task.monitorsDownloads());
}

TEST(PackageManagerPublicationTest, InstallRefPublishesThePreparedView)
{
    LINGLONG_TRACE("test prepared application view publication");
    TempDir tempDir;
    auto owner = std::make_unique<MockRepo>(tempDir.path());
    auto *repository = owner.get();
    MockPackageManager manager(std::move(owner), nullptr, nullptr);
    const auto newRef = package::Reference::parse("main:app/2.0.0/x86_64").value();
    const repo::LayerView view{ { .commit = "prepared", .state = repo::LayerState::Ready } };
    testing::InSequence sequence;
    EXPECT_CALL(*repository, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce([&](auto &,
                    const auto &,
                    const auto &,
                    const repo::ModuleSources &,
                    repo::LayerView *result,
                    repo::AppVersionPolicy) {
          *result = view;
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(
      manager,
      publishRef(newRef, testing::ElementsAre(Field(&repo::LayerItem::commit, "prepared"))))
      .WillOnce(Return(LINGLONG_ERR("publication failed")));
    EXPECT_CALL(manager, uninstallRef(_)).Times(0);

    service::PackageTask task;
    auto downloads = manager.createDownloadSession(task, {});
    auto switched = manager.installRef(task, newRef, { "binary" }, downloads);
    ASSERT_FALSE(switched);
    EXPECT_THAT(switched.error().message(), testing::HasSubstr("publication failed"));
}

TEST(PackageManagerPublicationTest, InstallRefDoesNotPublishWhenPreparationFails)
{
    LINGLONG_TRACE("failed preparation must not publish the target");
    TempDir tempDir;
    auto owner = std::make_unique<MockRepo>(tempDir.path());
    auto *repository = owner.get();
    MockPackageManager manager(std::move(owner), nullptr, nullptr);
    const auto ref = package::Reference::parse("main:app/1.0.0/x86_64").value();
    EXPECT_CALL(*repository, prepareModules(_, _, _, _, _, _))
      .WillOnce(Return(LINGLONG_ERR("preparation failed")));
    EXPECT_CALL(manager, publishRef(_, _)).Times(0);
    EXPECT_CALL(manager, uninstallRef(_)).Times(0);

    service::PackageTask task;
    auto downloads = manager.createDownloadSession(task, {});
    auto installed = manager.installRef(task, ref, { "binary" }, downloads);
    ASSERT_FALSE(installed);
    EXPECT_THAT(installed.error().message(), testing::HasSubstr("preparation failed"));
}

TEST(PackageManagerPublicationTest, InstallRefDoesNotPublishAfterCancellationDuringPreparation)
{
    TempDir tempDir;
    auto owner = std::make_unique<MockRepo>(tempDir.path());
    auto *repository = owner.get();
    MockPackageManager manager(std::move(owner), nullptr, nullptr);
    const auto ref = package::Reference::parse("main:app/1.0.0/x86_64").value();
    service::PackageTask task;
    task.setState(api::types::v1::State::Processing);

    EXPECT_CALL(*repository, prepareModules(_, ref, testing::ElementsAre("binary"), _, _, _))
      .WillOnce([&](auto &,
                    const auto &,
                    const auto &,
                    const auto &,
                    repo::LayerView *view,
                    repo::AppVersionPolicy) {
          *view = { { .commit = "prepared", .state = repo::LayerState::Ready } };
          task.Cancel();
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(manager, publishRef(_, _)).Times(0);

    auto downloads = manager.createDownloadSession(task, {});
    const auto installed = manager.installRef(task, ref, { "binary" }, downloads);
    ASSERT_FALSE(installed);
    EXPECT_EQ(installed.error().code(), static_cast<int>(utils::error::ErrorCode::Canceled));
}

TEST_F(RefInstallationTest, CleanupOtherAppVersionsDeduplicatesReferencesAndContinuesAfterFailure)
{
    LINGLONG_TRACE(
      "clean up inactive application versions independently of the replacement policy");
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    const auto previous = package::Reference::parse("stable:id/1.0.0/x86_64").value();
    const auto older = package::Reference::parse("testing:id/0.9.0/x86_64").value();
    auto current = readyView(target, { "binary" }).front();
    auto first = readyView(previous, { "binary" }).front();
    auto duplicate = first;
    duplicate.commit = "another-commit-of-the-same-reference";
    auto second = readyView(older, { "runtime" }).front();
    EXPECT_CALL(*repo, queryLayers(test::deletedLayers()))
      .WillOnce([&](const repo::LayerQuery &query) {
          EXPECT_EQ(query.filter()->id, target.id);
          EXPECT_FALSE(query.filter()->channel);
          EXPECT_EQ(query.filter()->architecture, target.arch.toString());
          EXPECT_FALSE(query.filter()->version);
          EXPECT_EQ(query.filter()->kind, "app");
          EXPECT_EQ(query.filter()->modules, (std::set<std::string>{ "binary", "runtime" }));
          return std::vector<repo::LayerItem>{ current, first, duplicate, second };
      });
    EXPECT_CALL(*pm, uninstallRef(target)).Times(0);
    testing::InSequence sequence;
    EXPECT_CALL(*pm, uninstallRef(previous))
      .WillOnce(Return(LINGLONG_ERR("cannot remove the first old version")));
    EXPECT_CALL(*pm, uninstallRef(older)).WillOnce(Return(utils::error::Result<bool>{ false }));

    auto cleaned = pm->service::PackageManager::cleanupOtherAppVersions(target);

    ASSERT_TRUE(cleaned) << cleaned.error().message();
    EXPECT_TRUE(*cleaned);
}

TEST_F(RefInstallationTest, CleanupOtherAppVersionsSkipsEmptyRetiredSet)
{
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    EXPECT_CALL(*repo, queryLayers(test::deletedLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);

    auto cleaned = pm->service::PackageManager::cleanupOtherAppVersions(target);

    ASSERT_TRUE(cleaned);
    EXPECT_FALSE(*cleaned);
}

TEST_F(RefInstallationTest, CleanupOtherAppVersionsDoesNotRemoveTheTarget)
{
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    EXPECT_CALL(*repo, queryLayers(test::deletedLayers()))
      .WillOnce(Return(readyView(target, { "binary" })));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);

    auto cleaned = pm->service::PackageManager::cleanupOtherAppVersions(target);

    ASSERT_TRUE(cleaned);
    EXPECT_FALSE(*cleaned);
}

TEST_F(RefInstallationTest, InstallApp)
{
    LINGLONG_TRACE("InstallApp");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("")));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(info).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, publishRef(package::Reference::fromPackageInfo(info).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(_, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InstallNoAppFound)
{
    LINGLONG_TRACE("InstallNoAppFound");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("")));

    repo::RemotePackages remote; // Empty remote packages
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    auto res = action->doAction(task);
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNotFoundFromRemote));
}

TEST_F(RefInstallationTest, ExactLocalReferenceWithoutMainModuleFailsBeforeRemoteLookup)
{
    LINGLONG_TRACE("a locally resolved reference must have a main module");

    const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(ref.toString()).value();
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(ref));
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("missing main module",
                              utils::error::ErrorCode::LayerCompatibilityError);
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::LayerCompatibilityError));
}

TEST_F(RefInstallationTest, UnqualifiedRequestsPassOmittedFieldsToBothResolvers)
{
    const auto request = package::FuzzyReference::parse("id").value();
    const auto unqualified =
      testing::Property(&package::FuzzyReference::toString, request.toString());
    EXPECT_CALL(*repo, resolveLocal(unqualified, LocalResolvePolicy::Requirement))
      .Times(2)
      .WillRepeatedly([](const auto &, LocalResolvePolicy) {
          LINGLONG_TRACE("only another channel is installed");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(unqualified, _))
      .WillOnce(Return(repo::RemotePackages{}));
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    for (const auto *module : { "binary", "develop" }) {
        auto action =
          service::RefInstallationAction::create(request, { module }, *pm, *repo, {}, std::nullopt);
        service::PackageTask task;
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        const auto expected = std::string(module) == "binary"
          ? utils::error::ErrorCode::AppInstallNotFoundFromRemote
          : utils::error::ErrorCode::AppInstallModuleRequireAppFirst;
        EXPECT_EQ(result.error().code(), static_cast<int>(expected));
    }
}

TEST_F(RefInstallationTest, ExtraModulesRequireRequestedChannelBeforeRemoteLookup)
{
    EXPECT_CALL(
      *repo,
      resolveLocal(AllOf(Field(&package::FuzzyReference::id, "id"),
                         Field(&package::FuzzyReference::channel, std::string("testing"))),
                   LocalResolvePolicy::Requirement))
      .Times(2)
      .WillRepeatedly([](const package::FuzzyReference &, LocalResolvePolicy) {
          LINGLONG_TRACE("not found");
          return LINGLONG_ERR("not found");
      });
    EXPECT_CALL(*repo, getLayerItem(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);

    for (const auto *request : { "testing:id", "testing:id/1.0.0" }) {
        SCOPED_TRACE(request);
        const auto fuzzy = package::FuzzyReference::parse(request).value();
        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { "develop" },
                                                             *pm,
                                                             *repo,
                                                             {},
                                                             std::nullopt);
        service::PackageTask task;
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
        EXPECT_THAT(result.error().message(), testing::HasSubstr("Ready main module"));
    }
}

TEST_F(RefInstallationTest, ExtraModulesRequireAReadyMainBeforeRemoteLookup)
{
    const auto local = package::Reference::parse("main:id/1.0.0/x86_64").value();
    auto pending = readyView(local, { "binary" }).front();
    pending.state = repo::LayerState::CheckingOut;
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(local));
    EXPECT_CALL(*repo, getLayerItem(local, "binary")).WillOnce(Return(pending));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(local, { "locale" })));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);

    const auto fuzzy = package::FuzzyReference::parse(local.toString()).value();
    auto action =
      service::RefInstallationAction::create(fuzzy, { "develop" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(RefInstallationTest, InstallExtraOnlyUsesMainChannelWhenUnspecified)
{
    LINGLONG_TRACE("install extra module without an explicit channel");

    auto fuzzy = package::FuzzyReference::parse("id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "develop" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/1.0.0/x86_64").value();
    EXPECT_CALL(
      *repo,
      resolveLocal(testing::Property(&package::FuzzyReference::toString, fuzzy.toString()),
                   LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_TRUE(repo::matchesRequirement(localRef, query));
          EXPECT_EQ(query.version, localRef.version.toString());
          return utils::error::Result<package::Reference>{ localRef };
      });

    api::types::v1::PackageInfoV2 infoBinary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .runtime = "runtime",
        .version = "1.0.0",
    };
    EXPECT_CALL(*repo, getLayerItem(localRef, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          return repo::LayerItem{ .info = infoBinary, .state = repo::LayerState::Ready };
      });
    EXPECT_CALL(*repo, getLayerItem(localRef, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("not installed");
      });

    api::types::v1::PackageInfoV2 infoDevelop{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = infoBinary, .state = repo::LayerState::Ready } }));

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ infoBinary, infoDevelop });

    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, publishRef(localRef, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InstallMultipleModules)
{
    LINGLONG_TRACE("InstallMultipleModules");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary", "develop" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("")));

    api::types::v1::PackageInfoV2 infoBinary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    api::types::v1::PackageInfoV2 infoDevelop{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ infoBinary, infoDevelop });

    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoBinary).dump() }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(_, "binary"))
      .Times(1)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(_, "develop"))
      .Times(1)
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm,
                publishRef(package::Reference::fromPackageInfo(infoBinary).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, PrimaryDeterminesTheInstalledVersionDespiteNewerExtraModules)
{
    LINGLONG_TRACE("resolve a remote installation through the primary module");
    const auto ref = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .channel = "main",
                                          .id = "id",
                                          .kind = "runtime",
                                          .packageInfoV2Module = "binary",
                                          .version = "2.0.0" };
    auto extra = binary;
    extra.packageInfoV2Module = "develop";
    extra.version = "3.0.0";
    repo::RemotePackages candidates;
    candidates.addPackages({ .name = "extras", .priority = 10 }, { extra });
    candidates.addPackages({ .name = "main", .priority = 10 }, { binary });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(Field(&package::ReferenceWithRepo::reference, ref), "binary", false))
      .WillOnce(Return(repo::RefMetaData{ "binary-commit" }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*repo, prepareModules(_, ref, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(utils::error::Result<void>{}));
    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse("main:id").value(),
                                             { "binary" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(RefInstallationTest, RequiredExtrasCannotComeFromAnotherVersion)
{
    LINGLONG_TRACE("required modules must match the primary's exact Reference");
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .channel = "main",
                                          .id = "id",
                                          .kind = "runtime",
                                          .packageInfoV2Module = "binary",
                                          .version = "2.0.0" };
    auto extra = binary;
    extra.packageInfoV2Module = "develop";
    extra.version = "3.0.0";
    repo::RemotePackages candidates;
    candidates.addPackages({ .name = "main", .priority = 10 }, { binary });
    candidates.addPackages({ .name = "extras", .priority = 10 }, { extra });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse("main:id").value(),
                                             { "binary", "develop" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(),
                testing::HasSubstr("requested module not found: develop"));
}

TEST_F(RefInstallationTest, OptionalModulesMissingRemotelyAreIgnored)
{
    LINGLONG_TRACE("optional modules missing from the selected group are skipped");
    const auto ref = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .channel = "main",
                                          .id = "id",
                                          .kind = "runtime",
                                          .packageInfoV2Module = "binary",
                                          .version = "2.0.0" };
    repo::RemotePackages candidates;
    candidates.addPackages({ .name = "main", .priority = 10 }, { binary });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(*repo, getLayerItem(ref, testing::_))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query uninstalled test layer");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(repo::LayerView{}));
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(Field(&package::ReferenceWithRepo::reference, ref), "binary", false))
      .WillOnce(Return(repo::RefMetaData{ "binary-commit" }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "lang_zh", _)).Times(0);
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillOnce([](const repo::RefMetaData &) -> utils::error::Result<repo::RefStatistics> {
          return repo::RefStatistics{};
      });
    EXPECT_CALL(*repo, prepareModules(_, ref, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(utils::error::Result<void>{}));
    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse("main:id").value(),
                                             { "binary" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt,
                                             { "lang_zh" });
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(RefInstallationTest, OptionalModulesAvailableRemotelyAreInstalled)
{
    LINGLONG_TRACE("optional modules present in the selected group are installed");
    const auto ref = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .channel = "main",
                                          .id = "id",
                                          .kind = "runtime",
                                          .packageInfoV2Module = "binary",
                                          .version = "2.0.0" };
    auto language = binary;
    language.packageInfoV2Module = "lang_zh";
    repo::RemotePackages candidates;
    candidates.addPackages({ .name = "main", .priority = 10 }, { binary, language });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(*repo, getLayerItem(ref, testing::_))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query uninstalled test layer");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(repo::LayerView{}));
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(Field(&package::ReferenceWithRepo::reference, ref), "binary", false))
      .WillOnce(Return(repo::RefMetaData{ "binary-commit" }));
    EXPECT_CALL(
      *repo,
      fetchRefMetaData(Field(&package::ReferenceWithRepo::reference, ref), "lang_zh", false))
      .WillOnce(Return(repo::RefMetaData{ "lang-commit" }));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .Times(2)
      .WillRepeatedly([](const repo::RefMetaData &) -> utils::error::Result<repo::RefStatistics> {
          return repo::RefStatistics{};
      });
    EXPECT_CALL(*repo, prepareModules(_, ref, testing::ElementsAre("binary", "lang_zh"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(utils::error::Result<void>{}));
    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse("main:id").value(),
                                             { "binary" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt,
                                             { "lang_zh" });
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(RefInstallationTest, ARemoteGroupWithoutPrimaryCannotInstallANewReference)
{
    LINGLONG_TRACE("a remote-only installation needs a primary in the selected group");
    api::types::v1::PackageInfoV2 extra{ .arch = { "x86_64" },
                                         .channel = "main",
                                         .id = "id",
                                         .kind = "runtime",
                                         .packageInfoV2Module = "develop",
                                         .version = "3.0.0" };
    repo::RemotePackages candidates;
    candidates.addPackages({ .name = "extras", .priority = 10 }, { extra });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse("main:id").value(),
                                             { "binary" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("no primary module"));
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNotFoundFromRemote));
}

TEST_F(RefInstallationTest, InstallationKeepsEachModulesSelectedRemoteThroughPreparation)
{
    LINGLONG_TRACE("preserve the selected source of each module");
    const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .base = "base",
                                          .channel = "main",
                                          .id = "id",
                                          .kind = "app",
                                          .packageInfoV2Module = "binary",
                                          .version = "1.0.0" };
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    const api::types::v1::Repo first{ .name = "first", .priority = 10 };
    const api::types::v1::Repo second{ .name = "second", .priority = 10 };
    repo::RemotePackages candidates;
    candidates.addPackages(first, { binary }).addPackages(second, { develop });

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .WillOnce(Return(std::move(candidates)));
    EXPECT_CALL(*repo,
                fetchRefMetaData(Field(&package::ReferenceWithRepo::repo,
                                       Field(&api::types::v1::Repo::name, "first")),
                                 "binary",
                                 true))
      .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(binary).dump() }));
    EXPECT_CALL(*repo,
                fetchRefMetaData(Field(&package::ReferenceWithRepo::repo,
                                       Field(&api::types::v1::Repo::name, "second")),
                                 "develop",
                                 false))
      .WillOnce(Return(repo::RefMetaData{ "develop" }));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillRepeatedly([](const auto &) -> utils::error::Result<repo::RefStatistics> {
          return repo::RefStatistics{};
      });
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    testing::Sequence completion;
    EXPECT_CALL(*repo, prepareModules(_, ref, testing::ElementsAre("binary", "develop"), _, _, _))
      .InSequence(completion)
      .WillOnce([](auto &,
                   const auto &,
                   const auto &,
                   const repo::ModuleSources &sources,
                   auto *,
                   repo::AppVersionPolicy) {
          EXPECT_EQ(sources.size(), 2);
          EXPECT_EQ(sources.at("binary").name, "first");
          EXPECT_EQ(sources.at("develop").name, "second");
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, publishRef(ref, _))
      .InSequence(completion)
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse(ref.toString()).value(),
                                             { "binary", "develop" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, GroupedDependenciesRunHooksAfterEachSuccessfulPublication)
{
    LINGLONG_TRACE("group duplicate dependencies and run hooks after activating each group");
    for (int scenario : { 0, 1, 2, 3, 4, 5 }) {
        SCOPED_TRACE(scenario);
        const bool dependencyReady = scenario == 1;
        const bool dependencyMissing = scenario == 3;
        const bool publicationSucceeds = scenario != 2;
        const bool targetPreparationSucceeds = scenario != 4;
        const bool targetPublicationSucceeds = scenario != 5;
        auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
        auto appRef = package::Reference::parse("main:id/1.0.0/x86_64").value();
        package::ReferenceWithRepo dependency{
            .repo = { .name = "repo" },
            .reference = package::Reference::parse("main:base/1.0.0/x86_64").value(),
        };
        api::types::v1::PackageInfoV2 info{
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .runtime = "main:base/1.0.0",
            .version = "1.0.0",
        };
        EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
          .WillOnce(Return(LINGLONG_ERR("not installed")));
        repo::RemotePackages remote;
        remote.addPackages({ .name = "repo" }, { info });
        EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
          .WillOnce(Return(std::move(remote)));
        EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
          .WillOnce(Return(std::vector<repo::LayerItem>{}));
        // Installing this app can change the base selected by an existing app.
        auto consumer =
          readyView(package::Reference::parse("main:consumer/1.0.0/x86_64").value(), { "binary" })
            .front();
        consumer.info.base = "base";
        const auto previous = package::Reference::parse("main:base/0.9.0/x86_64").value();
        auto oldBase = readyView(previous, { "binary" }).front();
        oldBase.info.kind = "base";
        if (dependencyReady) {
            EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
        } else {
            EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
              .WillOnce(Return(repo::LayerView{ consumer, oldBase }));
        }
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ "app", nlohmann::json(info).dump() }));
        EXPECT_CALL(*pm, needToInstall("base", _))
          .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ dependency }));
        EXPECT_CALL(*pm, needToInstall("main:base/1.0.0", appRef.arch))
          .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ dependency }));
        if (dependencyMissing) {
            EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
              .WillOnce(Return(repo::RefMetaData{ "dependency", {} }));
        } else {
            EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false)).Times(0);
        }
        EXPECT_CALL(*repo, getLayerItem(appRef, "binary"))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("query unavailable test module");
              return LINGLONG_ERR("not installed");
          });
        api::types::v1::PackageInfoV2 dependencyInfo{
            .arch = { dependency.reference.arch.toString() },
            .channel = dependency.reference.channel,
            .id = dependency.reference.id,
            .kind = "runtime",
            .packageInfoV2Module = "binary",
            .version = dependency.reference.version.toString(),
        };
        EXPECT_CALL(*repo, getLayerItem(dependency.reference, "binary"))
          .Times(testing::AnyNumber())
          .WillRepeatedly(
            [dependencyMissing,
             item = repo::LayerItem{ .info = dependencyInfo,
                                     .state = dependencyReady ? repo::LayerState::Ready
                                                              : repo::LayerState::CheckingOut }](
              const auto &,
              const auto &) -> utils::error::Result<repo::LayerItem> {
                LINGLONG_TRACE("query dependency content");
                if (dependencyMissing) {
                    return LINGLONG_ERR("not installed");
                }
                return item;
            });
        EXPECT_CALL(*repo, getRefStatistics(_))
          .Times(dependencyMissing ? 2 : 1)
          .WillRepeatedly([](const repo::RefMetaData &) {
              return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
          });

        testing::Sequence installAndHooks;
        EXPECT_CALL(
          *repo,
          prepareModules(_, dependency.reference, testing::ElementsAre("binary"), _, _, _))
          .Times(1)
          .InSequence(installAndHooks)
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*pm, publishRef(dependency.reference, testing::_))
          .Times(1)
          .InSequence(installAndHooks)
          .WillRepeatedly(
            [publicationSucceeds](const auto &,
                                  const repo::LayerView &) -> utils::error::Result<void> {
                LINGLONG_TRACE("publish installed dependency");
                if (!publicationSucceeds) {
                    return LINGLONG_ERR("dependency publication failed");
                }
                return LINGLONG_OK;
            });
        EXPECT_CALL(*pm, executePostInstallHooks(dependency.reference, "binary"))
          .Times(publicationSucceeds ? 1 : 0)
          .InSequence(installAndHooks);

        if (publicationSucceeds) {
            EXPECT_CALL(*repo, prepareModules(_, appRef, testing::ElementsAre("binary"), _, _, _))
              .InSequence(installAndHooks)
              .WillOnce([targetPreparationSucceeds](auto &&...) -> utils::error::Result<void> {
                  LINGLONG_TRACE("prepare target application");
                  if (!targetPreparationSucceeds) {
                      return LINGLONG_ERR("target preparation failed");
                  }
                  return LINGLONG_OK;
              });
        } else {
            EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _, _)).Times(0);
        }
        if (publicationSucceeds && targetPreparationSucceeds) {
            EXPECT_CALL(*pm, publishRef(appRef, testing::_))
              .InSequence(installAndHooks)
              .WillOnce([targetPublicationSucceeds](auto &&...) -> utils::error::Result<void> {
                  LINGLONG_TRACE("publish target application");
                  if (!targetPublicationSucceeds) {
                      return LINGLONG_ERR("target publication failed");
                  }
                  return LINGLONG_OK;
              });
        } else {
            EXPECT_CALL(*pm, publishRef(appRef, testing::_)).Times(0);
        }
        const bool installedTarget =
          publicationSucceeds && targetPreparationSucceeds && targetPublicationSucceeds;
        EXPECT_CALL(*pm, executePostInstallHooks(appRef, "binary"))
          .Times(installedTarget ? 1 : 0)
          .InSequence(installAndHooks);
        if (installedTarget && !dependencyReady) {
            EXPECT_CALL(*pm, pruneUnusedDependencies(testing::UnorderedElementsAre(previous)))
              .InSequence(installAndHooks)
              .WillOnce(Return(utils::error::Result<void>{}));
        } else {
            EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
        }
        auto action =
          service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
        service::PackageTask task;
        ASSERT_TRUE(action->prepare());
        auto installed = action->doAction(task);
        if (!publicationSucceeds) {
            ASSERT_FALSE(installed);
            EXPECT_THAT(installed.error().message(),
                        testing::HasSubstr("dependency publication failed"));
            continue;
        }
        if (!targetPreparationSucceeds || !targetPublicationSucceeds) {
            ASSERT_FALSE(installed);
            EXPECT_THAT(installed.error().message(),
                        testing::HasSubstr(targetPreparationSucceeds
                                             ? "target publication failed"
                                             : "target preparation failed"));
            continue;
        }
        ASSERT_TRUE(installed);
    }
}

TEST_F(RefInstallationTest, OldVersionLookupFailureDoesNotFailInstallation)
{
    LINGLONG_TRACE("keep a successful installation when old version cleanup fails");
    const auto previous = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    auto binary = readyView(target, { "binary" }).front();
    binary.info.base = "base";
    auto develop = binary;
    develop.info.packageInfoV2Module = "develop";
    develop.state = repo::LayerState::CheckingOut;

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(target));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .WillRepeatedly([&](auto &&...) -> utils::error::Result<repo::LayerItem> {
          return binary;
      });
    EXPECT_CALL(*repo, getLayerItem(target, "develop"))
      .WillRepeatedly([&](auto &&...) -> utils::error::Result<repo::LayerItem> {
          return develop;
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(previous, { "binary" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    EXPECT_CALL(*repo, getDefaultView(previous))
      .WillOnce(Return(readyView(previous, { "binary" })));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));

    testing::InSequence sequence;
    EXPECT_CALL(*repo,
                prepareModules(_, target, testing::ElementsAre("binary", "develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(target, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(target, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(target, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(target))
      .WillOnce(Return(LINGLONG_ERR("old version lookup failed")));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    auto action = service::RefInstallationAction::create(
      package::FuzzyReference::parse(target.toString()).value(),
      { "binary", "develop" },
      *pm,
      *repo,
      { .skipInteraction = true },
      std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(RefInstallationTest, InstallDowngrade)
{
    LINGLONG_TRACE("InstallDowngrade");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{
        .force = true,
        .noAutoPrune = true,
        .skipInteraction = true,
    };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/2.0.0/x86_64").value();
    EXPECT_CALL(
      *repo,
      resolveLocal(testing::Property(&package::FuzzyReference::toString, fuzzy.toString()),
                   LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("requested version not installed")));
    EXPECT_CALL(*repo, getDefaultView(localRef)).WillOnce(Return(repo::LayerView{}));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });

    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(localRef, { "binary" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(info).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, publishRef(_, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    auto res = action->doAction(task);
    ASSERT_TRUE(res);
}

TEST_F(RefInstallationTest, ReadyLowerVersionRequiresForce)
{
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 target{
        .arch = { "x86_64" },
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto previous = target;
    previous.version = current.version.toString();
    const auto destination = package::Reference::fromPackageInfo(target).value();
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(destination));
    EXPECT_CALL(*repo, getLayerItem(destination, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{
              repo::LayerItem{ .info = target, .state = repo::LayerState::Ready }
          };
      });
    EXPECT_CALL(*repo, getLayerItem(destination, "develop")).Times(0);
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready },
                                      { .info = target, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "binary", "develop" },
                                                         *pm,
                                                         *repo,
                                                         { .skipInteraction = true },
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNeedDowngrade));
}

TEST_F(RefInstallationTest, ForcedDowngradeToReadyModulesStillSwitchesVersion)
{
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    auto destination = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 target{
        .arch = { "x86_64" },
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto previous = target;
    previous.version = "2.0.0";
    auto develop = target;
    develop.packageInfoV2Module = "develop";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(destination));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready },
                                      { .info = target, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, getDefaultView(current))
      .WillOnce(Return(readyView(current, { "binary", "develop" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, getLayerItem(destination, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{
              repo::LayerItem{ .info = target, .state = repo::LayerState::Ready }
          };
      });
    EXPECT_CALL(*repo, getLayerItem(destination, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([item = repo::LayerItem{ .info = develop, .state = repo::LayerState::Ready }](
                        const auto &,
                        const auto &) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, prepareModules(_, destination, _, testing::IsEmpty(), _, _))
      .Times(1)
      .WillRepeatedly([](auto &&...) {
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, needToInstall(_, _)).Times(0);
    testing::Sequence publication;
    EXPECT_CALL(*pm, publishRef(destination, testing::_))
      .InSequence(publication)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(destination, "binary"))
      .InSequence(publication)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(destination, "develop"))
      .InSequence(publication)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(destination))
      .InSequence(publication)
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "binary" },
                                                         *pm,
                                                         *repo,
                                                         { .force = true, .skipInteraction = true },
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, FailedLocalPublicationDoesNotUninstallTheOldVersion)
{
    LINGLONG_TRACE("keep the old version when local publication fails");
    const auto current = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    const auto selected = readyView(target, { "binary" }).front();
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(target));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{ selected };
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(current, { "binary" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
    EXPECT_CALL(*repo, getDefaultView(current)).WillOnce(Return(readyView(current, { "binary" })));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, target, _, testing::IsEmpty(), _, _))
      .Times(1)
      .WillRepeatedly([](auto &&...) {
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, publishRef(target, _)).WillOnce(Return(LINGLONG_ERR("publication failed")));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    auto action = service::RefInstallationAction::create(
      package::FuzzyReference::parse(target.toString()).value(),
      { "binary" },
      *pm,
      *repo,
      { .skipInteraction = true },
      std::nullopt);
    service::PackageTask task;
    auto installed = action->doAction(task);
    ASSERT_FALSE(installed);
    EXPECT_THAT(installed.error().message(), testing::HasSubstr("publication failed"));
}

TEST_F(RefInstallationTest, LocalReadyTargetFetchesMissingInheritedModulesFromItsOwnRepository)
{
    LINGLONG_TRACE("resolve a Ready target locally before fetching inherited modules");
    const auto destination = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(destination.toString()).value();
    api::types::v1::PackageInfoV2 binary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto previous = binary;
    previous.version = current.version.toString();
    auto develop = binary;
    develop.packageInfoV2Module = "develop";

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(destination));
    EXPECT_CALL(*repo, getLayerItem(destination, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{ repo::LayerItem{
            .info = binary,
            .repo = "removed-repo",
            .state = repo::LayerState::Ready } };
      });
    testing::Sequence resolution;
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .InSequence(resolution)
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready },
                                      { .info = binary, .state = repo::LayerState::Ready } }));
    auto base = binary;
    base.kind = "base";
    base.id = previous.base;
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{ { .info = previous, .state = repo::LayerState::Ready },
                                        { .info = base, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, getDefaultView(current))
      .InSequence(resolution)
      .WillOnce(Return(readyView(current, { "binary", "develop" })));
    EXPECT_CALL(*repo, getLayerItem(destination, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("not installed");
      });
    repo::RemotePackages remote;
    remote.addPackages({ .name = "download-repo" }, { binary, develop });
    auto newerBinary = binary;
    newerBinary.version = "1.0.0.1";
    auto newerDevelop = develop;
    newerDevelop.version = newerBinary.version;
    remote.addPackages({ .name = "newer-version-repo" }, { newerBinary, newerDevelop });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .InSequence(resolution)
      .WillOnce([&](const auto &requested, const auto &) {
          EXPECT_EQ(requested.toString(), destination.toString());
          return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
      });

    const auto source = AllOf(Field(&package::ReferenceWithRepo::reference, destination),
                              Field(&package::ReferenceWithRepo::repo,
                                    Field(&api::types::v1::Repo::name, "download-repo")));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(source, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "develop", nlohmann::json(develop).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo,
                prepareModules(
                  _,
                  destination,
                  testing::ElementsAre("binary", "develop"),
                  testing::Contains(
                    testing::Pair("develop", Field(&api::types::v1::Repo::name, "download-repo"))),
                  _,
                  _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(destination, testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(destination, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(destination, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm,
                pruneUnusedDependencies(
                  testing::UnorderedElementsAre(package::Reference::fromPackageInfo(base).value())))
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "binary" },
                                                         *pm,
                                                         *repo,
                                                         { .force = true, .skipInteraction = true },
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InheritedModulesAreFilteredBeforeRemoteLookup)
{
    LINGLONG_TRACE("collect and filter inherited modules before resolving remote modules");

    const auto target = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(target.toString()).value();
    api::types::v1::PackageInfoV2 binary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto previous = binary;
    previous.version = "2.0.0";
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    auto locale = binary;
    locale.packageInfoV2Module = "locale";

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(target));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{
              repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready }
          };
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).WillOnce(Return(repo::LayerView{}));
    testing::Sequence filtering;
    EXPECT_CALL(*repo, getDefaultView(current))
      .InSequence(filtering)
      .WillOnce(Return(readyView(current, { "binary", "develop", "doc" })));
    EXPECT_CALL(*repo, getLayerItem(target, "locale"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getLayerItem(target, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([item = repo::LayerItem{ .info = develop, .state = repo::LayerState::Ready }](
                        const auto &,
                        const auto &) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, getLayerItem(target, "doc"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("not installed");
      });
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { locale });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .InSequence(filtering)
      .WillOnce([&](const auto &requested, const auto &) {
          EXPECT_EQ(requested.toString(), target.toString());
          return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
      });

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "doc", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "locale", false))
      .WillOnce(Return(repo::RefMetaData{ "locale", nlohmann::json(locale).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::Contains("doc"), _, _, _)).Times(0);
    EXPECT_CALL(*repo,
                prepareModules(_, _, testing::ElementsAre("binary", "locale", "develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(target, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "binary", "locale" },
                                                         *pm,
                                                         *repo,
                                                         { .force = true, .skipInteraction = true },
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InstallDowngradeKeepsInstalledModules)
{
    LINGLONG_TRACE("InstallDowngradeKeepsInstalledModules");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{ .force = true, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/2.0.0/x86_64").value();
    EXPECT_CALL(
      *repo,
      resolveLocal(testing::Property(&package::FuzzyReference::toString, fuzzy.toString()),
                   LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("requested version not installed")));
    EXPECT_CALL(*repo, getDefaultView(localRef))
      .WillOnce(Return(readyView(localRef, { "binary", "develop" })));

    api::types::v1::PackageInfoV2 infoBinary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    api::types::v1::PackageInfoV2 infoDevelop{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ infoBinary, infoDevelop });

    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(localRef, { "binary", "develop" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoBinary).dump() }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, publishRef(_, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InstallDowngradeDeduplicatesRuntimeFallback)
{
    LINGLONG_TRACE("InstallDowngradeDeduplicatesRuntimeFallback");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{ .force = true, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/2.0.0/x86_64").value();
    EXPECT_CALL(
      *repo,
      resolveLocal(testing::Property(&package::FuzzyReference::toString, fuzzy.toString()),
                   LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("requested version not installed")));
    EXPECT_CALL(*repo, getDefaultView(localRef))
      .WillOnce(Return(readyView(localRef, { "runtime" })));

    api::types::v1::PackageInfoV2 infoRuntime{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "runtime",
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ infoRuntime });

    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(readyView(localRef, { "runtime" })));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);

    EXPECT_CALL(*repo, fetchRefMetaData(_, "runtime", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoRuntime).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("runtime"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, publishRef(_, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    service::PackageTask task;

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, RetryCompletesModulesAndExportWithoutReplacingItself)
{
    LINGLONG_TRACE("retry incomplete installation");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    bool binaryReady = false;
    bool binaryPrepared = false;
    bool developReady = false;
    int attempt = 0;
    EXPECT_CALL(*repo, getDefaultView(ref)).Times(4).WillRepeatedly([&](const auto &) {
        if (attempt < 3) {
            return repo::LayerView{};
        }
        return repo::LayerView{ { .info = binary, .state = repo::LayerState::Ready },
                                { .info = develop, .state = repo::LayerState::Ready } };
    });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .Times(4)
      .WillRepeatedly(
        [&](const auto &, LocalResolvePolicy) -> utils::error::Result<package::Reference> {
            if (binaryReady) {
                return ref;
            }
            return LINGLONG_ERR("not installed");
        });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
      .Times(3)
      .WillRepeatedly([&](const auto &, const auto &) {
          repo::RemotePackages remote;
          remote.addPackages(api::types::v1::Repo{ .name = "repo" }, { binary, develop });
          return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .Times(4)
      .WillRepeatedly([&](const auto &) {
          std::vector<repo::LayerItem> layers;
          if (binaryReady) {
              layers.push_back({ .info = binary, .state = repo::LayerState::Ready });
          }
          if (developReady) {
              layers.push_back({ .info = develop, .state = repo::LayerState::Ready });
          }
          return layers;
      });
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .Times(1)
      .WillRepeatedly([&](const auto &, const auto &, bool) {
          return utils::error::Result<repo::RefMetaData>{
              repo::RefMetaData{ "binary", nlohmann::json(binary).dump() }
          };
      });
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .Times(2)
      .WillRepeatedly([](const auto &, const auto &, bool) {
          return utils::error::Result<repo::RefMetaData>{ repo::RefMetaData{ "develop", {} } };
      });
    EXPECT_CALL(*repo, getLayerItem(_, _))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, auto module) -> utils::error::Result<repo::LayerItem> {
          if (module == "binary" && binaryReady) {
              return repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready };
          }
          if (module == "develop" && developReady) {
              return repo::LayerItem{ .info = develop, .state = repo::LayerState::Ready };
          }
          if (module == "binary" && binaryPrepared) {
              return repo::LayerItem{ .info = binary, .state = repo::LayerState::CheckingOut };
          }
          if (module == "develop" && attempt == 2) {
              return repo::LayerItem{ .info = develop, .state = repo::LayerState::CheckingOut };
          }
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(3).WillRepeatedly([](const auto &) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
    });
    EXPECT_CALL(*pm, needToInstall("base", _))
      .Times(3)
      .WillRepeatedly(
        [](const auto &,
           const auto &) -> utils::error::Result<std::optional<package::ReferenceWithRepo>> {
            return std::nullopt;
        });
    auto onModulesCommitted = [&] {
        binaryReady = true;
        developReady = true;
    };
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, _, _))
      .Times(3)
      .WillRepeatedly([&](auto &&...) -> utils::error::Result<void> {
          binaryPrepared = true;
          if (attempt == 0) {
              return LINGLONG_ERR("download interrupted");
          }
          if (attempt == 1) {
              return LINGLONG_ERR("export interrupted");
          }

          onModulesCommitted();
          return LINGLONG_OK;
      });
    EXPECT_CALL(*pm, publishRef(ref, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    for (; attempt < 4; ++attempt) {
        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { "binary", "develop" },
                                                             *pm,
                                                             *repo,
                                                             { .skipInteraction = true },
                                                             std::nullopt);
        service::PackageTask task;
        ASSERT_TRUE(action->prepare());
        auto result = action->doAction(task);
        EXPECT_EQ(result.has_value(), attempt == 2);
        EXPECT_TRUE(binaryPrepared);
        EXPECT_EQ(binaryReady, attempt >= 2);
        EXPECT_EQ(developReady, attempt >= 2);
    }
}

TEST_F(RefInstallationTest, ReadyModuleIsAlreadyInstalledAfterPublicationFailure)
{
    LINGLONG_TRACE("a failed export leaves the installed module Ready");
    const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    auto item = readyView(ref, { "binary" }).front();
    item.info.base = "base";
    item.state = repo::LayerState::CheckingOut;

    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .Times(2)
      .WillRepeatedly([&](auto &&...) -> utils::error::Result<package::Reference> {
          if (repo::isAvailable(item)) {
              return ref;
          }
          return LINGLONG_ERR("no Ready main module");
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce([&](auto &&...) {
        repo::RemotePackages remote;
        remote.addPackages({ .name = "repo" }, { item.info });
        return utils::error::Result<repo::RemotePackages>{ std::move(remote) };
    });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .Times(2)
      .WillRepeatedly([&](auto &&...) {
          return repo::isAvailable(item) ? std::vector<repo::LayerItem>{ item }
                                         : std::vector<repo::LayerItem>{};
      });
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .WillRepeatedly([&](auto &&...) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, getDefaultView(ref)).Times(2).WillRepeatedly([&](const auto &) {
        return repo::isAvailable(item) ? repo::LayerView{ item } : repo::LayerView{};
    });
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, prepareModules(_, ref, _, _, _, _)).WillOnce([&](auto &&...) {
        item.state = repo::LayerState::Ready;
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(LINGLONG_ERR("publication failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);

    auto install = [&]() {
        auto action = service::RefInstallationAction::create(
          package::FuzzyReference::parse(ref.toString()).value(),
          { "binary" },
          *pm,
          *repo,
          { .skipInteraction = true },
          std::nullopt);
        service::PackageTask task;
        return action->doAction(task);
    };
    auto first = install();
    ASSERT_FALSE(first);
    EXPECT_THAT(first.error().message(), testing::HasSubstr("publication failed"));
    ASSERT_TRUE(repo::isAvailable(item));
    auto retry = install();
    ASSERT_FALSE(retry);
    EXPECT_EQ(retry.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallAlreadyInstalled));
}

TEST_F(RefInstallationTest, VersionSwitchFromReadyFallbackInheritsDefaultModules)
{
    LINGLONG_TRACE("switch versions using the fallback Ready view");
    const auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    const auto defaultView = readyView(current, { "binary", "develop", "doc" });
    const auto readyItems = readyView(current, { "binary", "develop", "doc", "locale" });
    EXPECT_CALL(*repo, getModuleList(_)).Times(0);

    for (const auto *version : { "1.0.0", "3.0.0" }) {
        SCOPED_TRACE(version);
        const auto target =
          package::Reference::parse(std::string("main:id/") + version + "/x86_64").value();
        const bool downgrade = target.version < current.version;
        const auto fuzzy = package::FuzzyReference::parse(target.toString()).value();
        api::types::v1::PackageInfoV2 info{
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .version = version,
        };
        auto develop = info;
        develop.packageInfoV2Module = "develop";
        auto locale = info;
        locale.packageInfoV2Module = "locale";
        EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
          .WillOnce(Return(LINGLONG_ERR("not installed")));
        repo::RemotePackages remote;
        remote.addPackages({ .name = "repo" }, { info, develop, locale });
        EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
          .WillOnce(Return(std::move(remote)));
        EXPECT_CALL(*repo, getLayerItem(target, _))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("query unavailable test module");
              return LINGLONG_ERR("not installed");
          });
        EXPECT_CALL(*repo, queryLayers(test::availableLayers())).WillOnce(Return(readyItems));
        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(1);
        EXPECT_CALL(*repo, getDefaultView(current)).WillOnce(Return(defaultView));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(info).dump() }));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
          .WillOnce(Return(repo::RefMetaData{ "develop", nlohmann::json(develop).dump() }));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "doc", _)).Times(0);
        EXPECT_CALL(*repo, fetchRefMetaData(_, "locale", _)).Times(0);
        EXPECT_CALL(*repo, getRefStatistics(_))
          .Times(2)
          .WillRepeatedly([](const repo::RefMetaData &) {
              return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
          });
        EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
        EXPECT_CALL(*repo,
                    prepareModules(_, target, testing::ElementsAre("binary", "develop"), _, _, _))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, publishRef(target, _)).WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, executePostInstallHooks(target, "binary"))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, executePostInstallHooks(target, "develop"))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, cleanupOtherAppVersions(target))
          .WillOnce(Return(utils::error::Result<bool>{ true }));
        EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { "binary" },
                                                             *pm,
                                                             *repo,
                                                             { .force = downgrade },
                                                             std::nullopt);
        service::PackageTask task;
        int requests = 0;
        QObject::connect(
          &task,
          &service::PackageTask::RequestInteraction,
          [&](const QString &id, int type, const QVariantMap &message) {
              ++requests;
              EXPECT_EQ(type, static_cast<int>(api::types::v1::InteractionMessageType::Upgrade));
              EXPECT_EQ(message.value("LocalRef").toString().toStdString(), current.toString());
              EXPECT_EQ(message.value("RemoteRef").toString().toStdString(), target.toString());
              task.ReplyInteraction(id, { { "action", "yes" } });
          });
        ASSERT_TRUE(action->prepare());
        const auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        EXPECT_EQ(requests, downgrade ? 0 : 1);
    }
}

TEST_F(RefInstallationTest, ReadyNonAppNeedsNoPublication)
{
    const auto ref = package::Reference::parse("main:runtime/1.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(ref.toString()).value();
    auto item = readyView(ref, { "binary" }).front();
    item.info.kind = "runtime";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(ref));
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .WillRepeatedly([item](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{ item };
      });
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(repo::LayerView{ item }));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);

    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    const auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallAlreadyInstalled));
}

TEST_F(RefInstallationTest, RepeatReadyExtraModuleInstallationIsRejected)
{
    LINGLONG_TRACE("repeat extra module installation");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .version = "1.0.0",
    };
    auto binary = info;
    binary.packageInfoV2Module = "binary";
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([item = repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready }](
                        const auto &,
                        const auto &) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = binary, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_EQ(query.version, ref.version.toString());
          return utils::error::Result<package::Reference>{ ref };
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{
              repo::LayerItem{ .info = info, .state = repo::LayerState::Ready }
          };
      });
    EXPECT_CALL(*repo, getDefaultView(ref))
      .WillOnce(Return(repo::LayerView{ { .info = binary, .state = repo::LayerState::Ready },
                                        { .info = info, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*pm, needToInstall("base", _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, testing::Contains("develop"), _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);

    auto action =
      service::RefInstallationAction::create(fuzzy, { "develop" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleAlreadyExists));
}

TEST_F(RefInstallationTest, InstalledModuleNameDoesNotHideADifferentReadyCommit)
{
    const auto ref = package::Reference::parse("main:runtime/1.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(ref.toString()).value();
    auto active = readyView(ref, { "binary" });
    active.front().info.kind = "runtime";
    auto ready = active.front();
    ready.commit = "replacement";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(ref));
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .WillRepeatedly([&](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          return ready;
      });
    EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(active));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo,
                prepareModules(_, ref, testing::ElementsAre("binary"), testing::IsEmpty(), _, _))
      .WillOnce([&](auto &,
                    const auto &,
                    const auto &,
                    const auto &,
                    repo::LayerView *view,
                    repo::AppVersionPolicy) {
          *view = { ready };
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce([&](const auto &, const repo::LayerView &view) {
        EXPECT_EQ(view.front().commit, ready.commit);
        return utils::error::Result<void>{};
    });

    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_TRUE(result) << result.error().message();
}

TEST_F(RefInstallationTest, ExtraModulePrecheckKeepsPendingAndMissingModules)
{
    LINGLONG_TRACE("reuse Ready and pending local modules and download only missing modules");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 develop{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .version = "1.0.0",
    };
    auto locale = develop;
    locale.packageInfoV2Module = "locale";
    auto doc = develop;
    doc.packageInfoV2Module = "doc";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_EQ(query.version, ref.version.toString());
          return utils::error::Result<package::Reference>{ ref };
      });
    auto binary = develop;
    binary.packageInfoV2Module = "binary";
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([item = repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready }](
                        const auto &,
                        const auto &) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = binary, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, getLayerItem(ref, "locale"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([item = repo::LayerItem{ .info = locale, .state = repo::LayerState::Ready }](
                        const auto &,
                        const auto &) -> utils::error::Result<repo::LayerItem> {
          return item;
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          return repo::LayerItem{ .info = develop, .state = repo::LayerState::CheckingOut };
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "doc"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query missing extra module");
          return LINGLONG_ERR("not installed");
      });
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { doc });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "locale", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "doc", false))
      .WillOnce(Return(repo::RefMetaData{ "doc", nlohmann::json(doc).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(1).WillRepeatedly([](const auto &) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
    });
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo,
                prepareModules(_, _, testing::ElementsAre("locale", "develop", "doc"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(ref, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "locale", "develop", "doc" },
                                                         *pm,
                                                         *repo,
                                                         {},
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, ExtraModuleOutsideTheInstalledViewIsPreparedWithTheMainModule)
{
    const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto fuzzy = package::FuzzyReference::parse(ref.toString()).value();
    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "develop",
        .version = "1.0.0",
    };
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_EQ(query.version, ref.version.toString());
          return utils::error::Result<package::Reference>{ ref };
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) {
          return utils::error::Result<repo::LayerItem>{
              repo::LayerItem{ .commit = "develop", .info = info, .state = repo::LayerState::Ready }
          };
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    auto binary = info;
    binary.packageInfoV2Module = "binary";
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly(
        [item =
           repo::LayerItem{ .commit = "binary", .info = binary, .state = repo::LayerState::Ready }](
          const auto &,
          const auto &) -> utils::error::Result<repo::LayerItem> {
            return item;
        });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = binary, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, ref, _, testing::IsEmpty(), _, _))
      .Times(1)
      .WillRepeatedly([&](auto &,
                          const auto &,
                          const auto &,
                          const auto &,
                          repo::LayerView *view,
                          repo::AppVersionPolicy) {
          *view = { { .commit = "binary", .info = binary, .state = repo::LayerState::Ready },
                    { .commit = "develop", .info = info, .state = repo::LayerState::Ready } };
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*repo, getDefaultView(ref))
      .Times(1)
      .WillRepeatedly(Return(repo::LayerView{
        { .commit = "binary", .info = binary, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*pm, publishRef(ref, testing::_))
      .WillOnce([](const auto &, const repo::LayerView &view) {
          EXPECT_EQ(view.size(), 2);
          EXPECT_THAT(view,
                      testing::Contains(Field(
                        &repo::LayerItem::info,
                        Field(&api::types::v1::PackageInfoV2::packageInfoV2Module, "binary"))));
          EXPECT_THAT(view,
                      testing::Contains(Field(
                        &repo::LayerItem::info,
                        Field(&api::types::v1::PackageInfoV2::packageInfoV2Module, "develop"))));
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary")).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "develop" },
                                                         *pm,
                                                         *repo,
                                                         { .skipInteraction = true },
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, MissingExtraModuleTargetFailsBeforeDefaultSelection)
{
    LINGLONG_TRACE("a missing requested version must not resolve to another local version");
    const auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_EQ(query.version, fuzzy.version);
          EXPECT_EQ(query.arch, fuzzy.arch);
          return utils::error::Result<package::Reference>{ LINGLONG_ERR("version not installed") };
      });
    EXPECT_CALL(*repo, getLayerItem(_, _)).Times(0);
    EXPECT_CALL(*repo, queryLayers(_)).Times(0);
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);

    auto action =
      service::RefInstallationAction::create(fuzzy, { "develop" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(RefInstallationTest, ExtraModulesRequireADefaultApplicationAtPlanningTime)
{
    const auto target = package::Reference::parse("main:id/1.0.0/x86_64").value();
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(target));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .WillOnce(Return(readyView(target, { "binary" }).front()));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);

    const auto fuzzy = package::FuzzyReference::parse(target.toString()).value();
    auto action =
      service::RefInstallationAction::create(fuzzy, { "develop" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(RefInstallationTest, ExtraModulesRejectVersionsOutsideTheDefaultSelection)
{
    for (const auto &request : { "main:id/1.0.0/x86_64", "main:id/1.0.0" }) {
        for (const bool force : { false, true }) {
            SCOPED_TRACE(request);
            SCOPED_TRACE(force);
            const auto fuzzy = package::FuzzyReference::parse(request).value();
            const auto arch =
              fuzzy.arch.value_or(package::Architecture::currentCPUArchitecture()).toString();
            const auto target = package::Reference::parse("main:id/1.0.0/" + arch).value();
            const auto current = package::Reference::parse("main:id/2.0.0/" + arch).value();
            EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
              .WillOnce([&](const auto &query, LocalResolvePolicy) {
                  EXPECT_EQ(query.version, fuzzy.version);
                  EXPECT_EQ(query.arch, fuzzy.arch);
                  return utils::error::Result<package::Reference>{ target };
              });
            EXPECT_CALL(*repo, getLayerItem(target, "binary"))
              .WillOnce(Return(readyView(target, { "binary" }).front()));
            EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
            EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
              .WillOnce([&](const repo::LayerQuery &query) {
                  EXPECT_FALSE(query.filter()->version.has_value());
                  EXPECT_EQ(query.filter()->id, target.id);
                  EXPECT_EQ(query.filter()->architecture, target.arch.toString());
                  return readyView(current, { "binary" });
              });
            EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
            EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
            EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
            EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
            EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

            auto action = service::RefInstallationAction::create(fuzzy,
                                                                 { "develop" },
                                                                 *pm,
                                                                 *repo,
                                                                 { .force = force },
                                                                 std::nullopt);
            service::PackageTask task;
            ASSERT_TRUE(action->prepare());
            auto result = action->doAction(task);
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
        }
    }
}

TEST_F(RefInstallationTest, ExtraModulesOnAReadyFallbackArePreparedAndPublished)
{
    const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 binary{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([&](const auto &query, LocalResolvePolicy) {
          EXPECT_EQ(query.version, ref.version.toString());
          return utils::error::Result<package::Reference>{ ref };
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([&](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          return repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready };
      });
    EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query missing fallback module");
          return LINGLONG_ERR("develop is not installed");
      });
    EXPECT_CALL(*repo, queryLayers(test::availableLayers())).WillOnce([&](const auto &) {
        return std::vector<repo::LayerItem>{ { .info = binary, .state = repo::LayerState::Ready } };
    });
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { develop });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "develop", nlohmann::json(develop).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("develop"), _, _, _))
      .WillOnce([&](auto &,
                    const auto &,
                    const auto &,
                    const repo::ModuleSources &,
                    repo::LayerView *view,
                    repo::AppVersionPolicy) {
          *view = { { .info = binary, .state = repo::LayerState::Ready },
                    { .info = develop, .state = repo::LayerState::Ready } };
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce([](const auto &, const repo::LayerView &view) {
        EXPECT_EQ(view.size(), 2);
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary")).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(ref, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action =
      service::RefInstallationAction::create(package::FuzzyReference::parse(ref.toString()).value(),
                                             { "develop" },
                                             *pm,
                                             *repo,
                                             { .skipInteraction = true },
                                             std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, ReadyRequestIsRejectedRegardlessOfTargetSource)
{
    for (const auto &kind : { "app", "runtime" }) {
        for (const bool resolveLocally : { true, false }) {
            SCOPED_TRACE(kind);
            SCOPED_TRACE(resolveLocally ? "local target" : "remote target");
            const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
            const auto fuzzy =
              package::FuzzyReference::parse(resolveLocally ? ref.toString() : "main:id").value();
            api::types::v1::PackageInfoV2 info{
                .arch = { "x86_64" },
                .channel = "main",
                .id = "id",
                .kind = kind,
                .packageInfoV2Module = "binary",
                .version = "1.0.0",
            };
            EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
              .WillOnce(Return(ref));
            EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
              .Times(testing::AnyNumber())
              .WillRepeatedly([&](const auto &, const auto &) {
                  return utils::error::Result<repo::LayerItem>{
                      repo::LayerItem{ .info = info, .state = repo::LayerState::Ready }
                  };
              });
            std::vector<std::string> optional;
            if (resolveLocally) {
                EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
            } else {
                optional = { "lang_zh" };
                EXPECT_CALL(*repo, getLayerItem(ref, "lang_zh"))
                  .WillRepeatedly(
                    [](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
                        LINGLONG_TRACE("missing optional language module");
                        return LINGLONG_ERR("not installed");
                    });
                repo::RemotePackages remote;
                remote.addPackages({ .name = "repo" }, { info });
                EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
                  .WillOnce(Return(std::move(remote)));
            }
            if (info.kind == "app") {
                EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
                  .WillOnce(Return(std::vector<repo::LayerItem>{
                    { .info = info, .state = repo::LayerState::Ready } }));
            } else {
                EXPECT_CALL(*repo, queryLayers(_)).Times(0);
            }
            EXPECT_CALL(*repo, getDefaultView(ref))
              .WillOnce(
                Return(repo::LayerView{ { .info = info, .state = repo::LayerState::Ready } }));
            EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
            EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
            EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
            EXPECT_CALL(*pm, uninstallRef(_)).Times(0);

            auto action = service::RefInstallationAction::create(fuzzy,
                                                                 { "binary" },
                                                                 *pm,
                                                                 *repo,
                                                                 {},
                                                                 std::nullopt,
                                                                 optional);
            service::PackageTask task;
            ASSERT_TRUE(action->prepare());
            const auto result = action->doAction(task);
            ASSERT_FALSE(result);
            EXPECT_EQ(result.error().code(),
                      static_cast<int>(utils::error::ErrorCode::AppInstallAlreadyInstalled));
        }
    }
}

TEST_F(RefInstallationTest, MixedModuleRequestKeepsReadyModulesWithoutRemoteMetadata)
{
    LINGLONG_TRACE("reuse Ready binary and install only the missing or pending module");
    for (const auto state : { std::optional<repo::LayerState>{},
                              std::optional<repo::LayerState>{ repo::LayerState::CheckingOut } }) {
        SCOPED_TRACE(state ? "pending" : "missing");
        const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
        const auto fuzzy = package::FuzzyReference::parse(ref.toString()).value();
        api::types::v1::PackageInfoV2 binary{
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .version = "1.0.0",
        };
        auto develop = binary;
        develop.packageInfoV2Module = "develop";
        EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
          .WillOnce(Return(ref));
        testing::Sequence filtering;
        EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
          .Times(testing::AnyNumber())
          .WillRepeatedly([&](const auto &, const auto &) {
              return utils::error::Result<repo::LayerItem>{
                  repo::LayerItem{ .info = binary, .state = repo::LayerState::Ready }
              };
          });
        EXPECT_CALL(*repo, getLayerItem(ref, "develop"))
          .Times(testing::AnyNumber())
          .WillRepeatedly([&](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              if (state) {
                  return repo::LayerItem{ .info = develop, .state = *state };
              }
              return LINGLONG_ERR("module not installed");
          });
        if (state) {
            EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
            EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
            EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
        } else {
            auto remoteDevelop = develop;
            remoteDevelop.base = "remote-base";
            repo::RemotePackages remote;
            remote.addPackages({ .name = "repo" }, { remoteDevelop });
            EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
              .InSequence(filtering)
              .WillOnce(Return(std::move(remote)));
            EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
              .WillOnce(Return(repo::RefMetaData{ "remote-develop" }));
            EXPECT_CALL(*repo, getRefStatistics(_))
              .WillOnce(Return(repo::RefStatistics{ .archived = 100, .needed_archived = 50 }));
        }
        EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
          .WillOnce(Return(
            std::vector<repo::LayerItem>{ { .info = binary, .state = repo::LayerState::Ready } }));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", _)).Times(0);
        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);

        EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
        EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, _, _))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, publishRef(ref, testing::_))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary"))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, executePostInstallHooks(ref, "develop"))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { "binary", "develop" },
                                                             *pm,
                                                             *repo,
                                                             {},
                                                             std::nullopt);
        service::PackageTask task;
        ASSERT_TRUE(action->prepare());
        ASSERT_TRUE(action->doAction(task));
    }
}

TEST_F(RefInstallationTest, ReadyLocalVersionDoesNotFilterModulesOfAnotherTarget)
{
    LINGLONG_TRACE(
      "filter only the resolved target for unversioned and different-version requests");
    for (const auto &request : { "main:id", "main:id/2.0.0/x86_64" }) {
        SCOPED_TRACE(request);
        const auto fuzzy = package::FuzzyReference::parse(request).value();
        const auto arch =
          fuzzy.arch.value_or(package::Architecture::currentCPUArchitecture()).toString();
        const auto current = package::Reference::parse("main:id/1.0.0/" + arch).value();
        const auto target = package::Reference::parse("main:id/2.0.0/" + arch).value();
        api::types::v1::PackageInfoV2 info{
            .arch = { arch },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .version = "2.0.0",
        };
        auto previous = info;
        previous.version = "1.0.0";
        EXPECT_CALL(
          *repo,
          resolveLocal(testing::Property(&package::FuzzyReference::toString, fuzzy.toString()),
                       LocalResolvePolicy::Requirement))
          .WillOnce(
            [&](const auto &query, LocalResolvePolicy) -> utils::error::Result<package::Reference> {
                if (!current.semanticMatch(query)) {
                    return LINGLONG_ERR("requested version not installed");
                }
                return current;
            });
        repo::RemotePackages remote;
        remote.addPackages({ .name = "repo" }, { info });
        EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _))
          .WillOnce(Return(std::move(remote)));
        EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
          .WillOnce(Return(std::vector<repo::LayerItem>{
            { .info = previous, .state = repo::LayerState::Ready } }));
        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
          .WillOnce(Return(repo::LayerView{}));
        EXPECT_CALL(*repo, getLayerItem(current, _)).Times(0);
        EXPECT_CALL(*repo, getLayerItem(target, "binary"))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("query unavailable test module");
              return LINGLONG_ERR("missing");
          });
        EXPECT_CALL(*repo, getDefaultView(current))
          .WillOnce(Return(readyView(current, { "binary" })));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(info).dump() }));
        EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
        EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
        EXPECT_CALL(*repo, prepareModules(_, target, testing::ElementsAre("binary"), _, _, _))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, publishRef(target, testing::_))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
          .WillOnce(Return(utils::error::Result<bool>{ true }));
        EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

        auto action = service::RefInstallationAction::create(fuzzy,
                                                             { "binary" },
                                                             *pm,
                                                             *repo,
                                                             { .skipInteraction = true },
                                                             std::nullopt);
        service::PackageTask task;
        ASSERT_TRUE(action->prepare());
        ASSERT_TRUE(action->doAction(task));
    }
}

TEST_F(RefInstallationTest, StandaloneRuntimeInstallTracksPreviouslySelectedVersion)
{
    LINGLONG_TRACE("install a non-app version without publication or version replacement");
    const auto fuzzy = package::FuzzyReference::parse("main:id").value();
    const auto current = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto target = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .channel = "main",
        .id = "id",
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = "2.0.0",
    };
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(current));
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { info });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .Times(testing::AnyNumber())
      .WillRepeatedly([](const auto &, const auto &) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("query unavailable test module");
          return LINGLONG_ERR("not installed");
      });
    auto app =
      readyView(package::Reference::parse("main:app/1.0.0/x86_64").value(), { "binary" }).front();
    app.info.runtime = current.id;
    auto runtime = readyView(current, { "binary" }).front();
    runtime.info.kind = "runtime";
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{ app, runtime }));
    EXPECT_CALL(*repo, getModuleList(_)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(info).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*pm, needToInstall(_, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(target, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(testing::UnorderedElementsAre(current)))
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, DependencyMetadataFailureStopsBeforeInstallingModules)
{
    LINGLONG_TRACE("finish the complete installation plan before installing any modules");
    const auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    package::ReferenceWithRepo dependency{
        .repo = { .name = "repo" },
        .reference = package::Reference::parse("main:base/1.0.0/x86_64").value(),
    };
    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { info });
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(info).dump() }));
    EXPECT_CALL(*pm, needToInstall("base", _))
      .WillOnce(Return(std::optional<package::ReferenceWithRepo>{ dependency }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", false))
      .WillOnce(Return(LINGLONG_ERR("dependency metadata unavailable")));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("dependency metadata unavailable"), std::string::npos);
}

TEST_F(RefInstallationTest, MissingRequestedModuleFailsBeforeInstallingAnyModule)
{
    LINGLONG_TRACE("reject missing requested module");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" }, { info });
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, matchRemoteByPriority(mainChannel, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(std::vector<repo::LayerItem>{}));
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);

    auto action = service::RefInstallationAction::create(fuzzy,
                                                         { "binary", "develop" },
                                                         *pm,
                                                         *repo,
                                                         {},
                                                         std::nullopt);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("develop"), std::string::npos);
}

TEST_F(RefInstallationTest, DownloadOnlyIgnoresDowngradePolicyAndDoesNotDeploy)
{
    LINGLONG_TRACE("predownload does not change application versions");
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    const auto target = package::Reference::parse("main:id/1.0.0/x86_64").value();
    const auto current = package::Reference::parse("main:id/2.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 info{ .arch = { "x86_64" },
                                        .channel = "main",
                                        .id = "id",
                                        .kind = "app",
                                        .packageInfoV2Module = "binary",
                                        .version = "1.0.0" };
    auto previous = info;
    previous.version = "2.0.0";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(LINGLONG_ERR("not installed")));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, getDefaultView(current)).WillOnce(Return(repo::LayerView{}));
    EXPECT_CALL(*repo, getLayerItem(target, _))
      .WillRepeatedly([](auto &&...) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("missing local module");
          return LINGLONG_ERR("not installed");
      });
    repo::RemotePackages remote;
    remote.addPackages({ .name = "repo" }, { info });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "checksum", nlohmann::json(info).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    auto action = service::RefInstallationAction::create(
      package::FuzzyReference::parse(target.toString()).value(),
      { "binary" },
      *pm,
      *repo,
      {},
      {},
      {},
      true);
    ASSERT_TRUE(action->prepare());
    service::PackageTaskQueue queue(nullptr);
    QVariantMap result;
    auto cleanup = utils::finally::finally([&] {
        queue.wait();
    });
    auto created =
      queue.addPackageTask([action](service::Task &task) -> linglong::utils::error::Result<void> {
          auto &package = dynamic_cast<service::PackageTask &>(task);
          auto planned = action->doAction(package);
          EXPECT_TRUE(planned);
          if (!planned) {
              task.reportError(std::move(planned).error());
              return LINGLONG_OK;
          }

          EXPECT_FALSE(task.isTaskDone());
          package.Cancel();
          return LINGLONG_OK;
      });
    ASSERT_TRUE(created);
    QObject::connect(&created->get(),
                     &service::PackageTask::TaskFinished,
                     [&](const QVariantMap &value) {
                         result = value;
                     });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (result.empty() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        std::this_thread::yield();
    }
    ASSERT_FALSE(result.empty());
    EXPECT_EQ(result.value("code").toInt(), static_cast<int>(utils::error::ErrorCode::Canceled));
}

TEST_F(RefInstallationTest, DownloadOnlyExtraModuleRequiresLocalPrimary)
{
    LINGLONG_TRACE("predownload preserves the primary module constraint");
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce([](auto &&...) -> utils::error::Result<package::Reference> {
          LINGLONG_TRACE("no installed primary");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
    auto action = service::RefInstallationAction::create(
      package::FuzzyReference::parse("main:id/1.0.0/x86_64").value(),
      { "develop" },
      *pm,
      *repo,
      {},
      {},
      {},
      true);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(RefInstallationTest, DownloadOnlyExtraAppModuleRequiresDefaultPrimary)
{
    LINGLONG_TRACE("predownload preserves the extra app module policy");
    const auto target = package::Reference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::PackageInfoV2 info{ .arch = { "x86_64" },
                                        .channel = "main",
                                        .id = "id",
                                        .kind = "app",
                                        .packageInfoV2Module = "binary",
                                        .version = "1.0.0" };
    auto previous = info;
    previous.version = "2.0.0";
    EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
      .WillOnce(Return(target));
    EXPECT_CALL(*repo, getLayerItem(target, "binary"))
      .WillOnce(Return(repo::LayerItem{ .info = info, .state = repo::LayerState::Ready }));
    EXPECT_CALL(*repo, queryLayers(test::availableLayers()))
      .WillOnce(Return(
        std::vector<repo::LayerItem>{ { .info = previous, .state = repo::LayerState::Ready } }));
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
    auto action = service::RefInstallationAction::create(
      package::FuzzyReference::parse(target.toString()).value(),
      { "develop" },
      *pm,
      *repo,
      {},
      {},
      {},
      true);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallModuleRequireAppFirst));
}

TEST_F(RefInstallationTest, LocalModulesSkipDownloadsButNormalInstallationStillActivates)
{
    for (const bool downloadOnly : { false, true }) {
        SCOPED_TRACE(downloadOnly);
        DownloadTrackingTask task;
        const auto ref = package::Reference::parse("main:id/1.0.0/x86_64").value();
        repo::LayerItem item{ .commit = "local-binary",
                              .info = { .arch = { "x86_64" },
                                        .channel = "main",
                                        .id = "id",
                                        .kind = "runtime",
                                        .packageInfoV2Module = "binary",
                                        .version = "1.0.0" },
                              .state = repo::LayerState::Ready };
        EXPECT_CALL(*repo, resolveLocal(mainChannel, LocalResolvePolicy::Requirement))
          .WillOnce(Return(ref));
        EXPECT_CALL(*repo, getLayerItem(ref, "binary"))
          .WillRepeatedly([item](auto &&...) -> utils::error::Result<repo::LayerItem> {
              return item;
          });
        EXPECT_CALL(*repo, getDefaultView(ref)).WillOnce(Return(repo::LayerView{}));
        EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).Times(0);
        EXPECT_CALL(*repo, fetchRefMetaData(_, _, _)).Times(0);
        EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
        EXPECT_CALL(*repo, prepareModules(_, ref, _, _, _, _))
          .Times(downloadOnly ? 0 : 1)
          .WillRepeatedly([&task](service::Task &, auto &&...) {
              EXPECT_TRUE(task.monitorsDownloads());
              EXPECT_LT(task.percentage(), 100);
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*pm, publishRef(ref, _))
          .Times(downloadOnly ? 0 : 1)
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(*pm, executePostInstallHooks(ref, "binary"))
          .Times(downloadOnly ? 0 : 1)
          .WillRepeatedly([](auto &&...) {
              return utils::error::Result<void>{};
          });

        auto action = service::RefInstallationAction::create(
          package::FuzzyReference::parse(ref.toString()).value(),
          { "binary" },
          *pm,
          *repo,
          {},
          {},
          {},
          downloadOnly);
        ASSERT_TRUE(action->prepare());
        auto installed = action->doAction(task);
        ASSERT_TRUE(installed) << installed.error().message();
        EXPECT_FALSE(task.isTaskDone());
        EXPECT_DOUBLE_EQ(task.percentage(), 100);
        EXPECT_FALSE(task.monitorsDownloads());
    }
}

} // namespace
