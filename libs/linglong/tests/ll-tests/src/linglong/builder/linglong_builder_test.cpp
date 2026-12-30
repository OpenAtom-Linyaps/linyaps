// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "../mocks/linglong_builder_mock.h"
#include "common/test_process.h"
#include "configure.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/builder/builder_directory.h"
#include "linglong/builder/linglong_builder.h"
#include "linglong/builder/source_cache.h"
#include "linglong/common/uab_signature.h"
#include "linglong/package/elf_handler.h"
#include "linglong/package/layer_packager.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/env.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/file.h"

#include <QCryptographicHash>
#include <QFile>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h>

using linglong::test::TestProcess;

TEST(LinglongBuilder, YamlPathPreservesFileSymlinksForExplicitAndDefaultLookup)
{
    TempDir workingDir;
    TempDir sharedConfig;
    const auto target = sharedConfig.path() / "app.yaml";
    const auto manifest = workingDir.path() / "linglong.yaml";
    std::ofstream(target) << "shared configuration";
    std::filesystem::create_symlink(target, manifest);

    const auto implicit = linglong::builder::getProjectYamlPath(workingDir.path(), {});
    const auto explicitPath = linglong::builder::getProjectYamlPath(workingDir.path(), manifest);
    const auto relativePath = linglong::builder::getProjectYamlPath(
      workingDir.path(),
      std::filesystem::relative(workingDir.path()) / "linglong.yaml");
    ASSERT_TRUE(implicit);
    ASSERT_TRUE(explicitPath);
    ASSERT_TRUE(relativePath);
    EXPECT_EQ(*implicit, manifest);
    EXPECT_EQ(*explicitPath, manifest);
    EXPECT_EQ(*relativePath, manifest);
    EXPECT_EQ(linglong::builder::projectLockPath(*implicit), workingDir.path() / "linglong.lock");
    EXPECT_EQ(linglong::builder::projectLockPath(*explicitPath),
              workingDir.path() / "linglong.lock");

    std::ifstream input(*explicitPath);
    std::string content;
    std::getline(input, content);
    EXPECT_EQ(content, "shared configuration");

    const auto alias = sharedConfig.path() / "project-alias";
    std::filesystem::create_directory_symlink(workingDir.path(), alias);
    const auto aliased = linglong::builder::getProjectYamlPath(alias, alias / "linglong.yaml");
    ASSERT_TRUE(aliased);
    EXPECT_EQ(*aliased, manifest);
}

TEST(LinglongBuilder, YamlPathPrefersArchitectureEntryAndRejectsMissingFiles)
{
    TempDir workingDir;
    TempDir sharedConfig;
    const auto target = sharedConfig.path() / "app.yaml";
    const auto manifest = workingDir.path()
      / ("linglong." + linglong::package::Architecture::currentCPUArchitecture().toString()
         + ".yaml");
    std::ofstream(target) << "shared configuration";
    std::ofstream(workingDir.path() / "linglong.yaml") << "fallback configuration";
    std::filesystem::create_symlink(target, manifest);

    const auto implicit = linglong::builder::getProjectYamlPath(workingDir.path(), {});
    const auto explicitPath = linglong::builder::getProjectYamlPath(workingDir.path(), manifest);
    ASSERT_TRUE(implicit);
    ASSERT_TRUE(explicitPath);
    EXPECT_EQ(*implicit, manifest);
    EXPECT_EQ(*explicitPath, manifest);

    EXPECT_FALSE(
      linglong::builder::getProjectYamlPath(workingDir.path(), workingDir.path() / "missing.yaml"));
    EXPECT_FALSE(linglong::builder::getProjectYamlPath(workingDir.path(),
                                                       workingDir.path() / "missing-directory"
                                                         / "linglong.yaml"));
    const auto brokenLink = workingDir.path() / "broken.yaml";
    std::filesystem::create_symlink(sharedConfig.path() / "missing.yaml", brokenLink);
    EXPECT_FALSE(linglong::builder::getProjectYamlPath(workingDir.path(), brokenLink));
}

TEST(LinglongBuilder, BuilderLocksYamlEntryDirectoryAcrossWorkingDirectories)
{
    TempDir workingDir;
    TempDir sharedConfig;
    const auto yamlDirectory = workingDir.path() / "config";
    const auto manifest = yamlDirectory / "linglong.yaml";
    const auto target = sharedConfig.path() / "app.yaml";
    std::filesystem::create_directory(yamlDirectory);
    std::ofstream(target) << "shared configuration";
    std::filesystem::create_symlink(target, manifest);

    {
        linglong::builder::BuilderMock builder(workingDir.path());
        builder.projectYamlFile = manifest.string();
        ASSERT_TRUE(builder.cleanBuildArtifacts());
        ASSERT_TRUE(builder.cleanBuildArtifacts());

        for (const auto &directory : { workingDir.path(), yamlDirectory }) {
            TestProcess competing(
              { "builder", "operation-conflict", directory.string(), manifest.string(), "clean" });
            ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();
        }

        // The target's directory has its own resource lock and remains independent.
        auto independent =
          linglong::builder::BuilderDirectoryLayout(sharedConfig.path()).lockProject();
        ASSERT_TRUE(independent) << independent.error().message();
    }

    auto projectLock = linglong::builder::BuilderDirectoryLayout(workingDir.path()).lockProject();
    auto yamlLock = linglong::builder::BuilderDirectoryLayout(yamlDirectory).lockProject();
    ASSERT_TRUE(projectLock) << projectLock.error().message();
    ASSERT_TRUE(yamlLock) << yamlLock.error().message();
}

TEST(LinglongBuilder, BuilderDeduplicatesWorkingAndYamlDirectoryAliases)
{
    TempDir workingDir;
    TempDir aliases;
    const auto alias = aliases.path() / "project";
    std::filesystem::create_directory_symlink(workingDir.path(), alias);
    linglong::builder::BuilderMock builder(workingDir.path());
    builder.projectYamlFile = (alias / "linglong.yaml").string();

    ASSERT_TRUE(builder.cleanBuildArtifacts());
    ASSERT_TRUE(builder.cleanBuildArtifacts());
}

TEST(LinglongBuilder, BuilderReleasesWorkingDirectoryLockWhenYamlDirectoryIsBusy)
{
    TempDir workingDir;
    const auto yamlDirectory = workingDir.path() / "config";
    std::filesystem::create_directory(yamlDirectory);
    auto held = linglong::builder::BuilderDirectoryLayout(yamlDirectory).lockProject();
    ASSERT_TRUE(held);

    TestProcess competing(
      { "builder", "yaml-conflict", workingDir.path().string(), yamlDirectory.string() });
    ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();
}

TEST(LinglongBuilder, ProjectLockRejectsConcurrentProcessesAndDirectoryAliases)
{
    TempDir workingDir;
    TempDir otherProject;
    const auto project = workingDir.path() / "project";
    const auto alias = workingDir.path() / "alias";
    std::filesystem::create_directory(project);
    std::filesystem::create_directory_symlink(project, alias);

    auto lock = linglong::builder::BuilderDirectoryLayout(project).lockProject();
    ASSERT_TRUE(lock) << lock.error().message();
    ASSERT_TRUE(lock->isLocked());

    for (const auto &path : { project, project / ".", alias }) {
        TestProcess competing(
          { "builder", "check-conflict", path.string(), otherProject.path().string() });
        ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();
    }
}

TEST(LinglongBuilder, ProjectLockSurvivesCleanAndCanBeAcquiredAfterRelease)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    ASSERT_TRUE(directories.ensureRoot());
    std::ofstream(directories.root() / "state") << "build state";

    std::optional<linglong::utils::filelock::FileLock> held;
    auto lock = directories.lockProject();
    ASSERT_TRUE(lock) << lock.error().message();
    held.emplace(std::move(*lock));

    ASSERT_TRUE(directories.clean());
    EXPECT_FALSE(std::filesystem::exists(directories.root()));
    EXPECT_TRUE(std::filesystem::is_regular_file(workingDir.path() / ".ll-builder.lock"));

    TestProcess competing({ "builder", "check-conflict", workingDir.path().string() });
    ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();

    held.reset();
    auto acquired = directories.lockProject();
    ASSERT_TRUE(acquired) << acquired.error().message();
    EXPECT_TRUE(acquired->isLocked());
}

TEST(LinglongBuilder, ProjectLockIsReleasedWhenProcessExits)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    TestProcess child({ "builder", "lock-and-exit", workingDir.path().string() });
    ASSERT_EQ(child.wait(), 0) << child.stderrOutput();

    ASSERT_TRUE(std::filesystem::is_regular_file(workingDir.path() / ".ll-builder.lock"));
    auto acquired = directories.lockProject();
    ASSERT_TRUE(acquired) << acquired.error().message();
    EXPECT_TRUE(acquired->isLocked());
}

TEST(LinglongBuilder, ProjectOperationsRejectBusyProjectBeforeDoingWork)
{
    TempDir workingDir;
    auto lock = linglong::builder::BuilderDirectoryLayout(workingDir.path()).lockProject();
    ASSERT_TRUE(lock);

    for (const auto *operation : { "build",
                                   "clean",
                                   "run",
                                   "export-uab",
                                   "export-layer",
                                   "push",
                                   "generate-lock",
                                   "update-lock" }) {
        SCOPED_TRACE(operation);
        TestProcess competing(
          { "builder", "operation-conflict", workingDir.path().string(), "", operation });
        ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();
    }
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / ".uabBuild"));
}

TEST(LinglongBuilder, BuilderReusesProjectLockUntilItsResourcesAreDestroyed)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    {
        linglong::builder::BuilderMock builder(linglong::api::types::v1::BuilderProject{},
                                               workingDir.path());
        // A failed operation still leaves the instance holding its project lock.
        EXPECT_FALSE(builder.build());
        ASSERT_TRUE(builder.cleanBuildArtifacts());
        ASSERT_TRUE(builder.cleanBuildArtifacts());

        TestProcess competing({ "builder", "check-conflict", workingDir.path().string() });
        ASSERT_EQ(competing.wait(), 0) << competing.stderrOutput();
    }

    auto acquired = directories.lockProject();
    ASSERT_TRUE(acquired) << acquired.error().message();
    EXPECT_TRUE(acquired->isLocked());
}

TEST(LinglongBuilder, LockedBuildRejectsMissingLockBeforeCreatingState)
{
    // Include the preparation error in build()'s stage error message.
    linglong::utils::EnvironmentVariableGuard backtrace("LINYAPS_BACKTRACE", "1");
    TempDir workingDir;
    linglong::api::types::v1::BuilderProject project;
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    linglong::builder::BuilderBuildOptions options;
    options.locked = true;
    builder.setBuildOptions(options);

    auto result = builder.build();
    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().message().find("does not exist"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, LockedBuildRejectsSkipFetchBeforeCreatingState)
{
    linglong::utils::EnvironmentVariableGuard backtrace("LINYAPS_BACKTRACE", "1");
    TempDir workingDir;
    linglong::builder::BuilderMock builder(linglong::api::types::v1::BuilderProject{},
                                           workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    linglong::builder::BuilderBuildOptions options;
    options.locked = true;
    options.skipFetchSource = true;
    builder.setBuildOptions(options);

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("--locked cannot be combined with --skip-fetch-source"),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, NormalBuildWithoutLockContinuesProjectValidation)
{
    linglong::utils::EnvironmentVariableGuard backtrace("LINYAPS_BACKTRACE", "1");
    TempDir workingDir;
    linglong::api::types::v1::BuilderProject project;
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("invalid project info"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, BuildsRejectInvalidExistingLockBeforeCreatingState)
{
    linglong::utils::EnvironmentVariableGuard backtrace("LINYAPS_BACKTRACE", "1");
    for (const int mode : { 0, 1, 2 }) {
        SCOPED_TRACE(mode);
        TempDir workingDir;
        const auto manifest = workingDir.path() / "linglong.yaml";
        std::ofstream(linglong::builder::projectLockPath(manifest)) << "invalid lock";
        linglong::api::types::v1::BuilderProject project;
        linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
        builder.projectYamlFile = manifest.string();
        linglong::builder::BuilderBuildOptions options;
        options.locked = mode == 1;
        options.skipFetchSource = mode == 2;
        builder.setBuildOptions(options);

        auto result = builder.build();
        ASSERT_FALSE(result);
        EXPECT_NE(result.error().message().find("failed to read"), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
    }
}

TEST(LinglongBuilder, GenerateLockRejectsExistingFileBeforeCreatingState)
{
    TempDir workingDir;
    const auto manifest = workingDir.path() / "linglong.yaml";
    const auto lockPath = linglong::builder::projectLockPath(manifest);
    std::ofstream(lockPath) << "invalid lock";
    linglong::api::types::v1::BuilderProject project;
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = manifest.string();

    auto result = builder.processProjectLock(linglong::builder::ProjectLockMode::Generate);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("already exists"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
    std::ifstream lockFile(lockPath);
    std::string content;
    std::getline(lockFile, content);
    EXPECT_EQ(content, "invalid lock");
}

TEST(LinglongBuilder, UpdateLockRequiresExistingFileBeforeCreatingState)
{
    TempDir workingDir;
    linglong::api::types::v1::BuilderProject project;
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();

    auto result = builder.processProjectLock(linglong::builder::ProjectLockMode::Update);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("does not exist"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, UpdateLockIgnoresOldContentAndPreservesItOnFailure)
{
    TempDir workingDir;
    const auto manifest = workingDir.path() / "linglong.yaml";
    const auto lockPath = linglong::builder::projectLockPath(manifest);
    std::ofstream(lockPath) << "invalid lock";
    linglong::api::types::v1::BuilderProject project;
    linglong::api::types::v1::BuilderProjectSource source;
    source.kind = "unsupported";
    project.sources = std::vector{ source };
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = manifest.string();
    linglong::utils::EnvironmentVariableGuard cache("LINGLONG_FETCH_CACHE",
                                                    (workingDir.path() / "cache").string());

    auto result = builder.processProjectLock(linglong::builder::ProjectLockMode::Update);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find("unsupported source kind"), std::string::npos);
    std::ifstream lockFile(lockPath);
    std::string content;
    std::getline(lockFile, content);
    EXPECT_EQ(content, "invalid lock");
}

TEST(LinglongBuilder, SkipFetchPreservesManualSourcesDespiteExistingLock)
{
    TempDir workingDir;
    const auto manifest = workingDir.path() / "linglong.yaml";
    std::ofstream(manifest) << "version: 1\n";
    const auto sourceDirectory = workingDir.path() / "linglong/sources";
    std::filesystem::create_directories(sourceDirectory);
    const auto manualSource = sourceDirectory / "manual-source";
    std::ofstream(manualSource) << "local changes";
    const auto lockPath = linglong::builder::projectLockPath(manifest);
    std::ofstream(lockPath) << "invalid lock";

    linglong::api::types::v1::BuilderProject project;
    linglong::api::types::v1::BuilderProjectSource source;
    source.kind = "git";
    source.url = "https://example.com/source.git";
    source.commit = "0123456789012345678901234567890123456789";
    project.sources = std::vector{ source };
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.projectYamlFile = manifest.string();
    linglong::builder::BuilderBuildOptions options;
    options.skipFetchSource = true;
    builder.setBuildOptions(options);

    auto skipped = builder.buildStageFetchSource();
    ASSERT_TRUE(skipped.has_value()) << skipped.error().message();
    EXPECT_TRUE(std::filesystem::exists(manualSource));
    std::ifstream lockFile(lockPath);
    std::string lockContent;
    std::getline(lockFile, lockContent);
    EXPECT_EQ("invalid lock", lockContent);
}

TEST(LinglongBuilder, BuildOverlaysPreserveHistoryUntilDependenciesChange)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    const auto baseUpper = directories.buildBaseOverlay() / "upperdir";
    const auto runtimeUpper = directories.buildRuntimeOverlay() / "upperdir";
    auto prepared = linglong::builder::detail::prepareBuildOverlays(directories, "first", true);
    ASSERT_TRUE(prepared) << prepared.error().message();
    EXPECT_FALSE(*prepared);
    ASSERT_TRUE(std::filesystem::is_directory(baseUpper));
    ASSERT_TRUE(std::filesystem::is_directory(runtimeUpper));
    std::ofstream(baseUpper / "installed-tool") << "APT installation";
    std::ofstream(runtimeUpper / "build-history") << "build changes";
    std::filesystem::create_directories(directories.sources());
    std::ofstream(directories.sources() / "source") << "source changes";

    auto reused = linglong::builder::detail::prepareBuildOverlays(directories, "first", true);
    ASSERT_TRUE(reused) << reused.error().message();
    EXPECT_TRUE(*reused);
    EXPECT_TRUE(std::filesystem::exists(baseUpper / "installed-tool"));
    EXPECT_TRUE(std::filesystem::exists(runtimeUpper / "build-history"));

    auto changed = linglong::builder::detail::prepareBuildOverlays(directories, "second", true);
    ASSERT_TRUE(changed) << changed.error().message();
    EXPECT_FALSE(*changed);
    EXPECT_TRUE(std::filesystem::is_directory(baseUpper));
    EXPECT_TRUE(std::filesystem::is_directory(runtimeUpper));
    EXPECT_FALSE(std::filesystem::exists(baseUpper / "installed-tool"));
    EXPECT_FALSE(std::filesystem::exists(runtimeUpper / "build-history"));
    EXPECT_TRUE(std::filesystem::exists(directories.sources() / "source"));
    auto state = linglong::utils::readFile(directories.buildOverlayState());
    ASSERT_TRUE(state);
    EXPECT_EQ(*state, "second");

    std::ofstream(baseUpper / "new-build-history") << "build changes";
    ASSERT_TRUE(directories.clean());
    EXPECT_FALSE(std::filesystem::exists(directories.overlays()));
    auto cleaned = linglong::builder::detail::prepareBuildOverlays(directories, "second", true);
    ASSERT_TRUE(cleaned);
    EXPECT_FALSE(*cleaned);
    EXPECT_FALSE(std::filesystem::exists(baseUpper / "new-build-history"));
}

TEST(LinglongBuilder, BuildOverlaysResetWhenRuntimeIsAddedOrRemoved)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    const auto baseUpper = directories.buildBaseOverlay() / "upperdir";
    const auto runtimeOverlay = directories.buildRuntimeOverlay();
    ASSERT_TRUE(linglong::builder::detail::prepareBuildOverlays(directories, "base", false));
    std::ofstream(baseUpper / "old-history") << "base changes";
    EXPECT_FALSE(std::filesystem::exists(runtimeOverlay));

    auto added = linglong::builder::detail::prepareBuildOverlays(directories, "base-runtime", true);
    ASSERT_TRUE(added);
    EXPECT_FALSE(*added);
    EXPECT_FALSE(std::filesystem::exists(baseUpper / "old-history"));
    ASSERT_TRUE(std::filesystem::is_directory(runtimeOverlay / "upperdir"));
    std::ofstream(runtimeOverlay / "upperdir/history") << "runtime changes";

    auto removed = linglong::builder::detail::prepareBuildOverlays(directories, "base", false);
    ASSERT_TRUE(removed);
    EXPECT_FALSE(*removed);
    EXPECT_FALSE(std::filesystem::exists(runtimeOverlay));
}

TEST(LinglongBuilder, BuildOverlaysResetWhenStateOrRequiredDirectoriesAreMissing)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());
    const auto baseUpper = directories.buildBaseOverlay() / "upperdir";
    const auto runtimeUpper = directories.buildRuntimeOverlay() / "upperdir";
    ASSERT_TRUE(linglong::builder::detail::prepareBuildOverlays(directories, "dependencies", true));
    std::ofstream(baseUpper / "history") << "build changes";
    ASSERT_TRUE(std::filesystem::remove(directories.buildOverlayState()));
    auto unknown =
      linglong::builder::detail::prepareBuildOverlays(directories, "dependencies", true);
    ASSERT_TRUE(unknown);
    EXPECT_FALSE(*unknown);
    EXPECT_FALSE(std::filesystem::exists(baseUpper / "history"));

    std::ofstream(baseUpper / "history") << "build changes";
    ASSERT_TRUE(std::filesystem::remove(runtimeUpper));
    auto incomplete =
      linglong::builder::detail::prepareBuildOverlays(directories, "dependencies", true);
    ASSERT_TRUE(incomplete);
    EXPECT_FALSE(*incomplete);
    EXPECT_FALSE(std::filesystem::exists(baseUpper / "history"));
    EXPECT_TRUE(std::filesystem::is_directory(runtimeUpper));
}

TEST(LinglongBuilder, ResetsOverlaysWhenDependencyArchitectureChanges)
{
    TempDir temporary;
    const linglong::builder::BuilderDirectoryLayout directories(temporary.path());
    const linglong::builder::LockedDependency base{ "org.test.Base/1.0.0",
                                                    { { "binary" }, "main:org.test.Base/1.0.0.0" },
                                                    "base" };
    auto lock = linglong::builder::completeProjectLock({}, base);
    for (const auto &name : { "x86_64", "arm64" }) {
        lock.dependencies[0].resolved.reference = base.resolved.reference + "/" + name;
        auto state = linglong::builder::projectLockDependencyState(lock);
        ASSERT_TRUE(state) << state.error().message();
        auto prepared = linglong::builder::detail::prepareBuildOverlays(directories, *state, false);
        ASSERT_TRUE(prepared) << prepared.error().message();
        EXPECT_FALSE(*prepared);
        const auto history = directories.buildBaseOverlay() / "upperdir/history";
        EXPECT_FALSE(std::filesystem::exists(history));
        std::ofstream(history) << name;
        auto reused = linglong::builder::detail::prepareBuildOverlays(directories, *state, false);
        ASSERT_TRUE(reused);
        EXPECT_TRUE(*reused);
        EXPECT_TRUE(std::filesystem::exists(history));
    }
}

TEST(LinglongBuilder, installModule)
{
    TempDir buildOutput;
    TempDir moduleOutput;

    // Create test files and directories
    const auto &buildPath = buildOutput.path();
    std::filesystem::create_directories(buildPath / "include");
    std::filesystem::create_directories(buildPath / "lib/debug");
    std::filesystem::create_directories(buildPath / "bin");
    std::filesystem::create_directories(buildPath / "share/icons/hicolor/48x48/apps");

    std::ofstream(buildPath / "include/header.h");
    std::ofstream(buildPath / "lib/libfoo.a");
    std::ofstream(buildPath / "lib/libfoo.so");
    std::ofstream(buildPath / "lib/debug/libfoo.so.debug");
    std::ofstream(buildPath / "bin/tool");
    std::ofstream(buildPath / "share/app.desktop");
    std::ofstream(buildPath / "share/icons/hicolor/48x48/apps/app.png");

    // Define install rules
    std::unordered_set<std::string> rules = {
        "^/include/.+",  // regex rule
        "/lib/libfoo.a", // normal path rule
        "/bin/tool",
        "^/share/icons/.+", // regex rule for icons
        "# a comment",      // comment rule
        ""                  // empty rule
    };

    auto result = linglong::builder::installModule(buildOutput.path(), moduleOutput.path(), rules);
    ASSERT_TRUE(result.has_value());

    const auto &modulePath = moduleOutput.path();
    // check files are moved
    EXPECT_TRUE(std::filesystem::exists(modulePath / "include/header.h"));
    EXPECT_TRUE(std::filesystem::exists(modulePath / "lib/libfoo.a"));
    EXPECT_TRUE(std::filesystem::exists(modulePath / "bin/tool"));
    EXPECT_TRUE(std::filesystem::exists(modulePath / "share/icons/hicolor/48x48/apps/app.png"));

    // check files are NOT moved
    EXPECT_FALSE(std::filesystem::exists(modulePath / "lib/libfoo.so"));
    EXPECT_FALSE(std::filesystem::exists(modulePath / "lib/debug/libfoo.so.debug"));
    EXPECT_FALSE(std::filesystem::exists(modulePath / "share/app.desktop"));

    // check original files are removed (because they are moved)
    EXPECT_FALSE(std::filesystem::exists(buildPath / "include/header.h"));
    EXPECT_FALSE(std::filesystem::exists(buildPath / "lib/libfoo.a"));
    EXPECT_FALSE(std::filesystem::exists(buildPath / "bin/tool"));
    EXPECT_FALSE(std::filesystem::exists(buildPath / "share/icons/hicolor/48x48/apps/app.png"));

    // check files that should not be moved are still there
    EXPECT_TRUE(std::filesystem::exists(buildPath / "lib/libfoo.so"));
    EXPECT_TRUE(std::filesystem::exists(buildPath / "lib/debug/libfoo.so.debug"));
    EXPECT_TRUE(std::filesystem::exists(buildPath / "share/app.desktop"));

    // Check returned installed file list
    std::vector<std::string> expectedFiles = { "bin",
                                               "bin/tool",
                                               "include",
                                               "include/header.h",
                                               "lib",
                                               "lib/libfoo.a",
                                               "share",
                                               "share/icons",
                                               "share/icons/hicolor",
                                               "share/icons/hicolor/48x48",
                                               "share/icons/hicolor/48x48/apps",
                                               "share/icons/hicolor/48x48/apps/app.png" };
    std::vector<std::string> installedFiles;
    for (const auto &p : *result) {
        installedFiles.emplace_back(p);
    }
    std::sort(installedFiles.begin(), installedFiles.end());

    std::sort(expectedFiles.begin(), expectedFiles.end());

    EXPECT_EQ(installedFiles, expectedFiles);
}

TEST(LinglongBuilder, mergeOutput)
{
    TempDir srcDir1;
    TempDir srcDir2;
    TempDir destDir;

    // Create test files and directories
    const auto &srcPath1 = srcDir1.path();
    std::filesystem::create_directories(srcPath1 / "bin");
    std::filesystem::create_directories(srcPath1 / "lib");
    std::filesystem::create_directories(srcPath1 / "lib/systemd");
    std::filesystem::create_directories(srcPath1 / "share");

    std::ofstream(srcPath1 / "bin/tool1");
    std::ofstream(srcPath1 / "lib/libfoo.so");
    std::ofstream(srcPath1 / "lib/systemd/dbus.service");
    std::ofstream(srcPath1 / "share/data1");
    std::ofstream(srcPath1 / ".wh.somefile");

    const auto &srcPath2 = srcDir2.path();
    std::filesystem::create_directories(srcPath2 / "bin");
    std::filesystem::create_directories(srcPath2 / "lib");
    std::filesystem::create_directories(srcPath2 / "share");

    std::ofstream(srcPath2 / "bin/tool2");
    std::ofstream(srcPath2 / "lib/libbar.so");
    std::ofstream(srcPath2 / "share/data2");

    // Define merge targets
    std::vector<std::string> targets = { "bin/", "share/data1" };

    auto result = linglong::builder::detail::mergeOutput({ srcPath1, srcPath2 },
                                                         destDir.path(),
                                                         targets,
                                                         { "lib/systemd" });
    ASSERT_TRUE(result) << result.error().message();

    const auto &destPath = destDir.path();
    // Check files are merged
    EXPECT_TRUE(std::filesystem::exists(destPath / "bin/tool1"));
    EXPECT_TRUE(std::filesystem::exists(destPath / "bin/tool2"));
    EXPECT_TRUE(std::filesystem::exists(destPath / "share/data1"));

    // Check files are NOT merged
    EXPECT_FALSE(std::filesystem::exists(destPath / "lib/libfoo.so"));
    EXPECT_FALSE(std::filesystem::exists(destPath / "lib/libbar.so"));
    EXPECT_FALSE(std::filesystem::exists(destPath / "share/data2"));
    EXPECT_FALSE(std::filesystem::exists(destPath / ".wh.somefile"));
    EXPECT_FALSE(std::filesystem::exists(destPath / "lib/systemd/dbus.service"));
}

TEST(LinglongBuilder, mergeOutputReportsMissingSource)
{
    TempDir temporary;
    const auto source = temporary.path() / "upper";
    std::filesystem::create_directories(source / "bin");
    std::ofstream(source / "bin/tool") << "tool";
    const auto destination = temporary.path() / "output";

    auto result = linglong::builder::detail::mergeOutput({ temporary.path() / "missing", source },
                                                         destination,
                                                         { "bin/" },
                                                         {});
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().message().find((temporary.path() / "missing").string()),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(destination));
}

TEST(LinglongBuilder, mergeOutputReportsCopyFailures)
{
    TempDir temporary;
    const auto source = temporary.path() / "upper";
    const auto destination = temporary.path() / "output";
    std::filesystem::create_directories(source / "bin");
    std::filesystem::create_directories(destination);
    std::ofstream(source / "bin/tool") << "tool";
    std::ofstream(destination / "bin") << "existing file";

    auto result = linglong::builder::detail::mergeOutput({ source }, destination, { "bin/" }, {});
    ASSERT_FALSE(result);
    EXPECT_TRUE(std::filesystem::is_regular_file(destination / "bin"));
}

TEST(LinglongBuilder, UabExportFilename)
{
    linglong::builder::BuilderMock builder;
    auto ref =
      linglong::package::Reference::parse(std::string("main:org.deepin.demo/1.0.0.0/arm64"));
    EXPECT_TRUE(ref.has_value()) << ref.error().message();
    auto filename = builder.uabExportFilename(*ref, linglong::builder::ExportMode::Distribution);
    EXPECT_EQ(filename, "org.deepin.demo_1.0.0.0_arm64_main.uab");
    filename = builder.uabExportFilename(*ref, linglong::builder::ExportMode::Exec);
    EXPECT_EQ(filename, "org.deepin.demo_1.0.0.0_arm64_main.uabx");
};

TEST(LinglongBuilder, LayerExportFilename)
{
    linglong::builder::BuilderMock builder;
    auto ref =
      linglong::package::Reference::parse(std::string("main:org.deepin.demo/1.0.0.0/arm64"));
    EXPECT_TRUE(ref.has_value()) << ref.error().message();
    auto filename = builder.layerExportFilename(*ref, "binary");
    EXPECT_EQ(filename, "org.deepin.demo_1.0.0.0_arm64_binary.layer");
};

TEST(BuilderDirectoryLayout, ResetsStageDirectoriesAndPreservesCache)
{
    TempDir workingDir;
    linglong::builder::BuilderDirectoryLayout directories(workingDir.path());

    EXPECT_EQ(directories.root(), workingDir.path() / "linglong");
    EXPECT_EQ(directories.cache(), directories.root() / "cache");
    EXPECT_EQ(directories.sources(), directories.root() / "sources");
    EXPECT_EQ(directories.buildOutput(), directories.root() / "output/_build");
    EXPECT_EQ(directories.buildBaseOverlay(), directories.overlays() / "build_base");
    EXPECT_EQ(directories.buildRuntimeOverlay(), directories.overlays() / "build_runtime");
    EXPECT_EQ(directories.prepareBaseOverlay(), directories.overlays() / "prepare_base");
    EXPECT_EQ(directories.prepareRuntimeOverlay(), directories.overlays() / "prepare_runtime");
    EXPECT_EQ(directories.buildOverlayState(), directories.overlays() / "build_overlay.state");
    EXPECT_EQ(directories.module("binary"), directories.root() / "output/binary");

    ASSERT_TRUE(directories.ensureRoot());
    EXPECT_TRUE(std::filesystem::exists(directories.root()));
    EXPECT_FALSE(std::filesystem::exists(directories.cache()));

    linglong::builder::SourceCacheLayout sourceCache(directories.cache());
    ASSERT_TRUE(sourceCache.ensure());
    EXPECT_TRUE(std::filesystem::exists(directories.cache()));
    std::ofstream(directories.cache() / "persistent") << "cache";
    std::filesystem::create_directories(directories.sources());
    std::ofstream(directories.sources() / "stale") << "source";
    ASSERT_TRUE(directories.resetSources());
    EXPECT_TRUE(std::filesystem::exists(directories.sources()));
    EXPECT_FALSE(std::filesystem::exists(directories.sources() / "stale"));
    EXPECT_TRUE(std::filesystem::exists(directories.cache() / "persistent"));

    std::filesystem::create_directories(directories.output());
    std::ofstream(directories.output() / "stale") << "output";
    ASSERT_TRUE(directories.resetOutput());
    EXPECT_TRUE(std::filesystem::exists(directories.buildOutput()));
    EXPECT_FALSE(std::filesystem::exists(directories.output() / "stale"));

    ASSERT_TRUE(directories.clean());
    EXPECT_FALSE(std::filesystem::exists(directories.root()));
}

TEST(LinglongBuilder, CleanNoBuildDir)
{
    TempDir workingDir;

    linglong::builder::BuilderMock builder(workingDir.path());
    auto result = builder.cleanBuildArtifacts();
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, CleanNormal)
{
    TempDir workingDir;

    linglong::builder::BuilderMock builder(workingDir.path());

    auto linglongDir = workingDir.path() / "linglong";
    std::filesystem::create_directories(linglongDir / "cache" / "overlay" / "workdir");
    std::filesystem::create_directories(linglongDir / "output");
    std::ofstream(linglongDir / "cache" / "overlay" / "workdir" / "work");
    std::ofstream(linglongDir / "output" / "binary");

    ASSERT_TRUE(std::filesystem::exists(linglongDir));

    auto result = builder.cleanBuildArtifacts();
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(std::filesystem::exists(linglongDir));
}

TEST(LinglongBuilder, CleanWithPermissionIssue)
{
    if (geteuid() == 0) {
        GTEST_SKIP() << "root can remove files regardless of the owner permission bits";
    }

    TempDir workingDir;

    linglong::builder::BuilderMock builder(workingDir.path());

    namespace fs = std::filesystem;
    auto linglongDir = workingDir.path() / "linglong";
    auto blockedDir = linglongDir / "cache" / "overlay" / "workdir" / "work";
    fs::create_directories(blockedDir);

    // Simulate the overlayfs workdir permission issue: d---------
    fs::permissions(blockedDir, fs::perms::none, fs::perm_options::replace);

    // Verify the permission issue exists
    auto blockedPerms = fs::symlink_status(blockedDir).permissions();
    EXPECT_EQ(blockedPerms
                & (fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec),
              fs::perms::none);

    // Builder::cleanBuildArtifacts should fix permissions and remove the directory
    auto result = builder.cleanBuildArtifacts();
    ASSERT_TRUE(result.has_value()) << result.error().message();
    EXPECT_FALSE(fs::exists(linglongDir));
}

namespace {

linglong::api::types::v1::BuilderProject makeProjectForBuilderBehavior()
{
    linglong::api::types::v1::BuilderProject project;
    project.build = "make demo";
    project.version = "1";
    project.package.id = "org.example.demo";
    project.package.name = "Demo";
    project.package.version = "1.0.0.0";
    project.package.kind = "app";
    project.package.description = "demo";
    return project;
}

std::string readTextFile(const std::filesystem::path &path)
{
    std::ifstream input(path);
    return { std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
}

using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

using NewTaskPtr = std::unique_ptr<new_upload_task_id_200_response_t,
                                   decltype(&new_upload_task_id_200_response_free)>;
using SignInPtr = std::unique_ptr<sign_in_200_response_t, decltype(&sign_in_200_response_free)>;

class BuilderPushRepoMock : public linglong::repo::OSTreeRepo
{
public:
    explicit BuilderPushRepoMock(const std::filesystem::path &path)
        : linglong::repo::OSTreeRepo(path)
    {
    }

    using OSTreeRepo::createNew;

    MOCK_METHOD(linglong::utils::error::Result<linglong::package::LayerDir>,
                getLayerDir,
                (const linglong::package::Reference &ref, const std::string &module),
                (override, const, noexcept));
    MOCK_METHOD(std::unique_ptr<linglong::repo::ClientAPIWrapper>,
                createClientV2,
                (const std::string &url),
                (override, const));
};

class BuilderPushClientMock : public linglong::repo::ClientAPIWrapper
{
public:
    BuilderPushClientMock(apiClient_t *client)
        : linglong::repo::ClientAPIWrapper(client)
    {
    }

    MOCK_METHOD(SignInPtr, signIn, (request_auth_t * req), (override));
    MOCK_METHOD(NewTaskPtr,
                newUploadTaskID,
                (char *token, schema_new_upload_task_req_t *req),
                (override));
};

linglong::api::types::v1::RepoConfigV2 makeBuilderPushRepoConfig()
{
    return linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = {
            linglong::api::types::v1::Repo{ .alias = "corp",
                                             .name = "company",
                                             .priority = 100,
                                             .url = "https://example.com/company" },
            linglong::api::types::v1::Repo{ .alias = std::nullopt,
                                             .name = "stable",
                                             .priority = 0,
                                             .url = "https://example.com/stable" },
        },
        .version = 2,
    };
}

linglong::utils::error::Result<linglong::package::LayerDir>
makeLayerResult(const std::filesystem::path &path)
{
    return linglong::package::LayerDir{ path };
}

void expectPushToUrl(BuilderPushRepoMock &mockRepo,
                     const std::string &expectedUrl,
                     std::string &receivedRepoName)
{
    auto *client = new BuilderPushClientMock(
      apiClient_create_with_base_path("http://localhost", nullptr, nullptr));
    EXPECT_CALL(*client, signIn(_))
      .WillOnce(
        Return(SignInPtr{ sign_in_200_response_create(200,
                                                      response_sign_in_create(strdup("token")),
                                                      nullptr,
                                                      nullptr),
                          &sign_in_200_response_free }));
    EXPECT_CALL(*client, newUploadTaskID(_, _))
      .WillOnce(Invoke([&receivedRepoName](char *, schema_new_upload_task_req_t *req) {
          receivedRepoName = req->repo_name == nullptr ? "" : req->repo_name;
          return NewTaskPtr{ nullptr, &new_upload_task_id_200_response_free };
      }));
    EXPECT_CALL(mockRepo, createClientV2(expectedUrl))
      .WillOnce(Return(std::unique_ptr<linglong::repo::ClientAPIWrapper>(client)));
}

} // namespace

TEST(LinglongBuilder, ExportUABRejectsMissingProjectWithoutRef)
{
    TempDir workingDir;
    linglong::builder::BuilderMock builder(workingDir.path());

    auto result = builder.exportUAB({});
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(),
                ::testing::HasSubstr("not under project and --ref is not specified"));
}

TEST(LinglongBuilder, ExportLayerRejectsProjectWithoutImportedModules)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.exportLayer({});
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("no "));
}

TEST(LinglongBuilder, RuntimeCheckSkipsNonAppProject)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.runtimeCheck();
    EXPECT_TRUE(result) << result.error().message();
}

TEST(LinglongBuilder, BuildRejectsLockedBuildWithSkipFetchSource)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.setBuildOptions({ .skipFetchSource = true, .locked = true });

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, BuildRejectsAppWithoutCommand)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, BuildRejectsDeprecatedInstallFile)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.command = std::vector<std::string>{ "/usr/bin/demo" };
    std::ofstream(workingDir.path() / (project.package.id + ".install")) << "install";
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, BuildRejectsInvalidProjectVersion)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.version = "not-a-version";
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, BuildRejectsLockedBuildWithoutLockFile)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "extension";
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());
    builder.setBuildOptions({ .locked = true });

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, PushRejectsBuilderWithoutProject)
{
    TempDir workingDir;
    linglong::builder::BuilderMock builder(workingDir.path());

    auto result = builder.push("binary");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("not under project"));
}

TEST(LinglongBuilder, PushRequiresRepoNameWhenRepoUrlIsGiven)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.push("binary", "https://example.com/repo");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("--repo-name is required"));
}

TEST(LinglongBuilder, PushRejectsUnknownRepoName)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    linglong::builder::BuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.push("binary", "", "missing-repo");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("is not found in repo config"));
}

TEST(LinglongBuilder, PushResolvesAliasAndPassesCanonicalRepoName)
{
    TempDir workingDir;
    TempDir repoDir;
    BuilderPushRepoMock mockRepo(repoDir.path());
    ASSERT_TRUE(mockRepo.createNew(makeBuilderPushRepoConfig()));
    auto project = makeProjectForBuilderBehavior();
    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    linglong::runtime::ContainerBuilder containerBuilder(**ociCLI);
    linglong::api::types::v1::BuilderConfig cfg{ .repo = "", .version = 1 };
    linglong::builder::Builder builder(std::move(project),
                                       workingDir.path(),
                                       mockRepo,
                                       containerBuilder,
                                       cfg);

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).WillOnce(Invoke([&workingDir]() {
        return makeLayerResult(workingDir.path());
    }));
    std::string receivedRepoName;
    expectPushToUrl(mockRepo, "https://example.com/company", receivedRepoName);

    auto result = builder.push("binary", "", "corp");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("create task error"));
    EXPECT_EQ(receivedRepoName, "company");
}

TEST(LinglongBuilder, PushResolvesUnaliasedRepoByName)
{
    TempDir workingDir;
    TempDir repoDir;
    BuilderPushRepoMock mockRepo(repoDir.path());
    ASSERT_TRUE(mockRepo.createNew(makeBuilderPushRepoConfig()));
    auto project = makeProjectForBuilderBehavior();
    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    linglong::runtime::ContainerBuilder containerBuilder(**ociCLI);
    linglong::api::types::v1::BuilderConfig cfg{ .repo = "", .version = 1 };
    linglong::builder::Builder builder(std::move(project),
                                       workingDir.path(),
                                       mockRepo,
                                       containerBuilder,
                                       cfg);

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).WillOnce(Invoke([&workingDir]() {
        return makeLayerResult(workingDir.path());
    }));
    std::string receivedRepoName;
    expectPushToUrl(mockRepo, "https://example.com/stable", receivedRepoName);

    auto result = builder.push("binary", "", "stable");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("create task error"));
    EXPECT_EQ(receivedRepoName, "stable");
}

TEST(LinglongBuilder, PushRejectsCanonicalNameWhenRepoHasAlias)
{
    TempDir workingDir;
    TempDir repoDir;
    BuilderPushRepoMock mockRepo(repoDir.path());
    ASSERT_TRUE(mockRepo.createNew(makeBuilderPushRepoConfig()));
    auto project = makeProjectForBuilderBehavior();
    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    linglong::runtime::ContainerBuilder containerBuilder(**ociCLI);
    linglong::api::types::v1::BuilderConfig cfg{ .repo = "", .version = 1 };
    linglong::builder::Builder builder(std::move(project),
                                       workingDir.path(),
                                       mockRepo,
                                       containerBuilder,
                                       cfg);

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).Times(0);
    EXPECT_CALL(mockRepo, createClientV2(_)).Times(0);

    auto result = builder.push("binary", "", "company");
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("is not found in repo config"));
}

TEST(LinglongBuilder, PushWithExplicitRepoUrlSkipsConfigLookup)
{
    TempDir workingDir;
    TempDir repoDir;
    BuilderPushRepoMock mockRepo(repoDir.path());
    ASSERT_TRUE(mockRepo.createNew(makeBuilderPushRepoConfig()));
    auto project = makeProjectForBuilderBehavior();
    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    linglong::runtime::ContainerBuilder containerBuilder(**ociCLI);
    linglong::api::types::v1::BuilderConfig cfg{ .repo = "", .version = 1 };
    linglong::builder::Builder builder(std::move(project),
                                       workingDir.path(),
                                       mockRepo,
                                       containerBuilder,
                                       cfg);

    EXPECT_CALL(mockRepo, getLayerDir(_, "binary")).Times(2).WillRepeatedly(Invoke([&workingDir]() {
        return makeLayerResult(workingDir.path());
    }));

    {
        std::string receivedRepoName;
        expectPushToUrl(mockRepo, "https://override.example.com/repo", receivedRepoName);

        auto result = builder.push("binary", "https://override.example.com/repo", "corp");
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("create task error"));
        EXPECT_EQ(receivedRepoName, "corp");
    }

    {
        std::string receivedRepoName;
        expectPushToUrl(mockRepo, "https://override.example.com/repo", receivedRepoName);

        auto result = builder.push("binary", "https://override.example.com/repo", "unconfigured");
        ASSERT_FALSE(result);
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("create task error"));
        EXPECT_EQ(receivedRepoName, "unconfigured");
    }
}

TEST(LinglongBuilder, ExtractLayerRejectsMissingFile)
{
    TempDir workingDir;
    auto result = linglong::builder::Builder::extractLayer(
      QString::fromStdString((workingDir.path() / "missing.layer").string()),
      QString::fromStdString((workingDir.path() / "out").string()));
    EXPECT_FALSE(result);
}

TEST(LinglongBuilder, ImportLayerRejectsMissingPath)
{
    TempDir workingDir;
    auto repoRoot = workingDir.path() / "repo";
    ASSERT_TRUE(std::filesystem::create_directories(repoRoot));
    auto created = linglong::repo::OSTreeRepo::loadOrCreate(
      repoRoot,
      linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .url = "file:///nonexistent" } },
        .version = 2,
      });
    ASSERT_TRUE(created.has_value()) << created.error().message();
    auto repo = std::move(*created);

    auto result =
      linglong::builder::Builder::importFromFile(*repo, workingDir.path() / "does-not-exist");
    EXPECT_FALSE(result);
}

TEST(LinglongBuilder, ImportLayerRejectsDirectoryWithoutInfo)
{
    TempDir workingDir;
    auto repoRoot = workingDir.path() / "repo";
    ASSERT_TRUE(std::filesystem::create_directories(repoRoot));
    auto created = linglong::repo::OSTreeRepo::loadOrCreate(
      repoRoot,
      linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .url = "file:///nonexistent" } },
        .version = 2,
      });
    ASSERT_TRUE(created.has_value()) << created.error().message();
    auto repo = std::move(*created);

    auto layerDir = workingDir.path() / "layer-no-info";
    ASSERT_TRUE(std::filesystem::create_directories(layerDir / "files"));
    std::ofstream(layerDir / "files" / "payload") << "content";

    auto result = linglong::builder::Builder::importFromFile(*repo, layerDir);
    EXPECT_FALSE(result);
}

TEST(LinglongBuilder, ImportLayerImportsValidDirectory)
{
    TempDir workingDir;
    auto repoRoot = workingDir.path() / "repo";
    ASSERT_TRUE(std::filesystem::create_directories(repoRoot));
    auto created = linglong::repo::OSTreeRepo::loadOrCreate(
      repoRoot,
      linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .url = "file:///nonexistent" } },
        .version = 2,
      });
    ASSERT_TRUE(created.has_value()) << created.error().message();
    auto repo = std::move(*created);

    auto layerDir = workingDir.path() / "layer";
    ASSERT_TRUE(std::filesystem::create_directories(layerDir / "files"));
    std::ofstream(layerDir / "files" / "payload") << "content";

    linglong::api::types::v1::PackageInfoV2 info{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "org.example.imported",
        .kind = "app",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    std::ofstream(layerDir / "info.json") << nlohmann::json(info).dump();

    auto result = linglong::builder::Builder::importFromFile(*repo, layerDir);
    ASSERT_TRUE(result) << result.error().message();

    auto ref = linglong::package::Reference::parse("main:org.example.imported/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value());
    auto resolved = repo->getLayerDir(*ref, "binary");
    ASSERT_TRUE(resolved.has_value()) << resolved.error().message();
}

namespace {

using namespace linglong;

api::types::v1::PackageInfoV2 makeUabLayerInfo(const std::string &module,
                                               const std::string &id = "org.example.uabimport",
                                               const std::string &version = "1.0.0.0")
{
    return api::types::v1::PackageInfoV2{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = id,
        .kind = "app",
        .packageInfoV2Module = module,
        .version = version,
    };
}

void writeUabLayerDir(const std::filesystem::path &bundleDir,
                      const api::types::v1::PackageInfoV2 &info,
                      const std::string &payload)
{
    auto layerDir = bundleDir / "layers" / info.id / info.packageInfoV2Module;
    std::filesystem::create_directories(layerDir / "files");
    std::ofstream{ layerDir / "files" / "payload" } << payload;
    std::ofstream{ layerDir / "info.json" } << nlohmann::json(info).dump();
}

std::string sha256OfFile(const std::filesystem::path &path)
{
    QFile file{ QString::fromStdString(path.string()) };
    if (!file.open(QIODevice::ReadOnly | QIODevice::ExistingOnly)) {
        return {};
    }

    QCryptographicHash cryptor{ QCryptographicHash::Sha256 };
    if (!cryptor.addData(&file)) {
        return {};
    }
    return cryptor.result().toHex().toStdString();
}

api::types::v1::UabMetaInfo makeUabMeta(const std::vector<api::types::v1::UabLayer> &layers)
{
    api::types::v1::UabMetaInfo meta;
    meta.uuid = "00000000-0000-0000-0000-000000000000";
    meta.version = api::types::v1::Version::The1;
    meta.sections.bundle = "linglong.bundle";
    meta.layers = layers;
    return meta;
}

utils::error::Result<void> buildTestUab(const std::filesystem::path &output,
                                        const std::filesystem::path &workDir,
                                        const std::filesystem::path &bundleDir,
                                        const api::types::v1::UabMetaInfo &metaInput)
{
    LINGLONG_TRACE("build test uab");

    const auto suffix = output.filename().string();
    const auto bundleImage = workDir / ("bundle-" + suffix + ".erofs");
    auto mkfs = utils::Cmd("mkfs.erofs").exec({ bundleImage.string(), bundleDir.string() });
    if (!mkfs) {
        return LINGLONG_ERR(mkfs);
    }

    auto meta = metaInput;
    meta.digest = sha256OfFile(bundleImage);

    const auto metaFile = workDir / ("meta-" + suffix + ".json");
    std::ofstream{ metaFile } << nlohmann::json(meta).dump();

    std::filesystem::copy_file("/proc/self/exe",
                               output,
                               std::filesystem::copy_options::overwrite_existing);
    auto elf = package::ElfHandler::create(output);
    if (!elf) {
        return LINGLONG_ERR(elf);
    }
    if (auto ret = (*elf)->addSection("linglong.bundle", bundleImage); !ret) {
        return LINGLONG_ERR(ret);
    }
    if (auto ret = (*elf)->addSection("linglong.meta", metaFile); !ret) {
        return LINGLONG_ERR(ret);
    }

    const auto metaDigest = sha256OfFile(metaFile);
    if (auto ret = (*elf)->writeSectionData(std::string{ common::uab::signatureSection },
                                            common::uab::digestOffset,
                                            metaDigest.data(),
                                            metaDigest.size());
        !ret) {
        return LINGLONG_ERR(ret);
    }

    return LINGLONG_OK;
}

std::unique_ptr<linglong::repo::OSTreeRepo> createUabTestRepo(const std::filesystem::path &repoRoot)
{
    std::filesystem::create_directories(repoRoot);
    auto created = linglong::repo::OSTreeRepo::loadOrCreate(
      repoRoot,
      linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .url = "file:///nonexistent" } },
        .version = 2,
      });
    if (!created) {
        throw std::runtime_error(created.error().message());
    }
    return std::move(*created);
}

std::string uabUnpackSkipReason()
{
    static const std::string reason = []() -> std::string {
        if (!utils::Cmd("erofsfuse").exists()) {
            return utils::Cmd("fsck.erofs").exists()
              ? std::string{}
              : std::string{ "erofsfuse and fsck.erofs are not available" };
        }
        if (!std::filesystem::exists("/dev/fuse")) {
            return "fuse device is not available";
        }

        TempDir probeDir("linglong-uab-fuse-probe-");
        const auto sourceDir = probeDir.path() / "source";
        const auto image = probeDir.path() / "probe.erofs";
        const auto mountPoint = probeDir.path() / "mnt";
        std::filesystem::create_directories(sourceDir);
        std::filesystem::create_directories(mountPoint);
        std::ofstream{ sourceDir / "probe" } << "probe";

        auto imageCreated = utils::Cmd("mkfs.erofs").exec({ image.string(), sourceDir.string() });
        if (!imageCreated) {
            return "mkfs.erofs is not available";
        }

        auto mounted = utils::Cmd("erofsfuse").exec({ image.string(), mountPoint.string() });
        if (!mounted) {
            return "fuse mounts are not permitted";
        }

        // erofsfuse daemonizes and exits successfully even when the mount itself fails.
        bool mountReady = false;
        for (int attempt = 0; !mountReady && attempt < 20; ++attempt) {
            mountReady = std::filesystem::exists(mountPoint / "probe");
            if (!mountReady) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        }

        if (!utils::Cmd("fusermount3").exec({ "-z", "-u", mountPoint.string() })) {
            utils::Cmd("fusermount").exec({ "-z", "-u", mountPoint.string() });
        }

        return mountReady ? std::string{} : std::string{ "fuse mount did not become readable" };
    }();
    return reason;
}

std::size_t localLayerCount(const linglong::repo::OSTreeRepo &repo)
{
    return repo.queryLayers(linglong::repo::LayerQuery::all()).size();
}

TEST(LinglongBuilder, ImportUABRejectsMissingPath)
{
    TempDir workingDir;
    auto repo = createUabTestRepo(workingDir.path() / "repo");

    auto missing =
      linglong::builder::Builder::importFromFile(*repo, workingDir.path() / "does-not-exist.uab");
    EXPECT_FALSE(missing);

    const auto nonElf = workingDir.path() / "not-elf.uab";
    std::ofstream{ nonElf } << "not an elf file";
    auto invalid = linglong::builder::Builder::importFromFile(*repo, nonElf);
    ASSERT_FALSE(invalid);
    EXPECT_THAT(invalid.error().message(), ::testing::HasSubstr("unsupported file format"));

    EXPECT_EQ(localLayerCount(*repo), 0U);
}

TEST(LinglongBuilder, ImportUABRejectsMalformedUab)
{
    TempDir workingDir;
    auto repo = createUabTestRepo(workingDir.path() / "repo");

    for (const auto *name : { "plain.uab", "plain.layer" }) {
        const auto plainElf = workingDir.path() / name;
        std::filesystem::copy_file("/proc/self/exe", plainElf);

        auto result = linglong::builder::Builder::importFromFile(*repo, plainElf);
        ASSERT_FALSE(result) << name;
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("not a valid distribution UAB"))
          << name;
        EXPECT_EQ(localLayerCount(*repo), 0U) << name;
    }
}

TEST(LinglongBuilder, ImportUABRejectsTamperedMetaOrBundle)
{
    TempDir workingDir;
    auto binary = makeUabLayerInfo("binary");
    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    auto meta = makeUabMeta({ api::types::v1::UabLayer{ .info = binary, .minified = false } });

    const auto validUab = workingDir.path() / "valid.uab";
    auto built = buildTestUab(validUab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto expectRejected = [&](const std::string &name,
                              const std::string &section,
                              std::size_t offset,
                              const std::string &bytes) {
        const auto tampered = workingDir.path() / name;
        std::filesystem::copy_file(validUab,
                                   tampered,
                                   std::filesystem::copy_options::overwrite_existing);
        auto elf = package::ElfHandler::create(tampered);
        ASSERT_TRUE(elf.has_value()) << elf.error().message();
        auto written = (*elf)->writeSectionData(section, offset, bytes.data(), bytes.size());
        ASSERT_TRUE(written) << written.error().message();

        auto result = linglong::builder::Builder::importFromFile(*repo, tampered);
        ASSERT_FALSE(result) << name;
        EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to verify uab file"))
          << name;
        EXPECT_EQ(localLayerCount(*repo), 0U) << name;
    };

    expectRejected("tampered-meta", "linglong.meta", 0, "!");
    expectRejected("tampered-bundle.layer", "linglong.bundle", 0, "!");
    expectRejected("tampered-signature.uab",
                   std::string{ common::uab::signatureSection },
                   common::uab::digestOffset,
                   std::string(common::uab::digestSize, '0'));
}

TEST(LinglongBuilder, ImportUABRejectsExecutableUabx)
{
    TempDir workingDir;
    auto binary = makeUabLayerInfo("binary");
    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    auto meta = makeUabMeta({ api::types::v1::UabLayer{ .info = binary, .minified = false } });
    meta.onlyApp = true;

    const auto uab = workingDir.path() / "exec";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("UABX"));
    EXPECT_EQ(localLayerCount(*repo), 0U);
}

TEST(LinglongBuilder, ImportUABRejectsInvalidLayerMetadata)
{
    TempDir workingDir;
    auto repo = createUabTestRepo(workingDir.path() / "repo");

    auto expectRejected =
      [&](const std::string &name,
          const std::vector<api::types::v1::UabLayer> &layers,
          const std::function<void(const std::filesystem::path &)> &mutate = {}) {
          const auto bundleDir = workingDir.path() / ("bundle-" + name);
          if (layers.empty()) {
              std::filesystem::create_directories(bundleDir);
              std::ofstream{ bundleDir / "placeholder" } << "placeholder";
          } else {
              for (const auto &layer : layers) {
                  writeUabLayerDir(bundleDir,
                                   layer.info,
                                   layer.info.packageInfoV2Module + "-payload");
              }
          }
          if (mutate) {
              mutate(bundleDir);
          }

          auto meta = makeUabMeta(layers);
          const auto uab = workingDir.path() / name;
          auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
          ASSERT_TRUE(built) << name << ": " << built.error().message();

          auto result = linglong::builder::Builder::importFromFile(*repo, uab);
          EXPECT_FALSE(result) << name;
          EXPECT_EQ(localLayerCount(*repo), 0U) << name;
      };

    auto layer = [](const api::types::v1::PackageInfoV2 &info, bool minified = false) {
        return api::types::v1::UabLayer{ .info = info, .minified = minified };
    };

    expectRejected("empty-layers", {});

    {
        auto info = makeUabLayerInfo("binary");
        expectRejected("minified", { layer(info, true) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("develop", "org.example.other");
        expectRejected("cross-id", { layer(binary), layer(other) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("develop");
        other.version = "1.0.0.1";
        expectRejected("cross-version", { layer(binary), layer(other) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("develop");
        other.channel = "stable";
        expectRejected("cross-channel", { layer(binary), layer(other) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("develop");
        other.arch = { "arm64" };
        expectRejected("cross-arch", { layer(binary), layer(other) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("develop");
        other.kind = "runtime";
        expectRejected("cross-kind", { layer(binary), layer(other) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto duplicate = makeUabLayerInfo("binary");
        expectRejected("duplicate-module", { layer(binary), layer(duplicate) });
    }

    {
        auto binary = makeUabLayerInfo("binary");
        auto other = makeUabLayerInfo("runtime");
        expectRejected("binary-and-runtime", { layer(binary), layer(other) });
    }

    {
        auto info = makeUabLayerInfo("binary", "invalidid");
        expectRejected("invalid-id", { layer(info) });
    }

    {
        auto info = makeUabLayerInfo("bad/module");
        expectRejected("invalid-module", { layer(info) });
    }

    {
        auto info = makeUabLayerInfo("binary");
        info.kind.clear();
        expectRejected("empty-kind", { layer(info) });
    }

    {
        auto info = makeUabLayerInfo("binary");
        info.arch = { "x86_64", "arm64" };
        expectRejected("multiple-arch", { layer(info) });
    }

    {
        auto info = makeUabLayerInfo("binary");
        info.arch.clear();
        expectRejected("empty-arch", { layer(info) });
    }

    {
        auto info = makeUabLayerInfo("binary");
        expectRejected("missing-layer-dir",
                       { layer(info) },
                       [&](const std::filesystem::path &bundleDir) {
                           std::filesystem::remove_all(bundleDir / "layers" / info.id
                                                       / info.packageInfoV2Module);
                           std::ofstream{ bundleDir / "placeholder" } << "placeholder";
                       });
    }
}

TEST(LinglongBuilder, ImportUABRejectsOuterInnerMetadataMismatch)
{
    if (const auto reason = uabUnpackSkipReason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }

    TempDir workingDir;
    auto outer = makeUabLayerInfo("binary");
    auto inner = outer;
    inner.version = "1.0.0.1";

    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, inner, "binary-payload");
    auto meta = makeUabMeta({ api::types::v1::UabLayer{ .info = outer, .minified = false } });

    const auto uab = workingDir.path() / "mismatch.layer";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("metadata"));
    EXPECT_EQ(localLayerCount(*repo), 0U);
}

TEST(LinglongBuilder, ImportUABImportsAllDistributionLayers)
{
    if (const auto reason = uabUnpackSkipReason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }

    TempDir workingDir;
    auto binary = makeUabLayerInfo("binary");
    auto develop = makeUabLayerInfo("develop");

    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    writeUabLayerDir(bundleDir, develop, "develop-payload");
    auto meta = makeUabMeta({
      api::types::v1::UabLayer{ .info = binary, .minified = false },
      api::types::v1::UabLayer{ .info = develop, .minified = false },
    });

    const auto uab = workingDir.path() / "distribution.bin";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_TRUE(result) << result.error().message();

    auto ref = linglong::package::Reference::parse("main:org.example.uabimport/1.0.0.0/x86_64");
    ASSERT_TRUE(ref.has_value());
    auto binaryDir = repo->getLayerDir(*ref, "binary");
    ASSERT_TRUE(binaryDir.has_value()) << binaryDir.error().message();
    EXPECT_TRUE(std::filesystem::exists(binaryDir->path() / "files" / "payload"));
    auto developDir = repo->getLayerDir(*ref, "develop");
    ASSERT_TRUE(developDir.has_value()) << developDir.error().message();
    EXPECT_TRUE(std::filesystem::exists(developDir->path() / "files" / "payload"));

    auto items = repo->queryLayers(linglong::repo::LayerQuery::available().reference(*ref));
    EXPECT_EQ(items.size(), 2U);
}

TEST(LinglongBuilder, ImportUABRejectsExistingRefModule)
{
    TempDir workingDir;
    auto repo = createUabTestRepo(workingDir.path() / "repo");

    auto binary = makeUabLayerInfo("binary");
    const auto binaryLayer = workingDir.path() / "existing-binary";
    std::filesystem::create_directories(binaryLayer / "files");
    std::ofstream{ binaryLayer / "files" / "payload" } << "existing";
    std::ofstream{ binaryLayer / "info.json" } << nlohmann::json(binary).dump();
    auto imported = linglong::builder::Builder::importFromFile(*repo, binaryLayer);
    ASSERT_TRUE(imported) << imported.error().message();

    auto ref = linglong::package::Reference::parse("main:org.example.uabimport/1.0.0.0/x86_64");
    ASSERT_TRUE(ref.has_value());
    auto before =
      repo->queryLayers(linglong::repo::LayerQuery::available().reference(*ref).module("binary"));
    ASSERT_EQ(before.size(), 1U);

    auto develop = makeUabLayerInfo("develop");
    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    writeUabLayerDir(bundleDir, develop, "develop-payload");
    auto meta = makeUabMeta({
      api::types::v1::UabLayer{ .info = binary, .minified = false },
      api::types::v1::UabLayer{ .info = develop, .minified = false },
    });

    const auto uab = workingDir.path() / "existing.uab";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("ll-builder remove"));

    EXPECT_FALSE(repo->getLayerDir(*ref, "develop").has_value());

    auto after =
      repo->queryLayers(linglong::repo::LayerQuery::available().reference(*ref).module("binary"));
    ASSERT_EQ(after.size(), 1U);
    EXPECT_EQ(after.front().commit, before.front().commit);
    EXPECT_EQ(localLayerCount(*repo), 1U);
}

TEST(LinglongBuilder, ImportUABRollsBackOnMidImportFailure)
{
    if (const auto reason = uabUnpackSkipReason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }

    TempDir workingDir;
    auto binary = makeUabLayerInfo("binary");
    auto develop = makeUabLayerInfo("develop");
    auto innerDevelop = develop;
    innerDevelop.version = "1.0.0.1";

    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    writeUabLayerDir(bundleDir, innerDevelop, "develop-payload");
    auto meta = makeUabMeta({
      api::types::v1::UabLayer{ .info = binary, .minified = false },
      api::types::v1::UabLayer{ .info = develop, .minified = false },
    });

    const auto uab = workingDir.path() / "rollback.uab";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_FALSE(result);

    auto ref = linglong::package::Reference::parse("main:org.example.uabimport/1.0.0.0/x86_64");
    ASSERT_TRUE(ref.has_value());
    EXPECT_FALSE(repo->getLayerDir(*ref, "binary").has_value());
    EXPECT_FALSE(repo->getLayerDir(*ref, "develop").has_value());
    EXPECT_EQ(localLayerCount(*repo), 0U);
}

TEST(LinglongBuilder, ImportUABIgnoresSignData)
{
    if (const auto reason = uabUnpackSkipReason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }

    TempDir workingDir;
    auto binary = makeUabLayerInfo("binary");
    const auto bundleDir = workingDir.path() / "bundle";
    writeUabLayerDir(bundleDir, binary, "binary-payload");
    auto meta = makeUabMeta({ api::types::v1::UabLayer{ .info = binary, .minified = false } });

    const auto uab = workingDir.path() / "signed";
    auto built = buildTestUab(uab, workingDir.path(), bundleDir, meta);
    ASSERT_TRUE(built) << built.error().message();

    const auto signSource = workingDir.path() / "sign-source";
    std::filesystem::create_directories(signSource);
    std::ofstream{ signSource / "hello" } << "Hello, Sign!";
    const auto signTar = workingDir.path() / "sign.tar";
    auto tar =
      linglong::utils::Cmd("tar").exec({ "-cf", signTar.string(), "-C", signSource.string(), "." });
    ASSERT_TRUE(tar) << tar.error().message();

    auto elf = package::ElfHandler::create(uab);
    ASSERT_TRUE(elf.has_value()) << elf.error().message();
    auto added = (*elf)->addSection("linglong.bundle.sign", signTar);
    ASSERT_TRUE(added) << added.error().message();

    auto repo = createUabTestRepo(workingDir.path() / "repo");
    auto result = linglong::builder::Builder::importFromFile(*repo, uab);
    ASSERT_TRUE(result) << result.error().message();

    auto ref = linglong::package::Reference::parse("main:org.example.uabimport/1.0.0.0/x86_64");
    ASSERT_TRUE(ref.has_value());
    auto layerDir = repo->getLayerDir(*ref, "binary");
    ASSERT_TRUE(layerDir.has_value()) << layerDir.error().message();
    EXPECT_TRUE(std::filesystem::exists(layerDir->path() / "files" / "payload"));
    EXPECT_FALSE(std::filesystem::exists(layerDir->path() / "entries" / "share"
                                         / "deepin-elf-verify" / ".elfsign"));
    EXPECT_EQ(localLayerCount(*repo), 1U);
}

TEST(LinglongBuilder, ImportKeepsLayerContentRegardlessOfExtension)
{
    if (const auto reason = uabUnpackSkipReason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }

    TempDir workingDir;
    const auto sourceDir = workingDir.path() / "layer-source";
    ASSERT_TRUE(std::filesystem::create_directories(sourceDir / "files"));
    std::ofstream{ sourceDir / "files" / "payload" } << "layer-content-payload";
    const auto info = makeUabLayerInfo("binary", "org.example.layercontent", "1.0.0.0");
    std::ofstream{ sourceDir / "info.json" } << nlohmann::json(info).dump();

    package::LayerPackager packager;
    packager.setCompressor("lz4");
    const auto packed = workingDir.path() / "packed.layer";
    auto packedFile =
      packager.pack(package::LayerDir(sourceDir), QString::fromStdString(packed.string()));
    ASSERT_TRUE(packedFile) << packedFile.error().message();

    for (const auto *name : { "layer-content.uab", "layer-content" }) {
        const auto copied = workingDir.path() / name;
        std::filesystem::copy_file(packed,
                                   copied,
                                   std::filesystem::copy_options::overwrite_existing);

        auto repo = createUabTestRepo(workingDir.path() / ("repo-" + std::string{ name }));
        auto result = linglong::builder::Builder::importFromFile(*repo, copied);
        ASSERT_TRUE(result) << name << ": " << result.error().message();

        auto ref =
          linglong::package::Reference::parse("main:org.example.layercontent/1.0.0.0/x86_64");
        ASSERT_TRUE(ref.has_value());
        auto layerDir = repo->getLayerDir(*ref, "binary");
        ASSERT_TRUE(layerDir.has_value()) << layerDir.error().message();
        EXPECT_TRUE(std::filesystem::exists(layerDir->path() / "files" / "payload")) << name;
    }
}

} // namespace

TEST(LinglongBuilder, ProcessProjectLockGenerateAndUpdateFetchGitSourceAndRecordLocalBase)
{
    TempDir workingDir;
    const auto repoRoot = workingDir.path() / "repo";
    ASSERT_TRUE(std::filesystem::create_directories(repoRoot));
    auto created =
      linglong::repo::OSTreeRepo::loadOrCreate(repoRoot,
                                               linglong::api::types::v1::RepoConfigV2{
                                                 .defaultRepo = "stable",
                                                 .repos = { linglong::api::types::v1::Repo{
                                                   .name = "stable",
                                                   .url = "file:///nonexistent",
                                                 } },
                                                 .version = 2,
                                               });
    ASSERT_TRUE(created.has_value()) << created.error().message();
    auto repo = std::move(*created);

    const auto baseDir = workingDir.path() / "base-layer";
    ASSERT_TRUE(std::filesystem::create_directories(baseDir / "files"));
    std::ofstream(baseDir / "files" / "libbase.so") << "base payload";
    linglong::api::types::v1::PackageInfoV2 baseInfo{
        .arch = std::vector<std::string>{ "x86_64" },
        .channel = "main",
        .id = "org.example.base",
        .kind = "runtime",
        .packageInfoV2Module = "binary",
        .version = "1.0.0",
    };
    std::ofstream(baseDir / "info.json") << nlohmann::json(baseInfo).dump();
    auto imported = linglong::builder::Builder::importFromFile(*repo, baseDir);
    ASSERT_TRUE(imported) << imported.error().message();

    const auto sourceDir = workingDir.path() / "source";
    ASSERT_TRUE(std::filesystem::create_directories(sourceDir));
    std::ofstream(sourceDir / "hello.txt") << "hello from git";
    linglong::utils::Cmd git("git");
    if (!git.exists()) {
        GTEST_SKIP() << "git is not available";
    }
    ASSERT_TRUE(git.exec({ "-C", sourceDir.string(), "init", "-q" })) << "git init failed";
    ASSERT_TRUE(git.exec({ "-C",
                           sourceDir.string(),
                           "-c",
                           "user.name=linglong-test",
                           "-c",
                           "user.email=linglong-test@example.com",
                           "add",
                           "." }));
    ASSERT_TRUE(git.exec({ "-C",
                           sourceDir.string(),
                           "-c",
                           "user.name=linglong-test",
                           "-c",
                           "user.email=linglong-test@example.com",
                           "commit",
                           "-qm",
                           "initial" }));
    auto commit = git.exec({ "-C", sourceDir.string(), "rev-parse", "HEAD" });
    ASSERT_TRUE(commit) << commit.error().message();
    auto commitId = *commit;
    while (!commitId.empty() && (commitId.back() == '\n' || commitId.back() == '\r')) {
        commitId.pop_back();
    }
    ASSERT_FALSE(commitId.empty());

    linglong::api::types::v1::BuilderProject project;
    project.build = "true";
    project.command = std::vector<std::string>{ "/bin/true" };
    project.version = "1";
    project.package.id = "org.example.lock";
    project.package.name = "Lock";
    project.package.version = "1.0.0";
    project.package.kind = "app";
    project.package.description = "lock generation";
    project.base = "main:org.example.base/1.0.0/x86_64";
    project.sources = std::vector<linglong::api::types::v1::BuilderProjectSource>{
        linglong::api::types::v1::BuilderProjectSource{
          .commit = commitId,
          .kind = "git",
          .name = "source",
          .url = sourceDir.string(),
        },
    };

    auto ociCLI = ocppi::cli::crun::Crun::New("/bin/false");
    ASSERT_TRUE(ociCLI);
    linglong::runtime::ContainerBuilder containerBuilder(**ociCLI);
    linglong::api::types::v1::BuilderConfig cfg{ .repo = "", .version = 1 };
    linglong::builder::Builder builder(std::move(project),
                                       workingDir.path(),
                                       *repo,
                                       containerBuilder,
                                       cfg);
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setBuildOptions(linglong::builder::BuilderBuildOptions{ .skipPullDepend = true });

    auto generated = builder.processProjectLock(linglong::builder::ProjectLockMode::Generate);
    ASSERT_TRUE(generated) << generated.error().message();

    const auto lockPath = workingDir.path() / "linglong.lock";
    ASSERT_TRUE(std::filesystem::exists(lockPath));
    std::ifstream lockInput(lockPath);
    const std::string lockContent{ std::istreambuf_iterator<char>(lockInput),
                                   std::istreambuf_iterator<char>() };
    EXPECT_NE(lockContent.find("org.example.base"), std::string::npos);
    EXPECT_NE(lockContent.find(commitId), std::string::npos);

    auto updated = builder.processProjectLock(linglong::builder::ProjectLockMode::Update);
    EXPECT_TRUE(updated) << updated.error().message();
}

namespace linglong::test {

int runBuilderHelper(const std::vector<std::string> &arguments)
{
    using namespace linglong::builder;
    utils::EnvironmentVariableGuard backtrace("LINYAPS_BACKTRACE", "1");
    const auto expectConflict = [](const auto &result) {
        if (result) {
            std::cerr << "operation succeeded while the project was locked\n";
            return false;
        }
        const auto message = result.error().message();
        if (message.find("already in use") == std::string::npos) {
            std::cerr << message << '\n';
            return false;
        }
        return true;
    };

    if ((arguments.size() == 2 || arguments.size() == 3) && arguments[0] == "check-conflict") {
        if (!expectConflict(BuilderDirectoryLayout(arguments[1]).lockProject())) {
            return 1;
        }
        if (arguments.size() == 3) {
            auto independent = BuilderDirectoryLayout(arguments[2]).lockProject();
            if (!independent) {
                std::cerr << independent.error().message() << '\n';
                return 1;
            }
            return independent->isLocked() ? 0 : 1;
        }
        return 0;
    }

    if (arguments.size() == 2 && arguments[0] == "lock-and-exit") {
        auto lock = BuilderDirectoryLayout(arguments[1]).lockProject();
        if (!lock || !lock->isLocked()) {
            std::cerr << "failed to acquire project lock\n";
            return 1;
        }
        // Verify kernel cleanup without running any destructors.
        ::_exit(0);
    }

    if (arguments.size() == 3 && arguments[0] == "yaml-conflict") {
        BuilderMock builder(arguments[1]);
        builder.projectYamlFile = (std::filesystem::path(arguments[2]) / "linglong.yaml").string();
        if (!expectConflict(builder.cleanBuildArtifacts())) {
            return 1;
        }

        // The failed Builder is still alive; it must not retain the first lock.
        auto released = BuilderDirectoryLayout(arguments[1]).lockProject();
        if (!released) {
            std::cerr << released.error().message() << '\n';
            return 1;
        }
        return released->isLocked() ? 0 : 1;
    }

    if (arguments.size() == 4 && arguments[0] == "operation-conflict") {
        BuilderMock builder(api::types::v1::BuilderProject{}, arguments[1]);
        builder.projectYamlFile = arguments[2];
        utils::error::Result<void> result;
        const auto &operation = arguments[3];
        if (operation == "build") {
            result = builder.build();
        } else if (operation == "clean") {
            result = builder.cleanBuildArtifacts();
        } else if (operation == "run") {
            result = builder.run({}, {});
        } else if (operation == "export-uab") {
            result = builder.exportUAB({});
        } else if (operation == "export-layer") {
            result = builder.exportLayer({});
        } else if (operation == "push") {
            result = builder.push("binary");
        } else if (operation == "generate-lock") {
            result = builder.processProjectLock(ProjectLockMode::Generate);
        } else if (operation == "update-lock") {
            result = builder.processProjectLock(ProjectLockMode::Update);
        } else {
            std::cerr << "invalid builder operation\n";
            return 2;
        }
        return expectConflict(result) ? 0 : 1;
    }

    std::cerr << "invalid builder helper arguments\n";
    return 2;
}

} // namespace linglong::test

namespace {

class HelperPathBuilder : public linglong::builder::BuilderMock
{
public:
    using BuilderMock::BuilderMock;

    void setHelperPath(std::filesystem::path path) { helperPath = std::move(path); }

    std::filesystem::path builderHelperPath() const override { return helperPath; }

private:
    std::filesystem::path helperPath;
};

} // namespace

TEST(LinglongBuilder, DefaultBuilderHelperPathMatchesConfiguredHelper)
{
    TempDir workingDir;
    linglong::builder::BuilderMock builder(workingDir.path());

    EXPECT_EQ(builder.builderHelperPath(), std::filesystem::path{ LINGLONG_BUILDER_HELPER });
}

TEST(LinglongBuilder, PrepareReportsMissingOverriddenBuilderHelper)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(workingDir.path() / "missing-helper");

    auto result = builder.buildStagePrepare();

    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("builder helper doesn't exists"));
}

TEST(LinglongBuilder, PrepareUsesOverriddenBuilderHelperPath)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);

    auto result = builder.buildStagePrepare();

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(std::filesystem::exists(workingDir.path() / "linglong"));
}

TEST(LinglongBuilder, EntryScriptUsesOverriddenHelperPath)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);
    ASSERT_TRUE(builder.buildStagePrepare()) << "failed to prepare builder state";

    auto result = builder.generateEntryScript();

    ASSERT_TRUE(result) << result.error().message();
    const auto script = readTextFile(workingDir.path() / "linglong" / "entry.sh");
    const auto expected = std::string{ "#!/bin/bash\n"
                                       "set -e\n"
                                       "\n"
                                       "# This file is generated by `build` in linglong.yaml\n"
                                       "# DO NOT EDIT IT\n"
                                       "\n"
                                       "# enable strip symbols\n"
                                       "export CFLAGS=\"-g $CFLAGS\"\n"
                                       "export CXXFLAGS=\"-g $CXXFLAGS\"\n"
                                       "make demo\n"
                                       "# POST BUILD PROCESS\n" }
      + (helper / "symbols-strip.sh").string() + "\n" + (helper / "compile-schemas.sh").string()
      + "\n";
    EXPECT_EQ(script, expected);
}

TEST(LinglongBuilder, EntryScriptSkipsStripScriptWhenRequested)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);
    builder.setBuildOptions({ .skipStripSymbols = true });
    ASSERT_TRUE(builder.buildStagePrepare()) << "failed to prepare builder state";

    auto result = builder.generateEntryScript();

    ASSERT_TRUE(result) << result.error().message();
    const auto script = readTextFile(workingDir.path() / "linglong" / "entry.sh");
    EXPECT_THAT(script, ::testing::Not(::testing::HasSubstr("symbols-strip.sh")));
    EXPECT_THAT(script, ::testing::HasSubstr((helper / "compile-schemas.sh").string()));
}

TEST(LinglongBuilder, BuildDependsScriptContainsAptPackages)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    project.buildext = linglong::api::types::v1::BuilderProjectBuildEXT{
        .apt =
          linglong::api::types::v1::Apt{
            .buildDepends = std::vector<std::string>{ "cmake", "ninja-build" },
          },
    };
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);
    ASSERT_TRUE(builder.buildStagePrepare()) << "failed to prepare builder state";

    auto result = builder.generateBuildDependsScript();

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(*result);
    const auto script = readTextFile(workingDir.path() / "linglong" / "buildext.sh");
    EXPECT_THAT(script,
                ::testing::HasSubstr("apt -y install --no-install-recommends cmake ninja-build"));
}

TEST(LinglongBuilder, DependsScriptContainsAptPackages)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    project.buildext = linglong::api::types::v1::BuilderProjectBuildEXT{
        .apt =
          linglong::api::types::v1::Apt{
            .depends = std::vector<std::string>{ "libfoo", "libbar" },
          },
    };
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);
    ASSERT_TRUE(builder.buildStagePrepare()) << "failed to prepare builder state";

    auto result = builder.generateDependsScript();

    ASSERT_TRUE(result) << result.error().message();
    EXPECT_TRUE(*result);
    const auto script = readTextFile(workingDir.path() / "linglong" / "buildext.sh");
    EXPECT_THAT(script,
                ::testing::HasSubstr("apt -o APT::Sandbox::User=root -y install "
                                     "--no-install-recommends libfoo libbar"));
}

TEST(LinglongBuilder, DependsScriptsReturnFalseWithoutBuildExtension)
{
    TempDir workingDir;
    const auto helper = workingDir.path() / "helper";
    std::filesystem::create_directories(helper);
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    HelperPathBuilder builder(std::move(project), workingDir.path());
    builder.projectYamlFile = (workingDir.path() / "linglong.yaml").string();
    builder.setHelperPath(helper);
    ASSERT_TRUE(builder.buildStagePrepare()) << "failed to prepare builder state";

    auto buildDepends = builder.generateBuildDependsScript();
    auto depends = builder.generateDependsScript();

    ASSERT_TRUE(buildDepends) << buildDepends.error().message();
    ASSERT_TRUE(depends) << depends.error().message();
    EXPECT_FALSE(*buildDepends);
    EXPECT_FALSE(*depends);
}

namespace {

class MissingHelperBuilderMock : public linglong::builder::BuilderMock
{
public:
    using BuilderMock::BuilderMock;

protected:
    std::filesystem::path builderHelperPath() const override
    {
        return "/nonexistent/linglong/builder/helper";
    }
};

} // namespace

TEST(LinglongBuilder, BuildReportsMissingBuilderHelperForRuntimeProject)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "runtime";
    MissingHelperBuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}

TEST(LinglongBuilder, BuildReportsMissingBuilderHelperForExtensionProject)
{
    TempDir workingDir;
    auto project = makeProjectForBuilderBehavior();
    project.package.kind = "extension";
    MissingHelperBuilderMock builder(std::move(project), workingDir.path());

    auto result = builder.build();
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("stage prepare error"));
}
