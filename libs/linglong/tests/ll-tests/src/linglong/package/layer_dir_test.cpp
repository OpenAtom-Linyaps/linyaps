// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gtest/gtest.h>

#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/package/layer_dir.h"

#include <common/tempdir.h>

#include <filesystem>
#include <fstream>

using namespace linglong::package;

class LayerDirTest : public ::testing::Test
{
protected:
    void SetUp() override { testDir = std::make_unique<TempDir>("layer_dir_test"); }

    void TearDown() override { }

    static linglong::api::types::v1::PackageInfoV2 packageInfo()
    {
        return {
            .arch = { "x86_64" },
            .base = "base",
            .channel = "main",
            .id = "com.example.TestApp",
            .kind = "app",
            .packageInfoV2Module = "binary",
            .name = "TestApp",
            .schemaVersion = "1",
            .size = 100,
            .version = "1.0.0",
        };
    }

    static void writePackageInfo(const std::filesystem::path &path,
                                 const linglong::api::types::v1::PackageInfoV2 &info)
    {
        std::ofstream infoFile(path / "info.json");
        infoFile << nlohmann::json(info).dump();
    }

    std::unique_ptr<TempDir> testDir;
};

TEST_F(LayerDirTest, PathMethod)
{
    std::filesystem::path testPath = testDir->path() / "another_layer";
    LayerDir layerDir(testPath);

    EXPECT_EQ(layerDir.path(), testPath);
}

TEST_F(LayerDirTest, ValidWithInfoJson)
{
    std::filesystem::path layerPath = testDir->path() / "valid_layer";
    std::filesystem::create_directories(layerPath);

    std::ofstream infoFile(layerPath / "info.json");
    infoFile << R"({
        "id": "com.example.TestApp",
        "version": "1.0.0",
        "arch": ["x86_64"]
    })";
    infoFile.close();

    LayerDir layerDir(layerPath);
    EXPECT_TRUE(layerDir.valid());
}

TEST_F(LayerDirTest, InvalidWithoutInfoJson)
{
    std::filesystem::path layerPath = testDir->path() / "invalid_layer";
    std::filesystem::create_directories(layerPath);

    LayerDir layerDir(layerPath);
    EXPECT_FALSE(layerDir.valid());
}

TEST_F(LayerDirTest, ValidWithNonExistingDirectory)
{
    std::filesystem::path nonExistentPath = testDir->path() / "non_existent";
    LayerDir layerDir(nonExistentPath);

    EXPECT_FALSE(layerDir.valid());
}

TEST_F(LayerDirTest, FilesDirPath)
{
    std::filesystem::path layerPath = testDir->path() / "layer_with_files";
    LayerDir layerDir(layerPath);

    std::filesystem::path expectedFilesPath = layerPath / "files";
    EXPECT_EQ(layerDir.filesDirPath(), expectedFilesPath);
}

TEST_F(LayerDirTest, InfoWithValidJson)
{
    std::filesystem::path layerPath = testDir->path() / "layer_with_info";
    std::filesystem::create_directories(layerPath);

    std::ofstream infoFile(layerPath / "info.json");
    infoFile << R"({
        "arch": ["x86_64"],
        "base": "base",
        "channel": "main",
        "id": "com.example.TestApp",
        "kind": "app",
        "module": "binary",
        "name": "TestApp",
        "schema_version": "1.0",
        "size": 100,
        "version": "1.0.0"
    })";
    infoFile.close();

    LayerDir layerDir(layerPath);
    auto result = layerDir.info();

    EXPECT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->arch.size(), 1);
    EXPECT_EQ(result->arch[0], "x86_64");
    EXPECT_EQ(result->base, "base");
    EXPECT_EQ(result->channel, "main");
    EXPECT_EQ(result->id, "com.example.TestApp");
    EXPECT_EQ(result->kind, "app");
    EXPECT_EQ(result->version, "1.0.0");
}

TEST_F(LayerDirTest, InfoWithMissingInfoJson)
{
    std::filesystem::path layerPath = testDir->path() / "layer_missing_info";
    std::filesystem::create_directories(layerPath);

    LayerDir layerDir(layerPath);
    auto result = layerDir.info();

    EXPECT_FALSE(result.has_value());
}

TEST_F(LayerDirTest, InfoWithInvalidJson)
{
    std::filesystem::path layerPath = testDir->path() / "layer_invalid_info";
    std::filesystem::create_directories(layerPath);

    std::ofstream infoFile(layerPath / "info.json");
    infoFile << R"({
        "id": "com.example.TestApp",
        "version": "1.0.0",
        "arch": ["x86_64",
        // Invalid JSON - missing closing bracket
    })";
    infoFile.close();

    LayerDir layerDir(layerPath);
    auto result = layerDir.info();

    EXPECT_FALSE(result.has_value());
}

TEST_F(LayerDirTest, InfoWithEmptyJson)
{
    std::filesystem::path layerPath = testDir->path() / "layer_empty_info";
    std::filesystem::create_directories(layerPath);

    std::ofstream infoFile(layerPath / "info.json");
    infoFile << "{}";
    infoFile.close();

    LayerDir layerDir(layerPath);
    auto result = layerDir.info();

    EXPECT_FALSE(result.has_value());
}

TEST_F(LayerDirTest, EnsureInfoMatchesAcceptsIdenticalMetadata)
{
    const auto layerPath = testDir->path() / "matching_layer";
    std::filesystem::create_directories(layerPath);

    const auto expected = packageInfo();
    writePackageInfo(layerPath, expected);

    auto result = LayerDir(layerPath).readInfoIfMatches(expected);

    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_EQ(result->id, expected.id);
}

TEST_F(LayerDirTest, EnsureInfoMatchesRejectsDifferentPackageIdentity)
{
    const auto layerPath = testDir->path() / "mismatching_layer";
    std::filesystem::create_directories(layerPath);

    const auto expected = packageInfo();
    auto actual = expected;
    actual.id = "com.example.OtherApp";
    writePackageInfo(layerPath, actual);

    auto result = LayerDir(layerPath).readInfoIfMatches(expected);

    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().message().find("'id'"), std::string::npos);
    EXPECT_EQ(result.error().message().find(actual.id), std::string::npos);
}

TEST_F(LayerDirTest, InfoMatchIdentifiesDifferentLayerCoordinates)
{
    const auto expected = packageInfo();
    const LayerDir layer(testDir->path());
    auto check = [&](const char *field, auto change) {
        SCOPED_TRACE(field);
        auto actual = expected;
        change(actual);
        writePackageInfo(testDir->path(), actual);
        const auto result = layer.readInfoIfMatches(expected);
        ASSERT_FALSE(result.has_value());
        EXPECT_NE(result.error().message().find(field), std::string::npos);
    };
    check("'channel'", [](auto &info) {
        info.channel = "stable";
    });
    check("'version'", [](auto &info) {
        info.version = "2.0.0";
    });
    check("'arch'", [](auto &info) {
        info.arch = { "arm64" };
    });
    check("'kind'", [](auto &info) {
        info.kind = "runtime";
    });
    check("'module'", [](auto &info) {
        info.packageInfoV2Module = "develop";
    });
}

TEST_F(LayerDirTest, InfoMatchRejectsMissingAndUnreadableMetadata)
{
    const auto expected = packageInfo();
    const LayerDir layer(testDir->path());
    EXPECT_FALSE(layer.readInfoIfMatches(expected).has_value());

    std::ofstream(testDir->path() / "info.json") << "{";
    EXPECT_FALSE(layer.readInfoIfMatches(expected).has_value());
}

TEST_F(LayerDirTest, InfoMatchChecksOptionalFieldsInBothDirections)
{
    const auto plain = packageInfo();
    auto withCommand = plain;
    withCommand.command = std::vector<std::string>{ "test-app", "--example" };
    const LayerDir layer(testDir->path());

    writePackageInfo(testDir->path(), plain);
    const auto missing = layer.readInfoIfMatches(withCommand);
    ASSERT_FALSE(missing.has_value());

    writePackageInfo(testDir->path(), withCommand);
    const auto extra = layer.readInfoIfMatches(plain);
    ASSERT_FALSE(extra.has_value());
    const auto matching = layer.readInfoIfMatches(withCommand);
    ASSERT_TRUE(matching.has_value()) << matching.error().message();
    EXPECT_EQ(matching->command, withCommand.command);
}

TEST_F(LayerDirTest, TempLayerDirMoveAssignmentTransfersOwnerShipAndRemovesOldPath)
{
    auto oldDirectory = linglong::utils::TemporaryDirectory::create("old_path-", testDir->path());
    ASSERT_TRUE(oldDirectory.has_value()) << oldDirectory.error().message();
    auto newDirectory = linglong::utils::TemporaryDirectory::create("new_path-", testDir->path());
    ASSERT_TRUE(newDirectory.has_value()) << newDirectory.error().message();

    auto oldPath = oldDirectory->path();
    auto newPath = newDirectory->path();

    {
        TempLayerDir oldDir(std::move(*oldDirectory));
        TempLayerDir newDir(std::move(*newDirectory));

        newDir = std::move(oldDir);

        // The old path held by newDir is removed by move assignment.
        EXPECT_FALSE(std::filesystem::exists(newPath));
        EXPECT_TRUE(std::filesystem::exists(oldPath));
    }

    // The transferred path is removed when the owning object dies.
    EXPECT_FALSE(std::filesystem::exists(oldPath));
}

TEST_F(LayerDirTest, TempLayerDirSelfMoveAssignmentIsSafe)
{
    auto directory = linglong::utils::TemporaryDirectory::create("self_path-", testDir->path());
    ASSERT_TRUE(directory.has_value()) << directory.error().message();

    auto layerPath = directory->path();
    TempLayerDir dir(std::move(*directory));
    dir = std::move(dir);

    EXPECT_TRUE(std::filesystem::exists(layerPath));
}
