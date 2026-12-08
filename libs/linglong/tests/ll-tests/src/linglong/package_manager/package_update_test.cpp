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
#include "linglong/package/architecture.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "linglong/utils/finally/finally.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <QCoreApplication>
#include <QMetaMethod>

#include <future>
#include <set>
#include <thread>

namespace {

using namespace linglong;
using ::testing::_;
using ::testing::AllOf;
using ::testing::DoAll;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsSubsetOf;
using ::testing::Return;
using ::testing::SetArgReferee;

service::PackageManager::UpgradePlan makeUpgradePlan(package::ReferenceWithRepo source,
                                                     std::vector<std::string> modules)
{
    repo::ModuleSources sources;
    for (const auto &module : modules) {
        sources.emplace(module, source.repo);
    }
    return { std::move(source.reference), std::move(modules), std::move(sources) };
}

namespace testdata {

api::types::v1::PackageInfoV2 baseV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .id = "base",
    .kind = "base",
    .packageInfoV2Module = "binary",
    .name = "base",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 baseV101{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .id = "base",
    .kind = "base",
    .packageInfoV2Module = "binary",
    .name = "base",
    .version = "1.0.1",
};

api::types::v1::PackageInfoV2 runtimeV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "",
    .channel = "main",
    .extensions = std::vector<api::types::v1::ExtensionDefine>{ api::types::v1::ExtensionDefine{
      .directory = "/tmp", .name = "extension", .version = "1.0.0" } },
    .id = "runtime",
    .kind = "runtime",
    .packageInfoV2Module = "binary",
    .name = "runtime",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 idV100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.0/x86_64",
    .channel = "main",
    .id = "id1",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id1",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 id2V100{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.0/x86_64",
    .channel = "main",
    .id = "id2",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id2",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

api::types::v1::PackageInfoV2 id2V110{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.1/x86_64",
    .channel = "main",
    .id = "id2",
    .kind = "app",
    .packageInfoV2Module = "binary",
    .name = "id2",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.1.0",
};

api::types::v1::PackageInfoV2 extension{
    .arch = std::vector<std::string>{ "x86_64" },
    .base = "main:base/1.0.1/x86_64",
    .channel = "main",
    .id = "extension",
    .kind = "extension",
    .packageInfoV2Module = "binary",
    .name = "extension",
    .runtime = "main:runtime/1.0.0/x86_64",
    .version = "1.0.0",
};

} // namespace testdata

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

    MOCK_METHOD((utils::error::Result<std::optional<service::PackageManager::UpgradePlan>>),
                needToUpgrade,
                (const package::FuzzyReference &fuzzy,
                 std::optional<package::Reference> &local,
                 bool installIfMissing),
                (override));

    MOCK_METHOD(utils::error::Result<bool>,
                uninstallRef,
                (const package::Reference &ref),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<bool>,
                cleanupOtherAppVersions,
                (const package::Reference &ref),
                (override, noexcept));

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

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>,
                listLocalApps,
                (),
                (override, const, noexcept));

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

    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<void>, prune, (), (override));
};

class MockPackageTask : public service::PackageTask
{
public:
    MockPackageTask()
        : service::PackageTask()
    {
    }

    bool monitorsDownloads() const
    {
        return isSignalConnected(
          QMetaMethod::fromSignal(&service::PackageTask::DataProgressChanged));
    }

    MOCK_METHOD(void, sendMessage, (const std::string &message), (override, noexcept));
};

class PackageUpdateActionTest : public ::testing::Test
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
        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(testing::AnyNumber());
        EXPECT_CALL(*repo, getLayerItem(_, _))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](auto &&...) -> utils::error::Result<repo::LayerItem> {
              LINGLONG_TRACE("missing local module");
              return LINGLONG_ERR("not installed");
          });
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &) {
              return utils::error::Result<bool>{ false };
          });
        EXPECT_CALL(*pm, executePostInstallHooks(_, _))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const auto &, const auto &) {
              return utils::error::Result<void>{};
          });
    }

    void TearDown() override
    {
        pm.reset();
        cli.reset();
        tempDir.reset();
    }

    void expectCurrentAppQuery(const std::string &id,
                               const std::string &arch,
                               const std::vector<api::types::v1::PackageInfoV2> &apps,
                               int times = 1)
    {
        std::vector<repo::LayerItem> layers;
        for (const auto &info : apps) {
            layers.push_back({ .info = info, .state = repo::LayerState::Ready });
        }
        EXPECT_CALL(*repo,
                    queryLayers(AllOf(test::availableLayers(),
                                      testing::Truly([id, arch](const repo::LayerQuery &query) {
                                          const auto &filter = query.filter();
                                          return filter && filter->id == id
                                            && filter->architecture == arch && !filter->channel
                                            && !filter->version && filter->kind == "app"
                                            && filter->modules
                                            == std::set<std::string>{ "binary", "runtime" };
                                      }))))
          .Times(times)
          .WillRepeatedly(Return(layers));
    }

    std::shared_ptr<service::PackageUpdateAction> planUpToDateApp(bool depsOnly)
    {
        auto app = testdata::id2V110;
        app.runtime.reset();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ app }));
        if (!depsOnly) {
            EXPECT_CALL(*pm, needToUpgrade(_, _, false)).WillOnce(Return(std::nullopt));
        }
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, getDefaultView(baseRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
        return service::PackageUpdateAction::create({}, depsOnly, false, *pm, *repo);
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<MockPackageManager> pm;
};

TEST_F(PackageUpdateActionTest, PrepareDoesNotReadRepositoryAndExecutionUsesCurrentApps)
{
    auto action = service::PackageUpdateAction::create({}, false, false, *pm, *repo);
    EXPECT_CALL(*repo, listLocalApps()).Times(0);
    ASSERT_TRUE(action->prepare());
    testing::Mock::VerifyAndClearExpectations(repo);

    const auto caller = std::this_thread::get_id();
    EXPECT_CALL(*repo, listLocalApps()).WillOnce([&]() {
        EXPECT_NE(std::this_thread::get_id(), caller);
        return utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>{
            std::vector<api::types::v1::PackageInfoV2>{}
        };
    });
    service::PackageTask task;
    auto executed = std::async(std::launch::async, [&] {
        return action->doAction(task);
    });
    auto result = executed.get();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeLocalNotFound));
}

TEST_F(PackageUpdateActionTest, UpgradeDefaultsToHostArchitectureAndSkipsInvalidReferences)
{
    auto app = testdata::id2V100;
    app.arch = { package::Architecture::currentCPUArchitecture().toString() };
    app.runtime.reset();
    auto invalid = app;
    invalid.version = "2.0.0";
    invalid.channel.clear();
    const auto target = package::Reference::fromPackageInfo(app).value();
    auto action = service::PackageUpdateAction::create(
      { api::types::v1::PackageManager1Package{ .id = app.id } },
      false,
      false,
      *pm,
      *repo);
    expectCurrentAppQuery(app.id, app.arch.front(), { invalid, app });
    EXPECT_CALL(*repo, getDefaultView(target)).WillOnce(Return(repo::LayerView{ { .info = app } }));
    EXPECT_CALL(*pm,
                needToUpgrade(Field(&package::FuzzyReference::arch, target.arch),
                              testing::Optional(target),
                              false))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true)).WillOnce(Return(std::nullopt));
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, UpgradeSelectsRequestedInstalledArchitecture)
{
    auto app = testdata::id2V100;
    app.runtime.reset();
    auto other = app;
    other.arch = { "arm64" };
    const auto target = package::Reference::fromPackageInfo(other).value();
    auto action = service::PackageUpdateAction::create(
      { api::types::v1::PackageManager1Package{ .arch = "arm64", .id = app.id } },
      false,
      false,
      *pm,
      *repo);
    expectCurrentAppQuery(app.id, "arm64", { other });
    EXPECT_CALL(*repo, getDefaultView(target))
      .WillOnce(Return(repo::LayerView{ { .info = other } }));
    EXPECT_CALL(*pm,
                needToUpgrade(Field(&package::FuzzyReference::arch, target.arch),
                              testing::Optional(target),
                              false))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true)).WillOnce(Return(std::nullopt));
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, UpgradeDeduplicatesResolvedReferencesInRequestOrder)
{
    auto x86 = testdata::id2V100;
    x86.runtime.reset();
    auto arm = x86;
    arm.arch = { "arm64" };

    using Request = api::types::v1::PackageManager1Package;
    const Request byArch{ .arch = "arm64", .id = arm.id };
    const Request exact{ .arch = "arm64",
                         .channel = arm.channel,
                         .id = arm.id,
                         .version = arm.version };
    const Request otherArch{ .arch = "x86_64", .id = x86.id };
    auto action = service::PackageUpdateAction::create({ byArch, byArch, otherArch, exact },
                                                       false,
                                                       false,
                                                       *pm,
                                                       *repo);
    expectCurrentAppQuery(arm.id, "arm64", { arm }, 3);
    expectCurrentAppQuery(x86.id, "x86_64", { x86 });
    for (const auto &app : { arm, x86 }) {
        const auto target = package::Reference::fromPackageInfo(app).value();
        EXPECT_CALL(*repo, getDefaultView(target))
          .WillOnce(Return(repo::LayerView{ { .info = app } }));
    }

    testing::InSequence sequence;
    for (const auto &app : { arm, x86 }) {
        const auto target = package::Reference::fromPackageInfo(app).value();
        EXPECT_CALL(*pm, needToUpgrade(_, testing::Optional(target), false))
          .WillOnce(Return(std::nullopt));
        EXPECT_CALL(*pm, needToUpgrade(_, _, true)).WillOnce(Return(std::nullopt));
    }
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, UpgradeRejectsConflictingChannelsBeforeInstallingEither)
{
    auto app = testdata::id2V100;
    app.arch = { package::Architecture::currentCPUArchitecture().toString() };
    using Request = api::types::v1::PackageManager1Package;
    auto action = service::PackageUpdateAction::create(
      { Request{ .channel = app.channel, .id = app.id, .version = app.version },
        Request{ .channel = "beta", .id = app.id, .version = app.version } },
      false,
      false,
      *pm,
      *repo);
    expectCurrentAppQuery(app.id, app.arch.front(), { app }, 2);
    EXPECT_CALL(*repo, getDefaultView(package::Reference::fromPackageInfo(app).value()))
      .WillOnce(Return(repo::LayerView{ { .info = app } }));
    EXPECT_CALL(*pm, needToUpgrade(_, _, _)).Times(0);
    ASSERT_TRUE(action->prepare());
    service::PackageTask task;
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeTargetMismatch));
}

TEST_F(PackageUpdateActionTest, UpgradeRejectsBatchIfAnApplicationWasRemovedWhileQueued)
{
    auto app = testdata::idV100;
    app.arch = { package::Architecture::currentCPUArchitecture().toString() };
    using Request = api::types::v1::PackageManager1Package;
    auto action = service::PackageUpdateAction::create(
      { Request{ .id = app.id }, Request{ .id = testdata::id2V100.id } },
      false,
      false,
      *pm,
      *repo);
    ASSERT_TRUE(action->prepare());
    expectCurrentAppQuery(app.id, app.arch.front(), { app });
    expectCurrentAppQuery(testdata::id2V100.id, app.arch.front(), {});
    EXPECT_CALL(*repo, getDefaultView(package::Reference::fromPackageInfo(app).value()))
      .WillOnce(Return(repo::LayerView{ { .info = app } }));
    EXPECT_CALL(*pm, needToUpgrade(_, _, _)).Times(0);
    service::PackageTask task;
    const auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeLocalNotFound));
}

TEST_F(PackageUpdateActionTest, UpgradeRejectsVersionChangedWhileQueued)
{
    const auto &old = testdata::id2V100;
    const auto &current = testdata::id2V110;
    auto action = service::PackageUpdateAction::create(
      { api::types::v1::PackageManager1Package{ .arch = old.arch.front(),
                                                .channel = old.channel,
                                                .id = old.id,
                                                .version = old.version } },
      false,
      false,
      *pm,
      *repo);
    ASSERT_TRUE(action->prepare());
    expectCurrentAppQuery(old.id, old.arch.front(), { current, old });
    EXPECT_CALL(*repo, getDefaultView(_)).Times(0);
    EXPECT_CALL(*pm, needToUpgrade(_, _, _)).Times(0);
    service::PackageTask task;
    const auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradeTargetMismatch));
    EXPECT_EQ(result.error().message(), package::Reference::fromPackageInfo(current)->toString());
}

TEST_F(PackageUpdateActionTest, UpgradeUsesInstalledAppChannelAndIndependentDependencyChannels)
{
    auto app = testdata::id2V100;
    app.channel = "beta";
    app.arch = { "arm64" };
    app.extensions = testdata::runtimeV100.extensions;
    app.base = "base/1.0.0";
    app.runtime = "testing:runtime/1.0.0/x86_64";
    auto action = service::PackageUpdateAction::create(
      { api::types::v1::PackageManager1Package{ .arch = app.arch.front(), .id = app.id } },
      false,
      false,
      *pm,
      *repo);
    expectCurrentAppQuery(app.id, app.arch.front(), { app });
    EXPECT_CALL(*repo, getDefaultView(package::Reference::fromPackageInfo(app).value()))
      .WillOnce(Return(repo::LayerView{ { .info = app } }));
    ASSERT_TRUE(action->prepare());
    using Fuzzy = package::FuzzyReference;
    const auto matches =
      [](const std::string &id, std::optional<std::string> channel, const std::string &arch) {
          return testing::AllOf(
            testing::Field(&Fuzzy::id, id),
            testing::Field(&Fuzzy::channel, channel),
            testing::Field(&Fuzzy::arch, package::Architecture::parse(arch).value()));
      };
    EXPECT_CALL(*pm, needToUpgrade(matches(app.id, app.channel, "arm64"), _, false))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(matches("base", std::nullopt, "arm64"), _, true))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(matches("runtime", "testing", "x86_64"), _, true))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(matches("extension", std::nullopt, "arm64"), _, false))
      .WillOnce(Return(std::nullopt));
    service::PackageTask task;
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, UpgradeUsesBaselineFromLocalAppList)
{
    auto previous = testdata::id2V100;
    previous.runtime.reset();
    auto target = testdata::id2V110;
    target.runtime.reset();
    auto oldRef = package::Reference::fromPackageInfo(previous).value();
    auto newRef = package::Reference::fromPackageInfo(target).value();
    auto action = service::PackageUpdateAction::create({}, false, false, *pm, *repo);
    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ previous }));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{
        { .info = previous, .state = repo::LayerState::Ready },
        { .info = testdata::baseV100, .state = repo::LayerState::Ready },
      }));
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(
        [&](const package::FuzzyReference &,
            const std::optional<package::Reference> &local,
            bool) -> utils::error::Result<std::optional<service::PackageManager::UpgradePlan>> {
            EXPECT_EQ(local, oldRef);
            return makeUpgradePlan(package::ReferenceWithRepo{ .reference = newRef },
                                   std::vector<std::string>{ "binary", "develop" });
        });
    EXPECT_CALL(*pm, needToUpgrade(_, _, true)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "binary", nlohmann::json(target).dump() }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "develop" }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
    });
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary", "develop"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(newRef, testing::_)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm,
                pruneUnusedDependencies(testing::UnorderedElementsAre(
                  package::Reference::fromPackageInfo(testdata::baseV100).value())))
      .WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, Update)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        testdata::idV100,
        testdata::id2V100,
      }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{
        { .info = testdata::idV100, .state = repo::LayerState::Ready },
        { .info = testdata::id2V100, .state = repo::LayerState::Ready },
        { .info = testdata::baseV100, .state = repo::LayerState::Ready },
        { .info = testdata::runtimeV100, .state = repo::LayerState::Ready },
      }));
    bool baseActivated = false;
    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      // id1: app has no updates
      .WillOnce(Return(std::nullopt))
      // id1: runtime's extension has no updates
      .WillOnce(Return(std::nullopt))
      // id2: app has updates
      .WillOnce(Return(makeUpgradePlan(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary", "develop" })))
      // id2's dependencies: runtime's extension has no updates
      .WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // id1: base has updates
      .WillOnce(Return(makeUpgradePlan(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:base/1.0.1/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // id1: runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)))
      // id2's dependencies: base has no updates
      .WillOnce(DoAll(testing::InvokeWithoutArgs([&] {
                          EXPECT_TRUE(baseActivated);
                      }),
                      SetArgReferee<1>(*baseRef),
                      Return(std::nullopt)))
      // id2's dependencies: runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::baseV101).dump() }))
      .WillOnce(Return(repo::RefMetaData{ "rev2", nlohmann::json(testdata::id2V110).dump() }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev3", nlohmann::json(testdata::id2V110).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }
        };
    });

    EXPECT_CALL(*repo, getLayerItem(*baseRef, "binary"))
      .WillOnce([](auto &&...) -> utils::error::Result<repo::LayerItem> {
          LINGLONG_TRACE("updated dependency not installed yet");
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .Times(2)
      .WillRepeatedly(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));

    testing::Sequence installation;
    EXPECT_CALL(*repo, prepareModules(_, *baseRef, testing::ElementsAre("binary"), _, _, _))
      .InSequence(installation)
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(*baseRef, testing::_))
      .InSequence(installation)
      .WillOnce([&](auto &&...) {
          baseActivated = true;
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*repo,
                prepareModules(_,
                               package::Reference::fromPackageInfo(testdata::id2V110).value(),
                               testing::ElementsAre("binary", "develop"),
                               _,
                               _,
                               _))
      .InSequence(installation)
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm,
                pruneUnusedDependencies(testing::UnorderedElementsAre(
                  package::Reference::fromPackageInfo(testdata::baseV100).value(),
                  *runtimeRef)))
      .WillOnce([](const auto &) -> utils::error::Result<void> {
          return LINGLONG_OK;
      });

    EXPECT_CALL(
      *pm,
      publishRef(package::Reference::fromPackageInfo(testdata::id2V110).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, BatchKeepsTheFirstSnapshotEvenWhenNoDependenciesWereInstalled)
{
    auto first = testdata::idV100;
    auto second = testdata::id2V100;
    first.runtime.reset();
    second.runtime.reset();
    auto otherBase = testdata::baseV100;
    otherBase.id = "other";
    second.base = otherBase.id;
    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ first, second }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{
        { .info = first, .state = repo::LayerState::Ready },
        { .info = second, .state = repo::LayerState::Ready },
      }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](const auto &) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
    });

    testing::InSequence sequence;
    for (const auto &base : { testdata::baseV100, otherBase }) {
        const auto ref = package::Reference::fromPackageInfo(base).value();
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          .WillOnce(Return(makeUpgradePlan({ .reference = ref }, { "binary" })));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ base.id, nlohmann::json(base).dump() }));
        EXPECT_CALL(*repo, prepareModules(_, ref, _, _, _, _))
          .WillOnce(Return(utils::error::Result<void>{}));
        EXPECT_CALL(*pm, publishRef(ref, _)).WillOnce(Return(utils::error::Result<void>{}));
    }

    auto action = service::PackageUpdateAction::create({}, true, false, *pm, *repo);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateActionTest, SkipPruneWhenNothingChanged)
{
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);

    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV100);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      // app has no updates
      .WillOnce(Return(std::nullopt))
      // runtime's extension has no updates
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // base has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*baseRef), Return(std::nullopt)))
      // runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV100 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, DoesNotCleanOtherVersionsWithoutAnApplicationUpdate)
{
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    for (const bool depsOnly : { false, true }) {
        SCOPED_TRACE(depsOnly);
        auto action = planUpToDateApp(depsOnly);

        service::PackageTask task;

        ASSERT_TRUE(action->prepare());
        auto result = action->doAction(task);
        ASSERT_TRUE(result) << result.error().message();
    }
}

TEST_F(PackageUpdateActionTest, SkipDependencyAndObjectPruningWhenAutoPruneDisabled)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           true,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(makeUpgradePlan(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // runtime's extension has no updates
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(DoAll(SetArgReferee<1>(*baseRef), Return(std::nullopt)))
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::id2V110).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillOnce(Return(repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }));
    EXPECT_CALL(*repo, getDefaultView(*baseRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
    EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
      .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(
      *pm,
      publishRef(package::Reference::fromPackageInfo(testdata::id2V110).value(), testing::_))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task;

    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, InstallChangedDependencyAndPruneUnusedWhenAppUpdated)
{
    // Switching the updated app to a new base can also displace the version used
    // by an application outside the update request.
    auto previousBase = testdata::baseV100;
    previousBase.id = "previous-base";
    auto previous = testdata::id2V100;
    previous.base = previousBase.id;
    auto other = testdata::idV100;
    other.base = testdata::baseV100.id;
    for (const bool activationSucceeds : { true, false }) {
        SCOPED_TRACE(activationSucceeds);
        auto action = service::PackageUpdateAction::create(
          std::vector<api::types::v1::PackageManager1Package>(),
          false,
          false,
          *pm,
          *repo);

        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ previous }));

        EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
          .WillOnce(Return(repo::LayerView{
            { .info = testdata::baseV100, .state = repo::LayerState::Ready },
            { .info = previousBase, .state = repo::LayerState::Ready },
            { .info = previous, .state = repo::LayerState::Ready },
            { .info = other, .state = repo::LayerState::Ready },
          }));
        auto res = action->prepare();
        ASSERT_TRUE(res.has_value());

        auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
        ASSERT_TRUE(runtimeRef.has_value());

        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce(Return(makeUpgradePlan(
            package::ReferenceWithRepo{
              .repo = api::types::v1::Repo{ .name = "repo" },
              .reference = package::Reference::parse("main:id2/1.1.0/x86_64").value() },
            std::vector<std::string>{ "binary" })))
          // runtime's extension has no updates
          .WillOnce(Return(std::nullopt));
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          // the updated app requires a new base
          .WillOnce(Return(makeUpgradePlan(
            package::ReferenceWithRepo{
              .repo = api::types::v1::Repo{ .name = "repo" },
              .reference = package::Reference::parse("main:base/1.0.1/x86_64").value() },
            std::vector<std::string>{ "binary" })))
          .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::id2V110).dump() }))
          .WillOnce(Return(repo::RefMetaData{ "rev2", nlohmann::json(testdata::baseV101).dump() }));
        EXPECT_CALL(*repo, getRefStatistics(_))
          .Times(2)
          .WillRepeatedly([](const repo::RefMetaData &) {
              return utils::error::Result<repo::RefStatistics>{
                  repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }
              };
          });
        EXPECT_CALL(*repo, getDefaultView(*runtimeRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::runtimeV100 } }));
        EXPECT_CALL(*repo, prepareModules(_, _, testing::ElementsAre("binary"), _, _, _))
          .Times(activationSucceeds ? 2 : 1)
          .WillRepeatedly([](service::Task &,
                             const package::Reference &,
                             const std::vector<std::string> &,
                             const repo::ModuleSources &,
                             repo::LayerView *,
                             repo::AppVersionPolicy) {
              return utils::error::Result<void>{};
          });
        EXPECT_CALL(
          *pm,
          publishRef(package::Reference::fromPackageInfo(testdata::baseV101).value(), testing::_))
          .WillOnce([activationSucceeds](const auto &,
                                         const repo::LayerView &) -> utils::error::Result<void> {
              LINGLONG_TRACE("activate updated dependency");
              if (!activationSucceeds) {
                  return LINGLONG_ERR("dependency activation failed");
              }
              return LINGLONG_OK;
          });
        const auto target = package::Reference::fromPackageInfo(testdata::id2V110).value();
        if (activationSucceeds) {
            testing::InSequence sequence;
            EXPECT_CALL(*pm, publishRef(target, testing::_))
              .WillOnce(Return(utils::error::Result<void>{}));
            EXPECT_CALL(*pm,
                        pruneUnusedDependencies(testing::UnorderedElementsAre(
                          package::Reference::fromPackageInfo(previousBase).value(),
                          package::Reference::fromPackageInfo(testdata::baseV100).value())))
              .WillOnce(Return(utils::error::Result<void>{}));
        } else {
            EXPECT_CALL(*pm, publishRef(target, testing::_)).Times(0);
            EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
        }
        EXPECT_CALL(*repo, prune()).Times(0);

        service::PackageTask task;

        res = action->doAction(task);
        EXPECT_EQ(res.has_value(), activationSucceeds);
    }
}

TEST_F(PackageUpdateActionTest, SendMessageWhenAppUpdateFails)
{
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    LINGLONG_TRACE("send update failure message");

    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    MockPackageTask task;
    EXPECT_FALSE(task.monitorsDownloads());
    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce([&](const auto &, auto &, bool)
                  -> utils::error::Result<std::optional<service::PackageManager::UpgradePlan>> {
          LINGLONG_TRACE("check monitor during update");
          EXPECT_FALSE(task.monitorsDownloads());
          return LINGLONG_ERR("update error");
      });
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

    EXPECT_CALL(task, sendMessage(HasSubstr("failed to update app id1: update error")));

    res = action->doAction(task);
    ASSERT_FALSE(res.has_value());
    EXPECT_FALSE(task.monitorsDownloads());
}

TEST_F(PackageUpdateActionTest, BothModesReportPartialFailureWhenOtherAppIsUpToDate)
{
    int argc = 0;
    QCoreApplication application(argc, nullptr);
    using UpgradeResult = utils::error::Result<std::optional<service::PackageManager::UpgradePlan>>;
    for (const bool downloadOnly : { false, true }) {
        SCOPED_TRACE(downloadOnly);
        auto app = testdata::id2V110;
        app.runtime.reset();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100, app }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce([](auto &&...) -> UpgradeResult {
              LINGLONG_TRACE("cannot prepare the first application");
              return LINGLONG_ERR("update unavailable");
          })
          .WillOnce(Return(std::nullopt));
        EXPECT_CALL(*pm, needToUpgrade(_, _, true))
          .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
        EXPECT_CALL(*repo, getDefaultView(baseRef))
          .WillOnce(Return(repo::LayerView{ { .info = testdata::baseV101 } }));
        EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
        EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
        EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
        EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

        auto action =
          service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
        ASSERT_TRUE(action->prepare());
        QStringList messages;
        QVariantMap result;
        service::PackageTaskQueue queue(nullptr);
        auto cleanup = utils::finally::finally([&] {
            queue.wait();
        });
        auto created = queue.addPackageTask([&](service::Task &task) {
            auto executed = action->doAction(dynamic_cast<service::PackageTask &>(task));
            // Only the download job can report the final result in download-only mode.
            EXPECT_EQ(executed.has_value(), downloadOnly);
            return executed;
        });
        ASSERT_TRUE(created);
        QObject::connect(&created->get(),
                         &service::PackageTask::TaskEvent,
                         &application,
                         [&](const QString &event, const QVariantMap &data) {
                             if (event == "message") {
                                 messages.push_back(data.value("message").toString());
                             }
                         });
        QObject::connect(&created->get(),
                         &service::PackageTask::TaskFinished,
                         &application,
                         [&](const QVariantMap &value) {
                             EXPECT_EQ(created->get().state(), api::types::v1::State::Failed);
                             result = value;
                         });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (result.empty() && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        ASSERT_FALSE(result.empty());
        EXPECT_EQ(result.value("code").toInt(),
                  static_cast<int>(utils::error::ErrorCode::AppUpgradePartialFailed));
        EXPECT_EQ(result.value("message").toString().toStdString(),
                  downloadOnly ? "Failed to prepare update downloads (1/2): id1"
                               : "Failed to update applications (1/2): id1");
        EXPECT_THAT(messages,
                    testing::ElementsAre(downloadOnly
                                           ? "failed to prepare update for id1: update unavailable"
                                           : "failed to update app id1: update unavailable"));
    }
}

TEST_F(PackageUpdateActionTest, PartialDependencyUpgradePrunesAfterSuccessfulActivation)
{
    auto second = testdata::id2V100;
    second.runtime.reset();
    const auto oldBase = package::Reference::fromPackageInfo(testdata::baseV100).value();
    const auto newBase = package::Reference::fromPackageInfo(testdata::baseV101).value();
    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100, second }));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce([](auto &&...)
                  -> utils::error::Result<std::optional<service::PackageManager::UpgradePlan>> {
          LINGLONG_TRACE("first dependency unavailable");
          return LINGLONG_ERR("update unavailable");
      })
      .WillOnce(Return(makeUpgradePlan({ .reference = newBase }, { "binary" })));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev", nlohmann::json(testdata::baseV101).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce(Return(repo::RefStatistics{}));
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers()))
      .WillOnce(Return(repo::LayerView{
        { .info = second, .state = repo::LayerState::Ready },
        { .info = testdata::baseV100, .state = repo::LayerState::Ready },
      }));
    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, newBase, _, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(newBase, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnusedDependencies(testing::ElementsAre(oldBase)))
      .WillOnce(Return(utils::error::Result<void>{}));

    auto action = service::PackageUpdateAction::create({}, true, false, *pm, *repo);
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppUpgradePartialFailed));
}

TEST_F(PackageUpdateActionTest, BothModesFailWhenEveryApplicationFails)
{
    using UpgradeResult = utils::error::Result<std::optional<service::PackageManager::UpgradePlan>>;
    for (const bool downloadOnly : { false, true }) {
        SCOPED_TRACE(downloadOnly);
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(
            std::vector<api::types::v1::PackageInfoV2>{ testdata::idV100, testdata::id2V100 }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .Times(2)
          .WillRepeatedly([](auto &&...) -> UpgradeResult {
              LINGLONG_TRACE("cannot prepare application updates");
              return LINGLONG_ERR("update unavailable");
          });
        EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
        EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);

        MockPackageTask task;
        EXPECT_CALL(task, sendMessage(HasSubstr("id1: update unavailable")));
        EXPECT_CALL(task, sendMessage(HasSubstr("id2: update unavailable")));
        auto action =
          service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
        ASSERT_TRUE(action->prepare());
        auto result = action->doAction(task);
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(),
                  static_cast<int>(utils::error::ErrorCode::AppUpgradeFailed));
        EXPECT_NE(result.error().message().find(downloadOnly ? "all apps failed to prepare"
                                                             : "all apps failed to upgrade"),
                  std::string::npos);
    }
}

class PackageUpdateFlowTest : public PackageUpdateActionTest
{
protected:
    std::shared_ptr<service::PackageUpdateAction> planUpdate(bool updateBase,
                                                             bool downloadOnly = false)
    {
        auto previous = testdata::id2V100;
        previous.runtime.reset();
        auto target = testdata::id2V110;
        target.runtime.reset();
        const auto appRef = package::Reference::fromPackageInfo(target).value();
        const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
        EXPECT_CALL(*repo, listLocalApps())
          .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ previous }));
        EXPECT_CALL(*pm, needToUpgrade(_, _, false))
          .WillOnce(Return(makeUpgradePlan(
            package::ReferenceWithRepo{ .repo = { .name = "repo" }, .reference = appRef },
            std::vector<std::string>{ "binary" })));
        if (updateBase) {
            EXPECT_CALL(*pm, needToUpgrade(_, _, true))
              .WillOnce(Return(makeUpgradePlan(
                package::ReferenceWithRepo{ .repo = { .name = "repo" }, .reference = baseRef },
                std::vector<std::string>{ "binary" })));
        } else {
            EXPECT_CALL(*pm, needToUpgrade(_, _, true))
              .WillOnce(DoAll(SetArgReferee<1>(baseRef), Return(std::nullopt)));
            EXPECT_CALL(*repo, getDefaultView(baseRef))
              .WillOnce(Return(repo::LayerView{
                { .info = testdata::baseV101, .state = repo::LayerState::Ready } }));
        }
        EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
          .Times(updateBase ? 2 : 1)
          .WillRepeatedly([target, appRef](const auto &source, auto &&...) {
              const auto &info = source.reference == appRef ? target : testdata::baseV101;
              return utils::error::Result<repo::RefMetaData>{
                  repo::RefMetaData{ source.reference.id, nlohmann::json(info).dump() }
              };
          });
        EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](auto &&...) {
            return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{} };
        });
        ON_CALL(*repo, prepareModules(_, _, _, _, _, _)).WillByDefault([](auto &&...) {
            return utils::error::Result<void>{};
        });
        ON_CALL(*pm, publishRef(_, _)).WillByDefault([](auto &&...) {
            return utils::error::Result<void>{};
        });
        return service::PackageUpdateAction::create({}, false, false, *pm, *repo, downloadOnly);
    }
};

TEST_F(PackageUpdateFlowTest, DownloadProgressIncludesDependenciesAndWaitsForSuccessfulCompletion)
{
    service::PackageTask task;
    auto action = planUpdate(true);
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](auto &&...) {
        return utils::error::Result<repo::RefStatistics>{ repo::RefStatistics{ .needed_archived =
                                                                                 100 } };
    });
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _, _))
      .WillOnce([&task](service::Task &progress, auto &&...) {
          progress.reportDataProgress(200, 100);
          EXPECT_DOUBLE_EQ(task.percentage(), 49.5);
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _, _))
      .WillOnce([&task](service::Task &progress, auto &&...) {
          progress.reportDataProgress(200, 200);
          EXPECT_DOUBLE_EQ(task.percentage(), 99);
          EXPECT_FALSE(task.isTaskDone());
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, cleanupOtherAppVersions(appRef)).WillOnce([](auto &&...) {
        return utils::error::Result<bool>{ false };
    });

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
    EXPECT_DOUBLE_EQ(task.percentage(), 100);
    EXPECT_FALSE(task.isTaskDone());
}

TEST_F(PackageUpdateFlowTest, CleanupFailureDoesNotFailAnAlreadyActivatedUpgrade)
{
    LINGLONG_TRACE("old version cleanup failure after successful activation");
    auto action = planUpdate(false);
    const auto targetRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    bool activated = false;
    EXPECT_CALL(*pm, publishRef(targetRef, _)).WillOnce([&](auto &&...) {
        activated = true;
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, uninstallRef(_)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(targetRef))
      .WillOnce(Return(LINGLONG_ERR("old cleanup failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(targetRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    EXPECT_TRUE(activated);
    EXPECT_TRUE(result) << result.error().message();
}

TEST_F(PackageUpdateFlowTest, SuccessfulDependencyRunsHooksBeforeApplicationFailure)
{
    LINGLONG_TRACE("dependency is active before application download fails");
    auto action = planUpdate(true);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    bool dependencyActive = false;
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(baseRef, _)).WillOnce([&](auto &&...) {
        dependencyActive = true;
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _, _))
      .WillOnce(Return(LINGLONG_ERR("application download failed")));
    EXPECT_CALL(*pm, executePostInstallHooks(appRef, _)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(baseRef, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    EXPECT_FALSE(result);
    EXPECT_TRUE(dependencyActive);
}

TEST_F(PackageUpdateFlowTest, HooksRunImmediatelyAfterEachActivationAndBeforeCleanup)
{
    LINGLONG_TRACE("hooks follow each successful activation");
    auto action = planUpdate(true);
    const auto appRef = package::Reference::fromPackageInfo(testdata::id2V110).value();
    const auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101).value();
    testing::InSequence sequence;
    EXPECT_CALL(*repo, prepareModules(_, baseRef, _, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(baseRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(baseRef, "binary"))
      .WillOnce(Return(LINGLONG_ERR("dependency hook failed")));
    EXPECT_CALL(*repo, prepareModules(_, appRef, _, _, _, _))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, publishRef(appRef, _)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(appRef, "binary"))
      .WillOnce(Return(LINGLONG_ERR("application hook failed")));
    EXPECT_CALL(*pm, cleanupOtherAppVersions(appRef))
      .WillOnce(Return(utils::error::Result<bool>{ true }));
    service::PackageTask task;
    ASSERT_TRUE(action->prepare());
    EXPECT_TRUE(action->doAction(task));
}

TEST_F(PackageUpdateFlowTest, DownloadOnlyDoActionCanBeCancelledAfterPlanningWithoutDeploying)
{
    int argc = 0;
    QCoreApplication app(argc, nullptr);
    auto action = planUpdate(true, true);
    EXPECT_CALL(*repo, queryLayers(test::dependencyLayers())).Times(0);
    EXPECT_CALL(*pm, pruneUnusedDependencies(_)).Times(0);
    EXPECT_CALL(*repo, prepareModules(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(*pm, publishRef(_, _)).Times(0);
    EXPECT_CALL(*pm, cleanupOtherAppVersions(_)).Times(0);
    EXPECT_CALL(*pm, executePostInstallHooks(_, _)).Times(0);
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

} // namespace
