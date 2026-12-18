// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../../common/tempdir.h"
#include "linglong/api/types/v1/Generators.hpp"
#include "linglong/cdi/cdi.h"
#include "linglong/cli/cli.h"
#include "linglong/oci-cfg-generators/container_cfg_builder.h"
#include "linglong/package/fuzzy_reference.h"
#include "linglong/repo/ostree_repo.h"
#include "linglong/runtime/cdi_config.h"
#include "linglong/runtime/run_context.h"
#include "linglong/utils/env.h"
#include "linglong/utils/finally/finally.h"
#include "linglong/utils/temporary_directory.h"

#include <QCryptographicHash>
#include <QFile>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

using namespace linglong;
using ::testing::AtLeast;
using ::testing::Return;

namespace {

using RuntimeLayer = linglong::runtime::RuntimeLayer;
using ResolveOptions = linglong::runtime::ResolveOptions;
using InnerBind = linglong::api::types::v1::ApplicationConfigurationPermissionsInnerBind;

auto makeTempLayerDir(const std::filesystem::path &parent, std::string_view prefix)
  -> utils::error::Result<package::TempLayerDir>
{
    LINGLONG_TRACE("create temporary layer directory for test");

    auto directory = utils::TemporaryDirectory::create(prefix, parent);
    if (!directory) {
        return LINGLONG_ERR(directory);
    }

    return package::TempLayerDir{ std::move(*directory) };
}

class TestRunContext final : public linglong::runtime::RunContext
{
public:
    using linglong::runtime::RunContext::RunContext;

protected:
    auto selectOverlayMode(utils::OverlayMode requestedMode) const
      -> utils::error::Result<utils::OverlayMode> override
    {
        if (requestedMode == utils::OverlayMode::Auto) {
            return utils::OverlayMode::FUSE;
        }

        return requestedMode;
    }
};

using RunContext = TestRunContext;

std::string specChecksum(const std::filesystem::path &path)
{
    QFile file(QString::fromStdString(path.string()));
    EXPECT_TRUE(file.open(QIODevice::ReadOnly));

    QCryptographicHash hash(QCryptographicHash::Sha256);
    EXPECT_TRUE(hash.addData(&file));

    return hash.result().toHex().toStdString();
}

MATCHER_P(FuzzyRefIdEq, id, "")
{
    return arg.id == id;
}

class MockRepo : public repo::OSTreeRepo
{
public:
    MockRepo(const std::filesystem::path &path)
        : repo::OSTreeRepo(
            path, api::types::v1::RepoConfigV2{ .defaultRepo = "", .repos = {}, .version = 2 })
    {
    }

    MOCK_METHOD(utils::error::Result<api::types::v1::RepositoryCacheLayersItem>,
                getLayerItem,
                (const package::Reference &ref, std::string module),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<package::LayerDir>,
                getMergedModuleDir,
                (const package::Reference &ref, bool fallbackLayerDir),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<package::LayerDir>,
                getLayerDir,
                (const package::Reference &ref, const std::string &module),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<package::TempLayerDir>,
                createTempMergedModuleDir,
                (const package::Reference &ref, const std::vector<std::string> &modules),
                (override, const, noexcept));
    MOCK_METHOD(std::vector<std::string>,
                getModuleList,
                (const package::Reference &ref),
                (override, const, noexcept));
    MOCK_METHOD(utils::error::Result<package::Reference>,
                clearReferenceLocal,
                (const package::FuzzyReference &fuzzy, bool semanticMatching),
                (override, const, noexcept));
};

class RunContextTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tempDir = std::make_unique<TempDir>();
        repo = std::make_unique<MockRepo>(tempDir->path());
    }

    void TearDown() override
    {
        tempDir.reset();
        repo.reset();
    }

    std::unique_ptr<TempDir> tempDir;
    std::unique_ptr<MockRepo> repo;
};

struct InnerBindFillResult
{
    utils::error::Result<void> fillResult;
    std::optional<std::vector<ocppi::runtime::config::types::Mount>> mounts;
};

auto fillContextWithInnerBinds(MockRepo &repo,
                               const std::filesystem::path &tempRoot,
                               std::vector<InnerBind> innerBinds) -> InnerBindFillResult
{
    LINGLONG_TRACE("fill context with inner binds");

    auto appRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    if (!appRef || !runtimeRef || !baseRef) {
        return { LINGLONG_ERR("failed to parse test references"), std::nullopt };
    }

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";
    appItem.info.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .innerBinds = std::move(innerBinds),
    };

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(repo, getLayerItem(*appRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef));
    EXPECT_CALL(repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    const auto appDir = tempRoot / "app";
    const auto runtimeDir = tempRoot / "runtime";
    const auto baseDir = tempRoot / "base";
    const auto bundlePath = tempRoot / "bundle";
    package::LayerDir appLayerDir(appDir);
    package::LayerDir runtimeLayerDir(runtimeDir);
    package::LayerDir baseLayerDir(baseDir);
    EXPECT_CALL(repo, getMergedModuleDir(*appRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(appLayerDir)));
    EXPECT_CALL(repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(runtimeLayerDir)));
    EXPECT_CALL(repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(baseLayerDir)));

    std::filesystem::create_directories(appDir / "files");
    std::filesystem::create_directories(runtimeDir / "files");
    std::filesystem::create_directories(baseDir / "files");
    std::filesystem::create_directories(bundlePath / "rootfs");

    RunContext context(repo);
    auto resolved = context.resolve(*appRef);
    if (!resolved) {
        return { std::move(resolved), std::nullopt };
    }

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.example.runnable").setBundlePath(bundlePath).disablePatch();

    auto filled = context.fillContextCfg(builder, bundlePath);
    if (!filled) {
        return { std::move(filled), std::nullopt };
    }

    auto built = builder.build();
    if (!built) {
        return { std::move(built), std::nullopt };
    }

    return { utils::error::Result<void>{}, builder.getConfig().mounts };
}

auto findMount(const std::vector<ocppi::runtime::config::types::Mount> &mounts,
               const std::string &destination) -> const ocppi::runtime::config::types::Mount *
{
    auto iter = std::find_if(mounts.cbegin(), mounts.cend(), [&destination](const auto &mount) {
        return mount.destination == destination;
    });
    return iter == mounts.cend() ? nullptr : &*iter;
}

TEST(RunContextBuildModules, UsesExactBaseAndRuntimeModulesIncludingLegacyMainModule)
{
    for (const auto &binaryName : { "binary", "runtime" }) {
        SCOPED_TRACE(binaryName);
        TempDir temporary;
        const auto repoRoot = temporary.path() / "repo";
        std::filesystem::create_directories(repoRoot);
        auto repo = repo::OSTreeRepo::create(
          repoRoot,
          api::types::v1::RepoConfigV2{
            .defaultRepo = "stable",
            .repos = { api::types::v1::Repo{ .name = "stable",
                                             .priority = 0,
                                             .url = "https://example.com/repo" } },
            .version = 2 });
        ASSERT_TRUE(repo) << repo.error().message();

        for (const auto &module : { binaryName, "develop", "locale" }) {
            const auto directory = temporary.path() / module;
            std::filesystem::create_directories(directory / "files");
            const api::types::v1::PackageInfoV2 info{ .arch = { "x86_64" },
                                                      .channel = "main",
                                                      .id = "org.test.Base",
                                                      .kind = "runtime",
                                                      .packageInfoV2Module = module,
                                                      .version = "1.0.0.0" };
            std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
            std::ofstream(directory / "files" / module) << module;
            auto imported = (*repo)->importLayerDir(package::LayerDir(directory));
            ASSERT_TRUE(imported) << imported.error().message();
        }
        ASSERT_TRUE((*repo)->mergeModules());

        api::types::v1::BuilderProject project;
        project.version = "1";
        project.package.id = "org.test.App";
        project.package.kind = "app";
        project.package.version = "1.0.0.0";
        project.package.architecture = "arm64";
        project.base = "org.test.Base/1.0.0.0/x86_64";
        project.runtime = project.base;
        const auto output = temporary.path() / "output";
        const std::string reference = "main:org.test.Base/1.0.0.0/x86_64";

        // A newly generated lock can include all installed modules.
        const std::vector<std::string> allModules{ binaryName, "develop", "locale" };
        const api::types::v1::BuilderProjectLock complete{
            .dependencies = { { *project.base, { allModules, reference }, "base" },
                              { *project.runtime, { allModules, reference }, "runtime" } },
            .sources = {},
            .version = 1
        };
        runtime::RunContext defaultContext(**repo);
        ASSERT_TRUE(defaultContext.resolve(project, output, complete));
        EXPECT_FALSE(defaultContext.getConfig().hostDynamic.has_value());
        const auto defaultLayer = defaultContext.getBaseLayerPath();
        ASSERT_TRUE(defaultLayer);
        EXPECT_TRUE(std::filesystem::exists(*defaultLayer / "files/locale"));

        for (const auto &modules : { std::vector<std::string>{ binaryName },
                                     std::vector<std::string>{ binaryName, "develop" } }) {
            SCOPED_TRACE(modules.size());
            runtime::RunContext lockedContext(**repo);
            const api::types::v1::BuilderProjectLockDependency base{ *project.base,
                                                                     { modules, reference },
                                                                     "base" };
            const api::types::v1::BuilderProjectLockDependency runtime{ *project.runtime,
                                                                        { modules, reference },
                                                                        "runtime" };
            const api::types::v1::BuilderProjectLock lock{ .dependencies = { base, runtime },
                                                           .sources = {},
                                                           .version = 1 };
            auto resolved = lockedContext.resolve(project, output, lock);
            ASSERT_TRUE(resolved) << resolved.error().message();

            const auto baseLayer = lockedContext.getBaseLayerPath();
            const auto runtimeLayer = lockedContext.getRuntimeLayerPath();
            ASSERT_TRUE(baseLayer);
            ASSERT_TRUE(runtimeLayer);
            for (const auto &layer : { *baseLayer, *runtimeLayer }) {
                EXPECT_TRUE(std::filesystem::exists(layer / "files" / binaryName));
                EXPECT_EQ(std::filesystem::exists(layer / "files/develop"), modules.size() == 2);
                EXPECT_FALSE(std::filesystem::exists(layer / "files/locale"));
            }

            auto baseOnly = lock;
            baseOnly.dependencies.pop_back();
            ASSERT_TRUE(lockedContext.resolve(project, output, baseOnly));
            EXPECT_FALSE(lockedContext.hasRuntime());
        }
    }
}

TEST(RunContextBuildModules, BaseUsesLockedArchitectureOrBuildHost)
{
    for (const bool explicitArchitecture : { false, true }) {
        SCOPED_TRACE(explicitArchitecture);
        const auto host = package::Architecture::currentCPUArchitecture().toString();
        const std::string other = host == "arm64" ? "x86_64" : "arm64";
        const auto baseArchitecture = explicitArchitecture ? other : host;
        const std::string baseDeclaration =
          "org.test.Base/1.0.0" + (explicitArchitecture ? "/" + other : "");
        TempDir temporary;
        const auto root = temporary.path() / "repo";
        std::filesystem::create_directories(root);
        auto repository = repo::OSTreeRepo::create(
          root,
          api::types::v1::RepoConfigV2{
            .defaultRepo = "stable",
            .repos = { api::types::v1::Repo{ .name = "stable",
                                             .priority = 0,
                                             .url = "https://example.com/repo" } },
            .version = 2 });
        ASSERT_TRUE(repository) << repository.error().message();
        for (const auto &id : { "org.test.Base", "org.test.Runtime" }) {
            const auto directory = temporary.path() / id;
            std::filesystem::create_directories(directory / "files");
            api::types::v1::PackageInfoV2 info{
                .arch = { std::string(id) == "org.test.Base" ? baseArchitecture : other },
                .base = baseDeclaration,
                .channel = "main",
                .id = id,
                .kind = "runtime",
                .packageInfoV2Module = "binary",
                .version = "1.0.0.0"
            };
            std::ofstream(directory / "info.json") << nlohmann::json(info).dump();
            std::ofstream(directory / "files" / id) << id;
            ASSERT_TRUE((*repository)->importLayerDir(package::LayerDir(directory)));
        }
        ASSERT_TRUE((*repository)->mergeModules());
        api::types::v1::BuilderProject project;
        project.version = "1";
        project.package.id = "org.test.App";
        project.package.kind = "app";
        project.package.version = "1.0.0.0";
        project.package.architecture = other;
        project.runtime = "org.test.Runtime/1.0.0/" + other;
        api::types::v1::BuilderProjectLock lock{
            .dependencies = { { baseDeclaration,
                                { { "binary" },
                                  "main:org.test.Base/1.0.0.0/"
                                    + (explicitArchitecture ? other : "unknown") },
                                "base" },
                              { *project.runtime,
                                { { "binary" }, "main:org.test.Runtime/1.0.0.0/" + other },
                                "runtime" } },
            .sources = {},
            .version = 1
        };
        const auto original = nlohmann::json(lock);
        runtime::RunContext context(**repository);
        auto resolved = context.resolve(project, temporary.path() / "output", lock);
        ASSERT_TRUE(resolved) << resolved.error().message();
        ASSERT_TRUE(context.getBaseLayer());
        ASSERT_TRUE(context.getRuntimeLayer());
        EXPECT_EQ(context.getBaseLayer()->getReference().arch.toString(), baseArchitecture);
        EXPECT_EQ(context.getRuntimeLayer()->getReference().arch.toString(), other);
        EXPECT_EQ(nlohmann::json(lock), original);
    }
}

TEST_F(RunContextTest, layerExist)
{
    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.test/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    // Mock successful layer item retrieval
    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.test";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "app";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));

    // Create runtime layer
    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();
}

TEST_F(RunContextTest, layerNotExist)
{
    LINGLONG_TRACE("layerNotExist");

    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.nonexistent/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    // Mock failed layer item retrieval (layer doesn't exist)
    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_))
      .WillOnce(Return(LINGLONG_ERR("Layer not found")));

    // Attempt to create runtime layer
    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    EXPECT_FALSE(layer.has_value()) << "Expected layer creation to fail for non-existent layer";
    EXPECT_TRUE(layer.error().message().find("failed to create runtime layer")
                != std::string::npos);
}

TEST_F(RunContextTest, resolveBinaryModule)
{
    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.binary/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    // Mock successful layer item retrieval
    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.binary";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "app";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "develop" }));

    // Mock successful layer directory retrieval for binary module
    package::LayerDir mockLayerDir(tempDir->path() / "binary");
    EXPECT_CALL(*repo, getLayerDir(testing::_, "binary")).WillOnce(Return(mockLayerDir));

    // Create runtime layer
    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    // Test resolving binary module
    auto result = layer->resolveLayer(std::vector<std::string>{ "binary" });
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve binary module: " << result.error().message();

    // Verify layer directory is set
    EXPECT_TRUE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveMultiModules)
{
    // Create a valid reference
    auto ref = package::Reference::parse("stable:org.example.multi/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    // Mock successful layer item retrieval
    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.multi";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "app";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "debug", "develop" }));

    // Mock successful merged module directory retrieval for multiple modules
    const auto temporaryParent = tempDir->path();
    EXPECT_CALL(
      *repo,
      createTempMergedModuleDir(testing::_, std::vector<std::string>{ "binary", "debug" }))
      .WillOnce([temporaryParent](const auto &, const auto &) {
          return makeTempLayerDir(temporaryParent, "merged-");
      });

    // Create runtime layer
    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    // Test resolving multiple modules
    auto result = layer->resolveLayer(std::vector<std::string>{ "binary", "debug" });
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve multiple modules: " << result.error().message();

    // Verify layer directory is set
    EXPECT_TRUE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveExcludeModules)
{
    auto ref = package::Reference::parse("stable:org.example.exclude/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.exclude";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "base";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "develop", "lang_zh" }));

    const auto temporaryParent = tempDir->path();
    EXPECT_CALL(
      *repo,
      createTempMergedModuleDir(testing::_, std::vector<std::string>{ "binary", "lang_zh" }))
      .WillOnce([temporaryParent](const auto &, const auto &) {
          return makeTempLayerDir(temporaryParent, "exclude-develop-");
      });

    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    auto result = layer->resolveLayer(std::nullopt, std::vector<std::string>{ "develop" });
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve excluding modules: " << result.error().message();

    EXPECT_TRUE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveExcludeModulesReturnsTempMergeError)
{
    LINGLONG_TRACE("resolveExcludeModulesReturnsTempMergeError");

    auto ref = package::Reference::parse("stable:org.example.exclude-error/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.exclude-error";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "base";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "develop", "lang_zh" }));
    EXPECT_CALL(
      *repo,
      createTempMergedModuleDir(testing::_, std::vector<std::string>{ "binary", "lang_zh" }))
      .WillOnce(Return(LINGLONG_ERR("merge failed")));

    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    auto result = layer->resolveLayer(std::nullopt, std::vector<std::string>{ "develop" });
    EXPECT_FALSE(result.has_value());
    EXPECT_TRUE(result.error().message().find("merge failed") != std::string::npos);
    EXPECT_FALSE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveExcludeModulesSameAsInstalledUsesMergedDir)
{
    auto ref = package::Reference::parse("stable:org.example.same/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.same";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "base";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "lang_zh" }));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(testing::_, true)).WillOnce(Return(mockLayerDir));
    EXPECT_CALL(*repo, createTempMergedModuleDir(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*repo, getLayerDir(testing::_, testing::_)).Times(0);

    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    auto result = layer->resolveLayer(std::nullopt, std::vector<std::string>{ "develop" });
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve excluding modules: " << result.error().message();

    EXPECT_TRUE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveIncludeModulesSameAsInstalledUsesMergedDir)
{
    auto ref = package::Reference::parse("stable:org.example.include/1.0.0/x86_64");
    ASSERT_TRUE(ref.has_value()) << "Failed to create reference: " << ref.error().message();

    api::types::v1::RepositoryCacheLayersItem mockItem;
    mockItem.info.id = "org.example.include";
    mockItem.info.version = "1.0.0";
    mockItem.info.kind = "base";
    mockItem.info.channel = "stable";
    mockItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(testing::_, testing::_)).WillOnce(Return(mockItem));
    EXPECT_CALL(*repo, getModuleList(*ref))
      .WillOnce(Return(std::vector<std::string>{ "binary", "lang_zh" }));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(testing::_, true)).WillOnce(Return(mockLayerDir));
    EXPECT_CALL(*repo, createTempMergedModuleDir(testing::_, testing::_)).Times(0);
    EXPECT_CALL(*repo, getLayerDir(testing::_, testing::_)).Times(0);

    RunContext context(*this->repo);
    auto layer = RuntimeLayer::create(*ref, context);
    ASSERT_TRUE(layer.has_value()) << "Failed to create runtime layer: " << layer.error().message();

    auto result = layer->resolveLayer(std::vector<std::string>{ "lang_zh", "binary" });
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve including modules: " << result.error().message();

    EXPECT_TRUE(layer->getLayerDir().has_value());
}

TEST_F(RunContextTest, resolveRunnableWithApp)
{
    LINGLONG_TRACE("resolveRunnableWithApp");

    auto runnableRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value())
      << "Failed to create runtime reference: " << runtimeRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef));

    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*runnableRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    EXPECT_TRUE(context.getAppLayer().has_value());
    EXPECT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_TRUE(context.getConfig().timezone.has_value());
    EXPECT_FALSE(context.getConfig().timezone->empty());
}

TEST_F(RunContextTest, dependsResolveSkipsHostRuntimeEnvironment)
{
    LINGLONG_TRACE("dependsResolveSkipsHostRuntimeEnvironment");

    auto runnableRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value())
      << "Failed to create runtime reference: " << runtimeRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef));

    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*runnableRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    ResolveOptions opts;
    opts.resolveRuntimeEnvironment = false;
    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef, opts);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    EXPECT_TRUE(context.getAppLayer().has_value());
    EXPECT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_FALSE(context.getConfig().overlayfs.has_value());
    EXPECT_FALSE(context.getConfig().timezone.has_value());
    EXPECT_FALSE(context.getConfig().resolvConf.has_value());
    EXPECT_FALSE(context.getConfig().hostDynamic.has_value());
}

TEST_F(RunContextTest, resolveRunnableWithRuntime)
{
    LINGLONG_TRACE("resolveRunnableWithRuntime");

    auto runnableRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_)).WillOnce(Return(*baseRef));

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*runnableRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    EXPECT_FALSE(context.getAppLayer().has_value());
    EXPECT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getBaseLayer().has_value());
}

TEST_F(RunContextTest, resolveRunnableWithBase)
{
    LINGLONG_TRACE("resolveRunnableWithBase");

    auto runnableRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*runnableRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    EXPECT_FALSE(context.getAppLayer().has_value());
    EXPECT_FALSE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getBaseLayer().has_value());
    ASSERT_TRUE(context.getConfig().overlayfs.has_value());
    EXPECT_EQ(*context.getConfig().overlayfs, "fuse");
}

TEST_F(RunContextTest, resolveRunnableWithInvalidKind)
{
    LINGLONG_TRACE("resolveRunnableWithInvalidKind");

    auto runnableRef = package::Reference::parse("stable:org.example.invalid/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem invalidItem;
    invalidItem.info.id = "org.example.invalid";
    invalidItem.info.version = "1.0.0";
    invalidItem.info.kind = "invalid";
    invalidItem.info.channel = "stable";
    invalidItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(invalidItem));

    RunContext context(*this->repo);
    auto result = context.resolve(*runnableRef);
    EXPECT_FALSE(result.has_value()) << "Expected resolve to fail for invalid kind";
    EXPECT_TRUE(result.error().message().find("kind") != std::string::npos
                || result.error().message().find("not runnable") != std::string::npos);
}

TEST_F(RunContextTest, resolveHostDynamicPaths)
{
    LINGLONG_TRACE("resolveHostDynamicPaths");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(*baseRef);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    constexpr std::array<const char *, 7> candidates{
        "/etc/machine-id",   "/usr/lib/locale",       "/usr/share/fonts",       "/usr/share/icons",
        "/usr/share/themes", "/var/cache/fontconfig", "/usr/local/share/fonts",
    };

    const auto &config = context.getConfig();
    auto findMount = [&config](std::string_view destination) -> const api::types::v1::Mount * {
        if (!config.hostDynamic) {
            return nullptr;
        }
        auto it = std::find_if(config.hostDynamic->begin(),
                               config.hostDynamic->end(),
                               [destination](const auto &mount) {
                                   return mount.destination == destination;
                               });
        return it == config.hostDynamic->end() ? nullptr : &*it;
    };

    std::size_t expectedCount = 0;
    for (const auto *path : candidates) {
        SCOPED_TRACE(path);
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        ASSERT_FALSE(ec) << ec.message();

        const auto *mount = findMount(path);
        if (!exists) {
            EXPECT_EQ(mount, nullptr);
            continue;
        }

        ++expectedCount;
        ASSERT_NE(mount, nullptr);
        EXPECT_EQ(mount->destination, path);
        EXPECT_EQ(mount->source, path);
        EXPECT_EQ(mount->type, "bind");
        ASSERT_TRUE(mount->options.has_value());
        EXPECT_EQ(*mount->options, (std::vector<std::string>{ "rbind", "ro", "rslave" }));
        ASSERT_TRUE(mount->srcType.has_value());
        EXPECT_EQ(*mount->srcType, std::filesystem::is_directory(path) ? "dir" : "file");
    }

    if (expectedCount == 0) {
        EXPECT_FALSE(config.hostDynamic.has_value());
        return;
    }

    ASSERT_TRUE(config.hostDynamic.has_value());
    // resolveHostDynamic() mounts every existing entry of its internal paths
    // array, and the packaging branch may add more directories to that list.
    // Only assert a lower bound here and validate every produced mount below,
    // so this test stays compatible with such patches.
    EXPECT_GE(config.hostDynamic->size(), expectedCount);
    for (const auto &mount : *config.hostDynamic) {
        EXPECT_TRUE(mount.srcType.has_value());
    }
}

TEST_F(RunContextTest, toConfig)
{
    LINGLONG_TRACE("toConfig");

    auto runnableRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value())
      << "Failed to create reference: " << runnableRef.error().message();

    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value())
      << "Failed to create runtime reference: " << runtimeRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    auto extensionRef = package::Reference::parse("stable:org.example.extension/1.0.0/x86_64");
    ASSERT_TRUE(extensionRef.has_value())
      << "Failed to create extension reference: " << extensionRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem extensionItem;
    extensionItem.info.id = "org.example.extension";
    extensionItem.info.version = "1.0.0";
    extensionItem.info.kind = "extension";
    extensionItem.info.channel = "stable";
    extensionItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .Times(AtLeast(2))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef))
      .WillOnce(Return(*extensionRef));

    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));
    EXPECT_CALL(*repo, getLayerItem(*extensionRef, testing::_)).WillOnce(Return(extensionItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*runnableRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*extensionRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(
      *runnableRef,
      ResolveOptions{ .extensionRefs = std::vector<std::string>{ extensionRef->toString() } });
    ASSERT_TRUE(result.has_value()) << "Failed to resolve runnable: " << result.error().message();

    ASSERT_TRUE(context.getBaseLayer().has_value());
    EXPECT_EQ(context.getBaseLayer()->getReference().toString(),
              "stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_EQ(context.getRuntimeLayer()->getReference().toString(),
              "stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(context.getAppLayer().has_value());
    EXPECT_EQ(context.getAppLayer()->getReference().toString(),
              "stable:org.example.runnable/1.0.0/x86_64");
}

TEST_F(RunContextTest, resolveFromConfig)
{
    LINGLONG_TRACE("resolveFromConfig");

    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value())
      << "Failed to create runtime reference: " << runtimeRef.error().message();

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    auto appRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(appRef.has_value())
      << "Failed to create app reference: " << appRef.error().message();

    auto extensionRef = package::Reference::parse("stable:org.example.extension/1.0.0/x86_64");
    ASSERT_TRUE(extensionRef.has_value())
      << "Failed to create extension reference: " << extensionRef.error().message();

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef->toString();
    config.runtime = runtimeRef->toString();
    config.app = appRef->toString();
    config.resolvConf = "/run/systemd/resolve/stub-resolv.conf";
    config.hostDynamic = std::vector<api::types::v1::Mount>{
        { .destination = "/etc/hosts", .source = "/etc/hosts", .srcType = "file", .type = "bind" },
    };
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { appRef->toString(), std::vector<std::string>{ extensionRef->toString() } }
    };

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };

    api::types::v1::RepositoryCacheLayersItem extensionItem;
    extensionItem.info.id = "org.example.extension";
    extensionItem.info.version = "1.0.0";
    extensionItem.info.kind = "extension";
    extensionItem.info.channel = "stable";
    extensionItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));
    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, getLayerItem(*appRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, getLayerItem(*extensionRef, testing::_)).WillOnce(Return(extensionItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*appRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*extensionRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto &retConfig = context.getConfig();
    EXPECT_EQ(retConfig.version, "1");
    EXPECT_TRUE(retConfig.base.has_value());
    EXPECT_EQ(retConfig.base.value(), baseRef->toString());
    EXPECT_TRUE(retConfig.runtime.has_value());
    EXPECT_EQ(retConfig.runtime.value(), runtimeRef->toString());
    EXPECT_TRUE(retConfig.app.has_value());
    EXPECT_EQ(retConfig.app.value(), appRef->toString());
    ASSERT_TRUE(retConfig.resolvConf.has_value());
    EXPECT_EQ(*retConfig.resolvConf, "/run/systemd/resolve/stub-resolv.conf");
    ASSERT_TRUE(retConfig.hostDynamic.has_value());
    ASSERT_EQ(retConfig.hostDynamic->size(), 1);
    EXPECT_EQ(retConfig.hostDynamic->front().destination, "/etc/hosts");
    EXPECT_EQ(retConfig.hostDynamic->front().srcType, "file");
    ASSERT_TRUE(retConfig.extensions.has_value());
    ASSERT_FALSE(retConfig.extensions->empty());
    ASSERT_EQ(retConfig.extensions->size(), 1);

    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_TRUE(context.getRuntimeLayer().has_value());
    EXPECT_TRUE(context.getAppLayer().has_value());
}

TEST_F(RunContextTest, resolveFromConfigBaseOnly)
{
    LINGLONG_TRACE("resolveFromConfigBaseOnly");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = baseRef->toString();
    config.runtime = std::nullopt;
    config.app = std::nullopt;
    config.extensions = std::nullopt;

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    EXPECT_EQ(context.getConfig().version, "1");
    EXPECT_TRUE(context.getBaseLayer().has_value());
    EXPECT_FALSE(context.getRuntimeLayer().has_value());
    EXPECT_FALSE(context.getAppLayer().has_value());
}

TEST_F(RunContextTest, resolveWithCDIDevicesInOptions)
{
    LINGLONG_TRACE("resolveWithCDIDevicesInOptions");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    const auto specPath = tempDir->path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=BAR"
)";
    spec.close();

    RunContext context(*this->repo);
    auto result = context.resolve(
      *baseRef,
      ResolveOptions{
        .cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{ api::types::v1::CdiDeviceEntry{
          .kind = "vendor.com/device",
          .name = "gpu0",
          .spec =
            api::types::v1::CdiSpec{
              .checksum = specChecksum(specPath),
              .path = specPath.string(),
            },
        } },
      });
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto &retConfig = context.getConfig();
    ASSERT_TRUE(retConfig.cdiDevices.has_value());
    ASSERT_EQ(retConfig.cdiDevices->size(), 1);
    EXPECT_EQ(retConfig.cdiDevices->at(0).kind, "vendor.com/device");
    EXPECT_EQ(retConfig.cdiDevices->at(0).name, "gpu0");
    EXPECT_EQ(retConfig.cdiDevices->at(0).spec.path, specPath.string());
    EXPECT_FALSE(retConfig.cdiDevices->at(0).spec.checksum.empty());

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext restored(*this->repo);
    result = restored.resolve(retConfig);
    ASSERT_TRUE(result.has_value())
      << "Failed to resolve config with CDI: " << result.error().message();

    ASSERT_TRUE(restored.getConfig().cdiDevices.has_value());
    ASSERT_EQ(restored.getConfig().cdiDevices->size(), 1);
    EXPECT_EQ(restored.getConfig().cdiDevices->at(0).spec.path, specPath.string());
}

TEST_F(RunContextTest, cdiEnvPreservesEqualsInValue)
{
    LINGLONG_TRACE("cdiEnvPreservesEqualsInValue");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value())
      << "Failed to create base reference: " << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    const auto specPath = tempDir->path() / "vendor-env.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=a=b"
)";
    spec.close();

    RunContext context(*this->repo);
    auto result = context.resolve(
      *baseRef,
      ResolveOptions{
        .cdiDevices = std::vector<api::types::v1::CdiDeviceEntry>{ api::types::v1::CdiDeviceEntry{
          .kind = "vendor.com/device",
          .name = "gpu0",
          .spec =
            api::types::v1::CdiSpec{
              .checksum = specChecksum(specPath),
              .path = specPath.string(),
            },
        } },
      });
    ASSERT_TRUE(result.has_value()) << "Failed to resolve config: " << result.error().message();

    const auto basePath = tempDir->path() / "base";
    const auto bundlePath = tempDir->path() / "bundle";
    std::filesystem::create_directories(basePath);
    std::filesystem::create_directories(bundlePath);

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.deepin.base")
      .setBasePath(basePath)
      .setBundlePath(bundlePath)
      .disablePatch();

    result = context.setupCDIDevices(builder);
    ASSERT_TRUE(result.has_value()) << "Failed to apply CDI edits: " << result.error().message();

    result = builder.build();
    ASSERT_TRUE(result.has_value()) << "Failed to build OCI config: " << result.error().message();

    ASSERT_TRUE(builder.getConfig().process.has_value());
    ASSERT_TRUE(builder.getConfig().process->env.has_value());
    EXPECT_THAT(*builder.getConfig().process->env, ::testing::Contains("FOO=a=b"));
}

TEST_F(RunContextTest, resolveFromConfigVersionMismatch)
{
    LINGLONG_TRACE("resolveFromConfigVersionMismatch");

    api::types::v1::RunContextConfig config;
    config.version = "2";
    config.base = "stable:org.deepin.base/23.0.0/x86_64";

    RunContext context(*this->repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value()) << "Expected resolve to fail for version mismatch";
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("version mismatch"));
}

TEST(ResolveOptionsTest, ApplyRuntimeConfigSetsExtDefs)
{
    ResolveOptions opts;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.extDefs = std::map<std::string, std::vector<api::types::v1::ExtensionDefine>>{
        { "org.deepin.base",
          { api::types::v1::ExtensionDefine{
            .directory = "/opt/extensions/test",
            .name = "test-extension",
            .version = "1.0.0",
          } } }
    };

    auto result = opts.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    ASSERT_TRUE(opts.externalExtensionDefs.has_value());
    EXPECT_EQ(opts.externalExtensionDefs->size(), 1);
}

TEST(ResolveOptionsTest, ApplyRuntimeConfigSetsMounts)
{
    ResolveOptions opts;

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.mounts = std::vector<api::types::v1::Mount>{
        { .destination = "/tmp/test",
          .options = std::vector<std::string>{ "rw", "rbind" },
          .source = "/host/tmp",
          .type = "bind" },
    };

    auto result = opts.applyRuntimeConfig(runtimeConfig);
    ASSERT_TRUE(result);
    ASSERT_TRUE(opts.mounts.has_value());
    EXPECT_EQ(opts.mounts->size(), 1);
    EXPECT_EQ(opts.mounts->at(0).destination, "/tmp/test");
    EXPECT_EQ(opts.mounts->at(0).source, "/host/tmp");
}

TEST(CdiConfigTest, AcceptsEmptyDeviceConfig)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "nvidia.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "nvidia.com/gpu"
devices:
  - name: "all"
    containerEdits:
      env:
        - "NVIDIA_VISIBLE_DEVICES=all"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{};
    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    EXPECT_TRUE((*result)->empty());
}

TEST(CdiConfigTest, RejectsInvalidDeviceConfig)
{
    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "invalid-device" };
    cli::RunOptions runOptions;

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_FALSE(result);
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid device format"));
}

TEST(CdiConfigTest, UsesCliSpecDirectories)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=GPU0"
  - name: "gpu1"
    containerEdits:
      env:
        - "FOO=GPU1"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu0" };

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).name, "gpu0");
}

TEST(CdiConfigTest, RelativeSpecDirectorySurvivesRunContextRestoreInAnotherDirectory)
{
    namespace fs = std::filesystem;
    TempDir directory;
    ASSERT_TRUE(fs::create_directory(directory.path() / "specs"));
    ASSERT_TRUE(fs::create_directory(directory.path() / "other"));
    const auto spec = directory.path() / "specs/gpu.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    const auto previous = fs::current_path();
    const auto restoreDirectory = utils::finally::finally([&previous] {
        fs::current_path(previous);
    });
    fs::current_path(directory.path());
    cli::RunOptions options;
    options.cdiSpecDir = { "specs" };
    options.cdiDevices = { "vendor.com/device=gpu" };
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_TRUE(fs::path((**devices).front().spec.path).is_absolute());

    api::types::v1::RunContextConfig context;
    context.version = "1";
    context.cdiDevices = **devices;
    const auto restored = nlohmann::json(context).get<api::types::v1::RunContextConfig>();
    fs::current_path(directory.path() / "other");
    auto edits = cdi::getCDIDeviceEdits(restored.cdiDevices->front());
    ASSERT_TRUE(edits) << edits.error().message();
    ASSERT_TRUE(edits->env);
    EXPECT_EQ(*edits->env, (std::vector<std::string>{ "TEST=1" }));
}

TEST(CdiConfigTest, CliDevicesOverrideConfig)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "vendor.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "vendor.com/device"
devices:
  - name: "gpu0"
    containerEdits:
      env:
        - "FOO=GPU0"
  - name: "gpu1"
    containerEdits:
      env:
        - "FOO=GPU1"
)";
    spec.close();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu0" };

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };
    runOptions.cdiDevices = { "vendor.com/device=gpu1" };

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).name, "gpu1");
}

TEST(ResolveOptionsTest, AppliesRuntimeLayersWithResolvedCdiDevices)
{
    TempDir temporary;
    const auto spec = temporary.path() / "gpu.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"default","containerEdits":{"env":["TEST=default"]}},
            {"name":"configured","containerEdits":{"env":["TEST=config"]}},
            {"name":"cli","containerEdits":{"env":["TEST=cli"]}}
        ]
    })";

    runtime::CdiDriverGeneration defaults;
    defaults.specDir = temporary.path();
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=default", spec.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=configured",
                                          (temporary.path() / "missing.json").string() }
    };
    api::types::v1::RuntimeConfigure configured;
    configured.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=configured", spec.string() }
    };
    configured.env = std::map<std::string, std::string>{ { "ORDER", "config" } };
    configured.disableXdp = false;

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir.clear();
    runOptions.envs = { "ORDER=cli" };
    runOptions.disableXdp = true;
    ResolveOptions resolve;
    ASSERT_TRUE(resolve.applyOptions(configured, runOptions));
    EXPECT_FALSE(resolve.cdiDevices);

    auto devices = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((*devices)->size(), 2);
    EXPECT_EQ((*devices)->at(0).name, "default");
    EXPECT_EQ((*devices)->at(1).name, "configured");

    runtime::RunContainerOptions container;
    ASSERT_TRUE(container.applyRuntimeConfig(configured));
    ASSERT_TRUE(container.applyCliRunOptions(runOptions));
    EXPECT_EQ(container.getEnv().at("ORDER"), "cli");
    EXPECT_TRUE(container.isXdpDisabled());

    configured.devices->clear();
    auto disabled = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(disabled) << disabled.error().message();
    ASSERT_TRUE(*disabled);
    EXPECT_TRUE((*disabled)->empty());

    runOptions.cdiDevices = { "vendor.com/device=cli" };
    auto explicitDevices = runtime::resolveCdiDevices(defaults, configured, runOptions);
    ASSERT_TRUE(explicitDevices) << explicitDevices.error().message();
    ASSERT_TRUE(*explicitDevices);
    ASSERT_EQ((*explicitDevices)->size(), 1);
    EXPECT_EQ((*explicitDevices)->front().name, "cli");
}

TEST(CdiConfigTest, UsesCdiSpecActiveWhenEachDeviceIsParsed)
{
    TempDir temp;
    const auto searchDir = temp.path() / "search";
    ASSERT_TRUE(std::filesystem::create_directory(searchDir));
    const auto legacy = searchDir / "legacy.json";
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto secondTarget = temp.path() / "spec-data";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"legacy","containerEdits":{"env":["TEST=legacy"]}},
            {"name":"gpu0","containerEdits":{"env":["TEST=0"]}},
            {"name":"gpu1","containerEdits":{"env":["TEST=1"]}},
            {"name":"gpu2","containerEdits":{"env":["TEST=2"]}}
        ]
    })";
    for (const auto &path : { legacy, first, secondTarget }) {
        std::ofstream(path) << spec;
    }
    std::filesystem::create_symlink(secondTarget.filename(), second);
    const auto relativeFirst = std::filesystem::relative(first);

    cli::RunOptions runOptions;
    CLI::App parser;
    runOptions.addCdiOptions(parser);
    std::vector<std::string> args{
        "--cdi-spec-dir", searchDir.string(),
        "--device",       "vendor.com/device=legacy",
        "--cdi-spec",     relativeFirst.string(),
        "--device",       "vendor.com/device=gpu0,vendor.com/device=gpu1",
        "--cdi-spec",     second.string(),
        "--device",       "vendor.com/device=gpu2"
    };
    std::reverse(args.begin(), args.end());
    ASSERT_NO_THROW(parser.parse(args));

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_TRUE(result) << result.error().message();
    ASSERT_TRUE(*result);
    ASSERT_EQ((*result)->size(), 4);
    EXPECT_EQ((*result)->at(0).spec.path, legacy.string());
    EXPECT_EQ((*result)->at(1).spec.path, std::filesystem::absolute(relativeFirst).string());
    EXPECT_EQ((*result)->at(2).spec.path, (*result)->at(1).spec.path);
    EXPECT_EQ((*result)->at(3).spec.path, second.string());
}

TEST(CdiConfigTest, TracksDeviceSourcesInRuntimeConfig)
{
    TempDir temp;
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto missingDevice = temp.path() / "other.json";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    std::ofstream(second) << spec;
    std::ofstream(first) << spec;
    std::ofstream(missingDevice) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"other","containerEdits":{"env":["TEST=2"]}}]
    })";

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { temp.path().string() };
    api::types::v1::RuntimeConfigure config;
    config.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu" };
    auto firstMatch = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(firstMatch) << firstMatch.error().message();
    ASSERT_TRUE(*firstMatch);
    ASSERT_EQ((*firstMatch)->size(), 1);
    EXPECT_EQ((*firstMatch)->front().spec.path, first.string());

    runtime::CdiDriverGeneration defaults;
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() }
    };
    auto autoSelected = runtime::resolveCdiDevices(defaults, std::nullopt, runOptions);
    ASSERT_TRUE(autoSelected) << autoSelected.error().message();
    ASSERT_TRUE(*autoSelected);
    ASSERT_EQ((*autoSelected)->size(), 1);
    EXPECT_EQ((*autoSelected)->front().spec.path, second.string());

    config.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() }
    };
    auto selected = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(selected) << selected.error().message();
    ASSERT_TRUE(*selected);
    ASSERT_EQ((*selected)->size(), 1);
    EXPECT_EQ((*selected)->front().spec.path, second.string());

    config.devices->push_back(config.devices->front());
    auto repeated = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(repeated) << repeated.error().message();
    ASSERT_TRUE(*repeated);
    EXPECT_EQ((*repeated)->size(), 1);

    config.devices->emplace_back(
      api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() });
    auto duplicate = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(duplicate) << duplicate.error().message();
    ASSERT_TRUE(*duplicate);
    ASSERT_EQ((*duplicate)->size(), 1);
    EXPECT_EQ((*duplicate)->at(0).spec.path, second.string());

    config.devices->emplace_back(
      api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu",
                                        (temp.path() / "missing.json").string() });
    auto ignored = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_TRUE(ignored) << ignored.error().message();
    ASSERT_TRUE(*ignored);
    ASSERT_EQ((*ignored)->size(), 1);
    EXPECT_EQ((*ignored)->front().spec.path, second.string());

    config.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", missingDevice.string() }
    };
    auto missing = runtime::resolveCdiDevices({}, config, runOptions);
    ASSERT_FALSE(missing);
    EXPECT_THAT(missing.error().message(), ::testing::HasSubstr(missingDevice.string()));
}

TEST(CdiConfigTest, BareReferencesUseDirectoryPriorityThenFilenameOrder)
{
    TempDir temp;
    const auto first = temp.path() / "first";
    const auto second = temp.path() / "second";
    ASSERT_TRUE(std::filesystem::create_directory(first));
    ASSERT_TRUE(std::filesystem::create_directory(second));
    auto spec = nlohmann::json::parse(R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })");
    std::ofstream(first / "z.json") << spec.dump();
    std::ofstream(first / "a.json") << spec.dump();
    std::ofstream(second / "0.json") << spec.dump();
    spec["devices"][0]["name"] = "other";
    std::ofstream(first / "01-other.json") << spec.dump();
    std::ofstream(first / "00-invalid.json") << "invalid JSON";
    cli::RunOptions options;
    options.cdiDevices = { "vendor.com/device=gpu" };
    options.cdiSpecDir = { first.string(), second.string() };
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, (first / "a.json").string());

    options.cdiSpecDir = { second.string(), first.string() };
    devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, (second / "0.json").string());
}

TEST(CdiConfigTest, KeepsFirstBindingWhenNameRepeatsThroughAliases)
{
    TempDir temp;
    const auto spec = temp.path() / "gpu.json";
    const auto symbolic = temp.path() / "symbolic.json";
    const auto hard = temp.path() / "hard.json";
    std::ofstream(spec) << R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[{"name":"gpu","containerEdits":{"env":["TEST=1"]}}]
    })";
    std::filesystem::create_symlink(spec.filename(), symbolic);
    std::filesystem::create_hard_link(spec, hard);
    cli::RunOptions options;
    options.cdiSpecDir.clear();
    for (const auto &path : { spec, symbolic, hard }) {
        options.cdiDevices.emplace_back(
          api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", path.string() });
    }
    auto devices = runtime::resolveCdiDevices({}, std::nullopt, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 1);
    EXPECT_EQ((**devices).front().spec.path, spec.string());
}

TEST(CdiConfigTest, OrdinaryConfigOverridesGeneratedNameAndKeepsFirstConfiguredSource)
{
    TempDir temp;
    const auto first = temp.path() / "a.json";
    const auto second = temp.path() / "b.json";
    const auto alias = temp.path() / "z-link.json";
    const auto spec = R"({
        "cdiVersion":"0.6.0","kind":"vendor.com/device",
        "devices":[
            {"name":"gpu","containerEdits":{"env":["TEST=1"]}},
            {"name":"extra","containerEdits":{"env":["TEST=2"]}}
        ]
    })";
    std::ofstream(first) << spec;
    std::ofstream(second) << spec;
    std::filesystem::create_symlink(first.filename(), alias);
    runtime::CdiDriverGeneration defaults;
    defaults.devices = {
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", first.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=extra", first.string() }
    };
    api::types::v1::RuntimeConfigure configured;
    configured.devices = std::vector<api::types::v1::Device>{
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", alias.string() },
        api::types::v1::CdiDeviceRequest{ "vendor.com/device=gpu", second.string() }
    };
    cli::RunOptions options;
    options.cdiSpecDir = { temp.path().string() };
    auto devices = runtime::resolveCdiDevices(defaults, configured, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 2);
    EXPECT_EQ((**devices)[0].name, "extra");
    EXPECT_EQ((**devices)[0].spec.path, first.string());
    EXPECT_EQ((**devices)[1].spec.path, alias.string());

    configured.devices = std::vector<api::types::v1::Device>{ "vendor.com/device=gpu" };
    devices = runtime::resolveCdiDevices(defaults, configured, options);
    ASSERT_TRUE(devices) << devices.error().message();
    ASSERT_TRUE(*devices);
    ASSERT_EQ((**devices).size(), 2);
    EXPECT_EQ((**devices)[0].name, "extra");
    EXPECT_EQ((**devices)[0].spec.path, first.string());
    EXPECT_EQ((**devices)[1].spec.path, first.string());
}

TEST(CdiConfigTest, AutoDetectsNvidiaCdiDevice)
{
    TempDir tempDir;
    const auto specPath = tempDir.path() / "nvidia.yaml";
    std::ofstream spec(specPath);
    spec << R"(cdiVersion: "0.6.0"
kind: "nvidia.com/gpu"
devices:
  - name: "all"
    containerEdits:
      env:
        - "NVIDIA_VISIBLE_DEVICES=all"
)";
    spec.close();

    cli::RunOptions runOptions;
    runOptions.cdiSpecDir = { tempDir.path().string() };

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->has_value());
    ASSERT_EQ((*result)->size(), 1);
    EXPECT_EQ((*result)->at(0).kind, "nvidia.com/gpu");
    EXPECT_EQ((*result)->at(0).name, "all");
}

TEST(ResolveOptionsTest, ApplyCliRunOptionsSetsFields)
{
    ResolveOptions opts;

    cli::RunOptions runOptions;
    runOptions.base = "org.deepin.base/23.0.0";
    runOptions.runtime = "org.deepin.runtime/23.0.0";
    runOptions.extensions = { "org.deepin.extension1", "org.deepin.extension2" };
    runOptions.instance = "test-instance";

    auto result = opts.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result);
    EXPECT_EQ(opts.baseRef.value(), "org.deepin.base/23.0.0");
    EXPECT_EQ(opts.runtimeRef.value(), "org.deepin.runtime/23.0.0");
    ASSERT_TRUE(opts.extensionRefs.has_value());
    EXPECT_EQ(opts.extensionRefs->size(), 2);
    EXPECT_EQ(opts.instance.value(), "test-instance");
}

TEST(ResolveOptionsTest, ApplyCliRunOptionsSkipsEmptyExtensions)
{
    ResolveOptions opts;

    cli::RunOptions runOptions;
    runOptions.base = "org.deepin.base/23.0.0";

    auto result = opts.applyCliRunOptions(runOptions);
    ASSERT_TRUE(result);
    EXPECT_EQ(opts.baseRef.value(), "org.deepin.base/23.0.0");
    EXPECT_FALSE(opts.extensionRefs.has_value());
}

TEST_F(RunContextTest, LayerGettersFailBeforeResolve)
{
    RunContext context(*this->repo);

    auto basePath = context.getBaseLayerPath();
    EXPECT_FALSE(basePath.has_value());
    EXPECT_THAT(basePath.error().message(), testing::HasSubstr("doesn't resolved"));

    auto runtimePath = context.getRuntimeLayerPath();
    EXPECT_FALSE(runtimePath.has_value());
    EXPECT_THAT(runtimePath.error().message(), testing::HasSubstr("no runtime layer"));

    auto targetLayer = context.getTargetLayer();
    EXPECT_FALSE(targetLayer.has_value());
    EXPECT_THAT(targetLayer.error().message(), testing::HasSubstr("no layer resolved"));

    auto targetItem = context.getCachedTargetItem();
    EXPECT_FALSE(targetItem.has_value());
    EXPECT_THAT(targetItem.error().message(), testing::HasSubstr("no layer resolved"));

    auto state = context.stateInfo();
    EXPECT_TRUE(state.containerID.empty());
    EXPECT_TRUE(state.base.empty());
    EXPECT_TRUE(state.app.empty());
    EXPECT_FALSE(state.runtime.has_value());
    ASSERT_TRUE(state.extensions.has_value());
    EXPECT_TRUE(state.extensions->empty());
}

TEST_F(RunContextTest, LayerGettersReportResolvedBase)
{
    LINGLONG_TRACE("LayerGettersReportResolvedBase");

    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value());

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir mockLayerDir(tempDir->path() / "merged");
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(mockLayerDir)));

    RunContext context(*this->repo);
    auto result = context.resolve(*baseRef, ResolveOptions{});
    ASSERT_TRUE(result.has_value()) << result.error().message();

    auto basePath = context.getBaseLayerPath();
    ASSERT_TRUE(basePath.has_value());
    EXPECT_EQ(*basePath, tempDir->path() / "merged");

    auto runtimePath = context.getRuntimeLayerPath();
    EXPECT_FALSE(runtimePath.has_value());
    EXPECT_THAT(runtimePath.error().message(), testing::HasSubstr("no runtime layer"));

    auto targetLayer = context.getTargetLayer();
    ASSERT_TRUE(targetLayer.has_value());
    EXPECT_EQ((*targetLayer).get().getReference().toString(),
              "stable:org.deepin.base/23.0.0/x86_64");

    auto targetItem = context.getCachedTargetItem();
    ASSERT_TRUE(targetItem.has_value());
    EXPECT_EQ(targetItem->info.id, "org.deepin.base");

    auto state = context.stateInfo();
    EXPECT_EQ(state.containerID, context.getContainerId());
    EXPECT_EQ(state.base, "stable:org.deepin.base/23.0.0/x86_64");
    EXPECT_TRUE(state.app.empty());
    EXPECT_FALSE(state.runtime.has_value());
}

TEST_F(RunContextTest, FillContextCfgAppliesPermissionsEnvironmentAndDisplayHints)
{
    auto appRef = package::Reference::parse("stable:org.example.runnable/1.0.0/x86_64");
    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(appRef.has_value());
    ASSERT_TRUE(runtimeRef.has_value());
    ASSERT_TRUE(baseRef.has_value());

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.runnable";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";
    appItem.info.permissions = api::types::v1::ApplicationConfigurationPermissions{
        .binds =
          std::vector<api::types::v1::ApplicationConfigurationPermissionsBind>{
            api::types::v1::ApplicationConfigurationPermissionsBind{ .destination = "/data",
                                                                     .source = "/host/data" } },
        .innerBinds =
          std::vector<api::types::v1::ApplicationConfigurationPermissionsInnerBind>{
            api::types::v1::ApplicationConfigurationPermissionsInnerBind{
              .destination = "/etc/config",
              .source = "/usr/share/config" } },
    };

    api::types::v1::RepositoryCacheLayersItem runtimeItem;
    runtimeItem.info.id = "org.deepin.runtime";
    runtimeItem.info.version = "23.0.0";
    runtimeItem.info.kind = "runtime";
    runtimeItem.info.channel = "stable";
    runtimeItem.info.arch = { std::string{ "x86_64" } };
    runtimeItem.info.base = "org.deepin.base/23.0.0";

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.deepin.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*appRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(*runtimeRef))
      .WillOnce(Return(*baseRef));
    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_)).WillOnce(Return(runtimeItem));
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    package::LayerDir appDir(tempDir->path() / "app");
    package::LayerDir runtimeDir(tempDir->path() / "runtime");
    package::LayerDir baseDir(tempDir->path() / "base");
    EXPECT_CALL(*repo, getMergedModuleDir(*appRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(appDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*runtimeRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(runtimeDir)));
    EXPECT_CALL(*repo, getMergedModuleDir(*baseRef, testing::_))
      .WillOnce(Return(utils::error::Result<package::LayerDir>(baseDir)));

    RunContext context(*this->repo);
    auto resolved = context.resolve(*appRef);
    ASSERT_TRUE(resolved.has_value()) << resolved.error().message();

    const auto xauth = tempDir->path() / "Xauthority";
    const auto wayland = tempDir->path() / "wayland-0";
    std::ofstream{ xauth } << "cookie";
    std::ofstream{ wayland } << "socket";
    utils::EnvironmentVariableGuard xauthEnv("XAUTHORITY", xauth.string());
    utils::EnvironmentVariableGuard waylandEnv("WAYLAND_DISPLAY", wayland.string());

    generator::ContainerCfgBuilder builder;
    builder.setAppId("org.example.runnable");
    builder.setBundlePath(tempDir->path() / "bundle");
    auto filled = context.fillContextCfg(builder, tempDir->path() / "bundle");
    EXPECT_TRUE(filled.has_value()) << filled.error().message();

    auto unresolved = runtime::RunContext(*repo).fillContextCfg(builder, tempDir->path());
    EXPECT_FALSE(unresolved.has_value());
}

TEST_F(RunContextTest, FillContextCfgNormalizesInnerBindSources)
{
    const auto bundlePath = tempDir->path() / "bundle";

    auto checkSource = [this, &bundlePath](const std::string &source,
                                           const std::filesystem::path &expectedRelative) {
        SCOPED_TRACE(source);

        auto outcome = fillContextWithInnerBinds(
          *repo,
          tempDir->path(),
          { InnerBind{ .destination = "/etc/config", .source = source } });
        ASSERT_TRUE(outcome.fillResult) << outcome.fillResult.error().message();
        ASSERT_TRUE(outcome.mounts.has_value());

        const auto *mount = findMount(*outcome.mounts, "/etc/config");
        ASSERT_NE(mount, nullptr);
        ASSERT_TRUE(mount->source.has_value());
        EXPECT_EQ(*mount->source, (bundlePath / "rootfs" / expectedRelative).string());
    };

    checkSource("/usr/share/config", "usr/share/config");
    checkSource("usr/share/config", "usr/share/config");
    checkSource("usr/../etc/config", "etc/config");
    checkSource("usr/share/not-exist", "usr/share/not-exist");
}

TEST_F(RunContextTest, FillContextCfgRejectsInnerBindEscapes)
{
    auto expectFailure = [this](const std::string &source, const std::string &message) {
        SCOPED_TRACE(source);

        auto outcome = fillContextWithInnerBinds(
          *repo,
          tempDir->path(),
          { InnerBind{ .destination = "/etc/config", .source = source } });
        ASSERT_FALSE(outcome.fillResult);
        EXPECT_THAT(outcome.fillResult.error().message(), ::testing::HasSubstr(message));
        EXPECT_FALSE(outcome.mounts.has_value());
    };

    expectFailure("../../etc/passwd", "escapes rootfs");
    expectFailure("/../etc/passwd", "escapes rootfs");
    expectFailure("", "must not be empty or the rootfs itself");
    expectFailure("/", "must not be empty or the rootfs itself");
}

TEST_F(RunContextTest, FillContextCfgRejectsInnerBindSymlinkEscape)
{
    const auto rootfs = tempDir->path() / "bundle" / "rootfs";
    const auto outside = tempDir->path() / "outside";
    std::filesystem::create_directories(rootfs);
    std::filesystem::create_directories(outside);
    std::filesystem::create_directory_symlink(outside, rootfs / "escape");

    auto outcome = fillContextWithInnerBinds(
      *repo,
      tempDir->path(),
      { InnerBind{ .destination = "/etc/config", .source = "escape/passwd" } });
    ASSERT_FALSE(outcome.fillResult);
    EXPECT_THAT(outcome.fillResult.error().message(), ::testing::HasSubstr("escapes rootfs"));
    EXPECT_FALSE(outcome.mounts.has_value());
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedRuntime)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedRuntime");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "invalid/runtime/ref/extra";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid fuzzy reference"));
}

TEST_F(RunContextTest, resolveRunnableReportsMissingRuntimeLayer)
{
    LINGLONG_TRACE("resolveRunnableReportsMissingRuntimeLayer");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(LINGLONG_ERR("runtime is not installed")));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("ref doesn't exist"));
}

TEST_F(RunContextTest, resolveRunnableFailsWhenRuntimeLayerItemMissing)
{
    LINGLONG_TRACE("resolveRunnableFailsWhenRuntimeLayerItemMissing");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();
    auto runtimeRef = package::Reference::parse("stable:org.deepin.runtime/23.0.0/x86_64");
    ASSERT_TRUE(runtimeRef.has_value()) << runtimeRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";
    appItem.info.runtime = "org.deepin.runtime/23.0.0";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_)).WillOnce(Return(*runtimeRef));
    EXPECT_CALL(*repo, getLayerItem(*runtimeRef, testing::_))
      .WillOnce(Return(LINGLONG_ERR("no cached item found")));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to create runtime layer"));
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedBase)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedBase");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "invalid/base/ref/extra";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid fuzzy reference"));
}

TEST_F(RunContextTest, resolveRunnableReportsMissingBaseLayer)
{
    LINGLONG_TRACE("resolveRunnableReportsMissingBaseLayer");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_))
      .WillOnce(Return(LINGLONG_ERR("base is not installed")));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("base is not installed"));
}

TEST_F(RunContextTest, resolveRunnableFailsWhenBaseLayerItemMissing)
{
    LINGLONG_TRACE("resolveRunnableFailsWhenBaseLayerItemMissing");

    auto runnableRef = package::Reference::parse("stable:org.example.app/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();
    auto baseRef = package::Reference::parse("stable:org.deepin.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value()) << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem appItem;
    appItem.info.id = "org.example.app";
    appItem.info.version = "1.0.0";
    appItem.info.kind = "app";
    appItem.info.channel = "stable";
    appItem.info.arch = { std::string{ "x86_64" } };
    appItem.info.base = "org.deepin.base/23.0.0";

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(appItem));
    EXPECT_CALL(*repo, clearReferenceLocal(testing::_, testing::_)).WillOnce(Return(*baseRef));
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_))
      .WillOnce(Return(LINGLONG_ERR("no cached item found")));

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to create runtime layer"));
}

TEST_F(RunContextTest, resolveRunnableRejectsMalformedManualExtension)
{
    LINGLONG_TRACE("resolveRunnableRejectsMalformedManualExtension");

    auto runnableRef = package::Reference::parse("stable:org.example.extbase/1.0.0/x86_64");
    ASSERT_TRUE(runnableRef.has_value()) << runnableRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.example.extbase";
    baseItem.info.version = "1.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };

    EXPECT_CALL(*repo, getLayerItem(*runnableRef, testing::_)).WillOnce(Return(baseItem));

    ResolveOptions opts;
    opts.extensionRefs = std::vector<std::string>{ "invalid/extension/ref/extra" };

    RunContext context(*repo);
    auto result = context.resolve(*runnableRef, opts);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to parse extension ref"));
}

TEST_F(RunContextTest, resolveConfigRejectsVersionMismatch)
{
    api::types::v1::RunContextConfig config;
    config.version = "999";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("version mismatch"));
}

TEST_F(RunContextTest, resolveConfigRequiresBaseLayer)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = "";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("base layer is required"));
}

TEST_F(RunContextTest, resolveConfigRejectsInvalidBaseReference)
{
    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = "not/a/valid/reference/at/all";

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("failed to create base layer"));
}

TEST_F(RunContextTest, resolveConfigRejectsUnknownExtensionTarget)
{
    auto baseRef = package::Reference::parse("stable:org.dde.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value()) << baseRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.dde.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = "stable:org.dde.base/23.0.0/x86_64";
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { "stable:org.other.app/1.0.0/x86_64", { "stable:org.dde.extension/1.0.0/x86_64" } },
    };

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("target layer not found"));
}

TEST_F(RunContextTest, resolveConfigRejectsNonExtensionLayer)
{
    auto baseRef = package::Reference::parse("stable:org.dde.base/23.0.0/x86_64");
    ASSERT_TRUE(baseRef.has_value()) << baseRef.error().message();
    auto extRef = package::Reference::parse("stable:org.dde.extension/1.0.0/x86_64");
    ASSERT_TRUE(extRef.has_value()) << extRef.error().message();

    api::types::v1::RepositoryCacheLayersItem baseItem;
    baseItem.info.id = "org.dde.base";
    baseItem.info.version = "23.0.0";
    baseItem.info.kind = "base";
    baseItem.info.channel = "stable";
    baseItem.info.arch = { std::string{ "x86_64" } };
    EXPECT_CALL(*repo, getLayerItem(*baseRef, testing::_)).WillOnce(Return(baseItem));

    api::types::v1::RepositoryCacheLayersItem wrongItem = baseItem;
    wrongItem.info.id = "org.dde.extension";
    wrongItem.info.version = "1.0.0";
    wrongItem.info.kind = "app";
    EXPECT_CALL(*repo, getLayerItem(*extRef, testing::_)).WillOnce(Return(wrongItem));

    api::types::v1::RunContextConfig config;
    config.version = "1";
    config.base = "stable:org.dde.base/23.0.0/x86_64";
    config.extensions = std::map<std::string, std::vector<std::string>>{
        { "stable:org.dde.base/23.0.0/x86_64", { "stable:org.dde.extension/1.0.0/x86_64" } },
    };

    RunContext context(*repo);
    auto result = context.resolve(config);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid extension kind"));
}

TEST_F(RunContextTest, resolveRejectsMalformedCdiDevice)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices = { "no-equals-sign" };

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("invalid device format"));
}

TEST_F(RunContextTest, resolveRejectsUnknownCdiDevice)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices = { "nvidia.com/gpu=missing" };

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, std::nullopt, runOptions);
    ASSERT_FALSE(result.has_value());
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr("device not found"));
}

TEST_F(RunContextTest, resolveAcceptsExplicitEmptyCdiDeviceList)
{
    cli::RunOptions runOptions;
    runOptions.cdiDevices.clear();

    api::types::v1::RuntimeConfigure runtimeConfig;
    runtimeConfig.devices = std::vector<api::types::v1::Device>{};

    runOptions.cdiSpecDir.clear();

    auto result = runtime::resolveCdiDevices({}, runtimeConfig, runOptions);
    ASSERT_TRUE(result.has_value()) << result.error().message();
    ASSERT_TRUE(result->has_value());
    EXPECT_TRUE((*result)->empty());
}
} // namespace
