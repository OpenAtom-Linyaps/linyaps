/*
 * SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/common/serialize/json.h"
#include "linglong/package_manager/package_manager.h"
#include "linglong/package_manager/package_update.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/container_builder.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <QMetaMethod>
#include <QObject>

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

namespace testdata {

api::types::v1::ApplicationDBusPermissions makeDBusPermissions(std::vector<std::string> talk)
{
    api::types::v1::ApplicationDBusPermissions permissions;
    permissions.session = api::types::v1::ApplicationDBusPolicy{};
    permissions.session->talk = std::move(talk);
    return permissions;
}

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

    MOCK_METHOD((utils::error::Result<
                  std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>>),
                needToUpgrade,
                (const package::FuzzyReference &fuzzy,
                 std::optional<package::Reference> &local,
                 bool installIfMissing),
                (override));

    MOCK_METHOD(utils::error::Result<void>,
                installRefModule,
                (service::Task & task,
                 const package::ReferenceWithRepo &ref,
                 const std::string &module),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                switchAppVersion,
                (const package::Reference &oldRef,
                 const package::Reference &newRef,
                 bool removeOld),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>, pruneUnused, (), (override, noexcept));

    MOCK_METHOD(utils::error::Result<void>,
                executePostInstallHooks,
                (const package::Reference &ref),
                (override, noexcept));
};

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(
            path, api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 })
    {
    }

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>,
                listLocalApps,
                (),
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

    MOCK_METHOD(utils::error::Result<void>, mergeModules, (), (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<void>, prune, (), (override));
};

class MockPackageTask : public service::PackageTask
{
public:
    MockPackageTask()
        : service::PackageTask({})
    {
    }

    bool monitorsDownloads() const
    {
        return isSignalConnected(QMetaMethod::fromSignal(&service::PackageTask::DataArrived));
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
        EXPECT_CALL(*pm, executePostInstallHooks(_))
          .Times(testing::AnyNumber())
          .WillRepeatedly([](const package::Reference &) {
              return utils::error::Result<void>{};
          });
    }

    void TearDown() override
    {
        pm.reset();
        cli.reset();
        tempDir.reset();
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<ocppi::cli::crun::Crun> cli;
    runtime::ContainerBuilder *containerBuilder{ nullptr };
    MockRepo *repo{ nullptr };
    std::unique_ptr<MockPackageManager> pm;
};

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

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      // id1: app has no updates
      .WillOnce(Return(std::nullopt))
      // id1: runtime's extension has no updates
      .WillOnce(Return(std::nullopt))
      // id2: app has updates
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary", "develop" })))
      // id2's dependencies: runtime's extension has no updates
      .WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // id1: base has updates
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:base/1.0.1/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // id1: runtime has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)))
      // id2's dependencies: base has no updates
      .WillOnce(DoAll(SetArgReferee<1>(*baseRef), Return(std::nullopt)))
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

    EXPECT_CALL(*repo, getLayerItem(_, _))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = testdata::runtimeV100,
        } }))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = testdata::baseV101,
        } }))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = testdata::runtimeV100,
        } }));

    EXPECT_CALL(*pm, installRefModule(_, _, _))
      .WillRepeatedly([](service::Task &, const package::ReferenceWithRepo &, const std::string &) {
          return utils::error::Result<void>{};
      });

    EXPECT_CALL(*repo, mergeModules()).Times(2).WillRepeatedly([]() {
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, pruneUnused()).WillOnce([]() -> utils::error::Result<void> {
        return LINGLONG_OK;
    });

    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));

    service::PackageTask task({});
    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, SkipPruneWhenNothingChanged)
{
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
    EXPECT_CALL(*repo, getLayerItem(_, _))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = testdata::baseV100 } }))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*repo, mergeModules()).Times(0);
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, PruneRepositoryWhenAutoPruneDisabled)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           true,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto baseRef = package::Reference::fromPackageInfo(testdata::baseV101);
    ASSERT_TRUE(baseRef.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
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
    EXPECT_CALL(*repo, getLayerItem(_, _))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = testdata::baseV101 } }))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).WillOnce(Return(utils::error::Result<void>{}));

    service::PackageTask task({});
    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, InstallChangedDependencyAndPruneUnusedWhenAppUpdated)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));

    auto res = action->prepare();
    ASSERT_TRUE(res.has_value());

    auto runtimeRef = package::Reference::fromPackageInfo(testdata::runtimeV100);
    ASSERT_TRUE(runtimeRef.has_value());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      // runtime's extension has no updates
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      // the updated app requires a new base
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:base/1.0.1/x86_64").value() },
        std::vector<std::string>{ "binary" })))
      .WillOnce(DoAll(SetArgReferee<1>(*runtimeRef), Return(std::nullopt)));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(testdata::id2V110).dump() }))
      .WillOnce(Return(repo::RefMetaData{ "rev2", nlohmann::json(testdata::baseV101).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(2).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1024, .needed_archived = 512 }
        };
    });
    EXPECT_CALL(*repo, getLayerItem(_, _))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = testdata::runtimeV100 } }));
    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .Times(2)
      .WillRepeatedly([](service::Task &, const package::ReferenceWithRepo &, const std::string &) {
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    res = action->doAction(task);
    ASSERT_TRUE(res.has_value());
}

TEST_F(PackageUpdateActionTest, SendMessageWhenAppUpdateFails)
{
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
      .WillOnce(
        [&](const auto &, auto &, bool)
          -> utils::error::Result<
            std::optional<std::pair<package::ReferenceWithRepo, std::vector<std::string>>>> {
            LINGLONG_TRACE("check monitor during update");
            EXPECT_TRUE(task.monitorsDownloads());
            return LINGLONG_ERR("update error");
        });
    EXPECT_CALL(*pm, pruneUnused()).Times(0);

    EXPECT_CALL(task, sendMessage(HasSubstr("failed to update app id1: update error")));

    res = action->doAction(task);
    ASSERT_FALSE(res.has_value());
    EXPECT_FALSE(task.monitorsDownloads());
}

TEST_F(PackageUpdateActionTest, UpgradePromptsForAddedDBusPermissionsAndRejects)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    auto oldInfo = testdata::id2V100;
    oldInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A" }),
    };
    auto newInfo = testdata::id2V110;
    newInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A", "org.example.B" }),
    };

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ oldInfo }));
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(Return(std::nullopt))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(newInfo).dump() }));
    EXPECT_CALL(*repo, getLayerItem(_, "binary"))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldInfo } }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*pm, installRefModule(_, _, _)).Times(0);
    EXPECT_CALL(*repo, mergeModules()).Times(0);
    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).Times(0);
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    bool prompted = false;
    api::types::v1::PackageManager1RequestInteractionAdditionalMessage captured;
    QObject::connect(
      &task,
      &service::PackageTask::RequestInteraction,
      [&](const QString &interactionId, int messageType, const QVariantMap &message) {
          prompted = true;
          EXPECT_EQ(messageType, static_cast<int>(api::types::v1::InteractionMessageType::Install));
          auto parsed = common::serialize::fromQVariantMap<
            api::types::v1::PackageManager1RequestInteractionAdditionalMessage>(message);
          ASSERT_TRUE(parsed);
          captured = *parsed;
          task.ReplyInteraction(
            interactionId,
            common::serialize::toQVariantMap(api::types::v1::InteractionReply{ .action = "no" }));
      });

    auto result = action->doAction(task);
    EXPECT_FALSE(result);
    EXPECT_TRUE(prompted);
    EXPECT_EQ(task.state(), api::types::v1::State::Canceled);
    EXPECT_EQ(captured.localRef, "main:id2/1.0.0/x86_64");
    EXPECT_EQ(captured.remoteRef, "main:id2/1.1.0/x86_64");
    ASSERT_TRUE(captured.permissions);
    EXPECT_EQ(captured.permissions->appID, "id2");
    ASSERT_TRUE(captured.permissions->dbus);
    ASSERT_TRUE(captured.permissions->dbus->session);
    EXPECT_EQ(captured.permissions->dbus->session->talk,
              (std::vector<std::string>{ "org.example.B" }));
}

TEST_F(PackageUpdateActionTest, UpgradePromptsPerModuleAddedDBusPermissions)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    auto oldBinaryInfo = testdata::id2V100;
    oldBinaryInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A" }),
    };
    auto newBinaryInfo = testdata::id2V110;
    newBinaryInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A" }),
    };

    auto oldDevelopInfo = testdata::id2V100;
    oldDevelopInfo.packageInfoV2Module = "develop";
    oldDevelopInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.B" }),
    };
    auto newDevelopInfo = testdata::id2V110;
    newDevelopInfo.packageInfoV2Module = "develop";
    newDevelopInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.B", "org.example.C" }),
    };

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ oldBinaryInfo }));
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary", "develop" })));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(Return(std::nullopt))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(newBinaryInfo).dump() }));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(newDevelopInfo).dump() }));
    EXPECT_CALL(*repo, getLayerItem(_, "binary"))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldBinaryInfo } }));
    EXPECT_CALL(*repo, getLayerItem(_, "develop"))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldDevelopInfo } }));
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*pm, installRefModule(_, _, _)).Times(0);
    EXPECT_CALL(*repo, mergeModules()).Times(0);
    EXPECT_CALL(*pm, switchAppVersion(_, _, _)).Times(0);
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    bool prompted = false;
    api::types::v1::PackageManager1RequestInteractionAdditionalMessage captured;
    QObject::connect(
      &task,
      &service::PackageTask::RequestInteraction,
      [&](const QString &interactionId, int messageType, const QVariantMap &message) {
          prompted = true;
          EXPECT_EQ(messageType, static_cast<int>(api::types::v1::InteractionMessageType::Install));
          auto parsed = common::serialize::fromQVariantMap<
            api::types::v1::PackageManager1RequestInteractionAdditionalMessage>(message);
          ASSERT_TRUE(parsed);
          captured = *parsed;
          task.ReplyInteraction(
            interactionId,
            common::serialize::toQVariantMap(api::types::v1::InteractionReply{ .action = "no" }));
      });

    auto result = action->doAction(task);
    EXPECT_FALSE(result);
    EXPECT_TRUE(prompted);
    EXPECT_EQ(task.state(), api::types::v1::State::Canceled);
    EXPECT_EQ(captured.localRef, "main:id2/1.0.0/x86_64");
    EXPECT_EQ(captured.remoteRef, "main:id2/1.1.0/x86_64");
    ASSERT_TRUE(captured.permissions);
    EXPECT_EQ(captured.permissions->appID, "id2");
    ASSERT_TRUE(captured.permissions->dbus);
    ASSERT_TRUE(captured.permissions->dbus->session);
    EXPECT_EQ(captured.permissions->dbus->session->talk,
              (std::vector<std::string>{ "org.example.C" }));
}

TEST_F(PackageUpdateActionTest, UpgradeWithUnchangedDBusPermissionsDoesNotPrompt)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    auto oldInfo = testdata::id2V100;
    oldInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A" }),
    };
    auto newInfo = testdata::id2V110;
    newInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "org.example.A" }),
    };

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ oldInfo }));
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(Return(std::nullopt))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(newInfo).dump() }));
    EXPECT_CALL(*repo, getLayerItem(_, "binary"))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldInfo } }));
    EXPECT_CALL(*repo, getRefStatistics(_))
      .WillOnce(Return(utils::error::Result<repo::RefStatistics>{
        repo::RefStatistics{ .archived = 1024, .needed_archived = 512 } }));
    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    int prompts = 0;
    QObject::connect(
      &task,
      &service::PackageTask::RequestInteraction,
      [&](const QString &interactionId, int, const QVariantMap &) {
          ++prompts;
          task.ReplyInteraction(
            interactionId,
            common::serialize::toQVariantMap(api::types::v1::InteractionReply{ .action = "yes" }));
      });

    auto result = action->doAction(task);
    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(prompts, 0);
    EXPECT_EQ(task.state(), api::types::v1::State::Succeed);
}

TEST_F(PackageUpdateActionTest, RejectsInvalidDBusPermissionsBeforeUpgrade)
{
    auto action =
      service::PackageUpdateAction::create(std::vector<api::types::v1::PackageManager1Package>(),
                                           false,
                                           false,
                                           *pm,
                                           *repo);

    auto newInfo = testdata::id2V110;
    newInfo.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .dbus = testdata::makeDBusPermissions({ "bad name" }),
    };

    EXPECT_CALL(*repo, listLocalApps())
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ testdata::id2V100 }));
    ASSERT_TRUE(action->prepare());

    EXPECT_CALL(*pm, needToUpgrade(_, _, false))
      .WillOnce(Return(std::make_pair(
        package::ReferenceWithRepo{ .repo = api::types::v1::Repo{ .name = "repo" },
                                    .reference =
                                      package::Reference::parse("main:id2/1.1.0/x86_64").value() },
        std::vector<std::string>{ "binary" })));
    EXPECT_CALL(*pm, needToUpgrade(_, _, true))
      .WillOnce(Return(std::nullopt))
      .WillOnce(Return(std::nullopt));
    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev1", nlohmann::json(newInfo).dump() }));
    EXPECT_CALL(*repo, getLayerItem(_, _)).Times(0);
    EXPECT_CALL(*repo, getRefStatistics(_)).Times(0);
    EXPECT_CALL(*pm, installRefModule(_, _, _)).Times(0);
    EXPECT_CALL(*repo, mergeModules()).Times(0);
    EXPECT_CALL(*pm, switchAppVersion(_, _, _)).Times(0);
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).Times(0);

    service::PackageTask task({});
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("D-Bus"));
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid"));
}

} // namespace
