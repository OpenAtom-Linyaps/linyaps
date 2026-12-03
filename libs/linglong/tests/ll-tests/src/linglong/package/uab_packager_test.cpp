// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../mocks/uab_file_mock.h"
#include "common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/package/bundle_format.h"
#include "linglong/package/uab_file.h"
#include "linglong/package/uab_packager.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/temporary_directory.h"

#include <fmt/format.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <sys/stat.h>

namespace linglong::package {
namespace {

TEST(BundleFormatTest, ParsesSupportedFormats)
{
    auto erofs = parseBundleFormat("erofs");
    ASSERT_TRUE(erofs.has_value()) << erofs.error().message();
    EXPECT_EQ(*erofs, api::types::v1::BundleFormat::Erofs);

    auto squashfs = parseBundleFormat("squashfs");
    ASSERT_TRUE(squashfs.has_value()) << squashfs.error().message();
    EXPECT_EQ(*squashfs, api::types::v1::BundleFormat::Squashfs);
    EXPECT_EQ(bundleFormatToString(*squashfs), "squashfs");

    EXPECT_FALSE(parseBundleFormat("unknown").has_value());
}

TEST(UABPackagerTest, CopyDirectoryForDistributedBundleCreatesHardLinks)
{
    TempDir tempDir("uab-packager-test-");

    const auto source = tempDir.path() / "source";
    const auto destination = tempDir.path() / "destination";
    std::filesystem::create_directories(source / "usr/bin");

    const auto sourceFile = source / "usr/bin/program";
    std::ofstream{ sourceFile } << "content";

    auto result = detail::copyDirectoryForDistributedBundle(source, destination);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_TRUE(std::filesystem::is_directory(destination / "usr/bin"));
    EXPECT_TRUE(std::filesystem::equivalent(sourceFile, destination / "usr/bin/program"));
}

TEST(UABPackagerTest, CopyDirectoryForDistributedBundlePreservesSymlinks)
{
    TempDir tempDir("uab-packager-test-");

    const auto source = tempDir.path() / "source";
    const auto destination = tempDir.path() / "destination";
    std::filesystem::create_directories(source / "usr/bin");
    std::ofstream{ source / "usr/bin/program" } << "content";
    std::filesystem::create_symlink("program", source / "usr/bin/program-link");
    std::filesystem::create_directory_symlink("usr/bin", source / "bin");

    auto result = detail::copyDirectoryForDistributedBundle(source, destination);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_TRUE(std::filesystem::is_symlink(destination / "usr/bin/program-link"));
    EXPECT_EQ(std::filesystem::read_symlink(destination / "usr/bin/program-link"), "program");

    EXPECT_TRUE(std::filesystem::is_symlink(destination / "bin"));
    EXPECT_EQ(std::filesystem::read_symlink(destination / "bin"), "usr/bin");
}

TEST(UABPackagerTest, GenerateExecEntry)
{
    auto entry = detail::generateExecEntry(
      { "/opt/apps/org.deepin.demo/files/bin/demo", "--title", "it's ready" },
      "/opt/apps/org.deepin.demo/files");
    ASSERT_TRUE(entry.has_value()) << entry.error().message();

    EXPECT_EQ(*entry,
              "#!/bin/sh\n"
              "set -eu\n"
              ": \"${LINGLONG_UAB_APPROOT:?LINGLONG_UAB_APPROOT is not set}\"\n"
              "cd \"$LINGLONG_UAB_APPROOT\"\n"
              "exec \"$LINGLONG_UAB_APPROOT\"/'bin/demo' '--title' 'it'\\''s ready' \"$@\"\n");
}

TEST(UABPackagerTest, GenerateExecEntryRejectsInvalidCommand)
{
    EXPECT_FALSE(detail::generateExecEntry({}, "/opt/apps/demo/files").has_value());
    EXPECT_FALSE(detail::generateExecEntry({ "./../" }, "/opt/apps/demo/files").has_value());
    EXPECT_FALSE(detail::generateExecEntry({ "../outside" }, "/opt/apps/demo/files").has_value());
}

TEST(UABPackagerTest, GenerateExecEntrySupportsRelativeCommand)
{
    auto entry = detail::generateExecEntry({ "demo" }, "/opt/apps/demo/files");
    ASSERT_TRUE(entry.has_value()) << entry.error().message();
    EXPECT_NE(entry->find("exec \"$LINGLONG_UAB_APPROOT/bin\"/'demo' \"$@\""), std::string::npos);

    entry = detail::generateExecEntry({ "./demo" }, "/opt/apps/demo/files");
    ASSERT_TRUE(entry.has_value()) << entry.error().message();
    EXPECT_NE(entry->find("exec \"$LINGLONG_UAB_APPROOT/bin\"/'demo' \"$@\""), std::string::npos);
}

TEST(UABPackagerTest, GenerateExecEntryKeepsCommandOutsidePrefix)
{
    auto entry = detail::generateExecEntry({ "/usr/bin/demo" }, "/opt/apps/demo/files");
    ASSERT_TRUE(entry.has_value()) << entry.error().message();
    EXPECT_NE(entry->find("exec '/usr/bin/demo' \"$@\""), std::string::npos);

    entry =
      detail::generateExecEntry({ "/opt/apps/demo/files-extra/bin/demo" }, "/opt/apps/demo/files");
    ASSERT_TRUE(entry.has_value()) << entry.error().message();
    EXPECT_NE(entry->find("exec '/opt/apps/demo/files-extra/bin/demo' \"$@\""), std::string::npos);
}

TEST(UABPackagerTest, GenerateExecLoaderForwardsToAppEntry)
{
    EXPECT_EQ(detail::generateExecLoader(),
              "#!/bin/sh\n"
              "set -eu\n"
              ": \"${LINGLONG_UAB_APPROOT:?LINGLONG_UAB_APPROOT is not set}\"\n"
              "exec \"$LINGLONG_UAB_APPROOT/entry.sh\" \"$@\"\n");
}

TEST(UABPackagerTest, EnsureExecEntryPreservesExistingEntryWithoutCommand)
{
    TempDir tempDir("uab-packager-test-");

    const auto entryPath = tempDir.path() / "entry.sh";
    constexpr auto existingEntry = "#!/bin/sh\nexec /usr/bin/demo \"$@\"\n";
    std::ofstream{ entryPath } << existingEntry;
    std::filesystem::permissions(entryPath,
                                 std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);

    auto result = detail::ensureExecEntry(entryPath, std::nullopt, "/opt/apps/demo/files");
    ASSERT_TRUE(result.has_value()) << result.error().message();

    std::ifstream entry{ entryPath };
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>{ entry }, {}), existingEntry);

    const auto permissions = std::filesystem::status(entryPath).permissions();
    EXPECT_NE(permissions & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
    EXPECT_EQ(permissions & std::filesystem::perms::group_exec, std::filesystem::perms::none);
    EXPECT_EQ(permissions & std::filesystem::perms::others_exec, std::filesystem::perms::none);
}

TEST(UABPackagerTest, EnsureExecEntryRejectsNonExecutableExistingEntry)
{
    TempDir tempDir("uab-packager-test-");

    const auto entryPath = tempDir.path() / "entry.sh";
    std::ofstream{ entryPath } << "#!/bin/sh\nexec /usr/bin/demo \"$@\"\n";
    std::filesystem::permissions(entryPath,
                                 std::filesystem::perms::owner_read
                                   | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);

    const auto permissions = std::filesystem::status(entryPath).permissions();
    auto result = detail::ensureExecEntry(entryPath, std::nullopt, "/opt/apps/demo/files");

    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().message().find("is not executable"), std::string::npos);
    EXPECT_EQ(std::filesystem::status(entryPath).permissions(), permissions);
}

TEST(UABPackagerTest, EnsureExecEntryRejectsExistingDirectory)
{
    TempDir tempDir("uab-packager-test-");

    const auto entryPath = tempDir.path() / "entry.sh";
    ASSERT_TRUE(std::filesystem::create_directory(entryPath));

    auto result = detail::ensureExecEntry(entryPath, std::nullopt, "/opt/apps/demo/files");

    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().message().find("is not a regular file"), std::string::npos);
}

TEST(UABPackagerTest, EnsureExecEntryGeneratesMissingEntry)
{
    TempDir tempDir("uab-packager-test-");

    const auto entryPath = tempDir.path() / "entry.sh";
    auto result = detail::ensureExecEntry(entryPath,
                                          std::vector<std::string>{
                                            "/opt/apps/demo/files/bin/demo",
                                          },
                                          "/opt/apps/demo/files");
    ASSERT_TRUE(result.has_value()) << result.error().message();

    std::ifstream entry{ entryPath };
    const auto content = std::string(std::istreambuf_iterator<char>{ entry }, {});
    EXPECT_NE(content.find("exec \"$LINGLONG_UAB_APPROOT\"/'bin/demo' \"$@\""), std::string::npos);

    const auto permissions = std::filesystem::status(entryPath).permissions();
    EXPECT_NE(permissions & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
}

TEST(UABPackagerTest, ExportToFileWithinFilesystem)
{
    TempDir tempDir("uab-packager-test-");

    const auto source = tempDir.path() / ".exported.uab";
    const auto destination = tempDir.path() / "output.uab";
    std::ofstream{ source } << "bundle";

    auto result = detail::exportToFile(source, destination);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_FALSE(std::filesystem::exists(source));
    std::ifstream output{ destination };
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>{ output }, {}), "bundle");

    const auto permissions = std::filesystem::status(destination).permissions();
    EXPECT_NE(permissions & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
}

TEST(UABPackagerTest, ExportToFileAcrossFilesystems)
{
    TempDir sourceDir("uab-packager-test-");
    // /dev/shm is a tmpfs on most systems, so it is usually not on the same filesystem as the
    // system temporary directory.
    auto destinationDir = utils::TemporaryDirectory::create("uab-packager-test-", "/dev/shm");
    if (!destinationDir) {
        GTEST_SKIP() << "/dev/shm is not available: " << destinationDir.error().message();
    }

    struct stat sourceStat{};
    struct stat destinationStat{};
    ASSERT_EQ(::stat(sourceDir.path().c_str(), &sourceStat), 0);
    ASSERT_EQ(::stat(destinationDir->path().c_str(), &destinationStat), 0);
    if (sourceStat.st_dev == destinationStat.st_dev) {
        GTEST_SKIP() << "the temporary directory and /dev/shm are on the same filesystem";
    }

    const auto source = sourceDir.path() / ".exported.uab";
    const auto destination = destinationDir->path() / "output.uab";
    std::ofstream{ source } << "new bundle";
    std::ofstream{ destination } << "old bundle";

    auto result = detail::exportToFile(source, destination);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_FALSE(std::filesystem::exists(source));
    std::ifstream output{ destination };
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>{ output }, {}), "new bundle");
    // Only the output is left in the destination directory, no temporary file.
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator{ destinationDir->path() },
                            std::filesystem::directory_iterator{}),
              1);

    const auto permissions = std::filesystem::status(destination).permissions();
    EXPECT_NE(permissions & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
}

TEST(UABPackagerTest, ExportToFileFailsWhenTemporaryExists)
{
    TempDir sourceDir("uab-packager-test-");
    auto destinationDir = utils::TemporaryDirectory::create("uab-packager-test-", "/dev/shm");
    if (!destinationDir) {
        GTEST_SKIP() << "/dev/shm is not available: " << destinationDir.error().message();
    }

    struct stat sourceStat{};
    struct stat destinationStat{};
    ASSERT_EQ(::stat(sourceDir.path().c_str(), &sourceStat), 0);
    ASSERT_EQ(::stat(destinationDir->path().c_str(), &destinationStat), 0);
    if (sourceStat.st_dev == destinationStat.st_dev) {
        GTEST_SKIP() << "the temporary directory and /dev/shm are on the same filesystem";
    }

    const auto source = sourceDir.path() / ".exported.uab";
    const auto destination = destinationDir->path() / "output.uab";
    const auto temporary = destinationDir->path() / ".output.uab.tmp";
    std::ofstream{ source } << "new bundle";
    std::ofstream{ temporary } << "stale";

    auto result = detail::exportToFile(source, destination);

    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("remove the stale file"));
    EXPECT_FALSE(std::filesystem::exists(destination));
    EXPECT_TRUE(std::filesystem::exists(source));
    // The pre-existing temporary file is not ours, so it must be left untouched.
    std::ifstream stale{ temporary };
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>{ stale }, {}), "stale");
}

TEST(UABPackagerTest, ExportToFileFailsWhenSourceIsMissing)
{
    TempDir tempDir("uab-packager-test-");

    auto result =
      detail::exportToFile(tempDir.path() / "missing.uab", tempDir.path() / "output.uab");

    ASSERT_FALSE(result.has_value());
    EXPECT_FALSE(std::filesystem::exists(tempDir.path() / "output.uab"));
}

TEST(UABPackagerTest, SetIconRejectsNonExistent)
{
    UABPackager packager("/tmp/build");
    auto result = packager.setIcon("/no/such/icon.png");
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to check icon file status"));
}

TEST(UABPackagerTest, SetIconRejectsDirectory)
{
    TempDir td("uab-icon-test-");
    UABPackager packager("/tmp/build");
    auto result = packager.setIcon(td.path());
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("icon isn\'t a file"));
}

TEST(UABPackagerTest, AppendLayerRejectsInvalid)
{
    TempDir td("uab-layer-test-");
    LayerDir invalid(td.path() / "no-layer");
    UABPackager packager("/tmp/build");
    auto result = packager.appendLayer(invalid);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid layer directory"));
}

TEST(UABPackagerTest, PackEndToEndWithValidLayers)
{
    // /proc/self/exe serves as a valid ELF header.
    TempDir headerDir("uab-header-");
    auto header = headerDir.path() / "header.elf";
    std::filesystem::copy_file("/proc/self/exe", header);

    // Build a base layer (kind=base).
    TempDir baseDir("uab-base-");
    std::filesystem::create_directories(baseDir.path() / "files" / "usr" / "lib");
    std::ofstream{ baseDir.path() / "files" / "usr" / "lib" / "libbase.so" } << "base";
    {
        api::types::v1::PackageInfoV2 baseInfo;
        baseInfo.id = "org.deepin.base";
        baseInfo.version = "1";
        baseInfo.arch = { "x86_64" };
        baseInfo.kind = "base";
        baseInfo.packageInfoV2Module = "binary";
        baseInfo.channel = "main";
        nlohmann::json j = baseInfo;
        std::ofstream{ baseDir.path() / "info.json" } << j.dump();
    }

    // Build an app layer (kind=app).
    TempDir appDir("uab-app-");
    std::filesystem::create_directories(appDir.path() / "files" / "usr" / "bin");
    std::ofstream{ appDir.path() / "files" / "usr" / "bin" / "hello" } << "hello world";
    {
        api::types::v1::PackageInfoV2 appInfo;
        appInfo.id = "com.example.app";
        appInfo.version = "1.0.0";
        appInfo.arch = { "x86_64" };
        appInfo.kind = "app";
        appInfo.packageInfoV2Module = "binary";
        appInfo.channel = "main";
        nlohmann::json j = appInfo;
        std::ofstream{ appDir.path() / "info.json" } << j.dump();
    }

    LayerDir baseLayer(baseDir.path());
    ASSERT_TRUE(baseLayer.valid());

    LayerDir appLayer(appDir.path());
    ASSERT_TRUE(appLayer.valid());

    // Pack.
    TempDir buildDir("uab-build-");
    UABPackager packager(buildDir.path());
    packager.setDefaultHeader(header);
    packager.setCompressor("lz4");
    // A custom loader avoids the compile-time default path lookup.
    auto loaderFile = buildDir.path() / "uab-loader-dummy";
    std::ofstream{ loaderFile } << "dummy loader";
    packager.setLoader(loaderFile);
    ASSERT_TRUE(packager.appendLayer(baseLayer).has_value());
    ASSERT_TRUE(packager.appendLayer(appLayer).has_value());

    auto outPath = buildDir.path() / "output.uab";
    auto result = packager.pack(outPath, UABPackagerMode::Distribution);
    ASSERT_TRUE(result.has_value()) << result.error().message();

    EXPECT_TRUE(std::filesystem::exists(outPath));
    EXPECT_GT(std::filesystem::file_size(outPath), 0);

    const auto permissions = std::filesystem::status(outPath).permissions();
    EXPECT_NE(permissions & std::filesystem::perms::owner_exec, std::filesystem::perms::none);
}

namespace {

struct ExecLayerFixture
{
    TempDir dir;
    std::filesystem::path path;

    ExecLayerFixture(const std::string &kind, const std::string &id, bool withCommand)
        : dir("uab-exec-layer-")
    {
        path = dir.path() / "layer";
        std::filesystem::create_directories(path / "files" / "usr" / "bin");
        std::ofstream{ path / "files" / "usr" / "bin" / "demo" } << "binary";

        api::types::v1::PackageInfoV2 info;
        info.id = id;
        info.version = "1.0.0";
        info.arch = { "x86_64" };
        info.kind = kind;
        info.packageInfoV2Module = "binary";
        info.channel = "main";
        if (withCommand) {
            info.command = std::vector<std::string>{
                "/opt/apps/" + id + "/files/usr/bin/demo",
            };
        }
        std::ofstream{ path / "info.json" } << nlohmann::json(info).dump();
    }
};

std::filesystem::path makeUabHeader(TempDir &dir)
{
    auto header = dir.path() / "header.elf";
    std::filesystem::copy_file("/proc/self/exe", header);
    return header;
}

} // namespace

TEST(UABPackagerTest, PacksErofsWithCompressionLevel)
{
    if (!utils::Cmd("mkfs.erofs").exists()) {
        GTEST_SKIP() << "mkfs.erofs is not available";
    }

    TempDir buildDir("uab-erofs-level-build-");
    TempDir headerDir("uab-erofs-level-header-");
    ExecLayerFixture app("app", "com.example.app", true);

    UABPackager packager(buildDir.path());
    packager.setDefaultHeader(makeUabHeader(headerDir));
    packager.setBundleFormat(api::types::v1::BundleFormat::Erofs);
    packager.setCompressor("lzma");
    packager.setCompressionLevel(9);
    ASSERT_TRUE(packager.appendLayer(LayerDir{ app.path }).has_value());

    const auto output = buildDir.path() / "erofs-lzma-level.uab";
    auto packed = packager.pack(output, UABPackagerMode::Distribution);
    ASSERT_TRUE(packed.has_value()) << packed.error().message();
    EXPECT_TRUE(std::filesystem::exists(output));
}

TEST(UABPackagerTest, RejectsInvalidCompressionLevels)
{
    TempDir buildDir("uab-invalid-level-build-");
    TempDir headerDir("uab-invalid-level-header-");
    const auto header = makeUabHeader(headerDir);

    struct TestCase
    {
        api::types::v1::BundleFormat format;
        std::string compressor;
        int level;
    };

    const std::vector<TestCase> cases{
        { api::types::v1::BundleFormat::Erofs, "lz4", 5 },
        { api::types::v1::BundleFormat::Erofs, "lzma", 10 },
        { api::types::v1::BundleFormat::Erofs, "zstd", 23 },
        { api::types::v1::BundleFormat::Squashfs, "gzip", 10 },
        { api::types::v1::BundleFormat::Squashfs, "lzo", 0 },
        { api::types::v1::BundleFormat::Squashfs, "lz4", 5 },
        { api::types::v1::BundleFormat::Squashfs, "lzma", 5 },
        { api::types::v1::BundleFormat::Squashfs, "xz", 5 },
        { api::types::v1::BundleFormat::Squashfs, "zstd", 0 },
    };

    for (const auto &testCase : cases) {
        UABPackager packager(buildDir.path());
        packager.setDefaultHeader(header);
        packager.setBundleFormat(testCase.format);
        packager.setCompressor(testCase.compressor);
        packager.setCompressionLevel(testCase.level);

        const auto output = buildDir.path()
          / fmt::format("{}-{}-invalid.uab",
                        bundleFormatToString(testCase.format),
                        testCase.compressor);
        auto packed = packager.pack(output, UABPackagerMode::Distribution);
        ASSERT_FALSE(packed.has_value()) << testCase.compressor;
        EXPECT_THAT(packed.error().message(), ::testing::HasSubstr("compression level"));
    }
}

TEST(UABPackagerTest, PackAndUnpackSquashfsDistributionBundle)
{
    if (!utils::Cmd("mksquashfs").exists()) {
        GTEST_SKIP() << "mksquashfs is not available";
    }
    if (!utils::Cmd("unsquashfs").exists()) {
        GTEST_SKIP() << "unsquashfs is not available";
    }

    TempDir buildDir("uab-squashfs-build-");
    TempDir headerDir("uab-squashfs-header-");
    ExecLayerFixture base("base", "org.deepin.base", false);
    ExecLayerFixture app("app", "com.example.app", true);
    const auto header = makeUabHeader(headerDir);

    struct TestCase
    {
        std::string compressor;
        std::optional<int> level;
    };

    const std::vector<TestCase> cases{
        { "gzip", 7 },          { "lzo", 6 },  { "lz4", std::nullopt }, { "lzma", std::nullopt },
        { "xz", std::nullopt }, { "zstd", 9 },
    };

    std::filesystem::path lastOutput;
    for (const auto &testCase : cases) {
        UABPackager packager(buildDir.path());
        packager.setDefaultHeader(header);
        packager.setCompressor(testCase.compressor);
        packager.setCompressionLevel(testCase.level);
        packager.setBundleFormat(api::types::v1::BundleFormat::Squashfs);
        ASSERT_TRUE(packager.appendLayer(LayerDir{ base.path }).has_value());
        ASSERT_TRUE(packager.appendLayer(LayerDir{ app.path }).has_value());

        const auto output = buildDir.path() / ("squashfs-" + testCase.compressor + ".uab");
        auto packed = packager.pack(output, UABPackagerMode::Distribution);
        ASSERT_TRUE(packed.has_value()) << testCase.compressor << ": " << packed.error().message();

        auto uab = UABFile::loadFromFile(output);
        ASSERT_TRUE(uab.has_value()) << uab.error().message();
        auto meta = (*uab)->getMetaInfo();
        ASSERT_TRUE(meta.has_value()) << meta.error().message();
        ASSERT_TRUE(meta->get().sections.bundleFormat.has_value());
        EXPECT_EQ(*meta->get().sections.bundleFormat, api::types::v1::BundleFormat::Squashfs);

        const auto unpackDir = buildDir.path() / ("unpacked-" + testCase.compressor);
        auto unpacked = (*uab)->unpack(unpackDir);
        ASSERT_TRUE(unpacked.has_value())
          << testCase.compressor << ": " << unpacked.error().message();
        EXPECT_TRUE(std::filesystem::exists(unpackDir / "layers" / "com.example.app" / "binary"
                                            / "files" / "usr" / "bin" / "demo"));

        auto bundleImage = buildDir.path() / "bundle.squashfs";
        auto imageInfo = utils::Cmd("unsquashfs").exec({ "-s", bundleImage.string() });
        ASSERT_TRUE(imageInfo.has_value())
          << testCase.compressor << ": " << imageInfo.error().message();
        EXPECT_THAT(*imageInfo, ::testing::HasSubstr("Block size 1048576"));
        lastOutput = output;
    }

    MockUabFile missingUnsquashfs(lastOutput.string());
    missingUnsquashfs.wrapCheckCommandExistsFunc = [](const std::string &command) {
        return command != "unsquashfs";
    };
    auto missing = missingUnsquashfs.unpack(buildDir.path() / "missing-unsquashfs");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().code(),
              static_cast<int>(utils::error::ErrorCode::AppInstallSquashfsNotFound));
}

TEST(UABPackagerTest, PackExecModeUsesProvidedLoader)
{
    TempDir buildDir("uab-exec-build-");
    TempDir headerDir("uab-exec-header-");
    ExecLayerFixture base("base", "org.deepin.base", false);
    ExecLayerFixture app("app", "com.example.app", false);

    UABPackager packager(buildDir.path());
    packager.setDefaultHeader(makeUabHeader(headerDir));
    packager.setCompressor("lz4");
    auto loader = buildDir.path() / "loader";
    std::ofstream{ loader } << "custom loader";
    packager.setLoader(loader);
    ASSERT_TRUE(packager.appendLayer(LayerDir{ base.path }).has_value());
    ASSERT_TRUE(packager.appendLayer(LayerDir{ app.path }).has_value());

    auto output = buildDir.path() / "exec.uab";
    auto result = packager.pack(output, UABPackagerMode::Exec);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_TRUE(std::filesystem::exists(output));
}

TEST(UABPackagerTest, PackExecModeGeneratesLoaderWhenAppHasCommand)
{
    TempDir buildDir("uab-exec-build-");
    TempDir headerDir("uab-exec-header-");
    ExecLayerFixture base("base", "org.deepin.base", false);
    ExecLayerFixture app("app", "com.example.app", true);

    UABPackager packager(buildDir.path());
    packager.setDefaultHeader(makeUabHeader(headerDir));
    packager.setCompressor("lz4");
    ASSERT_TRUE(packager.appendLayer(LayerDir{ base.path }).has_value());
    ASSERT_TRUE(packager.appendLayer(LayerDir{ app.path }).has_value());

    auto output = buildDir.path() / "exec.uab";
    auto result = packager.pack(output, UABPackagerMode::Exec);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_TRUE(std::filesystem::exists(output));
}

TEST(UABPackagerTest, PackExecModeRequiresAppLayerWithoutLoader)
{
    TempDir buildDir("uab-exec-build-");
    TempDir headerDir("uab-exec-header-");
    ExecLayerFixture base("base", "org.deepin.base", false);

    UABPackager packager(buildDir.path());
    packager.setDefaultHeader(makeUabHeader(headerDir));
    packager.setCompressor("lz4");
    ASSERT_TRUE(packager.appendLayer(LayerDir{ base.path }).has_value());

    auto output = buildDir.path() / "exec.uab";
    auto result = packager.pack(output, UABPackagerMode::Exec);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("app layer is required"));
}

TEST(UABPackagerTest, PackReplacesStaleBundleDirectory)
{
    // /proc/self/exe serves as a valid ELF header.
    TempDir headerDir("uab-header-");
    auto header = headerDir.path() / "header.elf";
    std::filesystem::copy_file("/proc/self/exe", header);

    // Build a base layer (kind=base).
    TempDir baseDir("uab-base-");
    std::filesystem::create_directories(baseDir.path() / "files" / "usr" / "lib");
    std::ofstream{ baseDir.path() / "files" / "usr" / "lib" / "libbase.so" } << "base";
    {
        api::types::v1::PackageInfoV2 baseInfo;
        baseInfo.id = "org.deepin.base";
        baseInfo.version = "1";
        baseInfo.arch = { "x86_64" };
        baseInfo.kind = "base";
        baseInfo.packageInfoV2Module = "binary";
        baseInfo.channel = "main";
        nlohmann::json j = baseInfo;
        std::ofstream{ baseDir.path() / "info.json" } << j.dump();
    }

    // Build an app layer (kind=app).
    TempDir appDir("uab-app-");
    std::filesystem::create_directories(appDir.path() / "files" / "usr" / "bin");
    std::ofstream{ appDir.path() / "files" / "usr" / "bin" / "hello" } << "hello world";
    {
        api::types::v1::PackageInfoV2 appInfo;
        appInfo.id = "com.example.app";
        appInfo.version = "1.0.0";
        appInfo.arch = { "x86_64" };
        appInfo.kind = "app";
        appInfo.packageInfoV2Module = "binary";
        appInfo.channel = "main";
        nlohmann::json j = appInfo;
        std::ofstream{ appDir.path() / "info.json" } << j.dump();
    }

    LayerDir baseLayer(baseDir.path());
    ASSERT_TRUE(baseLayer.valid());

    LayerDir appLayer(appDir.path());
    ASSERT_TRUE(appLayer.valid());

    TempDir buildDir("uab-build-");
    auto loaderFile = buildDir.path() / "uab-loader-dummy";
    std::ofstream{ loaderFile } << "dummy loader";

    // Simulate the leftovers of an interrupted export: a stale bundle directory
    // holding a layer which is not part of this export.
    const auto staleLayerDir = buildDir.path() / "bundle" / "layers" / "org.stale.app" / "binary";
    std::filesystem::create_directories(staleLayerDir);
    std::ofstream{ staleLayerDir / "info.json" } << "{}";

    std::vector<std::filesystem::path> packedPaths;
    auto bundleCB =
      [&packedPaths](const std::filesystem::path &bundleFile,
                     const std::filesystem::path &bundleDir) -> utils::error::Result<void> {
        for (const auto &entry : std::filesystem::recursive_directory_iterator(bundleDir)) {
            packedPaths.emplace_back(entry.path());
        }
        std::ofstream{ bundleFile } << "bundle";
        return LINGLONG_OK;
    };

    auto packInto = [&](const std::filesystem::path &outPath) {
        UABPackager packager(buildDir.path());
        packager.setDefaultHeader(header);
        packager.setCompressor("lz4");
        packager.setLoader(loaderFile);
        packager.setBundleCB(bundleCB);
        EXPECT_TRUE(packager.appendLayer(baseLayer).has_value());
        EXPECT_TRUE(packager.appendLayer(appLayer).has_value());
        return packager.pack(outPath, UABPackagerMode::Distribution);
    };

    // The first export must tolerate the leftover bundle directory and must not
    // pack its stale content into the new bundle.
    auto first = packInto(buildDir.path() / "first.uab");
    ASSERT_TRUE(first.has_value()) << first.error().message();
    EXPECT_TRUE(std::filesystem::exists(buildDir.path() / "first.uab"));
    EXPECT_GT(std::filesystem::file_size(buildDir.path() / "first.uab"), 0);
    EXPECT_FALSE(std::filesystem::exists(staleLayerDir));
    for (const auto &path : packedPaths) {
        EXPECT_EQ(path.string().find("org.stale.app"), std::string::npos)
          << "stale layer leaked into the bundle: " << path;
    }

    // The second export into the same working directory must succeed as well:
    // the previous export left its own bundle directory behind.
    auto second = packInto(buildDir.path() / "second.uab");
    ASSERT_TRUE(second.has_value()) << second.error().message();
    EXPECT_TRUE(std::filesystem::exists(buildDir.path() / "second.uab"));
    EXPECT_GT(std::filesystem::file_size(buildDir.path() / "second.uab"), 0);
}

} // namespace

} // namespace linglong::package
