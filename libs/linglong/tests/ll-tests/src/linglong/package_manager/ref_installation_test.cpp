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
#include "linglong/package_manager/ref_installation.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/repo/remote_packages.h"
#include "linglong/runtime/container_builder.h"
#include "ocppi/cli/crun/Crun.hpp"

#include <nlohmann/json.hpp>

#include <QMetaMethod>

namespace {

using namespace linglong;
using ::testing::_;
using ::testing::AllOf;
using ::testing::Field;
using ::testing::Return;

api::types::v1::ApplicationDBusPermissions makeDBusPermissions(std::vector<std::string> talk)
{
    api::types::v1::ApplicationDBusPermissions permissions;
    permissions.session = api::types::v1::ApplicationDBusPolicy{};
    permissions.session->talk = std::move(talk);
    return permissions;
}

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

    MOCK_METHOD(utils::error::Result<void>,
                applyApp,
                (const package::Reference &ref, const std::optional<std::string> &module),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<std::optional<package::ReferenceWithRepo>>,
                needToInstall,
                (const std::string &refStr, std::optional<std::string> channel),
                (override));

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

    MOCK_METHOD(utils::error::Result<package::Reference>,
                latestLocalReference,
                (const package::FuzzyReference &fuzzyRef),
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

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::RepositoryCacheLayersItem>>,
                listLocalBy,
                (const repo::repoCacheQuery &query),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefMetaData>,
                fetchRefMetaData,
                (const package::ReferenceWithRepo &ref, const std::string &module, bool fetchInfo),
                (override, noexcept));

    MOCK_METHOD(utils::error::Result<repo::RefStatistics>,
                getRefStatistics,
                (const repo::RefMetaData &meta),
                (override, const, noexcept));

    MOCK_METHOD(utils::error::Result<void>, mergeModules, (), (override, const, noexcept));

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

class DownloadTrackingTask : public service::PackageTask
{
public:
    DownloadTrackingTask()
        : PackageTask({})
    {
    }

    bool monitorsDownloads() const
    {
        return isSignalConnected(QMetaMethod::fromSignal(&service::PackageTask::DataArrived));
    }
};

TEST_F(RefInstallationTest, DisconnectsDownloadMonitorWhenPreparationFails)
{
    LINGLONG_TRACE("release download monitor on preparation failure");
    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, {}, std::nullopt);
    DownloadTrackingTask task;
    EXPECT_FALSE(task.monitorsDownloads());
    EXPECT_CALL(*repo, latestLocalReference(_))
      .WillOnce([&](const auto &) -> utils::error::Result<package::Reference> {
          LINGLONG_TRACE("check monitor during preparation");
          EXPECT_TRUE(task.monitorsDownloads());
          return LINGLONG_ERR("not installed");
      });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _))
      .WillOnce(Return(LINGLONG_ERR("remote unavailable")));

    EXPECT_FALSE(action->doAction(task));
    EXPECT_FALSE(task.monitorsDownloads());
}

TEST_F(RefInstallationTest, InstallApp)
{
    LINGLONG_TRACE("InstallApp");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "binary" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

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
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(info).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    bool modulesMerged = false;
    bool appApplied = false;
    EXPECT_CALL(*pm, applyApp(_, ::testing::Eq(std::optional<std::string>{})))
      .WillOnce([&appApplied, &modulesMerged](const auto &, const auto &) {
          EXPECT_TRUE(modulesMerged);
          appApplied = true;
          return utils::error::Result<void>{};
      });
    EXPECT_CALL(*pm, executePostInstallHooks(_)).WillOnce([&appApplied](const auto &) {
        EXPECT_TRUE(appApplied);
        return utils::error::Result<void>{};
    });
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, mergeModules()).WillOnce([&modulesMerged]() {
        modulesMerged = true;
        return utils::error::Result<void>{};
    });
    service::PackageTask task({});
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

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

    repo::RemotePackages remote; // Empty remote packages
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    service::PackageTask task({});
    ASSERT_TRUE(action->prepare());
    auto res = action->doAction(task);
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallNotFoundFromRemote));
}

TEST_F(RefInstallationTest, InstallExtraOnly)
{
    LINGLONG_TRACE("InstallExtraOnly");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    std::vector<std::string> modules{ "develop" };
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, modules, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/1.0.0/x86_64").value();
    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(localRef));

    EXPECT_CALL(*repo, getLayerItem(localRef, "develop"))
      .WillOnce(Return(LINGLONG_ERR("not found")));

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

    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", true))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, applyApp(_, ::testing::Eq(std::optional<std::string>{ "develop" })))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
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

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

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

    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoBinary).dump() }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, installRefModule(_, _, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, executePostInstallHooks(_))
      .Times(1)
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, applyApp(_, ::testing::Eq(std::optional<std::string>{})))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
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
    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(localRef));
    EXPECT_CALL(*repo, getModuleList(localRef)).WillOnce(Return(std::vector<std::string>{}));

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

    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = {
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .runtime = "runtime",
            .version = "2.0.0",
          },
        } }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(info).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).Times(0);
    EXPECT_CALL(*repo, prune()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
    ASSERT_TRUE(action->prepare());
    auto res = action->doAction(task);
    ASSERT_TRUE(res);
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
    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(localRef));
    EXPECT_CALL(*repo, getModuleList(localRef))
      .WillOnce(Return(std::vector<std::string>{ "binary", "develop" }));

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

    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = {
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .runtime = "runtime",
            .version = "2.0.0",
          },
        },
        api::types::v1::RepositoryCacheLayersItem{
          .info = {
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "develop",
            .runtime = "runtime",
            .version = "2.0.0",
          },
        } }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoBinary).dump() }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "develop", false))
      .WillOnce(Return(repo::RefMetaData{ "rev124", nlohmann::json(infoDevelop).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillRepeatedly([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, installRefModule(_, _, "develop"))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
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
    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(localRef));
    EXPECT_CALL(*repo, getModuleList(localRef))
      .WillOnce(Return(std::vector<std::string>{ "runtime" }));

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

    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{
          .info = {
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "id",
            .kind = "app",
            .packageInfoV2Module = "runtime",
            .runtime = "runtime",
            .version = "2.0.0",
          },
        } }));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "runtime", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(infoRuntime).dump() }));

    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });

    EXPECT_CALL(*pm, installRefModule(_, _, "runtime"))
      .WillOnce(Return(utils::error::Result<void>{}));

    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));

    EXPECT_CALL(*pm, switchAppVersion(_, _, true)).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, pruneUnused()).WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
}

TEST_F(RefInstallationTest, InstallPromptsForDBusPermissionsAndRejects)
{
    LINGLONG_TRACE("InstallPromptsForDBusPermissionsAndRejects");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = false };
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .permissions =
          api::types::v1::ApplicationConfigurationPermissions{
            .dbus = makeDBusPermissions({ "org.example.Talk" }),
          },
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    service::PackageTask task({});
    bool interactionRequested = false;
    api::types::v1::PackageManager1RequestInteractionAdditionalMessage captured;
    QObject::connect(
      &task,
      &service::PackageTask::RequestInteraction,
      [&](const QString &interactionId, int msgType, const QVariantMap &message) {
          interactionRequested = true;
          EXPECT_EQ(msgType, static_cast<int>(api::types::v1::InteractionMessageType::Install));
          auto parsed = common::serialize::fromQVariantMap<
            api::types::v1::PackageManager1RequestInteractionAdditionalMessage>(message);
          ASSERT_TRUE(parsed);
          captured = *parsed;
          task.ReplyInteraction(
            interactionId,
            common::serialize::toQVariantMap(api::types::v1::InteractionReply{ .action = "no" }));
      });

    ASSERT_TRUE(action->prepare());
    EXPECT_FALSE(action->doAction(task));
    EXPECT_TRUE(interactionRequested);
    ASSERT_TRUE(captured.permissions);
    EXPECT_EQ(captured.permissions->appID, "id");
    EXPECT_EQ(captured.localRef, "");
    EXPECT_EQ(captured.remoteRef, "main:id/1.0.0/x86_64");
    ASSERT_TRUE(captured.permissions->dbus);
    ASSERT_TRUE(captured.permissions->dbus->session);
    EXPECT_EQ(captured.permissions->dbus->session->talk,
              (std::vector<std::string>{ "org.example.Talk" }));
}

TEST_F(RefInstallationTest, InstallAutoAcceptsDBusPermissionsWhenSkipInteraction)
{
    LINGLONG_TRACE("InstallAutoAcceptsDBusPermissionsWhenSkipInteraction");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .permissions =
          api::types::v1::ApplicationConfigurationPermissions{
            .dbus = makeDBusPermissions({ "org.example.Talk" }),
          },
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    EXPECT_CALL(*repo, fetchRefMetaData(_, "binary", true))
      .WillOnce(Return(repo::RefMetaData{ "rev123", nlohmann::json(info).dump() }));
    EXPECT_CALL(*repo, getRefStatistics(_)).WillOnce([](const repo::RefMetaData &) {
        return utils::error::Result<repo::RefStatistics>{
            repo::RefStatistics{ .archived = 1000, .needed_archived = 500 }
        };
    });
    EXPECT_CALL(*pm, installRefModule(_, _, "binary"))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*pm, needToInstall("base", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, needToInstall("runtime", _)).WillOnce(Return(std::nullopt));
    EXPECT_CALL(*pm, applyApp(_, ::testing::Eq(std::optional<std::string>{})))
      .WillOnce(Return(utils::error::Result<void>{}));
    EXPECT_CALL(*repo, mergeModules()).WillOnce([]() {
        return utils::error::Result<void>{};
    });

    service::PackageTask task({});
    bool interactionRequested = false;
    QObject::connect(&task,
                     &service::PackageTask::RequestInteraction,
                     [&](const QString &, int, const QVariantMap &) {
                         interactionRequested = true;
                     });

    ASSERT_TRUE(action->prepare());
    ASSERT_TRUE(action->doAction(task));
    EXPECT_FALSE(interactionRequested);
}

TEST_F(RefInstallationTest, UpgradePromptsOnlyForAddedDBusPermissions)
{
    LINGLONG_TRACE("UpgradePromptsOnlyForAddedDBusPermissions");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.1.0/x86_64").value();
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = false };
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, opts, std::nullopt);

    auto localRef = package::Reference::parse("main:id/1.0.0/x86_64").value();
    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(localRef));
    EXPECT_CALL(*repo, getModuleList(localRef))
      .WillOnce(Return(std::vector<std::string>{ "binary" }));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .permissions =
          api::types::v1::ApplicationConfigurationPermissions{
            .dbus = makeDBusPermissions({ "org.example.A", "org.example.B", "org.example.C" }),
          },
        .runtime = "runtime",
        .version = "1.1.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));

    api::types::v1::PackageInfoV2 oldInfo{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .permissions =
          api::types::v1::ApplicationConfigurationPermissions{
            .dbus = makeDBusPermissions({ "org.example.A", "org.example.B" }),
          },
        .runtime = "runtime",
        .version = "1.0.0",
    };
    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldInfo } }));
    EXPECT_CALL(*repo, getLayerItem(localRef, "binary"))
      .WillOnce(Return(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>{
        api::types::v1::RepositoryCacheLayersItem{ .info = oldInfo } }));

    service::PackageTask task({});
    int upgradePrompts = 0;
    int permissionPrompts = 0;
    api::types::v1::PackageManager1RequestInteractionAdditionalMessage captured;
    QObject::connect(
      &task,
      &service::PackageTask::RequestInteraction,
      [&](const QString &interactionId, int msgType, const QVariantMap &message) {
          if (msgType == static_cast<int>(api::types::v1::InteractionMessageType::Upgrade)) {
              ++upgradePrompts;
              task.ReplyInteraction(interactionId,
                                    common::serialize::toQVariantMap(
                                      api::types::v1::InteractionReply{ .action = "yes" }));
              return;
          }

          EXPECT_EQ(msgType, static_cast<int>(api::types::v1::InteractionMessageType::Install));
          ++permissionPrompts;
          auto parsed = common::serialize::fromQVariantMap<
            api::types::v1::PackageManager1RequestInteractionAdditionalMessage>(message);
          ASSERT_TRUE(parsed);
          captured = *parsed;
          task.ReplyInteraction(
            interactionId,
            common::serialize::toQVariantMap(api::types::v1::InteractionReply{ .action = "no" }));
      });

    ASSERT_TRUE(action->prepare());
    EXPECT_FALSE(action->doAction(task));
    EXPECT_EQ(upgradePrompts, 1);
    EXPECT_EQ(permissionPrompts, 1);
    ASSERT_TRUE(captured.permissions);
    EXPECT_EQ(captured.localRef, "main:id/1.0.0/x86_64");
    EXPECT_EQ(captured.remoteRef, "main:id/1.1.0/x86_64");
    ASSERT_TRUE(captured.permissions->dbus);
    ASSERT_TRUE(captured.permissions->dbus->session);
    EXPECT_EQ(captured.permissions->dbus->session->talk,
              (std::vector<std::string>{ "org.example.C" }));
}

TEST_F(RefInstallationTest, RejectsInvalidDBusPermissionsBeforeInstall)
{
    LINGLONG_TRACE("RejectsInvalidDBusPermissionsBeforeInstall");

    auto fuzzy = package::FuzzyReference::parse("main:id/1.0.0/x86_64").value();
    api::types::v1::CommonOptions opts{ .force = false, .skipInteraction = true };
    auto action =
      service::RefInstallationAction::create(fuzzy, { "binary" }, *pm, *repo, opts, std::nullopt);

    EXPECT_CALL(*repo, latestLocalReference(_)).WillOnce(Return(LINGLONG_ERR("")));

    api::types::v1::PackageInfoV2 info{
        .arch = { "x86_64" },
        .base = "base",
        .channel = "main",
        .id = "id",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .permissions =
          api::types::v1::ApplicationConfigurationPermissions{
            .dbus = makeDBusPermissions({ "bad name" }),
          },
        .runtime = "runtime",
        .version = "1.0.0",
    };

    repo::RemotePackages remote;
    remote.addPackages(api::types::v1::Repo{ .name = "repo" },
                       std::vector<api::types::v1::PackageInfoV2>{ info });
    EXPECT_CALL(*repo, matchRemoteByPriority(_, _)).WillOnce(Return(std::move(remote)));
    EXPECT_CALL(*repo, listLocalBy(_))
      .WillOnce(Return(std::vector<api::types::v1::RepositoryCacheLayersItem>{}));

    service::PackageTask task({});
    ASSERT_TRUE(action->prepare());
    auto result = action->doAction(task);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("D-Bus"));
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid"));
}

} // namespace
