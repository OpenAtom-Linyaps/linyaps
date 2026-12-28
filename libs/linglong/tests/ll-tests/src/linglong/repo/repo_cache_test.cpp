/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "../../common/scoped_umask.h"
#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/api/types/v1/PackageInfoV2.hpp"
#include "linglong/api/types/v1/Repo.hpp"
#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/api/types/v1/RepositoryCache.hpp"
#include "linglong/common/constants.h"
#include "linglong/repo/repo_cache.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <set>
#include <thread>

namespace linglong::repo::test {

namespace fs = std::filesystem;

namespace {

api::types::v1::RepoConfigV2 createRepoConfig()
{
    return api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { api::types::v1::Repo{ .name = "stable",
                                         .priority = 0,
                                         .url = "https://example.com/repo" } },
        .version = 2,
    };
}

api::types::v1::PackageInfoV2 createPackageInfo(std::string id, std::string version)
{
    return api::types::v1::PackageInfoV2{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = std::move(id),
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = std::move(version),
    };
}

api::types::v1::RepositoryCacheLayersItem
createLayerItem(std::string commit,
                std::string id,
                std::string version,
                std::optional<bool> deleted = std::nullopt)
{
    return api::types::v1::RepositoryCacheLayersItem{
        .commit = std::move(commit),
        .deleted = deleted,
        .info = createPackageInfo(std::move(id), std::move(version)),
        .repo = "stable",
        .state = LayerState::Ready,
    };
}

void writeCacheFile(const fs::path &path, const api::types::v1::RepositoryCache &cache)
{
    nlohmann::json data = cache;
    std::ofstream(path) << data.dump();
}

class RepoCacheTest : public ::testing::Test
{
protected:
    TempDir tempDir;
};

TEST_F(RepoCacheTest, loadFailsWhenCacheFileIsMissing)
{

    RepoCache cache(tempDir.path() / "states.json");
    auto result = cache.load();

    EXPECT_FALSE(result.has_value());
}

TEST_F(RepoCacheTest, loadRejectsVersionMismatch)
{

    auto cacheFile = tempDir.path() / "states.json";
    writeCacheFile(cacheFile,
                   api::types::v1::RepositoryCache{
                     .config = createRepoConfig(),
                     .layers = {},
                     .llVersion = "test",
                     .version = "1",
                   });

    RepoCache cache(cacheFile);
    auto result = cache.load();

    EXPECT_FALSE(result.has_value());
}

TEST_F(RepoCacheTest, LoadConfigIgnoresInvalidLayerState)
{
    auto cacheFile = tempDir.path() / "states.json";
    auto config = createRepoConfig();
    auto layer = createLayerItem("commit", "app.invalid", "1.0.0");
    layer.state = LayerState::Ready;
    auto data = nlohmann::json(api::types::v1::RepositoryCache{
      .config = config,
      .layers = { layer },
      .llVersion = "test",
      .version = "3",
    });
    data["layers"][0]["state"] = 99;
    std::ofstream(cacheFile) << data.dump();

    RepoCache cache(cacheFile);
    EXPECT_FALSE(cache.load());
    auto loadedConfig = RepoCache::loadConfig(cacheFile);
    ASSERT_TRUE(loadedConfig.has_value()) << loadedConfig.error().message();
    EXPECT_EQ(nlohmann::json(*loadedConfig), nlohmann::json(config));
}

TEST_F(RepoCacheTest, QueryFiltersDeletedEntriesAfterLoad)
{

    auto cacheFile = tempDir.path() / "states.json";
    writeCacheFile(cacheFile,
                   api::types::v1::RepositoryCache{
                     .config = createRepoConfig(),
                     .layers = { createLayerItem("commit-live", "app.live", "1.0.0"),
                                 createLayerItem("commit-deleted", "app.deleted", "1.0.0", true) },
                     .llVersion = "test",
                     .version = "3",
                   });

    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.load().has_value());

    auto items = cache.queryLayerItem({ .deleted = false, .state = LayerState::Ready });
    ASSERT_EQ(items.size(), 1);
    EXPECT_EQ(items.front().commit, "commit-live");
    EXPECT_EQ(items.front().info.id, "app.live");
}

TEST_F(RepoCacheTest, ChangesAreVisibleToOtherReadersOnlyAfterCommit)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache cache(path);
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    EXPECT_FALSE(fs::exists(path));
    ASSERT_TRUE(cache.commit());

    auto item = createLayerItem("binary", "app.staged", "1.0.0");
    ASSERT_TRUE(cache.addLayerItem(item));
    auto config = createRepoConfig();
    config.repos.front().url = "https://updated.example/repo";
    ASSERT_TRUE(cache.updateConfig(config));
    RepoCache reader(path);
    ASSERT_TRUE(reader.load());
    EXPECT_TRUE(reader.queryLayerItem({}).empty());
    auto before = RepoCache::loadConfig(path);
    ASSERT_TRUE(before);
    EXPECT_EQ(nlohmann::json(*before), nlohmann::json(createRepoConfig()));

    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(reader.load());
    ASSERT_EQ(reader.queryLayerItem({}).size(), 1);
    auto after = RepoCache::loadConfig(path);
    ASSERT_TRUE(after);
    EXPECT_EQ(nlohmann::json(*after), nlohmann::json(config));

    item.state = LayerState::Removing;
    item.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ item }));
    ASSERT_TRUE(cache.deleteLayerItem(item));
    EXPECT_TRUE(cache.queryLayerItem({}).empty());
    ASSERT_TRUE(cache.load());
    EXPECT_TRUE(isAvailable(cache.queryLayerItem({}).front()));
    ASSERT_TRUE(fs::create_directory(tempDir.path() / "temp-states.json"));
    EXPECT_TRUE(cache.commit()); // Reload discarded all pending changes.
}

TEST_F(RepoCacheTest, addAndDeleteLayerItemPersistAcrossReload)
{

    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    auto item = createLayerItem("commit-1", "app.test", "1.0.0");

    ASSERT_TRUE(cache.addLayerItem(item).has_value());

    ASSERT_TRUE(cache.commit());
    RepoCache reloaded(cacheFile);
    ASSERT_TRUE(reloaded.load().has_value());
    auto loadedItems = reloaded.queryLayerItem(repoCacheQuery{ .id = "app.test" });
    ASSERT_EQ(loadedItems.size(), 1);
    EXPECT_EQ(loadedItems.front().commit, "commit-1");

    item.deleted = true;
    item.state = LayerState::Removing;
    ASSERT_TRUE(reloaded.updateLayerItems({ item }).has_value());
    ASSERT_TRUE(reloaded.deleteLayerItem(item).has_value());

    ASSERT_TRUE(reloaded.commit());
    RepoCache afterDelete(cacheFile);
    ASSERT_TRUE(afterDelete.load().has_value());
    EXPECT_TRUE(afterDelete.queryLayerItem(repoCacheQuery{ .id = "app.test" }).empty());
}

TEST_F(RepoCacheTest, PersistedFilesUsePackageManagerUmask)
{

    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    ScopedUmask scopedUmask{ 0022 };
    auto result = cache.addLayerItem(createLayerItem("commit-1", "app.test", "1.0.0"));

    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(cache.commit());
    EXPECT_EQ(fs::status(cacheFile).permissions() & fs::perms::mask,
              common::shared_file_permissions);
    EXPECT_FALSE(fs::exists(tempDir.path() / ".version"));
}

TEST_F(RepoCacheTest, QueryUsesEachFilter)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c2", "app.a", "2.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c3", "app.b", "1.0.0")).has_value());

    // filter by id
    auto byId = cache.queryLayerItem(repoCacheQuery{ .id = "app.a" });
    ASSERT_EQ(byId.size(), 2);

    // filter by version
    auto byVersion = cache.queryLayerItem(repoCacheQuery{ .id = "app.a", .version = "2.0.0" });
    ASSERT_EQ(byVersion.size(), 1);
    EXPECT_EQ(byVersion.front().commit, "c2");

    // filter by module (none has "runtime" module)
    auto byModule = cache.queryLayerItem(
      repoCacheQuery{ .id = "app.a", .modules = std::set<std::string>{ "runtime" } });
    EXPECT_TRUE(byModule.empty());

    // filter by deleted flag
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c4", "app.c", "1.0.0", true)).has_value());
    auto deleted = cache.queryLayerItem(repoCacheQuery{ .deleted = true });
    ASSERT_EQ(deleted.size(), 1);
    EXPECT_EQ(deleted.front().commit, "c4");
    auto notDeleted = cache.queryLayerItem(repoCacheQuery{ .deleted = false });
    EXPECT_EQ(notDeleted.size(), 3);
}

TEST_F(RepoCacheTest, QueryFiltersKindAndModuleSetWithoutChangingVersionOrder)
{
    RepoCache cache(tempDir.path() / "states.json");
    auto binary = createLayerItem("c1", "app.a", "1.0.0");
    auto develop = createLayerItem("c2", "app.a", "1.0.0");
    develop.info.packageInfoV2Module = "develop";
    auto runtime = createLayerItem("c3", "app.b", "2.0.0");
    runtime.info.packageInfoV2Module = "runtime";
    auto base = createLayerItem("c4", "base", "3.0.0");
    base.info.kind = "base";
    for (const auto &item : { binary, develop, runtime, base }) {
        ASSERT_TRUE(cache.addLayerItem(item));
    }

    const auto apps = cache.queryLayerItem(
      { .kind = "app", .modules = std::set<std::string>{ "binary", "runtime" } });
    ASSERT_EQ(apps.size(), 2U);
    EXPECT_EQ(apps[0].commit, runtime.commit);
    EXPECT_EQ(apps[1].commit, binary.commit);
    EXPECT_TRUE(cache.queryLayerItem({ .modules = std::set<std::string>{} }).empty());
}

TEST_F(RepoCacheTest, QueryByIdExcludesDeletedLayer)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    // simulate the lazy-uninstall scenario: old version kept as deleted=true,
    // new version is the live install (same id, two versions)
    EXPECT_TRUE(
      cache.addLayerItem(createLayerItem("c-old", "app.editor", "1.0.0", true)).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-new", "app.editor", "2.0.0")).has_value());

    // without the deleted filter, both versions are returned (the pre-fix behavior)
    auto all = cache.queryLayerItem(repoCacheQuery{ .id = "app.editor" });
    ASSERT_EQ(all.size(), 2);

    // the uninstall entry query explicitly excludes deleted layers
    auto active = cache.queryLayerItem(repoCacheQuery{ .id = "app.editor", .deleted = false });
    ASSERT_EQ(active.size(), 1);
    EXPECT_EQ(active.front().commit, "c-new");
    EXPECT_EQ(active.front().info.version, "2.0.0");
}

TEST_F(RepoCacheTest, QueryOrdersVersionsDescendingWithStableFallback)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-1", "app.sorted", "1.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-2", "app.sorted", "2.0.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-3", "app.sorted", "1.5.0")).has_value());
    EXPECT_TRUE(cache.addLayerItem(createLayerItem("c-4", "app.sorted", "")).has_value());

    auto items = cache.queryLayerItem(repoCacheQuery{ .id = "app.sorted" });
    ASSERT_EQ(items.size(), 4U);
    EXPECT_EQ(items[0].info.version, "2.0.0");
    EXPECT_EQ(items[1].info.version, "1.5.0");
    EXPECT_EQ(items[2].info.version, "1.0.0");
    EXPECT_EQ(items[3].info.version, "");

    auto repeated = cache.queryLayerItem(repoCacheQuery{ .id = "app.sorted" });
    ASSERT_EQ(repeated.size(), items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        EXPECT_EQ(repeated[i].commit, items[i].commit);
    }
}

TEST_F(RepoCacheTest, UpdateConfigPreservesLayerState)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.updateConfig(createRepoConfig()).has_value());
    ASSERT_TRUE(cache.addLayerItem(createLayerItem("live", "app.live", "1.0.0")).has_value());
    ASSERT_TRUE(
      cache.addLayerItem(createLayerItem("deleted", "app.deleted", "1.0.0", true)).has_value());
    ASSERT_TRUE(cache.commit());
    std::ifstream before(cacheFile);
    auto expected = nlohmann::json::parse(before);
    auto config = createRepoConfig();
    config.repos.front().url = "https://example.com/updated";
    expected["config"] = config;

    ASSERT_TRUE(cache.updateConfig(config).has_value());
    ASSERT_TRUE(cache.commit());
    RepoCache reloaded(cacheFile);
    ASSERT_TRUE(reloaded.load().has_value());
    std::ifstream after(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(after), expected);
    EXPECT_EQ(reloaded.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).size(), 1);
    EXPECT_EQ(reloaded.queryLayerItem(repoCacheQuery{ .deleted = true }).size(), 1);
}

TEST_F(RepoCacheTest, CommitFailurePreservesConfigOnDiskAndLoadDiscardsChanges)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    ASSERT_TRUE(cache.updateConfig(createRepoConfig()).has_value());
    ASSERT_TRUE(cache.addLayerItem(createLayerItem("live", "app.live", "1.0.0")).has_value());
    ASSERT_TRUE(cache.commit());
    std::ifstream before(cacheFile);
    auto expected = nlohmann::json::parse(before);

    // A directory at the temporary file path prevents writing even when running as root.
    auto temporaryFile = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(temporaryFile));
    auto config = createRepoConfig();
    config.repos.front().url = "https://example.com/updated";
    ASSERT_TRUE(cache.updateConfig(config));
    EXPECT_FALSE(cache.commit());
    std::ifstream failed(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(failed), expected);

    ASSERT_TRUE(cache.load());
    ASSERT_TRUE(fs::remove(temporaryFile));
    ASSERT_TRUE(cache.commit());
    std::ifstream after(cacheFile);
    EXPECT_EQ(nlohmann::json::parse(after), expected);
}

TEST_F(RepoCacheTest, InvalidSnapshotDoesNotReplacePendingChanges)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache cache(path);
    const auto original = createLayerItem("c1", "app.live", "1.0.0");
    ASSERT_TRUE(cache.initialize(createRepoConfig(), { original }));
    auto snapshot = api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                     .layers = { original },
                                                     .llVersion = "test",
                                                     .version = "2" };
    EXPECT_FALSE(cache.replaceSnapshot(snapshot));
    snapshot.version = "3";
    snapshot.layers.push_back(original);
    EXPECT_FALSE(cache.replaceSnapshot(snapshot));
    EXPECT_EQ(cache.queryLayerItem({}).size(), 1);
    EXPECT_FALSE(fs::exists(path));
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.load());
    EXPECT_EQ(cache.queryLayerItem({}).front().commit, original.commit);
}

TEST_F(RepoCacheTest, SnapshotChangesAreStagedAndFailedCommitCanBeRetried)
{
    const auto path = tempDir.path() / "states.json";
    const auto temporaryFile = tempDir.path() / "temp-states.json";
    const auto original = createLayerItem("c1", "app.live", "1.0.0");
    auto document = nlohmann::json(api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                                    .layers = { original },
                                                                    .llVersion = "legacy",
                                                                    .version = "2" });
    document["layers"][0].erase("state");
    std::ofstream(path) << document.dump();
    ASSERT_TRUE(fs::create_directory(temporaryFile));

    RepoCache cache(path);
    auto snapshot = document;
    snapshot["version"] = "3";
    snapshot["layers"][0]["state"] = "ready";
    ASSERT_TRUE(cache.replaceSnapshot(snapshot.get<api::types::v1::RepositoryCache>()));
    auto selected = cache.queryLayerItem({}).front();
    selected.deleted = true;
    ASSERT_TRUE(cache.updateLayerItems({ selected }));
    auto config = createRepoConfig();
    config.repos.front().url = "https://changed.example/repo";
    ASSERT_TRUE(cache.updateConfig(config));
    EXPECT_FALSE(cache.commit());
    {
        std::ifstream input(path);
        EXPECT_EQ(nlohmann::json::parse(input), document);
    }
    EXPECT_TRUE(cache.queryLayerItem({}).front().deleted.value_or(false));
    EXPECT_FALSE(cache.load());

    ASSERT_TRUE(fs::remove(temporaryFile));
    ASSERT_TRUE(cache.commit());
    RepoCache loaded(path);
    ASSERT_TRUE(loaded.load());
    EXPECT_TRUE(loaded.queryLayerItem({}).front().deleted.value_or(false));
    auto savedConfig = RepoCache::loadConfig(path);
    ASSERT_TRUE(savedConfig);
    EXPECT_EQ(nlohmann::json(*savedConfig), nlohmann::json(config));

    ASSERT_TRUE(fs::create_directory(temporaryFile));
    selected.deleted = false;
    ASSERT_TRUE(cache.updateLayerItems({ selected }));
    EXPECT_FALSE(cache.commit());
    EXPECT_FALSE(cache.queryLayerItem({}).front().deleted.value_or(false));
    ASSERT_TRUE(cache.load());
    EXPECT_TRUE(cache.queryLayerItem({}).front().deleted.value_or(false));
}

TEST_F(RepoCacheTest, InvalidLegacyRepositoryConfigIsPreserved)
{
    const auto path = tempDir.path() / "states.json";
    for (const auto &version : { "1", "2" }) {
        SCOPED_TRACE(version);
        const auto document =
          nlohmann::json{ { "version", version },
                          { "ll-version", "legacy" },
                          { "layers", nlohmann::json::array() },
                          { "config",
                            { { "version", 1 },
                              { "defaultRepo", "missing" },
                              { "repos", { { "stable", "https://example.com/repo" } } } } } };
        const auto contents = document.dump();
        std::ofstream(path) << contents;

        EXPECT_FALSE(RepoCache::loadConfig(path));
        RepoCache cache(path);
        EXPECT_FALSE(cache.load());

        std::ifstream input(path);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), contents);
    }
}

TEST_F(RepoCacheTest, UnknownVersionsAndStatesAreNeverLoadedOrOverwritten)
{
    auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(db.commit());
    std::ifstream input(path);
    const auto original = nlohmann::json::parse(input);
    for (const auto &version : { "3", "4" }) {
        auto document = original;
        document["version"] = version;
        document["layers"][0]["state"] = "future-state";
        const auto contents = document.dump();
        std::ofstream(path) << contents;
        RepoCache reader(path);
        EXPECT_FALSE(reader.load());
        std::ifstream after(path);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), contents);
    }
}

TEST_F(RepoCacheTest, LifecyclePredicatesRequireReadyAndNotDeleted)
{
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    for (auto state : { LayerState::CheckingOut, LayerState::Ready, LayerState::Removing }) {
        item.state = state;
        item.deleted = false;
        EXPECT_EQ(isAvailable(item), state == LayerState::Ready);
        EXPECT_EQ(needsCheckout(item), state == LayerState::CheckingOut);
        item.deleted = true;
        EXPECT_FALSE(isAvailable(item));
        EXPECT_EQ(needsCheckout(item), state == LayerState::CheckingOut);
    }
    item.state.reset();
    item.deleted = false;
    EXPECT_FALSE(isAvailable(item));
}

TEST_F(RepoCacheTest, FailedBatchUpdateLeavesAllModulesUnchanged)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto binary = createLayerItem("binary", "app.batch", "1.0.0");
    auto locale = binary;
    locale.commit = "locale";
    locale.info.packageInfoV2Module = "locale";
    ASSERT_TRUE(db.addLayerItem(binary));
    ASSERT_TRUE(db.addLayerItem(locale));
    ASSERT_TRUE(db.commit());

    binary.deleted = true;
    auto missing = locale;
    missing.commit = "missing";
    EXPECT_FALSE(db.updateLayerItems({ binary, missing }));
    EXPECT_FALSE(db.queryLayerItem({ .modules = std::set<std::string>{ "binary" } })
                   .front()
                   .deleted.value_or(false));
    ASSERT_TRUE(db.updateLayerItems({ binary }));
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(disk.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).size(), 1);
    EXPECT_TRUE(disk.queryLayerItem({ .modules = std::set<std::string>{ "binary" } })
                  .front()
                  .deleted.value_or(false));
    EXPECT_FALSE(disk.queryLayerItem({ .modules = std::set<std::string>{ "locale" } })
                   .front()
                   .deleted.value_or(false));
    EXPECT_FALSE(nlohmann::json::parse(std::ifstream(path)).contains("merged"));
}

TEST_F(RepoCacheTest, RemovingCannotBeRevived)
{
    RepoCache db(tempDir.path() / "states.json");
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(item));
    EXPECT_FALSE(db.deleteLayerItem(item));
    item.state = LayerState::Removing;
    EXPECT_FALSE(db.updateLayerItems({ item }));
    item.deleted = true;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    auto revived = item;
    revived.state = LayerState::Ready;
    EXPECT_FALSE(db.updateLayerItems({ revived }));
    ASSERT_TRUE(db.deleteLayerItem(item));
    EXPECT_TRUE(db.deleteLayerItem(item));
}

TEST_F(RepoCacheTest, BatchDeletionValidatesEveryLayerBeforeRemovingRecords)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    first.state = LayerState::Removing;
    first.deleted = true;
    auto second = createLayerItem("c2", "app.b", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));
    ASSERT_TRUE(db.addLayerItem(second));
    const auto original = nlohmann::json(db.queryLayerItem({}));

    EXPECT_FALSE(db.deleteLayerItems({ first, second }));
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({})), original);
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);

    second.deleted = true;
    second.state = LayerState::Removing;
    ASSERT_TRUE(db.updateLayerItems({ second }));
    ASSERT_TRUE(db.deleteLayerItems({ first, second }));
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(disk.load());
    EXPECT_TRUE(disk.queryLayerItem({}).empty());
    EXPECT_TRUE(db.deleteLayerItems({ first, second }));
}

TEST_F(RepoCacheTest, FailedCommitRetainsPendingDeletionForRetry)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    first.state = LayerState::Removing;
    first.deleted = true;
    auto second = first;
    second.commit = "c2";
    second.info.id = "app.b";
    ASSERT_TRUE(db.addLayerItem(first));
    ASSERT_TRUE(db.addLayerItem(second));
    ASSERT_TRUE(db.commit());
    const auto original = nlohmann::json(db.queryLayerItem({}));
    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));

    ASSERT_TRUE(db.deleteLayerItems({ first, second }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({}).empty());
    ASSERT_TRUE(disk.load());
    EXPECT_TRUE(disk.queryLayerItem({}).empty());
}

TEST_F(RepoCacheTest, CommitIdentifiesExactlyOneLayer)
{
    RepoCache db(tempDir.path() / "states.json");
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));

    auto second = createLayerItem("c1", "app.b", "1.0.0");
    EXPECT_FALSE(db.addLayerItem(second));
    ASSERT_EQ(db.queryLayerItem({}).size(), 1);
    EXPECT_EQ(db.queryLayerItem({}).front().info.id, "app.a");
}

TEST_F(RepoCacheTest, ReferenceModuleAllowsOnlyOneVisibleReadyGeneration)
{
    RepoCache db(tempDir.path() / "states.json");
    auto first = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(first));

    auto second = createLayerItem("c2", "app.a", "1.0.0");
    EXPECT_FALSE(db.addLayerItem(second));
    second.deleted = true;
    EXPECT_TRUE(db.addLayerItem(second));
    EXPECT_EQ(db.queryLayerItem({}).size(), 2);
    EXPECT_EQ(db.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).size(), 1);
}

TEST_F(RepoCacheTest, PreparingNewReadyCommitKeepsTheOldGenerationUntilRetirement)
{
    RepoCache db(tempDir.path() / "states.json");
    auto old = createLayerItem("old", "app.a", "1.0.0");
    auto next = createLayerItem("new", "app.a", "1.0.0");
    next.state = LayerState::CheckingOut;
    ASSERT_TRUE(db.addLayerItem(old));
    ASSERT_TRUE(db.addLayerItem(next));
    next.state = LayerState::Ready;
    EXPECT_FALSE(db.updateLayerItems({ next }));
    EXPECT_EQ(db.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).size(), 1);

    old.deleted = true;
    ASSERT_TRUE(db.updateLayerItems({ old, next }));
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(db.load());
    auto ready = db.queryLayerItem({ .deleted = false, .state = LayerState::Ready });
    ASSERT_EQ(ready.size(), 1);
    EXPECT_EQ(ready.front().commit, "new");
    EXPECT_EQ(db.queryLayerItem({}).size(), 2);
}

TEST_F(RepoCacheTest, FailedCommitPreservesAllLayersOnDisk)
{
    RepoCache db(tempDir.path() / "states.json");
    auto a = createLayerItem("c1", "app.a", "1.0.0");
    auto b = createLayerItem("c2", "app.b", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(a));
    ASSERT_TRUE(db.addLayerItem(b));
    ASSERT_TRUE(db.commit());
    auto original = nlohmann::json(db.queryLayerItem({}));
    a.state = LayerState::CheckingOut;
    b.state = LayerState::CheckingOut;
    auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(db.updateLayerItems({ a, b }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).empty());
    RepoCache disk(tempDir.path() / "states.json");
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);
    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    EXPECT_TRUE(db.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).empty());
}

TEST_F(RepoCacheTest, FailedSerializationPreservesStateAndAllowsRetry)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.initialize(createRepoConfig()));
    auto item = createLayerItem("commit", "app.a", "1.0.0");
    ASSERT_TRUE(db.addLayerItem(item));
    ASSERT_TRUE(db.commit());
    const auto original = nlohmann::json(db.queryLayerItem({}));

    item.info.name = std::string(1, static_cast<char>(0xff));
    ASSERT_TRUE(db.updateLayerItems({ item }));
    auto saved = db.commit();
    ASSERT_FALSE(saved);
    EXPECT_NE(saved.error().message().find("serialize repository cache"), std::string::npos);
    EXPECT_FALSE(fs::exists(tempDir.path() / "temp-states.json"));

    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), original);

    item.info.name = "valid name";
    ASSERT_TRUE(db.updateLayerItems({ item }));
    ASSERT_TRUE(db.commit());
    ASSERT_TRUE(disk.load());
    const auto restored = disk.queryLayerItem({});
    ASSERT_EQ(restored.size(), 1);
    EXPECT_EQ(restored.front().info.name, "valid name");
}

TEST_F(RepoCacheTest, LoadDiscardsStateChangesAfterFailedCommit)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto item = createLayerItem("c1", "app.state", "1.0.0");
    item.state = LayerState::CheckingOut;
    ASSERT_TRUE(db.addLayerItem(item));

    item.state = LayerState::CheckingOut;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    ASSERT_TRUE(db.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({}).front()), nlohmann::json(item));

    const auto original = nlohmann::json(item);
    ASSERT_TRUE(fs::create_directory(tempDir.path() / "temp-states.json"));
    item.state = LayerState::Ready;
    ASSERT_TRUE(db.updateLayerItems({ item }));
    EXPECT_FALSE(db.commit());
    EXPECT_TRUE(isAvailable(db.queryLayerItem({}).front()));
    ASSERT_TRUE(db.load());
    EXPECT_EQ(nlohmann::json(db.queryLayerItem({}).front()), original);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({}).front()), original);
}

TEST_F(RepoCacheTest, BatchStateCommitFailureCanBeRetried)
{
    const auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    auto binary = createLayerItem("binary", "app.batch", "1.0.0");
    binary.state = LayerState::CheckingOut;
    auto develop = binary;
    develop.commit = "develop";
    develop.info.packageInfoV2Module = "develop";
    ASSERT_TRUE(db.addLayerItem(binary));
    ASSERT_TRUE(db.addLayerItem(develop));
    std::vector<LayerItem> items{ binary, develop };
    ASSERT_TRUE(db.commit());
    const auto originalCache = nlohmann::json(db.queryLayerItem({}));
    for (auto &item : items) {
        item.state = LayerState::Ready;
    }

    const auto blocker = tempDir.path() / "temp-states.json";
    ASSERT_TRUE(fs::create_directory(blocker));
    ASSERT_TRUE(db.updateLayerItems(items));
    EXPECT_FALSE(db.commit());
    EXPECT_EQ(db.queryLayerItem({ .deleted = false, .state = LayerState::Ready }).size(), 2);
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), originalCache);

    ASSERT_TRUE(fs::remove(blocker));
    ASSERT_TRUE(db.commit());
    for (const auto &item : items) {
        EXPECT_TRUE(isAvailable(item));
        const auto stored =
          db.queryLayerItem({ .modules = std::set<std::string>{ item.info.packageInfoV2Module } });
        ASSERT_EQ(stored.size(), 1);
        EXPECT_EQ(nlohmann::json(stored.front()), nlohmann::json(item));
    }
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(disk.queryLayerItem({})), nlohmann::json(db.queryLayerItem({})));
}

TEST_F(RepoCacheTest, InvalidStateOnDiskIsRejectedWithoutOverwrite)
{
    auto path = tempDir.path() / "states.json";
    RepoCache db(path);
    ASSERT_TRUE(db.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(db.commit());
    std::ifstream input(path);
    auto data = nlohmann::json::parse(input);
    data["layers"][0]["state"] = "unknown-state";
    std::ofstream(path) << data.dump();
    RepoCache invalid(path);
    EXPECT_FALSE(invalid.load());
    std::ifstream after(path);
    EXPECT_EQ(nlohmann::json::parse(after), data);
}

TEST_F(RepoCacheTest, DuplicateLayersOnDiskAreRejected)
{
    auto path = tempDir.path() / "states.json";
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    auto data = api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                 .layers = { item, item },
                                                 .llVersion = "test",
                                                 .version = "3" };
    writeCacheFile(path, data);

    RepoCache cache(path);
    EXPECT_FALSE(cache.load());
}

TEST_F(RepoCacheTest, CallerReloadsBeforeSequentialWrite)
{
    auto path = tempDir.path() / "states.json";
    RepoCache first(path);
    ASSERT_TRUE(first.addLayerItem(createLayerItem("c1", "app.a", "1.0.0")));
    ASSERT_TRUE(first.commit());
    RepoCache stale(path);
    ASSERT_TRUE(stale.load());
    auto preparing = first.queryLayerItem({}).front();
    preparing.state = LayerState::CheckingOut;
    ASSERT_TRUE(first.updateLayerItems({ preparing }));
    ASSERT_TRUE(first.commit());
    // The caller refreshes the snapshot before performing its next serialized write.
    ASSERT_TRUE(stale.load());
    ASSERT_TRUE(stale.updateConfig(createRepoConfig()));
    ASSERT_TRUE(stale.commit());
    RepoCache disk(path);
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(disk.queryLayerItem({}).front().state, LayerState::CheckingOut);
    EXPECT_EQ(stale.queryLayerItem({}).front().state, LayerState::CheckingOut);
}

TEST_F(RepoCacheTest, CommitFailsWhenParentMissing)
{
    RepoCache cache(tempDir.path() / "missing" / "states.json");
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    auto result = cache.addLayerItem(item);
    ASSERT_TRUE(result);
    EXPECT_FALSE(cache.commit());
    ASSERT_EQ(cache.queryLayerItem({}).size(), 1);
}

TEST_F(RepoCacheTest, AddDuplicateItemFails)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);
    auto item = createLayerItem("c1", "app.a", "1.0.0");
    ASSERT_TRUE(cache.addLayerItem(item).has_value());
    EXPECT_FALSE(cache.addLayerItem(item).has_value());
}

TEST_F(RepoCacheTest, LoadCorruptFileFails)
{
    auto cacheFile = tempDir.path() / "states.json";
    std::ofstream(cacheFile) << "{ not valid json !";
    RepoCache cache(cacheFile);
    EXPECT_FALSE(cache.load().has_value());
}

TEST_F(RepoCacheTest, ConcurrentWritersDoNotLoseUpdatesWithoutRepositoryLock)
{
    RepoCache cache(tempDir.path() / "states.json");
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    std::promise<void> start;
    auto started = start.get_future().share();
    std::vector<std::future<bool>> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.push_back(std::async(std::launch::async, [&, writer] {
            started.wait();
            for (int item = 0; item < 12; ++item) {
                const auto id =
                  "app.writer" + std::to_string(writer) + ".item" + std::to_string(item);
                if (!cache.addLayerItem(createLayerItem(id, id, "1.0.0"))) {
                    return false;
                }
            }
            return true;
        }));
    }
    start.set_value();
    for (auto &writer : writers) {
        EXPECT_TRUE(writer.get());
    }
    EXPECT_EQ(cache.queryLayerItem({}).size(), 48U);
    ASSERT_TRUE(cache.commit());
    RepoCache disk(tempDir.path() / "states.json");
    ASSERT_TRUE(disk.load());
    EXPECT_EQ(nlohmann::json(cache.queryLayerItem({})), nlohmann::json(disk.queryLayerItem({})));
    EXPECT_FALSE(fs::exists(tempDir.path() / ".database.lock"));
}

TEST_F(RepoCacheTest, ConcurrentQueriesObserveCompleteStateUpdates)
{
    RepoCache cache(tempDir.path() / "states.json");
    ASSERT_TRUE(cache.initialize(createRepoConfig()));
    auto binary = createLayerItem("binary", "app.concurrent", "1.0.0");
    auto develop = binary;
    develop.commit = "develop";
    develop.info.packageInfoV2Module = "develop";
    ASSERT_TRUE(cache.addLayerItem(binary));
    ASSERT_TRUE(cache.addLayerItem(develop));

    std::promise<void> start;
    auto started = start.get_future().share();
    std::atomic<bool> consistent{ true };
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            started.wait();
            for (int iteration = 0; iteration < 300; ++iteration) {
                auto items = cache.queryLayerItem({ .id = "app.concurrent" });
                if (items.size() != 2
                    || items[0].state.value_or(LayerState::Ready)
                      != items[1].state.value_or(LayerState::Ready)) {
                    consistent = false;
                }
                auto existing =
                  cache.queryLayerItem({ .deleted = false, .state = LayerState::Ready });
                if (!existing.empty() && existing.size() != 2) {
                    consistent = false;
                }
                std::this_thread::yield();
            }
        });
    }
    start.set_value();
    std::vector<LayerItem> batch{ binary, develop };
    for (int iteration = 0; iteration < 100; ++iteration) {
        auto state = iteration % 2 == 0 ? LayerState::CheckingOut : LayerState::Ready;
        for (auto &item : batch) {
            item.state = state;
        }
        auto updated = cache.updateLayerItems(batch);
        EXPECT_TRUE(updated) << updated.error().message();
    }
    for (auto &reader : readers) {
        reader.join();
    }
    EXPECT_TRUE(consistent);
    auto snapshot = cache.queryLayerItem({});
    ASSERT_TRUE(cache.commit());
    ASSERT_TRUE(cache.load());
    EXPECT_EQ(nlohmann::json(snapshot), nlohmann::json(cache.queryLayerItem({})));
}

TEST_F(RepoCacheTest, QueryUsesRemainingFilters)
{
    auto cacheFile = tempDir.path() / "states.json";
    RepoCache cache(cacheFile);

    auto item = createLayerItem("c1", "app.filter", "3.4.5");
    item.repo = "alpha";
    item.info.channel = "edge";
    item.info.arch = { "aarch64" };
    ASSERT_TRUE(cache.addLayerItem(item).has_value());

    // filter by repo
    auto byRepo = cache.queryLayerItem(repoCacheQuery{ .repo = "alpha" });
    ASSERT_EQ(byRepo.size(), 1);
    EXPECT_EQ(byRepo.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .repo = "nightly" }).empty());

    // filter by channel
    auto byChannel = cache.queryLayerItem(repoCacheQuery{ .channel = "edge" });
    ASSERT_EQ(byChannel.size(), 1);
    EXPECT_EQ(byChannel.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .channel = "stable" }).empty());

    // filter by architecture
    auto byArch = cache.queryLayerItem(repoCacheQuery{ .architecture = "aarch64" });
    ASSERT_EQ(byArch.size(), 1);
    EXPECT_EQ(byArch.front().commit, "c1");
    EXPECT_TRUE(cache.queryLayerItem(repoCacheQuery{ .architecture = "x86_64" }).empty());

    // queryLayerItem returns the highest version first
    auto byId = cache.queryLayerItem(repoCacheQuery{ .id = "app.filter" });
    ASSERT_EQ(byId.size(), 1);
}

} // namespace

} // namespace linglong::repo::test
