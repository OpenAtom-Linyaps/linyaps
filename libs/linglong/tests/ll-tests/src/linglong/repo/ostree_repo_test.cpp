/*
 * SPDX-FileCopyrightText: 2023 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/scoped_umask.h"
#include "../../common/tempdir.h"
#include "../mocks/ostree_repo_mock.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/common/constants.h"
#include "linglong/package/reference.h"
#include "linglong/repo/client_factory.h"
#include "linglong/repo/config.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/serialize/packageinfo_handler.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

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

api::types::v1::RepoConfigV2 createRepoConfig(std::string defaultRepo,
                                              std::string repoName,
                                              std::string repoUrl)
{
    return api::types::v1::RepoConfigV2{
        .defaultRepo = std::move(defaultRepo),
        .repos = { api::types::v1::Repo{ .name = std::move(repoName),
                                         .priority = 0,
                                         .url = std::move(repoUrl) } },
        .version = 2,
    };
}

// Check the link itself so dangling symlinks are detected.
void expectNotExist(const std::filesystem::path &path)
{
    std::error_code ec;
    EXPECT_EQ(std::filesystem::symlink_status(path, ec).type(),
              std::filesystem::file_type::not_found)
      << path;
    EXPECT_TRUE(!ec || ec == std::errc::no_such_file_or_directory) << ec.message();
}

class RepoTest : public ::testing::Test
{
protected:
    void SetUp() override { }

    void TearDown() override { }
};

// Reproduces the layer layout created by the 1.7 migration.
class LegacyLayerRemovalTest : public RepoTest
{
protected:
    void SetUp() override
    {
        const auto repoRoot = tempDir.path() / "repo-root";
        ASSERT_TRUE(fs::create_directories(repoRoot));
        auto created = OSTreeRepo::loadOrCreate(repoRoot, createRepoConfig());
        ASSERT_TRUE(created) << created.error().message();
        repo = std::move(*created);

        info = api::types::v1::PackageInfoV2{
            .arch = std::vector<std::string>{ "x86_64" },
            .channel = "main",
            .id = "org.test.legacy",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .version = "1.0.0",
        };
        std::ofstream(binaryDir.path() / "info.json") << nlohmann::json(info).dump();

        auto imported = repo->importLayerDir(package::LayerDir{ binaryDir.path() });
        ASSERT_TRUE(imported) << imported.error().message();

        auto reference = package::Reference::fromPackageInfo(info);
        ASSERT_TRUE(reference) << reference.error().message();
        ref = std::move(*reference);

        auto importedItem = repo->getLayerItem(*ref, "binary");
        ASSERT_TRUE(importedItem) << importedItem.error().message();

        layersDir = repoRoot / "layers";
        deployedPath = layersDir / importedItem->commit;
        legacyLayerDir =
          layersDir / info.channel / info.id / info.version / info.arch.front() / "binary";
    }

    void replaceDeployedLayerWithSymlink(const std::filesystem::path &target, bool relative = true)
    {
        std::error_code ec;
        fs::remove_all(deployedPath, ec);
        ASSERT_FALSE(ec) << ec.message();
        fs::create_directory_symlink(relative ? target.lexically_relative(layersDir) : target,
                                     deployedPath,
                                     ec);
        ASSERT_FALSE(ec) << ec.message();
    }

    TempDir tempDir;
    TempDir binaryDir;
    std::unique_ptr<OSTreeRepo> repo;
    api::types::v1::PackageInfoV2 info;
    std::optional<package::Reference> ref;
    std::filesystem::path layersDir;
    std::filesystem::path deployedPath;
    std::filesystem::path legacyLayerDir;
};

TEST_F(RepoTest, resolveDesktopFileExportPathUsesOverlayWhenPresent)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    const auto defaultDesktopPath = tempDir.path() / "entries/share/applications/org.test.desktop";
    const auto overlayDesktopPath =
      tempDir.path() / "entries/apps/share/applications/org.test.desktop";

    std::filesystem::create_directories(defaultDesktopPath.parent_path());
    std::filesystem::create_directories(overlayDesktopPath.parent_path());
    std::ofstream(overlayDesktopPath) << "overlay";

    ostreeRepo->wrapGetOverlayShareDirFunc = [&overlayDesktopPath]() {
        return overlayDesktopPath.parent_path().parent_path();
    };

    EXPECT_EQ(ostreeRepo->resolveDesktopFileExportPath("applications/org.test.desktop"),
              overlayDesktopPath);
}

TEST_F(RepoTest, resolveEntryExportPathMapsLegacySystemdUserPath)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    EXPECT_EQ(ostreeRepo->resolveEntryExportPath("share/systemd/user/test.service", false),
              tempDir.path() / "entries/lib/systemd/user/test.service");
}

TEST_F(RepoTest, resolveEntryExportPathSkipsLegacySystemdUserWhenLibPathPreferred)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    EXPECT_TRUE(
      ostreeRepo->resolveEntryExportPath("share/systemd/user/test.service", true).empty());
}

TEST_F(RepoTest, loadOrCreatePersistsConfigAndBootstrapsRepoArtifacts)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto config = createRepoConfig();
    ScopedUmask scopedUmask{ 0022 };
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(repo.has_value()) << repo.error().message();

    EXPECT_TRUE(fs::exists(repoRoot / "config.yaml"));
    EXPECT_TRUE(fs::exists(repoRoot / "repo"));
    EXPECT_TRUE(fs::exists(repoRoot / "states.json"));
    EXPECT_EQ(fs::status(repoRoot / "config.yaml").permissions() & fs::perms::mask,
              common::shared_file_permissions);
    EXPECT_EQ(fs::status(repoRoot / "repo").permissions() & fs::perms::mask,
              common::shared_directory_permissions);
    EXPECT_EQ(fs::status(repoRoot / "states.json").permissions() & fs::perms::mask,
              common::shared_file_permissions);
    EXPECT_EQ(fs::status(repoRoot / ".version").permissions() & fs::perms::mask,
              common::shared_file_permissions);

    auto entriesResult = repo->get()->fixExportAllEntries();
    ASSERT_TRUE(entriesResult.has_value()) << entriesResult.error().message();
    EXPECT_EQ(fs::status(repoRoot / "entries").permissions() & fs::perms::mask,
              common::shared_directory_permissions);
    EXPECT_EQ(fs::status(repoRoot / "entries/.version").permissions() & fs::perms::mask,
              common::shared_file_permissions);

    auto loaded = OSTreeRepo::loadFromPath(repoRoot);
    EXPECT_TRUE(loaded.has_value()) << loaded.error().message();

    auto fallbackConfig = createRepoConfig("fallback", "fallback", "https://example.com/fallback");
    auto loadedOrCreated = OSTreeRepo::loadOrCreate(repoRoot, fallbackConfig);
    ASSERT_TRUE(loadedOrCreated.has_value()) << loadedOrCreated.error().message();
    EXPECT_EQ((*loadedOrCreated)->getConfig().defaultRepo, config.defaultRepo);
}

TEST_F(RepoTest, exportLayerSignDataExportsWhitelistedPathForEveryLayerKindAndModule)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());
    ostreeRepo->wrapShouldExportSignDataFunc = []() -> utils::error::Result<bool> {
        return true;
    };

    const std::array<std::pair<std::string, std::string>, 3> layerTypes{
        std::pair{ "base", "develop" },
        std::pair{ "runtime", "runtime" },
        std::pair{ "custom", "custom-module" },
    };

    ScopedUmask scopedUmask{ 0022 };
    for (std::size_t i = 0; i < layerTypes.size(); ++i) {
        const auto commit = "commit-" + std::to_string(i);
        const auto source = tempDir.path() / "layers" / commit / "entries";
        fs::create_directories(source / "share/deepin-elf-verify/.elfsign");
        fs::create_directories(source / "share/applications");
        std::ofstream(source / "share/deepin-elf-verify/.elfsign/signature") << commit;
        std::ofstream(source / "share/applications/not-exported.desktop") << "desktop";

        api::types::v1::RepositoryCacheLayersItem item{
            .commit = commit,
            .info =
              api::types::v1::PackageInfoV2{
                .id = "org.test." + std::to_string(i),
                .kind = layerTypes[i].first,
                .packageInfoV2Module = layerTypes[i].second,
              },
        };

        auto result = ostreeRepo->exportLayerSignData(tempDir.path() / "entries", item);
        ASSERT_TRUE(result.has_value()) << result.error().message();
        EXPECT_TRUE(fs::is_symlink(tempDir.path() / "entries/share/deepin-elf-verify" / commit
                                   / ".elfsign/signature"));
    }

    EXPECT_FALSE(fs::exists(tempDir.path() / "entries/share/applications"));
    for (const auto &entry : fs::recursive_directory_iterator(tempDir.path() / "entries")) {
        if (entry.is_directory()) {
            EXPECT_EQ(entry.status().permissions() & fs::perms::mask,
                      common::shared_directory_permissions)
              << entry.path();
        }
    }
}

TEST_F(RepoTest, exportLayerSignDataSkipsPathNotInWhitelist)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());
    ostreeRepo->wrapShouldExportSignDataFunc = []() -> utils::error::Result<bool> {
        return false;
    };

    const std::string commit = "not-whitelisted";
    const auto source = tempDir.path() / "layers" / commit / "entries";
    fs::create_directories(source / "share/deepin-elf-verify/.elfsign");
    std::ofstream(source / "share/deepin-elf-verify/.elfsign/signature") << commit;

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = commit,
        .info = api::types::v1::PackageInfoV2{ .id = "org.test.not-whitelisted",
                                               .kind = "runtime",
                                               .packageInfoV2Module = "binary" },
    };

    auto result = ostreeRepo->exportLayerSignData(tempDir.path() / "entries", item);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(fs::exists(tempDir.path() / "entries/share/deepin-elf-verify" / commit));
}

TEST_F(RepoTest, exportLayerSignDataPropagatesWhitelistError)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());
    ostreeRepo->wrapShouldExportSignDataFunc = []() -> utils::error::Result<bool> {
        LINGLONG_TRACE("mock invalid export config");
        return LINGLONG_ERR("invalid export config");
    };

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = "invalid-config",
        .info = api::types::v1::PackageInfoV2{ .id = "org.test.invalid-config",
                                               .kind = "runtime",
                                               .packageInfoV2Module = "binary" },
    };

    auto result = ostreeRepo->exportLayerSignData(tempDir.path() / "entries", item);
    EXPECT_FALSE(result.has_value());
}

TEST_F(RepoTest, unexportAppEntriesRemovesSelectedModulesAndPreservesLayerSignData)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());
    std::ofstream(tempDir.path() / "states.json")
      << nlohmann::json(api::types::v1::RepositoryCache{ .config = createRepoConfig(),
                                                         .layers = {},
                                                         .llVersion = "test",
                                                         .version = "3" });
    ASSERT_TRUE(ostreeRepo->loadCache());
    ostreeRepo->wrapShouldExportSignDataFunc = []() -> utils::error::Result<bool> {
        return true;
    };

    const auto entriesDir = tempDir.path() / "entries";
    const std::array<std::string, 2> commits{ "binary-commit", "develop-commit" };
    std::vector<api::types::v1::RepositoryCacheLayersItem> items;

    for (const auto &commit : commits) {
        auto layerDir = tempDir.path() / "layers" / commit;
        auto source = layerDir / "entries";
        fs::create_directories(source / "share/applications");
        fs::create_directories(source / "share/deepin-elf-verify/.elfsign");
        std::ofstream(source / "share/applications" / (commit + ".desktop"))
          << "[Desktop Entry]\nType=Application\nName=" << commit << "\nExec=true\n";
        std::ofstream(source / "share/deepin-elf-verify/.elfsign/signature") << commit;

        api::types::v1::RepositoryCacheLayersItem item{
            .commit = commit,
            .info = api::types::v1::PackageInfoV2{ .id = "org.test.app",
                                                   .kind = "app",
                                                   .packageInfoV2Module = commit },
        };
        auto exported = ostreeRepo->exportLayerSignData(entriesDir, item);
        ASSERT_TRUE(exported.has_value()) << exported.error().message();

        fs::create_directories(entriesDir / "share/applications");
        fs::create_symlink(source / "share/applications" / (commit + ".desktop"),
                           entriesDir / "share/applications" / (commit + ".desktop"));
        items.emplace_back(std::move(item));
    }

    auto appEntriesUnexported = ostreeRepo->unexportAppEntries(entriesDir, { items.front() });
    ASSERT_TRUE(appEntriesUnexported.has_value()) << appEntriesUnexported.error().message();
    EXPECT_FALSE(
      fs::exists(entriesDir / "share/applications" / (items.front().commit + ".desktop")));
    EXPECT_TRUE(fs::exists(entriesDir / "share/applications" / (items.back().commit + ".desktop")));
    for (const auto &item : items) {
        EXPECT_TRUE(
          fs::exists(entriesDir / "share/deepin-elf-verify" / item.commit / ".elfsign/signature"));
    }

    appEntriesUnexported = ostreeRepo->unexportAppEntries(entriesDir, { items.back() });
    ASSERT_TRUE(appEntriesUnexported.has_value()) << appEntriesUnexported.error().message();
    EXPECT_FALSE(
      fs::exists(entriesDir / "share/applications" / (items.back().commit + ".desktop")));

    for (const auto &item : items) {
        auto signDataUnexported = ostreeRepo->unexportLayerSignData(entriesDir, item);
        ASSERT_TRUE(signDataUnexported.has_value()) << signDataUnexported.error().message();
        EXPECT_FALSE(fs::exists(entriesDir / "share/deepin-elf-verify" / item.commit));
    }
}

TEST_F(RepoTest, exportAppEntriesDoesNotExportElfVerificationDataAgain)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    const std::string commit = "app-commit";
    const auto source = tempDir.path() / "layers" / commit / "entries";
    fs::create_directories(source / "share/deepin-elf-verify/.elfsign");
    std::ofstream(source / "share/deepin-elf-verify/.elfsign/signature") << commit;

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = commit,
        .info =
          api::types::v1::PackageInfoV2{
            .id = "org.test.app",
            .kind = "app",
            .packageInfoV2Module = "binary",
          },
    };

    std::ignore = ostreeRepo->exportAppEntries(tempDir.path() / "entries", item);

    EXPECT_FALSE(fs::exists(tempDir.path() / "entries/share/deepin-elf-verify"));
}

TEST_F(RepoTest, exportAppEntriesLeavesCommandExportToTheAppView)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    const std::string commit = "no-entries-commit";
    fs::create_directories(tempDir.path() / "layers" / commit);

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = commit,
        .info =
          api::types::v1::PackageInfoV2{
            .command = std::vector<std::string>{ "myapp" },
            .id = "com.example.noentries",
            .kind = "app",
            .packageInfoV2Module = "binary",
          },
    };

    auto result = ostreeRepo->exportAppEntries(tempDir.path() / "entries", item);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_FALSE(fs::exists(tempDir.path() / "entries" / "bin" / "com.example.noentries"));
}

TEST_F(RepoTest, moduleViewUsesBinaryFirst)
{
    TempDir tempDir;
    TempDir developDir;
    TempDir binaryDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, createRepoConfig());
    ASSERT_TRUE(repo.has_value()) << repo.error().message();

    auto makeInfo = [](std::string module) {
        return api::types::v1::PackageInfoV2{
            .arch = std::vector<std::string>{ "x86_64" },
            .channel = "main",
            .id = "org.test.merge",
            .kind = "app",
            .packageInfoV2Module = std::move(module),
            .version = "1.0.0",
        };
    };
    const auto developInfo = makeInfo("develop");
    const auto binaryInfo = makeInfo("binary");

    std::ofstream(developDir.path() / "info.json") << nlohmann::json(developInfo).dump();
    std::ofstream(binaryDir.path() / "info.json") << nlohmann::json(binaryInfo).dump();

    auto ref = package::Reference::fromPackageInfo(binaryInfo);
    ASSERT_TRUE(ref.has_value()) << ref.error().message();

    ASSERT_TRUE(repo->get()->importLayerDirs({ { package::LayerDir{ developDir.path() }, {} },
                                               { package::LayerDir{ binaryDir.path() }, {} } }));
    auto importedDevelop = repo->get()->getLayerItem(*ref, "develop");
    ASSERT_TRUE(importedDevelop) << importedDevelop.error().message();
    EXPECT_FALSE(importedDevelop->commit.empty());
    EXPECT_EQ(importedDevelop->info.packageInfoV2Module, "develop");
    EXPECT_EQ(importedDevelop->repo, "local");

    auto importedBinary = repo->get()->getLayerItem(*ref, "binary");
    ASSERT_TRUE(importedBinary) << importedBinary.error().message();
    EXPECT_FALSE(importedBinary->commit.empty());
    EXPECT_EQ(importedBinary->info.packageInfoV2Module, "binary");
    EXPECT_EQ(importedBinary->repo, "local");

    const auto view = repo->get()->getDefaultView(*ref);
    ASSERT_EQ(view.size(), 2);
    EXPECT_EQ(view.front().commit, importedBinary->commit);
    EXPECT_EQ(view.back().commit, importedDevelop->commit);
    EXPECT_TRUE(repo->get()->getLayerDir(*importedBinary));
    EXPECT_TRUE(repo->get()->getLayerDir(*importedDevelop));
    EXPECT_FALSE(fs::exists(repoRoot / "merged"));
}

TEST_F(RepoTest, runtimeModuleViewsRequireAMainModulePerChannel)
{
    for (const bool otherChannelHasMainModule : { false, true }) {
        SCOPED_TRACE(otherChannelHasMainModule);
        TempDir tempDir;
        const auto repoRoot = tempDir.path() / "repo-root";
        ASSERT_TRUE(fs::create_directories(repoRoot));
        auto repo = OSTreeRepo::loadOrCreate(repoRoot, createRepoConfig());
        ASSERT_TRUE(repo) << repo.error().message();

        auto importModule = [&](const std::string &channel, const std::string &module) {
            const auto name = channel + "-" + module;
            const auto directory = tempDir.path() / name;
            fs::create_directories(directory / "files");
            const api::types::v1::PackageInfoV2 info{
                .arch = { "x86_64" },
                .channel = channel,
                .id = "org.test.merge",
                .kind = "runtime",
                .packageInfoV2Module = module,
                .version = "1.0.0",
            };
            std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
            std::ofstream(directory / "files" / name) << name;

            return repo->get()->importLayerDir(package::LayerDir(directory));
        };

        ASSERT_TRUE(importModule("main", "binary"));
        ASSERT_TRUE(importModule("main", "develop"));
        if (otherChannelHasMainModule) {
            ASSERT_TRUE(importModule("testing", "binary"));
            ASSERT_TRUE(importModule("testing", "locale"));
            ASSERT_TRUE(importModule("testing", "develop"));
        } else {
            auto imported = importModule("testing", "locale");
            ASSERT_FALSE(imported);
            EXPECT_THAT(imported.error().message(), testing::HasSubstr("Channel mismatch"));
        }

        const auto mainRef = package::Reference::parse("main:org.test.merge/1.0.0/x86_64").value();
        const auto testingRef =
          package::Reference::parse("testing:org.test.merge/1.0.0/x86_64").value();
        const auto &active = otherChannelHasMainModule ? testingRef : mainRef;
        for (int reload = 0; reload < 2; ++reload) {
            SCOPED_TRACE(reload);
            if (reload != 0) {
                repo->reset();
                repo = OSTreeRepo::loadFromPath(repoRoot);
                ASSERT_TRUE(repo) << repo.error().message();
            }

            EXPECT_EQ(repo->get()->getDefaultView(mainRef).size(), 2);
            EXPECT_EQ(repo->get()->getDefaultView(testingRef).size(),
                      otherChannelHasMainModule ? 3 : 0);
            const auto view = repo->get()->getDefaultView(active);
            ASSERT_EQ(view.size(), otherChannelHasMainModule ? 3 : 2);
            EXPECT_EQ(view.front().info.packageInfoV2Module, "binary");
            for (const auto &item : view) {
                EXPECT_EQ(item.info.channel, active.channel);
            }
        }
    }
}

TEST_F(LegacyLayerRemovalTest, removeCleansLegacySymlinkLayout)
{
    ASSERT_TRUE(fs::create_directories(legacyLayerDir));
    replaceDeployedLayerWithSymlink(legacyLayerDir);

    auto removed = repo->remove(*ref, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();

    // the symlink and empty legacy directories are removed
    expectNotExist(deployedPath);
    expectNotExist(legacyLayerDir);
    expectNotExist(layersDir / info.channel);
}

TEST_F(LegacyLayerRemovalTest, removeRemovesLegacyLayerContent)
{
    ASSERT_TRUE(fs::create_directories(legacyLayerDir));
    std::ofstream(legacyLayerDir / "layer-content") << "data";
    replaceDeployedLayerWithSymlink(legacyLayerDir);

    auto removed = repo->remove(*ref, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();

    // legacy layer content is removed
    expectNotExist(deployedPath);
    expectNotExist(legacyLayerDir);
    expectNotExist(layersDir / info.channel);
}

TEST_F(LegacyLayerRemovalTest, removeCleansDanglingLegacySymlink)
{
    // the legacy target is missing
    replaceDeployedLayerWithSymlink(legacyLayerDir);

    auto removed = repo->remove(*ref, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();

    expectNotExist(deployedPath);
}

TEST_F(LegacyLayerRemovalTest, removeKeepsLegacyTargetOutsideLayers)
{
    TempDir outsideDir;
    const auto externalTarget = outsideDir.path() / "x86_64";
    ASSERT_TRUE(fs::create_directories(externalTarget));
    std::ofstream(externalTarget / "layer-content") << "data";
    replaceDeployedLayerWithSymlink(externalTarget, false);

    auto removed = repo->remove(*ref, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();

    // the link is removed, but targets outside layers/ are kept
    expectNotExist(deployedPath);
    std::error_code ec;
    EXPECT_TRUE(fs::exists(externalTarget / "layer-content", ec));
    EXPECT_FALSE(ec) << ec.message();
}

TEST_F(LegacyLayerRemovalTest, removeKeepsRelativeLegacyTargetOutsideLayers)
{
    TempDir outsideDir;
    const auto externalTarget = outsideDir.path() / "x86_64";
    ASSERT_TRUE(fs::create_directories(externalTarget));
    std::ofstream(externalTarget / "layer-content") << "data";
    replaceDeployedLayerWithSymlink(externalTarget, true);

    auto removed = repo->remove(*ref, { "binary" }, RemoveMode::Immediate);
    ASSERT_TRUE(removed) << removed.error().message();

    // the link is removed, but relative targets escaping layers/ are kept
    expectNotExist(deployedPath);
    std::error_code ec;
    EXPECT_TRUE(fs::exists(externalTarget / "layer-content", ec));
    EXPECT_FALSE(ec) << ec.message();
}

TEST_F(RepoTest, loadOrCreatePrefersRepoLocalConfigOverFallbackConfig)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto repoLocalConfig =
      createRepoConfig("repo-local", "repo-local", "https://example.com/repo-local");
    auto fallbackConfig = createRepoConfig("fallback", "fallback", "https://example.com/fallback");
    auto saved = saveConfig(repoLocalConfig, repoRoot / "config.yaml");
    ASSERT_TRUE(saved.has_value()) << saved.error().message();

    auto repo = OSTreeRepo::loadOrCreate(repoRoot, fallbackConfig);
    ASSERT_TRUE(repo.has_value()) << repo.error().message();

    EXPECT_EQ(repo->get()->getConfig().defaultRepo, "repo-local");
    ASSERT_EQ(repo->get()->getConfig().repos.size(), 1);
    EXPECT_EQ(repo->get()->getConfig().repos.front().name, "repo-local");
    EXPECT_EQ(repo->get()->getConfig().repos.front().url, "https://example.com/repo-local");
}

TEST_F(RepoTest, getRepoByAliasUsesAliasOrName)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto config = api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = {
            api::types::v1::Repo{ .alias = "hub",
                                  .name = "myhub",
                                  .priority = 100,
                                  .url = "https://example.com/hub" },
            api::types::v1::Repo{ .alias = std::nullopt,
                                  .name = "stable",
                                  .priority = 0,
                                  .url = "https://example.com/stable" },
        },
        .version = 2,
    };
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(repo.has_value()) << repo.error().message();

    auto stable = repo->get()->getRepoByAlias("stable");
    ASSERT_TRUE(stable.has_value()) << stable.error().message();
    EXPECT_EQ(stable->name, "stable");
    EXPECT_EQ(stable->url, "https://example.com/stable");

    auto hub = repo->get()->getRepoByAlias("hub");
    ASSERT_TRUE(hub.has_value()) << hub.error().message();
    EXPECT_EQ(hub->name, "myhub");
    EXPECT_EQ(hub->url, "https://example.com/hub");

    EXPECT_FALSE(repo->get()->getRepoByAlias("myhub").has_value());
    EXPECT_FALSE(repo->get()->getRepoByAlias("missing").has_value());
}

TEST_F(RepoTest, loadOrCreateSynchronizesCacheWithLocalConfig)
{
    TempDir tempDir;
    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto initialConfig = createRepoConfig();
    auto created = OSTreeRepo::loadOrCreate(repoRoot, initialConfig);
    ASSERT_TRUE(created) << created.error().message();
    created->reset();

    auto localConfig = createRepoConfig("local", "local", "https://example.com/local");
    ASSERT_TRUE(saveConfig(localConfig, repoRoot / "config.yaml"));

    auto loaded = OSTreeRepo::loadOrCreate(repoRoot, initialConfig);
    ASSERT_TRUE(loaded) << loaded.error().message();
    EXPECT_EQ(nlohmann::json((*loaded)->getConfig()), nlohmann::json(localConfig));

    auto cacheConfig = RepoCache::loadConfig(repoRoot / "states.json");
    ASSERT_TRUE(cacheConfig) << cacheConfig.error().message();
    EXPECT_EQ(nlohmann::json(*cacheConfig), nlohmann::json(localConfig));
}

TEST_F(RepoTest, loadOrCreateRestoresMissingOrInvalidLocalConfigFromCache)
{
    TempDir tempDir;
    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto storedConfig = createRepoConfig("stored", "stored", "https://example.com/stored");
    auto created = OSTreeRepo::loadOrCreate(repoRoot, storedConfig);
    ASSERT_TRUE(created.has_value()) << created.error().message();
    created->reset();
    auto initialConfig = createRepoConfig("initial", "initial", "https://example.com/initial");

    for (const bool invalidConfig : { false, true }) {
        SCOPED_TRACE(invalidConfig);
        ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));
        if (invalidConfig) {
            std::ofstream(repoRoot / "config.yaml") << "invalid: [yaml";
        }

        auto loaded = OSTreeRepo::loadOrCreate(repoRoot, initialConfig);
        ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
        EXPECT_EQ(nlohmann::json((*loaded)->getConfig()), nlohmann::json(storedConfig));

        auto restoredConfig = loadConfig(repoRoot / "config.yaml");
        ASSERT_TRUE(restoredConfig.has_value()) << restoredConfig.error().message();
        EXPECT_EQ(nlohmann::json(*restoredConfig), nlohmann::json(storedConfig));

        auto cacheConfig = RepoCache::loadConfig(repoRoot / "states.json");
        ASSERT_TRUE(cacheConfig) << cacheConfig.error().message();
        EXPECT_EQ(nlohmann::json(*cacheConfig), nlohmann::json(storedConfig));
    }
}

TEST_F(RepoTest, loadOrCreateUsesInitialConfigForNewRepoWhenLocalConfigIsInvalid)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    std::ofstream(repoRoot / "config.yaml") << "invalid: [yaml";

    auto fallbackConfig = createRepoConfig("fallback", "fallback", "https://example.com/fallback");
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, fallbackConfig);

    ASSERT_TRUE(repo.has_value()) << repo.error().message();
    EXPECT_EQ((*repo)->getConfig().defaultRepo, fallbackConfig.defaultRepo);
    auto saved = loadConfig(repoRoot / "config.yaml");
    ASSERT_TRUE(saved.has_value()) << saved.error().message();
    EXPECT_EQ(saved->defaultRepo, fallbackConfig.defaultRepo);
}

TEST_F(RepoTest, loadOrCreateRejectsInvalidInitialConfigWhenRepoLocalConfigMissing)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto invalidConfig =
      api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 };
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, invalidConfig);

    EXPECT_FALSE(repo.has_value());
    EXPECT_FALSE(fs::exists(repoRoot / "config.yaml"));
}

TEST_F(RepoTest, MissingCacheIsRebuiltByLoadOrCreate)
{
    TempDir tempDir;

    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto config = createRepoConfig();
    auto created = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(created.has_value()) << created.error().message();

    std::error_code ec;
    fs::remove(repoRoot / "states.json", ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_FALSE(fs::exists(repoRoot / "states.json"));

    auto loaded = OSTreeRepo::loadFromPath(repoRoot);
    EXPECT_FALSE(loaded.has_value());

    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(recovered.has_value()) << recovered.error().message();
    EXPECT_TRUE(fs::exists(repoRoot / "states.json"));
}

TEST_F(RepoTest, ExistingCacheWithoutOstreeIsPreserved)
{
    TempDir tempDir;
    auto root = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(root));
    auto created = OSTreeRepo::loadOrCreate(root, createRepoConfig());
    ASSERT_TRUE(created);
    created->reset();
    std::ifstream input(root / "states.json");
    const std::string original(std::istreambuf_iterator<char>(input), {});
    ASSERT_TRUE(fs::remove_all(root / "repo"));
    EXPECT_FALSE(OSTreeRepo::loadOrCreate(root, createRepoConfig()));
    std::ifstream after(root / "states.json");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(after), {}), original);
    EXPECT_FALSE(fs::exists(root / "repo"));
}

TEST_F(RepoTest, ExistingRepoWithoutConfigSourcesUsesInitialConfig)
{
    TempDir tempDir;
    auto repoRoot = tempDir.path() / "repo-root";
    ASSERT_TRUE(fs::create_directories(repoRoot));

    auto config = createRepoConfig();
    auto created = OSTreeRepo::loadOrCreate(repoRoot, config);
    ASSERT_TRUE(created.has_value()) << created.error().message();
    created->reset();
    ASSERT_TRUE(fs::remove(repoRoot / "states.json"));
    ASSERT_TRUE(fs::remove(repoRoot / "config.yaml"));

    auto fallback = createRepoConfig("fallback", "fallback", "https://example.com/fallback");
    auto recovered = OSTreeRepo::loadOrCreate(repoRoot, fallback);
    ASSERT_TRUE(recovered) << recovered.error().message();
    EXPECT_EQ((*recovered)->getConfig(), fallback);
    EXPECT_EQ(loadConfig(repoRoot / "config.yaml").value(), fallback);
    EXPECT_EQ(RepoCache::loadConfig(repoRoot / "states.json").value(), fallback);
}

TEST_F(RepoTest, CreateNewIgnoresResidualLayoutFiles)
{
    TempDir tempDir;
    const auto root = tempDir.path();
    std::ofstream(root / ".version") << "1.5.0";
    for (const auto *name : { "layers", "entries", "merged" }) {
        ASSERT_TRUE(fs::create_directory(root / name));
        std::ofstream(root / name / "existing") << "keep";
    }

    auto created = OSTreeRepo::loadOrCreate(root, createRepoConfig());
    ASSERT_TRUE(created) << created.error().message();
    EXPECT_TRUE(OSTreeRepo::loadFromPath(root));
    for (const auto *name : { "layers", "entries", "merged" }) {
        EXPECT_TRUE(fs::exists(root / name / "existing"));
    }
}

TEST_F(RepoTest, exportDirRejectsDestinationsOutsideRoot)
{
    TempDir tempDir("repo_export_path_");
    const auto root = tempDir.path();
    const auto source = root / "src";
    const auto entries = root / "entries";
    fs::create_directories(source);
    MockOstreeRepo repo(root);
    for (const auto &destination :
         { root / "outside", fs::path("../outside"), fs::path("share/../../outside") }) {
        SCOPED_TRACE(destination.string());
        EXPECT_FALSE(repo.exportDir("appID", source, entries, destination, 10).has_value());
    }
    EXPECT_FALSE(fs::exists(entries));
    EXPECT_FALSE(fs::exists(root / "outside"));
}

TEST_F(RepoTest, exportDirPreservesDesktopLocationsDuringRebuild)
{
    for (const bool overlayEnabled : { false, true }) {
        for (const int existingLocations : { 0, 1, 2, 3 }) {
            SCOPED_TRACE(existingLocations);
            SCOPED_TRACE(overlayEnabled);
            TempDir tempDir("repo_export_rebuild_");
            const auto root = tempDir.path();
            const auto live = root / "entries";
            const auto staging = root / "entries_new_test";
            const fs::path defaultPath = "share/applications/nested/test.desktop";
            const fs::path overlayPath =
              overlayEnabled ? "apps/share/applications/nested/test.desktop" : defaultPath;
            const auto source = root / "src/share/applications";
            fs::create_directories(source / "nested");
            std::ofstream(source / "nested/test.desktop") << "[Desktop Entry]\nName=Test\n";
            fs::create_directories((live / defaultPath).parent_path());
            fs::create_directories((live / overlayPath).parent_path());
            // Broken links must still count as existing desktop locations.
            if (existingLocations & 1) {
                fs::create_symlink("missing-default", live / defaultPath);
            }
            if ((existingLocations & 2) && (overlayEnabled || !(existingLocations & 1))) {
                fs::create_symlink("missing-overlay", live / overlayPath);
            }
            MockOstreeRepo repo(root);
            repo.wrapGetOverlayShareDirFunc = [live, overlayEnabled]() {
                return live / (overlayEnabled ? "apps/share" : "share");
            };
            for (int pass = 0; pass < 2; ++pass) {
                auto result = repo.exportDir("appID", source, staging, "share/applications", 10);
                ASSERT_TRUE(result.has_value()) << result.error().message();
            }
            const bool expectDefault = !overlayEnabled || (existingLocations & 1);
            const bool expectOverlay =
              !overlayEnabled || (existingLocations & 2) || existingLocations == 0;
            EXPECT_EQ(fs::is_symlink(staging / defaultPath), expectDefault);
            EXPECT_EQ(fs::is_symlink(staging / overlayPath), expectOverlay);
            // Exporting to staging must not modify the live tree.
            if (existingLocations & 1) {
                EXPECT_EQ(fs::read_symlink(live / defaultPath), "missing-default");
            }
            if ((existingLocations & 2) && overlayEnabled) {
                EXPECT_EQ(fs::read_symlink(live / overlayPath), "missing-overlay");
            }
            fs::rename(live, root / "entries_old_test");
            fs::rename(staging, live);
            if (expectDefault) {
                EXPECT_TRUE(fs::equivalent(live / defaultPath, source / "nested/test.desktop"));
            }
            if (expectOverlay) {
                EXPECT_TRUE(fs::equivalent(live / overlayPath, source / "nested/test.desktop"));
            }
        }
    }
}

TEST_F(RepoTest, exportDir)
{
    // 准备测试环境
    TempDir tempDir("repo_test_");
    std::error_code ec;
    bool created = fs::create_directories(tempDir.path(), ec);
    EXPECT_FALSE(ec) << "Error creating directory: " << ec.message();
    EXPECT_TRUE(fs::exists(tempDir.path())) << "Directory not created";

    std::string repoPath = tempDir.path().string();
    std::string ostreeRepoPath = repoPath + "/repo";
    std::string remoteEndpoint = "https://store-llrepo.deepin.com/repos/";
    std::string remoteRepoName = "repo";

    // 初始化配置和repo对象
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(repoPath);

    // 创建测试文件和目录结构，包括XDG标准文件
    fs::path srcDirPath = tempDir.path() / "src";
    created = fs::create_directories(srcDirPath, ec);
    EXPECT_TRUE(created) << "Failed to create source directory";
    EXPECT_FALSE(ec) << "Error creating source directory: " << ec.message();
    EXPECT_TRUE(fs::exists(srcDirPath)) << "Source directory not created";

    // 创建普通测试文件
    std::ofstream(srcDirPath / "test1.txt").close();
    std::ofstream(srcDirPath / "test2.txt") << "test2.txt";

    // 创建子目录和文件
    created = fs::create_directories(srcDirPath / "subdir", ec);
    EXPECT_TRUE(created) << "Failed to create subdirectory";
    EXPECT_FALSE(ec) << "Error creating subdirectory: " << ec.message();
    EXPECT_TRUE(fs::exists(srcDirPath / "subdir")) << "Subdirectory not created";
    std::ofstream(srcDirPath / "subdir" / "test3.txt").close();

    // 创建XDG标准文件
    created = fs::create_directories(srcDirPath / "share" / "applications" / "test", ec);
    EXPECT_TRUE(created) << "Failed to create applications directory";
    EXPECT_FALSE(ec) << "Error creating applications directory: " << ec.message();
    EXPECT_TRUE(fs::exists(srcDirPath / "share" / "applications" / "test"))
      << "Applications directory not created";
    std::ofstream desktopFile(srcDirPath / "share" / "applications" / "test" / "test.desktop");
    desktopFile << "[Desktop Entry]\n"
                << "Name=Test App\n"
                << "Exec=test\n"
                << "Type=Application\n";
    desktopFile.close();

    created = fs::create_directories(srcDirPath / "share" / "dbus-1" / "services", ec);
    EXPECT_TRUE(created) << "Failed to create dbus services directory";
    EXPECT_FALSE(ec) << "Error creating dbus services directory: " << ec.message();
    EXPECT_TRUE(fs::exists(srcDirPath / "share" / "dbus-1" / "services"))
      << "Dbus services directory not created";
    std::ofstream dbusServiceFile(srcDirPath / "share" / "dbus-1" / "services"
                                  / "org.test.service");
    dbusServiceFile << "[D-BUS Service]\n"
                    << "Name=org.test\n"
                    << "Exec=/bin/test\n";
    dbusServiceFile.close();

    created = fs::create_directories(srcDirPath / "lib" / "systemd" / "system", ec);
    EXPECT_TRUE(created) << "Failed to create systemd directory";
    EXPECT_FALSE(ec) << "Error creating systemd directory: " << ec.message();
    EXPECT_TRUE(fs::exists(srcDirPath / "lib" / "systemd" / "system"))
      << "Systemd directory not created";
    std::ofstream systemdServiceFile(srcDirPath / "lib" / "systemd" / "system" / "test.service");
    systemdServiceFile << "[Unit]\n"
                       << "Description=Test Service\n\n"
                       << "[Service]\n"
                       << "ExecStart=/bin/test\n";
    systemdServiceFile.close();

    // 测试exportDir功能
    fs::path destDirPath = tempDir.path() / "entries";
    ostreeRepo->wrapGetOverlayShareDirFunc = [destDirPath]() {
        return destDirPath / "share";
    };
    {
        // 测试目标目录已存在同名文件的情况
        fs::create_directories(destDirPath, ec);
        fs::create_symlink("noexist", destDirPath / "test2.txt");
        created = fs::create_directories(destDirPath / "share" / "applications", ec);
        EXPECT_TRUE(created) << "Failed to create destination applications directory";
        EXPECT_FALSE(ec) << "Error creating destination applications directory: " << ec.message();
        EXPECT_TRUE(fs::exists(destDirPath / "share" / "applications"))
          << "Destination applications directory not created";
        std::ofstream(destDirPath / "share" / "applications" / "test").close();
        auto result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        auto status = fs::status(destDirPath / "share" / "applications" / "test", ec);
        EXPECT_FALSE(ec) << "Unexpected error code: " << ec.message();
        EXPECT_EQ(status.type(), fs::file_type::directory);

        // 非标准路径会被忽略
        EXPECT_TRUE(fs::exists(destDirPath / "test1.txt"));
        EXPECT_TRUE(fs::exists(destDirPath / "test2.txt"));
        std::ifstream ifs(destDirPath / "test2.txt");
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            (std::istreambuf_iterator<char>()));
        EXPECT_EQ(content, "test2.txt");
        EXPECT_TRUE(fs::exists(destDirPath / "subdir" / "test3.txt"));

        // 验证XDG标准文件
        EXPECT_TRUE(fs::exists(destDirPath / "share" / "applications" / "test" / "test.desktop"));
        EXPECT_TRUE(
          fs::exists(srcDirPath / "share/applications/test/test.desktop.linyaps.original"));
        EXPECT_TRUE(
          !fs::exists(destDirPath / "share/applications/test/test.desktop.linyaps.original"));
        EXPECT_TRUE(fs::exists(destDirPath / "share" / "dbus-1" / "services" / "org.test.service"));
        EXPECT_TRUE(fs::exists(destDirPath / "lib" / "systemd" / "system" / "test.service"));
        // 测试重复导出
        result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        EXPECT_FALSE(ec) << "Unexpected error code: " << ec.message();
    }
    ostreeRepo->wrapGetOverlayShareDirFunc = [destDirPath]() {
        return destDirPath / "apps/share";
    };
    // 如果defaultShareDir已存在desktop, 则优先导出到defaultShareDir目录
    {
        auto result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        EXPECT_FALSE(ec) << "Unexpected error code: " << ec.message();
        EXPECT_TRUE(fs::exists(destDirPath / "share/applications/test/test.desktop"));
        EXPECT_TRUE(!fs::exists(destDirPath / "app/share/applications/test/test.desktop"));
        // 测试重复导出
        result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        EXPECT_FALSE(ec) << "Unexpected error code: " << ec.message();
    }
    // 如果defaultShareDir不存在desktop, 则导出到overlayShareDir目录
    fs::remove_all(destDirPath);
    {
        auto result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        EXPECT_TRUE(!fs::exists(destDirPath / "share/applications/test/test.desktop"));
        EXPECT_TRUE(fs::exists(destDirPath / "apps/share/applications/test/test.desktop"));
        // 测试重复导出
        result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
    }
    // 如果两个目录都有desktop，则导出到两个目录
    {
        std::ofstream(destDirPath / "share/applications/test/test.desktop").close();
        EXPECT_TRUE(!fs::is_symlink(destDirPath / "share/applications/test/test.desktop"));
        auto result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
        EXPECT_TRUE(fs::exists(destDirPath / "share/applications/test/test.desktop"));
        EXPECT_TRUE(fs::exists(destDirPath / "apps/share/applications/test/test.desktop"));
        EXPECT_TRUE(fs::is_symlink(destDirPath / "share/applications/test/test.desktop"));
        EXPECT_TRUE(fs::is_symlink(destDirPath / "apps/share/applications/test/test.desktop"));
        // 测试重复导出
        result = ostreeRepo->exportDir("appID", srcDirPath.string(), destDirPath, "", 10);
        EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
    }

    // 测试空目录导出
    fs::path emptyDirPath = tempDir.path() / "empty";
    created = fs::create_directories(emptyDirPath, ec);
    EXPECT_TRUE(created) << "Failed to create empty directory";
    EXPECT_FALSE(ec) << "Error creating empty directory: " << ec.message();
    EXPECT_TRUE(fs::exists(emptyDirPath)) << "Empty directory not created";
    fs::path emptyDestPath = tempDir.path() / "empty_dest";
    auto result = ostreeRepo->exportDir("appID", emptyDirPath.string(), emptyDestPath, "", 10);
    EXPECT_TRUE(result.has_value()) << "exportDir failed: " << result.error().message();
    EXPECT_FALSE(ec) << "Unexpected error code: " << ec.message();
    EXPECT_TRUE(fs::exists(emptyDestPath));
}

} // namespace

namespace {

using ::testing::_;
using ::testing::Return;

struct AppData
{
    const char *app_id;
    const char *arch;
    const char *base;
    const char *channel;
    const char *description;
    const char *id;
    const char *kind;
    const char *module;
    const char *name;
    const char *repo_name;
    const char *runtime;
    long size;
    const char *uab_url;
    const char *version;
};

auto create_response_from_data(const std::vector<AppData> &app_data_list)
{
    list_t *list = list_createList();
    for (const auto &data : app_data_list) {
        auto *item = request_register_struct_create(
          strdup(data.app_id ? data.app_id : "com.example.app"),
          strdup(data.arch ? data.arch
                           : package::Architecture::currentCPUArchitecture().toString().c_str()),
          strdup(data.base ? data.base : "base"),
          strdup(data.channel ? data.channel : "main"),
          strdup(data.description ? data.description : "description"),
          strdup(data.id ? data.id : "id"),
          strdup(data.kind ? data.kind : "app"),
          strdup(data.module ? data.module : "binary"),
          strdup(data.name ? data.name : "name"),
          strdup(data.repo_name ? data.repo_name : "stable"),
          strdup(data.runtime ? data.runtime : "runtime"),
          data.size,
          strdup(data.uab_url ? data.uab_url : "localhost"),
          strdup(data.version ? data.version : "1.0.0"));
        list_addElement(list, item);
    }
    return fuzzy_search_app_200_response_create(200, list, nullptr, nullptr);
}

auto create_response_from_raw_data(const std::vector<AppData> &app_data_list)
{
    list_t *list = list_createList();
    for (const auto &data : app_data_list) {
        auto dup = [](const char *s) {
            return s == nullptr ? nullptr : strdup(s);
        };
        auto *item = request_register_struct_create(dup(data.app_id),
                                                    dup(data.arch),
                                                    dup(data.base),
                                                    dup(data.channel),
                                                    dup(data.description),
                                                    dup(data.id),
                                                    dup(data.kind),
                                                    dup(data.module),
                                                    dup(data.name),
                                                    dup(data.repo_name),
                                                    dup(data.runtime),
                                                    data.size,
                                                    dup(data.uab_url),
                                                    dup(data.version));
        list_addElement(list, item);
    }
    return fuzzy_search_app_200_response_create(200, list, nullptr, nullptr);
}

class OSTreeRepoMock : public repo::OSTreeRepo
{
public:
    OSTreeRepoMock(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(std::unique_ptr<ClientAPIWrapper>,
                createClientV2,
                (const std::string &url),
                (override, const));
};

class OSTreeRepoAccessor : public repo::OSTreeRepo
{
public:
    using repo::OSTreeRepo::buildPullRefCandidates;

    OSTreeRepoAccessor()
        : repo::OSTreeRepo("")
    {
    }
};

class MockClientAPIWrapper : public ClientAPIWrapper
{
public:
    MockClientAPIWrapper(apiClient_t *client)
        : ClientAPIWrapper(client)
    {
    }

    MOCK_METHOD((std::unique_ptr<fuzzy_search_app_200_response_t,
                                 decltype(&fuzzy_search_app_200_response_free)>),
                fuzzySearch,
                (request_fuzzy_search_req_t * req),
                (override));
    MOCK_METHOD((std::unique_ptr<sign_in_200_response_t, decltype(&sign_in_200_response_free)>),
                signIn,
                (request_auth_t * req),
                (override));
    MOCK_METHOD((std::unique_ptr<new_upload_task_id_200_response_t,
                                 decltype(&new_upload_task_id_200_response_free)>),
                newUploadTaskID,
                (char *token, schema_new_upload_task_req_t *req),
                (override));
    MOCK_METHOD(
      (std::unique_ptr<api_upload_task_file_resp_t, decltype(&api_upload_task_file_resp_free)>),
      uploadTaskFile,
      (char *token, char *taskID, binary_t *binary),
      (override));
    MOCK_METHOD((std::unique_ptr<upload_task_info_200_response_t,
                                 decltype(&upload_task_info_200_response_free)>),
                uploadTaskInfo,
                (char *token, char *taskID),
                (override));
};

TEST(OSTreeRepoTest, searchRemote_Search)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    std::vector<AppData> test_data = { { .app_id = "com.example.cpp", .version = "1.0.0" } };
    auto resp = create_response_from_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(result->size(), 1);
    EXPECT_EQ((*result)[0].id, "com.example.cpp");
    EXPECT_EQ((*result)[0].version, "1.0.0");
    EXPECT_EQ((*result)[0].schemaVersion, PACKAGE_INFO_VERSION);
    EXPECT_EQ(
      (*result)[0].arch,
      std::vector<std::string>{ package::Architecture::currentCPUArchitecture().toString() });
    EXPECT_EQ((*result)[0].size, 0);
}

TEST(OSTreeRepoTest, searchRemote_SkipMissingRequired)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    const auto host = package::Architecture::currentCPUArchitecture().toString();
    std::vector<AppData> test_data = {
        { .app_id = "com.example.ok",
          .arch = host.c_str(),
          .base = "base",
          .channel = "main",
          .kind = "app",
          .module = "binary",
          .name = "name",
          .version = "1.0.0" },
        { .app_id = "com.example.bad",
          .arch = host.c_str(),
          .base = nullptr,
          .channel = "main",
          .kind = "app",
          .module = "binary",
          .name = "name",
          .version = "1.0.0" },
    };
    auto resp = create_response_from_raw_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(result->size(), 1);
    EXPECT_EQ((*result)[0].id, "com.example.ok");
}

TEST(OSTreeRepoTest, searchRemote_SkipNullEntry)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    list_t *list = list_createList();
    list_addElement(list, nullptr);
    auto resp = fuzzy_search_app_200_response_create(200, list, nullptr, nullptr);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig);

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(result->empty());
}

TEST(OSTreeRepoTest, searchRemote_MissingOptionalFields)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    const auto host = package::Architecture::currentCPUArchitecture().toString();
    std::vector<AppData> test_data = { { .app_id = "com.example.cpp",
                                         .arch = host.c_str(),
                                         .base = "base",
                                         .channel = "main",
                                         .description = nullptr,
                                         .kind = "app",
                                         .module = "binary",
                                         .name = "name",
                                         .runtime = nullptr,
                                         .version = "1.0.0" } };
    auto resp = create_response_from_raw_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(result->size(), 1);
    EXPECT_FALSE((*result)[0].description.has_value());
    EXPECT_FALSE((*result)[0].runtime.has_value());
    EXPECT_EQ((*result)[0].schemaVersion, PACKAGE_INFO_VERSION);
}

TEST(OSTreeRepoTest, BuildPullRefCandidatesFallbackToRuntimeForBinary)
{
    auto ref = package::Reference::parse("stable:org.deepin.demo/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << ref.error().message();

    auto candidates = OSTreeRepoAccessor::buildPullRefCandidates(*ref, "binary");

    ASSERT_EQ(candidates.size(), 2);
    EXPECT_EQ(candidates[0], "stable/org.deepin.demo/1.0.0/x86_64/binary");
    EXPECT_EQ(candidates[1], "stable/org.deepin.demo/1.0.0/x86_64/runtime");
}

TEST(OSTreeRepoTest, RemoteSearchPreservesChannelScopeAndFiltersUnexpectedArchitectures)
{
    const auto host = package::Architecture::currentCPUArchitecture().toString();
    const std::string other = host == "arm64" ? "x86_64" : "arm64";
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;
    const auto remote = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    for (const auto &arch : { host, other }) {
        SCOPED_TRACE(arch);
        const auto query = package::FuzzyReference::parse(arch == host ? "com.example.app"
                                                                       : "com.example.app//" + arch)
                             .value();
        auto client = std::make_unique<MockClientAPIWrapper>(
          apiClient_create_with_base_path(remote.url.c_str(), nullptr, nullptr));
        EXPECT_CALL(*client, fuzzySearch(_)).WillOnce([&](const auto *request) {
            EXPECT_STREQ(request->arch, arch.c_str());
            EXPECT_EQ(request->channel, nullptr);
            auto *resp = create_response_from_data({
              { .app_id = "com.example.app", .arch = host.c_str(), .channel = "stable" },
              { .app_id = "com.example.app", .arch = other.c_str(), .channel = "testing" },
            });
            return std::unique_ptr<fuzzy_search_app_200_response_t,
                                   decltype(&fuzzy_search_app_200_response_free)>(
              resp,
              &fuzzy_search_app_200_response_free);
        });
        EXPECT_CALL(mockRepo, createClientV2(remote.url))
          .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(std::move(client))));
        auto result = repo.searchRemote(query, remote, true);
        ASSERT_TRUE(result) << result.error().message();
        ASSERT_EQ(result->size(), 1U);
        EXPECT_EQ(result->front().arch, std::vector<std::string>{ arch });
        EXPECT_EQ(result->front().channel, arch == host ? "stable" : "testing");
    }
}

TEST(OSTreeRepoTest, searchRemote_MatchVersion)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app/1.0");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    std::vector<AppData> test_data = { { .app_id = "com.example.app", .version = "1.0.0" },
                                       { .app_id = "com.example.app", .version = "2.0.0" },
                                       { .app_id = "com.example.app", .version = "2.1.0" } };
    auto resp = create_response_from_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig, true);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(result->size(), 1);
    EXPECT_EQ((*result)[0].id, "com.example.app");
    EXPECT_EQ((*result)[0].version, "1.0.0");
}

TEST(OSTreeRepoTest, searchRemote_MatchId)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("example");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    std::vector<AppData> test_data = { { .app_id = "com.example", .version = "1.0.0" },
                                       { .app_id = "example.app2", .version = "2.0.0" },
                                       { .app_id = "com.example.app3", .version = "1.0.0" },
                                       { .app_id = "example", .version = "1.0.0" } };
    auto resp = create_response_from_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig, true);

    EXPECT_TRUE(result.has_value());
    EXPECT_EQ(result->size(), 1);
    EXPECT_EQ((*result)[0].id, "example");
    EXPECT_EQ((*result)[0].version, "1.0.0");
}

TEST(OSTreeRepoTest, searchRemote_Empty)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.nonexistent.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    std::vector<AppData> test_data = {};
    auto resp = create_response_from_data(test_data);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        resp,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig, true);

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(result->empty());
}

TEST(OSTreeRepoTest, searchRemote_RemoteError)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };
    auto client = apiClient_create_with_base_path(repoConfig.url.c_str(), nullptr, nullptr);
    auto clientAPI = new MockClientAPIWrapper(client);

    EXPECT_CALL(*clientAPI, fuzzySearch(_))
      .WillOnce(Return(std::unique_ptr<fuzzy_search_app_200_response_t,
                                       decltype(&fuzzy_search_app_200_response_free)>(
        nullptr,
        &fuzzy_search_app_200_response_free)));
    EXPECT_CALL(mockRepo, createClientV2(repoConfig.url))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = repo.searchRemote(*fuzzyRef, repoConfig, true);

    EXPECT_FALSE(result.has_value());
}

namespace {

class OSTreeRepoMock : public repo::OSTreeRepo
{
public:
    OSTreeRepoMock(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<std::vector<api::types::v1::PackageInfoV2>>,
                searchRemote,
                (const package::FuzzyReference &fuzzyRef,
                 const api::types::v1::Repo &repo,
                 bool semanticMatching),
                (override, const, noexcept));

    MOCK_METHOD(std::vector<std::vector<api::types::v1::Repo>>,
                getPriorityGroupedRepos,
                (),
                (override, const, noexcept));
};

;

TEST(OSTreeRepoTest, RemoteRequirementUsesSameDefaultsForLookupValidationAndDisplay)
{
    TempDir tempDir;
    OSTreeRepoMock repository(tempDir.path());
    const auto host = package::Architecture::currentCPUArchitecture().toString();
    const std::string other = host == "arm64" ? "x86_64" : "arm64";
    const auto remote = api::types::v1::Repo{ .name = "packages", .priority = 10 };
    for (const bool explicitFields : { false, true }) {
        const std::string id = "org.example.app";
        const auto query = package::FuzzyReference::parse(
                             explicitFields ? "beta:" + id + "/1.0/" + other : id + "/1.0")
                             .value();
        const auto original = query.toString();
        const std::string channel = explicitFields ? "beta" : "main";
        const auto arch = explicitFields ? other : host;
        const auto expected = channel + ":" + id + "/1.0/" + arch;
        SCOPED_TRACE(expected);
        EXPECT_CALL(repository, getPriorityGroupedRepos())
          .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{ { remote } }));
        using Fuzzy = package::FuzzyReference;
        EXPECT_CALL(repository,
                    searchRemote(testing::AllOf(testing::Field(&Fuzzy::channel, channel),
                                                testing::Field(&Fuzzy::id, query.id),
                                                testing::Field(&Fuzzy::version, query.version),
                                                testing::Field(&Fuzzy::arch, query.arch)),
                                 _,
                                 true))
          .WillOnce(
            Return(std::vector<api::types::v1::PackageInfoV2>{ { .arch = { arch },
                                                                 .channel = channel,
                                                                 .id = id,
                                                                 .kind = "app",
                                                                 .packageInfoV2Module = "binary",
                                                                 .version = "1.0.1" } }));
        auto resolved = repository.resolveRemoteRequirement(query);
        ASSERT_TRUE(resolved) << resolved.error().message();
        EXPECT_EQ(repo::describeRequirement(query), expected);
        EXPECT_TRUE(repo::matchesRequirement(resolved->reference, query));
        auto wrongChannel = resolved->reference;
        wrongChannel.channel = "testing";
        EXPECT_FALSE(repo::matchesRequirement(wrongChannel, query));
        auto wrongArch = resolved->reference;
        wrongArch.arch = package::Architecture::parse(explicitFields ? host : other).value();
        EXPECT_FALSE(repo::matchesRequirement(wrongArch, query));
        EXPECT_EQ(query.toString(), original);
    }
}

TEST(OSTreeRepoTest, LocalLayerResolutionSharesRequirementAndTargetRules)
{
    const auto host = package::Architecture::currentCPUArchitecture();
    const auto other =
      package::Architecture::parse(host.toString() == "arm64" ? "x86_64" : "arm64").value();
    auto makeLayer = [](std::string channel, std::string version, const std::string &arch) {
        return repo::LayerItem{
            .info = api::types::v1::PackageInfoV2{ .arch = { arch },
                                                   .channel = std::move(channel),
                                                   .id = "org.example.resolve",
                                                   .kind = "runtime",
                                                   .packageInfoV2Module = "binary",
                                                   .version = std::move(version) },
            .state = repo::LayerState::Ready,
        };
    };

    const auto older = makeLayer("main", "1.2.3", host.toString());
    const auto newer = makeLayer("main", "1.2.4", host.toString());
    const auto beta = makeLayer("beta", "3.0.0", host.toString());
    const auto foreign = makeLayer("main", "2.0.0", other.toString());
    const auto invalid = makeLayer("main", "", host.toString());
    const std::vector<repo::LayerItem> layers{ beta, foreign, newer, older };
    const std::vector<const repo::LayerItem *> indexed{ &beta, &foreign, &newer, &older };

    const auto requirement = package::FuzzyReference::parse("org.example.resolve/1.2").value();
    auto resolved =
      repo::resolveLocalFromLayers(layers, requirement, repo::LocalResolvePolicy::Requirement);
    ASSERT_TRUE(resolved) << resolved.error().message();
    EXPECT_EQ(resolved->version.toString(), "1.2.4");
    auto indexedResult =
      repo::resolveLocalFromLayers(indexed, requirement, repo::LocalResolvePolicy::Requirement);
    ASSERT_TRUE(indexedResult) << indexedResult.error().message();
    EXPECT_EQ(*indexedResult, *resolved);

    auto target =
      repo::resolveLocalFromLayers(layers, requirement, repo::LocalResolvePolicy::Target);
    ASSERT_FALSE(target);
    EXPECT_EQ(target.error().code(),
              static_cast<int>(utils::error::ErrorCode::LayerCompatibilityError));

    const auto channelFuzzy =
      package::FuzzyReference::parse("org.example.resolve/3.0.0").value().withFallbackArch(host);
    auto betaTarget =
      repo::resolveLocalFromLayers(layers, channelFuzzy, repo::LocalResolvePolicy::Target);
    ASSERT_TRUE(betaTarget) << betaTarget.error().message();
    EXPECT_EQ(betaTarget->channel, "beta");
    const std::vector<repo::LayerItem> betaOnly{ beta };
    auto mainRequirement =
      repo::resolveLocalFromLayers(betaOnly, channelFuzzy, repo::LocalResolvePolicy::Requirement);
    ASSERT_FALSE(mainRequirement);
    EXPECT_EQ(mainRequirement.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppNotFoundFromLocal));

    const auto archFuzzy =
      package::FuzzyReference::parse("org.example.resolve/2.0.0").value().withFallbackArch(other);
    const std::vector<repo::LayerItem> foreignOnly{ foreign };
    auto otherArch =
      repo::resolveLocalFromLayers(foreignOnly, archFuzzy, repo::LocalResolvePolicy::Requirement);
    ASSERT_TRUE(otherArch) << otherArch.error().message();
    EXPECT_EQ(otherArch->arch.toString(), other.toString());
    auto hostFallback = repo::resolveLocalFromLayers(
      foreignOnly,
      package::FuzzyReference::parse("org.example.resolve/2.0.0").value(),
      repo::LocalResolvePolicy::Requirement);
    ASSERT_FALSE(hostFallback);
    EXPECT_EQ(hostFallback.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppNotFoundFromLocal));

    const std::vector<repo::LayerItem> invalidLayers{ invalid, older };
    auto invalidResolution = repo::resolveLocalFromLayers(invalidLayers,
                                                          requirement,
                                                          repo::LocalResolvePolicy::Requirement);
    ASSERT_FALSE(invalidResolution);
    EXPECT_THAT(invalidResolution.error().message(), testing::HasSubstr("parse"));
    const std::vector<const repo::LayerItem *> invalidIndex{ &invalid, &older };
    auto indexedError = repo::resolveLocalFromLayers(invalidIndex,
                                                     requirement,
                                                     repo::LocalResolvePolicy::Requirement);
    ASSERT_FALSE(indexedError);
    EXPECT_EQ(indexedError.error().code(), invalidResolution.error().code());
    EXPECT_EQ(indexedError.error().message(), invalidResolution.error().message());
}

TEST(OSTreeRepoTest, matchRemoteByPriority_SpecifiedRepo)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");
    auto repoConfig = api::types::v1::Repo{ .name = "test", .url = "http://localhost:8080" };

    const auto host = package::Architecture::currentCPUArchitecture();
    using Fuzzy = package::FuzzyReference;
    EXPECT_CALL(mockRepo,
                searchRemote(testing::AllOf(testing::Field(&Fuzzy::channel, std::string("main")),
                                            testing::Field(&Fuzzy::arch, std::nullopt)),
                             _,
                             true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        api::types::v1::PackageInfoV2{ .arch = { host.toString() },
                                       .channel = "main",
                                       .id = "com.example.app",
                                       .version = "1.0.0" },
      }));

    auto result = repo.matchRemoteByPriority(*fuzzyRef, repoConfig);

    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE(result->empty());
    const auto &repoPackages = result->getRepoPackages();
    EXPECT_EQ(repoPackages.size(), 1);
    EXPECT_EQ(repoPackages.front().first.name, "test");
    EXPECT_EQ(repoPackages.front().second[0].id, "com.example.app");
    EXPECT_EQ(repoPackages.front().second[0].version, "1.0.0");
}

TEST(OSTreeRepoTest, matchRemoteByPriority_NoRepoSpecified_Success)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo1", .priority = 2, .url = "http://localhost:8081" },
        },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo2", .priority = 1, .url = "http://localhost:8081" },
          api::types::v1::Repo{ .name = "repo3", .priority = 1, .url = "http://localhost:8082" } },
      }));

    EXPECT_CALL(mockRepo, searchRemote(_, _, true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        api::types::v1::PackageInfoV2{ .id = "com.example.app", .version = "1.0.0" },
      }));

    auto result = repo.matchRemoteByPriority(*fuzzyRef);

    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE(result->empty());
    const auto &repoPackages = result->getRepoPackages();
    EXPECT_EQ(repoPackages.size(), 1);
    EXPECT_EQ(repoPackages.front().first.name, "repo1");
    EXPECT_EQ(repoPackages.front().second[0].id, "com.example.app");
    EXPECT_EQ(repoPackages.front().second[0].version, "1.0.0");
}

TEST(OSTreeRepoTest, ModuleSourcesUseTheWholeMatchedPriorityGroupWithoutLowerPriorityFallback)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    const api::types::v1::Repo first{ .name = "first", .priority = 10 };
    const api::types::v1::Repo second{ .name = "second", .priority = 10 };
    const api::types::v1::Repo lower{ .name = "lower", .priority = 0 };
    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(
        Return(std::vector<std::vector<api::types::v1::Repo>>{ { first, second }, { lower } }));
    api::types::v1::PackageInfoV2 binary{ .arch = { "x86_64" },
                                          .channel = "main",
                                          .id = "app",
                                          .packageInfoV2Module = "binary",
                                          .version = "1.0.0" };
    auto develop = binary;
    develop.packageInfoV2Module = "develop";
    EXPECT_CALL(mockRepo,
                searchRemote(_, testing::Field(&api::types::v1::Repo::name, "first"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ binary }));
    EXPECT_CALL(mockRepo,
                searchRemote(_, testing::Field(&api::types::v1::Repo::name, "second"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ develop }));
    EXPECT_CALL(mockRepo, searchRemote(_, testing::Field(&api::types::v1::Repo::name, "lower"), _))
      .Times(0);
    const auto ref = package::Reference::parse("main:app/1.0.0/x86_64").value();
    auto candidates =
      mockRepo.matchRemoteByPriority(package::FuzzyReference::parse(ref.toString()).value());
    ASSERT_TRUE(candidates);
    const auto sources = candidates->getReferenceSources(ref, { "binary", "develop", "doc" });
    ASSERT_EQ(sources.size(), 2);
    EXPECT_EQ(sources.at("binary").name, "first");
    EXPECT_EQ(sources.at("develop").name, "second");
}

TEST(OSTreeRepoTest, MissingPrimaryInTheMatchedGroupDoesNotSearchALowerGroup)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    const api::types::v1::Repo high{ .name = "high", .priority = 10 };
    const api::types::v1::Repo low{ .name = "low", .priority = 0 };
    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{ { high }, { low } }));
    const api::types::v1::PackageInfoV2 extra{ .arch = { "x86_64" },
                                               .channel = "main",
                                               .id = "app",
                                               .kind = "app",
                                               .packageInfoV2Module = "develop",
                                               .version = "3.0.0" };
    EXPECT_CALL(mockRepo,
                searchRemote(_, testing::Field(&api::types::v1::Repo::name, "high"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ extra }));
    EXPECT_CALL(mockRepo, searchRemote(_, testing::Field(&api::types::v1::Repo::name, "low"), _))
      .Times(0);
    auto result =
      mockRepo.resolveRemoteRequirement(package::FuzzyReference::parse("main:app").value());
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), testing::HasSubstr("no primary module"));
}

TEST(OSTreeRepoTest, ExactReferenceLookupFiltersVersionsBeforeSelectingAGroup)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    const api::types::v1::Repo high{ .name = "high", .priority = 10 };
    const api::types::v1::Repo low{ .name = "low", .priority = 0 };
    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{ { high }, { low } }));
    api::types::v1::PackageInfoV2 extra{ .arch = { "x86_64" },
                                         .channel = "main",
                                         .id = "app",
                                         .packageInfoV2Module = "develop",
                                         .version = "1.0.0" };
    auto newer = extra;
    newer.version = "1.0.0.1";
    EXPECT_CALL(mockRepo,
                searchRemote(_, testing::Field(&api::types::v1::Repo::name, "high"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ newer }));
    EXPECT_CALL(mockRepo, searchRemote(_, testing::Field(&api::types::v1::Repo::name, "low"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ extra }));
    const auto ref = package::Reference::parse("main:app/1.0.0/x86_64").value();
    auto result = mockRepo.matchRemoteReferenceByPriority(ref);
    ASSERT_TRUE(result) << result.error().message();
    auto source = result->getReferenceRepo(ref, "develop");
    ASSERT_TRUE(source);
    EXPECT_EQ(source->name, "low");
}

TEST(OSTreeRepoTest, ExactReferenceLookupKeepsAnExtraOnlyGroupWithoutLowerPriorityCompletion)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    const api::types::v1::Repo high{ .name = "high", .priority = 10 };
    const api::types::v1::Repo low{ .name = "low", .priority = 0 };
    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{ { high }, { low } }));
    const api::types::v1::PackageInfoV2 extra{ .arch = { "x86_64" },
                                               .channel = "main",
                                               .id = "app",
                                               .packageInfoV2Module = "develop",
                                               .version = "1.0.0" };
    EXPECT_CALL(mockRepo,
                searchRemote(_, testing::Field(&api::types::v1::Repo::name, "high"), true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{ extra }));
    EXPECT_CALL(mockRepo, searchRemote(_, testing::Field(&api::types::v1::Repo::name, "low"), _))
      .Times(0);
    const auto ref = package::Reference::parse("main:app/1.0.0/x86_64").value();
    auto result = mockRepo.matchRemoteReferenceByPriority(ref);
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->getReferenceRepo(ref, "develop"));
    EXPECT_FALSE(result->getReferenceRepo(ref, "binary"));
    EXPECT_FALSE(result->getReferenceRepo(ref, "doc"));
}

TEST(OSTreeRepoTest, matchRemoteByPriority_FallbackToLowerPriority)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo1", .priority = 2, .url = "http://localhost:8081" },
        },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo2", .priority = 1, .url = "http://localhost:8081" },
          api::types::v1::Repo{ .name = "repo3", .priority = 1, .url = "http://localhost:8082" } },
      }));

    EXPECT_CALL(mockRepo, searchRemote(_, _, true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        api::types::v1::PackageInfoV2{ .id = "com.example.app", .version = "1.0.0" },
      }))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}));

    auto result = repo.matchRemoteByPriority(*fuzzyRef);

    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE(result->empty());
    const auto &repoPackages = result->getRepoPackages();
    EXPECT_EQ(repoPackages.size(), 1);
    EXPECT_EQ(repoPackages.front().first.name, "repo2");
    EXPECT_EQ(repoPackages.front().second[0].id, "com.example.app");
    EXPECT_EQ(repoPackages.front().second[0].version, "1.0.0");
}

TEST(OSTreeRepoTest, matchRemoteByPriority_AllReposEmpty)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo1", .priority = 2, .url = "http://localhost:8081" },
        },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo2", .priority = 1, .url = "http://localhost:8081" },
          api::types::v1::Repo{ .name = "repo3", .priority = 1, .url = "http://localhost:8082" } },
      }));

    EXPECT_CALL(mockRepo, searchRemote(_, _, true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}));

    auto result = repo.matchRemoteByPriority(*fuzzyRef);

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(result->empty());
}

TEST(OSTreeRepoTest, matchRemoteByPriority_AllReposError)
{
    LINGLONG_TRACE("matchRemoteByPriority_AllReposError");
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo1", .priority = 2, .url = "http://localhost:8081" },
        },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo2", .priority = 1, .url = "http://localhost:8081" },
          api::types::v1::Repo{ .name = "repo3", .priority = 1, .url = "http://localhost:8082" } },
      }));

    EXPECT_CALL(mockRepo, searchRemote(_, _, true))
      .WillOnce(Return(LINGLONG_ERR("error")))
      .WillOnce(Return(LINGLONG_ERR("error")))
      .WillOnce(Return(LINGLONG_ERR("error")));

    auto result = repo.matchRemoteByPriority(*fuzzyRef);

    EXPECT_FALSE(result.has_value());
}

TEST(OSTreeRepoTest, matchRemoteByPriority_NoReposConfigured)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{}));

    auto result = repo.matchRemoteByPriority(*fuzzyRef);

    EXPECT_FALSE(result.has_value());
}

TEST(OSTreeRepoTest, matchRemoteByPriority_UseHighestPriority)
{
    TempDir tempDir;
    OSTreeRepoMock mockRepo(tempDir.path());
    repo::OSTreeRepo &repo = mockRepo;

    auto fuzzyRef = package::FuzzyReference::parse("com.example.app");

    EXPECT_CALL(mockRepo, getPriorityGroupedRepos())
      .WillOnce(Return(std::vector<std::vector<api::types::v1::Repo>>{
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo1", .priority = 3, .url = "http://localhost:8081" },
        },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo2", .priority = 2, .url = "http://localhost:8081" },
          api::types::v1::Repo{ .name = "repo3", .priority = 2, .url = "http://localhost:8082" } },
        std::vector<api::types::v1::Repo>{
          api::types::v1::Repo{ .name = "repo4", .priority = 1, .url = "http://localhost:8081" },
        },
      }));

    EXPECT_CALL(mockRepo, searchRemote(_, _, true))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{}))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        api::types::v1::PackageInfoV2{ .id = "com.example.app", .version = "2.0.0" },
      }))
      .WillOnce(Return(std::vector<api::types::v1::PackageInfoV2>{
        api::types::v1::PackageInfoV2{ .id = "com.example.app", .version = "3.0.0" },
      }));

    auto result = repo.matchRemoteByPriority(*fuzzyRef, std::nullopt);

    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE(result->empty());

    const auto &repoPackages = result->getRepoPackages();
    EXPECT_EQ(repoPackages.size(), 2);
    EXPECT_EQ(repoPackages.front().first.name, "repo2");
    EXPECT_EQ(repoPackages.front().second[0].id, "com.example.app");
    EXPECT_EQ(repoPackages.front().second[0].version, "2.0.0");
    EXPECT_EQ(repoPackages.back().first.name, "repo3");
    EXPECT_EQ(repoPackages.back().second[0].id, "com.example.app");
    EXPECT_EQ(repoPackages.back().second[0].version, "3.0.0");
}

} // namespace

namespace {

TEST_F(RepoTest, exportAppBinariesCreatesDefaultAppidScript)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = "bin-commit",
        .info =
          api::types::v1::PackageInfoV2{
            .command = std::vector<std::string>{ "myapp" },
            .id = "com.example.app",
            .kind = "app",
            .packageInfoV2Module = "binary",
          },
    };

    auto entriesDir = tempDir.path() / "entries";
    auto result = ostreeRepo->exportAppBinaries(entriesDir, item);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    auto binDir = entriesDir / "bin";
    // A single script named after the appid is exported; nothing else.
    EXPECT_TRUE(fs::exists(binDir / "com.example.app"));
    EXPECT_FALSE(fs::exists(binDir / "mytool"));
    // The entries/share dir referenced by the environment injection is ensured.
    EXPECT_TRUE(fs::is_directory(entriesDir / "share"));

    // Verify script content uses the full command array
    std::ifstream defaultScript(binDir / "com.example.app");
    std::string content((std::istreambuf_iterator<char>(defaultScript)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("exec ll-cli run 'com.example.app' -- 'myapp' \"$@\""),
              std::string::npos);
}

TEST_F(RepoTest, exportAppBinariesExportsFullCommandArray)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = "bin-commit",
        .info =
          api::types::v1::PackageInfoV2{
            .command = std::vector<std::string>{ "myapp", "--no-gui", "--verbose" },
            .id = "com.example.app",
            .kind = "app",
            .packageInfoV2Module = "binary",
          },
    };

    auto entriesDir = tempDir.path() / "entries";
    auto result = ostreeRepo->exportAppBinaries(entriesDir, item);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    auto binDir = entriesDir / "bin";
    EXPECT_TRUE(fs::exists(binDir / "com.example.app"));

    // Verify the entire command array is included in the script
    std::ifstream defaultScript(binDir / "com.example.app");
    std::string content((std::istreambuf_iterator<char>(defaultScript)),
                        std::istreambuf_iterator<char>());
    EXPECT_NE(
      content.find("exec ll-cli run 'com.example.app' -- 'myapp' '--no-gui' '--verbose' \"$@\""),
      std::string::npos);
}

TEST_F(RepoTest, exportAppBinariesSkipsWhenCommandEmpty)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = "no-cmd-commit",
        .info =
          api::types::v1::PackageInfoV2{
            .id = "com.example.nocmd",
            .kind = "app",
            .packageInfoV2Module = "binary",
          },
    };

    auto entriesDir = tempDir.path() / "entries";
    // A previous version of the layer exported a wrapper for this app; upgrading to
    // a command-less layer must clean the stale wrapper up.
    auto binDir = entriesDir / "bin";
    auto appBinDir = binDir / "apps" / "com.example.nocmd" / "bin";
    fs::create_directories(appBinDir);
    std::ofstream(appBinDir / "com.example.nocmd")
      << "#!/usr/bin/env sh\nexec ll-cli run com.example.nocmd -- 'myapp' \"$@\"\n";
    fs::create_symlink("apps/com.example.nocmd/bin/com.example.nocmd",
                       binDir / "com.example.nocmd");

    auto result = ostreeRepo->exportAppBinaries(entriesDir, item);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    // No scripts should be created when command is empty, and the stale wrapper from a
    // previous version must be removed along with its script directory.
    EXPECT_FALSE(fs::exists(binDir / "com.example.nocmd"));
    EXPECT_FALSE(fs::is_symlink(binDir / "com.example.nocmd"));
    EXPECT_FALSE(fs::exists(appBinDir));
}

TEST_F(RepoTest, exportAppBinariesSkipsNonBinaryModule)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    api::types::v1::RepositoryCacheLayersItem item{
        .commit = "develop-commit",
        .info =
          api::types::v1::PackageInfoV2{
            .command = std::vector<std::string>{ "myapp" },
            .id = "com.example.develop",
            .kind = "app",
            .packageInfoV2Module = "develop",
          },
    };

    auto entriesDir = tempDir.path() / "entries";
    auto result = ostreeRepo->exportAppBinaries(entriesDir, item);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    // The wrapper is owned by the binary module; non-binary modules must not create it.
    EXPECT_FALSE(fs::exists(entriesDir / "bin" / "com.example.develop"));
}

TEST_F(RepoTest, exportAppBinariesIdempotentUpsert)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    auto entriesDir = tempDir.path() / "entries";
    auto binDir = entriesDir / "bin";
    const std::string scriptPath = (binDir / "com.example.upsert").string();

    auto makeItem = [](const std::vector<std::string> &command) {
        return api::types::v1::RepositoryCacheLayersItem{
            .commit = "upsert-commit",
            .info =
              api::types::v1::PackageInfoV2{
                .command = command,
                .id = "com.example.upsert",
                .kind = "app",
                .packageInfoV2Module = "binary",
              },
        };
    };

    // First export creates the wrapper
    auto result = ostreeRepo->exportAppBinaries(entriesDir, makeItem({ "myapp" }));
    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(fs::exists(scriptPath));

    // Same command again: idempotent no-op, content unchanged
    result = ostreeRepo->exportAppBinaries(entriesDir, makeItem({ "myapp" }));
    ASSERT_TRUE(result.has_value()) << result.error().message();
    {
        std::ifstream script(scriptPath);
        std::string content((std::istreambuf_iterator<char>(script)),
                            std::istreambuf_iterator<char>());
        EXPECT_NE(content.find("exec ll-cli run 'com.example.upsert' -- 'myapp' \"$@\""),
                  std::string::npos);
    }

    // Changed command: the wrapper is overwritten to reflect the new command
    result = ostreeRepo->exportAppBinaries(entriesDir, makeItem({ "newcmd", "--flag" }));
    ASSERT_TRUE(result.has_value()) << result.error().message();
    {
        std::ifstream script(scriptPath);
        std::string content((std::istreambuf_iterator<char>(script)),
                            std::istreambuf_iterator<char>());
        EXPECT_NE(content.find("exec ll-cli run 'com.example.upsert' -- 'newcmd' '--flag' \"$@\""),
                  std::string::npos);
        // the old command must be gone
        EXPECT_EQ(content.find("'myapp'"), std::string::npos);
    }
}

TEST_F(RepoTest, unexportAppEntriesRemovesBinaryScriptsWithoutLayerDirectory)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    const std::string commit = "unexport-bin-commit";
    auto layerDir = tempDir.path() / "layers" / commit;
    fs::create_directories(layerDir);

    // Write info.json (all required fields for PackageInfoV2) and a cache with a single
    // layer for the app. Unexporting it is the last layer removal.
    nlohmann::json infoJson = {
        { "arch", nlohmann::json::array({ "x86_64" }) },
        { "base", "org.deepin.base/23.0.0" },
        { "channel", "main" },
        { "command", nlohmann::json::array({ "myapp" }) },
        { "id", "com.example.unexport" },
        { "kind", "app" },
        { "module", "binary" },
        { "name", "Test Unexport" },
        { "schema_version", "2" },
        { "size", 0 },
        { "version", "1.0.0" },
    };
    std::ofstream(layerDir / "info.json") << infoJson.dump();

    nlohmann::json layer{ { "commit", commit }, { "repo", "stable" }, { "info", infoJson } };
    nlohmann::json cache;
    cache["config"] = nlohmann::json::object(
      { { "defaultRepo", "" }, { "repos", nlohmann::json::array() }, { "version", 2 } });
    cache["layers"] = nlohmann::json::array({ layer });
    cache["ll-version"] = "1.0.0";
    cache["version"] = "3";
    for (auto &item : cache["layers"]) {
        item["state"] = "ready";
    }
    std::ofstream(tempDir.path() / "states.json") << cache.dump();
    ASSERT_TRUE(ostreeRepo->loadCache().has_value());

    auto entriesDir = tempDir.path() / "entries";
    auto binDir = entriesDir / "bin";
    auto appBinDir = binDir / "apps" / "com.example.unexport" / "bin";
    fs::create_directories(appBinDir);

    // Create the appid-named wrapper script and its symlink in entries/bin/
    std::ofstream(appBinDir / "com.example.unexport")
      << "#!/usr/bin/env sh\nexec ll-cli run com.example.unexport -- 'myapp' \"$@\"\n";
    fs::create_symlink("apps/com.example.unexport/bin/com.example.unexport",
                       binDir / "com.example.unexport");

    EXPECT_TRUE(fs::exists(binDir / "com.example.unexport"));
    EXPECT_TRUE(fs::is_symlink(binDir / "com.example.unexport"));
    EXPECT_TRUE(fs::exists(appBinDir / "com.example.unexport"));

    ASSERT_GT(fs::remove_all(layerDir), 0);

    auto result = ostreeRepo->unexportAppEntries(entriesDir, { layer.get<LayerItem>() });
    ASSERT_TRUE(result.has_value()) << result.error().message();

    // The wrapper symlink and the per-app script directory are removed.
    EXPECT_FALSE(fs::exists(binDir / "com.example.unexport"));
    EXPECT_FALSE(fs::is_symlink(binDir / "com.example.unexport"));
    EXPECT_FALSE(fs::exists(appBinDir));
}

TEST_F(RepoTest, unexportKeepsWrapperWhenAnotherLayerOfSameAppRemains)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    // Two layers of the same app id (e.g. an upgrade from v1 to v2).
    const std::string oldCommit = "unexport-old-commit";
    const std::string newCommit = "unexport-new-commit";
    auto oldLayerDir = tempDir.path() / "layers" / oldCommit;
    auto newLayerDir = tempDir.path() / "layers" / newCommit;
    fs::create_directories(oldLayerDir);
    fs::create_directories(newLayerDir);

    nlohmann::json infoJson = {
        { "arch", nlohmann::json::array({ "x86_64" }) },
        { "base", "org.deepin.base/23.0.0" },
        { "channel", "main" },
        { "command", nlohmann::json::array({ "newapp" }) },
        { "id", "com.example.upgrade" },
        { "kind", "app" },
        { "module", "binary" },
        { "name", "Test Upgrade" },
        { "schema_version", "2" },
        { "size", 0 },
        { "version", "2.0.0" },
    };
    auto oldInfo = infoJson;
    oldInfo["version"] = "1.0.0";
    std::ofstream(oldLayerDir / "info.json") << oldInfo.dump();
    nlohmann::json oldLayer{ { "commit", oldCommit }, { "repo", "stable" }, { "info", oldInfo } };
    nlohmann::json newLayer{ { "commit", newCommit }, { "repo", "stable" }, { "info", infoJson } };
    nlohmann::json cache;
    cache["config"] = nlohmann::json::object(
      { { "defaultRepo", "" }, { "repos", nlohmann::json::array() }, { "version", 2 } });
    cache["layers"] = nlohmann::json::array({ oldLayer, newLayer });
    cache["ll-version"] = "1.0.0";
    cache["version"] = "3";
    for (auto &item : cache["layers"]) {
        item["state"] = "ready";
    }
    std::ofstream(tempDir.path() / "states.json") << cache.dump();
    ASSERT_TRUE(ostreeRepo->loadCache().has_value());

    auto entriesDir = tempDir.path() / "entries";
    auto binDir = entriesDir / "bin";
    auto appBinDir = binDir / "apps" / "com.example.upgrade" / "bin";
    fs::create_directories(appBinDir);
    std::ofstream(appBinDir / "com.example.upgrade")
      << "#!/usr/bin/env sh\nexec ll-cli run com.example.upgrade -- 'newapp' \"$@\"\n";
    fs::create_symlink("apps/com.example.upgrade/bin/com.example.upgrade",
                       binDir / "com.example.upgrade");

    // Unexport only the old layer, as an upgrade does after apply(new).
    auto result = ostreeRepo->unexportAppEntries(entriesDir, { oldLayer.get<LayerItem>() });
    ASSERT_TRUE(result.has_value()) << result.error().message();

    // The wrapper must be kept because the new version still exists.
    EXPECT_TRUE(fs::exists(binDir / "com.example.upgrade"));
    EXPECT_TRUE(fs::is_symlink(binDir / "com.example.upgrade"));
    EXPECT_TRUE(fs::exists(appBinDir / "com.example.upgrade"));
}

TEST_F(RepoTest, unexportRemovesWrapperWhenAllLayersOfAppRemoved)
{
    TempDir tempDir;
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path());

    // Two modules (binary + develop) of one app, both removed in the same unexport batch.
    const std::string binCommit = "unexport-bin-module";
    const std::string devCommit = "unexport-develop-module";
    auto binLayerDir = tempDir.path() / "layers" / binCommit;
    auto devLayerDir = tempDir.path() / "layers" / devCommit;
    fs::create_directories(binLayerDir);
    fs::create_directories(devLayerDir);

    auto makeInfo = [](const std::string &module) {
        return nlohmann::json{
            { "arch", nlohmann::json::array({ "x86_64" }) },
            { "base", "org.deepin.base/23.0.0" },
            { "channel", "main" },
            { "command", nlohmann::json::array({ "myapp" }) },
            { "id", "com.example.modules" },
            { "kind", "app" },
            { "module", module },
            { "name", "Test Modules" },
            { "schema_version", "2" },
            { "size", 0 },
            { "version", "1.0.0" },
        };
    };
    std::ofstream(binLayerDir / "info.json") << makeInfo("binary").dump();
    std::ofstream(devLayerDir / "info.json") << makeInfo("develop").dump();

    nlohmann::json binLayer{ { "commit", binCommit },
                             { "repo", "stable" },
                             { "info", makeInfo("binary") } };
    nlohmann::json devLayer{ { "commit", devCommit },
                             { "repo", "stable" },
                             { "info", makeInfo("develop") } };
    nlohmann::json cache;
    cache["config"] = nlohmann::json::object(
      { { "defaultRepo", "" }, { "repos", nlohmann::json::array() }, { "version", 2 } });
    cache["layers"] = nlohmann::json::array({ binLayer, devLayer });
    cache["ll-version"] = "1.0.0";
    cache["version"] = "3";
    for (auto &item : cache["layers"]) {
        item["state"] = "ready";
    }
    std::ofstream(tempDir.path() / "states.json") << cache.dump();
    ASSERT_TRUE(ostreeRepo->loadCache().has_value());

    auto entriesDir = tempDir.path() / "entries";
    auto binDir = entriesDir / "bin";
    auto appBinDir = binDir / "apps" / "com.example.modules" / "bin";
    fs::create_directories(appBinDir);
    std::ofstream(appBinDir / "com.example.modules")
      << "#!/usr/bin/env sh\nexec ll-cli run com.example.modules -- 'myapp' \"$@\"\n";
    fs::create_symlink("apps/com.example.modules/bin/com.example.modules",
                       binDir / "com.example.modules");

    // Both layers are removed together: this is the last layer of the app.
    auto result =
      ostreeRepo->unexportAppEntries(entriesDir,
                                     { binLayer.get<LayerItem>(), devLayer.get<LayerItem>() });
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_FALSE(fs::exists(binDir / "com.example.modules"));
    EXPECT_FALSE(fs::is_symlink(binDir / "com.example.modules"));
    EXPECT_FALSE(fs::exists(appBinDir));
}

} // namespace

TEST_F(RepoTest, unexportDoesNotTraverseDirectorySymlinks)
{
    TempDir tempDir;
    auto config = api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 };
    auto ostreeRepo = std::make_unique<MockOstreeRepo>(tempDir.path(), config);
    const auto entries = tempDir.path() / "entries";
    const auto external = tempDir.path() / "external";
    const auto layer = tempDir.path() / "layers" / "removed";
    fs::create_directories(layer);
    fs::create_directories(external / "keep" / "empty");
    fs::create_directories(entries / "share" / "unused" / "empty");
    fs::create_directories(entries / "bin");
    fs::create_directory_symlink(external, entries / "share" / "other-app");
    fs::create_directory_symlink(entries, entries / "share" / "cycle");

    const auto result = ostreeRepo->unexportAppEntries(entries, { layer });

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(fs::is_directory(external / "keep" / "empty"));
    EXPECT_TRUE(fs::is_symlink(entries / "share" / "other-app"));
    EXPECT_TRUE(fs::is_symlink(entries / "share" / "cycle"));
    EXPECT_FALSE(fs::exists(entries / "share" / "unused"));
    EXPECT_TRUE(fs::is_directory(entries / "share"));
    EXPECT_TRUE(fs::is_directory(entries / "bin"));
}

} // namespace

TEST_F(RepoTest, exportDirRewritesDesktopDbusSystemdAndContextMenuEntries)
{
    TempDir tempDir("repo_export_rewrite_");
    const auto root = tempDir.path();
    const auto source = root / "src";
    const auto anchors = root / "anchors";
    fs::create_directories(anchors);

    const auto addHardLinkedSource = [&](const fs::path &relative, const std::string &content) {
        const auto path = source / relative;
        fs::create_directories(path.parent_path());
        const auto origin = fs::path{ path.string() + ".linyaps.original" };
        std::ofstream(path) << content;
        std::ofstream(origin) << content;
        fs::create_hard_link(origin, anchors / path.filename());
    };

    addHardLinkedSource("share/applications/app.desktop",
                        "[Desktop Entry]\n"
                        "Name=Example App\n"
                        "Exec=/bin/echo %F\n"
                        "Type=Application\n");
    addHardLinkedSource("share/dbus-1/services/org.test.service",
                        "[D-BUS Service]\n"
                        "Name=org.test\n"
                        "Exec=/bin/test\n");
    addHardLinkedSource("share/systemd/user/test.service",
                        "[Unit]\n"
                        "Description=Test Service\n\n"
                        "[Service]\n"
                        "ExecStart=/bin/test\n"
                        "ExecReload=/bin/test reload\n");
    addHardLinkedSource("share/applications/context-menus/org.test.conf",
                        "[Desktop Entry]\n"
                        "Exec=/bin/context %U\n");
    const auto alreadyRewritten = source / "share/systemd/user/prefixed.service";
    fs::create_directories(alreadyRewritten.parent_path());
    const auto alreadyRewrittenOrigin = fs::path{ alreadyRewritten.string() + ".linyaps.original" };
    std::ofstream(alreadyRewritten)
      << "[Service]\nExecStart=/usr/bin/ll-cli run org.test.app -- /bin/test\n";
    std::ofstream(alreadyRewrittenOrigin)
      << "[Service]\nExecStart=/usr/bin/ll-cli run org.test.app -- /bin/test\n";
    fs::create_hard_link(alreadyRewrittenOrigin, anchors / alreadyRewritten.filename());

    MockOstreeRepo repo(root / "repo");
    const auto entries = root / "repo" / "entries";
    fs::create_directories(entries);
    repo.wrapGetOverlayShareDirFunc = [entries]() {
        return entries / "share";
    };

    auto result = repo.exportDir("org.test.app", source, entries, "", 10);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    std::ifstream desktop(source / "share/applications/app.desktop");
    const std::string desktopContent((std::istreambuf_iterator<char>(desktop)),
                                     std::istreambuf_iterator<char>());
    EXPECT_THAT(desktopContent, ::testing::HasSubstr("run org.test.app"));
    EXPECT_THAT(desktopContent, ::testing::HasSubstr("--file %F"));
    EXPECT_THAT(desktopContent, ::testing::HasSubstr("X-linglong=org.test.app"));
    EXPECT_THAT(desktopContent, ::testing::HasSubstr("TryExec="));

    std::ifstream dbus(source / "share/dbus-1/services/org.test.service");
    const std::string dbusContent((std::istreambuf_iterator<char>(dbus)),
                                  std::istreambuf_iterator<char>());
    EXPECT_THAT(dbusContent, ::testing::HasSubstr("run org.test.app -- /bin/test"));

    std::ifstream systemd(source / "share/systemd/user/test.service");
    const std::string systemdContent((std::istreambuf_iterator<char>(systemd)),
                                     std::istreambuf_iterator<char>());
    EXPECT_THAT(systemdContent, ::testing::HasSubstr("ExecStart="));
    EXPECT_THAT(systemdContent, ::testing::HasSubstr("run org.test.app -- /bin/test"));
    EXPECT_THAT(systemdContent, ::testing::HasSubstr("ExecReload="));
    EXPECT_THAT(systemdContent, ::testing::HasSubstr("run org.test.app -- /bin/test reload"));

    std::ifstream contextMenu(source / "share/applications/context-menus/org.test.conf");
    const std::string contextMenuContent((std::istreambuf_iterator<char>(contextMenu)),
                                         std::istreambuf_iterator<char>());
    EXPECT_THAT(contextMenuContent, ::testing::HasSubstr("run org.test.app"));
    EXPECT_THAT(contextMenuContent, ::testing::HasSubstr("--url %U"));

    std::ifstream prefixed(source / "share/systemd/user/prefixed.service");
    const std::string prefixedContent((std::istreambuf_iterator<char>(prefixed)),
                                      std::istreambuf_iterator<char>());
    EXPECT_THAT(prefixedContent, ::testing::HasSubstr("run org.test.app -- /bin/test"));
}

} // namespace linglong::repo::test

namespace linglong::repo::test {

namespace {

using ::testing::_;
using ::testing::Invoke;

using SignInPtr = std::unique_ptr<sign_in_200_response_t, decltype(&sign_in_200_response_free)>;
using NewTaskPtr = std::unique_ptr<new_upload_task_id_200_response_t,
                                   decltype(&new_upload_task_id_200_response_free)>;
using UploadFilePtr =
  std::unique_ptr<api_upload_task_file_resp_t, decltype(&api_upload_task_file_resp_free)>;
using UploadInfoPtr =
  std::unique_ptr<upload_task_info_200_response_t, decltype(&upload_task_info_200_response_free)>;

SignInPtr makeSignInResponse(int code, const std::string &msg = {})
{
    return SignInPtr{ sign_in_200_response_create(code,
                                                  response_sign_in_create(strdup("test")),
                                                  msg.empty() ? nullptr : strdup(msg.c_str()),
                                                  nullptr),
                      &sign_in_200_response_free };
}

NewTaskPtr makeNewTaskResponse(int code,
                               const std::string &id = "task-1",
                               const std::string &msg = {})
{
    return NewTaskPtr{ new_upload_task_id_200_response_create(
                         code,
                         response_new_upload_task_resp_create(strdup(id.c_str())),
                         msg.empty() ? nullptr : strdup(msg.c_str()),
                         nullptr),
                       &new_upload_task_id_200_response_free };
}

UploadFilePtr makeUploadFileResponse(int code, const std::string &msg = {})
{
    return UploadFilePtr{ api_upload_task_file_resp_create(
                            code,
                            response_upload_task_resp_create(strdup("watch-1")),
                            msg.empty() ? nullptr : strdup(msg.c_str()),
                            nullptr),
                          &api_upload_task_file_resp_free };
}

UploadInfoPtr makeUploadInfoResponse(int code,
                                     const std::string &status = "complete",
                                     const std::string &msg = {})
{
    return UploadInfoPtr{ upload_task_info_200_response_create(
                            code,
                            response_upload_task_status_info_create(strdup(status.c_str())),
                            msg.empty() ? nullptr : strdup(msg.c_str()),
                            nullptr),
                          &upload_task_info_200_response_free };
}

class PushRepoMock : public repo::OSTreeRepo
{
public:
    explicit PushRepoMock(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    using OSTreeRepo::createNew;

    MOCK_METHOD(utils::error::Result<package::LayerDir>,
                getLayerDir,
                (const package::Reference &ref, const std::string &module),
                (override, const, noexcept));
    MOCK_METHOD(std::unique_ptr<ClientAPIWrapper>,
                createClientV2,
                (const std::string &url),
                (override, const));
};

class LatestRepoMock : public repo::OSTreeRepo
{
public:
    explicit LatestRepoMock(const std::filesystem::path &path)
        : repo::OSTreeRepo(path)
    {
    }

    MOCK_METHOD(utils::error::Result<repo::RemotePackages>,
                matchRemoteByPriority,
                (const package::FuzzyReference &fuzzyRef,
                 const std::optional<api::types::v1::Repo> &repo),
                (override, const, noexcept));
};

std::filesystem::path makeLayerDirectory(const TempDir &tempDir,
                                         const std::string &name = "layer",
                                         const std::string &id = "org.example.app",
                                         const std::string &version = "1.0.0.0")
{
    const auto layer = tempDir.path() / name;
    std::filesystem::create_directories(layer / "files");
    std::ofstream(layer / "files" / "demo") << "demo";
    api::types::v1::PackageInfoV2 info{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = id,
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = version,
    };
    std::ofstream(layer / "info.json") << nlohmann::json(info).dump();
    return layer;
}

std::vector<std::string> listRefCommits(const std::filesystem::path &ostreeRepoDir)
{
    std::vector<std::string> commits;
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) repoPath = g_file_new_for_path(ostreeRepoDir.c_str());
    g_autoptr(OstreeRepo) ostreeRepo = ostree_repo_new(repoPath);
    EXPECT_NE(ostree_repo_open(ostreeRepo, nullptr, &gErr), FALSE)
      << (gErr == nullptr ? std::string{} : std::string{ gErr->message });

    g_autoptr(GHashTable) refs = nullptr;
    EXPECT_NE(ostree_repo_list_refs(ostreeRepo, nullptr, &refs, nullptr, &gErr), FALSE)
      << (gErr == nullptr ? std::string{} : std::string{ gErr->message });
    if (refs == nullptr) {
        return commits;
    }

    GHashTableIter iter;
    gpointer key = nullptr;
    gpointer value = nullptr;
    g_hash_table_iter_init(&iter, refs);
    while (g_hash_table_iter_next(&iter, &key, &value) != FALSE) {
        commits.emplace_back(static_cast<const char *>(value));
    }
    return commits;
}

apiClient_t *makeClient()
{
    return apiClient_create_with_base_path("http://localhost", nullptr, nullptr);
}

utils::error::Result<package::LayerDir> makeLayerResult(const std::filesystem::path &path)
{
    return package::LayerDir{ path };
}

} // namespace

TEST(OSTreeRepoTest, PushToRemoteUploadsLayerAndWaitsForCompletion)
{
    TempDir tempDir;
    PushRepoMock mockRepo(tempDir.path());
    const auto layer = makeLayerDirectory(tempDir);
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    auto clientAPI = new MockClientAPIWrapper(makeClient());
    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).WillOnce(Invoke([layer]() {
        return makeLayerResult(layer);
    }));
    EXPECT_CALL(*clientAPI, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
    EXPECT_CALL(*clientAPI, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
    EXPECT_CALL(*clientAPI, uploadTaskFile(_, _, _)).WillOnce(Return(makeUploadFileResponse(200)));
    EXPECT_CALL(*clientAPI, uploadTaskInfo(_, _)).WillOnce(Return(makeUploadInfoResponse(200)));
    EXPECT_CALL(mockRepo, createClientV2("http://localhost"))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");

    ASSERT_TRUE(result) << result.error().message();
}

TEST(OSTreeRepoTest, PushToRemoteReportsMissingLayer)
{
    LINGLONG_TRACE("push missing layer test");
    TempDir tempDir;
    PushRepoMock mockRepo(tempDir.path());
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary"))
      .WillOnce(Return(LINGLONG_ERR("layer not found")));
    EXPECT_CALL(mockRepo, createClientV2(_)).Times(0);

    auto result = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");

    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("layer not found"), std::string::npos);
}

TEST(OSTreeRepoTest, PushToRemoteReportsAuthenticationFailures)
{
    const std::string sentinelUsername = "sentinel-user-should-not-leak";
    const std::string sentinelPassword = "sentinel-password-should-not-leak";
    utils::EnvironmentVariableGuard usernameGuard("LINGLONG_USERNAME", sentinelUsername);
    utils::EnvironmentVariableGuard passwordGuard("LINGLONG_PASSWORD", sentinelPassword);
    TempDir tempDir;
    PushRepoMock mockRepo(tempDir.path());
    const auto layer = makeLayerDirectory(tempDir);
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).Times(2).WillRepeatedly(Invoke([layer]() {
        return makeLayerResult(layer);
    }));
    EXPECT_CALL(mockRepo, createClientV2("http://localhost"))
      .Times(2)
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_))
            .WillOnce(Return(SignInPtr{ nullptr, &sign_in_200_response_free }));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(401, "denied")));
          return std::unique_ptr<ClientAPIWrapper>(client);
      });

    auto nullResponse = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(nullResponse);
    const auto &nullMessage = nullResponse.error().message();
    EXPECT_NE(nullMessage.find("sign error(repository stable): cannot send request to remote "
                               "server"),
              std::string::npos)
      << nullMessage;
    EXPECT_EQ(nullResponse.error().code(), -1);
    EXPECT_EQ(nullMessage.find(sentinelUsername), std::string::npos) << nullMessage;
    EXPECT_EQ(nullMessage.find(sentinelPassword), std::string::npos) << nullMessage;

    auto denied = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(denied);
    const auto &deniedMessage = denied.error().message();
    EXPECT_NE(deniedMessage.find("sign error(repository stable): denied"), std::string::npos)
      << deniedMessage;
    EXPECT_EQ(denied.error().code(), -1);
    EXPECT_EQ(deniedMessage.find(sentinelUsername), std::string::npos) << deniedMessage;
    EXPECT_EQ(deniedMessage.find(sentinelPassword), std::string::npos) << deniedMessage;
}

TEST(OSTreeRepoTest, PushReportsDefaultRepositoryNameInAuthError)
{
    const std::string sentinelUsername = "sentinel-user-should-not-leak";
    const std::string sentinelPassword = "sentinel-password-should-not-leak";
    utils::EnvironmentVariableGuard usernameGuard("LINGLONG_USERNAME", sentinelUsername);
    utils::EnvironmentVariableGuard passwordGuard("LINGLONG_PASSWORD", sentinelPassword);
    TempDir tempDir;
    api::types::v1::RepoConfigV2 config{
        .defaultRepo = "mockalias",
        .repos = { api::types::v1::Repo{ .alias = "mockalias",
                                         .name = "mockdefault",
                                         .priority = 0,
                                         .url = "http://localhost" } },
        .version = 2,
    };
    PushRepoMock mockRepo(tempDir.path());
    ASSERT_TRUE(mockRepo.createNew(config));
    const auto layer = makeLayerDirectory(tempDir);
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).WillOnce(Invoke([layer]() {
        return makeLayerResult(layer);
    }));
    auto *clientAPI = new MockClientAPIWrapper(makeClient());
    EXPECT_CALL(*clientAPI, signIn(_)).WillOnce(Return(makeSignInResponse(401, "denied")));
    EXPECT_CALL(mockRepo, createClientV2("http://localhost"))
      .WillOnce(Return(std::unique_ptr<ClientAPIWrapper>(clientAPI)));

    auto result = mockRepo.push(*reference, "binary");

    ASSERT_FALSE(result);
    const auto &message = result.error().message();
    EXPECT_NE(message.find("sign error(repository mockdefault): denied"), std::string::npos)
      << message;
    EXPECT_EQ(message.find("mockalias"), std::string::npos) << message;
    EXPECT_EQ(message.find(sentinelUsername), std::string::npos) << message;
    EXPECT_EQ(message.find(sentinelPassword), std::string::npos) << message;
    EXPECT_EQ(result.error().code(), -1);
}

TEST(OSTreeRepoTest, PushToRemoteReportsTaskCreationAndUploadFailures)
{
    TempDir tempDir;
    PushRepoMock mockRepo(tempDir.path());
    const auto layer = makeLayerDirectory(tempDir);
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).Times(4).WillRepeatedly(Invoke([layer]() {
        return makeLayerResult(layer);
    }));
    EXPECT_CALL(mockRepo, createClientV2("http://localhost"))
      .Times(4)
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _))
            .WillOnce(Return(NewTaskPtr{ nullptr, &new_upload_task_id_200_response_free }));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _))
            .WillOnce(Return(makeNewTaskResponse(500, "task-1", "server busy")));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
          EXPECT_CALL(*client, uploadTaskFile(_, _, _))
            .WillOnce(Return(UploadFilePtr{ nullptr, &api_upload_task_file_resp_free }));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
          EXPECT_CALL(*client, uploadTaskFile(_, _, _))
            .WillOnce(Return(makeUploadFileResponse(500, "disk full")));
          return std::unique_ptr<ClientAPIWrapper>(client);
      });

    auto missingTask = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(missingTask);
    EXPECT_NE(missingTask.error().message().find("create task error"), std::string::npos);

    auto taskError = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(taskError);
    EXPECT_NE(taskError.error().message().find("create task error: server busy"),
              std::string::npos);

    auto missingUpload = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(missingUpload);
    EXPECT_NE(missingUpload.error().message().find("upload file error(task-1)"), std::string::npos);

    auto uploadError = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(uploadError);
    EXPECT_NE(uploadError.error().message().find("upload file error(task-1): disk full"),
              std::string::npos);
}

TEST(OSTreeRepoTest, PushToRemoteReportsUploadStatusFailures)
{
    TempDir tempDir;
    PushRepoMock mockRepo(tempDir.path());
    const auto layer = makeLayerDirectory(tempDir);
    auto reference = package::Reference::parse("main:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(reference) << reference.error().message();

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).Times(3).WillRepeatedly(Invoke([layer]() {
        return makeLayerResult(layer);
    }));
    EXPECT_CALL(mockRepo, createClientV2("http://localhost"))
      .Times(3)
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
          EXPECT_CALL(*client, uploadTaskFile(_, _, _))
            .WillOnce(Return(makeUploadFileResponse(200)));
          EXPECT_CALL(*client, uploadTaskInfo(_, _))
            .WillOnce(Return(UploadInfoPtr{ nullptr, &upload_task_info_200_response_free }));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
          EXPECT_CALL(*client, uploadTaskFile(_, _, _))
            .WillOnce(Return(makeUploadFileResponse(200)));
          EXPECT_CALL(*client, uploadTaskInfo(_, _))
            .WillOnce(Return(makeUploadInfoResponse(500, "failed", "server error")));
          return std::unique_ptr<ClientAPIWrapper>(client);
      })
      .WillOnce([](const std::string &) {
          auto *client = new MockClientAPIWrapper(makeClient());
          EXPECT_CALL(*client, signIn(_)).WillOnce(Return(makeSignInResponse(200)));
          EXPECT_CALL(*client, newUploadTaskID(_, _)).WillOnce(Return(makeNewTaskResponse(200)));
          EXPECT_CALL(*client, uploadTaskFile(_, _, _))
            .WillOnce(Return(makeUploadFileResponse(200)));
          EXPECT_CALL(*client, uploadTaskInfo(_, _))
            .WillOnce(Return(makeUploadInfoResponse(200, "failed")));
          return std::unique_ptr<ClientAPIWrapper>(client);
      });

    auto missingInfo = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(missingInfo);
    EXPECT_NE(missingInfo.error().message().find("get upload info error(task-1)"),
              std::string::npos);

    auto infoError = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(infoError);
    EXPECT_NE(infoError.error().message().find("get upload info error(task-1): server error"),
              std::string::npos);

    auto failed = mockRepo.pushToRemote("stable", "http://localhost", *reference, "binary");
    ASSERT_FALSE(failed);
    EXPECT_NE(failed.error().message().find("An error occurred on the remote server(task-1)"),
              std::string::npos);
}

TEST(OSTreeRepoTest, CleanKeepsReservedRefsAndRemovesOthers)
{
    TempDir tempDir;
    const auto repoRoot = tempDir.path() / "repo-root";
    std::filesystem::create_directories(repoRoot);
    auto repo = OSTreeRepo::loadOrCreate(repoRoot, createRepoConfig());
    ASSERT_TRUE(repo) << repo.error().message();

    const auto reservedLayer =
      makeLayerDirectory(tempDir, "reserved-layer", "org.example.keep", "1.0.0.0");
    const auto removedLayer =
      makeLayerDirectory(tempDir, "removed-layer", "org.example.drop", "1.0.0.0");
    auto imported = (*repo)->importLayerDir(package::LayerDir{ reservedLayer });
    ASSERT_TRUE(imported) << imported.error().message();
    imported = (*repo)->importLayerDir(package::LayerDir{ removedLayer });
    ASSERT_TRUE(imported) << imported.error().message();

    auto reservedRef = package::Reference::parse("main:org.example.keep/1.0.0.0/x86_64");
    ASSERT_TRUE(reservedRef) << reservedRef.error().message();
    auto removedRef = package::Reference::parse("main:org.example.drop/1.0.0.0/x86_64");
    ASSERT_TRUE(removedRef) << removedRef.error().message();

    auto reserved = (*repo)->getLayerItem(*reservedRef);
    ASSERT_TRUE(reserved) << reserved.error().message();
    auto removed = (*repo)->getLayerItem(*removedRef);
    ASSERT_TRUE(removed) << removed.error().message();

    const auto ostreeRepoDir = repoRoot / "repo";
    auto before = listRefCommits(ostreeRepoDir);
    ASSERT_EQ(before.size(), 2);
    EXPECT_THAT(before, ::testing::UnorderedElementsAre(reserved->commit, removed->commit));

    auto kept = (*repo)->clean({ *reserved });
    ASSERT_TRUE(kept) << kept.error().message();
    auto afterReservedClean = listRefCommits(ostreeRepoDir);
    ASSERT_EQ(afterReservedClean.size(), 1);
    EXPECT_EQ(afterReservedClean.front(), reserved->commit);

    auto empty = (*repo)->clean({});
    ASSERT_TRUE(empty) << empty.error().message();
    EXPECT_TRUE(listRefCommits(ostreeRepoDir).empty());
}

TEST(OSTreeRepoTest, ResolveRemoteRequirementReturnsNewestPackageRepo)
{
    TempDir tempDir;
    LatestRepoMock mockRepo(tempDir.path());
    const auto makePackage = [](const std::string &version) {
        return api::types::v1::PackageInfoV2{
            .arch = std::vector<std::string>{ "x86_64" },
            .channel = "main",
            .id = "org.example.app",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .version = version,
        };
    };
    repo::RemotePackages packages;
    packages.addPackages(api::types::v1::Repo{ .name = "stable", .url = "https://example.com" },
                         { makePackage("1.0.0.0"), makePackage("3.0.0.0") });
    packages.addPackages(api::types::v1::Repo{ .name = "beta", .url = "https://beta.example.com" },
                         { makePackage("2.0.0.0") });
    auto fuzzy = package::FuzzyReference::parse("org.example.app");
    ASSERT_TRUE(fuzzy) << fuzzy.error().message();
    EXPECT_CALL(mockRepo, matchRemoteByPriority(_, _))
      .WillOnce(Return(::testing::ByMove(std::move(packages))));

    auto result = mockRepo.resolveRemoteRequirement(*fuzzy);

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_EQ(result->repo.name, "stable");
    EXPECT_EQ(result->reference.toString(), "main:org.example.app/3.0.0.0/x86_64");
}

TEST(OSTreeRepoTest, ResolveRemoteRequirementResolvesTheRequestedModulesSource)
{
    TempDir tempDir;
    LatestRepoMock mockRepo(tempDir.path());
    const auto fuzzy = package::FuzzyReference::parse("org.example.app").value();
    const auto makePackage = [](const std::string &module) {
        return api::types::v1::PackageInfoV2{
            .arch = { "x86_64" },
            .channel = "main",
            .id = "org.example.app",
            .kind = "runtime",
            .packageInfoV2Module = module,
            .version = "1.0.0.0",
        };
    };
    for (const std::string mainModule : { "binary", "runtime" }) {
        SCOPED_TRACE(mainModule);
        EXPECT_CALL(mockRepo, matchRemoteByPriority(_, _))
          .Times(3)
          .WillRepeatedly([&](const auto &, const auto &) {
              repo::RemotePackages candidates;
              auto newer = makePackage("develop");
              newer.version = "2.0.0.0";
              candidates.addPackages({ .name = "extra", .priority = 10 },
                                     { makePackage("develop"), newer });
              candidates.addPackages({ .name = "main", .priority = 10 },
                                     { makePackage(mainModule) });
              return utils::error::Result<repo::RemotePackages>{ std::move(candidates) };
          });
        auto main = mockRepo.resolveRemoteRequirement(fuzzy);
        ASSERT_TRUE(main) << main.error().message();
        EXPECT_EQ(main->repo.name, "main");
        auto extra = mockRepo.resolveRemoteRequirement(fuzzy, "develop");
        ASSERT_TRUE(extra) << extra.error().message();
        EXPECT_EQ(extra->repo.name, "extra");
        auto missing = mockRepo.resolveRemoteRequirement(fuzzy, "doc");
        ASSERT_FALSE(missing);
        EXPECT_NE(missing.error().message().find("requested module not found"), std::string::npos);
        testing::Mock::VerifyAndClearExpectations(&mockRepo);
    }
}

TEST(OSTreeRepoTest, ResolveRemoteRequirementPropagatesErrors)
{
    LINGLONG_TRACE("latest remote reference error test");
    TempDir tempDir;
    LatestRepoMock mockRepo(tempDir.path());
    auto fuzzy = package::FuzzyReference::parse("org.example.app");
    ASSERT_TRUE(fuzzy) << fuzzy.error().message();
    EXPECT_CALL(mockRepo, matchRemoteByPriority(_, _))
      .WillOnce(Return(LINGLONG_ERR("remote unavailable")));

    auto result = mockRepo.resolveRemoteRequirement(*fuzzy);

    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("remote unavailable"), std::string::npos);
}

TEST(OSTreeRepoTest, ResolveRemoteRequirementRejectsEmptyResultsAndInvalidPackages)
{
    TempDir tempDir;
    LatestRepoMock mockRepo(tempDir.path());
    auto fuzzy = package::FuzzyReference::parse("org.example.app");
    ASSERT_TRUE(fuzzy) << fuzzy.error().message();

    EXPECT_CALL(mockRepo, matchRemoteByPriority(_, _))
      .WillOnce(Return(::testing::ByMove(repo::RemotePackages{})))
      .WillOnce([](const package::FuzzyReference &, const std::optional<api::types::v1::Repo> &) {
          repo::RemotePackages packages;
          packages.addPackages(api::types::v1::Repo{ .name = "stable" },
                               { api::types::v1::PackageInfoV2{ .id = "org.example.app",
                                                                .packageInfoV2Module = "binary",
                                                                .version = "1.0.0.0" } });
          return packages;
      });

    auto empty = mockRepo.resolveRemoteRequirement(*fuzzy);
    ASSERT_FALSE(empty);
    EXPECT_NE(empty.error().message().find("packages is empty"), std::string::npos);

    auto invalid = mockRepo.resolveRemoteRequirement(*fuzzy);
    ASSERT_FALSE(invalid);
    EXPECT_NE(invalid.error().message().find("missing architecture"), std::string::npos);
}

} // namespace linglong::repo::test
